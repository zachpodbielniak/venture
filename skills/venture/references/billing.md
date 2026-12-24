# Recurring money: SaaS billing, dunning, recurring documents, Stripe

Read this for subscriptions (`customer_subscription`), metered usage, MRR
and churn, overdue reminders, recurring invoices/bills/journals, batch
entry, and Stripe payment links and collection. One-off invoices and
receipts are in [receivables.md](receivables.md). Sources:
`docs/billing.org`, `docs/dunning.org`, `docs/recurring.org`,
`docs/stripe.org`.

## SaaS billing (module `billing`)

Read `describe plan_price` and the price first.

```bash
venturectl billing start company_id=4 plan_price_id=2 seats=5 [discount_id=N | discount_code=CODE] [skip_trial=true]
venturectl billing change 9 plan_price=3 [at_period_end=true]
venturectl billing change-seats 9 seats=8
venturectl billing cancel 9 [at_period_end=true]
venturectl billing pause 9; venturectl billing resume 9 [bill_paused=true]
venturectl billing mark-payment-failed 9; venturectl billing recover 9
venturectl billing usage 9 quantity=120 key=upload-2026-09-30 [at=DATE]
venturectl billing renew --as-of 2026-10-01 [--dry-run]
venturectl billing dunning --as-of 2026-10-01 [--dry-run]
```

- `start` creates a `customer_subscription`. Non-trial starts issue an
  invoice immediately; trials bill at activation unless `skip_trial=true`.
  A `discount_id` must be a `plan_discount` of the same plan, active and not
  past its `ends_at`; it comes off the first `periods` invoices (0 is every
  one). `discount_code` names it by the `code` the customer quoted, matched
  without regard to case among the price's plan's discounts; an unknown,
  retired or expired code is refused saying which, and giving both is
  refused. A plan with a `venture_id` is refused for another venture's
  customer.
- **Never update subscription status directly**; the billing service
  refuses it. Every change is a `subscription_event`.
- `cancel` without `at_period_end=true` credits the unused days of an
  invoiced period (a trial or an unbilled period gives nothing): a
  `customer_credit` credit note, tax included when the period's invoice was
  taxed, applied to what that invoice still owes. The result's
  `proration_amount` is that credit, negative. Other proration adjustments
  settle on the next renewal.
- A `plan_price` may carry `tax_code_id`; its invoices are taxed at that
  rate (exempt customers stay exempt). A price in use is immutable, so
  taxing an existing plan means a new price and moving customers to it (the
  plan page's "Move its N customers to..." does all or none).
- **Metered use**: `billing usage` posts a `usage_record` (typed JSON, the
  same as `create usage_record`) for a subscription whose price has a
  `usage_unit`. Reuse a `key` when retrying: a repeat is refused as a
  conflict, not counted twice. Usage before the current period, on a flat
  price or on an ended subscription is refused. At renewal the ended
  period's usage over `included_units` is a line on the renewal invoice at
  `unit_amount` -- usage counted in [start, end) at the rate in force at the
  period's end.
- `resume` never bills the paused time (#961): inside the paid period the
  dates stand; after it, a new period starts the day it is resumed and that
  is the new billing day. `bill_paused=true` keeps the old dates, so the next
  `renew` bills every period missed.
- `renew` sweeps due periods and queues the trial-ending reminder
  (`billing.trial_reminder_days`, default 3) once per subscription; a dry
  run queues none. `change`/`change-seats` queue a price-change notice
  unless `billing.price_change_notices` is false. Both land in the mail
  outbox (`list mail_message`), keyed `trial-reminder:<subscription uuid>`
  and `price-change:<event uuid>`; a missing address or mail off skips the
  notice, never the change. `dunning` records dunning notices/actions.
  `organization_id=N` chooses the legal entity; dry runs write nothing.
- `billing collect` records confirmed manual payments only; an authorized
  card/ACH mandate does not execute a provider charge and is refused there.
  A manual payment-method record does not authorize a Stripe charge; the
  optional Stripe adapter collects billing invoices only after verified
  hosted reusable customer authorization (below), and provider-confirmed
  cash and failures use the ordinary recovery lifecycle. Billing notices
  are delivery intents for the mail adapter -- no endpoint sends mail or
  charges a card by itself.
- `--stage` holds a billing action for approval; the assistant can stage
  a `billing_request` (`action`, `at`, `organization_id`, the subscription/
  customer/price fields). Approval refuses a subscription changed since.
- Customers with a portal link can switch price (same venture, at renewal)
  or cancel at renewal; those are ordinary events with actor `customer
  portal`.

Reports: `report mrr PERIOD currency=USD` (MRR, ARR, `arpa`,
`quick_ratio`; contracted revenue, not cash or recognized income; counts a
plan discount while it covers the period billed), `report churn PERIOD
currency=USD` (the billing cohort: logos and MRR lost, `grr_bps`,
`nrr_bps`), `report subscriptions_due PERIOD days=14`. Activity churn and
the rest of the headline metrics are in [reports.md](reports.md).

## Overdue reminders (module `dunning`)

`dunning sweep as_of=DATE` enqueues the due step of each issued, unpaid,
undisputed, unpaused invoice's `dunning_policy` (the invoice's, else its
company's, else the organization default; a deleted one falls through) and
records a `dunning_event`; rerunning sends nothing twice. With a payment
plan the steps, `{due_at}` and `{open_balance}` are the current part's
(`{invoice_balance}`, `{part}`, `{parts}` name the rest), as are late fees.

```bash
venturectl dunning sweep as_of=2026-10-01 organization_id=1 limit=200 dry_run=true
venturectl dunning sweep as_of=2026-10-01 organization_id=1 scan=200
venturectl dunning sweep as_of=2026-10-01 organization_id=1 scan=200 cursor='invoice:40'
venturectl --stage dunning sweep as_of=2026-10-01 organization_id=1
venturectl mail deliver --limit 50                       # then deliver the outbox
```

- Arguments are `key=value`, not flags; `organization_id`, `limit`, `scan`
  and `dry_run` are sent typed. `scan` (1–1000) is how many open invoices
  and pending late fees one call reads, quiet ones included; `limit` is
  still how many invoices it acts on (default 100, cap 1000). A call with
  `scan` or `cursor` adds `scanned` and `cursor` to the answer:
  `invoice:<id>`, then `settled:<id>`, then `null` when the pass is done.
  Pass that `cursor` back with the same `scan`. A cursor the sweep did not
  answer is refused and nothing is read. Omitting both is the whole pass,
  and the answer has no `scanned` or `cursor` -- that is what the schedule
  still runs. A cursor with `scan` omitted or 0 reads the invoice remainder
  with no bound. A token or user that is not a global owner/admin
  must pass `organization_id=N` and needs owner, admin or finance there
  (reminders are financial): without it 422 `organization_id: ... runs in
  one organization`, another organization 404, an organization editor 403.
  The same holds for `act` on any type-level action (`recurring_schedule 0
  run`, `collection_policy 0 run`, `invoice 0 batch_create`).
- The answer is an unsaved policy whose `last_sweep` is a JSON string:
  `queued`, `escalated`, `suppressed`, `failed`, `failed_invoice_ids`,
  `warnings`, and with `dry_run=true` a `plan` (invoice, step, offset,
  outcome, reason, recipient, subject) with nothing written. A paged call
  also has `scanned` and `cursor`. A failing
  invoice is recorded and skipped -- read `failed_invoice_ids`. `as_of`
  more than a day ahead is refused except for a dry run.
- The escalating final step creates a `collect: <invoice>` activity owned
  by `invoice.owner`, else the customer's owner, else the policy's
  `escalation_owner`; an opted-out customer still escalates.
- `act invoice ID remind` (editor, stageable) mails that one customer
  today: the latest email step already recorded, or the policy's first
  email step when none was. It is a `dunning_event` like a sweep's and does
  not move the schedule on to a later step. The same day returns that
  message and sends nothing more (`dunning:remind:inv:<id>:<YYYY-MM-DD>`).
  Refused, with the reason, when the invoice is settled, not issued,
  disputed, opted out or disabled, has no policy, or the customer has no
  email. `POST /api/v1/invoice/:id/actions/remind` (`?stage=1` to propose).
- `act dunning_event ID retry` re-runs a `failed`, `dead` or `uncertain`
  step under a new key (stageable; refused once a later step or attempt
  exists). `act dunning_policy ID test_send invoice_id=N [offset=N]` mails
  the rendered step to your own user email only (`[TEST]` subject, pay
  link withheld, no event recorded; not stageable; refused for a token or a
  user without an email). Pause with `update invoice|company ID
  dunning_paused_until=DATE dunning_pause_reason=...`. `dunning_event`
  cannot be created, edited or deleted directly (exit 8).
- `report collections [PERIOD]` measures effectiveness per step over events
  queued in the period (`report collections all` for everything); `report
  dunning_worklist` lists open overdue invoices with aging, last and next
  step.

## Recurring documents, collections and batch entry (module `recurring`)

`recurring run --as-of DATE [--dry-run] [organization_id=N]` generates due
`recurring_schedule` occurrences (invoices, bills, expenses, journals)
through the settlement, payables and posting services; closed periods are
skipped. `collections run --as-of DATE [organization_id=N]` enqueues
overdue reminders with durable idempotency keys (the older mechanism;
dunning policies are the templated one). `batch invoice|expense
format=csv|json payload=... [post=false] [organization_id=N] [--dry-run]`
(or `act invoice 0 batch_create` / `act expense 0 batch_create`) creates
many documents all-or-nothing. A non-admin must name the organization.

## Stripe (module `stripe`, opt-in)

- **Connect with Stripe**: an owner or admin connects the business without pasting keys. `stripe.connect.*` holds the platform keys; all empty is off. `environment` is `test` or `live`, and the secret (`sk_` or restricted `rk_`) and publishable key must be that mode. A business connected in the other mode is 409 on connect and status until it is disconnected. `POST /api/v1/organizations/ID/stripe/connect` with exactly `return_url`, `refresh_url`, `success_url` and `cancel_url` (HTTPS), and an optional `prefill` object (`business_url`, `mcc`, `product_description`, `support_phone`), makes one Standard-style account (or reuses it) and returns an onboarding `url`. Omitted prefill fields come from the organization (HTTPS website, phone); a malformed caller field is 422 before any Stripe call, and a record field Stripe would refuse is left out. Prefill is sent only when the account is first created. `GET` the same path answers `state` (`not_connected`, `needs_more`, `ready`) and `mode` (`connect`, `keys`, or null). With the Stripe module off, GET is still 200 `{"state":"not_connected","mode":null}` for an owner or admin, and POST is 404. A missing business is 404. A pasted-keys connection is 409 until it is disconnected. `POST /webhooks/stripe/connect` verifies the platform secret on the raw body, then routes by the event's account. Charges use the platform key plus `Stripe-Account` (`docs/stripe.org`).
- **Statement name**: on the connection's settings page, *Save statement
  name* stores `statement_descriptor_suffix` without reentering credentials
  (`docs/stripe.org`). ASCII letters, digits and spaces, at least one letter,
  and the account prefix plus `* ` plus the name must fit in 22 characters
  (10 when Stripe returns no prefix). Card Checkout and saved-card charges
  send it as the suffix. An invoice uses it as the full descriptor only when
  it is at least 5 characters. Empty clears it.
- **Hosted checkout**: `venturectl invoice checkout ID` returns a Stripe
  Checkout URL for an eligible sent invoice (editor, module on).
- **Saved-bank collection**: create the charge unconfirmed, then confirm
  it with the retained mandate. The provider accepts that field only at
  confirmation, so creation omits it. A successful setup is not a paid
  invoice (`docs/stripe.org`).
- **One-time payment link**: with the organization's Stripe connection and
  an HTTPS `server.base_url`, `act invoice ID payment_link
  [expires_at=...]` returns a one-time `url` (default seven days; one hour
  to thirty days ahead). The capability binds that invoice revision,
  organization, account and expiry. Copy the url from that result: `get
  stripe_payment_link ID` omits the bearer URL. `act stripe_payment_link ID
  revoke` disables the resolver and expires an open session; processing ACH
  stays pending -- revoking cannot cancel a bank debit already initiated.
  An uncertain provider response keeps the attempt blocked until
  reconciled -- do not create another payment by guessing.
- **Pay now in the invoice email**: when the business has Stripe connected
  and `server.base_url` is set, every invoice sent through Send carries a
  Pay now button, a thirty-day payment link minted in the send (no Stripe
  call). The link works only while the invoice is unchanged: after any
  edit, a partial payment included, it is unavailable. Send is idempotent
  and makes no other; `POST /api/v1/invoices/:id/resend` (button "Send
  again (invoice changed)") retires it, mints one for the current version
  and emails it, and the retired link then says the invoice has changed.
  It is `GET /pay/:token/checkout`, straight to Checkout; `/pay/:token` is
  the invoice page. A paid or voided invoice answers so on both and never
  reaches Stripe. The bearer link is only in the sent bodies, never the
  stored copy, API or preview (`docs/stripe.org` "Pay now").
- **Recurring collection**: read `describe stripe_authorization` and the
  subscription's actions first. `act customer_subscription ID
  authorize_payment limit='100 USD'` returns a copy-once hosted Setup URL
  (connection pinned to Stripe API `2024-06-20`). Signed invoice snapshots
  may use a newer version; settlement still requires the pinned authenticated
  invoice/payment read and all reservation checks. Customer
  completion plus verified Setup/mandate evidence activates permission.
  The webhook stores the signed Setup event and answers before that provider
  read; the Stripe timer finishes it (at least a minute between tries, three
  days, then an exception). A `setup_intent.succeeded` or
  `setup_intent.setup_failed` that no saved-card permission names yet is
  answered 200 and stored `ignored` (Stripe often sends it before Checkout;
  the Checkout event links the Setup and saves the card). A repeat of that
  event stays ignored. A refused Stripe webhook (400 or 503) logs one line:
  the status, the route (`the installation account`, `connection N` or
  `Connect`) and Venture's own reason, never the body, the signature or a
  key. `act stripe_authorization ID verify` recovers a
  missed callback;
  `revoke_authorization` stops future charges without discarding settlement
  evidence. Changing terms needs fresh permission. The running server
  advances bounded due renewals/collections only for enabled, verified
  permissions; `act stripe_authorization 0 collect_due organization_id=N
  limit=10 [now=...]` is the explicit bounded sweep (`now` controls
  scheduling, never settlement dates); `act invoice ID collect` runs the
  same service. A pending attempt blocks hosted and automatic alternatives
  across all accounts.
- `act stripe_checkout ID retry_collection` waits the recorded day and stops
  after three attempts, each confirming the old provider invoice is
  cancelled before creating a new identity; `cancel_collection` requires
  zero-receipt void/delete proof (processing payments cannot be cancelled by
  guess), and a manual cancellation stops collection until the customer
  gives fresh permission; `reconcile_collection provider_invoice_id=in_...`
  validates the original account and opaque correlation after a lost create
  response, then permits explicit cancellation or signed-event recovery.
- `act stripe_event ID retry` replays only retained verified evidence after
  a local posting failure; `accept_balance_change=true` explicitly lets the
  original provider amount allocate with any excess as customer credit when
  a manual/partial payment arrived while ACH was pending. It cannot alter
  the event's amount, currency, account or effective date. Never
  manufacture payment evidence with CRUD or treat a successful pay request
  as settled cash. Finance authorization, period guards and second-actor
  approval apply. Inbound `/webhooks/stripe/:connection_id` verifies
  `Stripe-Signature` (400 invalid, 200 processed/duplicate, 503 provider
  unavailable).

### Hosted billing

Hosted customers are billed from the operator's own organization, named by
`hosted.billing_organization_id` (0 disables the billing routes).
Staging needs plans coded `team`, `growth` and `starter`, each with exactly
one active monthly `plan_price`, created with ordinary `venturectl create`
commands in that organization. See `docs/hosted-platform-billing.org` for the recipe.
A business appears there as a `company` with
`external_id=lightsite:organization:<id>`; change its subscription through
`billing change`, never by editing the subscription record directly.
`GET /api/v1/hosted/billing` is the staff overview: each kind of record,
including Stripe bindings and past-due balances, is read once for every
customer, and more than 2,000 customers is 422.
`GET /api/v1/organizations/ID/hosted-areas?types=` (comma-separated, required)
names which of those area types this caller may open; a missing or oversized
list is 422, and a type whose list is 403 or 404 is left out.

The operator's billing organization and each customer business keep separate Stripe
connections. These routes expose connection status, never keys. A successful
page load is not payment evidence.

Hosted self-serve enrollment is a trusted bearer call, not `billing start`
and not `POST /hosted/billing/subscriptions` (that binding still starts
immediately). The routes are `enroll`, `prepay`, `setup`, `change-card`, `publish`,
`first-charge`, `cancel`, `money-back`, `guarantee`, and GET `made-back` and
`notifications` ([api-routes.md](api-routes.md)). Enrollment and prepay
issue no invoice. Enrollment opens a thirty-day setup window (`expires_at`
on the receipt, no `charge_due_at`) and sets the subscription identity
`hosted:<business>`, so the renewal sweep does not invoice that trial until
publication activates it. Setup charges nothing. Coming back from the hosted
page reads the Setup from the provider, so a finished card is `card_ready`
without waiting for the webhook; an unfinished one stays `awaiting_card`.
The first charge invoices
only at publication, before or after the window; unpublished it stays
`building` or `awaiting_card`, then `expired` with invoice id 0. It is
`paid` only after signed settlement. An unpublished enrollment with no
invoice cancels immediately and charges nothing, inside the window or after
it; a published cancel is period end. A published prepaid cancel stores the
twenty-four-month end and the renewal sweep ends it then without another
invoice. `publish` accepts optional `published_at`
(ISO 8601 with an offset). The first accepted time, or the receipt time
when it is omitted, is the immutable `go_live_at`; a future time, a time
before enrollment, or `published_at` on any other billing route is refused.
`POST /api/v1/hosted/billing/money-back` takes exactly `organization_id`:
within thirty days of `go_live_at` it cancels now and refunds each settled
card payment in full (idempotency key `hosted:<business>:money-back:<payment>`).
A payment that did not come through the card provider is listed `by_hand`
and is not refunded here. Before go-live and after day thirty are 409. A
completed refund answers the same receipt, and a later publish or
first-charge returns it instead of charging again. Split shares are minor units of the total, scaled
to Stripe charge units (ISK and UGX use two charge decimals). The
guarantee is one capped credit, including zero. `stripe_prepayment` is
service-owned, and checkout is refused while a non-failed prepayment owns
the invoice. No route returns a card number or a provider customer id;
the billing view's `card` is the card on file's brand, last four and
expiry only (null members when never recorded, `card` null with no
verified card). `change-card` (exactly `organization_id`) returns
`awaiting_card` and a hosted Setup URL; the card in use is still charged
until Stripe confirms the new one, which then replaces it (old permission
`replaced`, new one `active`) and the notifications feed says
`card_changed`, never a second `card_saved`. Asking again with at least
half an hour left returns the same page; less than that retires it
(`revoked`) and opens another, and the retired page changes nothing.
Verification leaves one enabled permission. No saved card, a cancelled
business and prepaid terms are 409. The
contract, bodies and fixtures are `docs/hosted-billing.org`.

**The owner's plan switch** is `POST /api/v1/hosted/billing/switch-preview`
(`organization_id`, `plan_price_id`) then `.../switch` (the same plus
`accepted: true`). Unlike the routes above, the business's own owner may call
it with their own credential (session, own token or linked provider token;
owner now and in the token's snapshot); the trusted service token works too.
Workspace administration is not ownership. The price must be an active
positive monthly or annual price of the billing organization in the
currency the business is already billed in (else 422). It is the billing
service's `change` at period end: nothing is charged, credited or prorated
today, and the renewal bills the whole new price. Before go-live it waits
for publication, which issues the first invoice at the chosen price
(`next_bill_at` null, `starts_at_go_live` true). A preview writes nothing;
confirming the price already scheduled answers the first confirmation (200).
Paused is 422; ending, prepaid or cancelled is 409. Never switch a hosted
business by editing `plan_price_id` or `pending_plan_price_id` on the
subscription.

## Late fees (module `late_fees`)

Off by default. A `late_fee_schedule` is an ordered list of tiers (day N,
or every N days; flat, percent of open balance, percent of original, or
markup; caps; rounding; conditions). The dunning sweep is the only thing
that moves a fee: a reminder states the next fee ("A $25.00 late fee will
be added on ..."), and on its day the fee is `proposed` (or applied with
`auto_apply`) only if that reminder was *sent* or the owner ran
`skip_notice`. Approve, skip, waive and pause are stageable actions, so the
assistant goes through the confirmation queue. See `docs/late-fees.org`.

```sh
venturectl act invoice 42 late_fee_preview
venturectl dunning sweep as_of=2026-01-25 organization_id=1 dry_run=true
venturectl act late_fee 7 approve
venturectl act company 3 pause_late_fees until=2026-02-01 reason='promised by phone'
venturectl act late_fee 7 waive reason=goodwill note='We removed the fee.'
venturectl report late_fees all
```

Late-fee limits vary by jurisdiction; set the schedule caps for the
location.
