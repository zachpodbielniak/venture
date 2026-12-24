/*
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include "venture.h"
#include "ledger/venture-ledger-private.h"

#include <vk-kernels.h>

/* The book currency first, then the rest by code. */
static gint
book_first(gconstpointer a, gconstpointer b, gpointer book)
{
	gboolean left = g_strcmp0(a, book) == 0;
	gboolean right = g_strcmp0(b, book) == 0;

	if (left != right)
		return left ? -1 : 1;
	return g_strcmp0(a, b);
}

static VentureReportResult *
trial_balance(VentureContext *context, VentureDateRange *period, JsonObject *options, GError **error)
{
	VentureDatabase *db = venture_context_get_database(context);
	VenturePostingService *service = venture_context_get_posting_service(context);
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GPtrArray) journals = NULL;
	g_autoptr(GPtrArray) accounts = NULL;
	g_autoptr(GHashTable) currencies = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	g_autoptr(VentureReportResult) result = NULL;
	g_autoptr(GDateTime) as_of = NULL;
	g_autoptr(GList) names = NULL;
	g_autoptr(GString) sections = g_string_new(NULL);
	g_autofree gchar *book = NULL;
	GList *currency_node;
	const gchar *requested_currency;
	gint64 org;
	guint i;

	if (NULL == service)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED, "The ledger module is disabled");
		return NULL;
	}
	org = options != NULL ? venture_json_object_get_int(options, "organization_id", 0) : 0;
	if (org == 0)
		org = venture_context_get_default_organization_id(context);
	requested_currency = options != NULL ? venture_json_object_get_string(options, "currency", NULL) : NULL;
	/* "all" has no end: the balance as of now, not a NULL cutoff that the
	 * balance query refuses for every account. */
	as_of = period != NULL && venture_date_range_get_end(period) != NULL ?
		g_date_time_add(venture_date_range_get_end(period), -1) : venture_time_now();
	if (options != NULL && json_object_has_member(options, "as_of"))
	{
		g_autoptr(GDateTime) requested = venture_period_report_as_of(options, error);
		if (requested == NULL)
			return NULL;
		if (g_date_time_compare(requested, as_of) < 0)
		{
			g_clear_pointer(&as_of, g_date_time_unref);
			as_of = g_steal_pointer(&requested);
		}
	}
	if (!venture_database_begin(db, error))
		return NULL;
	query = venture_query_new(VENTURE_TYPE_JOURNAL);
	venture_query_set_limit(query, 0);
	venture_query_set_organization(query, org);
	venture_query_set_include_deleted(query, TRUE);
	journals = venture_database_find(db, query, error);
	if (NULL == journals)
		goto fail;
	for (i = 0; i < journals->len; i++)
	{
		g_autofree gchar *currency = NULL;
		g_autoptr(GDateTime) when = NULL;
		VentureJournalState state;
		gboolean tax_book = FALSE;

		g_object_get(g_ptr_array_index(journals, i), "currency", &currency,
			"state", &state, "occurred-at", &when, "tax-book", &tax_book, NULL);
		/* A currency only the tax book uses has no balances to show. */
		if (tax_book || state == VENTURE_JOURNAL_DRAFT || NULL == when ||
			g_date_time_compare(when, as_of) > 0 || NULL == currency)
			continue;
		if (NULL == requested_currency || g_str_equal(requested_currency, currency))
			g_hash_table_add(currencies, g_steal_pointer(&currency));
	}
	if (NULL != requested_currency)
		g_hash_table_add(currencies, g_strdup(requested_currency));
	g_clear_object(&query);
	query = venture_query_new(VENTURE_TYPE_ACCOUNT);
	venture_query_set_limit(query, 0);
	venture_query_set_include_deleted(query, TRUE);
	venture_query_set_organization(query, org);
	venture_query_add_order(query, "code", VENTURE_SORT_ASCENDING, NULL);
	accounts = venture_database_find(db, query, error);
	if (NULL == accounts)
		goto fail;
	result = venture_report_result_new("Trial balance", period);
	venture_report_result_add_column(result, "code", "Account", VENTURE_REPORT_COLUMN_TEXT);
	venture_report_result_add_column(result, "name", "Name", VENTURE_REPORT_COLUMN_TEXT);
	venture_report_result_add_column(result, "currency", "Currency", VENTURE_REPORT_COLUMN_TEXT);
	venture_report_result_add_column(result, "books", "Books", VENTURE_REPORT_COLUMN_TEXT);
	venture_report_result_add_column(result, "debit", "Debit", VENTURE_REPORT_COLUMN_MONEY);
	venture_report_result_add_column(result, "credit", "Credit", VENTURE_REPORT_COLUMN_MONEY);
	book = venture_posting_service_book_currency(service, org, error);
	if (NULL == book)
		goto fail;
	names = g_list_sort_with_data(g_hash_table_get_keys(currencies), book_first, book);
	for (currency_node = names; currency_node != NULL; currency_node = currency_node->next)
	{
		const gchar *currency = currency_node->data;
		/* Each currency balances on its own; the label says why it has a
		 * section at all, by the posting service's rule. */
		g_autofree gchar *label = venture_posting_service_book_label(service, org, currency, as_of, error);
		g_autoptr(VentureMoney) debits = NULL;
		g_autoptr(VentureMoney) credits = NULL;
		g_autoptr(VentureMoney) zero = venture_money_new_zero(currency);
		g_autoptr(VentureMoney) difference = NULL;
		g_autoptr(GPtrArray) columns = g_ptr_array_new_with_free_func((GDestroyNotify)vk_ledger_line_free);
		g_autoptr(VkLedgerTrial) totals = NULL;
		g_autofree gchar *debit_key = g_strdup_printf("debits_%s", currency);
		g_autofree gchar *credit_key = g_strdup_printf("credits_%s", currency);
		g_autofree gchar *difference_key = g_strdup_printf("difference_%s", currency);

		/* Every account's balance in one pass over the journals: asking the
		 * posting service once per account read every journal again for
		 * each, and a two-year organization ran past five minutes (#682). */
		g_autoptr(GHashTable) balances = NULL;

		if (NULL == label)
			goto fail;
		g_string_append_printf(sections, "%s%s", sections->len > 0 ? "; " : "", label);
		balances = venture_posting_service_account_balances(service, org, currency, as_of, error);
		if (NULL == balances)
			goto fail;

		for (i = 0; i < accounts->len; i++)
		{
			VentureEntity *account = g_ptr_array_index(accounts, i);
			gint64 account_id = venture_entity_get_id(account);
			const VentureMoney *found = g_hash_table_lookup(balances, &account_id);
			g_autoptr(VentureMoney) balance = (NULL != found)
				? venture_money_copy(found) : venture_money_new_zero(currency);
			g_autoptr(VentureMoney) magnitude = NULL;
			g_autoptr(VkLedgerColumn) column = NULL;
			g_autofree gchar *code = NULL;
			g_autofree gchar *name = NULL;
			gboolean debit;

			if (NULL == balance)
				goto fail;
			/* The sign of the balance picks the column, its magnitude
			 * goes in it (vk_ledger_column). */
			column = vk_ledger_column(balance->amount);
			if (VK_LEDGER_COLUMN_SKIP == column->tag)
				continue;
			if (VK_LEDGER_COLUMN_UNREPRESENTABLE == column->tag)
			{
				g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_BALANCE, "Trial balance magnitude overflows");
				goto fail;
			}
			debit = VK_LEDGER_COLUMN_DEBIT == column->tag;
			magnitude = venture_money_new(debit ? column->u.debit.amount : column->u.credit.amount,
				balance->currency, balance->exponent);
			if (0 != g_ascii_strcasecmp(zero->currency, magnitude->currency))
			{
				g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
					"Cannot combine %s and %s: no exchange rate is available "
					"and guessing one would be wrong", zero->currency, magnitude->currency);
				goto fail;
			}
			g_ptr_array_add(columns, vk_ledger_line_new(magnitude->amount, (gint64)magnitude->exponent, debit));
			g_object_get(account, "code", &code, "name", &name, NULL);
			venture_report_result_begin_row(result);
			venture_report_result_set_text(result, "code", code);
			venture_report_result_set_text(result, "name", name);
			venture_report_result_set_text(result, "currency", currency);
			venture_report_result_set_text(result, "books", label);
			venture_report_result_set_money(result, "debit", debit ? magnitude : zero);
			venture_report_result_set_money(result, "credit", debit ? zero : magnitude);
		}
		/* Each column's total from zero, and debits minus credits, which
		 * must be zero (vk_ledger_trial). */
		totals = vk_ledger_trial(columns, (gint64)zero->exponent);
		if (VK_LEDGER_TRIAL_OVERFLOWED == totals->tag)
		{
			g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
				"Monetary addition overflows a 64-bit minor-unit amount");
			goto fail;
		}
		if (VK_LEDGER_TRIAL_EVEN != totals->tag)
		{
			g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_BALANCE, "The trial balance does not balance");
			goto fail;
		}
		debits = venture_money_new(totals->u.even.debits, zero->currency, (guint8)totals->u.even.debit_exponent);
		credits = venture_money_new(totals->u.even.credits, zero->currency, (guint8)totals->u.even.credit_exponent);
		difference = venture_money_new(0, zero->currency,
			(guint8)MAX(totals->u.even.debit_exponent, totals->u.even.credit_exponent));
		venture_report_result_add_metric(result, venture_metric_new_money(debit_key, "Debits", debits));
		venture_report_result_add_metric(result, venture_metric_new_money(credit_key, "Credits", credits));
		venture_report_result_add_metric(result, venture_metric_new_money(difference_key, "Difference", difference));
	}
	if (g_list_length(names) > 1)
	{
		g_autofree gchar *note = g_strdup_printf("Each currency is its own set of books, balanced "
			"on its own and never added to another: %s. Amounts converted into the book "
			"currency are in its section already.", sections->str);
		venture_report_result_append_note(result, note);
	}
	if (!venture_database_commit(db, error))
		return NULL;
	return g_steal_pointer(&result);
fail:
	venture_database_rollback(db);
	return NULL;
}

void
venture_ledger_register_report(VentureReportRegistry *registry)
{
	venture_report_registry_add(registry, VENTURE_REPORT(venture_func_report_new_classified(VENTURE_DATA_CLASS_TENANT,
		"trial_balance", "Trial balance",
		"Posted account balances as of the period end, for one legal entity, separately per book currency",
		trial_balance)));
}
