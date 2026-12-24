/*
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef VENTURE_POSTING_SERVICE_H
#define VENTURE_POSTING_SERVICE_H
#if !defined(VENTURE_INSIDE) && !defined(VENTURE_COMPILATION)
#error "Only <venture.h> can be included directly."
#endif
G_BEGIN_DECLS

#define VENTURE_TYPE_POSTING_SERVICE (venture_posting_service_get_type())
G_DECLARE_FINAL_TYPE(VenturePostingService, venture_posting_service,
	VENTURE, POSTING_SERVICE, GObject)

/**
 * venture_database_get_posting_service:
 * @database: owning database
 * Returns: (transfer none): the database's single posting service
 */
VenturePostingService *venture_database_get_posting_service(VentureDatabase *database);
/**
 * venture_context_get_posting_service:
 * @context: application context
 * Returns: (transfer none) (nullable): service, or NULL when ledger is disabled
 */
VenturePostingService *venture_context_get_posting_service(VentureContext *context);
/**
 * venture_posting_service_get_rules:
 * @self: posting service
 * Returns: (transfer none): plugin-extensible rules, including the built-ins
 */
VenturePostingRuleRegistry *venture_posting_service_get_rules(VenturePostingService *self);
/**
 * venture_posting_service_post:
 * @self: posting service
 * @journal: unsaved header or an existing draft (never modified by this call)
 * @lines: (element-type VentureJournalLine) (nullable): unsaved lines for a new
 *   header; NULL posts all saved lines of an existing draft
 * @exchange_policy: (nullable): required for mixed original currencies
 * @actor: (nullable): audit attribution
 * @error: (out) (optional): refusal or storage error
 *
 * Joins an enclosing database transaction. The caller must roll it back on
 * failure. Inputs are untouched even when persistence fails. A repeated post
 * of a saved journal is a conflict; document-rule posts also reject duplicates.
 *
 * Returns: (transfer full) (nullable): posted header, or NULL on failure
 */
VentureJournal *venture_posting_service_post(VenturePostingService *self,
	VentureJournal *journal, GPtrArray *lines, VentureExchangePolicy *exchange_policy,
	const VentureActor *actor, GError **error);
/**
 * venture_posting_service_post_entries:
 * @self: the database's canonical posting service
 * @entries: (element-type VentureLedgerEntry): unsaved entry-shaped inputs
 * @exchange_policy: (nullable): explicit valuation policy for mixed currencies
 * @actor: (nullable): audit attribution
 * @error: (out) (optional): refusal or storage error
 *
 * Integration adapter for modules using venture_database_save_ledger_transaction().
 * All entries must share a nonempty transaction-id, organization, source type/id
 * and accounting date. The first amount chooses the book currency. Missing source
 * linkage means a manual journal against the organization; missing dates mean now.
 * A repeated transaction-id within an organization is refused, including after
 * reversal. Inputs stay untouched. This translates then calls the single post
 * service; it does not write ledger rows independently.
 *
 * Returns: TRUE if the journal was posted into the enclosing transaction
 */
gboolean venture_posting_service_post_entries(VenturePostingService *self,
	GPtrArray *entries, VentureExchangePolicy *exchange_policy,
	const VentureActor *actor, GError **error);
/**
 * venture_posting_service_post_document:
 * @self: posting service
 * @rule_name: registered rule key
 * @source: persisted source document
 * @actor: (nullable): audit attribution
 * @error: (out) (optional): error location
 * Returns: (transfer full) (nullable): posted journal
 */
VentureJournal *venture_posting_service_post_document(VenturePostingService *self,
	const gchar *rule_name, VentureEntity *source, const VentureActor *actor, GError **error);

/**
 * VentureLedgerPostableFunc:
 * @entity: one version of a registered source record: the one being saved,
 *   the stored one before it, or the one the save wrote
 * @user_data: the data given at registration
 *
 * Whether this version of the record belongs in the books at all. It is
 * asked of several versions on one save, so it must answer from the record
 * alone: never read the database, never write anything, never depend on
 * the clock. A version that is postable may still post nothing, when its
 * rule builds no lines.
 *
 * Returns: %TRUE when this version posts
 */
typedef gboolean (*VentureLedgerPostableFunc)(VentureEntity *entity, gpointer user_data);

/**
 * venture_ledger_register_source_type:
 * @database: the database whose saves post
 * @type: a #VentureEntity type; its subtypes match too, unless one of
 *   them is registered itself (the most derived registration wins)
 * @rule_name: the posting rule, looked up by name in the service's rule
 *   registry on every save, so a plugin that replaces the rule replaces
 *   what the save posts; journals carry it as `rule-name`
 * @postable: (scope notified) (nullable) (closure user_data) (destroy destroy): whether a version posts; %NULL
 *   means every version does
 * @date_property: (nullable): a #GDateTime property of @type giving the
 *   accounting date; when %NULL, or unset on a record, the record's
 *   creation time is the stable date
 * @flags: what a save that stops the record posting does
 * @user_data: passed to @postable
 * @destroy: (nullable): frees @user_data when the database goes
 *
 * Makes every save of @type, through any door, a posting: the record and
 * its journals are written in one transaction, a save whose figures did
 * not move posts nothing, a financial change reverses what the record
 * posted under @rule_name and posts the new version, and a version that
 * stops posting (@postable %FALSE, or its rule builds no lines) has its
 * journals reversed and its memo holding movements cleared -- unless
 * @flags carries %VENTURE_LEDGER_SOURCE_REFUSE_UNPOST, which refuses that
 * save instead. Sale and expense are registered this way when the posting
 * service is made.
 *
 * The rule is built for both the stored version and the new one to decide
 * whether anything changed, so it must be pure: the same record gives the
 * same lines, and anything it writes (an account found or made on first
 * use) must be idempotent.
 *
 * Register once per database, at install time; a module that installs on
 * every context guards with venture_ledger_lookup_source_type(). On
 * failure @destroy is not called and @user_data stays the caller's.
 *
 * Returns: %TRUE when registered; %FALSE with %VENTURE_ERROR_ALREADY_EXISTS
 *   for a type registered already, or %VENTURE_ERROR_INVALID_ARGUMENT for
 *   a type that is not a record, an empty rule name or a date property
 *   that is not a date-time of @type
 */
gboolean venture_ledger_register_source_type(VentureDatabase *database, GType type,
	const gchar *rule_name, VentureLedgerPostableFunc postable, const gchar *date_property,
	VentureLedgerSourceFlags flags, gpointer user_data, GDestroyNotify destroy, GError **error);

/**
 * venture_ledger_lookup_source_type:
 * @database: the database
 * @type: a record type
 *
 * Which registration a save of @type would post through: @type's own, or
 * its nearest registered ancestor's.
 *
 * Returns: (transfer none) (nullable): the rule name, or %NULL when saves
 *   of @type never post
 */
const gchar *venture_ledger_lookup_source_type(VentureDatabase *database, GType type);

/**
 * venture_ledger_postable_when_set:
 * @entity: a record
 * @property_name: (type utf8): the name of a string, boxed or object
 *   property of @entity, usually a static string
 *
 * A #VentureLedgerPostableFunc for the common case: the record posts once
 * the property is set. Sale (`gross`) and expense (`amount`) use it. A
 * property the record does not have is never set.
 *
 * Returns: %TRUE when the property holds a value
 */
gboolean venture_ledger_postable_when_set(VentureEntity *entity, gpointer property_name);
/**
 * venture_posting_service_book_currency:
 * @self: posting service
 * @organization_id: legal entity
 * @error: (out) (optional): the organization does not exist
 *
 * The organization's book currency: its default currency, or the install's
 * when it names none. Every automatic journal is anchored on it.
 *
 * Returns: (transfer full) (nullable): the currency code
 */
gchar *venture_posting_service_book_currency(VenturePostingService *self,
	gint64 organization_id, GError **error);
/**
 * venture_database_get_book_currency:
 * @database: owning database
 * @organization_id: legal entity, or 0 when there is none
 *
 * The currency an amount that names none is in, for every writer and
 * report that has to pick one: @organization_id's book currency
 * (venture_posting_service_book_currency()), or the install's default
 * (venture_money_get_default_currency()) when there is no organization or
 * it cannot be read. Never a literal "USD": that turned a gold or euro
 * organization's missing currency into dollars.
 *
 * Returns: (transfer full): the currency code, never %NULL
 */
gchar *venture_database_get_book_currency(VentureDatabase *database,
	gint64 organization_id);
/**
 * venture_posting_service_route_currency:
 * @self: posting service
 * @organization_id: legal entity posting the amount
 * @currency: the amount's currency
 * @when: (nullable): accounting date, now when %NULL
 * @route: (out) (optional): where the amount goes
 * @book_currency: (out) (optional) (transfer full): the organization's book currency
 * @error: (out) (optional): storage error, or an invalid code
 *
 * The one place the ledger decides what an amount in @currency does when
 * @organization_id posts it on @when. Memo currencies are never posted; the
 * book currency is posted as it is; a separate-book currency (or any
 * currency when the book currency itself is kept separate) goes to a
 * journal of its own; a valued currency is converted into the book
 * currency when the organization's exchange-rate table has a rate on
 * @when, and otherwise also keeps a journal of its own -- a rate is never
 * invented. Reports, holdings and inventory ask this rather than repeating
 * the rule.
 *
 * Returns: %TRUE if @route was answered
 */
gboolean venture_posting_service_route_currency(VenturePostingService *self,
	gint64 organization_id, const gchar *currency, GDateTime *when,
	VentureBookRoute *route, gchar **book_currency, GError **error);
/**
 * venture_posting_service_book_label:
 * @self: posting service
 * @organization_id: legal entity whose books are being read
 * @currency: the currency of one section of those books
 * @when: (nullable): the date the section is read at, now when %NULL
 * @error: (out) (optional): storage error, or an invalid code
 *
 * How a statement names a section of an organization's books, from the
 * same rule venture_posting_service_route_currency() applies: "Book
 * currency: GOLD" for the book currency, "Separate book: TICKET" for a
 * currency kept apart by its treatment, "Own book: EUR (no rate to GOLD)"
 * for a valued currency that had no rate, and "Own book: EUR (posted
 * before a rate to GOLD)" when a rate exists now but the section holds
 * journals posted without one. A memo currency posts nothing, so its
 * label ("Memo: X (posted before it was memo)") is only ever read for
 * journals older than the treatment. Converted amounts are already in the
 * book-currency section and never get a section of their own.
 *
 * Returns: (transfer full) (nullable): the label, or %NULL on error
 */
gchar *venture_posting_service_book_label(VenturePostingService *self,
	gint64 organization_id, const gchar *currency, GDateTime *when, GError **error);
/**
 * venture_posting_service_post_by_currency:
 * @self: posting service
 * @header: unsaved header: organization, date, source, memo, rule name and
 *   an optional posting key; its currency is ignored
 * @lines: (element-type VentureJournalLine): unsaved lines, in any currencies
 * @actor: (nullable): audit attribution
 * @error: (out) (optional): refusal or storage error
 *
 * Posts @lines by the rule venture_posting_service_route_currency()
 * decides, in one transaction: book-currency and converted lines in one
 * journal valued by the organization's exchange-rate table, each
 * separate-book (or rate-less) currency in a balanced journal of its own,
 * memo lines not at all. When the lines land in more than one journal,
 * each is balanced through the currency clearing account in its own
 * currency; a single journal must balance by itself. Every journal shares
 * the header's source; the first keeps the posting key and the others add
 * ":CODE" to it. A caller with lines in several currencies -- an issue that
 * consumed cost in two -- passes them all in one call.
 *
 * Returns: (transfer full) (element-type VentureJournal) (nullable): the
 *   posted journals, book journal first; empty when every line was memo
 */
GPtrArray *venture_posting_service_post_by_currency(VenturePostingService *self,
	VentureJournal *header, GPtrArray *lines, const VentureActor *actor, GError **error);
/**
 * venture_posting_service_post_by_currency_full:
 * @self: posting service
 * @header: as for venture_posting_service_post_by_currency()
 * @lines: (element-type VentureJournalLine): as for venture_posting_service_post_by_currency()
 * @replace_memo: %TRUE when @header's source, rule and organization name a
 *   document whose earlier memo movements these lines replace (a re-saved
 *   sale); %FALSE appends (each session yield, each transfer is new)
 * @actor: (nullable): audit attribution
 * @out_movements: (out) (optional) (transfer full) (element-type VentureHoldingTxn):
 *   the holding movements written for memo lines, oldest first
 * @error: (out) (optional): refusal or storage error
 *
 * venture_posting_service_post_by_currency(), which calls this with
 * @replace_memo %FALSE, and additionally hands back the memo movements. A
 * memo line whose account carries a location is a holding's movement: it
 * is written as a `holding_txn` in the same transaction (see
 * venture_holdings_record_memo()). Other memo lines are dropped, as before.
 *
 * Returns: (transfer full) (element-type VentureJournal) (nullable): the
 *   posted journals, book journal first; empty when every line was memo
 */
GPtrArray *venture_posting_service_post_by_currency_full(VenturePostingService *self,
	VentureJournal *header, GPtrArray *lines, gboolean replace_memo, const VentureActor *actor,
	GPtrArray **out_movements, GError **error);
/**
 * venture_posting_service_find_source:
 * @self: posting service
 * @source_type: registered source record type
 * @source_id: source identifier
 * @organization_id: exact owning legal entity
 * @error: (out) (optional): error location
 * Returns: (transfer full) (element-type VentureJournal) (nullable): all journals,
 *   including drafts and reversals, ordered by id
 */
GPtrArray *venture_posting_service_find_source(VenturePostingService *self,
	const gchar *source_type, gint64 source_id, gint64 organization_id, GError **error);
/**
 * venture_posting_service_source_has_reversal:
 * @self: posting service
 * @source_type: registered source record type
 * @source_id: source identifier
 * @organization_id: exact owning legal entity
 * @error: (out) (optional): error location
 *
 * True when a reversing journal exists for the source. Cutover rollback
 * reverses credit postings this way; the remaining balance must then be
 * treated as consumed so the credit cannot be allocated again.
 * Returns: TRUE if a reversal is on file
 */
gboolean venture_posting_service_source_has_reversal(VenturePostingService *self,
	const gchar *source_type, gint64 source_id, gint64 organization_id, GError **error);
/**
 * venture_posting_service_reverse:
 * @self: posting service
 * @journal_id: original posted journal
 * @when: correction's accounting date
 * @memo: reason for correction
 * @actor: (nullable): audit attribution
 * @error: (out) (optional): error location
 * Returns: (transfer full) (nullable): posted reversing journal
 */
VentureJournal *venture_posting_service_reverse(VenturePostingService *self,
	gint64 journal_id, GDateTime *when, const gchar *memo,
	const VentureActor *actor, GError **error);
/**
 * venture_posting_service_is_date_postable:
 * @self: posting service
 * @organization_id: exact legal entity
 * @when: accounting date
 * @error: (out) (optional): veto error
 *
 * Emits date-postable. Period modules connect here; ledger defines no periods.
 * Returns: TRUE unless a handler vetoes
 */
gboolean venture_posting_service_is_date_postable(VenturePostingService *self,
	gint64 organization_id, GDateTime *when, GError **error);
/**
 * venture_posting_service_account_balance:
 * @self: posting service
 * @account_id: chart account
 * @organization_id: exact legal entity (no descendant consolidation)
 * @currency: book currency
 * @as_of: inclusive accounting timestamp
 * @error: (out) (optional): error location
 *
 * Debits are positive, credits negative. Reversed originals remain posted
 * evidence; their reversing journals take effect on their own dates.
 * Tax-book journals are never counted, as in the statements.
 * Returns: (transfer full) (nullable): exact signed balance
 */
VentureMoney *venture_posting_service_account_balance(VenturePostingService *self,
	gint64 account_id, gint64 organization_id, const gchar *currency,
	GDateTime *as_of, GError **error);
/**
 * venture_posting_service_account_balances:
 * @self: posting service
 * @organization_id: exact legal entity (no descendant consolidation)
 * @currency: book currency
 * @as_of: inclusive accounting timestamp
 * @error: (out) (optional): error location
 *
 * Every account's balance at once, each exactly what
 * venture_posting_service_account_balance() returns for it, read in one
 * pass over the organization's journals rather than one pass per account.
 * An account no counted line touches is absent: its balance is zero.
 * Returns: (transfer full) (nullable) (element-type gint64 VentureMoney):
 *   account id to its signed balance
 */
GHashTable *venture_posting_service_account_balances(VenturePostingService *self,
	gint64 organization_id, const gchar *currency, GDateTime *as_of, GError **error);

G_END_DECLS
#endif
