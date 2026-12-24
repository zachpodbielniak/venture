/* Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef VENTURE_SETTLEMENT_SERVICE_H
#define VENTURE_SETTLEMENT_SERVICE_H
#if !defined(VENTURE_INSIDE) && !defined(VENTURE_COMPILATION)
#error "Only <venture.h> can be included directly."
#endif

G_BEGIN_DECLS
#define VENTURE_TYPE_SETTLEMENT_SERVICE (venture_settlement_service_get_type())
G_DECLARE_FINAL_TYPE(VentureSettlementService, venture_settlement_service,
	VENTURE, SETTLEMENT_SERVICE, GObject)

/**
 * venture_settlement_service_get:
 * @database: the owning database
 * Returns: (transfer none): the database's single settlement service
 */
VentureSettlementService *venture_settlement_service_get(VentureDatabase *database);

/**
 * venture_settlement_service_today:
 * @self: the service
 *
 * Today's calendar date in the configured business zone (the service's
 * =timezone= property, bound from =locale.timezone=), encoded as midnight
 * UTC like a date-picker receipt. Every generated invoice date and the
 * same-day receipt allowance read it here, so they agree with each other
 * and with the operator's calendar rather than the process zone.
 *
 * Returns: (transfer full): midnight UTC on the business date
 */
GDateTime *venture_settlement_service_today(VentureSettlementService *self);

/**
 * venture_settlement_service_get_state_machine:
 * @self: the service
 * Returns: (transfer none): its extensible, vetoable invoice lifecycle
 */
VentureInvoiceStateMachine *venture_settlement_service_get_state_machine(VentureSettlementService *self);

/**
 * venture_settlement_service_apply_payment:
 * @self: the service
 * @payment: an unsaved receipt
 * @allocations: (nullable) (element-type VenturePaymentAllocation): unsaved allocations;
 *   NULL uses payment.invoice-id, or leaves the receipt as a deposit
 * @actor: (nullable): the audit actor
 * @error: (out) (optional): the error
 *
 * All allocations, credit balances, invoice states, sales and postings are
 * written in one transaction. Failure also restores the caller's objects.
 * Returns: TRUE on success
 */
gboolean venture_settlement_service_apply_payment(VentureSettlementService *self,
	VenturePayment *payment, GPtrArray *allocations, const VentureActor *actor, GError **error);

/**
 * venture_settlement_service_invoice_is_void:
 * @self: the service
 * @invoice_id: an invoice, or 0 for none
 * @is_void: (out): whether it is void
 * @error: (out) (optional): the error
 *
 * What every reader of an allocation -- a progress slice, a project's billed
 * time and costs -- asks before counting it: a void invoice bills nothing,
 * so what it was allocated is free to bill again. An invoice that does not
 * exist is not void, so its allocation still counts.
 * Returns: FALSE only when the invoice could not be read
 */
gboolean venture_settlement_service_invoice_is_void(VentureSettlementService *self,
	gint64 invoice_id, gboolean *is_void, GError **error);

/**
 * venture_settlement_service_transition:
 * @self: the service
 * @invoice: a persisted invoice, with its expected version
 * @state: a declared workflow state; paid and partially_paid require allocations
 * @date: the effective event time
 * @actor: (nullable): the audit actor
 * @error: (out) (optional): the error
 * Returns: TRUE on success
 */
gboolean venture_settlement_service_transition(VentureSettlementService *self,
	VentureInvoice *invoice, const gchar *state, GDateTime *date,
	const VentureActor *actor, GError **error);

/**
 * venture_settlement_service_save_and_send:
 * @self: the service
 * @invoice: a new or draft invoice
 * @actor: (nullable): the audit actor
 * @error: (out) (optional): the error
 *
 * Saves @invoice and sends it in one transaction, as a write whose body
 * says "send": true asks: the transition to sent the composer's send
 * makes, dated the invoice's issue date or, when it has none, today. A
 * refused send rolls the save back with it.
 *
 * Returns: TRUE on success
 */
gboolean venture_settlement_service_save_and_send(VentureSettlementService *self,
	VentureInvoice *invoice, const VentureActor *actor, GError **error);

/**
 * venture_settlement_service_check_new_send:
 * @self: the service
 * @invoice: a new invoice, not yet saved
 * @error: (out) (optional): the error
 *
 * Whether venture_settlement_service_save_and_send() could send @invoice
 * as it stands, judged without writing: a new invoice has no lines yet,
 * so it needs a shipping amount or the send would be refused with "The
 * invoice has no amount". Staging a send checks this first, so nobody is
 * asked to approve a send that could only fail.
 *
 * Returns: TRUE when there is an amount to send
 */
gboolean venture_settlement_service_check_new_send(VentureSettlementService *self,
	VentureInvoice *invoice, GError **error);

/**
 * venture_settlement_service_settle_invoice:
 * @self: the service
 * @invoice_id: the invoice
 * @date: the receipt time
 * @actor: (nullable): the audit actor
 * @error: (out) (optional): the error
 *
 * The web Pay action: records a manual receipt for the outstanding amount.
 * Returns: TRUE on success
 */
gboolean venture_settlement_service_settle_invoice(VentureSettlementService *self,
	gint64 invoice_id, GDateTime *date, const VentureActor *actor, GError **error);

/**
 * venture_settlement_service_invoice_balance:
 * @self: the service
 * @invoice_id: the invoice
 * @as_of: (nullable): exclusive cutoff, NULL includes all events
 * @error: (out) (optional): the error
 * Returns: (transfer full) (nullable): issued less allocated plus refunded, or NULL on error
 */
VentureMoney *venture_settlement_service_invoice_balance(VentureSettlementService *self,
	gint64 invoice_id, GDateTime *as_of, GError **error);

/**
 * venture_settlement_service_invoice_late_fees:
 * @self: the service
 * @invoice_id: the invoice
 * @error: (out) (optional): the error
 *
 * The late fees added to an invoice and not waived. The invoice's balance
 * includes them, so what is left of the invoice itself is the balance less
 * this.
 *
 * Returns: (transfer full) (nullable): the fees, zero when it has none, or
 *   NULL on error
 */
VentureMoney *venture_settlement_service_invoice_late_fees(VentureSettlementService *self,
	gint64 invoice_id, GError **error);

/**
 * venture_settlement_service_invoice_balances:
 * @self: the service
 * @invoice_ids: (array length=n_invoices): the invoices
 * @n_invoices: how many
 * @error: (out) (optional): the error
 *
 * The balance of many invoices now, each exactly as
 * venture_settlement_service_invoice_balance() counts it with no cutoff,
 * read with at most three statements rather than two or more per invoice.
 *
 * Returns: (transfer full) (nullable) (element-type gint64 VentureMoney):
 *   each invoice id to its balance, or NULL on error
 */
GHashTable *venture_settlement_service_invoice_balances(VentureSettlementService *self,
	const gint64 *invoice_ids, guint n_invoices, GError **error);

/**
 * venture_settlement_service_customer_balance:
 * @self: the service
 * @organization_id: one legal entity
 * @customer_id: the customer
 * @as_of: (nullable): exclusive event cutoff
 * @currency: the currency to report, never converted
 * @error: (out) (optional): the error
 * Returns: (transfer full) (nullable): receivables less unused credit in that currency
 */
VentureMoney *venture_settlement_service_customer_balance(VentureSettlementService *self,
	gint64 organization_id, gint64 customer_id, GDateTime *as_of,
	const gchar *currency, GError **error);

/**
 * venture_settlement_service_customer_balances:
 * @self: the service
 * @organization_id: one legal entity
 * @currencies: (element-type gint64 utf8): each customer id, keyed by a
 *   pointer to the id, with the currency to report its balance in
 * @error: (out) (optional): the error
 *
 * The balance of many customers now, each exactly as
 * venture_settlement_service_customer_balance() counts it with no cutoff,
 * read with one statement per kind of record rather than four per customer.
 *
 * Returns: (transfer full) (nullable) (element-type gint64 VentureMoney):
 *   each customer id to its balance, or NULL on error
 */
GHashTable *venture_settlement_service_customer_balances(VentureSettlementService *self,
	gint64 organization_id, GHashTable *currencies, GError **error);

/**
 * venture_settlement_service_refresh_credit:
 * @self: the service
 * @credit_id: a customer credit
 * @actor: (nullable): the audit actor
 * @error: (out) (optional): the error
 *
 * Rewrites remaining from allocations, refunds and reversed postings.
 * Returns: TRUE on success
 */
gboolean venture_settlement_service_refresh_credit(VentureSettlementService *self,
	gint64 credit_id, const VentureActor *actor, GError **error);

gboolean venture_settlement_service_issue_opening(VentureSettlementService *self, VentureInvoice *invoice,
	GPtrArray *lines, GDateTime *opening_at, gint64 clearing_account_id,
	const VentureActor *actor, GError **error);

gboolean venture_settlement_service_void_opening(VentureSettlementService *self, VentureInvoice *invoice,
	GDateTime *date, const gchar *number_suffix, const VentureActor *actor, GError **error);

gboolean venture_settlement_service_credit_opening(VentureSettlementService *self, VentureCustomerCredit *credit,
	GDateTime *opening_at, gint64 clearing_account_id, const VentureActor *actor, GError **error);

/**
 * venture_receivables_save_hook: (skip)
 * @database: the database, with its save lock held
 * @record: the proposed record
 * @actor: (nullable): the audit actor
 * @handled: (out): TRUE if settlement owns this save
 * @authorized: (out): TRUE if the service consumed its internal write permit
 * @error: (out) (optional): the error
 * Returns: TRUE if allowed or completed; the generic database save hook
 */
gboolean venture_receivables_save_hook(VentureDatabase *database, VentureEntity *record,
	const VentureActor *actor, gboolean *handled, gboolean *authorized, GError **error);

/**
 * venture_receivables_check_removal: (skip)
 * @database: the database
 * @record: the proposed deletion, restoration or purge
 * @error: (out) (optional): the error
 * Returns: TRUE if removing the record cannot change settlement history
 */
gboolean venture_receivables_check_removal(VentureDatabase *database,
	VentureEntity *record, GError **error);

/**
 * venture_receivables_register_reports:
 * @registry: the report registry
 *
 * Registers aging and customer statements over the same dated subledger.
 */
void venture_receivables_register_reports(VentureReportRegistry *registry);

/**
 * venture_transactions_register_report: (skip)
 * @registry: the report registry
 *
 * Registers `transactions`, every money movement in one list (VENTURE #662).
 */
void venture_transactions_register_report(VentureReportRegistry *registry);
/**
 * venture_receivables_is_projection_write: (skip)
 * @database: the owning database
 * @record: the proposed record
 * Returns: TRUE only for the current service-owned cash report projection
 */
gboolean venture_receivables_is_projection_write(VentureDatabase *database, VentureEntity *record);

/**
 * venture_receivables_check_sale: (skip)
 * @database: the owning database
 * @record: a sale
 * @error: (out) (optional): the error
 * Returns: TRUE if the sale is not immutable settlement evidence
 */
gboolean venture_receivables_check_sale(VentureDatabase *database, VentureEntity *record, GError **error);

/**
 * venture_settlement_service_record_mail:
 * @self: settlement service
 * @invoice: issued invoice
 * @actor: (nullable): audit actor
 * @error: (out) (optional): persistence failure
 * Returns: whether a nonfinancial mail-queued invoice event was recorded
 */
gboolean venture_settlement_service_record_mail(VentureSettlementService *self, VentureInvoice *invoice, const VentureActor *actor, GError **error);
/**
 * venture_settlement_service_correct_tax_allocation:
 * @self: settlement service
 * @organization_id: legal entity
 * @date: dated correction
 * @actor: (nullable): audit actor
 * @error: (out) (optional): refusal
 *
 * Posts explicit dated corrections moving tax out of income for issued
 * invoices whose original journals credited income for the tax-inclusive total.
 * Returns: %TRUE if every needed correction posted or was already present
 */
gboolean venture_settlement_service_correct_tax_allocation(VentureSettlementService *self,
	gint64 organization_id, GDateTime *date, const VentureActor *actor, GError **error);

/**
 * venture_settlement_service_write_off:
 * @self: settlement service
 * @invoice_id: an issued invoice with remaining AR
 * @date: correction date
 * @actor: (nullable): audit actor
 * @error: (out) (optional): refusal
 *
 * Writes off remaining AR through a dated credit and allocation. Original
 * journals stay posted; cash is not returned.
 * Returns: %TRUE on success
 */
gboolean venture_settlement_service_write_off(VentureSettlementService *self,
	gint64 invoice_id, GDateTime *date, const VentureActor *actor, GError **error);
/**
 * venture_settlement_service_refresh_invoice:
 * @self: canonical settlement service
 * @invoice_id: issued invoice whose financial status must be derived again
 * @actor: (nullable): audit and accounting approval identity
 * @error: (out) (optional): authorization or evidence refusal
 *
 * Restores status after a nonfinancial workflow such as a won dispute. The
 * paid date comes from immutable allocations (or the issue of a zero invoice),
 * never a caller-supplied clock. Writes no receipt, allocation or journal.
 * Returns: TRUE when financial status matches retained accounting evidence
 */
gboolean venture_settlement_service_refresh_invoice(VentureSettlementService *self,
	gint64 invoice_id, const VentureActor *actor, GError **error);
/**
 * VENTURE_INVOICE_EVENT_LATE_FEE:
 *
 * The invoice event kind of a late fee: a separate adjustment added on top
 * of the frozen issue amount, never an edit of the invoice's lines.
 */
#define VENTURE_INVOICE_EVENT_LATE_FEE "late_fee"

/**
 * VENTURE_CREDIT_KIND_LATE_FEE_WAIVER:
 *
 * The customer credit kind that waives (reverses) one late fee.
 */
#define VENTURE_CREDIT_KIND_LATE_FEE_WAIVER "late_fee_waiver"

/**
 * venture_invoice_event_kind_moves_balance:
 * @kind: (nullable): an invoice event kind
 *
 * Returns: %TRUE for the kinds a customer balance counts: issue and late
 *   fees add, void subtracts
 */
gboolean venture_invoice_event_kind_moves_balance(const gchar *kind);

/**
 * venture_settlement_service_add_late_fee:
 * @self: settlement service
 * @invoice_id: an issued invoice with an open balance
 * @amount: the fee, in the invoice's currency
 * @date: the adjustment date
 * @actor: (nullable): audit actor
 * @error: (out) (optional): refusal
 *
 * Adds a late fee as its own "late_fee" invoice event, debiting receivables
 * and crediting income, in one transaction under the accounting approval.
 * The invoice's lines and issue event are untouched.
 *
 * Returns: (transfer full) (nullable): the invoice event
 */
VentureEntity *venture_settlement_service_add_late_fee(VentureSettlementService *self, gint64 invoice_id,
	const VentureMoney *amount, GDateTime *date, const VentureActor *actor, GError **error);

/**
 * venture_settlement_service_waive_late_fee:
 * @self: settlement service
 * @event_id: a "late_fee" invoice event
 * @date: the waiver date
 * @reason: (nullable): recorded on the credit's reference
 * @actor: (nullable): audit actor
 * @error: (out) (optional): refusal, including a fee already waived
 *
 * Reverses one fee with a "late_fee_waiver" credit (income debited,
 * receivables credited) applied to the invoice up to its open balance;
 * any rest stays as the customer's credit.
 *
 * Returns: (transfer full) (nullable): the credit
 */
VentureEntity *venture_settlement_service_waive_late_fee(VentureSettlementService *self, gint64 event_id,
	GDateTime *date, const gchar *reason, const VentureActor *actor, GError **error);
/**
 * venture_settlement_service_free_number:
 * @self: settlement service
 * @invoice: a void invoice
 * @suffix: appended to its number, e.g. "-rb7"
 * @actor: (nullable): audit actor
 * @error: (out) (optional): refusal
 *
 * Renames a void invoice so its number can be issued again, as a rolled-back
 * migration must allow. A number already carrying @suffix is left alone.
 * Returns: %TRUE when the number is free
 */
gboolean venture_settlement_service_free_number(VentureSettlementService *self, VentureInvoice *invoice,
	const gchar *suffix, const VentureActor *actor, GError **error);
G_END_DECLS
#endif
