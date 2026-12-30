/*
 * test-report-packs.c - Saved reports, journal dimensions and scheduled packs.
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <venture.h>
#include <string.h>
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
	g_assert_true(venture_test_database_make_ready(f->db, &error));
	g_assert_no_error(error);
	f->context = venture_context_new(f->config, f->db);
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
test_save_and_run(Fixture *f, gconstpointer data)
{
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autoptr(JsonObject) options = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) saved = NULL;
	g_autoptr(VentureReportResult) result = NULL;
	g_autoptr(VentureEntity) pack = NULL;
	g_autoptr(GPtrArray) results = NULL;
	(void)data;
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "organization_id");
	json_builder_add_int_value(builder, f->org);
	json_builder_set_member_name(builder, "currency");
	json_builder_add_string_value(builder, "USD");
	json_builder_end_object(builder);
	options = json_object_ref(json_node_get_object(json_builder_get_root(builder)));
	saved = venture_report_pack_service_save(venture_report_pack_service_get(f->db),
		f->org, "August cash flow", "cash_flow", "2026-08", options, "dept-ops", NULL, &error);
	g_assert_no_error(error);
	result = venture_report_pack_service_run(venture_report_pack_service_get(f->db),
		f->context, VENTURE_SAVED_REPORT(saved), &error);
	g_assert_no_error(error);
	g_assert_nonnull(result);
	pack = venture_report_pack_service_schedule(venture_report_pack_service_get(f->db),
		f->org, "Month-end pack", "0 8 1 * *",
		venture_entity_get_id(saved), NULL, &error);
	g_assert_no_error(error);
	results = venture_report_pack_service_run_pack(venture_report_pack_service_get(f->db),
		f->context, VENTURE_REPORT_PACK(pack), &error);
	g_assert_no_error(error);
	g_assert_cmpuint(results->len, ==, 1);
}

static void
test_journal_dimension(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureJournal) journal = venture_journal_new();
	g_autoptr(GPtrArray) lines = g_ptr_array_new_with_free_func(g_object_unref);
	g_autoptr(VentureJournalLine) debit = venture_journal_line_new();
	g_autoptr(VentureJournalLine) credit = venture_journal_line_new();
	g_autoptr(GError) error = NULL;
	g_autoptr(GDateTime) when = g_date_time_new_from_iso8601("2026-08-10T00:00:00Z", NULL);
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_ACCOUNT);
	g_autoptr(VentureEntity) cash = NULL;
	g_autoptr(VentureEntity) sales = NULL;
	g_autofree gchar *dimension = NULL;
	g_autoptr(VentureJournal) posted = NULL;
	(void)data;
	venture_query_add_filter_string(query, "code", VENTURE_FILTER_OP_EQ, "1000", NULL);
	cash = venture_database_find_one(f->db, query, NULL);
	g_object_unref(query);
	query = venture_query_new(VENTURE_TYPE_ACCOUNT);
	venture_query_add_filter_string(query, "code", VENTURE_FILTER_OP_EQ, "4000", NULL);
	sales = venture_database_find_one(f->db, query, NULL);
	g_object_set(journal, "source-type", "organization", "source-id", f->org,
		"occurred-at", when, "currency", "USD", "organization-id", f->org, NULL);
	g_object_set(debit, "account-id", venture_entity_get_id(cash), "side", VENTURE_LEDGER_SIDE_DEBIT,
		"organization-id", f->org, "dimension", "dept-ops", NULL);
	g_assert_true(venture_entity_set_field_from_string(VENTURE_ENTITY(debit), "amount", "10 USD", NULL));
	g_object_set(credit, "account-id", venture_entity_get_id(sales), "side", VENTURE_LEDGER_SIDE_CREDIT,
		"organization-id", f->org, "dimension", "dept-ops", NULL);
	g_assert_true(venture_entity_set_field_from_string(VENTURE_ENTITY(credit), "amount", "10 USD", NULL));
	g_ptr_array_add(lines, g_steal_pointer(&debit));
	g_ptr_array_add(lines, g_steal_pointer(&credit));
	posted = venture_posting_service_post(venture_database_get_posting_service(f->db),
		journal, lines, NULL, NULL, &error);
	g_assert_no_error(error);
	{
		g_autoptr(VentureQuery) q = venture_query_new(VENTURE_TYPE_JOURNAL_LINE);
		g_autoptr(GPtrArray) rows = NULL;
		venture_query_add_filter_int(q, "journal-id", VENTURE_FILTER_OP_EQ, venture_entity_get_id(VENTURE_ENTITY(posted)), NULL);
		rows = venture_database_find(f->db, q, NULL);
		g_object_get(g_ptr_array_index(rows, 0), "dimension", &dimension, NULL);
		g_assert_cmpstr(dimension, ==, "dept-ops");
	}
}

static gint64
account_id(Fixture *f, const gchar *code)
{
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_ACCOUNT);
	g_autoptr(VentureEntity) row = NULL;
	venture_query_add_filter_string(query, "code", VENTURE_FILTER_OP_EQ, code, NULL);
	row = venture_database_find_one(f->db, query, NULL);
	return venture_entity_get_id(row);
}

static void
post_dimension(Fixture *f, const gchar *when, const gchar *dimension, gint64 amount)
{
	g_autoptr(VentureJournal) journal = venture_journal_new();
	g_autoptr(GPtrArray) lines = g_ptr_array_new_with_free_func(g_object_unref);
	g_autoptr(VentureJournalLine) debit = venture_journal_line_new();
	g_autoptr(VentureJournalLine) credit = venture_journal_line_new();
	g_autoptr(GDateTime) date = g_date_time_new_from_iso8601(when, NULL);
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureMoney) money = venture_money_new_for_currency(amount, "USD");
	g_object_set(journal, "source-type", "organization", "source-id", f->org,
		"occurred-at", date, "currency", "USD", "organization-id", f->org, NULL);
	g_object_set(debit, "account-id", account_id(f, "1000"), "side", VENTURE_LEDGER_SIDE_DEBIT,
		"organization-id", f->org, "amount", money, "dimension", dimension, NULL);
	g_object_set(credit, "account-id", account_id(f, "4000"), "side", VENTURE_LEDGER_SIDE_CREDIT,
		"organization-id", f->org, "amount", money, "dimension", dimension, NULL);
	g_ptr_array_add(lines, g_object_ref(debit));
	g_ptr_array_add(lines, g_object_ref(credit));
	g_assert_nonnull(venture_posting_service_post(venture_database_get_posting_service(f->db),
		journal, lines, NULL, NULL, &error));
	g_assert_no_error(error);
}

static gint64
closing_for(VentureReportResult *r, const gchar *code)
{
	guint i;
	for (i = 0; i < venture_report_result_get_row_count(r); i++)
	{
		const gchar *key = g_value_get_string(venture_report_result_get_cell(r, i, "key"));
		if (g_strcmp0(key, code) == 0)
		{
			const VentureMoney *money = g_value_get_boxed(venture_report_result_get_cell(r, i, "closing"));
			return money->amount;
		}
	}
	return 0;
}

static void
test_dimension_and_org_scope(Fixture *f, gconstpointer data)
{
	g_autoptr(JsonObject) options = json_object_new();
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) saved = NULL;
	g_autoptr(VentureReportResult) result = NULL;
	g_autoptr(VentureOrganization) other = venture_organization_new();
	gint64 other_id;
	(void)data;
	post_dimension(f, "2026-08-10T00:00:00Z", "dept-ops", 10000);
	post_dimension(f, "2026-08-11T00:00:00Z", "dept-sales", 4000);
	g_object_set(other, "name", "Other co", "legal-name", "Other co", "default-currency", "USD", NULL);
	g_assert_true(venture_database_save(f->db, VENTURE_ENTITY(other), NULL, &error));
	other_id = venture_entity_get_id(VENTURE_ENTITY(other));
	saved = venture_report_pack_service_save(venture_report_pack_service_get(f->db),
		f->org, "Ops cash", "account_balances", "2026-08", options, "dept-ops", NULL, &error);
	g_assert_no_error(error);
	result = venture_report_pack_service_run(venture_report_pack_service_get(f->db),
		f->context, VENTURE_SAVED_REPORT(saved), &error);
	g_assert_no_error(error);
	g_assert_cmpint(closing_for(result, "1000"), ==, 10000);
	g_clear_object(&result);
	g_clear_object(&saved);
	json_object_set_int_member(options, "organization_id", other_id);
	saved = venture_report_pack_service_save(venture_report_pack_service_get(f->db),
		other_id, "Empty other", "account_balances", "2026-08", options, NULL, NULL, &error);
	g_assert_no_error(error);
	result = venture_report_pack_service_run(venture_report_pack_service_get(f->db),
		f->context, VENTURE_SAVED_REPORT(saved), &error);
	g_assert_no_error(error);
	g_assert_cmpint(closing_for(result, "1000"), ==, 0);
}

static void
test_scheduled_dispatch(Fixture *f, gconstpointer data)
{
	g_autoptr(JsonObject) options = json_object_new();
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) saved = NULL;
	g_autoptr(VentureEntity) pack = NULL;
	g_autoptr(GDateTime) as_of = g_date_time_new_from_iso8601("2026-08-02T12:00:00Z", NULL);
	gint ran;
	g_autoptr(GDateTime) early = g_date_time_new_from_iso8601("2026-08-02T07:00:00Z", NULL);
	g_autofree gchar *output = NULL;
	(void)data;
	post_dimension(f, "2026-08-01T00:00:00Z", "dept-ops", 2500);
	saved = venture_report_pack_service_save(venture_report_pack_service_get(f->db),
		f->org, "Month pack report", "account_balances", "2026-08", options, "dept-ops", NULL, &error);
	g_assert_no_error(error);
	pack = venture_report_pack_service_schedule(venture_report_pack_service_get(f->db),
		f->org, "Daily pack", "0 8 * * *",
		venture_entity_get_id(saved), NULL, &error);
	g_assert_no_error(error);
	ran = venture_report_pack_service_run_due(venture_report_pack_service_get(f->db),
		f->context, f->org, early, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpint(ran, ==, 0);
	ran = venture_report_pack_service_run_due(venture_report_pack_service_get(f->db),
		f->context, f->org, as_of, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpint(ran, ==, 1);
	{
		g_autoptr(VentureEntity) stored = venture_database_get(f->db, VENTURE_TYPE_REPORT_PACK,
			venture_entity_get_id(pack), &error);
		g_assert_no_error(error);
		g_object_get(stored, "last-output", &output, NULL);
		g_assert_nonnull(output);
		g_assert_nonnull(strstr(output, "2500"));
	}

	ran = venture_report_pack_service_run_due(venture_report_pack_service_get(f->db),
		f->context, f->org, as_of, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpint(ran, ==, 0);
}

static void
test_schedule_calendar(Fixture *f, gconstpointer data)
{
	static const struct { const gchar *schedule; const gchar *when; gint count; } cases[] = {
		{ "0 8 1 * *", "2026-09-02T12:00:00Z", 0 },
		{ "0 8 * * 1", "2026-08-02T12:00:00Z", 0 },
		{ "0 8 * * 1", "2026-08-03T08:00:00Z", 1 },
		{ "0 8 1 9 *", "2026-08-01T09:00:00Z", 0 },
		{ "0 8 * * *", "2026-08-03T09:00:00+02:00", 0 },
		{ "0 8 * * *", "2026-08-03T10:00:00+02:00", 1 }
	};
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) saved = NULL;
	g_autoptr(VentureEntity) pack = NULL;
	g_autoptr(VentureEntity) invalid = NULL;
	gint64 id;
	guint i;
	(void)data;
	saved = venture_report_pack_service_save(venture_report_pack_service_get(f->db),
		f->org, "Calendar report", "account_balances", "2026-08", NULL, NULL, NULL, &error);
	g_assert_no_error(error);
	pack = venture_report_pack_service_schedule(venture_report_pack_service_get(f->db),
		f->org, "Calendar", "daily", venture_entity_get_id(saved), NULL, &error);
	g_assert_no_error(error);
	id = venture_entity_get_id(pack);
	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autoptr(GDateTime) when = g_date_time_new_from_iso8601(cases[i].when, NULL);
		g_clear_object(&pack);
		pack = venture_database_get(f->db, VENTURE_TYPE_REPORT_PACK, id, &error);
		g_assert_no_error(error);
		g_object_set(pack, "schedule", cases[i].schedule, "last-run-at", NULL, NULL);
		g_assert_true(venture_database_save(f->db, pack, NULL, &error));
		g_assert_cmpint(venture_report_pack_service_run_due(venture_report_pack_service_get(f->db),
			f->context, f->org, when, NULL, &error), ==, cases[i].count);
		g_assert_no_error(error);
	}
	invalid = venture_report_pack_service_schedule(venture_report_pack_service_get(f->db),
		f->org, "Invalid", "0 99 * * *", venture_entity_get_id(saved), NULL, &error);
	g_assert_null(invalid);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
}

/* A pack must not copy another organization's report into its stored output. */
static void
test_pack_organization(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) saved = NULL;
	g_autoptr(VentureReportPack) pack = venture_report_pack_new();
	g_autoptr(GPtrArray) results = NULL;
	g_autofree gchar *ids = NULL;
	(void)data;
	saved = venture_report_pack_service_save(venture_report_pack_service_get(f->db),
		f->org, "Private report", "account_balances", "2026-08", NULL, NULL, NULL, &error);
	g_assert_no_error(error);
	ids = g_strdup_printf("%" G_GINT64_FORMAT, venture_entity_get_id(saved));
	g_object_set(pack, "saved-report-ids", ids, "organization-id", f->org + 1, NULL);
	results = venture_report_pack_service_run_pack(venture_report_pack_service_get(f->db),
		f->context, pack, &error);
	g_assert_null(results);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_test_add("/report-packs/save-run", Fixture, NULL, setup, test_save_and_run, teardown);
	g_test_add("/report-packs/journal-dimension", Fixture, NULL, setup, test_journal_dimension, teardown);
	g_test_add("/report-packs/dimension-org", Fixture, NULL, setup, test_dimension_and_org_scope, teardown);
	g_test_add("/report-packs/scheduled-dispatch", Fixture, NULL, setup, test_scheduled_dispatch, teardown);
	g_test_add("/report-packs/calendar", Fixture, NULL, setup, test_schedule_calendar, teardown);
	g_test_add("/report-packs/pack-organization", Fixture, NULL, setup, test_pack_organization, teardown);
	return g_test_run();
}
