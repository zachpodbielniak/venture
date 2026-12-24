# Data model: selling, billing, buying and getting paid

Sales and inventory, invoicing and receivables, quotes, SaaS billing,
client projects, payables, purchasing and sales orders, dunning, the
headline metrics, Stripe and commerce connectors. Conventions are in
[data-model.md](data-model.md); usage is in [receivables.md](receivables.md),
[billing.md](billing.md) and [payables.md](payables.md).

## sales (requires core) -- reports `categories`, `inventory`

- `product` -- what you sell. **venture_id**, **name**, `sku`,
  `category_id -> category` (plus legacy `category`/`subcategory` text),
  `genre`, `format`, `list_price`, `cost`, `isbn`/`asin`, `tags`,
  `active`, `tax_exempt`, revenue `recognition_policy`/`recognition_months`.
- `inventory_item` -- stock of a product at a place: **product_id**,
  `location_id -> location`, `unit_cost`, `reorder_point`,
  `reorder_quantity`, `lead_time_days`, `allow_negative`, `tags`.
  Quantity on hand is the stock engine's (Libreventory, `deps/libreventory`);
  its transactions add up to it. Never stored on the item.
- `inventory_txn` -- a signed movement: `kind`
  [purchase|production|sale|return|adjustment|write_off|transfer],
  `quantity`, `unit_cost`, `occurred_at`, `reference` (e.g. `recipe:3`,
  `session:8`), `sale_id`. One a person creates (or edits) is a count:
  it moves the quantity and never a cost. Deleting one is refused --
  correct the stock with another count.
- `sale` -- money in from a sale: **venture_id**, `product_id`,
  `contact_id`, `campaign_id`, `channel`, `occurred_at`, `quantity`,
  `gross`, `discount`, `shipping_collected`, `shipping_cost`, `fees`,
  `tax_collected`, `tax_remitted`, `refunded`/`refunded_at`,
  `cash_account_id -> account` (a holding when located), `external_id`
  (unique per organization, deleted rows included -- re-import safe). Saving
  one with gross posts a journal; invoices create sales when paid.
- `location` -- a place tree (see [taxonomy.md](taxonomy.md)).

## invoicing (requires finance, crm, ledger) and receivables

- `invoice` -- **number**, `company_id -> company`, `contact_id`,
  `venture_id`, `status` [draft|sent|paid|void|partially_paid] (only
  `draft -> sent` is yours; paid states come from settlement), `issued_at`,
  `due_at`, `paid_at`, `workflow_state`, `tax_exempt`, `dunning_policy_id`,
  `dunning_paused_until`, `owner`, `external_id`. *actions*
  `batch_create (0,s)`, `remind (s)`, `payment_link`, `collect` (stripe).
- `invoice_line` -- `invoice_id`, `description`, `quantity` (double),
  `unit_price`, `discount_percent`, `tax_code_id -> tax_code`,
  `tax_jurisdiction_id` (frozen at issue), `product_id`. Amount is computed
  exactly, never stored loose.
- `invoice_event` -- frozen issue/void/credit history per invoice.
- `payment` (a receipt: **customer_id -> company**, `invoice_id`, `amount`,
  `date`, `method`, `external_id` unique per organization),
  `payment_allocation` (payment or credit -> invoice), `customer_credit`
  (`kind` e.g. `credit_note`, `remaining`), `refund` (names an
  `allocation_id` or unused `credit_id`), `customer_portal_access`
  (tokenised portal link; *action* `revoke`), `invoice_installment` (a
  payment-plan part: `invoice_id`, `position`, `due_at`, `amount`; a
  schedule only -- what each part owes is derived from the invoice's
  balance; *action* on invoice `payment_plan parts= first_due=
  every_days=`, type-level `remind_due`). Reports `receivables`,
  `customer_statement`, `cash_vs_booked`, `open_invoices` (sent and
  partially paid with a positive balance; refuses past the row bound).

## quotes (requires crm, invoicing) -- report `quotes`

- `price_list`/`price_list_item`; `quote` (**number**, `revision`,
  `status` [draft|sent|accepted|declined|expired|superseded] via actions,
  `company_id`, `deal_id`, `currency`, `billing_mode` (e.g. `progress`),
  totals, `invoice_id`, `subscription_id`; *actions* `progress_invoice (s)`,
  `handoff (s)`); `quote_line` (`plan_price_id` for a subscription line);
  `quote_event`, `quote_delivery`, `quote_action` (a staged
  send/accept/decline/revise/remind: `action`, `expected_version`, `accepted_by`);
  `progress_billing`, `customer_retainer` (*action* `release`),
  `contract_retention`.

## billing (requires invoicing, receivables) -- reports `mrr`, `churn`, `subscriptions_due`

- `plan` (`venture_id`, `code`), `plan_price` (`plan_id`, `amount`,
  `currency`, `interval` [month|year|quarter|half_year], `per_seat`,
  `trial_days`, `tax_code_id`, metered `usage_unit`/`unit_amount`/
  `included_units`; immutable once in use), `plan_discount`
  (`percent_off` or `amount_off`, `periods`, `code`, `ends_at`).
- `customer_subscription` -- `company_id`, `plan_price_id`, `seats`,
  `status` [trialing|active|past_due|paused|cancelled|expired] (billing
  service only), period dates, `discount_id`, `discount_periods_used`,
  `quote_id`; *action* `authorize_payment` (stripe).
- `subscription_event` (every lifecycle change with MRR before/after,
  `invoice_id`, `final_invoice_id`), `billing_request` (a staged billing
  instruction; `action` includes `activate`, `prepay` and
  `prepay-installments`; `defer_days` overrides the catalogue trial on
  start, and zero keeps catalogue terms; `term_end` is the stored end of a
  published uninvoiced prepaid cancellation), `billing_notice`, `dunning_step`,
  `customer_payment_method`, `usage_record` (`quantity`, `idempotency_key`).

## projects (requires invoicing, receivables) -- report `project_margin`

`client_project` (`customer_id`, `quote_id`, `deal_id`, `billing_kind`,
`budget`, `retainer`, `delivery_status`; *actions* `plan_work`, `manage`,
`change_scope`, `bill`), `project_rate` (`billing_rate`, `cost_rate`),
`project_time` (`minutes`, *action* `approve` freezes amount and cost),
`project_cost` (`billable`), `project_billing`, `project_scope`,
`project_deliverable` (*actions* `accept`, `bill`, `link_invoice`). All
project actions stage.

## payables (requires finance, ledger, crm) -- reports `payables`, `vendor_statement`

`vendor_bill` (**company_id** = a `kind=supplier` company, **number**,
`bill_date`, `due_date`, `currency`, `status` via actions,
`purchase_order_id`), `vendor_bill_line` (`quantity` is an exact decimal
*string*, at most 3 places; `unit_price`, `account_id`, `tax_code_id`,
`purchase_order_line_id`), `bill_payment`, `bill_payment_allocation`,
`vendor_credit`, `vendor_bill_event` (approve/void, service-frozen),
`bill_refund`. supplier_portal: `supplier_portal_access` (*action* `revoke`).

## goods (requires payables, ledger, sales) -- reports `committed_spend`, `reorder_worklist`, `inventory_valuation`

`purchase_order` (`vendor_id`, `currency`, `status`, match tolerance),
`purchase_order_line` (`inventory_item_id`, `quantity`, `unit_price` in the
order's currency), `goods_receipt`/`goods_receipt_line`,
`inventory_cost_layer` (FIFO: `original_qty`, `remaining_qty`, `unit_cost`,
`lot_txn_id` -- sibling layers of several currencies are one lot,
`stock_layer_id` -- the engine layer the row mirrors; read-only, the
service writes every layer row),
`sales_order`/`sales_order_line` (`allocated_qty`, `fulfilled_qty`,
`invoiced_qty`), `fulfillment`.

## dunning, headline, customer_health, pnl_cuts, money_calendar

- dunning (requires receivables, mail): `dunning_policy` (`steps` JSON:
  offsets and templates, `is_default`, `final_escalation`,
  `escalation_owner`, `last_sweep`; *actions* `sweep (0,s)`, `test_send`),
  `dunning_event` (one step per invoice; *action* `retry (s)`; never
  written by hand). Reports `collections`, `dunning_worklist`.
- late_fees (requires dunning, receivables; off until a `late_fee_setting`
  says `enabled`): `late_fee_setting` (one per organization: `enabled`,
  `auto_apply`, `default_schedule_id`, `enabled_at`, `paused`,
  `paused_until`, `pause_reason`; *actions* `pause_late_fees (s)`,
  `resume_late_fees (s)`), `late_fee_schedule` (`tiers` JSON, `grace_days`,
  `minimum_balance`, `max_percent` as text, `max_total`, `invoice_types`),
  `late_fee` (one occurrence; *actions* `approve (s)`, `skip (s)`,
  `skip_notice (s)`, `waive (s)` with `reason` and `note`, type-level
  `decide (s)` with `ids` and `decision`; never written by hand). Invoice and
  company gain `late_fee_schedule_id`, `late_fee_exempt`, `late_fees_paused`,
  `late_fees_paused_until`, `late_fees_pause_reason`; invoice also
  `invoice_type` and *actions* `late_fee_preview`, `pause_late_fees (s)`.
  Report `late_fees`.
- headline: `headline_setting` (health thresholds, hourly rates, the
  classic home switch). Reports `cac`, `customer_churn`, `ltv`, `ltv_cac`,
  `customer_cohorts`; the cards at `/` and `GET /api/v1/headline`.
- customer_health, pnl_cuts, money_calendar: no types; reports
  `customer_health`; `revenue_by_customer`, `spend_by_vendor`,
  `recurring_costs`, `cash_outlook`; `money_calendar`.

## stripe and commerce (opt-in)

- stripe (requires receivables, integrations): `stripe_payment_link`
  (one-time hosted link; *action* `revoke`), `stripe_checkout` (*actions*
  `cancel_collection`, `retry_collection`, `reconcile_collection`),
  `stripe_event` (verified evidence; *action* `retry`),
  `stripe_authorization` (customer's recurring permission; *actions*
  `verify`, `revoke_authorization`, `collect_due (0)`; status `pending`,
  `active`, `revoked`, or for a card change `replacing` (disabled until
  verified) then every other enabled permission `replaced` (a page with
  under half an hour left is `revoked` instead of handed back); `method-brand`, `method-last4`,
  `method-exp-month`, `method-exp-year` from verified evidence),
  `stripe_prepayment` (service-owned 24-month collection journal:
  `payment_path` single/installments/ach/wire/split, `state`, sensitive
  `customer_id` and `legs`; one per subscription; never written by CRUD),
  `stripe_price_link`, `stripe_customer_link`, `processor_payout(_item)`,
  `processor_dispute`, `processor_exception`. Never write evidence by CRUD.
- commerce (requires invoicing, receivables, integrations):
  `commerce_import_link` -- immutable identity of an imported order or
  customer per connected shop account.

## Hosted billing receipts

`lightsite_billing_receipt` retains an idempotent service request and its
subscription result. It is service-managed evidence, not a second billing
engine or a generic CRUD instruction. Plans, invoices and payments remain
the ordinary Venture billing records. See `docs/hosted-platform-billing.org`.
