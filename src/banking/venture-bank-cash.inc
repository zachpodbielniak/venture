/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * One movement of cash, whatever record speaks for it.
 *
 * A customer's receipt is a payment, the sales the settlement service
 * projects from its allocations, and the journal it posted: up to three
 * records of the same money, and each of them could be matched to a bank
 * line of its own. The same goes for a refund and its cash adjustment, a
 * bill payment and the expenses its bill lines became, and an adjustment
 * match and the journal it wrote. A CashIndex says which records are the
 * same cash and how much of it the bank has cleared.
 *
 * Keys are "type:id". A journal answers to the key of the document that
 * posted it. A transfer moves cash in two bank accounts and appears on two
 * statements, so its key, and that of any other journal, names the ledger
 * account of the side as well: "bank_transfer:7@12".
 */

/* A match, as the index sees it. */
typedef struct
{
	gchar *key;
	VentureMoney *amount;
	GDateTime *cleared;
} CashUse;

typedef struct
{
	VentureDatabase *database;
	gint64 org;
	GHashTable *parent;	/* key to the key it was joined to */
	GHashTable *derived;	/* keys that repeat another record's cash */
	GHashTable *sources;	/* the documents whose cash is the family's */
	GHashTable *records;	/* "type:id" to record, read once */
	GHashTable *seen;	/* the matches already in uses */
	GPtrArray *uses;
	gboolean joined;
} CashIndex;

static void
cash_use_free(gpointer data)
{
	CashUse *use = data;
	g_free(use->key);
	venture_money_free(use->amount);
	g_clear_pointer(&use->cleared, g_date_time_unref);
	g_free(use);
}

static void
cash_index_free(CashIndex *index)
{
	g_hash_table_unref(index->parent);
	g_hash_table_unref(index->derived);
	g_hash_table_unref(index->sources);
	g_hash_table_unref(index->records);
	g_hash_table_unref(index->seen);
	g_ptr_array_unref(index->uses);
	g_free(index);
}
G_DEFINE_AUTOPTR_CLEANUP_FUNC(CashIndex, cash_index_free)

static CashIndex *
cash_index_new(VentureDatabase *database, gint64 org)
{
	CashIndex *index = g_new0(CashIndex, 1);
	index->database = database;
	index->org = org;
	index->parent = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	index->derived = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	index->sources = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	index->records = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	index->seen = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
	index->uses = g_ptr_array_new_with_free_func(cash_use_free);
	return index;
}

static gchar *
cash_id_key(const gchar *type, gint64 id)
{
	return g_strdup_printf("%s:%" G_GINT64_FORMAT, type, id);
}

/* A record by type and id, deleted or not; NULL without an error when there
 * is none or its module is off. */
static VentureEntity *
cash_record(CashIndex *index, const gchar *type, gint64 id, GError **error)
{
	g_autofree gchar *key = cash_id_key(type, id);
	GType gtype = venture_entity_registry_lookup(venture_entity_registry_get_default(), type);
	VentureEntity *found = g_hash_table_lookup(index->records, key);
	if (found != NULL || gtype == G_TYPE_INVALID || id <= 0) return found;
	found = venture_database_get(index->database, gtype, id, error);
	if (found != NULL) g_hash_table_insert(index->records, g_steal_pointer(&key), found);
	return found;
}

/* Reads many records of one type in batches, for cash_record() to find. */
static gboolean
cash_preload(CashIndex *index, const gchar *type, GPtrArray *ids, GError **error)
{
	GType gtype = venture_entity_registry_lookup(venture_entity_registry_get_default(), type);
	guint start, i;
	if (gtype == G_TYPE_INVALID) return TRUE;
	for (start = 0; start < ids->len; start += 500)
	{
		g_autoptr(VentureQuery) query = venture_query_new(gtype);
		g_autoptr(GPtrArray) batch = g_ptr_array_new();
		g_autoptr(GPtrArray) found = NULL;
		for (i = start; i < ids->len && i < start + 500; i++)
			g_ptr_array_add(batch, g_ptr_array_index(ids, i));
		venture_query_set_limit(query, 0);
		venture_query_set_include_deleted(query, TRUE);
		if (!venture_query_add_filter(query, "id", VENTURE_FILTER_OP_IN, batch, error)) return FALSE;
		found = venture_database_find(index->database, query, error);
		if (found == NULL) return FALSE;
		for (i = 0; i < found->len; i++)
			g_hash_table_insert(index->records,
				cash_id_key(type, venture_entity_get_id(g_ptr_array_index(found, i))),
				g_object_ref(g_ptr_array_index(found, i)));
	}
	return TRUE;
}

static const gchar *
cash_root(CashIndex *index, const gchar *key)
{
	const gchar *up;
	while ((up = g_hash_table_lookup(index->parent, key)) != NULL) key = up;
	return key;
}

/* @derived repeats cash of the document @source. */
static void
cash_join(CashIndex *index, const gchar *source, const gchar *derived)
{
	const gchar *a = cash_root(index, source), *b = cash_root(index, derived);
	g_hash_table_add(index->sources, g_strdup(source));
	g_hash_table_add(index->derived, g_strdup(derived));
	if (strcmp(a, b)) g_hash_table_insert(index->parent, g_strdup(b), g_strdup(a));
}

static GPtrArray *
cash_rows(CashIndex *index, const gchar *type, const gchar *field, gint64 id, GError **error)
{
	GType gtype = venture_entity_registry_lookup(venture_entity_registry_get_default(), type);
	if (gtype == G_TYPE_INVALID) return g_ptr_array_new_with_free_func(g_object_unref);
	return rows(index->database, gtype, index->org, field, id, error);
}

/* The payment behind an allocation: its own, or that of the deposit it
 * applied. 0 for a credit note, which is no cash. */
static gboolean
cash_allocation_payment(CashIndex *index, VentureEntity *allocation, const gchar *credit_type, gint64 *payment, GError **error)
{
	VentureEntity *credit;
	g_autoptr(GError) local = NULL;
	*payment = number(allocation, "payment-id");
	if (*payment != 0 || number(allocation, "credit-id") == 0) return TRUE;
	credit = cash_record(index, credit_type, number(allocation, "credit-id"), &local);
	if (local != NULL) { g_propagate_error(error, g_steal_pointer(&local)); return FALSE; }
	if (credit != NULL) *payment = number(credit, "payment-id");
	return TRUE;
}

/* Joins the projections of the receivables and payables services to the
 * payments and refunds they repeat. Read once, when first asked for. */
static gboolean
cash_join_projections(CashIndex *index, GError **error)
{
	g_autoptr(GPtrArray) allocations = NULL, refunds = NULL, bill_allocations = NULL, expenses = NULL;
	g_autoptr(GHashTable) by_uuid = g_hash_table_new(g_str_hash, g_str_equal);
	guint i, j;
	if (index->joined) return TRUE;
	allocations = cash_rows(index, "payment_allocation", NULL, 0, error);
	if (allocations == NULL) return FALSE;
	for (i = 0; i < allocations->len; i++)
	{
		VentureEntity *allocation = g_ptr_array_index(allocations, i);
		gint64 payment = 0, sale = number(allocation, "sale-id");
		if (sale == 0) continue;
		if (!cash_allocation_payment(index, allocation, "customer_credit", &payment, error)) return FALSE;
		if (payment > 0)
		{
			g_autofree gchar *source = cash_id_key("payment", payment);
			g_autofree gchar *key = cash_id_key("sale", sale);
			cash_join(index, source, key);
		}
	}
	refunds = cash_rows(index, "refund", NULL, 0, error);
	if (refunds == NULL) return FALSE;
	for (i = 0; i < refunds->len; i++)
	{
		VentureEntity *refund = g_ptr_array_index(refunds, i);
		g_autofree gchar *source = cash_id_key("refund", venture_entity_get_id(refund));
		g_autofree gchar *key = cash_id_key("sale", number(refund, "sale-id"));
		if (number(refund, "sale-id") > 0) cash_join(index, source, key);
	}
	bill_allocations = cash_rows(index, "bill_payment_allocation", NULL, 0, error);
	if (bill_allocations == NULL) return FALSE;
	if (bill_allocations->len > 0)
	{
		g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_EXPENSE);
		venture_query_set_organization(query, index->org);
		venture_query_set_limit(query, 0);
		if (!venture_query_add_filter_string(query, "external-id", VENTURE_FILTER_OP_LIKE, "bill_%", error)) return FALSE;
		expenses = venture_database_find(index->database, query, error);
		if (expenses == NULL) return FALSE;
	}
	for (i = 0; i < bill_allocations->len; i++)
		g_hash_table_insert(by_uuid, (gpointer)venture_entity_get_uuid(g_ptr_array_index(bill_allocations, i)),
			g_ptr_array_index(bill_allocations, i));
	for (i = 0; expenses != NULL && i < expenses->len; i++)
	{
		VentureEntity *expense = g_ptr_array_index(expenses, i);
		g_autofree gchar *external = NULL, *key = cash_id_key("expense", venture_entity_get_id(expense));
		g_auto(GStrv) parts = NULL;
		g_object_get(expense, "external-id", &external, NULL);
		parts = g_strsplit(external != NULL ? external : "", ":", -1);
		if (!g_strcmp0(parts[0], "bill_cash") && !g_strcmp0(parts[1], "bill_payment_allocation") && parts[2] != NULL)
		{
			VentureEntity *allocation = g_hash_table_lookup(by_uuid, parts[2]);
			gint64 payment = 0;
			if (allocation != NULL && !cash_allocation_payment(index, allocation, "vendor_credit", &payment, error)) return FALSE;
			if (payment > 0)
			{
				g_autofree gchar *source = cash_id_key("bill_payment", payment);
				cash_join(index, source, key);
			}
		}
		else if (!g_strcmp0(parts[0], "bill_line") && parts[1] != NULL)
		{
			/* The expense of a whole bill line carries every payment the
			 * bill had when it was made: those of its own date. */
			g_autoptr(GError) local = NULL;
			g_autoptr(VentureEntity) line = venture_database_get_by_uuid(index->database, VENTURE_TYPE_VENDOR_BILL_LINE, parts[1], &local);
			g_autoptr(GDateTime) when = NULL;
			if (local != NULL) { g_propagate_error(error, g_steal_pointer(&local)); return FALSE; }
			g_object_get(expense, "occurred-at", &when, NULL);
			for (j = 0; line != NULL && j < bill_allocations->len; j++)
			{
				VentureEntity *allocation = g_ptr_array_index(bill_allocations, j);
				g_autoptr(GDateTime) applied = NULL;
				gint64 payment = 0;
				if (number(allocation, "bill-id") != number(line, "bill-id")) continue;
				g_object_get(allocation, "date", &applied, NULL);
				if (when == NULL || applied == NULL || !g_date_time_equal(when, applied)) continue;
				if (!cash_allocation_payment(index, allocation, "vendor_credit", &payment, error)) return FALSE;
				if (payment > 0)
				{
					g_autofree gchar *source = cash_id_key("bill_payment", payment);
					cash_join(index, source, key);
				}
			}
		}
	}
	index->joined = TRUE;
	return TRUE;
}

/* Documents whose journal is the document's own cash. */
static gboolean
cash_journal_document(const gchar *type)
{
	static const gchar *const documents[] = { "sale", "expense", "payment", "refund", "vendor_bill_payment",
		"bill_payment", "processor_payout", "bank_match", NULL };
	return type != NULL && g_strv_contains(documents, type);
}

static gchar *
cash_journal_key(VentureEntity *journal, gint64 ledger)
{
	g_autofree gchar *type = NULL;
	gint64 source = 0, reverses = 0;
	g_object_get(journal, "source-type", &type, "source-id", &source, "reverses-id", &reverses, NULL);
	if (reverses == 0 && source > 0 && cash_journal_document(type)) return cash_id_key(type, source);
	if (reverses == 0 && source > 0 && !g_strcmp0(type, "bank_transfer"))
		return g_strdup_printf("bank_transfer:%" G_GINT64_FORMAT "@%" G_GINT64_FORMAT, source, ledger);
	return g_strdup_printf("journal:%" G_GINT64_FORMAT "@%" G_GINT64_FORMAT, venture_entity_get_id(journal), ledger);
}

/* The key of a record matched, or about to be, on the bank account kept in
 * @ledger. */
static gchar *
cash_key(VentureEntity *record, gint64 ledger)
{
	if (!strcmp(venture_entity_get_entity_name(record), "journal")) return cash_journal_key(record, ledger);
	return cash_id_key(venture_entity_get_entity_name(record), venture_entity_get_id(record));
}

static void
cash_add_use(CashIndex *index, const gchar *key, const VentureMoney *amount, GDateTime *cleared)
{
	CashUse *use = g_new0(CashUse, 1);
	use->key = g_strdup(key);
	use->amount = venture_money_copy(amount);
	use->cleared = cleared != NULL ? g_date_time_ref(cleared) : NULL;
	g_ptr_array_add(index->uses, use);
}

static gboolean
cash_add_match(CashIndex *index, VentureEntity *match, GError **error)
{
	g_autofree gchar *type = NULL, *key = NULL;
	g_autoptr(VentureMoney) amount = NULL;
	g_autoptr(GDateTime) cleared = NULL;
	g_autoptr(GError) local = NULL;
	VentureEntity *transaction = NULL;
	gint64 id = venture_entity_get_id(match);
	gboolean sided;
	if (!g_hash_table_add(index->seen, g_memdup2(&id, sizeof id))) return TRUE;
	g_object_get(match, "record-type", &type, "amount", &amount, "cleared-at", &cleared, NULL);
	if (type == NULL || amount == NULL) return TRUE;
	sided = !strcmp(type, "journal") || !strcmp(type, "bank_transfer");
	if (sided || cleared == NULL)
	{
		transaction = cash_record(index, "bank_transaction", number(match, "transaction-id"), &local);
		if (local != NULL) { g_propagate_error(error, g_steal_pointer(&local)); return FALSE; }
		/* Matches from before cleared-at was recorded cleared on the
		 * statement line's own date. */
		if (transaction != NULL && cleared == NULL) g_object_get(transaction, "date", &cleared, NULL);
	}
	if (sided)
	{
		VentureEntity *bank = NULL, *journal = NULL;
		gint64 ledger;
		if (transaction != NULL)
			bank = cash_record(index, "bank_account", number(transaction, "bank-account-id"), &local);
		if (local == NULL && !strcmp(type, "journal"))
			journal = cash_record(index, "journal", number(match, "record-id"), &local);
		if (local != NULL) { g_propagate_error(error, g_steal_pointer(&local)); return FALSE; }
		ledger = bank != NULL ? number(bank, "account-id") : 0;
		key = journal != NULL ? cash_journal_key(journal, ledger) :
			g_strdup_printf("%s:%" G_GINT64_FORMAT "@%" G_GINT64_FORMAT, type, number(match, "record-id"), ledger);
	}
	else if (!strcmp(type, "adjustment")) key = cash_id_key("bank_match", id);
	else key = cash_id_key(type, number(match, "record-id"));
	cash_add_use(index, key, amount, cleared);
	return TRUE;
}

/* Every match of the organization. */
static gboolean
cash_load_all(CashIndex *index, GError **error)
{
	g_autoptr(GPtrArray) matches = NULL;
	g_autoptr(GPtrArray) journals = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GPtrArray) transactions = g_ptr_array_new_with_free_func(g_free);
	guint i;
	if (!cash_join_projections(index, error)) return FALSE;
	matches = rows(index->database, VENTURE_TYPE_BANK_MATCH, index->org, NULL, 0, error);
	if (matches == NULL) return FALSE;
	for (i = 0; i < matches->len; i++)
	{
		VentureEntity *match = g_ptr_array_index(matches, i);
		g_autofree gchar *type = NULL;
		g_autoptr(GDateTime) cleared = NULL;
		gboolean journal;
		g_object_get(match, "record-type", &type, "cleared-at", &cleared, NULL);
		journal = !g_strcmp0(type, "journal");
		if (journal)
			g_ptr_array_add(journals, g_strdup_printf("%" G_GINT64_FORMAT, number(match, "record-id")));
		if (journal || cleared == NULL || !g_strcmp0(type, "bank_transfer"))
			g_ptr_array_add(transactions, g_strdup_printf("%" G_GINT64_FORMAT, number(match, "transaction-id")));
	}
	if (!cash_preload(index, "journal", journals, error) || !cash_preload(index, "bank_transaction", transactions, error))
		return FALSE;
	for (i = 0; i < matches->len; i++)
		if (!cash_add_match(index, g_ptr_array_index(matches, i), error)) return FALSE;
	return TRUE;
}

/* The matches of one record: by its own name, and by its journals'. */
static gboolean
cash_load_record(CashIndex *index, const gchar *type, gint64 id, GError **error)
{
	g_autoptr(GPtrArray) matches = NULL, journals = NULL;
	guint i, j;
	if (!strcmp(type, "bank_match"))
	{
		g_autoptr(GError) local = NULL;
		VentureEntity *match = cash_record(index, type, id, &local);
		if (local != NULL) { g_propagate_error(error, g_steal_pointer(&local)); return FALSE; }
		if (match != NULL && !venture_entity_is_deleted(match) && !cash_add_match(index, match, error)) return FALSE;
	}
	matches = rows(index->database, VENTURE_TYPE_BANK_MATCH, index->org, "record-id", id, error);
	if (matches == NULL) return FALSE;
	for (i = 0; i < matches->len; i++)
	{
		g_autofree gchar *matched = NULL;
		g_object_get(g_ptr_array_index(matches, i), "record-type", &matched, NULL);
		if (!g_strcmp0(matched, type) && !cash_add_match(index, g_ptr_array_index(matches, i), error)) return FALSE;
	}
	if (!strcmp(type, "journal")) return TRUE;
	journals = venture_posting_service_find_source(venture_database_get_posting_service(index->database),
		type, id, index->org, error);
	if (journals == NULL) return FALSE;
	for (i = 0; i < journals->len; i++)
	{
		g_autoptr(GPtrArray) linked = rows(index->database, VENTURE_TYPE_BANK_MATCH, index->org, "record-id",
			venture_entity_get_id(g_ptr_array_index(journals, i)), error);
		if (linked == NULL) return FALSE;
		for (j = 0; j < linked->len; j++)
		{
			g_autofree gchar *matched = NULL;
			g_object_get(g_ptr_array_index(linked, j), "record-type", &matched, NULL);
			if (!g_strcmp0(matched, "journal") && !cash_add_match(index, g_ptr_array_index(linked, j), error)) return FALSE;
		}
	}
	return TRUE;
}

/* Splits "type:id" or "type:id@ledger". */
static gint64
cash_key_parts(const gchar *key, gchar **type)
{
	const gchar *colon = strchr(key, ':');
	*type = g_strndup(key, colon - key);
	return g_ascii_strtoll(colon + 1, NULL, 10);
}

/* Everything matched for the cash @key stands for, without reading the
 * organization's other matches. */
static gboolean
cash_load_family(CashIndex *index, VentureEntity *record, const gchar *key, GError **error)
{
	g_autoptr(GHashTable) members = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	g_autofree gchar *external = NULL;
	GHashTableIter iter;
	gpointer member;
	const gchar *root;
	g_hash_table_add(members, g_strdup(key));
	if (!strcmp(venture_entity_get_entity_name(record), "expense")) g_object_get(record, "external-id", &external, NULL);
	/* An expense that is no bill's projection is nobody else's cash; bulk
	 * categorisation makes them by the hundred. */
	if (strcmp(venture_entity_get_entity_name(record), "expense") ||
		(external != NULL && g_str_has_prefix(external, "bill_")))
	{
		if (!cash_join_projections(index, error)) return FALSE;
		root = cash_root(index, key);
		g_hash_table_iter_init(&iter, index->sources);
		while (g_hash_table_iter_next(&iter, &member, NULL))
			if (!strcmp(cash_root(index, member), root)) g_hash_table_add(members, g_strdup(member));
		g_hash_table_iter_init(&iter, index->derived);
		while (g_hash_table_iter_next(&iter, &member, NULL))
			if (!strcmp(cash_root(index, member), root)) g_hash_table_add(members, g_strdup(member));
	}
	g_hash_table_iter_init(&iter, members);
	while (g_hash_table_iter_next(&iter, &member, NULL))
	{
		g_autofree gchar *type = NULL;
		gint64 id = cash_key_parts(member, &type);
		if (!cash_load_record(index, type, id, error)) return FALSE;
	}
	return TRUE;
}

/* Takes what the bank has cleared from *@left. FALSE only on an error; a
 * match in another currency cannot be measured against it, so nothing is
 * left. */
static gboolean
cash_subtract(VentureMoney **left, const VentureMoney *used, GError **error)
{
	VentureMoney *next;
	if (strcmp(venture_money_get_currency(*left), venture_money_get_currency(used)))
		next = venture_money_new_zero(venture_money_get_currency(*left));
	else
		next = venture_money_subtract(*left, used, error);
	if (next == NULL) return FALSE;
	venture_money_free(*left);
	*left = next;
	return TRUE;
}

/* Whether @part of a cash movement can still be taken from @left. */
static gboolean
cash_fits(const VentureMoney *part, const VentureMoney *left)
{
	gint64 amount = venture_money_get_amount(part);
	return amount >= 0 ? venture_money_compare(part, left) <= 0 : venture_money_compare(part, left) >= 0;
}

/*
 * What of @value, the cash of the record under @key, no match has cleared:
 * *@own counts the record's own matches, *@family those of every record of
 * the same cash against the documents it came from.
 */
static gboolean
cash_left(CashIndex *index, const gchar *key, const VentureMoney *value, VentureMoney **own, VentureMoney **family, GError **error)
{
	const gchar *root = cash_root(index, key);
	g_autoptr(VentureMoney) mine = venture_money_copy(value);
	g_autoptr(VentureMoney) shared = NULL;
	GHashTableIter iter;
	gpointer source;
	guint i;
	g_hash_table_iter_init(&iter, index->sources);
	while (g_hash_table_iter_next(&iter, &source, NULL))
	{
		g_autofree gchar *type = NULL;
		g_autoptr(GError) local = NULL;
		g_autoptr(VentureMoney) amount = NULL;
		VentureEntity *document;
		VentureMoney *next;
		gint64 id;
		if (strcmp(cash_root(index, source), root)) continue;
		id = cash_key_parts(source, &type);
		document = cash_record(index, type, id, &local);
		if (local != NULL) { g_propagate_error(error, g_steal_pointer(&local)); return FALSE; }
		if (document == NULL || (amount = venture_bank_candidate_amount(document)) == NULL) continue;
		/* Cash in two currencies has no sum: only the record's own
		 * amount bounds it then. */
		if (strcmp(venture_money_get_currency(amount), venture_money_get_currency(value)))
		{
			g_clear_pointer(&shared, venture_money_free);
			break;
		}
		next = shared != NULL ? venture_money_add(shared, amount, error) : venture_money_copy(amount);
		if (next == NULL) return FALSE;
		g_clear_pointer(&shared, venture_money_free);
		shared = next;
	}
	if (shared == NULL) shared = venture_money_copy(value);
	for (i = 0; i < index->uses->len; i++)
	{
		CashUse *use = g_ptr_array_index(index->uses, i);
		if (strcmp(cash_root(index, use->key), root)) continue;
		if (!strcmp(use->key, key) && !cash_subtract(&mine, use->amount, error)) return FALSE;
		if (!cash_subtract(&shared, use->amount, error)) return FALSE;
	}
	*own = g_steal_pointer(&mine);
	*family = g_steal_pointer(&shared);
	return TRUE;
}

/* Whether @key itself has a match. */
static gboolean
cash_used(CashIndex *index, const gchar *key)
{
	guint i;
	for (i = 0; i < index->uses->len; i++)
		if (!strcmp(((CashUse *)g_ptr_array_index(index->uses, i))->key, key)) return TRUE;
	return FALSE;
}

/* Minor units cleared by @end: under @key alone, or by the projections that
 * share its cash (@projected). */
static gint64
cash_cleared(CashIndex *index, const gchar *key, gboolean projected, GDateTime *end)
{
	const gchar *root = cash_root(index, key);
	gint64 total = 0;
	guint i;
	for (i = 0; i < index->uses->len; i++)
	{
		CashUse *use = g_ptr_array_index(index->uses, i);
		if (use->cleared == NULL || g_date_time_compare(use->cleared, end) > 0) continue;
		if (projected ? !g_hash_table_contains(index->derived, use->key) || !strcmp(use->key, key) ||
			strcmp(cash_root(index, use->key), root) : strcmp(use->key, key) != 0) continue;
		total += llabs(venture_money_get_amount(use->amount));
	}
	return total;
}
