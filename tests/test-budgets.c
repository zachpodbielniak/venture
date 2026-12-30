/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <venture.h>
#include <libsoup/soup.h>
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
	f->db = venture_database_new("sqlite://:memory:", &error);
	g_assert_no_error(error);
	g_assert_true(venture_test_database_make_ready(f->db, &error));
	g_assert_no_error(error);
	f->config = venture_config_new();
	g_object_set(f->config, "locale-timezone", "UTC", NULL);
	f->context = venture_context_new(f->config, f->db);
	f->org = venture_context_get_default_organization_id(f->context);
}

static void
teardown(Fixture *f, gconstpointer data)
{
	(void)data;
	g_clear_object(&f->context);
	g_clear_object(&f->config);
	g_clear_object(&f->db);
}

static gint64
account(Fixture *f, const gchar *code)
{
	g_autoptr(VentureQuery) q = venture_query_new(VENTURE_TYPE_ACCOUNT);
	g_autoptr(VentureEntity) row = NULL;
	venture_query_set_organization(q, f->org);
	venture_query_add_filter_string(q, "code", VENTURE_FILTER_OP_EQ, code, NULL);
	row = venture_database_find_one(f->db, q, NULL);
	g_assert_nonnull(row);
	return venture_entity_get_id(row);
}

static void
save(Fixture *f, VentureEntity *entity)
{
	g_autoptr(GError) error = NULL;
	g_assert_true(venture_database_save(f->db, entity, NULL, &error));
	g_assert_no_error(error);
}

static void
post(Fixture *f, const gchar *when, const gchar *debit, const gchar *credit, gint64 amount)
{
	g_autoptr(VentureJournal) header = venture_journal_new();
	g_autoptr(VentureJournal) posted = NULL;
	g_autoptr(GPtrArray) lines = g_ptr_array_new_with_free_func(g_object_unref);
	g_autoptr(GDateTime) date = g_date_time_new_from_iso8601(when, NULL);
	g_autoptr(VentureMoney) money = venture_money_new_for_currency(amount, "USD");
	g_autoptr(GError) error = NULL;
	VentureJournalLine *line;
	g_object_set(header, "organization-id", f->org, "source-type", "organization",
		"source-id", f->org, "occurred-at", date, "currency", "USD", NULL);
	line = venture_journal_line_new();
	g_object_set(line, "account-id", account(f, debit), "side", VENTURE_LEDGER_SIDE_DEBIT, "amount", money, NULL);
	g_ptr_array_add(lines, line);
	line = venture_journal_line_new();
	g_object_set(line, "account-id", account(f, credit), "side", VENTURE_LEDGER_SIDE_CREDIT, "amount", money, NULL);
	g_ptr_array_add(lines, line);
	posted = venture_posting_service_post(venture_database_get_posting_service(f->db), header, lines, NULL, NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(posted);
}

static void
post_dim(Fixture *f, const gchar *when, const gchar *debit, const gchar *credit, gint64 amount, const gchar *dimension)
{
	g_autoptr(VentureJournal) header = venture_journal_new();
	g_autoptr(VentureJournal) posted = NULL;
	g_autoptr(GPtrArray) lines = g_ptr_array_new_with_free_func(g_object_unref);
	g_autoptr(GDateTime) date = g_date_time_new_from_iso8601(when, NULL);
	g_autoptr(VentureMoney) money = venture_money_new_for_currency(amount, "USD");
	g_autoptr(GError) error = NULL;
	VentureJournalLine *line;
	g_object_set(header, "organization-id", f->org, "source-type", "organization",
		"source-id", f->org, "occurred-at", date, "currency", "USD", NULL);
	line = venture_journal_line_new();
	g_object_set(line, "account-id", account(f, debit), "side", VENTURE_LEDGER_SIDE_DEBIT,
		"amount", money, "dimension", dimension, NULL);
	g_ptr_array_add(lines, line);
	line = venture_journal_line_new();
	g_object_set(line, "account-id", account(f, credit), "side", VENTURE_LEDGER_SIDE_CREDIT,
		"amount", money, "dimension", dimension, NULL);
	g_ptr_array_add(lines, line);
	posted = venture_posting_service_post(venture_database_get_posting_service(f->db), header, lines, NULL, NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(posted);
}

static gint64
cell(VentureReportResult *r, const gchar *key, const gchar *column)
{
	guint i;
	for (i = 0; i < venture_report_result_get_row_count(r); i++)
	{
		const GValue *name = venture_report_result_get_cell(r, i, "key");
		if (name != NULL && g_strcmp0(g_value_get_string(name), key) == 0)
		{
			const GValue *value = venture_report_result_get_cell(r, i, column);
			g_assert_nonnull(value);
			g_assert_true(G_VALUE_HOLDS(value, VENTURE_TYPE_MONEY));
			return ((const VentureMoney *)g_value_get_boxed(value))->amount;
		}
	}
	g_error("Missing budget row %s", key);
	return 0;
}

static gint64
metric_money(VentureReportResult *r, const gchar *key)
{
	GPtrArray *metrics = venture_report_result_get_metrics(r);
	guint i;
	for (i = 0; i < metrics->len; i++)
	{
		VentureMetric *metric = g_ptr_array_index(metrics, i);
		if (g_strcmp0(venture_metric_get_key(metric), key) == 0)
		{
			const VentureMoney *money = venture_metric_get_money(metric);
			g_assert_nonnull(money);
			return money->amount;
		}
	}
	g_error("Missing metric %s", key);
	return 0;
}

static void
test_records(void)
{
	VentureEntityRegistry *registry = venture_entity_registry_get_default();
	g_assert_cmpuint(venture_entity_registry_lookup(registry, "budget"), !=, G_TYPE_INVALID);
	g_assert_cmpuint(venture_entity_registry_lookup(registry, "budget_line"), !=, G_TYPE_INVALID);
}

static void
test_vs_actual(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) budget = VENTURE_ENTITY(venture_budget_new());
	g_autoptr(VentureEntity) line = VENTURE_ENTITY(venture_budget_line_new());
	g_autoptr(VentureMoney) planned = venture_money_new_for_currency(10000, "USD");
	g_autoptr(VentureReportResult) result = NULL;
	g_autoptr(GError) error = NULL;
	(void)data;
	g_object_set(budget, "organization-id", f->org, "name", "August plan", "period", "2026-08",
		"currency", "USD", "status", "active", NULL);
	save(f, budget);
	g_object_set(line, "organization-id", f->org, "budget-id", venture_entity_get_id(budget),
		"account-id", account(f, "6900"), "period", "2026-08", "amount", planned, "dimension", "ops", NULL);
	save(f, line);
	post_dim(f, "2026-08-10T00:00:00Z", "6900", "1000", 4000, "ops");
	result = venture_budget_service_vs_actual(venture_budget_service_get(f->db), f->org, "2026-08", NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(result);
	g_assert_cmpint(cell(result, "6900", "budget"), ==, 10000);
	g_assert_cmpint(cell(result, "6900", "actual"), ==, 4000);
	g_assert_cmpint(cell(result, "6900", "variance"), ==, -6000);
}

/* The actual cell as money, for comparing amounts written at different
 * exponents. */
static VentureMoney *
cell_money(VentureReportResult *r, const gchar *key, const gchar *column)
{
	guint i;
	for (i = 0; i < venture_report_result_get_row_count(r); i++)
	{
		const GValue *name = venture_report_result_get_cell(r, i, "key");
		if (name != NULL && g_strcmp0(g_value_get_string(name), key) == 0)
			return venture_money_copy(g_value_get_boxed(venture_report_result_get_cell(r, i, column)));
	}
	g_error("Missing budget row %s", key);
	return NULL;
}

/*
 * An actual whose ledger balance carries more places than the currency's
 * own is still that amount. The actual used to be the raw difference of
 * the balance's minor units, relabelled at the currency's exponent: 40.005
 * USD spent (40005 at exponent 3) read as 400.05 USD. The normal-side
 * balance is now a checked, exponent-aware kernel subtraction. Breaks if
 * actual_for goes back to raw gint64 arithmetic.
 */
static void
test_vs_actual_exponent(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) budget = VENTURE_ENTITY(venture_budget_new());
	g_autoptr(VentureEntity) line = VENTURE_ENTITY(venture_budget_line_new());
	g_autoptr(VentureMoney) planned = venture_money_new_for_currency(10000, "USD");
	g_autoptr(VentureMoney) spent = venture_money_new(40005, "USD", 3);
	g_autoptr(VentureMoney) actual = NULL;
	g_autoptr(VentureJournal) header = venture_journal_new();
	g_autoptr(VentureJournal) posted = NULL;
	g_autoptr(GPtrArray) lines = g_ptr_array_new_with_free_func(g_object_unref);
	g_autoptr(GDateTime) date = g_date_time_new_from_iso8601("2026-08-10T00:00:00Z", NULL);
	g_autoptr(VentureReportResult) result = NULL;
	g_autoptr(GError) error = NULL;
	VentureJournalLine *journal_line;
	(void)data;
	g_object_set(budget, "organization-id", f->org, "name", "August plan", "period", "2026-08",
		"currency", "USD", "status", "active", NULL);
	save(f, budget);
	g_object_set(line, "organization-id", f->org, "budget-id", venture_entity_get_id(budget),
		"account-id", account(f, "6900"), "period", "2026-08", "amount", planned, NULL);
	save(f, line);
	g_object_set(header, "organization-id", f->org, "source-type", "organization",
		"source-id", f->org, "occurred-at", date, "currency", "USD", NULL);
	journal_line = venture_journal_line_new();
	g_object_set(journal_line, "account-id", account(f, "6900"), "side", VENTURE_LEDGER_SIDE_DEBIT, "amount", spent, NULL);
	g_ptr_array_add(lines, journal_line);
	journal_line = venture_journal_line_new();
	g_object_set(journal_line, "account-id", account(f, "1000"), "side", VENTURE_LEDGER_SIDE_CREDIT, "amount", spent, NULL);
	g_ptr_array_add(lines, journal_line);
	posted = venture_posting_service_post(venture_database_get_posting_service(f->db), header, lines, NULL, NULL, &error);
	g_assert_no_error(error);
	result = venture_budget_service_vs_actual(venture_budget_service_get(f->db), f->org, "2026-08", NULL, &error);
	g_assert_no_error(error);
	actual = cell_money(result, "6900", "actual");
	g_assert_true(venture_money_equal(actual, spent));
}

static void
test_cash_forecast(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) budget = VENTURE_ENTITY(venture_budget_new());
	g_autoptr(VentureEntity) income = VENTURE_ENTITY(venture_budget_line_new());
	g_autoptr(VentureEntity) expense = VENTURE_ENTITY(venture_budget_line_new());
	g_autoptr(VentureMoney) in_amount = venture_money_new_for_currency(50000, "USD");
	g_autoptr(VentureMoney) out_amount = venture_money_new_for_currency(10000, "USD");
	g_autoptr(VentureReportResult) result = NULL;
	g_autoptr(GError) error = NULL;
	(void)data;
	g_object_set(budget, "organization-id", f->org, "name", "August plan", "period", "2026-08",
		"currency", "USD", "status", "active", NULL);
	save(f, budget);
	g_object_set(income, "organization-id", f->org, "budget-id", venture_entity_get_id(budget),
		"account-id", account(f, "4000"), "period", "2026-08", "amount", in_amount, NULL);
	save(f, income);
	g_object_set(expense, "organization-id", f->org, "budget-id", venture_entity_get_id(budget),
		"account-id", account(f, "6900"), "period", "2026-08", "amount", out_amount, NULL);
	save(f, expense);
	post(f, "2026-08-02T00:00:00Z", "1100", "4000", 15000);
	post(f, "2026-08-03T00:00:00Z", "6900", "2000", 2000);
	result = venture_budget_service_cash_forecast(venture_budget_service_get(f->db), f->org, "2026-08", &error);
	g_assert_no_error(error);
	g_assert_nonnull(result);
	g_assert_cmpint(metric_money(result, "receivables"), ==, 15000);
	g_assert_cmpint(metric_money(result, "payables"), ==, 2000);
	g_assert_cmpint(metric_money(result, "budget_in"), ==, 35000);
	g_assert_cmpint(metric_money(result, "budget_out"), ==, 8000);
	g_assert_cmpint(metric_money(result, "forecast"), ==, 15000 - 2000 + 35000 - 8000);
}

static void
test_module_off(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	(void)data;
	venture_config_set_module_enabled(f->config, "budgets", FALSE);
	g_assert_null(venture_report_registry_lookup(venture_context_get_report_registry(f->context), "budget_vs_actual"));
	g_assert_null(venture_report_registry_lookup(venture_context_get_report_registry(f->context), "budget_envelopes"));
	g_assert_false(venture_entity_registry_is_type_enabled(venture_entity_registry_get_default(), "budget"));
	g_assert_null(venture_budget_service_vs_actual(venture_budget_service_get(f->db), f->org, "2026-08", NULL, &error));
	g_assert_nonnull(strstr(error->message, "budgets"));
	venture_config_set_module_enabled(f->config, "budgets", TRUE);
}

static void
test_dimension_actuals(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) budget = VENTURE_ENTITY(venture_budget_new());
	g_autoptr(VentureEntity) line = VENTURE_ENTITY(venture_budget_line_new());
	g_autoptr(VentureMoney) planned = venture_money_new_for_currency(10000, "USD");
	g_autoptr(VentureReportResult) whole = NULL;
	g_autoptr(VentureReportResult) ops = NULL;
	g_autoptr(GError) error = NULL;
	(void)data;
	g_object_set(budget, "organization-id", f->org, "name", "August plan", "period", "2026-08",
		"currency", "USD", "status", "active", NULL);
	save(f, budget);
	g_object_set(line, "organization-id", f->org, "budget-id", venture_entity_get_id(budget),
		"account-id", account(f, "6900"), "period", "2026-08", "amount", planned, "dimension", "ops", NULL);
	save(f, line);
	post_dim(f, "2026-08-10T00:00:00Z", "6900", "1000", 4000, "ops");
	post_dim(f, "2026-08-11T00:00:00Z", "6900", "1000", 2500, "sales");
	whole = venture_budget_service_vs_actual(venture_budget_service_get(f->db), f->org, "2026-08", NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpint(cell(whole, "6900", "actual"), ==, 4000);
	ops = venture_budget_service_vs_actual(venture_budget_service_get(f->db), f->org, "2026-08", "ops", &error);
	g_assert_no_error(error);
	g_assert_cmpint(cell(ops, "6900", "actual"), ==, 4000);
}

/* A line of the August plan @budget. */
static void
plan_line(Fixture *f, VentureEntity *budget, const gchar *code, gint64 amount, const gchar *dimension)
{
	g_autoptr(VentureEntity) line = VENTURE_ENTITY(venture_budget_line_new());
	g_autoptr(VentureMoney) planned = venture_money_new_for_currency(amount, "USD");
	g_object_set(line, "organization-id", f->org, "budget-id", venture_entity_get_id(budget),
		"account-id", account(f, code), "period", "2026-08", "amount", planned, "dimension", dimension, NULL);
	save(f, line);
}

static gint64
row_money(VentureReportResult *r, guint row, const gchar *column)
{
	return ((const VentureMoney *)g_value_get_boxed(venture_report_result_get_cell(r, row, column)))->amount;
}

/*
 * A posting is charged to one line. Two dimensions and a line for the rest
 * of the same account each take their own postings, the total is what was
 * posted, and the forecast takes the same actuals off each plan. Breaks if
 * the undimensioned line answers for the whole account again, or the
 * forecast charges every line with it.
 */
static void
test_actuals_once(Fixture *f, gconstpointer data)
{
	VentureBudgetService *service = venture_budget_service_get(f->db);
	g_autoptr(VentureEntity) budget = VENTURE_ENTITY(venture_budget_new());
	g_autoptr(VentureReportResult) result = NULL;
	g_autoptr(VentureReportResult) forecast = NULL;
	g_autoptr(GError) error = NULL;
	(void)data;
	g_object_set(budget, "organization-id", f->org, "name", "August plan", "period", "2026-08",
		"currency", "USD", "status", "active", NULL);
	save(f, budget);
	plan_line(f, budget, "6900", 10000, NULL);
	plan_line(f, budget, "6900", 10000, "ops");
	plan_line(f, budget, "6900", 10000, "sales");
	/* The same account and dimension twice: 3000 of plan, then 10000. */
	plan_line(f, budget, "4000", 3000, NULL);
	plan_line(f, budget, "4000", 10000, NULL);
	post_dim(f, "2026-08-10T00:00:00Z", "6900", "1000", 4000, "ops");
	post_dim(f, "2026-08-11T00:00:00Z", "6900", "1000", 2500, "sales");
	post(f, "2026-08-12T00:00:00Z", "6900", "1000", 700);
	post(f, "2026-08-13T00:00:00Z", "1000", "4000", 5000);
	result = venture_budget_service_vs_actual(service, f->org, "2026-08", NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(venture_report_result_get_row_count(result), ==, 5);
	/* Newest line first. */
	g_assert_cmpint(row_money(result, 0, "actual"), ==, 2000);
	g_assert_cmpint(row_money(result, 1, "actual"), ==, 3000);
	g_assert_cmpint(row_money(result, 2, "actual"), ==, 2500);
	g_assert_cmpint(row_money(result, 3, "actual"), ==, 4000);
	g_assert_cmpint(row_money(result, 4, "actual"), ==, 700);
	g_assert_cmpint(metric_money(result, "actual"), ==, 7200 + 5000);
	forecast = venture_budget_service_cash_forecast(service, f->org, "2026-08", &error);
	g_assert_no_error(error);
	g_assert_cmpint(metric_money(forecast, "budget_out"), ==, 30000 - 7200);
	g_assert_cmpint(metric_money(forecast, "budget_in"), ==, 13000 - 5000);
}

/* A line that names no dimension has its plan's. */
static void
test_plan_dimension(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) budget = VENTURE_ENTITY(venture_budget_new());
	g_autoptr(VentureReportResult) result = NULL;
	g_autoptr(GError) error = NULL;
	(void)data;
	g_object_set(budget, "organization-id", f->org, "name", "Ops plan", "period", "2026-08",
		"currency", "USD", "status", "active", "dimension", "ops", NULL);
	save(f, budget);
	plan_line(f, budget, "6900", 10000, NULL);
	post_dim(f, "2026-08-10T00:00:00Z", "6900", "1000", 4000, "ops");
	post_dim(f, "2026-08-11T00:00:00Z", "6900", "1000", 2500, "sales");
	result = venture_budget_service_vs_actual(venture_budget_service_get(f->db), f->org, "2026-08", "ops", &error);
	g_assert_no_error(error);
	g_assert_cmpint(cell(result, "6900", "actual"), ==, 4000);
	g_assert_cmpstr(g_value_get_string(venture_report_result_get_cell(result, 0, "dimension")), ==, "ops");
}

static void
test_invalid_period(Fixture *f, gconstpointer data)
{
	static const gchar *const periods[] = { "2026-08junk", "2026-8", "10000-01", "2026-13", "2026x" };
	guint i;
	(void)data;
	/* Reject the full invalid period before GLib date constructors or report queries see it. */
	for (i = 0; i < G_N_ELEMENTS(periods); i++)
	{
		g_autoptr(GError) error = NULL;
		g_autoptr(VentureReportResult) result = venture_budget_service_vs_actual(
			venture_budget_service_get(f->db), f->org, periods[i], NULL, &error);
		g_assert_null(result);
		g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT);
	}
}

static void
test_envelopes(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureBudget) budget = venture_budget_new();
	g_autoptr(VentureBudgetLine) line = venture_budget_line_new();
	g_autoptr(VentureMoney) planned = venture_money_new_for_currency(10000, "USD");
	g_autoptr(GDateTime) start = g_date_time_new_utc(2027, 1, 1, 0, 0, 0);
	g_autoptr(GDateTime) end = g_date_time_add_months(start, 1);
	g_autoptr(VentureDateRange) range = venture_date_range_new(start, end);
	g_autoptr(VentureReportResult) result = NULL;
	g_autoptr(GError) error = NULL;
	VentureReport *report = venture_report_registry_lookup(
		venture_context_get_report_registry(f->context), "budget_envelopes");
	(void)data;
	g_assert_nonnull(report);
	g_object_set(budget, "organization-id", f->org, "name", "Maple envelopes",
		"period", "2026-12", "currency", "USD", "status", "active", NULL);
	save(f, VENTURE_ENTITY(budget));
	g_object_set(line, "organization-id", f->org, "budget-id", venture_entity_get_id(VENTURE_ENTITY(budget)),
		"account-id", account(f, "6900"), "period", "2026-12", "amount", planned,
		"envelope", TRUE, "rollover", TRUE, NULL);
	save(f, VENTURE_ENTITY(line));
	post(f, "2026-12-10T00:00:00Z", "6900", "1000", 4000);
	post(f, "2027-01-10T00:00:00Z", "6900", "1000", 14000);
	/* Own-account transfers do not spend an envelope. */
	post(f, "2027-01-11T00:00:00Z", "1100", "1000", 5000);
	result = venture_report_generate(report, f->context, range, NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(result);
	g_assert_cmpint(cell(result, "6900", "carried"), ==, 6000);
	g_assert_cmpint(cell(result, "6900", "available"), ==, 16000);
	g_assert_cmpint(cell(result, "6900", "actual"), ==, 14000);
	g_assert_cmpint(cell(result, "6900", "left"), ==, 2000);
	g_assert_cmpstr(g_value_get_string(venture_report_result_get_cell(result, 0, "warning")), ==, "Running low");
	g_clear_object(&result);
	g_object_set(line, "rollover", FALSE, NULL);
	save(f, VENTURE_ENTITY(line));
	result = venture_report_generate(report, f->context, range, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpint(cell(result, "6900", "left"), ==, -4000);
	g_assert_cmpstr(g_value_get_string(venture_report_result_get_cell(result, 0, "warning")), ==, "Over budget");
}

static VentureBudgetLine *
make_envelope(Fixture *f, const gchar *code, const gchar *period, gint64 amount, gboolean rollover)
{
	g_autoptr(VentureBudget) plan = venture_budget_new();
	g_autoptr(VentureMoney) money = venture_money_new_for_currency(amount, "USD");
	VentureBudgetLine *line = venture_budget_line_new();
	g_object_set(plan, "organization-id", f->org, "name", "Maple plan", "period", period,
		"currency", "USD", "status", "active", NULL);
	save(f, VENTURE_ENTITY(plan));
	g_object_set(line, "organization-id", f->org, "budget-id", venture_entity_get_id(VENTURE_ENTITY(plan)),
		"account-id", account(f, code), "period", period, "amount", money,
		"envelope", TRUE, "rollover", rollover, NULL);
	save(f, VENTURE_ENTITY(line));
	return line;
}

static void
test_envelope_rollover(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureBudgetLine) line = make_envelope(f, "6900", "2026-12", 10000, TRUE);
	g_autoptr(VentureBudgetLine) reset = make_envelope(f, "6000", "2026-12", 5000, FALSE);
	g_autoptr(VentureReportResult) result = NULL;
	g_autoptr(GError) error = NULL;
	(void)data;
	post(f, "2026-12-31T23:59:59Z", "6900", "1000", 14000);
	post(f, "2026-12-10T00:00:00Z", "6000", "1000", 1000);
	post(f, "2027-01-01T00:00:00Z", "6900", "1000", 5000);
	post(f, "2027-01-15T00:00:00Z", "1000", "6900", 1000);
	post(f, "2027-02-01T00:00:00Z", "6900", "1000", 6000);
	result = venture_budget_service_envelopes(venture_budget_service_get(f->db), f->org, "2027-01", &error);
	g_assert_no_error(error);
	g_assert_cmpint(cell(result, "6900", "carried"), ==, -4000);
	g_assert_cmpint(cell(result, "6900", "actual"), ==, 4000);
	g_assert_cmpint(cell(result, "6900", "left"), ==, 2000);
	g_assert_cmpint(cell(result, "6000", "carried"), ==, 0);
	g_assert_cmpint(cell(result, "6000", "left"), ==, 5000);
	g_assert_cmpint(metric_money(result, "left"), ==, 7000);
	g_clear_object(&result);
	/* Reports need not be opened each month for allocations to accumulate. */
	result = venture_budget_service_envelopes(venture_budget_service_get(f->db), f->org, "2027-04", &error);
	g_assert_no_error(error);
	g_assert_cmpint(cell(result, "6900", "carried"), ==, 16000);
	g_assert_cmpint(cell(result, "6900", "left"), ==, 26000);
	g_clear_object(&result);
	result = venture_budget_service_envelopes(venture_budget_service_get(f->db), f->org, "2026-11", &error);
	g_assert_no_error(error);
	g_assert_cmpuint(venture_report_result_get_row_count(result), ==, 0);
	g_clear_object(&result);
	result = venture_budget_service_vs_actual(venture_budget_service_get(f->db), f->org, "2026-12", NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(venture_report_result_get_row_count(result), ==, 0);
}

static void
test_envelope_warning(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureBudgetLine) line = make_envelope(f, "6900", "2027-01", 10000, FALSE);
	guint i;
	static const gint64 amounts[] = { 7999, 1, 2000, 1 };
	static const gchar *const states[] = { "On track", "Running low", "Used up", "Over budget" };
	(void)data;
	for (i = 0; i < G_N_ELEMENTS(amounts); i++)
	{
		g_autoptr(GError) error = NULL;
		g_autoptr(VentureReportResult) result = NULL;
		post(f, "2027-01-10T00:00:00Z", "6900", "1000", amounts[i]);
		result = venture_budget_service_envelopes(venture_budget_service_get(f->db), f->org, "2027-01", &error);
		g_assert_no_error(error);
		g_assert_cmpstr(g_value_get_string(venture_report_result_get_cell(result, 0, "warning")), ==, states[i]);
	}
}

static void
refused(Fixture *f, VentureBudgetLine *line)
{
	g_autoptr(GError) error = NULL;
	g_assert_false(venture_database_save(f->db, VENTURE_ENTITY(line), NULL, &error));
	g_assert_nonnull(error);
}

static void
test_envelope_validation(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureBudgetLine) line = make_envelope(f, "6900", "2027-01", 10000, TRUE);
	g_autoptr(VentureBudgetLine) duplicate = venture_budget_line_new();
	g_autoptr(VentureMoney) foreign = venture_money_new_for_currency(10000, "EUR");
	g_autoptr(VentureMoney) negative = venture_money_new_for_currency(-1, "USD");
	g_autoptr(VentureMoney) valid = venture_money_new_for_currency(10000, "USD");
	gint64 budget_id = 0;
	(void)data;
	g_object_set(line, "period", "2027-13", NULL); refused(f, line);
	g_object_set(line, "period", "2027", NULL); refused(f, line);
	g_object_set(line, "period", "2027-01", "account-id", account(f, "1000"), NULL); refused(f, line);
	g_object_set(line, "account-id", account(f, "6900"), "amount", foreign, NULL); refused(f, line);
	g_object_set(line, "amount", negative, NULL); refused(f, line);
	g_object_set(line, "amount", valid, "dimension", "room", NULL); refused(f, line);
	g_object_set(line, "dimension", "", "envelope", FALSE, NULL); refused(f, line);
	g_object_set(line, "envelope", TRUE, NULL);
	save(f, VENTURE_ENTITY(line));
	g_object_get(line, "budget-id", &budget_id, NULL);
	g_object_set(duplicate, "organization-id", f->org, "budget-id", budget_id,
		"account-id", account(f, "6900"), "amount", valid, "period", "2027-02", "envelope", TRUE, NULL);
	refused(f, duplicate);
	{
		g_autoptr(VentureReportResult) result = NULL;
		g_autoptr(GError) error = NULL;
		result = venture_budget_service_envelopes(venture_budget_service_get(f->db), 0, "2027-01", &error);
		g_assert_null(result);
		g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT);
	}
}

static void
test_envelope_inactive_overflow(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureBudgetLine) line = make_envelope(f, "6900", "2027-01", G_MAXINT64, TRUE);
	g_autoptr(VentureReportResult) result = NULL;
	g_autoptr(VentureEntity) plan = NULL;
	g_autoptr(GError) error = NULL;
	gint64 budget_id = 0;
	(void)data;
	result = venture_budget_service_envelopes(venture_budget_service_get(f->db), f->org, "2027-03", &error);
	g_assert_null(result);
	g_assert_nonnull(error);
	g_clear_error(&error);
	g_object_get(line, "budget-id", &budget_id, NULL);
	plan = venture_database_get(f->db, VENTURE_TYPE_BUDGET, budget_id, &error);
	g_assert_no_error(error);
	g_object_set(plan, "status", "draft", NULL);
	save(f, plan);
	result = venture_budget_service_envelopes(venture_budget_service_get(f->db), f->org, "2027-03", &error);
	g_assert_no_error(error);
	g_assert_cmpuint(venture_report_result_get_row_count(result), ==, 0);
}

static void
test_envelope_organization(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureBudgetLine) home = make_envelope(f, "6900", "2027-01", 10000, TRUE);
	g_autoptr(VentureBudgetLine) other_line = NULL;
	g_autoptr(VentureOrganization) other = venture_organization_new();
	g_autoptr(VentureAccount) expense = venture_account_new();
	g_autoptr(VentureReportResult) result = NULL;
	g_autoptr(GError) error = NULL;
	gint64 original = f->org;
	(void)data;
	g_object_set(other, "name", "Cedar household", "slug", "cedar-household", "active", TRUE, NULL);
	save(f, VENTURE_ENTITY(other));
	f->org = venture_entity_get_id(VENTURE_ENTITY(other));
	g_object_set(expense, "organization-id", f->org, "code", "6900", "name", "Cedar spending",
		"kind", VENTURE_ACCOUNT_KIND_EXPENSE, NULL);
	save(f, VENTURE_ENTITY(expense));
	other_line = make_envelope(f, "6900", "2027-01", 90000, TRUE);
	f->org = original;
	result = venture_budget_service_envelopes(venture_budget_service_get(f->db), f->org, "2027-01", &error);
	g_assert_no_error(error);
	g_assert_cmpuint(venture_report_result_get_row_count(result), ==, 1);
	g_assert_cmpint(cell(result, "6900", "left"), ==, 10000);
	/* Generic writers cannot attach the household envelope to another entity's account. */
	g_object_set(home, "account-id", venture_entity_get_id(VENTURE_ENTITY(expense)), NULL);
	refused(f, home);
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/budgets/records", test_records);
	g_test_add("/budgets/envelopes", Fixture, NULL, setup, test_envelopes, teardown);
	g_test_add("/budgets/envelope-organization", Fixture, NULL, setup, test_envelope_organization, teardown);
	g_test_add("/budgets/envelope-rollover", Fixture, NULL, setup, test_envelope_rollover, teardown);
	g_test_add("/budgets/envelope-warning", Fixture, NULL, setup, test_envelope_warning, teardown);
	g_test_add("/budgets/envelope-validation", Fixture, NULL, setup, test_envelope_validation, teardown);
	g_test_add("/budgets/envelope-inactive-overflow", Fixture, NULL, setup, test_envelope_inactive_overflow, teardown);
	g_test_add("/budgets/vs-actual", Fixture, NULL, setup, test_vs_actual, teardown);
	g_test_add("/budgets/vs-actual-exponent", Fixture, NULL, setup, test_vs_actual_exponent, teardown);
	g_test_add("/budgets/cash-forecast", Fixture, NULL, setup, test_cash_forecast, teardown);
	g_test_add("/budgets/module-off", Fixture, NULL, setup, test_module_off, teardown);
	g_test_add("/budgets/dimension-actuals", Fixture, NULL, setup, test_dimension_actuals, teardown);
	g_test_add("/budgets/actuals-once", Fixture, NULL, setup, test_actuals_once, teardown);
	g_test_add("/budgets/plan-dimension", Fixture, NULL, setup, test_plan_dimension, teardown);
	g_test_add("/budgets/invalid-period", Fixture, NULL, setup, test_invalid_period, teardown);
	return g_test_run();
}
