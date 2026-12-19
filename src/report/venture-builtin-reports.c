/*
 * venture-builtin-reports.c - The reports VENTURE ships with
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Each report is a function taking a period and options and returning a
 * result. They aggregate in C rather than in SQL wherever money is involved,
 * because the arithmetic has to be exact and currency-aware, and a SUM over
 * mixed currencies would produce a confidently wrong number.
 */

#include "venture.h"
#include "billing/venture-billing-reports.h"
#include "ledger/venture-ledger-private.h"
#include "report/venture-headline-private.h"
#include "report/venture-pnl-cuts-private.h"

#include <stdarg.h>
#include <string.h>

/*
 * Builds a query scoped the way every report wants: the caller's period on
 * the record type's own date field, and the organisation from the options or
 * the context's default.
 */
static VentureQuery *
venture_report_scoped_query(
	VentureContext		 *context,
	GType			  entity_type,
	const gchar		 *date_field,
	VentureDateRange	 *period,
	JsonObject		 *options,
	GError			**error
){
	g_autoptr(VentureQuery) query = NULL;
	gint64 organization_id;
	gint64 venture_id;

	query = venture_query_new(entity_type);

	organization_id = (NULL != options)
		? venture_json_object_get_int(options, "organization_id", 0) : 0;

	if (0 == organization_id)
		organization_id = venture_context_get_default_organization_id(context);

	venture_query_set_organization(query, organization_id);

	if ((NULL != period) && (NULL != date_field))
	{
		if (!venture_query_set_date_range(query, date_field, period, error))
			return NULL;
	}

	/* Most reports are read per venture as often as across the whole
	 * portfolio, so the filter belongs here rather than in each of them. */
	venture_id = (NULL != options)
		? venture_json_object_get_int(options, "venture_id", 0) : 0;

	if (0 != venture_id)
	{
		if (!venture_query_add_filter_int(query, "venture-id",
		                                  VENTURE_FILTER_OP_EQ, venture_id,
		                                  error))
			return NULL;
	}

	return g_steal_pointer(&query);
}

/*
 * Adds an amount into a running total, counting rather than hiding the
 * additions that fail. A NULL total adopts the first amount's currency, the
 * same anchoring every total in this file uses; a failed addition -- another
 * currency, or overflow -- leaves the total alone and increments the
 * caller's counter.
 *
 * Silently adding across currencies is the failure mode this exists to
 * prevent: the result would look authoritative and be wrong by whatever the
 * exchange rate happens to be. But silently *dropping* the row is only half
 * a fix -- the count is what lets the report admit it.
 */
static void
venture_report_accumulate(
	VentureMoney		**total,
	const VentureMoney	 *amount,
	guint			 *inout_skipped
){
	VentureMoney *next;

	if (NULL == amount)
		return;

	if (NULL == *total)
	{
		*total = venture_money_copy(amount);
		return;
	}

	next = venture_money_add(*total, amount, NULL);

	if (NULL == next)
	{
		if (NULL != inout_skipped)
			(*inout_skipped)++;
		return;
	}

	venture_money_free(*total);
	*total = next;
}

/*
 * Notes on the result how many amounts its totals had to leave out. Called
 * once per report, after every total is in, so a clean report carries no
 * note and a lossy one says exactly how lossy it was. Appended rather than
 * set, because a report can have other caveats too.
 */
static void
venture_report_flag_skipped(
	VentureReportResult	*result,
	guint			 skipped
){
	g_autofree gchar *note = NULL;

	if (0 == skipped)
		return;

	note = g_strdup_printf(
		"%u amount%s could not be included in these totals -- a different "
		"currency from the rest, or arithmetic that would overflow. "
		"Cross-currency totals are refused rather than guessed; filter by "
		"venture or currency for exact figures.",
		skipped, (1 == skipped) ? "" : "s");

	venture_report_result_append_note(result, note);
}

/*
 * The organization a report reads: the one named in the options, else the
 * context's default -- the same choice venture_report_scoped_query() makes.
 */
static gint64
venture_report_organization(
	VentureContext	*context,
	JsonObject	*options
){
	gint64 organization_id;

	organization_id = (NULL != options)
		? venture_json_object_get_int(options, "organization_id", 0) : 0;

	if (0 == organization_id)
		organization_id = venture_context_get_default_organization_id(context);

	return organization_id;
}

/*
 * The currency a report's totals are anchored on: the organization's book
 * currency (venture_posting_service_book_currency()), else the install's
 * default. Anchoring on the organization rather than on whichever
 * currency most records happen to use is what keeps a gold organization's
 * figures in gold when it sold more for tickets than for gold, and makes
 * an empty total 0 GOLD rather than $0.00.
 */
static gchar *
venture_report_book_currency(
	VentureContext	*context,
	JsonObject	*options
){
	gchar *book;

	book = venture_posting_service_book_currency(
		venture_database_get_posting_service(venture_context_get_database(context)),
		venture_report_organization(context, options), NULL);

	if (venture_string_is_empty(book))
	{
		g_free(book);
		book = g_strdup(venture_money_get_default_currency());
	}

	return book;
}

/*
 * Picks the currency a single total should be carried in, for the reports
 * that still show one figure per column: the book currency whenever any
 * amount is in it, else the one most of the amounts are in, with ties
 * broken toward the alphabetically first code. Anchoring on "the first record" instead would hand the choice to
 * the sort order, and a stray EUR row sorted first must not decide the
 * currency of a USD ledger's total.
 *
 * Returns NULL when nothing carries an amount at all.
 */
static gchar *
venture_report_majority_currency(
	GPtrArray	*amounts,
	const gchar	*book
){
	g_autoptr(GHashTable) counts = NULL;
	GHashTableIter iter;
	gpointer key;
	gpointer value;
	const gchar *best;
	guint best_count;
	guint i;

	counts = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

	for (i = 0; i < amounts->len; i++)
	{
		const VentureMoney *amount;
		gchar *currency;
		guint count;

		amount = g_ptr_array_index(amounts, i);

		if (NULL == amount)
			continue;

		currency = g_ascii_strup(venture_money_get_currency(amount), -1);

		if ((NULL != book) && (0 == g_strcmp0(currency, book)))
			return currency;

		count = GPOINTER_TO_UINT(g_hash_table_lookup(counts, currency)) + 1;
		g_hash_table_replace(counts, currency, GUINT_TO_POINTER(count));
	}

	best = NULL;
	best_count = 0;

	g_hash_table_iter_init(&iter, counts);

	while (g_hash_table_iter_next(&iter, &key, &value))
	{
		const gchar *currency;
		guint count;

		currency = key;
		count = GPOINTER_TO_UINT(value);

		if ((NULL == best) || (count > best_count) ||
		    ((count == best_count) && (g_strcmp0(currency, best) < 0)))
		{
			best = currency;
			best_count = count;
		}
	}

	return g_strdup(best);
}

/*
 * Sums a collected array of amounts in one currency (see
 * venture_report_majority_currency()), counting whatever cannot join into
 * @inout_skipped, which accumulates across calls so one counter can watch
 * every total a report builds. Nothing at all is zero in @book.
 */
static VentureMoney *
venture_report_sum_amounts(
	GPtrArray	 *amounts,
	const gchar	 *book,
	guint		 *inout_skipped
){
	g_autoptr(VentureMoney) total = NULL;
	g_autofree gchar *currency = NULL;
	guint i;

	currency = venture_report_majority_currency(amounts, book);

	if (NULL == currency)
		return venture_money_new_zero(book);

	total = venture_money_new_zero(currency);

	for (i = 0; i < amounts->len; i++)
		venture_report_accumulate(&total, g_ptr_array_index(amounts, i),
		                          inout_skipped);

	return g_steal_pointer(&total);
}

/*
 * Collects a money property across a set of records, leaving out the
 * records that have none.
 */
static GPtrArray *
venture_report_collect(
	GPtrArray	*records,
	const gchar	*property
){
	GPtrArray *amounts;
	guint i;

	amounts = g_ptr_array_new_with_free_func(
		(GDestroyNotify)venture_money_free);

	for (i = 0; i < records->len; i++)
	{
		VentureMoney *amount = NULL;

		g_object_get(g_ptr_array_index(records, i), property, &amount, NULL);

		if (NULL != amount)
			g_ptr_array_add(amounts, amount);
	}

	return amounts;
}

/*
 * The net proceeds of a set of sales, which is what the P&L counts as
 * revenue -- not the gross, which includes money that was never yours. A
 * sale whose own fields disagree about currency yields no net at all, and
 * is counted in @inout_skipped.
 */
static GPtrArray *
venture_report_collect_net(
	GPtrArray	 *sales,
	guint		 *inout_skipped
){
	GPtrArray *nets;
	guint i;

	nets = g_ptr_array_new_with_free_func((GDestroyNotify)venture_money_free);

	for (i = 0; i < sales->len; i++)
	{
		VentureMoney *net;

		net = venture_sale_get_net(g_ptr_array_index(sales, i), NULL);

		if (NULL == net)
		{
			if (NULL != inout_skipped)
				(*inout_skipped)++;
			continue;
		}

		g_ptr_array_add(nets, net);
	}

	return nets;
}

/*
 * Totals a money property across a set of records in one currency, the
 * book currency when any record is kept in it.
 */
static VentureMoney *
venture_report_total(
	GPtrArray	 *records,
	const gchar	 *property,
	const gchar	 *book,
	guint		 *inout_skipped
){
	g_autoptr(GPtrArray) amounts = NULL;

	amounts = venture_report_collect(records, property);

	return venture_report_sum_amounts(amounts, book, inout_skipped);
}

/* Net revenue of a set of sales in one currency, as venture_report_total(). */
static VentureMoney *
venture_report_total_net(
	GPtrArray	 *sales,
	const gchar	 *book,
	guint		 *inout_skipped
){
	g_autoptr(GPtrArray) nets = NULL;

	nets = venture_report_collect_net(sales, inout_skipped);

	return venture_report_sum_amounts(nets, book, inout_skipped);
}

/* --- Figures per currency -----------------------------------------------
 *
 * pnl, ventures and monthly keep one figure per currency rather than one
 * figure that leaves some out: a gold organization that also earns tickets
 * shows its gold and its tickets, each exact, and adds neither into the
 * other. The book currency is always present (zero when nothing is in it)
 * and always first; every other currency appears when some record is in
 * it. Nothing here converts: a total in one currency is what the ledger
 * and exchange_rate are for.
 */

/* Adds every amount into its currency's total; an overflow is skipped. */
static GPtrArray *
venture_report_totals_of(
	GPtrArray	 *amounts,
	guint		 *inout_skipped
){
	GPtrArray *totals;
	guint i;

	totals = venture_money_totals_new();

	for (i = 0; i < amounts->len; i++)
	{
		if (!venture_money_totals_add(totals, g_ptr_array_index(amounts, i), NULL) &&
		    (NULL != inout_skipped))
			(*inout_skipped)++;
	}

	return totals;
}

/* A money property's totals per currency across a set of records. */
static GPtrArray *
venture_report_totals(
	GPtrArray	 *records,
	const gchar	 *property,
	guint		 *inout_skipped
){
	g_autoptr(GPtrArray) amounts = NULL;

	amounts = venture_report_collect(records, property);

	return venture_report_totals_of(amounts, inout_skipped);
}

/* Net revenue's totals per currency across a set of sales. */
static GPtrArray *
venture_report_net_totals(
	GPtrArray	 *sales,
	guint		 *inout_skipped
){
	g_autoptr(GPtrArray) nets = NULL;

	nets = venture_report_collect_net(sales, inout_skipped);

	return venture_report_totals_of(nets, inout_skipped);
}

/* Adds @currency to @codes unless it is there already. */
static void
venture_report_add_code(
	GPtrArray	*codes,
	const gchar	*currency
){
	guint i;

	for (i = 0; i < codes->len; i++)
	{
		if (0 == g_strcmp0(g_ptr_array_index(codes, i), currency))
			return;
	}

	g_ptr_array_add(codes, g_strdup(currency));
}

/* Book currency first, then the others by code. */
static gint
venture_report_compare_code(
	gconstpointer	a,
	gconstpointer	b,
	gpointer	book
){
	const gchar *left = *(const gchar * const *)a;
	const gchar *right = *(const gchar * const *)b;
	gboolean left_book = (0 == g_strcmp0(left, book));
	gboolean right_book = (0 == g_strcmp0(right, book));

	if (left_book != right_book)
		return left_book ? -1 : 1;

	return g_strcmp0(left, right);
}

/*
 * Every currency any of the NULL-terminated sets of totals holds, with
 * @book always present and first: the rows or figures a per-currency
 * report shows, in the order it shows them.
 */
static GPtrArray *
venture_report_currencies(
	const gchar	*book,
	GPtrArray	*first,
	...
){
	GPtrArray *codes;
	GPtrArray *totals;
	va_list args;

	codes = g_ptr_array_new_with_free_func(g_free);
	venture_report_add_code(codes, book);

	va_start(args, first);

	for (totals = first; NULL != totals; totals = va_arg(args, GPtrArray *))
	{
		guint i;

		for (i = 0; i < totals->len; i++)
			venture_report_add_code(codes,
				venture_money_get_currency(g_ptr_array_index(totals, i)));
	}

	va_end(args);

	g_ptr_array_sort_with_data(codes, venture_report_compare_code, (gpointer)book);

	return codes;
}

/* The total in @currency, or zero in it: always an amount to show. */
static VentureMoney *
venture_report_amount_in(
	GPtrArray	*totals,
	const gchar	*currency
){
	const VentureMoney *total;

	total = venture_money_totals_lookup(totals, currency);

	return (NULL != total) ? venture_money_copy(total)
	                       : venture_money_new_zero(currency);
}

/*
 * A per-currency metric: "@key" and "@label" in the book currency, else
 * "@key_CODE" and "@label (CODE)" -- the convention inventory_valuation
 * set, so a dashboard widget reading "revenue" keeps reading the book
 * currency's figure however many other currencies appear beside it.
 */
static VentureMetric *
venture_report_currency_metric(
	const gchar		*key,
	const gchar		*label,
	const gchar		*book,
	const VentureMoney	*amount
){
	g_autofree gchar *full_key = NULL;
	g_autofree gchar *full_label = NULL;
	const gchar *currency;

	currency = venture_money_get_currency(amount);

	if (0 == g_strcmp0(currency, book))
		return venture_metric_new_money(key, label, amount);

	full_key = g_strdup_printf("%s_%s", key, currency);
	full_label = g_strdup_printf("%s (%s)", label, currency);

	return venture_metric_new_money(full_key, full_label, amount);
}

/*
 * Counts the sales whose gross is in @currency; a sale with no gross is
 * the book currency's, as its posting would be.
 */
static gint64
venture_report_count_sales_in(
	GPtrArray	*sales,
	const gchar	*currency,
	const gchar	*book
){
	gint64 count;
	guint i;

	count = 0;

	for (i = 0; i < sales->len; i++)
	{
		g_autoptr(VentureMoney) gross = NULL;
		const gchar *code;

		g_object_get(g_ptr_array_index(sales, i), "gross", &gross, NULL);
		code = (NULL != gross) ? venture_money_get_currency(gross) : book;

		if (0 == g_strcmp0(code, currency))
			count++;
	}

	return count;
}

/*
 * Says, once, that a report with more than one currency kept them apart,
 * which is the book and which are not.
 */
static void
venture_report_note_currencies(
	VentureReportResult	*result,
	GPtrArray		*codes,
	const gchar		*book
){
	g_autoptr(GString) others = NULL;
	g_autofree gchar *note = NULL;
	guint i;

	if (codes->len < 2)
		return;

	others = g_string_new(NULL);

	for (i = 0; i < codes->len; i++)
	{
		if (0 == g_strcmp0(g_ptr_array_index(codes, i), book))
			continue;

		g_string_append_printf(others, "%s%s", (others->len > 0) ? ", " : "",
		                       (const gchar *)g_ptr_array_index(codes, i));
	}

	note = g_strdup_printf(
		"Figures are kept per currency and never converted or added across: "
		"%s is the book currency and comes first; %s %s shown on %s own. "
		"Metrics for another currency carry its code, e.g. revenue_%s.",
		book, others->str, (codes->len > 2) ? "are each" : "is",
		(codes->len > 2) ? "their" : "its",
		(const gchar *)g_ptr_array_index(codes, 1));

	venture_report_result_append_note(result, note);
}

/*
 * Fetches every record matching a query, without the paging limit reports
 * must not inherit.
 */
static GPtrArray *
venture_report_fetch_all(
	VentureContext	 *context,
	VentureQuery	 *query,
	JsonObject	 *options,
	GError		**error
){
	if (!venture_period_report_scope(query, options, error))
		return NULL;
	if ((NULL != options) && json_object_has_member(options, "organization_id") &&
		(VENTURE_TYPE_INVOICE_LINE != venture_query_get_entity_type(query)) &&
		(VENTURE_TYPE_INVENTORY_TXN != venture_query_get_entity_type(query)))
		venture_query_set_organization(query, venture_json_object_get_int(options, "organization_id", 0));
	venture_query_set_limit(query, 0);

	return venture_database_find(venture_context_get_database(context),
	                             query, error);
}

/*
 * The arbitrage trades that finished in @period, per currency, for the
 * operational reports: gains before fees, the fees, and the result. A
 * trade's legs are neither sales nor expenses, so adding the result to
 * a profit counts nothing twice; @out_trades says whether there is
 * anything to show, so a report with no finished trade looks as it
 * always did. The venture filter is the options' venture_id unless
 * @venture_id names one.
 */
static gboolean
venture_report_arbitrage(
	VentureContext		 *context,
	VentureDateRange	 *period,
	JsonObject		 *options,
	gint64			  venture_id,
	GPtrArray		**out_gains,
	GPtrArray		**out_fees,
	GPtrArray		**out_result,
	guint			 *out_trades,
	GError			**error
){
	g_autoptr(GDateTime) as_of = NULL;

	if ((0 == venture_id) && (NULL != options))
		venture_id = venture_json_object_get_int(options, "venture_id", 0);

	/* The same cutoff venture_report_fetch_all() gives the sales and
	 * expenses beside these lines. */
	if ((NULL != options) && json_object_has_member(options, "as_of"))
	{
		as_of = venture_period_report_as_of(options, error);

		if (NULL == as_of)
			return FALSE;
	}

	return venture_arbitrage_realised_totals(context, venture_report_organization(context, options),
	                                         venture_id, period, as_of, out_gains, out_fees, out_result,
	                                         out_trades, error);
}

/* ==========================================================================
 * Profit and loss
 * ========================================================================== */

/*
 * Whether this P&L reads the posted books: an explicit basis option
 * (ledger or accrual; records or operational), else the organization's
 * pnl-basis. The ledger needs the statements module's income statement.
 */
static gboolean
venture_report_pnl_from_ledger(
	VentureContext	*context,
	JsonObject	*options
){
	const gchar *basis = (NULL != options) ? venture_json_object_get_string(options, "basis", NULL) : NULL;
	g_autofree gchar *chosen = NULL;
	gint64 organization_id;

	if (NULL == venture_report_registry_lookup(venture_context_get_report_registry(context), "income_statement"))
		return FALSE;
	if (NULL != basis)
		return 0 == g_strcmp0(basis, "ledger") || 0 == g_strcmp0(basis, "accrual");
	organization_id = (NULL != options) ? venture_json_object_get_int(options, "organization_id", 0) : 0;
	if (0 == organization_id)
		organization_id = venture_context_get_default_organization_id(context);
	{
		g_autoptr(VentureEntity) organization = venture_database_get(venture_context_get_database(context),
			VENTURE_TYPE_ORGANIZATION, organization_id, NULL);
		if (NULL == organization)
			return FALSE;
		g_object_get(organization, "pnl-basis", &chosen, NULL);
	}
	return 0 == g_strcmp0(chosen, "ledger");
}

/*
 * The P&L from the posted books: the income statement's total income,
 * total expenses and net income per currency, laid out as the P&L's lines
 * so the page and the dashboard card read it unchanged. The income
 * statement is the accounting authority; nothing here recomputes it.
 */
static VentureReportResult *
venture_report_pnl_ledger(
	VentureContext		 *context,
	VentureDateRange	 *period,
	JsonObject		 *options,
	GError			**error
){
	VentureReport *statement = venture_report_registry_lookup(venture_context_get_report_registry(context), "income_statement");
	g_autoptr(JsonObject) forwarded = json_object_new();
	g_autoptr(VentureReportResult) income = NULL;
	g_autoptr(VentureReportResult) result = NULL;
	g_autoptr(GPtrArray) currencies = g_ptr_array_new_with_free_func(g_free);
	g_autofree gchar *book = venture_report_book_currency(context, options);
	static const gchar *const passed[] = { "organization_id", "venture_id", "currency", "as_of", "dimension" };
	guint i, row, rows;

	/* Only what both reports mean the same by: "basis" here chooses the
	 * books, there it means accrual or cash, and the books are accrual. */
	for (i = 0; NULL != options && i < G_N_ELEMENTS(passed); i++)
		if (json_object_has_member(options, passed[i]))
			json_object_set_member(forwarded, passed[i], json_node_copy(json_object_get_member(options, passed[i])));
	income = venture_report_generate(statement, context, period, forwarded, error);
	if (NULL == income)
		return NULL;
	rows = venture_report_result_get_row_count(income);
	g_ptr_array_add(currencies, g_strdup(book));
	for (row = 0; row < rows; row++)
	{
		const GValue *currency = venture_report_result_get_cell(income, row, "currency");
		if (NULL != currency && G_VALUE_HOLDS_STRING(currency) && NULL != g_value_get_string(currency) &&
			!g_ptr_array_find_with_equal_func(currencies, g_value_get_string(currency), g_str_equal, NULL))
			g_ptr_array_add(currencies, g_value_dup_string(currency));
	}
	result = venture_report_result_new("Profit and loss", period);
	venture_report_result_add_column(result, "line", "Line", VENTURE_REPORT_COLUMN_TEXT);
	venture_report_result_add_column(result, "currency", "Currency", VENTURE_REPORT_COLUMN_TEXT);
	venture_report_result_add_column(result, "amount", "Amount", VENTURE_REPORT_COLUMN_MONEY);
	for (i = 0; i < currencies->len; i++)
	{
		const gchar *code = g_ptr_array_index(currencies, i);
		g_autoptr(VentureMoney) revenue = venture_money_new_zero(code);
		g_autoptr(VentureMoney) expenses = venture_money_new_zero(code);
		g_autoptr(VentureMoney) profit = venture_money_new_zero(code);
		g_autoptr(VentureMoney) zero = venture_money_new_zero(code);
		struct { const gchar *label; VentureMoney *amount; } lines[7];
		guint j;
		for (row = 0; row < rows; row++)
		{
			const GValue *key = venture_report_result_get_cell(income, row, "key");
			const GValue *currency = venture_report_result_get_cell(income, row, "currency");
			const GValue *current = venture_report_result_get_cell(income, row, "current");
			VentureMoney **slot = NULL;
			if (NULL == key || !G_VALUE_HOLDS_STRING(key) || NULL == currency || !G_VALUE_HOLDS_STRING(currency) ||
				0 != g_strcmp0(g_value_get_string(currency), code) || NULL == current ||
				!G_VALUE_HOLDS(current, VENTURE_TYPE_MONEY) || NULL == g_value_get_boxed(current))
				continue;
			if (0 == g_strcmp0(g_value_get_string(key), "income"))
				slot = &revenue;
			else if (0 == g_strcmp0(g_value_get_string(key), "expenses"))
				slot = &expenses;
			else if (0 == g_strcmp0(g_value_get_string(key), "net_income"))
				slot = &profit;
			if (NULL != slot)
			{
				venture_money_free(*slot);
				*slot = venture_money_copy(g_value_get_boxed(current));
			}
		}
		lines[0].label = "Gross sales";
		lines[0].amount = revenue;
		lines[1].label = "Less refunds";
		lines[1].amount = zero;
		lines[2].label = "Less platform fees";
		lines[2].amount = zero;
		lines[3].label = "Less shipping cost";
		lines[3].amount = zero;
		lines[4].label = "Net revenue";
		lines[4].amount = revenue;
		lines[5].label = "Expenses";
		lines[5].amount = expenses;
		lines[6].label = "Profit";
		lines[6].amount = profit;
		for (j = 0; j < G_N_ELEMENTS(lines); j++)
		{
			venture_report_result_begin_row(result);
			venture_report_result_set_text(result, "line", lines[j].label);
			venture_report_result_set_text(result, "currency", code);
			venture_report_result_set_money(result, "amount", lines[j].amount);
		}
		venture_report_result_add_metric(result, venture_report_currency_metric("revenue", "Net revenue", book, revenue));
		venture_report_result_add_metric(result, venture_report_currency_metric("expenses", "Expenses", book, expenses));
		venture_report_result_add_metric(result, venture_report_currency_metric("profit", "Profit", book, profit));
	}
	venture_report_result_append_note(result, "From the posted books (accrual), the income statement's totals: "
		"income and expense accounts in the period, whatever was paid. basis=records shows the sale and "
		"expense records instead.");
	return g_steal_pointer(&result);
}

static VentureReportResult *
venture_report_pnl_records(
	VentureContext		 *context,
	VentureDateRange	 *period,
	JsonObject		 *options,
	GError			**error
);

static VentureReportResult *
venture_report_pnl(
	VentureContext		 *context,
	VentureDateRange	 *period,
	JsonObject		 *options,
	GError			**error
){
	if (venture_report_pnl_from_ledger(context, options))
		return venture_report_pnl_ledger(context, period, options, error);
	return venture_report_pnl_records(context, period, options, error);
}

static VentureReportResult *
venture_report_pnl_records(
	VentureContext		 *context,
	VentureDateRange	 *period,
	JsonObject		 *options,
	GError			**error
){
	g_autoptr(VentureReportResult) result = NULL;
	g_autoptr(VentureQuery) sales_query = NULL;
	g_autoptr(VentureQuery) expenses_query = NULL;
	g_autoptr(GPtrArray) sales = NULL;
	g_autoptr(GPtrArray) expenses = NULL;
	g_autoptr(GPtrArray) revenue = NULL;
	g_autoptr(GPtrArray) gross = NULL;
	g_autoptr(GPtrArray) fees = NULL;
	g_autoptr(GPtrArray) shipping = NULL;
	g_autoptr(GPtrArray) refunds = NULL;
	g_autoptr(GPtrArray) spent = NULL;
	g_autoptr(GPtrArray) deductible = NULL;
	g_autoptr(GPtrArray) arbitrage_gains = NULL;
	g_autoptr(GPtrArray) arbitrage_fees = NULL;
	g_autoptr(GPtrArray) arbitrage = NULL;
	g_autoptr(GPtrArray) codes = NULL;
	g_autofree gchar *book = NULL;
	gboolean deductible_differs;
	guint skipped;
	guint trades;
	guint i;

	sales_query = venture_report_scoped_query(context, VENTURE_TYPE_SALE,
	                                          "occurred-at", period, options,
	                                          error);

	if (NULL == sales_query)
		return NULL;

	expenses_query = venture_report_scoped_query(context, VENTURE_TYPE_EXPENSE,
	                                             "occurred-at", period, options,
	                                             error);

	if (NULL == expenses_query)
		return NULL;

	sales = venture_report_fetch_all(context, sales_query, options, error);

	if (NULL == sales)
		return NULL;

	expenses = venture_report_fetch_all(context, expenses_query, options, error);

	if (NULL == expenses)
		return NULL;

	if (!venture_report_arbitrage(context, period, options, 0, &arbitrage_gains, &arbitrage_fees,
	                              &arbitrage, &trades, error))
		return NULL;

	book = venture_report_book_currency(context, options);
	skipped = 0;
	revenue = venture_report_net_totals(sales, &skipped);
	gross = venture_report_totals(sales, "gross", &skipped);
	fees = venture_report_totals(sales, "fees", &skipped);
	shipping = venture_report_totals(sales, "shipping-cost", &skipped);
	refunds = venture_report_totals(sales, "refunded", &skipped);
	spent = venture_report_totals(expenses, "amount", &skipped);

	/* The deductible total is tracked separately from the cash total,
	 * because they are different questions: what left the account, and
	 * what may be claimed. */
	deductible = venture_money_totals_new();

	for (i = 0; i < expenses->len; i++)
	{
		g_autoptr(VentureMoney) amount = NULL;

		amount = venture_expense_get_deductible_amount(
			g_ptr_array_index(expenses, i), NULL);

		if ((NULL != amount) && !venture_money_totals_add(deductible, amount, NULL))
			skipped++;
	}

	/* One block of lines per currency, the book currency's first and
	 * always there: a gold organization with no expenses still shows its
	 * profit in gold, and its tickets are a block of their own rather
	 * than a figure dropped for being the minority. */
	codes = venture_report_currencies(book, revenue, gross, fees, shipping,
	                                  refunds, spent, deductible, arbitrage_gains,
	                                  arbitrage_fees, arbitrage, NULL);

	result = venture_report_result_new("Profit and loss", period);

	venture_report_result_add_column(result, "line", "Line",
	                                 VENTURE_REPORT_COLUMN_TEXT);
	venture_report_result_add_column(result, "currency", "Currency",
	                                 VENTURE_REPORT_COLUMN_TEXT);
	venture_report_result_add_column(result, "amount", "Amount",
	                                 VENTURE_REPORT_COLUMN_MONEY);

	deductible_differs = FALSE;

	for (i = 0; i < codes->len; i++)
	{
		const gchar *code;
		g_autoptr(VentureMoney) net = NULL;
		g_autoptr(VentureMoney) expense_total = NULL;
		g_autoptr(VentureMoney) claimable = NULL;
		g_autoptr(VentureMoney) trading = NULL;
		g_autoptr(VentureMoney) operating = NULL;
		g_autoptr(VentureMoney) profit = NULL;
		struct
		{
			const gchar	*label;
			VentureMoney	*amount;
		} lines[11];
		guint n_lines;
		guint j;

		code = g_ptr_array_index(codes, i);
		net = venture_report_amount_in(revenue, code);
		expense_total = venture_report_amount_in(spent, code);
		claimable = venture_report_amount_in(deductible, code);
		trading = venture_report_amount_in(arbitrage, code);

		/* Both sides are in one currency by construction, so the only
		 * way this fails is overflow, which is counted. The finished
		 * trades' result is added in its own currency: their legs are
		 * neither sales nor expenses, so nothing is counted twice. */
		operating = venture_money_subtract(net, expense_total, NULL);
		profit = (NULL != operating) ? venture_money_add(operating, trading, NULL) : NULL;

		if (NULL == profit)
		{
			skipped++;
			profit = venture_money_new_zero(code);
		}

		if (!venture_money_equal(expense_total, claimable))
			deductible_differs = TRUE;

		lines[0].label = "Gross sales";
		lines[0].amount = venture_report_amount_in(gross, code);
		lines[1].label = "Less refunds";
		lines[1].amount = venture_report_amount_in(refunds, code);
		lines[2].label = "Less platform fees";
		lines[2].amount = venture_report_amount_in(fees, code);
		lines[3].label = "Less shipping cost";
		lines[3].amount = venture_report_amount_in(shipping, code);
		lines[4].label = "Net revenue";
		lines[4].amount = venture_money_copy(net);
		lines[5].label = "Expenses";
		lines[5].amount = venture_money_copy(expense_total);
		lines[6].label = "Of which deductible";
		lines[6].amount = venture_money_copy(claimable);
		n_lines = 7;

		/* Arbitrage as its own lines, only when the period finished a
		 * trade: an organization that never trades keeps the P&L it
		 * always had. Gains before fees and the fees are the ledger's
		 * two accounts; the result is what the trades' pages show. */
		if (trades > 0)
		{
			lines[n_lines].label = "Arbitrage gains";
			lines[n_lines++].amount = venture_report_amount_in(arbitrage_gains, code);
			lines[n_lines].label = "Less arbitrage fees";
			lines[n_lines++].amount = venture_report_amount_in(arbitrage_fees, code);
			lines[n_lines].label = "Arbitrage result";
			lines[n_lines++].amount = venture_money_copy(trading);
		}

		lines[n_lines].label = "Profit";
		lines[n_lines++].amount = venture_money_copy(profit);

		for (j = 0; j < n_lines; j++)
		{
			venture_report_result_begin_row(result);
			venture_report_result_set_text(result, "line", lines[j].label);
			venture_report_result_set_text(result, "currency", code);
			venture_report_result_set_money(result, "amount", lines[j].amount);
			venture_money_free(lines[j].amount);
		}

		venture_report_result_add_metric(result,
			venture_report_currency_metric("revenue", "Net revenue", book, net));
		venture_report_result_add_metric(result,
			venture_report_currency_metric("expenses", "Expenses", book, expense_total));
		venture_report_result_add_metric(result,
			venture_report_currency_metric("profit", "Profit", book, profit));

		if (trades > 0)
			venture_report_result_add_metric(result,
				venture_report_currency_metric("arbitrage", "Arbitrage result", book, trading));
	}

	venture_report_result_add_metric(result,
		venture_metric_new_count("sales", "Sales", (gint64)sales->len));

	if (trades > 0)
		venture_report_result_add_metric(result,
			venture_metric_new_count("arbitrage_trades", "Arbitrage trades finished", (gint64)trades));

	if (deductible_differs)
	{
		venture_report_result_set_note(result,
			"The deductible total excludes capitalised costs and anything "
			"still marked for review. Review those before relying on this "
			"for tax.");
	}

	venture_report_note_currencies(result, codes, book);
	venture_report_flag_skipped(result, skipped);

	return g_steal_pointer(&result);
}

/* ==========================================================================
 * Venture performance
 * ========================================================================== */

static VentureReportResult *
venture_report_ventures(
	VentureContext		 *context,
	VentureDateRange	 *period,
	JsonObject		 *options,
	GError			**error
){
	g_autoptr(VentureReportResult) result = NULL;
	g_autoptr(VentureQuery) ventures_query = NULL;
	g_autoptr(GPtrArray) ventures = NULL;
	g_autoptr(GPtrArray) portfolio_revenue = NULL;
	g_autoptr(GPtrArray) portfolio_codes = NULL;
	g_autoptr(GPtrArray) any_gains = NULL;
	g_autoptr(GPtrArray) any_fees = NULL;
	g_autoptr(GPtrArray) any_result = NULL;
	g_autofree gchar *book = NULL;
	guint skipped;
	guint trades;
	guint i;

	ventures_query = venture_query_new(VENTURE_TYPE_VENTURE);
	venture_query_set_organization(ventures_query,
		venture_context_get_default_organization_id(context));

	ventures = venture_report_fetch_all(context, ventures_query, options, error);

	if (NULL == ventures)
		return NULL;

	/* Whether any trade finished in the period decides the column, so a
	 * portfolio that never trades reads as it always did. */
	if (!venture_report_arbitrage(context, period, options, 0, &any_gains, &any_fees, &any_result,
	                              &trades, error))
		return NULL;

	result = venture_report_result_new("Venture performance", period);
	book = venture_report_book_currency(context, options);
	portfolio_revenue = venture_money_totals_new();
	skipped = 0;

	venture_report_result_add_column(result, "venture", "Venture",
	                                 VENTURE_REPORT_COLUMN_TEXT);
	venture_report_result_add_column(result, "type", "Type",
	                                 VENTURE_REPORT_COLUMN_TEXT);
	venture_report_result_add_column(result, "status", "Status",
	                                 VENTURE_REPORT_COLUMN_TEXT);
	venture_report_result_add_column(result, "currency", "Currency",
	                                 VENTURE_REPORT_COLUMN_TEXT);
	venture_report_result_add_column(result, "sales", "Sales",
	                                 VENTURE_REPORT_COLUMN_NUMBER);
	venture_report_result_add_column(result, "revenue", "Net revenue",
	                                 VENTURE_REPORT_COLUMN_MONEY);
	venture_report_result_add_column(result, "expenses", "Expenses",
	                                 VENTURE_REPORT_COLUMN_MONEY);

	if (trades > 0)
		venture_report_result_add_column(result, "arbitrage", "Arbitrage result",
		                                 VENTURE_REPORT_COLUMN_MONEY);

	venture_report_result_add_column(result, "profit", "Profit",
	                                 VENTURE_REPORT_COLUMN_MONEY);

	for (i = 0; i < ventures->len; i++)
	{
		g_autoptr(VentureQuery) sales_query = NULL;
		g_autoptr(VentureQuery) expenses_query = NULL;
		g_autoptr(GPtrArray) sales = NULL;
		g_autoptr(GPtrArray) expenses = NULL;
		g_autoptr(GPtrArray) revenue = NULL;
		g_autoptr(GPtrArray) spent = NULL;
		g_autoptr(GPtrArray) arbitrage_gains = NULL;
		g_autoptr(GPtrArray) arbitrage_fees = NULL;
		g_autoptr(GPtrArray) arbitrage = NULL;
		g_autoptr(GPtrArray) codes = NULL;
		g_autofree gchar *name = NULL;
		g_autofree gchar *type = NULL;
		VentureEntity *venture;
		VentureVentureStatus status;
		gint64 venture_id;
		guint c;

		venture = g_ptr_array_index(ventures, i);
		venture_id = venture_entity_get_id(venture);

		g_object_get(venture, "name", &name, "venture-type", &type,
		             "status", &status, NULL);

		sales_query = venture_query_new(VENTURE_TYPE_SALE);

		if (!venture_query_add_filter_int(sales_query, "venture-id",
		                                  VENTURE_FILTER_OP_EQ, venture_id,
		                                  error))
			return NULL;

		if (!venture_query_set_date_range(sales_query, "occurred-at", period,
		                                  error))
			return NULL;

		expenses_query = venture_query_new(VENTURE_TYPE_EXPENSE);

		if (!venture_query_add_filter_int(expenses_query, "venture-id",
		                                  VENTURE_FILTER_OP_EQ, venture_id,
		                                  error))
			return NULL;

		if (!venture_query_set_date_range(expenses_query, "occurred-at",
		                                  period, error))
			return NULL;

		sales = venture_report_fetch_all(context, sales_query, options, error);
		expenses = venture_report_fetch_all(context, expenses_query, options, error);

		if ((NULL == sales) || (NULL == expenses))
			return NULL;

		revenue = venture_report_net_totals(sales, &skipped);
		spent = venture_report_totals(expenses, "amount", &skipped);

		if ((trades > 0) &&
		    !venture_report_arbitrage(context, period, options, venture_id, &arbitrage_gains,
		                              &arbitrage_fees, &arbitrage, NULL, error))
			return NULL;

		/* One row per currency the venture dealt in, the book
		 * currency's always and first: a venture that sold for gold
		 * and for tickets has two rows, each exact. */
		codes = venture_report_currencies(book, revenue, spent, arbitrage, NULL);

		for (c = 0; c < codes->len; c++)
		{
			const gchar *code;
			g_autoptr(VentureMoney) net = NULL;
			g_autoptr(VentureMoney) cost = NULL;
			g_autoptr(VentureMoney) trading = NULL;
			g_autoptr(VentureMoney) operating = NULL;
			g_autoptr(VentureMoney) profit = NULL;

			code = g_ptr_array_index(codes, c);
			net = venture_report_amount_in(revenue, code);
			cost = venture_report_amount_in(spent, code);
			trading = (NULL != arbitrage) ? venture_report_amount_in(arbitrage, code)
			                              : venture_money_new_zero(code);
			operating = venture_money_subtract(net, cost, NULL);
			profit = (NULL != operating) ? venture_money_add(operating, trading, NULL) : NULL;

			if (NULL == profit)
				skipped++;

			if (!venture_money_totals_add(portfolio_revenue, net, NULL))
				skipped++;

			venture_report_result_begin_row(result);
			venture_report_result_set_text(result, "venture", name);
			venture_report_result_set_text(result, "type", type);
			venture_report_result_set_text(result, "status",
				venture_enum_to_nick(VENTURE_TYPE_VENTURE_STATUS, (gint)status));
			venture_report_result_set_text(result, "currency", code);
			venture_report_result_set_number(result, "sales",
				(gdouble)venture_report_count_sales_in(sales, code, book));
			venture_report_result_set_money(result, "revenue", net);
			venture_report_result_set_money(result, "expenses", cost);

			if (trades > 0)
				venture_report_result_set_money(result, "arbitrage", trading);

			venture_report_result_set_money(result, "profit", profit);
		}
	}

	venture_report_result_add_metric(result,
		venture_metric_new_count("ventures", "Ventures",
		                         (gint64)ventures->len));

	/* "revenue" is the book currency's portfolio revenue, zero when
	 * nothing sold in it; every other currency is "revenue_<CODE>". */
	portfolio_codes = venture_report_currencies(book, portfolio_revenue, NULL);

	for (i = 0; i < portfolio_codes->len; i++)
	{
		g_autoptr(VentureMoney) total = NULL;

		total = venture_report_amount_in(portfolio_revenue,
		                                 g_ptr_array_index(portfolio_codes, i));
		venture_report_result_add_metric(result,
			venture_report_currency_metric("revenue", "Portfolio revenue",
			                               book, total));
	}

	venture_report_note_currencies(result, portfolio_codes, book);
	venture_report_flag_skipped(result, skipped);

	return g_steal_pointer(&result);
}

/* ==========================================================================
 * Category and genre performance
 * ========================================================================== */

/*
 * Groups sales by a product attribute -- genre by default, or any other
 * grouping field the caller names.
 *
 * Genre is the default because it is the question a book venture actually
 * asks: not "how did that title do" but "is this genre worth writing in".
 */
static VentureReportResult *
venture_report_categories(
	VentureContext		 *context,
	VentureDateRange	 *period,
	JsonObject		 *options,
	GError			**error
){
	g_autofree gchar *book = venture_report_book_currency(context, options);
	g_autoptr(VentureReportResult) result = NULL;
	g_autoptr(VentureQuery) sales_query = NULL;
	g_autoptr(GPtrArray) sales = NULL;
	g_autoptr(GHashTable) products = NULL;
	g_autoptr(GHashTable) groups = NULL;
	g_autoptr(GList) keys = NULL;
	g_autofree gchar *title = NULL;
	const gchar *group_by;
	GList *iter;
	guint skipped;
	guint i;

	skipped = 0;
	group_by = (NULL != options)
		? venture_json_object_get_string(options, "group_by", "genre")
		: "genre";

	sales_query = venture_report_scoped_query(context, VENTURE_TYPE_SALE,
	                                          "occurred-at", period, options,
	                                          error);

	if (NULL == sales_query)
		return NULL;

	sales = venture_report_fetch_all(context, sales_query, options, error);

	if (NULL == sales)
		return NULL;

	/* Products are cached as they are needed rather than loaded up front:
	 * a period's sales usually touch a small fraction of the catalogue. */
	products = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free,
	                                 g_object_unref);
	groups = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

	for (i = 0; i < sales->len; i++)
	{
		g_autoptr(VentureMoney) net = NULL;
		VentureEntity *sale;
		VentureEntity *product;
		GPtrArray *bucket;
		g_autofree gchar *group_value = NULL;
		gint64 product_id;

		sale = g_ptr_array_index(sales, i);
		g_object_get(sale, "product-id", &product_id, NULL);

		if (0 == product_id)
			continue;

		product = g_hash_table_lookup(products, &product_id);

		if (NULL == product)
		{
			gint64 *key;

			product = venture_database_get(
				venture_context_get_database(context),
				VENTURE_TYPE_PRODUCT, product_id, NULL);

			if (NULL == product)
				continue;

			key = g_new0(gint64, 1);
			*key = product_id;
			g_hash_table_insert(products, key, product);
		}

		{
			g_autofree gchar *property = NULL;

			property = venture_entity_column_to_property(group_by);

			if (NULL == g_object_class_find_property(
				G_OBJECT_GET_CLASS(product), property))
			{
				g_set_error(error, VENTURE_ERROR,
				            VENTURE_ERROR_INVALID_ARGUMENT,
				            "Products have no \"%s\" to group by", group_by);
				return NULL;
			}

			g_object_get(product, property, &group_value, NULL);
		}

		if (venture_string_is_empty(group_value))
		{
			g_free(group_value);
			group_value = g_strdup("(none)");
		}

		bucket = g_hash_table_lookup(groups, group_value);

		if (NULL == bucket)
		{
			bucket = g_ptr_array_new();
			g_hash_table_insert(groups, g_strdup(group_value), bucket);
		}

		g_ptr_array_add(bucket, sale);
		(void)net;
	}

	title = g_strdup_printf("Performance by %s", group_by);
	result = venture_report_result_new(title, period);

	venture_report_result_add_column(result, "group", group_by,
	                                 VENTURE_REPORT_COLUMN_TEXT);
	venture_report_result_add_column(result, "sales", "Sales",
	                                 VENTURE_REPORT_COLUMN_NUMBER);
	venture_report_result_add_column(result, "units", "Units",
	                                 VENTURE_REPORT_COLUMN_NUMBER);
	venture_report_result_add_column(result, "revenue", "Net revenue",
	                                 VENTURE_REPORT_COLUMN_MONEY);
	venture_report_result_add_column(result, "average", "Average sale",
	                                 VENTURE_REPORT_COLUMN_MONEY);

	keys = g_hash_table_get_keys(groups);
	keys = g_list_sort(keys, (GCompareFunc)g_strcmp0);

	for (iter = keys; NULL != iter; iter = iter->next)
	{
		g_autoptr(VentureMoney) revenue = NULL;
		g_autoptr(GPtrArray) parts = NULL;
		GPtrArray *bucket;
		gint64 units;
		guint j;

		bucket = g_hash_table_lookup(groups, iter->data);
		revenue = venture_report_total_net(bucket, book, &skipped);
		units = 0;

		for (j = 0; j < bucket->len; j++)
		{
			gint64 quantity;

			g_object_get(g_ptr_array_index(bucket, j), "quantity",
			             &quantity, NULL);
			units += quantity;
		}

		venture_report_result_begin_row(result);
		venture_report_result_set_text(result, "group", iter->data);
		venture_report_result_set_number(result, "sales", (gdouble)bucket->len);
		venture_report_result_set_number(result, "units", (gdouble)units);
		venture_report_result_set_money(result, "revenue", revenue);

		if (bucket->len > 0)
		{
			/* Splitting rather than dividing keeps the average exact
			 * and the parts summing back to the total. */
			parts = venture_money_allocate_evenly(revenue, bucket->len, NULL);

			if (NULL != parts)
			{
				venture_report_result_set_money(result, "average",
					g_ptr_array_index(parts, 0));
			}
		}
	}

	{
		GHashTableIter bucket_iter;
		gpointer value;

		g_hash_table_iter_init(&bucket_iter, groups);

		while (g_hash_table_iter_next(&bucket_iter, NULL, &value))
			g_ptr_array_unref(value);
	}

	venture_report_result_add_metric(result,
		venture_metric_new_count("groups", "Distinct values",
		                         (gint64)g_list_length(keys)));

	venture_report_flag_skipped(result, skipped);

	return g_steal_pointer(&result);
}

/* ==========================================================================
 * Inventory
 * ========================================================================== */

/*
 * Where an item is, for a reader: the location's path ("Bank / Vault")
 * when the item names one, else the older free text.
 */
static gchar *
venture_report_item_location(
	VentureDatabase	*database,
	VentureEntity	*item
){
	g_autofree gchar *text = NULL;
	gint64 location_id;

	location_id = 0;
	g_object_get(item, "location-id", &location_id, "location", &text, NULL);

	if (location_id > 0)
	{
		gchar *path;

		path = venture_category_path(database, VENTURE_TYPE_LOCATION,
		                             location_id, NULL);

		if (NULL != path)
			return path;
	}

	return g_steal_pointer(&text);
}

/*
 * Adds @value into the report's per-currency totals, counting an overflow
 * as a skipped amount rather than failing the report.
 */
static void
venture_report_accumulate_totals(
	GPtrArray		 *totals,
	const VentureMoney	 *value,
	guint			 *inout_skipped
){
	if ((NULL != value) && !venture_money_totals_add(totals, value, NULL))
		(*inout_skipped)++;
}

static VentureReportResult *
venture_report_inventory(
	VentureContext		 *context,
	VentureDateRange	 *period,
	JsonObject		 *options,
	GError			**error
){
	g_autoptr(VentureReportResult) result = NULL;
	g_autoptr(VentureQuery) items_query = NULL;
	g_autoptr(GPtrArray) items = NULL;
	g_autoptr(GPtrArray) totals = NULL;
	g_autofree gchar *book = NULL;
	VentureDatabase *database;
	VentureInventoryService *inventory;
	GDateTime *as_of;
	gint64 organization_id;
	gint64 below_reorder;
	guint skipped;
	guint i;

	database = venture_context_get_database(context);
	inventory = venture_inventory_service_get(database);
	as_of = (NULL != period) ? venture_date_range_get_end(period) : NULL;

	organization_id = (NULL != options)
		? venture_json_object_get_int(options, "organization_id", 0) : 0;

	if (0 == organization_id)
		organization_id = venture_context_get_default_organization_id(context);

	/* Totals are in the organization's own currency, not a guess: an
	 * empty GOLD organization shows 0 GOLD, never $0.00. */
	book = venture_posting_service_book_currency(
		venture_database_get_posting_service(database), organization_id, NULL);

	if (venture_string_is_empty(book))
	{
		g_free(book);
		book = g_strdup(venture_money_get_default_currency());
	}

	items_query = venture_query_new(VENTURE_TYPE_INVENTORY_ITEM);
	venture_query_set_organization(items_query, organization_id);

	items = venture_report_fetch_all(context, items_query, options, error);

	if (NULL == items)
		return NULL;

	result = venture_report_result_new("Inventory", period);
	totals = venture_money_totals_new();
	skipped = 0;
	below_reorder = 0;

	venture_report_result_add_column(result, "sku", "SKU",
	                                 VENTURE_REPORT_COLUMN_TEXT);
	venture_report_result_add_column(result, "location", "Location",
	                                 VENTURE_REPORT_COLUMN_TEXT);
	venture_report_result_add_column(result, "on_hand", "On hand",
	                                 VENTURE_REPORT_COLUMN_NUMBER);
	venture_report_result_add_column(result, "reorder_point", "Reorder at",
	                                 VENTURE_REPORT_COLUMN_NUMBER);
	venture_report_result_add_column(result, "currency", "Currency",
	                                 VENTURE_REPORT_COLUMN_TEXT);
	venture_report_result_add_column(result, "unit_cost", "Unit cost",
	                                 VENTURE_REPORT_COLUMN_MONEY);
	venture_report_result_add_column(result, "value", "Value",
	                                 VENTURE_REPORT_COLUMN_MONEY);

	for (i = 0; i < items->len; i++)
	{
		g_autoptr(VentureQuery) txn_query = NULL;
		g_autoptr(GPtrArray) transactions = NULL;
		g_autoptr(GPtrArray) values = NULL;
		g_autoptr(GPtrArray) unit_costs = NULL;
		g_autoptr(VentureMoney) typed_cost = NULL;
		g_autofree gchar *sku = NULL;
		g_autofree gchar *location = NULL;
		VentureEntity *item;
		gint64 on_hand;
		gint64 reorder_point;
		guint j;

		item = g_ptr_array_index(items, i);
		g_object_get(item, "sku", &sku, "unit-cost", &typed_cost,
		             "reorder-point", &reorder_point, NULL);
		location = venture_report_item_location(database, item);

		/*
		 * Quantity on hand is the sum of the signed transactions, never
		 * a stored field, so the figure is auditable and can be
		 * reconstructed for any past date.
		 */
		txn_query = venture_query_new(VENTURE_TYPE_INVENTORY_TXN);

		if (!venture_query_add_filter_int(txn_query, "inventory-item-id",
		                                  VENTURE_FILTER_OP_EQ,
		                                  venture_entity_get_id(item), error))
			return NULL;

		/* Bounded by the period's end but not its start: stock on hand
		 * is a running balance, not a movement within the window. */
		if (NULL != as_of)
		{
			g_autofree gchar *text = NULL;

			text = venture_time_to_string(as_of);

			if (!venture_query_add_filter_string(txn_query, "occurred-at",
			                                     VENTURE_FILTER_OP_LT, text,
			                                     error))
				return NULL;
		}

		transactions = venture_report_fetch_all(context, txn_query, options, error);

		if (NULL == transactions)
			return NULL;

		on_hand = 0;

		for (j = 0; j < transactions->len; j++)
		{
			gint64 quantity;

			g_object_get(g_ptr_array_index(transactions, j), "quantity",
			             &quantity, NULL);
			on_hand += quantity;
		}

		if ((reorder_point > 0) && (on_hand <= reorder_point))
			below_reorder++;

		/*
		 * What the stock cost: the FIFO layers still on hand, one row
		 * per currency they were bought (or made) in, each with the
		 * average cost of the units carrying it. Stock with no layer --
		 * typed in by hand, or the goods module off -- falls back to the
		 * item's typed unit cost times the count, as it always did. Like
		 * inventory_valuation, a past period leaves out layers received
		 * since but cannot undo what was consumed since.
		 */
		values = venture_inventory_service_item_value(inventory,
			venture_entity_get_id(item), as_of, &unit_costs, error);

		if (NULL == values)
			return NULL;

		if (0 == values->len)
		{
			g_autoptr(VentureMoney) value = NULL;

			if (NULL != typed_cost)
			{
				value = venture_money_multiply_int(typed_cost, on_hand, NULL);

				/* A costed item whose value could not be computed is
				 * an exclusion too, not merely an empty cell. */
				if (NULL == value)
					skipped++;
			}

			venture_report_accumulate_totals(totals, value, &skipped);

			venture_report_result_begin_row(result);
			venture_report_result_set_text(result, "sku", sku);
			venture_report_result_set_text(result, "location", location);
			venture_report_result_set_number(result, "on_hand", (gdouble)on_hand);
			venture_report_result_set_number(result, "reorder_point",
			                                 (gdouble)reorder_point);
			venture_report_result_set_text(result, "currency",
				(NULL != typed_cost) ? venture_money_get_currency(typed_cost) : NULL);
			venture_report_result_set_money(result, "unit_cost", typed_cost);
			venture_report_result_set_money(result, "value", value);
			continue;
		}

		for (j = 0; j < values->len; j++)
		{
			const VentureMoney *value;

			value = g_ptr_array_index(values, j);
			venture_report_accumulate_totals(totals, value, &skipped);

			venture_report_result_begin_row(result);
			venture_report_result_set_text(result, "sku", sku);
			venture_report_result_set_text(result, "location", location);
			venture_report_result_set_number(result, "on_hand", (gdouble)on_hand);
			venture_report_result_set_number(result, "reorder_point",
			                                 (gdouble)reorder_point);
			venture_report_result_set_text(result, "currency",
			                               venture_money_get_currency(value));
			venture_report_result_set_money(result, "unit_cost",
			                                g_ptr_array_index(unit_costs, j));
			venture_report_result_set_money(result, "value", value);
		}
	}

	venture_report_result_add_metric(result,
		venture_metric_new_count("items", "Tracked items",
		                         (gint64)items->len));

	/* One figure per currency, never added across: "value" is the book
	 * currency's (zero when nothing is in it), each other currency is
	 * "value_<CODE>". */
	if (NULL == venture_money_totals_lookup(totals, book))
	{
		g_autoptr(VentureMoney) zero = NULL;

		zero = venture_money_new_zero(book);
		venture_money_totals_add(totals, zero, NULL);
	}

	venture_money_totals_sort(totals, book);

	for (i = 0; i < totals->len; i++)
	{
		const VentureMoney *total;
		g_autofree gchar *key = NULL;
		g_autofree gchar *label = NULL;

		total = g_ptr_array_index(totals, i);

		if (0 == g_strcmp0(venture_money_get_currency(total), book))
		{
			key = g_strdup("value");
			label = g_strdup("Inventory value");
		}
		else
		{
			key = g_strdup_printf("value_%s", venture_money_get_currency(total));
			label = g_strdup_printf("Inventory value (%s)",
			                        venture_money_get_currency(total));
		}

		venture_report_result_add_metric(result,
			venture_metric_new_money(key, label, total));
	}

	{
		VentureMetric *metric;

		metric = venture_metric_new_count("below_reorder", "Need reordering",
		                                  below_reorder);
		/* More items below their reorder point is bad news, so the UI
		 * must not colour a rise green. */
		venture_metric_set_higher_is_better(metric, FALSE);
		venture_report_result_add_metric(result, metric);
	}

	venture_report_flag_skipped(result, skipped);

	return g_steal_pointer(&result);
}

/* ==========================================================================
 * Tax
 * ========================================================================== */

static VentureReportResult *
venture_report_tax(
	VentureContext		 *context,
	VentureDateRange	 *period,
	JsonObject		 *options,
	GError			**error
){
	g_autofree gchar *book = venture_report_book_currency(context, options);
	g_autoptr(VentureReportResult) result = NULL;
	g_autoptr(VentureQuery) expenses_query = NULL;
	g_autoptr(GPtrArray) expenses = NULL;
	g_autoptr(GHashTable) buckets = NULL;
	g_autoptr(GList) keys = NULL;
	g_autoptr(VentureMoney) deductible_total = NULL;
	g_autoptr(VentureMoney) review_total = NULL;
	GList *iter;
	gint64 review_count;
	guint skipped;
	guint i;

	expenses_query = venture_report_scoped_query(context, VENTURE_TYPE_EXPENSE,
	                                             "occurred-at", period, options,
	                                             error);

	if (NULL == expenses_query)
		return NULL;

	expenses = venture_report_fetch_all(context, expenses_query, options, error);

	if (NULL == expenses)
		return NULL;

	result = venture_report_result_new("Deductions and write-offs", period);
	buckets = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	review_count = 0;
	skipped = 0;

	venture_report_result_add_column(result, "category", "Category",
	                                 VENTURE_REPORT_COLUMN_TEXT);
	venture_report_result_add_column(result, "count", "Items",
	                                 VENTURE_REPORT_COLUMN_NUMBER);
	venture_report_result_add_column(result, "spent", "Spent",
	                                 VENTURE_REPORT_COLUMN_MONEY);
	venture_report_result_add_column(result, "deductible", "Deductible",
	                                 VENTURE_REPORT_COLUMN_MONEY);

	for (i = 0; i < expenses->len; i++)
	{
		g_autofree gchar *category = NULL;
		VentureEntity *expense;
		VentureDeductibility deductibility;
		GPtrArray *bucket;

		expense = g_ptr_array_index(expenses, i);
		g_object_get(expense, "category", &category,
		             "deductibility", &deductibility, NULL);

		if (venture_string_is_empty(category))
		{
			g_free(category);
			category = g_strdup("(uncategorised)");
		}

		bucket = g_hash_table_lookup(buckets, category);

		if (NULL == bucket)
		{
			bucket = g_ptr_array_new();
			g_hash_table_insert(buckets, g_strdup(category), bucket);
		}

		g_ptr_array_add(bucket, expense);

		if (VENTURE_DEDUCTIBILITY_REVIEW == deductibility)
		{
			g_autoptr(VentureMoney) amount = NULL;

			review_count++;
			g_object_get(expense, "amount", &amount, NULL);

			venture_report_accumulate(&review_total, amount, &skipped);
		}
	}

	keys = g_hash_table_get_keys(buckets);
	keys = g_list_sort(keys, (GCompareFunc)g_strcmp0);

	for (iter = keys; NULL != iter; iter = iter->next)
	{
		g_autoptr(VentureMoney) spent = NULL;
		g_autoptr(VentureMoney) deductible = NULL;
		GPtrArray *bucket;
		guint j;

		bucket = g_hash_table_lookup(buckets, iter->data);
		spent = venture_report_total(bucket, "amount", book, &skipped);
		deductible = venture_money_new_zero(venture_money_get_currency(spent));

		for (j = 0; j < bucket->len; j++)
		{
			g_autoptr(VentureMoney) amount = NULL;

			amount = venture_expense_get_deductible_amount(
				g_ptr_array_index(bucket, j), NULL);

			venture_report_accumulate(&deductible, amount, &skipped);
		}

		venture_report_accumulate(&deductible_total, deductible, &skipped);

		venture_report_result_begin_row(result);
		venture_report_result_set_text(result, "category", iter->data);
		venture_report_result_set_number(result, "count", (gdouble)bucket->len);
		venture_report_result_set_money(result, "spent", spent);
		venture_report_result_set_money(result, "deductible", deductible);
	}

	{
		GHashTableIter bucket_iter;
		gpointer value;

		g_hash_table_iter_init(&bucket_iter, buckets);

		while (g_hash_table_iter_next(&bucket_iter, NULL, &value))
			g_ptr_array_unref(value);
	}

	venture_report_result_add_metric(result,
		venture_metric_new_money("deductible", "Total deductible",
		                         deductible_total));

	{
		VentureMetric *metric;

		metric = venture_metric_new_count("review", "Awaiting review",
		                                  review_count);
		venture_metric_set_higher_is_better(metric, FALSE);
		venture_report_result_add_metric(result, metric);
	}

	if (review_count > 0)
	{
		g_autofree gchar *amount_text = NULL;
		g_autofree gchar *note = NULL;

		if (NULL == review_total)
			review_total = venture_money_new_zero(book);

		amount_text = venture_money_to_display_string(review_total, TRUE);
		note = g_strdup_printf(
			"%" G_GINT64_FORMAT " expenses totalling %s are still marked "
			"for review and count as zero here. Classify them before "
			"filing.", review_count, amount_text);

		venture_report_result_set_note(result, note);
	}

	venture_report_flag_skipped(result, skipped);

	return g_steal_pointer(&result);
}

/* ==========================================================================
 * Campaigns and pipeline
 * ========================================================================== */

static VentureReportResult *
venture_report_campaigns(
	VentureContext		 *context,
	VentureDateRange	 *period,
	JsonObject		 *options,
	GError			**error
){
	g_autofree gchar *book = venture_report_book_currency(context, options);
	g_autoptr(VentureReportResult) result = NULL;
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GPtrArray) campaigns = NULL;
	g_autoptr(VentureMoney) total_spend = NULL;
	g_autoptr(VentureMoney) total_revenue = NULL;
	guint skipped;
	guint i;

	query = venture_report_scoped_query(context, VENTURE_TYPE_CAMPAIGN,
	                                    "started-at", period, options, error);

	if (NULL == query)
		return NULL;

	campaigns = venture_report_fetch_all(context, query, options, error);

	if (NULL == campaigns)
		return NULL;

	result = venture_report_result_new("Campaign performance", period);
	skipped = 0;
	total_spend = venture_report_total(campaigns, "spend", book, &skipped);
	total_revenue = venture_report_total(campaigns, "revenue", book, &skipped);

	venture_report_result_add_column(result, "campaign", "Campaign",
	                                 VENTURE_REPORT_COLUMN_TEXT);
	venture_report_result_add_column(result, "channel", "Channel",
	                                 VENTURE_REPORT_COLUMN_TEXT);
	venture_report_result_add_column(result, "spend", "Spend",
	                                 VENTURE_REPORT_COLUMN_MONEY);
	venture_report_result_add_column(result, "revenue", "Revenue",
	                                 VENTURE_REPORT_COLUMN_MONEY);
	venture_report_result_add_column(result, "roi", "Return",
	                                 VENTURE_REPORT_COLUMN_PERCENT);
	venture_report_result_add_column(result, "conversions", "Conversions",
	                                 VENTURE_REPORT_COLUMN_NUMBER);

	for (i = 0; i < campaigns->len; i++)
	{
		g_autoptr(VentureMoney) spend = NULL;
		g_autoptr(VentureMoney) revenue = NULL;
		g_autofree gchar *name = NULL;
		g_autofree gchar *channel = NULL;
		VentureEntity *campaign;
		gint64 conversions;

		campaign = g_ptr_array_index(campaigns, i);
		g_object_get(campaign, "name", &name, "channel", &channel,
		             "spend", &spend, "revenue", &revenue,
		             "conversions", &conversions, NULL);

		venture_report_result_begin_row(result);
		venture_report_result_set_text(result, "campaign", name);
		venture_report_result_set_text(result, "channel", channel);
		venture_report_result_set_money(result, "spend", spend);
		venture_report_result_set_money(result, "revenue", revenue);
		venture_report_result_set_number(result, "roi",
			venture_campaign_get_roi(VENTURE_CAMPAIGN(campaign)));
		venture_report_result_set_number(result, "conversions",
		                                 (gdouble)conversions);
	}

	venture_report_result_add_metric(result,
		venture_metric_new_money("spend", "Total spend", total_spend));
	venture_report_result_add_metric(result,
		venture_metric_new_money("revenue", "Attributed revenue",
		                         total_revenue));

	venture_report_flag_skipped(result, skipped);

	return g_steal_pointer(&result);
}

static VentureReportResult *
venture_report_pipeline(
	VentureContext		 *context,
	VentureDateRange	 *period,
	JsonObject		 *options,
	GError			**error
){
	g_autofree gchar *book = venture_report_book_currency(context, options);
	g_autoptr(VentureReportResult) result = NULL;
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GPtrArray) deals = NULL;
	g_autoptr(VentureMoney) open_value = NULL;
	g_autoptr(VentureMoney) weighted_value = NULL;
	g_auto(GStrv) stages = NULL;
	gsize s;
	guint skipped;
	guint i;

	query = venture_query_new(VENTURE_TYPE_DEAL);
	venture_query_set_organization(query,
		venture_context_get_default_organization_id(context));

	if (NULL != options && json_object_has_member(options, "pipeline_id"))
		venture_query_add_filter_int(query, "pipeline-id", VENTURE_FILTER_OP_EQ,
			venture_json_object_get_int(options, "pipeline_id", 0), NULL);

	deals = venture_report_fetch_all(context, query, options, error);

	if (NULL == deals)
		return NULL;

	result = venture_report_result_new("Deal pipeline", period);
	skipped = 0;

	venture_report_result_add_column(result, "stage", "Stage",
	                                 VENTURE_REPORT_COLUMN_TEXT);
	venture_report_result_add_column(result, "count", "Deals",
	                                 VENTURE_REPORT_COLUMN_NUMBER);
	venture_report_result_add_column(result, "value", "Value",
	                                 VENTURE_REPORT_COLUMN_MONEY);
	venture_report_result_add_column(result, "weighted", "Weighted",
	                                 VENTURE_REPORT_COLUMN_MONEY);

	/* Iterating the enum rather than the data means empty stages still
	 * appear, which is what makes a pipeline readable as a funnel. */
	stages = venture_enum_list_nicks(VENTURE_TYPE_DEAL_STAGE);

	for (s = 0; NULL != stages[s]; s++)
	{
		g_autoptr(VentureMoney) stage_value = NULL;
		g_autoptr(VentureMoney) stage_weighted = NULL;
		gint stage_enum;
		gint64 count;

		if (!venture_enum_from_nick(VENTURE_TYPE_DEAL_STAGE, stages[s],
		                            &stage_enum))
			continue;

		count = 0;

		for (i = 0; i < deals->len; i++)
		{
			g_autoptr(VentureMoney) value = NULL;
			g_autoptr(VentureMoney) weighted = NULL;
			VentureEntity *deal;
			VentureDealStage stage;

			deal = g_ptr_array_index(deals, i);
			g_object_get(deal, "stage", &stage, "value", &value, NULL);

			if ((gint)stage != stage_enum)
				continue;

			count++;

			venture_report_accumulate(&stage_value, value, &skipped);

			weighted = venture_deal_get_weighted_value(VENTURE_DEAL(deal),
			                                           NULL);
			venture_report_accumulate(&stage_weighted, weighted, &skipped);
		}

		if (!venture_deal_stage_is_closed((VentureDealStage)stage_enum))
		{
			venture_report_accumulate(&open_value, stage_value, &skipped);
			venture_report_accumulate(&weighted_value, stage_weighted,
			                          &skipped);
		}

		/* An empty stage still shows a zero rather than a blank, which
		 * is what keeps the funnel readable as a funnel. */
		if (NULL == stage_value)
			stage_value = venture_money_new_zero(book);

		if (NULL == stage_weighted)
			stage_weighted = venture_money_new_zero(book);

		venture_report_result_begin_row(result);
		venture_report_result_set_text(result, "stage", stages[s]);
		venture_report_result_set_number(result, "count", (gdouble)count);
		venture_report_result_set_money(result, "value", stage_value);
		venture_report_result_set_money(result, "weighted", stage_weighted);
	}

	venture_report_result_add_metric(result,
		venture_metric_new_money("open", "Open pipeline", open_value));
	venture_report_result_add_metric(result,
		venture_metric_new_money("weighted", "Weighted pipeline",
		                         weighted_value));

	venture_report_flag_skipped(result, skipped);

	return g_steal_pointer(&result);
}

/* ==========================================================================
 * Monthly series
 * ========================================================================== */

static VentureReportResult *
venture_report_monthly(
	VentureContext		 *context,
	VentureDateRange	 *period,
	JsonObject		 *options,
	GError			**error
){
	g_autoptr(VentureReportResult) result = NULL;
	g_autoptr(GPtrArray) months = NULL;
	g_autoptr(GPtrArray) seen = NULL;
	g_autoptr(GPtrArray) any_gains = NULL;
	g_autoptr(GPtrArray) any_fees = NULL;
	g_autoptr(GPtrArray) any_result = NULL;
	g_autofree gchar *book = NULL;
	guint skipped;
	guint trades;
	guint i;

	skipped = 0;
	trades = 0;

	/* A column for arbitrage only when the period finished a trade. */
	if ((NULL != period) &&
	    !venture_report_arbitrage(context, period, options, 0, &any_gains, &any_fees, &any_result,
	                              &trades, error))
		return NULL;

	result = venture_report_result_new("Monthly revenue and expenses", period);
	book = venture_report_book_currency(context, options);
	seen = g_ptr_array_new_with_free_func(g_free);
	venture_report_add_code(seen, book);

	venture_report_result_add_column(result, "month", "Month",
	                                 VENTURE_REPORT_COLUMN_TEXT);
	venture_report_result_add_column(result, "currency", "Currency",
	                                 VENTURE_REPORT_COLUMN_TEXT);
	venture_report_result_add_column(result, "sales", "Sales",
	                                 VENTURE_REPORT_COLUMN_NUMBER);
	venture_report_result_add_column(result, "revenue", "Net revenue",
	                                 VENTURE_REPORT_COLUMN_MONEY);
	venture_report_result_add_column(result, "expenses", "Expenses",
	                                 VENTURE_REPORT_COLUMN_MONEY);

	if (trades > 0)
		venture_report_result_add_column(result, "arbitrage", "Arbitrage result",
		                                 VENTURE_REPORT_COLUMN_MONEY);

	venture_report_result_add_column(result, "profit", "Profit",
	                                 VENTURE_REPORT_COLUMN_MONEY);

	if (NULL == period)
		return g_steal_pointer(&result);

	months = venture_date_range_split_by_month(period);

	for (i = 0; i < months->len; i++)
	{
		g_autoptr(VentureQuery) sales_query = NULL;
		g_autoptr(VentureQuery) expenses_query = NULL;
		g_autoptr(GPtrArray) sales = NULL;
		g_autoptr(GPtrArray) expenses = NULL;
		g_autoptr(GPtrArray) revenue = NULL;
		g_autoptr(GPtrArray) spent = NULL;
		g_autoptr(GPtrArray) arbitrage_gains = NULL;
		g_autoptr(GPtrArray) arbitrage_fees = NULL;
		g_autoptr(GPtrArray) arbitrage = NULL;
		g_autoptr(GPtrArray) codes = NULL;
		VentureDateRange *month;
		guint c;

		month = g_ptr_array_index(months, i);

		sales_query = venture_report_scoped_query(context, VENTURE_TYPE_SALE,
		                                          "occurred-at", month,
		                                          options, error);

		if (NULL == sales_query)
			return NULL;

		expenses_query = venture_report_scoped_query(context,
			VENTURE_TYPE_EXPENSE, "occurred-at", month, options, error);

		if (NULL == expenses_query)
			return NULL;

		sales = venture_report_fetch_all(context, sales_query, options, error);
		expenses = venture_report_fetch_all(context, expenses_query, options, error);

		if ((NULL == sales) || (NULL == expenses))
			return NULL;

		revenue = venture_report_net_totals(sales, &skipped);
		spent = venture_report_totals(expenses, "amount", &skipped);

		if ((trades > 0) &&
		    !venture_report_arbitrage(context, month, options, 0, &arbitrage_gains, &arbitrage_fees,
		                              &arbitrage, NULL, error))
			return NULL;

		/* A row per month per currency: the book currency's every
		 * month, so the series has no holes, and another currency's
		 * only in a month that has something in it. */
		codes = venture_report_currencies(book, revenue, spent, arbitrage, NULL);

		for (c = 0; c < codes->len; c++)
		{
			const gchar *code;
			g_autoptr(VentureMoney) net = NULL;
			g_autoptr(VentureMoney) cost = NULL;
			g_autoptr(VentureMoney) trading = NULL;
			g_autoptr(VentureMoney) operating = NULL;
			g_autoptr(VentureMoney) profit = NULL;

			code = g_ptr_array_index(codes, c);
			venture_report_add_code(seen, code);
			net = venture_report_amount_in(revenue, code);
			cost = venture_report_amount_in(spent, code);
			trading = (NULL != arbitrage) ? venture_report_amount_in(arbitrage, code)
			                              : venture_money_new_zero(code);
			operating = venture_money_subtract(net, cost, NULL);
			profit = (NULL != operating) ? venture_money_add(operating, trading, NULL) : NULL;

			if (NULL == profit)
				skipped++;

			venture_report_result_begin_row(result);
			venture_report_result_set_text(result, "month",
			                               venture_date_range_get_label(month));
			venture_report_result_set_text(result, "currency", code);
			venture_report_result_set_number(result, "sales",
				(gdouble)venture_report_count_sales_in(sales, code, book));
			venture_report_result_set_money(result, "revenue", net);
			venture_report_result_set_money(result, "expenses", cost);

			if (trades > 0)
				venture_report_result_set_money(result, "arbitrage", trading);

			venture_report_result_set_money(result, "profit", profit);
		}
	}

	g_ptr_array_sort_with_data(seen, venture_report_compare_code, book);
	venture_report_note_currencies(result, seen, book);
	venture_report_flag_skipped(result, skipped);

	return g_steal_pointer(&result);
}

/* ==========================================================================
 * Ideas
 * ========================================================================== */

static VentureReportResult *
venture_report_ideas(
	VentureContext		 *context,
	VentureDateRange	 *period,
	JsonObject		 *options,
	GError			**error
){
	g_autoptr(VentureReportResult) result = NULL;
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GPtrArray) ideas = NULL;
	guint i;

	query = venture_query_new(VENTURE_TYPE_IDEA);
	venture_query_set_organization(query,
		venture_context_get_default_organization_id(context));

	ideas = venture_report_fetch_all(context, query, options, error);

	if (NULL == ideas)
		return NULL;

	result = venture_report_result_new("Idea pipeline", period);

	venture_report_result_add_column(result, "title", "Idea",
	                                 VENTURE_REPORT_COLUMN_TEXT);
	venture_report_result_add_column(result, "status", "Status",
	                                 VENTURE_REPORT_COLUMN_TEXT);
	venture_report_result_add_column(result, "score", "Score",
	                                 VENTURE_REPORT_COLUMN_NUMBER);
	venture_report_result_add_column(result, "opportunity", "Opportunity",
	                                 VENTURE_REPORT_COLUMN_NUMBER);
	venture_report_result_add_column(result, "confidence", "Confidence",
	                                 VENTURE_REPORT_COLUMN_NUMBER);
	venture_report_result_add_column(result, "effort", "Effort",
	                                 VENTURE_REPORT_COLUMN_NUMBER);
	venture_report_result_add_column(result, "estimated_revenue",
	                                 "Est. revenue",
	                                 VENTURE_REPORT_COLUMN_MONEY);

	/* Highest score first: the point of the report is to answer "what
	 * should I actually do next", which a creation-ordered list does not.
	 * The ordering is done by the selection pass inside the loop below,
	 * because the score is computed rather than stored and a plain sort
	 * comparator would recompute it O(n log n) times. */
	for (i = 0; i < ideas->len; i++)
	{
		g_autoptr(VentureMoney) estimated = NULL;
		g_autofree gchar *title = NULL;
		VentureEntity *idea;
		VentureIdeaStatus status;
		gint64 opportunity;
		gint64 confidence;
		gint64 effort;
		guint best;
		guint j;

		/* Selection sort by score, done in place so the array stays the
		 * caller's to free. The idea list is small enough that this
		 * costs nothing worth optimising. */
		best = i;

		for (j = i + 1; j < ideas->len; j++)
		{
			if (venture_idea_get_score(g_ptr_array_index(ideas, j)) >
			    venture_idea_get_score(g_ptr_array_index(ideas, best)))
				best = j;
		}

		if (best != i)
		{
			gpointer swap;

			swap = g_ptr_array_index(ideas, i);
			ideas->pdata[i] = g_ptr_array_index(ideas, best);
			ideas->pdata[best] = swap;
		}

		idea = g_ptr_array_index(ideas, i);

		g_object_get(idea, "title", &title, "status", &status,
		             "opportunity", &opportunity, "confidence", &confidence,
		             "effort", &effort, "estimated-revenue", &estimated,
		             NULL);

		venture_report_result_begin_row(result);
		venture_report_result_set_text(result, "title", title);
		venture_report_result_set_text(result, "status",
			venture_enum_to_nick(VENTURE_TYPE_IDEA_STATUS, (gint)status));
		venture_report_result_set_number(result, "score",
			venture_idea_get_score(VENTURE_IDEA(idea)));
		venture_report_result_set_number(result, "opportunity",
		                                 (gdouble)opportunity);
		venture_report_result_set_number(result, "confidence",
		                                 (gdouble)confidence);
		venture_report_result_set_number(result, "effort", (gdouble)effort);
		venture_report_result_set_money(result, "estimated_revenue", estimated);
	}

	venture_report_result_add_metric(result,
		venture_metric_new_count("ideas", "Ideas", (gint64)ideas->len));

	return g_steal_pointer(&result);
}

/* ==========================================================================
 * Registration
 * ========================================================================== */

/* ==========================================================================
 * The software factory
 * ========================================================================== */

/*
 * A record's product name, or a dash. Products belong to the sales module,
 * which the factory suggests rather than requires, so the lookup may find
 * nothing and the report still runs.
 */
static gchar *
venture_report_product_label(
	VentureContext	*context,
	gint64		 product_id
){
	g_autoptr(VentureEntity) product = NULL;
	GType product_type;

	if (0 == product_id)
		return g_strdup("\xe2\x80\x94");

	product_type = venture_entity_registry_lookup(
		venture_context_get_entity_registry(context), "product");

	if (G_TYPE_INVALID != product_type)
		product = venture_database_get(venture_context_get_database(context),
		                               product_type, product_id, NULL);

	if (NULL == product)
		return g_strdup_printf("product #%" G_GINT64_FORMAT, product_id);

	return venture_entity_get_display_name(product);
}

/*
 * How many rows of @type point at @field = @id, and optionally how many of
 * those have @status_field equal to @status_nick.
 */
static gint64
venture_report_count_pointing_at(
	VentureContext	*context,
	GType		 type,
	const gchar	*field,
	gint64		 id,
	const gchar	*status_field,
	const gchar	*status_nick
){
	g_autoptr(VentureQuery) query = NULL;

	query = venture_query_new(type);

	if (!venture_query_add_filter_int(query, field, VENTURE_FILTER_OP_EQ, id,
	                                  NULL))
		return 0;

	/* "!nick" counts everything but: the tickets a release shipped are
	 * the ones marked against it that were not cancelled. */
	if ((NULL != status_field) && ('!' == status_nick[0]))
	{
		if (!venture_query_add_filter_string(query, status_field,
		                                     VENTURE_FILTER_OP_NE,
		                                     status_nick + 1, NULL))
			return 0;
	}
	else if ((NULL != status_field) &&
	         !venture_query_add_filter_string(query, status_field,
	                                          VENTURE_FILTER_OP_EQ,
	                                          status_nick, NULL))
	{
		return 0;
	}

	return MAX(venture_database_count(venture_context_get_database(context),
	                                  query, NULL), 0);
}

/*
 * Releases released in the period: what each carried and how it was built
 * and deployed.
 */
static VentureReportResult *
venture_report_releases(
	VentureContext		 *context,
	VentureDateRange	 *period,
	JsonObject		 *options,
	GError			**error
){
	g_autoptr(VentureReportResult) result = NULL;
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GPtrArray) releases = NULL;
	gint64 shipped_total;
	gint64 failed_total;
	gint64 released_total;
	gint64 yanked_total;
	guint i;

	query = venture_query_new(VENTURE_TYPE_RELEASE);
	venture_query_set_organization(query,
		venture_context_get_default_organization_id(context));

	if (!venture_query_set_date_range(query, "released-at", period, error))
		return NULL;

	/* An unbounded period filters nothing, and a release that never went
	 * out has no release date: without this, "all time" lists the plans
	 * beside the releases and counts them as shipped. */
	if (!venture_query_add_filter(query, "released-at",
	                              VENTURE_FILTER_OP_NOT_NULL, NULL, error))
		return NULL;

	if (!venture_query_add_order(query, "released-at", VENTURE_SORT_DESCENDING,
	                             error))
		return NULL;

	releases = venture_report_fetch_all(context, query, options, error);

	if (NULL == releases)
		return NULL;

	result = venture_report_result_new("Releases", period);
	shipped_total = 0;
	failed_total = 0;
	released_total = 0;
	yanked_total = 0;

	venture_report_result_add_column(result, "version", "Version",
	                                 VENTURE_REPORT_COLUMN_TEXT);
	venture_report_result_add_column(result, "product", "Product",
	                                 VENTURE_REPORT_COLUMN_TEXT);
	venture_report_result_add_column(result, "status", "Status",
	                                 VENTURE_REPORT_COLUMN_TEXT);
	venture_report_result_add_column(result, "released", "Released",
	                                 VENTURE_REPORT_COLUMN_TEXT);
	venture_report_result_add_column(result, "tickets", "Tickets",
	                                 VENTURE_REPORT_COLUMN_NUMBER);
	venture_report_result_add_column(result, "builds_ok", "Builds green",
	                                 VENTURE_REPORT_COLUMN_NUMBER);
	venture_report_result_add_column(result, "builds_failed", "Builds red",
	                                 VENTURE_REPORT_COLUMN_NUMBER);
	venture_report_result_add_column(result, "deployments", "Deployed",
	                                 VENTURE_REPORT_COLUMN_NUMBER);

	for (i = 0; i < releases->len; i++)
	{
		g_autofree gchar *version = NULL;
		g_autofree gchar *product = NULL;
		g_autofree gchar *released = NULL;
		g_autoptr(GDateTime) released_at = NULL;
		VentureEntity *release;
		VentureReleaseStatus status;
		gint64 product_id = 0;
		gint64 id;
		gint64 tickets;
		gint64 ok;
		gint64 failed;
		gint64 deployed;

		release = g_ptr_array_index(releases, i);
		id = venture_entity_get_id(release);
		g_object_get(release, "number", &version, "status", &status,
		             "released-at", &released_at, "product-id", &product_id,
		             NULL);

		product = venture_report_product_label(context, product_id);
		released = (NULL != released_at)
			? venture_time_to_date_string(released_at, NULL) : g_strdup("");

		tickets = venture_report_count_pointing_at(context, VENTURE_TYPE_TICKET,
		                                           "release-id", id, "status",
		                                           "!cancelled");
		ok = venture_report_count_pointing_at(context, VENTURE_TYPE_BUILD,
		                                      "release-id", id, "status",
		                                      "succeeded");
		failed = venture_report_count_pointing_at(context, VENTURE_TYPE_BUILD,
		                                          "release-id", id, "status",
		                                          "failed");
		deployed = venture_report_count_pointing_at(context,
		                                            VENTURE_TYPE_DEPLOYMENT,
		                                            "release-id", id, "status",
		                                            "succeeded");

		/* Every release that went out in the period has its row, and a
		 * yanked one says so. The headline counts what is still out: a
		 * withdrawn release shipped nothing anybody is running. */
		if (VENTURE_RELEASE_STATUS_RELEASED == status)
		{
			released_total++;
			shipped_total += tickets;
		}
		else if (VENTURE_RELEASE_STATUS_YANKED == status)
		{
			yanked_total++;
		}

		failed_total += failed;

		venture_report_result_begin_row(result);
		venture_report_result_set_text(result, "version", version);
		venture_report_result_set_text(result, "product", product);
		venture_report_result_set_text(result, "status",
			venture_enum_to_nick(VENTURE_TYPE_RELEASE_STATUS, (gint)status));
		venture_report_result_set_text(result, "released", released);
		venture_report_result_set_number(result, "tickets", (gdouble)tickets);
		venture_report_result_set_number(result, "builds_ok", (gdouble)ok);
		venture_report_result_set_number(result, "builds_failed",
		                                 (gdouble)failed);
		venture_report_result_set_number(result, "deployments",
		                                 (gdouble)deployed);
	}

	venture_report_result_add_metric(result,
		venture_metric_new_count("releases", "Releases", released_total));
	venture_report_result_add_metric(result,
		venture_metric_new_count("yanked", "Yanked", yanked_total));
	venture_report_result_add_metric(result,
		venture_metric_new_count("tickets", "Tickets shipped", shipped_total));
	venture_report_result_add_metric(result,
		venture_metric_new_count("failed_builds", "Failed builds",
		                         failed_total));

	return g_steal_pointer(&result);
}

/*
 * Lead time: from a ticket being created to the release that carried it
 * going out. One row per release in the period, averaged over its tickets,
 * with the median across every ticket as the headline.
 *
 * Measured to the release rather than to "done", because done is a column
 * on a board and released is a fact a customer can observe. A ticket
 * finished in March and released in June took until June.
 */
static gint
venture_report_compare_double(
	gconstpointer	a,
	gconstpointer	b
){
	gdouble left;
	gdouble right;

	left = *(const gdouble *)a;
	right = *(const gdouble *)b;

	return (left < right) ? -1 : (left > right) ? 1 : 0;
}

static VentureReportResult *
venture_report_lead_time(
	VentureContext		 *context,
	VentureDateRange	 *period,
	JsonObject		 *options,
	GError			**error
){
	g_autoptr(VentureReportResult) result = NULL;
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GPtrArray) releases = NULL;
	g_autoptr(GArray) all_days = NULL;
	gdouble total_days;
	guint counted;
	guint i;

	query = venture_query_new(VENTURE_TYPE_RELEASE);
	venture_query_set_organization(query,
		venture_context_get_default_organization_id(context));

	if (!venture_query_add_filter_string(query, "status", VENTURE_FILTER_OP_EQ,
	                                     "released", error))
		return NULL;

	if (!venture_query_set_date_range(query, "released-at", period, error))
		return NULL;

	if (!venture_query_add_order(query, "released-at", VENTURE_SORT_ASCENDING,
	                             error))
		return NULL;

	releases = venture_report_fetch_all(context, query, options, error);

	if (NULL == releases)
		return NULL;

	result = venture_report_result_new("Lead time", period);
	all_days = g_array_new(FALSE, FALSE, sizeof(gdouble));
	total_days = 0.0;
	counted = 0;

	venture_report_result_add_column(result, "version", "Release",
	                                 VENTURE_REPORT_COLUMN_TEXT);
	venture_report_result_add_column(result, "released", "Released",
	                                 VENTURE_REPORT_COLUMN_TEXT);
	venture_report_result_add_column(result, "tickets", "Tickets",
	                                 VENTURE_REPORT_COLUMN_NUMBER);
	venture_report_result_add_column(result, "average", "Average days",
	                                 VENTURE_REPORT_COLUMN_NUMBER);
	venture_report_result_add_column(result, "longest", "Longest days",
	                                 VENTURE_REPORT_COLUMN_NUMBER);

	for (i = 0; i < releases->len; i++)
	{
		g_autoptr(VentureQuery) tickets_query = NULL;
		g_autoptr(GPtrArray) tickets = NULL;
		g_autoptr(GDateTime) released_at = NULL;
		g_autofree gchar *version = NULL;
		g_autofree gchar *released = NULL;
		VentureEntity *release;
		gdouble sum;
		gdouble longest;
		guint n;
		guint j;

		release = g_ptr_array_index(releases, i);
		g_object_get(release, "number", &version, "released-at",
		             &released_at, NULL);

		if (NULL == released_at)
			continue;

		tickets_query = venture_query_new(VENTURE_TYPE_TICKET);

		if (!venture_query_add_filter_int(tickets_query, "release-id",
		                                  VENTURE_FILTER_OP_EQ,
		                                  venture_entity_get_id(release), error))
			return NULL;

		tickets = venture_report_fetch_all(context, tickets_query, options, error);

		if (NULL == tickets)
			return NULL;

		sum = 0.0;
		longest = 0.0;
		n = 0;

		for (j = 0; j < tickets->len; j++)
		{
			VentureEntity *ticket;
			GDateTime *created;
			gdouble days;

			ticket = g_ptr_array_index(tickets, j);
			created = venture_entity_get_created_at(ticket);

			if (NULL == created)
				continue;

			/* Cancelled work did not ship, so it has no lead time. */
			{
				VentureTicketStatus ticket_status;

				g_object_get(ticket, "status", &ticket_status, NULL);

				if (VENTURE_TICKET_STATUS_CANCELLED == ticket_status)
					continue;
			}

			days = (gdouble)g_date_time_difference(released_at, created)
			       / (gdouble)G_TIME_SPAN_DAY;

			/* A ticket created after its release is a data-entry
			 * order, not a negative lead time. */
			if (days < 0.0)
				days = 0.0;

			sum += days;
			longest = MAX(longest, days);
			n++;
			g_array_append_val(all_days, days);
		}

		released = venture_time_to_date_string(released_at, NULL);

		venture_report_result_begin_row(result);
		venture_report_result_set_text(result, "version", version);
		venture_report_result_set_text(result, "released", released);
		venture_report_result_set_number(result, "tickets", (gdouble)n);
		venture_report_result_set_number(result, "average",
		                                 (n > 0) ? sum / n : 0.0);
		venture_report_result_set_number(result, "longest", longest);

		total_days += sum;
		counted += n;
	}

	if (all_days->len > 0)
	{
		gdouble median;

		g_array_sort(all_days, venture_report_compare_double);

		if (0 == (all_days->len % 2))
			median = (g_array_index(all_days, gdouble, all_days->len / 2 - 1) +
			          g_array_index(all_days, gdouble, all_days->len / 2)) / 2.0;
		else
			median = g_array_index(all_days, gdouble, all_days->len / 2);

		venture_report_result_add_metric(result,
			venture_metric_new_number("median", "Median lead time (days)",
			                          median));
	}

	venture_report_result_add_metric(result,
		venture_metric_new_number("average", "Average lead time (days)",
		                          (counted > 0) ? total_days / counted : 0.0));
	venture_report_result_add_metric(result,
		venture_metric_new_count("tickets", "Tickets measured",
		                         (gint64)counted));
	venture_report_result_add_metric(result,
		venture_metric_new_count("releases", "Releases",
		                         (gint64)releases->len));

	if (0 == counted)
		venture_report_result_set_note(result,
			"No ticket in the period is marked as fixed in a released "
			"release. Set a ticket's Fixed in field to measure it.");

	return g_steal_pointer(&result);
}

/*
 * Incidents that started in the period, with how long each took to resolve
 * and the mean across those that were.
 */
static VentureReportResult *
venture_report_incidents(
	VentureContext		 *context,
	VentureDateRange	 *period,
	JsonObject		 *options,
	GError			**error
){
	g_autoptr(VentureReportResult) result = NULL;
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GPtrArray) incidents = NULL;
	gdouble total_hours;
	guint resolved;
	guint open;
	guint i;

	query = venture_query_new(VENTURE_TYPE_INCIDENT);
	venture_query_set_organization(query,
		venture_context_get_default_organization_id(context));

	if (!venture_query_set_date_range(query, "started-at", period, error))
		return NULL;

	if (!venture_query_add_order(query, "started-at", VENTURE_SORT_DESCENDING,
	                             error))
		return NULL;

	incidents = venture_report_fetch_all(context, query, options, error);

	if (NULL == incidents)
		return NULL;

	result = venture_report_result_new("Incidents", period);
	total_hours = 0.0;
	resolved = 0;
	open = 0;

	venture_report_result_add_column(result, "title", "Incident",
	                                 VENTURE_REPORT_COLUMN_TEXT);
	venture_report_result_add_column(result, "severity", "Severity",
	                                 VENTURE_REPORT_COLUMN_TEXT);
	venture_report_result_add_column(result, "status", "Status",
	                                 VENTURE_REPORT_COLUMN_TEXT);
	venture_report_result_add_column(result, "started", "Started",
	                                 VENTURE_REPORT_COLUMN_TEXT);
	venture_report_result_add_column(result, "hours", "Hours to resolve",
	                                 VENTURE_REPORT_COLUMN_NUMBER);

	for (i = 0; i < incidents->len; i++)
	{
		g_autofree gchar *title = NULL;
		g_autofree gchar *started = NULL;
		g_autoptr(GDateTime) started_at = NULL;
		g_autoptr(GDateTime) resolved_at = NULL;
		VentureEntity *incident;
		VentureIncidentSeverity severity;
		VentureIncidentStatus status;
		gdouble hours;

		incident = g_ptr_array_index(incidents, i);
		g_object_get(incident, "title", &title, "severity", &severity,
		             "status", &status, "started-at", &started_at,
		             "resolved-at", &resolved_at, NULL);

		hours = 0.0;

		/* Open is what the status says, whatever the dates say: an
		 * incident reopened still carries the time it was first
		 * thought fixed, and it is not fixed. */
		if ((VENTURE_INCIDENT_STATUS_OPEN == status) ||
		    (VENTURE_INCIDENT_STATUS_MITIGATED == status))
		{
			open++;
		}
		else if ((NULL != started_at) && (NULL != resolved_at))
		{
			hours = (gdouble)g_date_time_difference(resolved_at, started_at)
			        / (gdouble)G_TIME_SPAN_HOUR;

			if (hours < 0.0)
				hours = 0.0;

			total_hours += hours;
			resolved++;
		}

		started = (NULL != started_at)
			? venture_time_to_date_string(started_at, NULL) : g_strdup("");

		venture_report_result_begin_row(result);
		venture_report_result_set_text(result, "title", title);
		venture_report_result_set_text(result, "severity",
			venture_enum_to_nick(VENTURE_TYPE_INCIDENT_SEVERITY,
			                     (gint)severity));
		venture_report_result_set_text(result, "status",
			venture_enum_to_nick(VENTURE_TYPE_INCIDENT_STATUS, (gint)status));
		venture_report_result_set_text(result, "started", started);
		venture_report_result_set_number(result, "hours", hours);
	}

	venture_report_result_add_metric(result,
		venture_metric_new_count("incidents", "Incidents",
		                         (gint64)incidents->len));
	venture_report_result_add_metric(result,
		venture_metric_new_count("open", "Still open", (gint64)open));
	venture_report_result_add_metric(result,
		venture_metric_new_number("mttr", "Mean hours to resolve",
		                          (resolved > 0) ? total_hours / resolved : 0.0));

	return g_steal_pointer(&result);
}

/*
 * The repository a run's ticket names, or zero.
 */
static gint64
venture_report_ticket_repo(
	VentureContext	*context,
	gint64		 ticket_id
){
	g_autoptr(VentureEntity) ticket = NULL;
	gint64 repo_id = 0;

	if (0 == ticket_id)
		return 0;

	ticket = venture_database_get(venture_context_get_database(context),
	                              VENTURE_TYPE_TICKET, ticket_id, NULL);

	if (NULL != ticket)
		g_object_get(ticket, "repo-id", &repo_id, NULL);

	return repo_id;
}

/*
 * Whether a release had already gone live in an environment before a
 * given moment -- which makes a deployment of it there a redeploy rather
 * than the change arriving.
 */
static gboolean
venture_report_deployed_before(
	VentureContext	*context,
	gint64		 environment_id,
	gint64		 release_id,
	GDateTime	*before
){
	g_autoptr(VentureQuery) query = NULL;
	g_autofree gchar *text = NULL;

	query = venture_query_new(VENTURE_TYPE_DEPLOYMENT);
	text = venture_time_to_string(before);

	if (!venture_query_add_filter_int(query, "environment-id",
	                                  VENTURE_FILTER_OP_EQ, environment_id,
	                                  NULL) ||
	    !venture_query_add_filter_int(query, "release-id",
	                                  VENTURE_FILTER_OP_EQ, release_id, NULL) ||
	    !venture_query_add_filter_string(query, "deployed-at",
	                                     VENTURE_FILTER_OP_LT, text, NULL) ||
	    !venture_query_add_filter_string(query, "status", VENTURE_FILTER_OP_NE,
	                                     "pending", NULL) ||
	    !venture_query_add_filter_string(query, "status", VENTURE_FILTER_OP_NE,
	                                     "in_progress", NULL) ||
	    !venture_query_add_filter_string(query, "status", VENTURE_FILTER_OP_NE,
	                                     "failed", NULL))
		return FALSE;

	return venture_database_count(venture_context_get_database(context),
	                              query, NULL) > 0;
}

/* ==========================================================================
 * Delivery: the four keys, and what the agents cost to get there
 *
 * DORA's four -- deployment frequency, lead time for changes, change
 * failure rate, time to restore -- measured from the factory's own
 * records: a change is a ticket, a deploy is a deployment into a
 * production environment, a failure is an incident that names the
 * deployment, a restore is the incident resolving. Beside them, what
 * the coding runs did and cost in the same period, because the question
 * in 2026 is not "how fast" but "how fast, at what price, and how much
 * of it did a model write".
 * ========================================================================== */

static VentureReportResult *
venture_report_delivery(
	VentureContext		 *context,
	VentureDateRange	 *period,
	JsonObject		 *options,
	GError			**error
){
	g_autoptr(VentureReportResult) result = NULL;
	g_autoptr(VentureQuery) env_query = NULL;
	g_autoptr(GPtrArray) environments = NULL;
	g_autoptr(VentureQuery) deploy_query = NULL;
	g_autoptr(GPtrArray) deployments = NULL;
	g_autoptr(VentureQuery) incident_query = NULL;
	g_autoptr(GPtrArray) incidents = NULL;
	g_autoptr(VentureQuery) run_query = NULL;
	g_autoptr(GPtrArray) runs = NULL;
	g_autoptr(GArray) lead_days = NULL;
	g_autoptr(GHashTable) production = NULL;
	g_autoptr(GPtrArray) costs = NULL;
	g_autoptr(VentureMoney) cost_total = NULL;
	g_autoptr(VentureQuery) restored_query = NULL;
	g_autoptr(GPtrArray) restored_incidents = NULL;
	g_autoptr(GHashTable) prod_deployment_ids = NULL;
	g_autoptr(GHashTable) failed_deployment_ids = NULL;
	g_autoptr(GHashTable) pull_requests = NULL;
	g_autoptr(GDateTime) first_prod_deploy = NULL;
	g_autoptr(GDateTime) last_prod_deploy = NULL;
	gdouble span_days;
	guint cost_skipped;
	guint prod_deploys;
	guint failed_deploys;
	guint failures;
	guint restored;
	gdouble restore_hours;
	guint run_succeeded;
	guint run_failed;
	guint run_prs;
	gint64 tokens;
	guint i;

	(void)options;

	/* Which environments are production: the ones the four keys are
	 * about. A staging deploy is practice. */
	env_query = venture_query_new(VENTURE_TYPE_ENVIRONMENT);
	venture_query_set_organization(env_query,
		venture_context_get_default_organization_id(context));
	environments = venture_report_fetch_all(context, env_query, options, error);

	if (NULL == environments)
		return NULL;

	production = g_hash_table_new(g_direct_hash, g_direct_equal);

	for (i = 0; i < environments->len; i++)
	{
		VentureEntity *environment;
		VentureEnvironmentKind kind;

		environment = g_ptr_array_index(environments, i);
		g_object_get(environment, "kind", &kind, NULL);

		if (VENTURE_ENVIRONMENT_KIND_PRODUCTION == kind)
			g_hash_table_add(production,
				GINT_TO_POINTER((gint)venture_entity_get_id(environment)));
	}

	deploy_query = venture_query_new(VENTURE_TYPE_DEPLOYMENT);
	venture_query_set_organization(deploy_query,
		venture_context_get_default_organization_id(context));

	if (!venture_query_set_date_range(deploy_query, "deployed-at", period,
	                                  error))
		return NULL;

	venture_query_add_order(deploy_query, "deployed-at", VENTURE_SORT_ASCENDING,
	                        NULL);
	deployments = venture_report_fetch_all(context, deploy_query, options, error);

	if (NULL == deployments)
		return NULL;

	incident_query = venture_query_new(VENTURE_TYPE_INCIDENT);
	venture_query_set_organization(incident_query,
		venture_context_get_default_organization_id(context));

	if (!venture_query_set_date_range(incident_query, "started-at", period,
	                                  error))
		return NULL;

	incidents = venture_report_fetch_all(context, incident_query, options, error);

	if (NULL == incidents)
		return NULL;

	/* And the ones that ended in it, which is a different set: time to
	 * restore belongs to the period the restore happened in. */
	restored_query = venture_query_new(VENTURE_TYPE_INCIDENT);
	venture_query_set_organization(restored_query,
		venture_context_get_default_organization_id(context));

	if (!venture_query_set_date_range(restored_query, "resolved-at", period,
	                                  error) ||
	    !venture_query_add_filter(restored_query, "resolved-at",
	                              VENTURE_FILTER_OP_NOT_NULL, NULL, error))
		return NULL;

	restored_incidents = venture_report_fetch_all(context, restored_query,
	                                              options, error);

	if (NULL == restored_incidents)
		return NULL;

	prod_deployment_ids = g_hash_table_new(g_direct_hash, g_direct_equal);
	failed_deployment_ids = g_hash_table_new(g_direct_hash, g_direct_equal);
	cost_skipped = 0;

	result = venture_report_result_new("Delivery", period);
	lead_days = g_array_new(FALSE, FALSE, sizeof(gdouble));
	prod_deploys = failed_deploys = failures = restored = 0;
	restore_hours = 0.0;

	venture_report_result_add_column(result, "environment", "Environment",
	                                 VENTURE_REPORT_COLUMN_TEXT);
	venture_report_result_add_column(result, "kind", "Kind",
	                                 VENTURE_REPORT_COLUMN_TEXT);
	venture_report_result_add_column(result, "deployments", "Deployments",
	                                 VENTURE_REPORT_COLUMN_NUMBER);
	venture_report_result_add_column(result, "failed", "Failed deploys",
	                                 VENTURE_REPORT_COLUMN_NUMBER);
	venture_report_result_add_column(result, "incidents", "Incidents",
	                                 VENTURE_REPORT_COLUMN_NUMBER);
	venture_report_result_add_column(result, "lead", "Median lead days",
	                                 VENTURE_REPORT_COLUMN_NUMBER);

	/* One row per environment, with the production ones feeding the
	 * headline figures. */
	for (i = 0; i < environments->len; i++)
	{
		VentureEntity *environment;
		g_autofree gchar *name = NULL;
		g_autoptr(GArray) env_lead = NULL;
		g_autoptr(GHashTable) env_releases = NULL;
		VentureEnvironmentKind kind;
		gint64 env_id;
		guint env_deploys;
		guint env_failed;
		guint env_incidents;
		guint j;
		gdouble median;

		environment = g_ptr_array_index(environments, i);
		env_id = venture_entity_get_id(environment);
		g_object_get(environment, "name", &name, "kind", &kind, NULL);
		env_lead = g_array_new(FALSE, FALSE, sizeof(gdouble));
		env_releases = g_hash_table_new(g_direct_hash, g_direct_equal);
		env_deploys = env_failed = env_incidents = 0;

		for (j = 0; j < deployments->len; j++)
		{
			VentureEntity *deployment;
			g_autoptr(GDateTime) deployed_at = NULL;
			VentureDeploymentStatus status;
			gint64 environment_id = 0;
			gint64 release_id = 0;

			deployment = g_ptr_array_index(deployments, j);
			g_object_get(deployment, "environment-id", &environment_id,
			             "release-id", &release_id, "status", &status,
			             "deployed-at", &deployed_at, NULL);

			if (environment_id != env_id)
				continue;

			if (VENTURE_DEPLOYMENT_STATUS_FAILED == status)
			{
				env_failed++;
				continue;
			}

			/* A deployment that was rolled back did go live: it is a
			 * deployment, and it is the clearest change failure there
			 * is. Pending and in-progress ones have not happened. */
			if ((VENTURE_DEPLOYMENT_STATUS_SUCCEEDED != status) &&
			    (VENTURE_DEPLOYMENT_STATUS_ROLLED_BACK != status))
				continue;

			env_deploys++;

			if (VENTURE_ENVIRONMENT_KIND_PRODUCTION == kind)
			{
				gpointer key;

				key = GINT_TO_POINTER((gint)venture_entity_get_id(deployment));
				g_hash_table_add(prod_deployment_ids, key);

				if (VENTURE_DEPLOYMENT_STATUS_ROLLED_BACK == status)
					g_hash_table_add(failed_deployment_ids, key);

				if (NULL != deployed_at)
				{
					if (NULL == first_prod_deploy)
						first_prod_deploy = g_date_time_ref(deployed_at);

					g_clear_pointer(&last_prod_deploy, g_date_time_unref);
					last_prod_deploy = g_date_time_ref(deployed_at);
				}
			}

			/* Lead time for changes: from each ticket the release
			 * carried being raised to the release first landing here.
			 * First, because a change reaches an environment once: a
			 * redeploy three weeks later is not the same tickets taking
			 * three weeks longer, and a release that arrived last
			 * quarter and was redeployed this month did not ship this
			 * month. The deployments are in date order, so the first
			 * one met in the period is the earliest in it. */
			if ((0 != release_id) && (NULL != deployed_at) &&
			    g_hash_table_add(env_releases,
			                     GINT_TO_POINTER((gint)release_id)) &&
			    !venture_report_deployed_before(context, env_id, release_id,
			                                    deployed_at))
			{
				g_autoptr(GPtrArray) tickets = NULL;
				guint k;

				tickets = venture_factory_release_tickets(
					venture_context_get_database(context), release_id);

				for (k = 0; (NULL != tickets) && (k < tickets->len); k++)
				{
					GDateTime *created;
					VentureTicketStatus ticket_status;
					gdouble lead;

					created = venture_entity_get_created_at(
						g_ptr_array_index(tickets, k));

					if (NULL == created)
						continue;

					/* Cancelled work was not delivered. */
					g_object_get(g_ptr_array_index(tickets, k), "status",
					             &ticket_status, NULL);

					if (VENTURE_TICKET_STATUS_CANCELLED == ticket_status)
						continue;

					lead = (gdouble)g_date_time_difference(deployed_at,
					                                       created)
					       / (gdouble)G_TIME_SPAN_DAY;

					if (lead < 0.0)
						lead = 0.0;

					g_array_append_val(env_lead, lead);

					if (VENTURE_ENVIRONMENT_KIND_PRODUCTION == kind)
						g_array_append_val(lead_days, lead);
				}
			}
		}

		for (j = 0; j < incidents->len; j++)
		{
			gint64 environment_id = 0;

			g_object_get(g_ptr_array_index(incidents, j),
			             "environment-id", &environment_id, NULL);

			if (environment_id == env_id)
				env_incidents++;
		}

		if (VENTURE_ENVIRONMENT_KIND_PRODUCTION == kind)
		{
			prod_deploys += env_deploys;
			failed_deploys += env_failed;
		}

		median = 0.0;

		if (env_lead->len > 0)
		{
			g_array_sort(env_lead, venture_report_compare_double);
			median = (0 == (env_lead->len % 2))
				? (g_array_index(env_lead, gdouble, env_lead->len / 2 - 1) +
				   g_array_index(env_lead, gdouble, env_lead->len / 2)) / 2.0
				: g_array_index(env_lead, gdouble, env_lead->len / 2);
		}

		venture_report_result_begin_row(result);
		venture_report_result_set_text(result, "environment", name);
		venture_report_result_set_text(result, "kind",
			venture_enum_to_nick(VENTURE_TYPE_ENVIRONMENT_KIND, (gint)kind));
		venture_report_result_set_number(result, "deployments",
		                                 (gdouble)env_deploys);
		venture_report_result_set_number(result, "failed", (gdouble)env_failed);
		venture_report_result_set_number(result, "incidents",
		                                 (gdouble)env_incidents);
		venture_report_result_set_number(result, "lead", median);
	}

	/* Change failure rate: of the production deployments in the period,
	 * how many failed -- were rolled back, or are named by an incident.
	 * Counted as deployments, not as incidents, so the numerator is drawn
	 * from the denominator and the rate cannot pass one: two incidents
	 * blaming one deployment are one bad deployment. Which environment a
	 * failure belongs to is the deployment's, not whatever the incident's
	 * own optional environment field happens to say. */
	for (i = 0; i < incidents->len; i++)
	{
		gint64 deployment_id = 0;
		gpointer key;

		g_object_get(g_ptr_array_index(incidents, i), "deployment-id",
		             &deployment_id, NULL);
		key = GINT_TO_POINTER((gint)deployment_id);

		if ((0 != deployment_id) &&
		    g_hash_table_contains(prod_deployment_ids, key))
			g_hash_table_add(failed_deployment_ids, key);
	}

	failures = g_hash_table_size(failed_deployment_ids);

	/* Time to restore: over the incidents that were resolved in the
	 * period -- when it started is the wrong end to select on, since one
	 * that began on the 30th and was fixed on the 2nd is this month's
	 * restore -- and not the ones that happened somewhere that is not
	 * production, because a long night on staging is not an outage. An
	 * incident that names no environment at all is counted: most are
	 * filed in a hurry, and leaving them out would empty the figure. */
	for (i = 0; i < restored_incidents->len; i++)
	{
		VentureEntity *incident;
		g_autoptr(GDateTime) started_at = NULL;
		g_autoptr(GDateTime) resolved_at = NULL;
		VentureIncidentStatus status;
		gint64 deployment_id = 0;
		gint64 environment_id = 0;
		gdouble hours;

		incident = g_ptr_array_index(restored_incidents, i);
		g_object_get(incident, "deployment-id", &deployment_id,
		             "environment-id", &environment_id, "status", &status,
		             "started-at", &started_at, "resolved-at", &resolved_at,
		             NULL);

		if ((VENTURE_INCIDENT_STATUS_RESOLVED != status) &&
		    (VENTURE_INCIDENT_STATUS_POSTMORTEM != status))
			continue;

		if ((NULL == started_at) || (NULL == resolved_at))
			continue;

		if ((0 == environment_id) && (0 != deployment_id))
		{
			g_autoptr(VentureEntity) deployment = NULL;

			deployment = venture_database_get(
				venture_context_get_database(context),
				VENTURE_TYPE_DEPLOYMENT, deployment_id, NULL);

			if (NULL != deployment)
				g_object_get(deployment, "environment-id", &environment_id,
				             NULL);
		}

		if ((0 != environment_id) &&
		    !g_hash_table_contains(production,
		                           GINT_TO_POINTER((gint)environment_id)))
			continue;

		hours = (gdouble)g_date_time_difference(resolved_at, started_at)
		        / (gdouble)G_TIME_SPAN_HOUR;
		restore_hours += MAX(hours, 0.0);
		restored++;
	}

	/* Per week, over the days that have actually happened. A period that
	 * runs into the future is measured to now, or three deployments in
	 * the first three days of a month read as one every ten days. An
	 * unbounded period has no length at all, and is measured from the
	 * first production deployment to the last. */
	{
		g_autoptr(GDateTime) now = NULL;
		GDateTime *period_start;
		GDateTime *period_end;

		now = venture_time_now();
		period_start = (NULL != period) ? venture_date_range_get_start(period)
		                                : NULL;
		period_end = (NULL != period) ? venture_date_range_get_end(period)
		                              : NULL;
		span_days = 0.0;

		if ((NULL != period_start) && (NULL != period_end))
		{
			GDateTime *until;

			until = (g_date_time_compare(period_end, now) > 0) ? now
			                                                   : period_end;
			span_days = (gdouble)g_date_time_difference(until, period_start)
			            / (gdouble)G_TIME_SPAN_DAY;

			if (span_days < 1.0)
				span_days = 1.0;
		}
		else if ((NULL != first_prod_deploy) && (NULL != last_prod_deploy))
		{
			GDateTime *from;
			GDateTime *until;

			from = (NULL != period_start) ? period_start : first_prod_deploy;
			until = (NULL != period_end) ? period_end : last_prod_deploy;
			span_days = (gdouble)g_date_time_difference(until, from)
			            / (gdouble)G_TIME_SPAN_DAY;
		}

		/* With no period to measure against, less than a week of
		 * history is a week: one deployment ever is not seven a week. */
		if ((NULL == period_start) || (NULL == period_end))
			span_days = MAX(span_days, 7.0);
	}

	venture_report_result_add_metric(result,
		venture_metric_new_count("deployments", "Production deployments",
		                         (gint64)prod_deploys));
	venture_report_result_add_metric(result,
		venture_metric_new_number("frequency", "Deployments per week",
		                          ((gdouble)prod_deploys * 7.0) / span_days));

	if (lead_days->len > 0)
	{
		gdouble median;

		g_array_sort(lead_days, venture_report_compare_double);
		median = (0 == (lead_days->len % 2))
			? (g_array_index(lead_days, gdouble, lead_days->len / 2 - 1) +
			   g_array_index(lead_days, gdouble, lead_days->len / 2)) / 2.0
			: g_array_index(lead_days, gdouble, lead_days->len / 2);
		venture_report_result_add_metric(result,
			venture_metric_new_number("lead_time",
			                          "Median lead time for changes (days)",
			                          median));
	}

	venture_report_result_add_metric(result,
		venture_metric_new_ratio("change_failure_rate", "Change failure rate",
		                         (prod_deploys > 0)
		                         	? (gdouble)failures / (gdouble)prod_deploys
		                         	: 0.0));
	venture_report_result_add_metric(result,
		venture_metric_new_number("time_to_restore",
		                          "Mean time to restore (hours)",
		                          (restored > 0) ? restore_hours / restored
		                                         : 0.0));

	/* And the agents' side of the same period. The forge module may be
	 * off, in which case the runs table is not offered and the figures
	 * are simply absent rather than zero. */
	if (venture_context_module_enabled(context, "forge"))
	{
		run_query = venture_query_new(VENTURE_TYPE_FORGE_RUN);
		venture_query_set_organization(run_query,
			venture_context_get_default_organization_id(context));

		if (!venture_query_set_date_range(run_query, "started-at", period,
		                                  error))
			return NULL;

		runs = venture_report_fetch_all(context, run_query, options, error);

		if (NULL == runs)
			return NULL;

		costs = g_ptr_array_new_with_free_func(
			(GDestroyNotify)venture_money_free);
		run_succeeded = run_failed = run_prs = 0;
		cost_skipped = 0;
		tokens = 0;
		pull_requests = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
		                                      NULL);

		for (i = 0; i < runs->len; i++)
		{
			VentureEntity *run;
			VentureMoney *cost = NULL;
			VentureForgeRunState state;
			gint64 pr = 0;
			gint64 ticket_id = 0;
			gint64 in_tokens = 0;
			gint64 out_tokens = 0;

			run = g_ptr_array_index(runs, i);
			g_object_get(run, "state", &state, "pull-request-number", &pr,
			             "ticket-id", &ticket_id,
			             "input-tokens", &in_tokens,
			             "output-tokens", &out_tokens, "cost", &cost, NULL);

			if (VENTURE_FORGE_RUN_STATE_SUCCEEDED == state)
				run_succeeded++;
			else if ((VENTURE_FORGE_RUN_STATE_FAILED == state) ||
			         (VENTURE_FORGE_RUN_STATE_INTERRUPTED == state))
				run_failed++;

			/* Pull requests, not runs that touched one: three follow-up
			 * runs on one pull request drafted one pull request, and
			 * counting three would divide its cost by three. A number
			 * is unique within a repository, which a run reaches
			 * through its ticket. */
			if (pr > 0)
			{
				g_autofree gchar *key = NULL;

				key = g_strdup_printf("%" G_GINT64_FORMAT "#%" G_GINT64_FORMAT,
					venture_report_ticket_repo(context, ticket_id), pr);

				if (g_hash_table_add(pull_requests, g_steal_pointer(&key)))
					run_prs++;
			}

			tokens += in_tokens + out_tokens;

			if (NULL != cost)
				g_ptr_array_add(costs, cost);
		}

		/* One currency, the one most runs were priced in; a run priced
		 * in another is left out and said to be, where adding it used
		 * to make the whole figure vanish without a word. */
		cost_total = venture_money_sum_dominant(costs, &cost_skipped);

		venture_report_result_add_metric(result,
			venture_metric_new_count("runs", "Coding runs", (gint64)runs->len));
		venture_report_result_add_metric(result,
			venture_metric_new_count("runs_succeeded", "Runs succeeded",
			                         (gint64)run_succeeded));
		venture_report_result_add_metric(result,
			venture_metric_new_count("runs_failed", "Runs failed",
			                         (gint64)run_failed));
		venture_report_result_add_metric(result,
			venture_metric_new_count("pull_requests", "Pull requests drafted",
			                         (gint64)run_prs));
		venture_report_result_add_metric(result,
			venture_metric_new_count("tokens", "Tokens", tokens));

		if (NULL != cost_total)
		{
			venture_report_result_add_metric(result,
				venture_metric_new_money("agent_cost", "Agent cost",
				                         cost_total));

			if (run_prs > 0)
			{
				g_autoptr(GPtrArray) shares = NULL;

				shares = venture_money_allocate_evenly(cost_total, run_prs,
				                                       NULL);

				if ((NULL != shares) && (shares->len > 0))
					venture_report_result_add_metric(result,
						venture_metric_new_money("cost_per_pull_request",
						                         "Cost per pull request",
						                         g_ptr_array_index(shares, 0)));
			}
		}
	}

	if (0 == g_hash_table_size(production))
	{
		venture_report_result_set_note(result,
			"No environment is marked production, so the four keys have "
			"nothing to count. Set an environment's kind to production.");
	}
	else if (cost_skipped > 0)
	{
		g_autofree gchar *note = NULL;

		note = g_strdup_printf("%u run(s) were priced in a currency other "
		                       "than %s and are left out of the agent cost.",
		                       cost_skipped,
		                       venture_money_get_currency(cost_total));
		venture_report_result_set_note(result, note);
	}

	return g_steal_pointer(&result);
}

/* ==========================================================================
 * Support: how the desk is doing
 *
 * The four questions a helpdesk is judged on -- how fast somebody
 * answers, how fast it is finished, how often a promise is missed, and
 * what the people on the other end made of it -- one row per person
 * holding tickets, so it is also the answer to "who is carrying what".
 * ========================================================================== */

static VentureReportResult *
venture_report_support(
	VentureContext		 *context,
	VentureDateRange	 *period,
	JsonObject		 *options,
	GError			**error
){
	g_autoptr(VentureReportResult) result = NULL;
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GPtrArray) tickets = NULL;
	g_autoptr(GHashTable) rows = NULL;
	GHashTableIter iter;
	gpointer key;
	gpointer value;
	gdouble response_hours;
	gdouble resolution_hours;
	guint responded;
	guint resolved;
	guint breached;
	guint rated;
	guint good;
	guint open;
	guint i;

	/*
	 * By when the ticket was raised, not when it was resolved: "the
	 * tickets of March" is what somebody means, and measuring the ones
	 * resolved in March would count January's slowest and miss March's.
	 */
	query = venture_report_scoped_query(context, VENTURE_TYPE_TICKET, NULL,
	                                    NULL, options, error);

	if (NULL == query)
		return NULL;

	if ((NULL != period) &&
	    !venture_query_set_date_range(query, "created-at", period, error))
		return NULL;

	tickets = venture_report_fetch_all(context, query, options, error);

	if (NULL == tickets)
		return NULL;

	result = venture_report_result_new("Support", period);
	rows = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	response_hours = resolution_hours = 0.0;
	responded = resolved = breached = rated = good = open = 0;

	venture_report_result_add_column(result, "assignee", "Assignee",
	                                 VENTURE_REPORT_COLUMN_TEXT);
	venture_report_result_add_column(result, "tickets", "Tickets",
	                                 VENTURE_REPORT_COLUMN_NUMBER);
	venture_report_result_add_column(result, "open", "Still open",
	                                 VENTURE_REPORT_COLUMN_NUMBER);
	venture_report_result_add_column(result, "breached", "Breached",
	                                 VENTURE_REPORT_COLUMN_NUMBER);
	venture_report_result_add_column(result, "response", "Avg reply hours",
	                                 VENTURE_REPORT_COLUMN_NUMBER);
	venture_report_result_add_column(result, "resolution",
	                                 "Avg resolve hours",
	                                 VENTURE_REPORT_COLUMN_NUMBER);

	/*
	 * One accumulator per assignee, kept in a table keyed by name. Six
	 * doubles in one allocation rather than six tables: the figures move
	 * together and a row is meaningless without all of them.
	 */
	for (i = 0; i < tickets->len; i++)
	{
		VentureEntity *ticket;
		g_autofree gchar *assignee = NULL;
		g_autoptr(GDateTime) responded_at = NULL;
		g_autoptr(GDateTime) resolved_at = NULL;
		GDateTime *created;
		VentureTicketStatus status;
		VentureSatisfaction satisfaction;
		gdouble *row;
		gboolean is_breached = FALSE;
		const gchar *name;

		ticket = g_ptr_array_index(tickets, i);
		g_object_get(ticket, "assignee", &assignee, "status", &status,
		             "first-responded-at", &responded_at,
		             "resolved-at", &resolved_at, "sla-breached", &is_breached,
		             "satisfaction", &satisfaction, NULL);
		created = venture_entity_get_created_at(ticket);
		name = venture_string_is_empty(assignee) ? "(unassigned)" : assignee;

		row = g_hash_table_lookup(rows, name);

		if (NULL == row)
		{
			row = g_new0(gdouble, 6);
			g_hash_table_insert(rows, g_strdup(name), row);
		}

		row[0] += 1.0;

		if ((VENTURE_TICKET_STATUS_DONE != status) &&
		    (VENTURE_TICKET_STATUS_CANCELLED != status))
		{
			row[1] += 1.0;
			open++;
		}

		if (is_breached)
		{
			row[2] += 1.0;
			breached++;
		}

		if ((NULL != responded_at) && (NULL != created))
		{
			gdouble hours;

			hours = (gdouble)g_date_time_difference(responded_at, created)
			        / (gdouble)G_TIME_SPAN_HOUR;
			hours = MAX(hours, 0.0);
			row[3] += hours;
			row[4] += 1.0;
			response_hours += hours;
			responded++;
		}

		if ((NULL != resolved_at) && (NULL != created))
		{
			gdouble hours;

			hours = (gdouble)g_date_time_difference(resolved_at, created)
			        / (gdouble)G_TIME_SPAN_HOUR;
			resolution_hours += MAX(hours, 0.0);
			resolved++;
			row[5] += MAX(hours, 0.0);
		}

		if (VENTURE_SATISFACTION_UNRATED != satisfaction)
		{
			rated++;

			if (VENTURE_SATISFACTION_GOOD == satisfaction)
				good++;
		}
	}

	g_hash_table_iter_init(&iter, rows);

	while (g_hash_table_iter_next(&iter, &key, &value))
	{
		const gdouble *row = value;

		venture_report_result_begin_row(result);
		venture_report_result_set_text(result, "assignee", key);
		venture_report_result_set_number(result, "tickets", row[0]);
		venture_report_result_set_number(result, "open", row[1]);
		venture_report_result_set_number(result, "breached", row[2]);
		venture_report_result_set_number(result, "response",
		                                 (row[4] > 0.0) ? row[3] / row[4] : 0.0);
		venture_report_result_set_number(result, "resolution",
			((row[0] - row[1]) > 0.0) ? row[5] / (row[0] - row[1]) : 0.0);
	}

	venture_report_result_add_metric(result,
		venture_metric_new_count("tickets", "Tickets raised",
		                         (gint64)tickets->len));
	venture_report_result_add_metric(result,
		venture_metric_new_count("open", "Still open", (gint64)open));
	venture_report_result_add_metric(result,
		venture_metric_new_number("response", "Mean hours to first reply",
		                          (responded > 0) ? response_hours / responded
		                                          : 0.0));
	venture_report_result_add_metric(result,
		venture_metric_new_number("resolution", "Mean hours to resolve",
		                          (resolved > 0) ? resolution_hours / resolved
		                                         : 0.0));
	venture_report_result_add_metric(result,
		venture_metric_new_ratio("breach_rate", "Service level missed",
		                         (tickets->len > 0)
		                         	? (gdouble)breached / (gdouble)tickets->len
		                         	: 0.0));

	/*
	 * CSAT the way everybody computes it: the share of ratings that were
	 * good, over the ratings given rather than over the tickets. A
	 * denominator of every ticket would read as a satisfaction score
	 * falling every time somebody did not answer a survey.
	 *
	 * And left out entirely when nobody has rated anything, rather than
	 * shown as zero. A satisfaction score of 0% is a claim -- everyone
	 * who answered was unhappy -- and "nobody has said" is not that
	 * claim. The note says so in its place.
	 */
	if (rated > 0)
	{
		venture_report_result_add_metric(result,
			venture_metric_new_ratio("csat", "Satisfaction",
			                         (gdouble)good / (gdouble)rated));
		venture_report_result_add_metric(result,
			venture_metric_new_count("rated", "Tickets rated",
			                         (gint64)rated));
	}
	else
	{
		venture_report_result_append_note(result,
			"No ticket in the period carries a satisfaction rating, so "
			"there is no score to show. Record one on a ticket's Desk "
			"card.");
	}

	return g_steal_pointer(&result);
}


void
venture_report_registry_register_builtins(VentureReportRegistry *self)
{
	static const struct
	{
		const gchar		*name;
		const gchar		*title;
		const gchar		*description;
		VentureReportFunc	 func;
	} builtins[] = {
		{ "pnl", "Profit and loss",
		  "Revenue, expenses and profit for a period, with the deductible "
		  "portion of expenses shown separately",
		  venture_report_pnl },
		{ "ventures", "Venture performance",
		  "Sales, revenue, expenses and profit for each venture",
		  venture_report_ventures },
		{ "categories", "Performance by category",
		  "Sales grouped by a product attribute; defaults to genre, and "
		  "accepts group_by for category, format or any other product field",
		  venture_report_categories },
		{ "inventory", "Inventory",
		  "Quantity on hand and carrying value per item, with items at or "
		  "below their reorder point flagged",
		  venture_report_inventory },
		{ "tax", "Deductions and write-offs",
		  "Expenses by category with the deductible amount, and a count of "
		  "anything still awaiting review",
		  venture_report_tax },
		{ "campaigns", "Campaign performance",
		  "Spend, attributed revenue and return for each campaign",
		  venture_report_campaigns },
		{ "pipeline", "Deal pipeline",
		  "Open deals by stage, with probability-weighted value",
		  venture_report_pipeline },
		{ "monthly", "Monthly series",
		  "Revenue, expenses and profit month by month across the period",
		  venture_report_monthly },
		{ "ideas", "Idea pipeline",
		  "Ideas ranked by opportunity and confidence against effort",
		  venture_report_ideas },

		{ "releases", "Releases",
		  "Releases that went out in the period: the tickets each carried, "
		  "how its builds went, and where it was deployed",
		  venture_report_releases },
		{ "lead_time", "Lead time",
		  "Days from a ticket being raised to the release that carried it "
		  "going out, per release, with the median across the period",
		  venture_report_lead_time },
		{ "incidents", "Incidents",
		  "Incidents that started in the period, with hours to resolve and "
		  "the mean across those resolved",
		  venture_report_incidents },
		{ "support", "Support",
		  "How the desk is doing: tickets per assignee, how many are still "
		  "open, how fast the first reply and the resolution came, how "
		  "often a service level was missed, and what people made of it",
		  venture_report_support },
		{ "delivery", "Delivery",
		  "The four keys -- deployment frequency, lead time for changes, "
		  "change failure rate, time to restore -- from the factory's own "
		  "records, beside what the coding runs did and cost",
		  venture_report_delivery }
	};
	gsize i;

	g_return_if_fail(VENTURE_IS_REPORT_REGISTRY(self));

	venture_ledger_register_report(self);

	for (i = 0; i < G_N_ELEMENTS(builtins); i++)
	{
		venture_report_registry_add(self,
			VENTURE_REPORT(venture_func_report_new_classified(VENTURE_DATA_CLASS_TENANT, builtins[i].name,
			                                       builtins[i].title,
			                                       builtins[i].description,
			                                       builtins[i].func)));
	}

	venture_receivables_register_reports(self);
	venture_transactions_register_report(self);
	venture_quotes_register_reports(self);
	venture_payables_register_reports(self);
	venture_bank_register_reports(self);
	venture_period_reports_register(self);
	venture_assets_register_reports(self);
	venture_billing_register_reports(self);
	venture_projects_register_reports(self);
	venture_leads_register_reports(self);
	venture_activity_register_reports(self);
	venture_pipeline_reports_register(self);
	venture_deal_contact_register_reports(self);
	venture_competitor_register_reports(self);
	venture_sales_reports_register(self);
	venture_sequences_register_reports(self);
	venture_marketing_register_reports(self);
	venture_attribution_register_reports(self);
	venture_referrals_register_reports(self);
	venture_autojournal_register_reports(self);
	venture_statements_register_reports(self);
	venture_budgets_register_reports(self);
	venture_group_register_reports(self);
	venture_recurring_register_reports(self);
	venture_dunning_register_reports(self);
	venture_late_fee_register_reports(self);
	venture_close_register_reports(self);
	venture_payroll_register_reports(self);
	venture_goods_register_reports(self);
	venture_headline_register_reports(self);
	venture_sales_tax_register_reports(self);
	venture_pnl_cuts_register_reports(self);
	venture_year_end_pack_register_reports(self);
	venture_customer_health_register_reports(self);
	venture_money_calendar_register_reports(self);
	venture_household_yearend_register_reports(self);
	venture_household_dashboard_register_reports(self);
	venture_support_rollup_register_reports(self);
	venture_ticket_tree_register_reports(self);

	venture_cash_vs_booked_register_report(self);
	venture_aggregate_register_report(self);
	venture_market_register_reports(self);
	venture_production_register_reports(self);
	venture_sessions_register_reports(self);
	venture_holdings_register_report(self);
	venture_goals_register_reports(self);
	venture_marketdata_register_reports(self);
	venture_arbitrage_register_reports(self);
	venture_forms_register_reports(self);
}
