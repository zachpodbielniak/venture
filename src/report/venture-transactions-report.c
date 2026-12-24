/*
 * venture-transactions-report.c - Every money movement in one list (VENTURE #662)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Money moved in five places with five lists: customer payments, refunds,
 * expenses, supplier bill payments and bank lines. "Every transaction" was
 * five pages and arithmetic. This report reads them all for the period and
 * puts them in one list, newest first: what each is, who, how much (in, as
 * a positive amount; out, as a negative one), the account, whether it is
 * matched, and who recorded it.
 *
 * It is a report, so the page, GET /api/v1/reports/transactions, CSV export,
 * venturectl report and the MCP tool are one definition. It never adds two
 * currencies: each row keeps its own, and the totals are per currency.
 */

#include "venture.h"

#include <string.h>

/* How many ids go into one IN (...) when reading who recorded them. */
#define TRANSACTIONS_IN_BATCH 500

typedef struct
{
	const gchar	*kind;		/* payment, refund, expense, bill_payment, bank */
	const gchar	*type;		/* the record type */
	gint64		 id;
	GDateTime	*at;
	gchar		*party;
	gchar		*description;
	VentureMoney	*amount;	/* signed: in positive, out negative */
	gchar		*account;
	const gchar	*matched;	/* matched, unmatched, or "" when it does not apply */
	gboolean	 internal;	/* moved between the organization's own accounts: no part of the net */
	gchar		*recorded_by;
} TransactionRow;

static void
transaction_row_free(TransactionRow *row)
{
	if (NULL == row)
		return;
	g_clear_pointer(&row->at, g_date_time_unref);
	g_free(row->party);
	g_free(row->description);
	g_clear_pointer(&row->amount, venture_money_free);
	g_free(row->account);
	g_free(row->recorded_by);
	g_free(row);
}

/* Newest first; the same instant by kind and then id, so the order is stable. */
static gint
transaction_row_compare(gconstpointer a, gconstpointer b)
{
	const TransactionRow *x = *(const TransactionRow *const *)a;
	const TransactionRow *y = *(const TransactionRow *const *)b;
	gint order = g_date_time_compare(y->at, x->at);

	if (0 != order)
		return order;
	order = g_strcmp0(x->kind, y->kind);
	if (0 != order)
		return order;
	return (y->id > x->id) - (y->id < x->id);
}

static gint64
tx_option_int(JsonObject *options, const gchar *name)
{
	return (NULL != options) ? venture_json_object_get_int(options, name, 0) : 0;
}

static const gchar *
tx_option_string(JsonObject *options, const gchar *name)
{
	return (NULL != options) ? venture_json_object_get_string(options, name, NULL) : NULL;
}

static gint64
tx_number(VentureEntity *row, const gchar *field)
{
	gint64 value = 0;

	g_object_get(row, field, &value, NULL);
	return value;
}

static gchar *
tx_text(VentureEntity *row, const gchar *field)
{
	gchar *value = NULL;

	g_object_get(row, field, &value, NULL);
	return value;
}

/* A record's display name by type and id, cached per report. */
static gchar *
tx_name(VentureDatabase *database, GHashTable *cache, GType type, gint64 id)
{
	g_autofree gchar *key = NULL;
	g_autoptr(VentureEntity) record = NULL;
	const gchar *known;
	gchar *name;

	if (id <= 0)
		return g_strdup("");
	key = g_strdup_printf("%s:%" G_GINT64_FORMAT, g_type_name(type), id);
	known = g_hash_table_lookup(cache, key);
	if (NULL != known)
		return g_strdup(known);
	record = venture_database_get(database, type, id, NULL);
	name = (NULL != record) ? venture_entity_get_display_name(record) : g_strdup("");
	g_hash_table_insert(cache, g_steal_pointer(&key), g_strdup(name));
	return name;
}

/* Whether a kind is asked for: none named is every kind. */
static gboolean
tx_wanted(const gchar *asked, const gchar *kind)
{
	return venture_string_is_empty(asked) || (0 == g_strcmp0(asked, kind));
}

/*
 * The rows of one type in the period and organization, newest first is
 * decided later. A type whose module is off is no rows, not an error.
 */
static GPtrArray *
tx_find(VentureDatabase *database, const gchar *type_name, gint64 organization, const gchar *date_field,
	VentureDateRange *period, guint bound, GError **error)
{
	g_autoptr(VentureQuery) query = NULL;
	GType type = venture_entity_registry_lookup(venture_entity_registry_get_default(), type_name);

	if (G_TYPE_INVALID == type)
		return g_ptr_array_new_with_free_func(g_object_unref);
	query = venture_query_new(type);
	venture_query_set_organization(query, organization);
	/* An open bound ("all" has two) is no filter. */
	if ((NULL != period) && !venture_query_set_date_range(query, date_field, period, error))
		return NULL;
	venture_query_set_limit(query, bound + 1);
	return venture_database_find(database, query, error);
}

/*
 * Who recorded each row: the actor of its create entry in the audit log,
 * read a batch of ids per statement for each type.
 */
static gboolean
tx_recorded_by(VentureDatabase *database, GPtrArray *rows, GError **error)
{
	g_autoptr(GHashTable) by_type = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, (GDestroyNotify)g_ptr_array_unref);
	GHashTableIter iter;
	gpointer key, value;
	guint i;

	for (i = 0; i < rows->len; i++)
	{
		TransactionRow *row = g_ptr_array_index(rows, i);
		GPtrArray *list = g_hash_table_lookup(by_type, row->type);

		if (NULL == list)
		{
			list = g_ptr_array_new();
			g_hash_table_insert(by_type, (gpointer)row->type, list);
		}
		g_ptr_array_add(list, row);
	}
	g_hash_table_iter_init(&iter, by_type);
	while (g_hash_table_iter_next(&iter, &key, &value))
	{
		GPtrArray *list = value;
		guint start;

		for (start = 0; start < list->len; start += TRANSACTIONS_IN_BATCH)
		{
			g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_AUDIT_ENTRY);
			g_autoptr(GPtrArray) ids = g_ptr_array_new_with_free_func(g_free);
			g_autoptr(GPtrArray) entries = NULL;
			g_autoptr(GHashTable) actors = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_free);
			guint j;

			for (j = start; j < list->len && j < start + TRANSACTIONS_IN_BATCH; j++)
				g_ptr_array_add(ids, g_strdup_printf("%" G_GINT64_FORMAT,
					((TransactionRow *)g_ptr_array_index(list, j))->id));
			venture_query_add_filter_string(query, "target-type", VENTURE_FILTER_OP_EQ, key, NULL);
			venture_query_add_filter_string(query, "action", VENTURE_FILTER_OP_EQ, "create", NULL);
			if (!venture_query_add_filter(query, "target-id", VENTURE_FILTER_OP_IN, ids, error))
				return FALSE;
			venture_query_set_limit(query, 0);
			entries = venture_database_find(database, query, error);
			if (NULL == entries)
				return FALSE;
			for (j = 0; j < entries->len; j++)
			{
				VentureEntity *entry = g_ptr_array_index(entries, j);
				gint64 target = tx_number(entry, "target-id");

				g_hash_table_insert(actors, g_memdup2(&target, sizeof(target)), tx_text(entry, "actor"));
			}
			for (j = start; j < list->len && j < start + TRANSACTIONS_IN_BATCH; j++)
			{
				TransactionRow *row = g_ptr_array_index(list, j);
				const gchar *actor = g_hash_table_lookup(actors, &row->id);

				row->recorded_by = g_strdup((NULL != actor) ? actor : "");
			}
		}
	}
	return TRUE;
}

/* A row from its parts; @amount is copied and given @sign. */
static TransactionRow *
tx_row(const gchar *kind, const gchar *type, VentureEntity *record, GDateTime *at, const VentureMoney *amount,
	gint sign, gchar *party, gchar *description, gchar *account)
{
	TransactionRow *row = g_new0(TransactionRow, 1);

	row->kind = kind;
	row->type = type;
	row->id = venture_entity_get_id(record);
	row->at = g_date_time_ref(at);
	row->amount = venture_money_copy(amount);
	if (sign < 0)
		row->amount->amount = -ABS(row->amount->amount);
	else if (sign > 0)
		row->amount->amount = ABS(row->amount->amount);
	row->party = (NULL != party) ? party : g_strdup("");
	row->description = (NULL != description) ? description : g_strdup("");
	row->account = (NULL != account) ? account : g_strdup("");
	row->matched = "";
	return row;
}

/* Whether @row passes the filters the generic loop applies. */
static gboolean
tx_keep(TransactionRow *row, const gchar *matched, const gchar *search)
{
	if (!venture_string_is_empty(matched))
		return FALSE;
	if (!venture_string_is_empty(search))
	{
		g_autofree gchar *needle = g_utf8_casefold(search, -1);
		g_autofree gchar *haystack = g_strconcat(row->party, " ", row->description, NULL);
		g_autofree gchar *folded = g_utf8_casefold(haystack, -1);

		return NULL != strstr(folded, needle);
	}
	return TRUE;
}

/*
 * The movements that are not one record per row: a Stripe payout is the
 * net deposit and the processor's fees; a transfer between bank accounts
 * and its fee; and the owner's equity -- contributions, draws, loans and
 * moves between cash accounts.
 */
static gboolean
tx_more(VentureDatabase *database, GHashTable *names, gint64 organization, VentureDateRange *period,
	guint bound, const gchar *kind, gint64 account_filter, gint64 party_filter, const gchar *matched,
	const gchar *search, GPtrArray *rows, GError **error)
{
	g_autoptr(GPtrArray) payouts = NULL;
	g_autoptr(GPtrArray) transfers = NULL;
	g_autoptr(GPtrArray) equity = NULL;
	GType bank_account = venture_entity_registry_lookup(venture_entity_registry_get_default(), "bank_account");
	guint i;

	/* Nothing here names a customer or supplier. */
	if (party_filter > 0)
		return TRUE;

	if (tx_wanted(kind, "payout") || tx_wanted(kind, "processor_fee"))
	{
		payouts = tx_find(database, "processor_payout", organization, "date", period, bound, error);
		if (NULL == payouts)
			return FALSE;
	}
	for (i = 0; NULL != payouts && i < payouts->len; i++)
	{
		VentureEntity *record = g_ptr_array_index(payouts, i);
		g_autoptr(VentureMoney) net = NULL, fees = NULL;
		g_autoptr(GDateTime) at = NULL;
		gint64 account = tx_number(record, "bank-account-id");

		g_object_get(record, "amount", &net, "fees", &fees, "date", &at, NULL);
		if ((NULL == at) || ((account_filter > 0) && (account != account_filter)))
			continue;
		if ((NULL != net) && tx_wanted(kind, "payout"))
		{
			TransactionRow *row = tx_row("payout", "processor_payout", record, at, net, 1,
				g_strdup("Stripe"), tx_text(record, "provider-id"),
				tx_name(database, names, VENTURE_TYPE_ACCOUNT, account));

			if (tx_keep(row, matched, search)) g_ptr_array_add(rows, row); else transaction_row_free(row);
		}
		if ((NULL != fees) && (0 != fees->amount) && tx_wanted(kind, "processor_fee"))
		{
			TransactionRow *row = tx_row("processor_fee", "processor_payout", record, at, fees, -1,
				g_strdup("Stripe"), tx_text(record, "provider-id"),
				tx_name(database, names, VENTURE_TYPE_ACCOUNT, account));

			if (tx_keep(row, matched, search)) g_ptr_array_add(rows, row); else transaction_row_free(row);
		}
	}

	if (tx_wanted(kind, "transfer") && G_TYPE_INVALID != bank_account)
	{
		transfers = tx_find(database, "bank_transfer", organization, "date", period, bound, error);
		if (NULL == transfers)
			return FALSE;
	}
	for (i = 0; NULL != transfers && i < transfers->len; i++)
	{
		VentureEntity *record = g_ptr_array_index(transfers, i);
		g_autoptr(VentureMoney) amount = NULL, fee = NULL;
		g_autoptr(GDateTime) at = NULL;
		g_autofree gchar *from = NULL, *to = NULL;
		gint64 from_id = tx_number(record, "from-bank-account-id");
		gint64 to_id = tx_number(record, "to-bank-account-id");
		TransactionRow *row;

		g_object_get(record, "amount", &amount, "fee", &fee, "date", &at, NULL);
		if ((NULL == amount) || (NULL == at))
			continue;
		if ((account_filter > 0) && (from_id != account_filter) && (to_id != account_filter))
			continue;
		from = tx_name(database, names, bank_account, from_id);
		to = tx_name(database, names, bank_account, to_id);
		/* A move between two of the business's own accounts: neither in
		 * nor out, so its amount is shown as moved, unsigned. */
		row = tx_row("transfer", "bank_transfer", record, at, amount, 1, g_strdup(""),
			tx_text(record, "memo"), g_strdup_printf("%s \xe2\x86\x92 %s", from, to));
		row->internal = TRUE;
		if (tx_keep(row, matched, search)) g_ptr_array_add(rows, row); else transaction_row_free(row);
		if ((NULL != fee) && (0 != fee->amount))
		{
			row = tx_row("transfer", "bank_transfer", record, at, fee, -1, g_strdup(""),
				g_strdup("Transfer fee"), g_strdup(from));
			if (tx_keep(row, matched, search)) g_ptr_array_add(rows, row); else transaction_row_free(row);
		}
	}

	if (tx_wanted(kind, "contribution") || tx_wanted(kind, "draw") || tx_wanted(kind, "loan_proceed") ||
	    tx_wanted(kind, "loan_payment") || tx_wanted(kind, "transfer"))
	{
		equity = tx_find(database, "equity_transaction", organization, "occurred-at", period, bound, error);
		if (NULL == equity)
			return FALSE;
	}
	for (i = 0; NULL != equity && i < equity->len; i++)
	{
		VentureEntity *record = g_ptr_array_index(equity, i);
		g_autoptr(VentureMoney) amount = NULL;
		g_autoptr(GDateTime) at = NULL;
		const gchar *what;
		gint equity_kind = 0;
		gint sign;
		gint64 debit = tx_number(record, "debit-account-id");
		gint64 credit = tx_number(record, "credit-account-id");
		gint64 cash;
		TransactionRow *row;

		g_object_get(record, "amount", &amount, "occurred-at", &at, "kind", &equity_kind, NULL);
		if ((NULL == amount) || (NULL == at))
			continue;
		what = venture_enum_to_nick(VENTURE_TYPE_EQUITY_KIND, equity_kind);
		if (!tx_wanted(kind, what))
			continue;
		/* Money in: the cash side is the debit. Out: the credit. */
		sign = (0 == g_strcmp0(what, "contribution") || 0 == g_strcmp0(what, "loan_proceed")) ? 1
			: (0 == g_strcmp0(what, "transfer")) ? 1 : -1;
		cash = (sign > 0) ? debit : credit;
		if ((account_filter > 0) && (debit != account_filter) && (credit != account_filter))
			continue;
		{
			g_autofree gchar *from = tx_name(database, names, VENTURE_TYPE_ACCOUNT, credit);
			g_autofree gchar *to = tx_name(database, names, VENTURE_TYPE_ACCOUNT, debit);

			row = tx_row(what, "equity_transaction", record, at, amount, sign, g_strdup("Owner"),
				tx_text(record, "memo"),
				(0 == g_strcmp0(what, "transfer"))
					? g_strdup_printf("%s \xe2\x86\x92 %s", from, to)
					: tx_name(database, names, VENTURE_TYPE_ACCOUNT, cash));
			row->internal = (0 == g_strcmp0(what, "transfer"));
		}
		if (tx_keep(row, matched, search)) g_ptr_array_add(rows, row); else transaction_row_free(row);
	}
	if (rows->len > bound)
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		            "More than %u money movements; narrow the period, kind or account", bound);
		return FALSE;
	}
	return TRUE;
}

/* Adds @amount (signed) to the per-currency total of @totals. */
static void
tx_total(GHashTable *totals, const VentureMoney *amount)
{
	VentureMoney *sum = g_hash_table_lookup(totals, amount->currency);

	if (NULL == sum)
		g_hash_table_insert(totals, g_strdup(amount->currency), venture_money_copy(amount));
	else
		sum->amount += amount->amount;
}

static VentureReportResult *
transactions_report(VentureContext *context, VentureDateRange *period, JsonObject *options, GError **error)
{
	VentureDatabase *database = venture_context_get_database(context);
	g_autoptr(GPtrArray) rows = g_ptr_array_new_with_free_func((GDestroyNotify)transaction_row_free);
	g_autoptr(GHashTable) names = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_autoptr(GHashTable) totals = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)venture_money_free);
	g_autoptr(VentureReportResult) result = NULL;
	gint64 organization = tx_option_int(options, "organization_id");
	gint64 account_filter = tx_option_int(options, "account_id");
	gint64 party_filter = tx_option_int(options, "company");
	const gchar *kind = tx_option_string(options, "kind");
	const gchar *matched = tx_option_string(options, "status");
	const gchar *search = tx_option_string(options, "filter");
	guint bound = (guint)venture_aggregate_get_max_rows();
	static const struct {
		const gchar *kind;
		const gchar *type;
		const gchar *date_field;
		const gchar *party_field;	/* a reference to company */
		const gchar *account_field;	/* a reference to account or bank_account */
		gint sign;			/* +1 in, -1 out, 0 as stored */
	} sources[] = {
		{ "payment", "payment", "date", "customer-id", "cash-account-id", 1 },
		{ "refund", "refund", "date", "customer-id", NULL, -1 },
		{ "expense", "expense", "occurred-at", "supplier-id", "cash-account-id", -1 },
		{ "bill_payment", "bill_payment", "date", "vendor-id", "cash-account-id", -1 },
		{ "bank", "bank_transaction", "date", NULL, "bank-account-id", 0 },
	};
	guint s;
	guint i;

	if (organization <= 0)
		organization = venture_context_get_default_organization_id(context);
	if (!venture_string_is_empty(kind))
	{
		gboolean known = FALSE;

		static const gchar *const more[] = { "payout", "processor_fee", "transfer", "contribution",
			"draw", "loan_proceed", "loan_payment", NULL };

		for (s = 0; s < G_N_ELEMENTS(sources); s++)
			known = known || (0 == g_strcmp0(kind, sources[s].kind));
		known = known || g_strv_contains(more, kind);
		if (!known)
		{
			g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
			            "kind is payment, refund, expense, bill_payment, bank, payout, processor_fee, "
			            "transfer, contribution, draw, loan_proceed or loan_payment, not %s", kind);
			return NULL;
		}
	}
	if (!venture_string_is_empty(matched) && (0 != g_strcmp0(matched, "matched")) &&
	    (0 != g_strcmp0(matched, "unmatched")))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		                    "status is matched or unmatched");
		return NULL;
	}

	for (s = 0; s < G_N_ELEMENTS(sources); s++)
	{
		g_autoptr(GPtrArray) found = NULL;

		if (!tx_wanted(kind, sources[s].kind))
			continue;
		found = tx_find(database, sources[s].type, organization, sources[s].date_field, period, bound, error);
		if (NULL == found)
			return NULL;
		for (i = 0; i < found->len; i++)
		{
			VentureEntity *record = g_ptr_array_index(found, i);
			TransactionRow *row;
			g_autoptr(VentureMoney) amount = NULL;
			g_autoptr(GDateTime) at = NULL;
			gint64 account = (NULL != sources[s].account_field) ? tx_number(record, sources[s].account_field) : 0;
			gint64 party = (NULL != sources[s].party_field) ? tx_number(record, sources[s].party_field) : 0;
			const gchar *match_state = "";

			g_object_get(record, "amount", &amount, sources[s].date_field, &at, NULL);
			if ((NULL == amount) || (NULL == at))
				continue;
			if ((account_filter > 0) && (account != account_filter))
				continue;
			if ((party_filter > 0) && (party != party_filter))
				continue;
			if (0 == g_strcmp0(sources[s].kind, "bank"))
				match_state = (tx_number(record, "match-id") > 0) ? "matched" : "unmatched";
			if (!venture_string_is_empty(matched) && (0 != g_strcmp0(matched, match_state)))
				continue;

			row = g_new0(TransactionRow, 1);
			row->kind = sources[s].kind;
			row->type = sources[s].type;
			row->id = venture_entity_get_id(record);
			row->at = g_steal_pointer(&at);
			row->amount = venture_money_copy(amount);
			if (sources[s].sign < 0)
				row->amount->amount = -ABS(row->amount->amount);
			else if (sources[s].sign > 0)
				row->amount->amount = ABS(row->amount->amount);
			row->matched = match_state;
			if (party > 0)
				row->party = tx_name(database, names, VENTURE_TYPE_COMPANY, party);
			else if (0 == g_strcmp0(sources[s].kind, "expense"))
				row->party = tx_text(record, "vendor");
			if (NULL == row->party)
				row->party = g_strdup("");
			if ((0 == g_strcmp0(sources[s].kind, "expense")) || (0 == g_strcmp0(sources[s].kind, "bank")))
				row->description = tx_text(record, "description");
			else
				row->description = tx_text(record, "reference");
			if (NULL == row->description)
				row->description = g_strdup("");
			if (account > 0)
			{
				GType account_type = (0 == g_strcmp0(sources[s].kind, "bank"))
					? venture_entity_registry_lookup(venture_entity_registry_get_default(), "bank_account")
					: VENTURE_TYPE_ACCOUNT;

				row->account = (G_TYPE_INVALID != account_type)
					? tx_name(database, names, account_type, account) : g_strdup("");
			}
			else
				row->account = g_strdup("");

			/* Words the person typed: the party or the description. */
			if (!venture_string_is_empty(search))
			{
				g_autofree gchar *needle = g_utf8_casefold(search, -1);
				g_autofree gchar *haystack = g_strconcat(row->party, " ", row->description, NULL);
				g_autofree gchar *folded = g_utf8_casefold(haystack, -1);

				if (NULL == strstr(folded, needle))
				{
					transaction_row_free(row);
					continue;
				}
			}
			g_ptr_array_add(rows, row);
		}
		/* Past the bound in all is a refusal, never a short list. */
		if (rows->len > bound)
		{
			g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
			            "More than %u money movements; narrow the period, kind or account", bound);
			return NULL;
		}
	}

	if (!tx_more(database, names, organization, period, bound, kind, account_filter, party_filter,
	             matched, search, rows, error))
		return NULL;
	if (!tx_recorded_by(database, rows, error))
		return NULL;
	g_ptr_array_sort(rows, transaction_row_compare);

	result = venture_report_result_new("Transactions", period);
	venture_report_result_set_ordered(result, TRUE);
	venture_report_result_add_column(result, "date", "Date", VENTURE_REPORT_COLUMN_DATE);
	venture_report_result_add_column(result, "kind", "What", VENTURE_REPORT_COLUMN_TEXT);
	venture_report_result_add_column(result, "party", "Who", VENTURE_REPORT_COLUMN_TEXT);
	venture_report_result_add_column(result, "description", "Details", VENTURE_REPORT_COLUMN_TEXT);
	venture_report_result_add_column(result, "amount", "Amount", VENTURE_REPORT_COLUMN_MONEY);
	venture_report_result_add_column(result, "account", "Account", VENTURE_REPORT_COLUMN_TEXT);
	venture_report_result_add_column(result, "matched", "Matched", VENTURE_REPORT_COLUMN_TEXT);
	venture_report_result_add_column(result, "recorded_by", "Recorded by", VENTURE_REPORT_COLUMN_TEXT);
	venture_report_result_add_column(result, "record_type", "Record", VENTURE_REPORT_COLUMN_TEXT);
	venture_report_result_add_column(result, "record_id", "ID", VENTURE_REPORT_COLUMN_NUMBER);
	/* "type/id": the page draws it as a link to the record (one click
	 * from a row to what it is), the CSV and JSON keep the text. */
	venture_report_result_add_column(result, "record", "Open", VENTURE_REPORT_COLUMN_TEXT);
	for (i = 0; i < rows->len; i++)
	{
		TransactionRow *row = g_ptr_array_index(rows, i);
		g_autofree gchar *day = venture_time_to_date_string(row->at, NULL);

		venture_report_result_begin_row(result);
		venture_report_result_set_text(result, "date", day);
		venture_report_result_set_text(result, "kind", row->kind);
		venture_report_result_set_text(result, "party", row->party);
		venture_report_result_set_text(result, "description", row->description);
		venture_report_result_set_money(result, "amount", row->amount);
		venture_report_result_set_text(result, "account", row->account);
		venture_report_result_set_text(result, "matched", row->matched);
		venture_report_result_set_text(result, "recorded_by", row->recorded_by);
		venture_report_result_set_text(result, "record_type", row->type);
		venture_report_result_set_number(result, "record_id", (gdouble)row->id);
		{
			g_autofree gchar *ref = g_strdup_printf("%s/%" G_GINT64_FORMAT, row->type, row->id);

			venture_report_result_set_text(result, "record", ref);
		}
		/* What moved between the organization's own accounts came from
		 * nowhere and went nowhere: it is listed, and its currency has a
		 * net, but the net is not raised by it. A transfer's fee was
		 * spent and is its own, counted, row. */
		if (row->internal)
		{
			g_autoptr(VentureMoney) nothing = venture_money_new(0, row->amount->currency, row->amount->exponent);

			tx_total(totals, nothing);
		}
		else
			tx_total(totals, row->amount);
	}

	/* One net figure per currency; never two currencies added. */
	{
		g_autoptr(GList) codes = g_list_sort(g_hash_table_get_keys(totals), (GCompareFunc)g_strcmp0);
		GList *code;

		for (code = codes; NULL != code; code = code->next)
		{
			g_autofree gchar *key = g_strdup_printf("net_%s", (const gchar *)code->data);

			venture_report_result_add_metric(result, venture_metric_new_money(key, "Net",
				g_hash_table_lookup(totals, code->data)));
		}
	}
	venture_report_result_add_metric(result, venture_metric_new_count("count", "Movements", rows->len));
	return g_steal_pointer(&result);
}

void
venture_transactions_register_report(VentureReportRegistry *registry)
{
	venture_report_registry_add(registry, VENTURE_REPORT(venture_func_report_new_classified(VENTURE_DATA_CLASS_TENANT,
		"transactions", "Transactions",
		"Every money movement in one list, newest first: customer payments, refunds, expenses, supplier bill "
		"payments and bank lines, with who, how much (in positive, out negative), the account, whether a bank "
		"line is matched and who recorded it. Options: kind (payment, refund, expense, bill_payment, bank), "
		"account_id, company (the customer or supplier), status (matched or unmatched), filter (words in who or "
		"the details).",
		transactions_report)));
}
