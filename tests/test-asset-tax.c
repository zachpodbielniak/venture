/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <venture.h>
#include "venture-test-util.h"
#include "venture-test-ready-database.h"

typedef struct
{
	VentureDatabase *db;
	VentureConfig *config;
	VentureContext *context;
	gint64 org;
} Fixture;

static void
setup(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	(void)data;
	f->config = venture_config_new();
	f->db = venture_database_new("sqlite://:memory:", &error);
	g_assert_no_error(error);
	f->context = venture_context_new(f->config, f->db);
	g_assert_true(venture_test_database_make_ready(f->db, &error));
	g_assert_no_error(error);
	f->org = venture_context_get_default_organization_id(f->context);
}

static void
teardown(Fixture *f, gconstpointer data)
{
	(void)data;
	g_clear_object(&f->context);
	g_clear_object(&f->db);
	g_clear_object(&f->config);
}

static void
save(Fixture *f, VentureEntity *entity)
{
	g_autoptr(GError) error = NULL;
	g_assert_true(venture_database_save(f->db, entity, NULL, &error));
	g_assert_no_error(error);
}

static gint64
account(Fixture *f, const gchar *code, VentureAccountKind kind)
{
	g_autoptr(VentureEntity) entity = VENTURE_ENTITY(venture_account_new());
	g_object_set(entity, "organization-id", f->org, "name", code, "code", code,
		"kind", kind, "active", TRUE, NULL);
	save(f, entity);
	return venture_entity_get_id(entity);
}

static VentureEntity *
asset(Fixture *f, const gchar *tag)
{
	VentureEntity *entity = VENTURE_ENTITY(venture_fixed_asset_new());
	g_autoptr(VentureMoney) cost = venture_money_new_for_currency(120000, "USD");
	g_autoptr(VentureMoney) salvage = venture_money_new_zero("USD");
	g_autoptr(GDateTime) date = g_date_time_new_utc(2026, 1, 1, 0, 0, 0);
	g_object_set(entity, "organization-id", f->org, "name", "Van", "tag", tag,
		"cost", cost, "salvage-value", salvage, "useful-life-months", (gint64)24,
		"tax-useful-life-months", (gint64)12, "tax-method", VENTURE_ASSET_METHOD_STRAIGHT_LINE,
		"tax-convention", VENTURE_ASSET_CONVENTION_HALF_YEAR,
		"acquired-at", date, "in-service-at", date,
		"asset-account-id", account(f, tag, VENTURE_ACCOUNT_KIND_ASSET),
		"accumulated-depreciation-account-id", account(f, "AD", VENTURE_ACCOUNT_KIND_ASSET),
		"depreciation-expense-account-id", account(f, "DE", VENTURE_ACCOUNT_KIND_EXPENSE), NULL);
	save(f, entity);
	return entity;
}

static void
place(Fixture *f, VentureEntity *entity)
{
	g_autoptr(GError) error = NULL;
	g_assert_true(venture_entity_set_field_from_string(entity, "operation", "place", &error));
	g_assert_no_error(error);
	save(f, entity);
}

static GPtrArray *
rows_of(Fixture *f, GType type)
{
	g_autoptr(VentureQuery) query = venture_query_new(type);
	g_autoptr(GError) error = NULL;
	GPtrArray *rows;
	venture_query_set_organization(query, f->org);
	venture_query_set_limit(query, 0);
	rows = venture_database_find(f->db, query, &error);
	g_assert_no_error(error);
	return rows;
}

static void
test_tax_schedule_separate(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) entity = asset(f, "VAN");
	g_autoptr(GPtrArray) book = NULL;
	g_autoptr(GPtrArray) tax = NULL;
	gint64 tax_sum = 0;
	guint i;
	(void)data;
	place(f, entity);
	book = rows_of(f, VENTURE_TYPE_DEPRECIATION_ENTRY);
	tax = rows_of(f, VENTURE_TYPE_TAX_DEPRECIATION_ENTRY);
	g_assert_cmpuint(book->len, ==, 24);
	g_assert_cmpuint(tax->len, ==, 12);
	for (i = 0; i < tax->len; i++)
	{
		g_autoptr(VentureMoney) amount = NULL;
		g_object_get(g_ptr_array_index(tax, i), "amount", &amount, NULL);
		tax_sum += amount->amount;
	}
	g_assert_cmpint(tax_sum, ==, 120000);
}

static void
test_tax_does_not_post_to_book(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) entity = asset(f, "BOOK");
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_JOURNAL);
	g_autoptr(GPtrArray) journals = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureReportResult) income = NULL;
	g_autoptr(JsonObject) options = json_object_new();
	g_autoptr(VentureDateRange) period = NULL;
	VentureReport *report;
	gboolean tax_book = FALSE;
	(void)data;
	place(f, entity);
	g_assert_cmpint(venture_asset_service_run_period(venture_asset_service_get(f->db),
		"2026-01", f->org, FALSE, NULL, &error), ==, 1);
	g_assert_no_error(error);
	venture_query_set_organization(query, f->org);
	journals = venture_database_find(f->db, query, &error);
	g_assert_cmpuint(journals->len, ==, 1);
	g_object_get(g_ptr_array_index(journals, 0), "tax-book", &tax_book, NULL);
	g_assert_false(tax_book);
	g_assert_cmpint(venture_asset_service_run_tax_period(venture_asset_service_get(f->db),
		"2026-01", f->org, FALSE, NULL, &error), ==, 1);
	g_assert_no_error(error);
	g_clear_pointer(&journals, g_ptr_array_unref);
	journals = venture_database_find(f->db, query, &error);
	g_assert_cmpuint(journals->len, ==, 2);
	{
		guint i;
		guint tax_books = 0;
		for (i = 0; i < journals->len; i++)
		{
			gboolean flagged = FALSE;
			g_autofree gchar *source = NULL;
			g_object_get(g_ptr_array_index(journals, i), "tax-book", &flagged, "source-type", &source, NULL);
			if (g_strcmp0(source, "tax_depreciation_entry") == 0)
			{
				g_assert_true(flagged);
				tax_books++;
			}
			else
				g_assert_false(flagged);
		}
		g_assert_cmpuint(tax_books, ==, 1);
	}
	report = venture_report_registry_lookup(venture_context_get_report_registry(f->context), "income_statement");
	period = venture_context_parse_period(f->context, "2026-01", &error);
	json_object_set_int_member(options, "organization_id", f->org);
	json_object_set_string_member(options, "currency", "USD");
	income = venture_report_generate(report, f->context, period, options, &error);
	g_assert_no_error(error);
	{
		guint i;
		gint64 expenses = 0;
		for (i = 0; i < venture_report_result_get_row_count(income); i++)
		{
			const GValue *key = venture_report_result_get_cell(income, i, "key");
			if (key != NULL && g_strcmp0(g_value_get_string(key), "expenses") == 0)
			{
				const GValue *value = venture_report_result_get_cell(income, i, "current");
				expenses = ((const VentureMoney *)g_value_get_boxed(value))->amount;
			}
		}
		g_assert_cmpint(expenses, ==, 5000);
	}
}

static void
test_declining_tax(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) entity = asset(f, "DBL");
	g_autoptr(GPtrArray) tax = NULL;
	gint64 sum = 0;
	guint i;
	(void)data;
	g_object_set(entity, "tax-method", VENTURE_ASSET_METHOD_DECLINING_BALANCE,
		"tax-convention", VENTURE_ASSET_CONVENTION_FULL_MONTH, NULL);
	save(f, entity);
	place(f, entity);
	tax = rows_of(f, VENTURE_TYPE_TAX_DEPRECIATION_ENTRY);
	g_assert_cmpuint(tax->len, ==, 12);
	for (i = 0; i < tax->len; i++)
	{
		g_autoptr(VentureMoney) amount = NULL;
		g_object_get(g_ptr_array_index(tax, i), "amount", &amount, NULL);
		sum += amount->amount;
	}
	g_assert_cmpint(sum, ==, 120000);
}

static gint64
balance_of(Fixture *f, gint64 account_id)
{
	g_autoptr(GDateTime) when = g_date_time_new_utc(2027, 1, 1, 0, 0, 0);
	g_autoptr(GError) error = NULL;
	VenturePostingService *posting = venture_database_get_posting_service(f->db);
	g_autoptr(VentureMoney) one = venture_posting_service_account_balance(posting, account_id, f->org, "USD", when, &error);
	g_autoptr(GHashTable) all = NULL;
	const VentureMoney *found;
	g_assert_no_error(error);
	all = venture_posting_service_account_balances(posting, f->org, "USD", when, &error);
	g_assert_no_error(error);
	found = g_hash_table_lookup(all, &account_id);
	g_assert_cmpint(found != NULL ? found->amount : 0, ==, one->amount);
	return one->amount;
}

/* The tax run is a second opinion on the same asset. The statements never
 * counted it; the account balance and the trial balance did, so the books
 * disagreed with themselves by the tax depreciation. */
static void
test_tax_not_in_balances(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) entity = asset(f, "BAL");
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonObject) options = json_object_new();
	g_autoptr(VentureDateRange) period = NULL;
	g_autoptr(VentureReportResult) trial = NULL;
	VentureAssetService *service = venture_asset_service_get(f->db);
	gint64 expense = 0, accumulated = 0;
	gboolean seen = FALSE;
	guint i;
	(void)data;
	place(f, entity);
	g_object_get(entity, "depreciation-expense-account-id", &expense,
		"accumulated-depreciation-account-id", &accumulated, NULL);
	g_assert_cmpint(venture_asset_service_run_period(service, "2026-01", f->org, FALSE, NULL, &error), ==, 1);
	g_assert_no_error(error);
	g_assert_cmpint(venture_asset_service_run_tax_period(service, "2026-01", f->org, FALSE, NULL, &error), ==, 1);
	g_assert_no_error(error);
	g_assert_cmpint(balance_of(f, expense), ==, 5000);
	g_assert_cmpint(balance_of(f, accumulated), ==, -5000);
	period = venture_context_parse_period(f->context, "2026-01", &error);
	json_object_set_int_member(options, "organization_id", f->org);
	trial = venture_report_generate(venture_report_registry_lookup(
		venture_context_get_report_registry(f->context), "trial_balance"), f->context, period, options, &error);
	g_assert_no_error(error);
	for (i = 0; i < venture_report_result_get_row_count(trial); i++)
	{
		const GValue *code = venture_report_result_get_cell(trial, i, "code");
		const GValue *debit = venture_report_result_get_cell(trial, i, "debit");
		if (g_strcmp0(g_value_get_string(code), "DE") != 0)
			continue;
		g_assert_cmpint(((const VentureMoney *)g_value_get_boxed(debit))->amount, ==, 5000);
		seen = TRUE;
	}
	g_assert_true(seen);
}

static guint
tax_rows_in(Fixture *f, gint64 asset_id, VentureScheduleState wanted)
{
	g_autoptr(GPtrArray) rows = rows_of(f, VENTURE_TYPE_TAX_DEPRECIATION_ENTRY);
	guint i, count = 0;
	for (i = 0; i < rows->len; i++)
	{
		gint64 owner = 0;
		VentureScheduleState state;
		g_object_get(g_ptr_array_index(rows, i), "asset-id", &owner, "state", &state, NULL);
		if (owner == asset_id && state == wanted)
			count++;
	}
	return count;
}

/* Disposing of an asset ended its book schedule but not its tax one, and
 * the next tax run refused over the gone asset -- for every asset. */
static void
test_disposal_ends_tax_schedule(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) gone = asset(f, "GONE");
	g_autoptr(VentureEntity) kept = NULL;
	g_autoptr(VentureEntity) current = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *sql = NULL;
	VentureAssetService *service = venture_asset_service_get(f->db);
	gint64 gone_id, kept_id, kept_expense = 0;
	(void)data;
	place(f, gone);
	gone_id = venture_entity_get_id(gone);
	kept = VENTURE_ENTITY(g_object_new(VENTURE_TYPE_FIXED_ASSET, NULL));
	{
		g_autoptr(VentureMoney) cost = venture_money_new_for_currency(240000, "USD");
		g_autoptr(VentureMoney) salvage = venture_money_new_zero("USD");
		g_autoptr(GDateTime) date = g_date_time_new_utc(2026, 1, 1, 0, 0, 0);
		gint64 asset_account = 0, accumulated = 0;
		g_object_get(gone, "asset-account-id", &asset_account,
			"accumulated-depreciation-account-id", &accumulated,
			"depreciation-expense-account-id", &kept_expense, NULL);
		g_object_set(kept, "organization-id", f->org, "name", "Kept", "tag", "KEPT", "cost", cost,
			"salvage-value", salvage, "useful-life-months", (gint64)24, "tax-useful-life-months", (gint64)12,
			"acquired-at", date, "in-service-at", date, "asset-account-id", asset_account,
			"accumulated-depreciation-account-id", accumulated,
			"depreciation-expense-account-id", kept_expense, NULL);
		save(f, kept);
	}
	place(f, kept);
	kept_id = venture_entity_get_id(kept);
	g_assert_cmpint(venture_asset_service_run_tax_period(service, "2026-01", f->org, FALSE, NULL, &error), ==, 2);
	g_assert_no_error(error);
	current = venture_database_get(f->db, VENTURE_TYPE_FIXED_ASSET, gone_id, &error);
	g_assert_true(venture_entity_set_field_from_string(current, "disposed-at", "2026-02-01", &error));
	g_assert_true(venture_entity_set_field_from_string(current, "disposal-proceeds", "0 USD", &error));
	g_assert_true(venture_asset_service_dispose(service, current, FALSE, NULL, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(tax_rows_in(f, gone_id, VENTURE_SCHEDULE_STATE_SCHEDULED), ==, 0);
	g_assert_cmpuint(tax_rows_in(f, gone_id, VENTURE_SCHEDULE_STATE_SKIPPED), ==, 11);
	g_assert_cmpuint(tax_rows_in(f, gone_id, VENTURE_SCHEDULE_STATE_POSTED), ==, 1);
	/* The other asset's schedule goes on. */
	g_assert_cmpint(venture_asset_service_run_tax_period(service, "2026-02", f->org, FALSE, NULL, &error), ==, 1);
	g_assert_no_error(error);

	/* Rows left scheduled by a disposal made before this rule: the run
	 * passes over them and ends them, a dry run only passes over them. */
	sql = g_strdup_printf("UPDATE tax_depreciation_entries SET state = (SELECT state FROM tax_depreciation_entries"
		" WHERE asset_id = %" G_GINT64_FORMAT " AND period = '2026-03') WHERE asset_id = %" G_GINT64_FORMAT
		" AND period = '2026-03'", kept_id, gone_id);
	g_assert_true(venture_database_execute(f->db, sql, NULL, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(tax_rows_in(f, gone_id, VENTURE_SCHEDULE_STATE_SCHEDULED), ==, 1);
	g_assert_cmpint(venture_asset_service_run_tax_period(service, "2026-03", f->org, TRUE, NULL, &error), ==, 1);
	g_assert_no_error(error);
	g_assert_cmpuint(tax_rows_in(f, gone_id, VENTURE_SCHEDULE_STATE_SCHEDULED), ==, 1);
	g_assert_cmpint(venture_asset_service_run_tax_period(service, "2026-03", f->org, FALSE, NULL, &error), ==, 1);
	g_assert_no_error(error);
	g_assert_cmpuint(tax_rows_in(f, gone_id, VENTURE_SCHEDULE_STATE_SCHEDULED), ==, 0);
	g_assert_cmpuint(tax_rows_in(f, kept_id, VENTURE_SCHEDULE_STATE_POSTED), ==, 3);
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_test_add("/assets/tax-schedule", Fixture, NULL, setup, test_tax_schedule_separate, teardown);
	g_test_add("/assets/tax-book-flag", Fixture, NULL, setup, test_tax_does_not_post_to_book, teardown);
	g_test_add("/assets/tax-declining", Fixture, NULL, setup, test_declining_tax, teardown);
	g_test_add("/assets/tax-not-in-balances", Fixture, NULL, setup, test_tax_not_in_balances, teardown);
	g_test_add("/assets/tax-ends-with-asset", Fixture, NULL, setup, test_disposal_ends_tax_schedule, teardown);
	return g_test_run();
}
