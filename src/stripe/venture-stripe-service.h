/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef VENTURE_STRIPE_SERVICE_H
#define VENTURE_STRIPE_SERVICE_H
G_BEGIN_DECLS
/**
 * venture_stripe_service_prepay:
 * @self: organization payment service
 * @subscription_id: prepaid annual subscription
 * @payment_path: immutable payment choice
 * @shares: (nullable): exact integer charge units for two or three split cards
 * @published_at: (nullable): trusted first-publication time, or NULL to resume
 * @actor: (nullable): audit actor
 * @error: return location for an error
 *
 * Resumes the durable prepaid collection. Saved methods are verified through
 * hosted setup; this API never accepts payment credentials. Repeated calls
 * retain the original invoice, schedule and provider operation identities.
 *
 * Returns: (transfer full) (nullable): owner-safe state and hosted setup links
 */
#ifndef __GI_SCANNER__
typedef struct _StripeTransport StripeTransport;
typedef struct _StripeClient StripeClient;
#endif
#define VENTURE_TYPE_STRIPE_SERVICE (venture_stripe_service_get_type())
G_DECLARE_FINAL_TYPE(VentureStripeService, venture_stripe_service, VENTURE, STRIPE_SERVICE, GObject)
JsonNode *venture_stripe_service_prepay(VentureStripeService *self, gint64 subscription_id,
	const gchar *payment_path, JsonArray *shares, GDateTime *published_at, const VentureActor *actor, GError **error);
/**
 * venture_stripe_charge_units:
 * @money: an ISO amount
 * @units: (out): Stripe charge units
 * @error: (out) (optional): currency or scale refusal
 *
 * Converts @money into the integer units Stripe charges. ISK and UGX use
 * two charge decimals even though their ISO exponent is zero. One mapper
 * serves checkout, prepaid shares and signed settlement.
 *
 * Returns: %TRUE when @units is a positive integral charge amount
 */
gboolean venture_stripe_charge_units(const VentureMoney *money, gint64 *units, GError **error);
/**
 * venture_stripe_money_from_charge_units:
 * @amount: Stripe charge units
 * @currency: ISO currency code
 *
 * Rebuilds money from Stripe charge units. ISK and UGX amounts that are
 * not divisible by one hundred are refused, because those currencies have
 * no fractional ISO unit at Stripe's two-decimal charge scale.
 *
 * Returns: (transfer full) (nullable): the amount, or %NULL when the units do not fit the currency
 */
VentureMoney *venture_stripe_money_from_charge_units(gint64 amount, const gchar *currency);
/**
 * venture_stripe_service_new: (skip)
 * @database: storage
 * @organization_id: the legal entity for this endpoint
 * @transport: (nullable): transport override for offline tests
 * @error: (out) (optional): configuration error
 *
 * C-only transport injection: StripeTransport is an opaque provider fixture
 * interface with no introspection metadata. The returned service remains a
 * normal GObject with introspectable operations.
 * Returns: (transfer full) (nullable): an organization-bound provider; environment credentials only with explicit transport injection
 */
#ifndef __GI_SCANNER__
VentureStripeService *venture_stripe_service_new(VentureDatabase *database, gint64 organization_id, StripeTransport *transport, GError **error);
#endif
/**
 * venture_stripe_service_for_organization: (skip)
 * @database: storage
 * @organization_id: verified explicit organization
 * @transport: (nullable): offline transport injection
 * @error: (out) (optional): configuration failure
 * Returns: (transfer full) (nullable): provider for the active encrypted binding
 */
#ifndef __GI_SCANNER__
VentureStripeService *venture_stripe_service_for_organization(VentureDatabase *database,
	gint64 organization_id, StripeTransport *transport, GError **error);
/**
 * venture_stripe_service_for_connection: (skip)
 * @database: storage
 * @organization_id: expected binding owner
 * @connection_id: exact historical binding
 * @allow_disabled: allow verified callbacks against a disconnected binding
 * @transport: (nullable): offline transport injection
 * @error: (out) (optional): configuration failure
 * Returns: (transfer full) (nullable): provider retaining the historical account identity
 */
VentureStripeService *venture_stripe_service_for_connection(VentureDatabase *database,
	gint64 organization_id, gint64 connection_id, gboolean allow_disabled,
	StripeTransport *transport, GError **error);
/**
 * venture_stripe_settings_configure: (skip)
 * @database: storage
 * @organization_id: explicit organization administered by the caller
 * @settings: write-only credential and return URL object
 * @expected_version: zero to connect or current version to rotate
 * @expected_connection_id: zero to connect or the exact connection being rotated
 * @transport: (nullable): offline transport injection
 * @actor: (nullable): audit actor
 * @error: (out) (optional): redacted refusal
 *
 * Verifies the provider account before sealing settings. Account/environment
 * replacement requires disconnecting the old binding first. When
 * @expected_connection_id names the connection and "secret_key",
 * "publishable_key" and "webhook_secret" are all empty strings, only
 * "success_url" and "cancel_url" (HTTPS) are taken from @settings and every
 * other value stays as stored, so the keys need not be entered again.
 * Returns: (transfer full) (nullable): public connection metadata
 */
VentureIntegrationConnection *venture_stripe_settings_configure(VentureDatabase *database,
	gint64 organization_id, JsonNode *settings, gint64 expected_version,
	gint64 expected_connection_id, StripeTransport *transport, const VentureActor *actor, GError **error);
/**
 * venture_stripe_settings_test: (skip)
 * @database: storage
 * @organization_id: explicit organization administered by the caller
 * @transport: (nullable): offline transport injection
 * @error: (out) (optional): redacted refusal
 * Returns: whether current credentials still identify the bound account
 */
gboolean venture_stripe_settings_test(VentureDatabase *database, gint64 organization_id,
	StripeTransport *transport, GError **error);
/**
 * venture_stripe_service_get_transport: (skip)
 * @self: provider
 * Returns: (transfer none) (nullable): the injected offline transport, or %NULL for the network
 */
StripeTransport *venture_stripe_service_get_transport(VentureStripeService *self);
#ifndef __GI_SCANNER__
/**
 * venture_stripe_transport_new: (skip)
 * @database: (nullable): the database whose open transaction keeps the wait blocking
 * @inner: (nullable): the transport that talks to Stripe; %NULL for VENTURE's own network send
 *
 * A transport for a fiber's Stripe calls. Called from a fiber with no
 * transaction open on @database, it sends through @inner on a pooled
 * thread and yields until the answer is in. Called anywhere else -- a
 * plain stack, a fiber with a transaction open, another thread -- it sends
 * on the caller's stack and blocks. It never runs a nested main loop.
 *
 * It also retries a 429 or a 5xx from the network (at most twice, from
 * 200 ms with jitter, never sooner than Retry-After, never past the
 * request's deadline), pausing yielded on a timeout source when it may
 * yield and asleep otherwise. An injected @inner's answers are opaque and
 * never retried. Use it with stripe-glib's retries off, as
 * venture_stripe_client_new() does.
 *
 * Returns: (transfer full): the transport
 */
StripeTransport *venture_stripe_transport_new(VentureDatabase *database, StripeTransport *inner);
/**
 * venture_stripe_client_new: (skip)
 * @database: (nullable): passed to venture_stripe_transport_new()
 * @yaml: stripe-glib client configuration, without retry_count
 * @transport: (nullable): passed to venture_stripe_transport_new() as @inner
 * @error: (out) (optional): configuration error
 *
 * The one way VENTURE makes a Stripe client: @yaml with retry_count 0 and
 * a transport from venture_stripe_transport_new(), which retries instead.
 *
 * Returns: (transfer full) (nullable): the client
 */
StripeClient *venture_stripe_client_new(VentureDatabase *database, const gchar *yaml,
	StripeTransport *transport, GError **error);
#endif
/**
 * venture_stripe_connect_start: (skip)
 * @database: storage
 * @organization_id: the business, administered by the caller (owner or admin)
 * @return_url: HTTPS page Stripe sends the owner back to
 * @refresh_url: HTTPS page that asks for a new link when one expired
 * @success_url: HTTPS page after a paid Checkout Session
 * @cancel_url: HTTPS page after a cancelled Checkout Session
 * @transport: (nullable): offline transport injection
 * @actor: (nullable): audit actor
 * @error: (out) (optional): refusal; %VENTURE_ERROR_CONFLICT when pasted keys are connected,
 *   %VENTURE_ERROR_NOT_FOUND when stripe.connect.* is not configured
 *
 * Makes the business's Standard-style connected account once (Accounts v2,
 * with the platform keys), or reuses it, and a hosted onboarding link.
 * Returns: (transfer full) (nullable): {"state","mode":"connect","url"}
 */
JsonNode *venture_stripe_connect_start(VentureDatabase *database, gint64 organization_id,
	const gchar *return_url, const gchar *refresh_url, const gchar *success_url, const gchar *cancel_url,
	StripeTransport *transport, const VentureActor *actor, GError **error);
/**
 * VentureStripeConnectPrefill: (skip)
 * @business_url: (nullable): the business's HTTPS website
 * @mcc: (nullable): its four-digit merchant category code
 * @product_description: (nullable): what it sells, 1 to 500 characters
 * @support_phone: (nullable): where its customers call, any form
 *   venture_phone_normalize() reads
 *
 * What a new connected account is created with, so Stripe's onboarding
 * asks the owner less. The owner still confirms each on Stripe's page.
 */
typedef struct {
	const gchar *business_url, *mcc, *product_description, *support_phone;
} VentureStripeConnectPrefill;
/**
 * venture_stripe_connect_start_prefill: (skip)
 * @prefill: (nullable): the caller's prefill; each field it leaves %NULL
 *   comes from the organization record when that has one Stripe takes
 *   (its website, as HTTPS, and its phone, read in its telephony country)
 *
 * As venture_stripe_connect_start(). The prefill goes only with the
 * account made the first time; a malformed caller field is refused with
 * %VENTURE_ERROR_VALIDATION before any call, a record field Stripe would
 * refuse is left out.
 * Returns: (transfer full) (nullable): {"state","mode":"connect","url"}
 */
JsonNode *venture_stripe_connect_start_prefill(VentureDatabase *database, gint64 organization_id,
	const gchar *return_url, const gchar *refresh_url, const gchar *success_url, const gchar *cancel_url,
	const VentureStripeConnectPrefill *prefill, StripeTransport *transport, const VentureActor *actor,
	GError **error);
/**
 * venture_stripe_connect_status: (skip)
 * @database: storage
 * @organization_id: the business, administered by the caller (owner or admin)
 * @transport: (nullable): offline transport injection
 * @actor: (nullable): audit actor for a stored state change
 * @error: (out) (optional): refusal
 *
 * A business with no Stripe connection is not_connected, and pasted keys
 * are ready, whether or not stripe.connect.* is configured. A connect
 * account is read from Stripe with the platform key; charges_enabled
 * gives ready, otherwise needs_more. A changed state is stored.
 * Returns: (transfer full) (nullable): {"state":"not_connected"|"needs_more"|"ready","mode":null|"connect"|"keys"}
 */
JsonNode *venture_stripe_connect_status(VentureDatabase *database, gint64 organization_id,
	StripeTransport *transport, const VentureActor *actor, GError **error);
/**
 * venture_stripe_connect_status_off: (skip)
 * @database: storage
 * @organization_id: the business, administered by the caller (owner or admin)
 * @error: (out) (optional): refusal
 *
 * The state when the Stripe module is off: the installation takes no card
 * payments, so every business is not_connected. Asks nothing of Stripe.
 * Returns: (transfer full) (nullable): {"state":"not_connected","mode":null}
 */
JsonNode *venture_stripe_connect_status_off(VentureDatabase *database, gint64 organization_id, GError **error);
/**
 * venture_stripe_connect_webhook: (skip)
 * @database: storage
 * @raw: the unmodified request body
 * @signature: the Stripe-Signature header
 * @transport: (nullable): offline transport injection
 * @error: (out) (optional): refusal
 *
 * Verifies with the platform's Connect secret before parsing, then routes by
 * the event's account: account.updated stores the state, every other event
 * goes to that business's own service. An unknown account is ignored.
 * Returns: %TRUE when the event was handled or ignored
 */
gboolean venture_stripe_connect_webhook(VentureDatabase *database, GBytes *raw, const gchar *signature,
	StripeTransport *transport, GError **error);
#endif
/**
 * venture_stripe_connect_set_config:
 * @database: storage
 * @config: (nullable): the installation configuration holding stripe.connect.*
 *
 * Gives the Stripe services the platform keys. The context calls this.
 */
void venture_stripe_connect_set_config(VentureDatabase *database, VentureConfig *config);
/**
 * venture_stripe_service_can_checkout:
 * @self: provider
 * @invoice_id: persisted invoice
 * @error: (out) (optional): eligibility refusal
 * Returns: TRUE when the invoice can use the configured single Stripe price
 */
gboolean venture_stripe_service_can_checkout(VentureStripeService *self, gint64 invoice_id, GError **error);
/**
 * venture_stripe_service_checkout:
 * @self: provider
 * @invoice_id: invoice to pay
 * @actor: (nullable): requesting actor
 * @error: (out) (optional): refusal; %VENTURE_ERROR_CONFLICT when an open
 *   session at an amount the invoice no longer has could not be expired
 *
 * Creates or reuses the invoice's one active Checkout. An open session is
 * reused only while it is for the open balance now; otherwise it is expired
 * at Stripe and a new one opened, or, found completed at Stripe meanwhile,
 * that attempt is returned as processing and its signed completion settles
 * it or raises it for reconciliation.
 *
 * Returns: (transfer full) (nullable): stored Checkout record, including its URL
 */
VentureStripeCheckout *venture_stripe_service_checkout(VentureStripeService *self, gint64 invoice_id, const VentureActor *actor, GError **error);
/**
 * venture_stripe_service_checkout_until:
 * @self: provider
 * @invoice_id: invoice to pay
 * @deadline: checkout expiry, 30 minutes through 24 hours from creation
 * @cards_only: disallow delayed bank settlement for a short capacity hold
 * @actor: (nullable): requesting actor
 * @error: (out) (optional): refusal
 *
 * Uses the ordinary invoice Checkout reservation and idempotency path.
 * A retained reservation keeps its original payment-method policy.
 * Returns: (transfer full) (nullable): stored Checkout record
 */
VentureStripeCheckout *venture_stripe_service_checkout_until(VentureStripeService *self,
	gint64 invoice_id, GDateTime *deadline, gboolean cards_only, const VentureActor *actor, GError **error);
/**
 * venture_stripe_service_handle_webhook:
 * @self: endpoint provider
 * @raw: original bytes
 * @signature: Stripe-Signature header
 * @error: (out) (optional): signature, mismatch or settlement refusal
 * Returns: TRUE for a processed or durably ignored event, including duplicates
 */
gboolean venture_stripe_service_handle_webhook(VentureStripeService *self, GBytes *raw, const gchar *signature, GError **error);
/**
 * venture_stripe_service_retry_event:
 * @self: historically bound provider
 * @event_id: immutable previously verified event record
 * @accept_balance_change: explicitly accept allocating the original amount with any excess as customer credit
 * @actor: (nullable): finance operator attribution
 * @error: (out) (optional): authorization or accounting refusal
 *
 * Replays only retained authenticated evidence. Never changes its amount,
 * currency, account, settlement date or payment identity. Accounting period
 * and separation-of-duties rules apply to the operator's execution.
 * Returns: TRUE if settled or already handled
 */
gboolean venture_stripe_service_retry_event(VentureStripeService *self, gint64 event_id,
	gboolean accept_balance_change, const VentureActor *actor, GError **error);
/**
 * venture_stripe_service_finish_event:
 * @self: provider bound to the event's connection
 * @event_id: a retained event whose result is "verifying"
 * @actor: (nullable): attribution, normally the Stripe timer
 * @error: (out) (optional): provider or local refusal
 *
 * Finishes an authorization event that the webhook accepted without asking
 * Stripe anything: reads the provider's Setup and activates permission. A
 * failure leaves the event "verifying" with its attempt time, so the timer
 * retries it, until three days after it was received.
 * Returns: TRUE if finished or no longer waiting
 */
gboolean venture_stripe_service_finish_event(VentureStripeService *self, gint64 event_id,
	const VentureActor *actor, GError **error);
/**
 * venture_stripe_service_deferred_event_due:
 * @record: a retained "verifying" event
 * @now: the current time
 *
 * Returns: TRUE when the timer should try @record now
 */
gboolean venture_stripe_service_deferred_event_due(VentureEntity *record, GDateTime *now);
/**
 * venture_stripe_service_create_payment_link:
 * @self: active organization provider
 * @invoice_id: issued invoice
 * @base_url: trusted installation HTTPS origin
 * @expires: (nullable): expiry, default seven days and maximum thirty days
 * @actor: (nullable): finance operator attribution
 * @error: (out) (optional): refusal
 *
 * Replaces prior links after revoking their provider sessions. The bearer URL
 * is returned once in the transient url property; only its digest is stored.
 * Returns: (transfer full) (nullable): bound payment capability
 */
VentureStripePaymentLink *venture_stripe_service_create_payment_link(VentureStripeService *self,
	gint64 invoice_id, const gchar *base_url, GDateTime *expires, const VentureActor *actor, GError **error);
/**
 * venture_stripe_service_resolve_payment_link:
 * @database: repository
 * @token: complete opaque path capability
 * @now: (nullable): lookup clock, defaults to current UTC time
 * @error: (out) (optional): unavailable capability
 *
 * Checks digest in constant time, expiry, account, organization, invoice
 * revision and outstanding status. Does not contact Stripe or settle cash.
 * Returns: (transfer full) (nullable): verified capability metadata
 */
VentureStripePaymentLink *venture_stripe_service_resolve_payment_link(VentureDatabase *database,
	const gchar *token, GDateTime *now, GError **error);
/**
 * VENTURE_STRIPE_INVOICE_PAY_DAYS:
 *
 * How long the Pay now button in an invoice email stays valid: the
 * longest a payment link may live.
 */
#define VENTURE_STRIPE_INVOICE_PAY_DAYS (30)
/**
 * venture_stripe_service_invoice_pay_url:
 * @self: active organization provider
 * @invoice: the invoice being sent, as it will be sent
 * @base_url: (nullable): trusted installation HTTPS origin
 * @actor: (nullable): attribution for the link record
 * @error: (out) (optional): a failed write
 *
 * The Pay now URL for an invoice email: a new payment link for @invoice,
 * valid for %VENTURE_STRIPE_INVOICE_PAY_DAYS days, whose
 * =/pay/<token>/checkout= address opens Checkout in one click. It writes
 * inside the caller's transaction and makes no Stripe call. @actor needs
 * write access to @invoice. An invoice has one enabled link of each origin.
 * This retires only the emailed one. venture_mail_resend_invoice() calls it
 * after the invoice changes. venture_stripe_service_create_payment_link()
 * replaces a shared link and leaves the emailed one.
 *
 * Returns: (transfer full) (nullable): the bearer URL, shown only to the
 *   mail transport; %NULL with no error when Checkout cannot take the
 *   invoice or no account or origin is configured
 */
gchar *venture_stripe_service_invoice_pay_url(VentureStripeService *self, VentureEntity *invoice,
	const gchar *base_url, const VentureActor *actor, GError **error);
/**
 * venture_stripe_service_invoice_page_url:
 * @database: repository
 * @invoice: the invoice being sent, as it will be sent
 * @base_url: (nullable): trusted installation HTTPS origin
 * @actor: (nullable): attribution for the link record
 * @error: (out) (optional): a failed read or write
 *
 * The customer's invoice page for an invoice email when no payment account
 * can take the invoice: the same emailed capability as
 * venture_stripe_service_invoice_pay_url(), valid for
 * %VENTURE_STRIPE_INVOICE_PAY_DAYS days, but bound to no account
 * (connection-id 0). Its =/pay/<token>= page shows the invoice, and offers
 * Pay once the organization has an account that can take it. It retires
 * the invoice's earlier emailed link and writes inside the caller's
 * transaction. @actor needs write access to @invoice.
 *
 * Returns: (transfer full) (nullable): the bearer URL, shown only to the
 *   mail transport; %NULL with no error when the payment link module is
 *   off, no public origin is set, or the invoice is not open with a
 *   positive balance
 */
gchar *venture_stripe_service_invoice_page_url(VentureDatabase *database, VentureEntity *invoice,
	const gchar *base_url, const VentureActor *actor, GError **error);
/**
 * venture_stripe_service_payment_link_closed:
 * @database: repository
 * @token: complete opaque path capability
 * @now: (nullable): lookup clock, defaults to current UTC time
 *
 * Why an authentic link cannot be paid, when the answer is safe to give
 * its holder: its invoice is paid, or it was voided.
 *
 * Returns: (nullable): "paid", "void", or %NULL for every other case,
 *   including a link that does not authenticate
 */
const gchar *venture_stripe_service_payment_link_closed(VentureDatabase *database,
	const gchar *token, GDateTime *now);
/**
 * venture_stripe_service_payment_link_replaced:
 * @database: repository
 * @token: complete opaque path capability
 * @now: (nullable): lookup clock, defaults to current UTC time
 *
 * The business to name when an emailed Pay now link was retired because
 * the invoice changed. The digest must match, the link must be an
 * unexpired, not-deleted =email= link that is disabled, and the invoice
 * must not be paid or void. Every other token, including a still-enabled
 * link whose invoice version moved, an expired link, a disabled shared
 * link, and a bad token, is %NULL so the caller keeps its usual refusal.
 *
 * Returns: (transfer full) (nullable): the organization's name, or an
 *   empty string when it has none; %NULL when this is not that case
 */
gchar *venture_stripe_service_payment_link_replaced(VentureDatabase *database,
	const gchar *token, GDateTime *now);
/**
 * venture_stripe_service_pay_link:
 * @self: active provider for the verified link organization
 * @token: opaque payment capability
 * @now: (nullable): current lookup clock
 * @error: (out) (optional): refusal
 *
 * Creates or reuses one durable Checkout; the provider deadline cannot outlive
 * this link. Processing bank payments remain pending without a new collection.
 * An open session at an amount the invoice no longer has is retired as
 * venture_stripe_service_checkout() does; @error is then
 * %VENTURE_ERROR_CONFLICT when it could not be.
 * Returns: (transfer full) (nullable): provider Checkout metadata
 */
VentureStripeCheckout *venture_stripe_service_pay_link(VentureStripeService *self,
	const gchar *token, GDateTime *now, GError **error);
/**
 * venture_stripe_service_revoke_payment_link:
 * @self: provider retaining the link's exact historical binding
 * @link_id: owned link to revoke
 * @actor: (nullable): finance operator attribution
 * @error: (out) (optional): provider expiry or authorization refusal
 *
 * Revokes locally before expiring an open remote session. A transport failure
 * retains the blocked attempt and can be retried. Already processing bank
 * payments cannot be cancelled here; their authenticated callbacks still run.
 * Returns: TRUE when revocation and any necessary expiry completed
 */
gboolean venture_stripe_service_revoke_payment_link(VentureStripeService *self,
	gint64 link_id, const VentureActor *actor, GError **error);
/**
 * venture_stripe_actions_register:
 * @database: repository owning generic actions
 *
 * Registers finance-checked payment link creation, revocation and event replay.
 */
void venture_stripe_actions_register(VentureDatabase *database);
/**
 * venture_stripe_actions_set_context:
 * @database: repository
 * @context: installation configuration owner, weakly retained
 *
 * Supplies the trusted installation origin and explicit offline test service.
 */
void venture_stripe_actions_set_context(VentureDatabase *database, VentureContext *context);
/**
 * venture_stripe_save_owned: (skip)
 * @database: storage
 * @entity: service-owned evidence
 * @actor: (nullable): actor
 * @error: (out) (optional): save error
 * Returns: TRUE on success; private service write boundary
 */
gboolean venture_stripe_save_owned(VentureDatabase *database, VentureEntity *entity, const VentureActor *actor, GError **error);
/**
 * venture_stripe_service_record_payout:
 * @self: provider
 * @provider_id: processor payout identifier
 * @date: bank effective date
 * @gross: customer receipts in the batch
 * @fees: processor fees, never revenue
 * @net: amount expected on the bank statement
 * @cash_account_id: destination cash account
 * @actor: (nullable): audit actor
 * @error: (out) (optional): refusal
 * Returns: (transfer full) (nullable): stored payout
 */
VentureProcessorPayout *venture_stripe_service_record_payout(VentureStripeService *self, const gchar *provider_id,
	GDateTime *date, const VentureMoney *gross, const VentureMoney *fees, const VentureMoney *net,
	gint64 cash_account_id, const VentureActor *actor, GError **error);
/**
 * venture_stripe_service_link_payout_item:
 * @self: provider
 * @payout_id: stored payout
 * @payment_id: settled receipt
 * @amount: gross amount for that receipt
 * @actor: (nullable): audit actor
 * @error: (out) (optional): refusal
 * Returns: TRUE when the item is retained
 */
gboolean venture_stripe_service_link_payout_item(VentureStripeService *self, gint64 payout_id, gint64 payment_id,
	const VentureMoney *amount, const VentureActor *actor, GError **error);
/**
 * venture_stripe_service_open_dispute:
 * @self: provider
 * @provider_id: processor dispute identifier
 * @payment_id: settled receipt
 * @date: hold date
 * @amount: disputed amount
 * @actor: (nullable): audit actor
 * @error: (out) (optional): refusal
 * Returns: (transfer full) (nullable): stored dispute
 */
VentureProcessorDispute *venture_stripe_service_open_dispute(VentureStripeService *self, const gchar *provider_id,
	gint64 payment_id, GDateTime *date, const VentureMoney *amount, const VentureActor *actor, GError **error);
/**
 * venture_stripe_service_refund_payment:
 * @self: Stripe service of the organization that received the payment
 * @payment_id: a payment settled through Stripe
 * @key: the provider idempotency key, stable for this refund
 * @refund_id: (out) (optional) (transfer full): the provider's refund id
 * @actor: (nullable): actor recorded on the booked refund
 * @error: return location for an error
 *
 * Refunds the payment in full, once. An existing refund for the payment intent
 * is found and kept, so a retry after a lost answer makes no second refund.
 * The refund is booked against the payment's receipt once, by refund id.
 *
 * Returns: %TRUE once the provider refund exists and is booked
 */
gboolean venture_stripe_service_refund_payment(VentureStripeService *self, gint64 payment_id, const gchar *key,
	gchar **refund_id, const VentureActor *actor, GError **error);
/**
 * venture_stripe_service_lose_chargeback:
 * @self: provider
 * @dispute_id: open dispute
 * @date: chargeback date
 * @actor: (nullable): audit actor
 * @error: (out) (optional): refusal
 * Returns: TRUE when the receipt is reversed through settlement
 */
gboolean venture_stripe_service_lose_chargeback(VentureStripeService *self, gint64 dispute_id, GDateTime *date,
	const VentureActor *actor, GError **error);
/**
 * venture_stripe_service_authorize_subscription:
 * @self: organization provider
 * @subscription_id: live Venture customer subscription
 * @limit: maximum amount authorized for each recurring invoice
 * @actor: (nullable): finance audit actor
 * @error: (out) (optional): refusal
 *
 * Reserves exact subscription terms before creating hosted Setup. The returned
 * URL is transient; only verified provider evidence can activate permission.
 * Returns: (transfer full) (nullable): pending authorization with hosted URL
 */
VentureStripeAuthorization *venture_stripe_service_authorize_subscription(VentureStripeService *self,
	gint64 subscription_id, const VentureMoney *limit, const VentureActor *actor, GError **error);
/**
 * venture_stripe_service_replace_authorization:
 * @self: organization provider
 * @subscription_id: subscription with a verified saved method
 * @actor: (nullable): finance audit actor
 * @error: (out) (optional): refusal; %VENTURE_ERROR_CONFLICT with no verified method
 *
 * Starts a card change: a second permission on the same terms, disabled
 * while its hosted Setup is open, so the method in use is still the one
 * charged. Its verification (the signed webhook or a direct read) disables
 * the old permission and enables the new one in one transaction. Asking
 * again while the Setup is open answers the same session.
 * Returns: (transfer full) (nullable): the pending change with its transient hosted URL
 */
VentureStripeAuthorization *venture_stripe_service_replace_authorization(VentureStripeService *self,
	gint64 subscription_id, const VentureActor *actor, GError **error);
/**
 * venture_stripe_service_verify_authorization:
 * @self: bound provider
 * @authorization_id: pending hosted permission
 * @actor: (nullable): finance audit actor
 * @error: (out) (optional): verification refusal
 *
 * Reads the retained session through the authenticated provider API. Only an
 * exact completed Setup and matching reusable method can activate permission.
 * Returns: TRUE when verified permission is active
 */
gboolean venture_stripe_service_verify_authorization(VentureStripeService *self,
	gint64 authorization_id, const VentureActor *actor, GError **error);
/**
 * venture_stripe_service_revoke_authorization:
 * @self: bound provider
 * @authorization_id: permission to disable
 * @actor: (nullable): finance audit actor
 * @error: (out) (optional): refusal
 *
 * Stops future collection. Existing processing payments retain their evidence
 * and settle through their historical account; this is not bank cancellation.
 * Returns: TRUE when permission is disabled
 */
gboolean venture_stripe_service_revoke_authorization(VentureStripeService *self,
	gint64 authorization_id, const VentureActor *actor, GError **error);
/**
 * venture_stripe_service_collect_invoice:
 * @self: organization provider
 * @invoice_id: ordinary invoice generated by Venture billing
 * @actor: (nullable): finance audit actor
 * @error: (out) (optional): refusal or uncertain provider outcome
 *
 * Reserves one invoice-wide attempt, creates a controlled provider invoice and
 * requests payment with verified reusable permission. HTTP success posts no cash.
 * Returns: (transfer full) (nullable): durable automatic collection attempt
 */
VentureStripeCheckout *venture_stripe_service_collect_invoice(VentureStripeService *self,
	gint64 invoice_id, const VentureActor *actor, GError **error);
/**
 * venture_stripe_service_cancel_collection:
 * @self: historical organization provider
 * @checkout_id: automatic collection attempt
 * @actor: (nullable): finance audit actor
 * @error: (out) (optional): refusal or uncertain cancellation
 *
 * Confirms unpaid draft deletion or invoice voiding through the provider.
 * Processing or settled funds cannot be cancelled through this operation.
 * Manual cancellation stops automatic retries for this authorization/invoice.
 * Returns: TRUE when the retained attempt can no longer collect
 */
gboolean venture_stripe_service_cancel_collection(VentureStripeService *self,
	gint64 checkout_id, const VentureActor *actor, GError **error);
/**
 * venture_stripe_service_retry_collection:
 * @self: the organization collection service
 * @checkout_id: the failed automatic attempt
 * @now: explicit scheduling clock; never a cash settlement date
 * @actor: (nullable): audit actor
 * @error: (out) (optional): error location
 *
 * Confirms the old provider invoice is cancelled before reserving a new one.
 * Retries wait one day and stop after three attempts per authorization.
 * Returns: (transfer full): the new or already pending collection, or NULL
 */
VentureStripeCheckout *venture_stripe_service_retry_collection(VentureStripeService *self,
	gint64 checkout_id, GDateTime *now, const VentureActor *actor, GError **error);
/**
 * venture_stripe_service_collect_due:
 * @self: the organization collection service
 * @now: explicit scheduling clock, never the settlement date
 * @limit: maximum authorizations to examine, from 1 to 100
 * @actor: (nullable): audit actor
 * @error: (out) (optional): error location
 *
 * Advances at most one renewal and one collection per verified permission.
 * A durable next-check clock distributes work across subsequent calls. Individual
 * operational failures remain on the permission and processor exception records.
 * Returns: number examined, or -1 for a sweep-level failure
 */
gint venture_stripe_service_collect_due(VentureStripeService *self, GDateTime *now,
	guint limit, const VentureActor *actor, GError **error);
/**
 * venture_stripe_service_reconcile_collection:
 * @self: the original account service
 * @checkout_id: retained automatic reservation
 * @provider_invoice_id: candidate invoice from the provider's dashboard
 * @actor: (nullable): audit actor
 * @error: (out) (optional): error location
 *
 * Reads the invoice and validates its immutable opaque correlation before
 * linking an uncertain creation response. It never records a cash receipt.
 * Returns: (transfer full): retained reconciled reservation, or NULL
 */
VentureStripeCheckout *venture_stripe_service_reconcile_collection(VentureStripeService *self,
	gint64 checkout_id, const gchar *provider_invoice_id, const VentureActor *actor, GError **error);
/**
 * venture_stripe_collection_start:
 * @context: owning application context
 *
 * Installs an idle main-context collection timer. Only verified enabled
 * organization authorizations opt in; module and connection switches stay live.
 */
void venture_stripe_collection_start(VentureContext *context);
/**
 * venture_stripe_collection_stop:
 * @context: owning application context
 *
 * Removes the collection timer before server shutdown.
 */
void venture_stripe_collection_stop(VentureContext *context);
G_END_DECLS
#endif
