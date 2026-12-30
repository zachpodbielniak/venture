/*
 * test-receivables.c - Settlement is the same transaction at every door.
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <venture.h>

#include <string.h>
#include <unistd.h>
#include <libsoup/soup.h>

#include "venture-test-util.h"
#include "venture-test-accounting.h"
#include "venture-test-ready-database.h"

typedef struct
{
	VentureDatabase *database;
	VentureConfig *config;
	VentureContext *context;
	gint64 organization_id;
	gint64 customer_id;
} Fixture;

static void
save(Fixture *f, VentureEntity *record)
{
	g_autoptr(GError) error = NULL;
	gboolean ok;

	ok = venture_database_save(f->database, record, NULL, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
}

static void
set_up(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureCompany) customer = NULL;

	f->config = venture_config_new();
	f->database = venture_test_accounting_database(&error);
	g_assert_no_error(error);
	g_assert_true(venture_test_database_make_ready(f->database, &error));
	g_assert_no_error(error);
	f->context = venture_context_new(f->config, f->database);
	f->organization_id = venture_context_get_default_organization_id(f->context);
	customer = venture_company_new();
	g_object_set(customer, "name", "Customer", NULL);
	venture_entity_set_organization_id(VENTURE_ENTITY(customer), f->organization_id);
	save(f, VENTURE_ENTITY(customer));
	f->customer_id = venture_entity_get_id(VENTURE_ENTITY(customer));
}

static void
tear_down(Fixture *f, gconstpointer data)
{
	g_clear_object(&f->context);
	venture_test_accounting_database_cleanup(f->database);
	g_clear_object(&f->database);
	g_clear_object(&f->config);
}

static GType
record_type(const gchar *name)
{
	GType type;

	type = venture_entity_registry_lookup(venture_entity_registry_get_default(), name);
	g_assert_cmpuint(type, !=, G_TYPE_INVALID);
	return type;
}

static VentureEntity *
record_new(Fixture *f, const gchar *name)
{
	VentureEntity *record;

	record = g_object_new(record_type(name), NULL);
	venture_entity_set_organization_id(record, f->organization_id);
	return record;
}

static GPtrArray *
rows(Fixture *f, const gchar *name)
{
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GError) error = NULL;
	GPtrArray *found;

	query = venture_query_new(record_type(name));
	venture_query_set_limit(query, 0);
	venture_query_set_include_deleted(query, TRUE);
	g_assert_true(venture_query_add_order(query, "id", VENTURE_SORT_ASCENDING, &error));
	found = venture_database_find(f->database, query, &error);
	g_assert_no_error(error);
	g_assert_nonnull(found);
	return found;
}

static void
money_field(VentureEntity *record, const gchar *field, const gchar *amount)
{
	g_autoptr(GError) error = NULL;

	g_assert_true(venture_entity_set_field_from_string(record, field, amount, &error));
	g_assert_no_error(error);
}

static gint64
amount_field(VentureEntity *record, const gchar *field)
{
	g_autoptr(VentureMoney) amount = NULL;

	g_object_get(record, field, &amount, NULL);
	g_assert_nonnull(amount);
	return venture_money_get_amount(amount);
}

static VentureEntity *
invoice_new_due(Fixture *f, const gchar *number, const gchar *issued,
	const gchar *due, const gchar *amount)
{
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(VentureEntity) line = NULL;

	invoice = record_new(f, "invoice");
	g_object_set(invoice, "number", number, "company-id", f->customer_id, NULL);
	money_field(invoice, "issued-at", issued);
	money_field(invoice, "due-at", due);
	save(f, invoice);
	line = record_new(f, "invoice_line");
	g_object_set(line, "invoice-id", venture_entity_get_id(invoice),
		"description", "Work", "quantity", 1.0, NULL);
	money_field(line, "unit-price", amount);
	save(f, line);
	g_object_set(invoice, "status", VENTURE_INVOICE_STATUS_SENT, NULL);
	save(f, invoice);
	return g_steal_pointer(&invoice);
}

static VentureEntity *
invoice_new(Fixture *f, const gchar *number, const gchar *issued, const gchar *amount)
{
	return invoice_new_due(f, number, issued, issued, amount);
}

static VentureEntity *
payment_new(Fixture *f, gint64 invoice_id, const gchar *amount, const gchar *date)
{
	VentureEntity *payment;

	payment = record_new(f, "payment");
	g_object_set(payment, "customer-id", f->customer_id,
		"invoice-id", invoice_id, "method", "manual", NULL);
	money_field(payment, "amount", amount);
	money_field(payment, "date", date);
	return payment;
}

static void
assert_status(Fixture *f, VentureEntity *invoice, const gchar *expected)
{
	g_autoptr(VentureEntity) stored = NULL;
	gint status;

	stored = venture_database_get(f->database, VENTURE_TYPE_INVOICE,
		venture_entity_get_id(invoice), NULL);
	g_assert_nonnull(stored);
	g_object_get(stored, "status", &status, NULL);
	g_assert_cmpstr(venture_enum_to_nick(VENTURE_TYPE_INVOICE_STATUS, status), ==, expected);
}

/* Include the audit trail: rolling back just the business rows is not atomic. */
static gchar *
fingerprint(Fixture *f)
{
	g_autoptr(GChecksum) checksum = NULL;
	g_auto(GStrv) names = NULL;
	guint i;

	checksum = g_checksum_new(G_CHECKSUM_SHA256);
	names = venture_entity_registry_list_names(venture_entity_registry_get_default());
	for (i = 0; names[i] != NULL; i++)
	{
		g_autoptr(GPtrArray) all = NULL;
		guint j;

		all = rows(f, names[i]);
		for (j = 0; j < all->len; j++)
		{
			g_autoptr(JsonNode) node = NULL;
			g_autofree gchar *json = NULL;

			node = venture_serializable_to_json(VENTURE_SERIALIZABLE(
				g_ptr_array_index(all, j)), TRUE);
			json = venture_json_to_string(node, FALSE);
			g_checksum_update(checksum, (const guchar *)json, strlen(json));
		}
	}
	return g_strdup(g_checksum_get_string(checksum));
}

static void
test_records(Fixture *f, gconstpointer data)
{
	static const gchar *const names[] = {
		"payment", "payment_allocation", "customer_credit", "refund", NULL
	};
	guint i;

	for (i = 0; names[i] != NULL; i++)
	{
		g_autoptr(VentureEntity) record = NULL;
		GParamSpec *spec;

		record = record_new(f, names[i]);
		spec = g_object_class_find_property(G_OBJECT_GET_CLASS(record), "amount");
		g_assert_nonnull(spec);
		g_assert_cmpuint(G_PARAM_SPEC_VALUE_TYPE(spec), ==, VENTURE_TYPE_MONEY);
	}
}

static void
test_direct_paid_refused(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(GError) error = NULL;

	invoice = invoice_new(f, "DIRECT", "2026-07-01", "100 USD");
	g_object_set(invoice, "status", VENTURE_INVOICE_STATUS_PAID, NULL);
	g_assert_false(venture_database_save(f->database, invoice, NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
	g_assert_nonnull(strstr(error->message, "VentureSettlementService"));
	assert_status(f, invoice, "sent");
}

static void
test_partial_full(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(VentureEntity) first = NULL;
	g_autoptr(VentureEntity) second = NULL;
	g_autoptr(GPtrArray) allocations = NULL;
	g_autoptr(GPtrArray) sales = NULL;

	invoice = invoice_new(f, "PART", "2026-07-01", "100 USD");
	first = payment_new(f, venture_entity_get_id(invoice), "40 USD", "2026-07-10");
	save(f, first);
	assert_status(f, invoice, "partially_paid");
	second = payment_new(f, venture_entity_get_id(invoice), "60 USD", "2026-08-10");
	save(f, second);
	assert_status(f, invoice, "paid");
	allocations = rows(f, "payment_allocation");
	g_assert_cmpuint(allocations->len, ==, 2);
	g_assert_cmpint(amount_field(g_ptr_array_index(allocations, 0), "amount"), ==, 4000);
	g_assert_cmpint(amount_field(g_ptr_array_index(allocations, 1), "amount"), ==, 6000);
	sales = rows(f, "sale");
	g_assert_cmpuint(sales->len, ==, 2);
}

static gboolean
reject_write(VentureDatabase *db, VentureEntity *record, VentureEntity *previous,
	gpointer data, GError **error)
{
	g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_DATABASE, "Injected after payment write");
	return FALSE;
}

static void
test_atomic_failure(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(VentureEntity) payment = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *before = NULL;
	g_autofree gchar *after = NULL;

	invoice = invoice_new(f, "ATOMIC", "2026-07-01", "100 USD");
	payment = payment_new(f, venture_entity_get_id(invoice), "100 USD", "2026-08-01");
	before = fingerprint(f);
	venture_database_add_save_validator(f->database, record_type("customer_credit"),
		reject_write, NULL, NULL);
	g_assert_false(venture_database_save(f->database, payment, NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_DATABASE);
	after = fingerprint(f);
	g_assert_cmpstr(before, ==, after);
	g_assert_false(venture_entity_is_persisted(payment));
	assert_status(f, invoice, "sent");
}

static VentureReportResult *
aging(Fixture *f, const gchar *period_text)
{
	g_autoptr(VentureDateRange) period = NULL;
	g_autoptr(GTimeZone) timezone = NULL;
	g_autoptr(GError) error = NULL;
	VentureReport *report;
	VentureReportResult *result;

	/* Bare event dates are UTC; keep the report cutoff in that timezone
	 * instead of inheriting the machine running the test. */
	timezone = g_time_zone_new_utc();
	period = venture_date_range_parse(period_text, timezone, 1, &error);
	g_assert_no_error(error);
	report = venture_report_registry_lookup(venture_context_get_report_registry(f->context), "receivables");
	g_assert_nonnull(report);
	result = venture_report_generate(report, f->context, period, NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(result);
	return result;
}

static gint64
metric_amount(VentureReportResult *result, const gchar *name)
{
	GPtrArray *metrics;
	guint i;

	metrics = venture_report_result_get_metrics(result);
	for (i = 0; i < metrics->len; i++)
	{
		VentureMetric *metric;

		metric = g_ptr_array_index(metrics, i);
		if (g_strcmp0(venture_metric_get_key(metric), name) == 0)
			return venture_money_get_amount(venture_metric_get_money(metric));
	}
	g_assert_not_reached();
}

static void
test_issue_cutoff(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(VentureReportResult) result = NULL;

	invoice = invoice_new(f, "LATER", "2026-08-15", "100 USD");
	result = aging(f, "2026-07");
	g_assert_cmpint(metric_amount(result, "outstanding"), ==, 0);
}

/* July's exclusive endpoint is August 1. The age is measured on July
 * 31, when a July 1 due date is thirty days old, not thirty-one. */
static void
test_aging_month_end(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(VentureReportResult) result = NULL;
	const GValue *cell;

	invoice = invoice_new(f, "MONTH-END", "2026-07-01", "100 USD");
	result = aging(f, "2026-07");
	cell = venture_report_result_get_cell(result, 1, "amount");
	g_assert_nonnull(cell);
	g_assert_cmpint(venture_money_get_amount(g_value_get_boxed(cell)), ==, 10000);
	cell = venture_report_result_get_cell(result, 2, "amount");
	g_assert_cmpint(venture_money_get_amount(g_value_get_boxed(cell)), ==, 0);
}

static void
test_historical_payment(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(VentureEntity) payment = NULL;
	g_autoptr(VentureReportResult) result = NULL;

	invoice = invoice_new(f, "HISTORY", "2026-07-01", "100 USD");
	payment = payment_new(f, venture_entity_get_id(invoice), "100 USD", "2026-08-15");
	save(f, payment);
	assert_status(f, invoice, "paid");
	result = aging(f, "2026-07");
	g_assert_cmpint(metric_amount(result, "outstanding"), ==, 10000);
}

static VentureEntity *
allocation_new(Fixture *f, gint64 payment_id, gint64 credit_id,
	gint64 invoice_id, const gchar *amount, const gchar *date)
{
	VentureEntity *allocation;

	allocation = record_new(f, "payment_allocation");
	g_object_set(allocation, "payment-id", payment_id, "credit-id", credit_id,
		"invoice-id", invoice_id, NULL);
	money_field(allocation, "amount", amount);
	money_field(allocation, "date", date);
	return allocation;
}

static void
test_deposit_allocations_refund(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) first = NULL;
	g_autoptr(VentureEntity) second = NULL;
	g_autoptr(VentureEntity) payment = NULL;
	g_autoptr(VentureEntity) allocation = NULL;
	g_autoptr(VentureEntity) refund = NULL;
	g_autoptr(GPtrArray) credits = NULL;
	gint64 credit_id;

	first = invoice_new(f, "ONE", "2026-07-01", "50 USD");
	second = invoice_new(f, "TWO", "2026-07-01", "40 USD");
	payment = payment_new(f, 0, "100 USD", "2026-07-10");
	save(f, payment);
	credits = rows(f, "customer_credit");
	g_assert_cmpuint(credits->len, ==, 1);
	credit_id = venture_entity_get_id(g_ptr_array_index(credits, 0));
	g_assert_cmpint(amount_field(g_ptr_array_index(credits, 0), "remaining"), ==, 10000);
	allocation = allocation_new(f, venture_entity_get_id(payment), 0,
		venture_entity_get_id(first), "50 USD", "2026-07-12");
	save(f, allocation);
	g_clear_object(&allocation);
	allocation = allocation_new(f, 0, credit_id, venture_entity_get_id(second),
		"40 USD", "2026-07-13");
	save(f, allocation);
	assert_status(f, first, "paid");
	assert_status(f, second, "paid");
	g_clear_pointer(&credits, g_ptr_array_unref);
	credits = rows(f, "customer_credit");
	g_assert_cmpint(amount_field(g_ptr_array_index(credits, 0), "remaining"), ==, 1000);
	refund = record_new(f, "refund");
	g_object_set(refund, "customer-id", f->customer_id,
		"allocation-id", venture_entity_get_id(allocation), NULL);
	money_field(refund, "date", "2026-08-05");
	money_field(refund, "amount", "10 USD");
	save(f, refund);
	assert_status(f, second, "partially_paid");
	g_clear_object(&refund);
	refund = record_new(f, "refund");
	g_object_set(refund, "customer-id", f->customer_id, "credit-id", credit_id, NULL);
	money_field(refund, "date", "2026-08-06");
	money_field(refund, "amount", "10 USD");
	save(f, refund);
	g_clear_pointer(&credits, g_ptr_array_unref);
	credits = rows(f, "customer_credit");
	g_assert_cmpint(amount_field(g_ptr_array_index(credits, 0), "remaining"), ==, 0);
	venture_test_accounting_roundtrip(f->database, f->organization_id);

}

static void
test_credit_note(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(VentureEntity) credit = NULL;
	g_autoptr(VentureEntity) allocation = NULL;
	g_autoptr(GPtrArray) credits = NULL;

	invoice = invoice_new(f, "CREDIT", "2026-07-01", "100 USD");
	credit = record_new(f, "customer_credit");
	g_object_set(credit, "customer-id", f->customer_id, "kind", "credit_note", NULL);
	money_field(credit, "amount", "100 USD");
	money_field(credit, "date", "2026-07-10");
	save(f, credit);
	allocation = allocation_new(f, 0, venture_entity_get_id(credit),
		venture_entity_get_id(invoice), "100 USD", "2026-07-11");
	save(f, allocation);
	assert_status(f, invoice, "paid");
	credits = rows(f, "customer_credit");
	g_assert_cmpint(amount_field(g_ptr_array_index(credits, 0), "remaining"), ==, 0);
}

static void
test_duplicate(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) payment = NULL;
	g_autoptr(VentureEntity) duplicate = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *before = NULL;
	g_autofree gchar *after = NULL;

	payment = payment_new(f, 0, "10 USD", "2026-07-01");
	g_object_set(payment, "external-id", "bank/42", NULL);
	save(f, payment);
	duplicate = payment_new(f, 0, "10 USD", "2026-07-01");
	g_object_set(duplicate, "external-id", "bank/42", NULL);
	before = fingerprint(f);
	g_assert_false(venture_database_save(f->database, duplicate, NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_ALREADY_EXISTS);
	after = fingerprint(f);
	g_assert_cmpstr(before, ==, after);
}

static void
test_invalid_amount(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(VentureEntity) payment = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *before = NULL;
	g_autofree gchar *after = NULL;

	invoice = invoice_new(f, "INVALID", "2026-07-01", "100 USD");
	payment = payment_new(f, venture_entity_get_id(invoice), data, "2026-07-10");
	before = fingerprint(f);
	g_assert_false(venture_database_save(f->database, payment, NULL, &error));
	g_assert_nonnull(error);
	after = fingerprint(f);
	g_assert_cmpstr(before, ==, after);
}

static void
test_ledger_batches(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(VentureEntity) payment = NULL;
	g_autoptr(VentureEntity) credit = NULL;
	g_autoptr(VentureEntity) allocation = NULL;
	g_autoptr(VentureEntity) refund = NULL;
	g_autoptr(GPtrArray) allocations = NULL;
	g_autoptr(GPtrArray) entries = NULL;
	g_autoptr(GHashTable) balances = NULL;
	GHashTableIter iter;
	gpointer balance;
	guint i;

	invoice = invoice_new(f, "LEDGER", "2026-07-01", "100 USD");
	payment = payment_new(f, venture_entity_get_id(invoice), "100 USD", "2026-07-10");
	save(f, payment);
	allocations = rows(f, "payment_allocation");
	refund = record_new(f, "refund");
	g_object_set(refund, "customer-id", f->customer_id,
		"allocation-id", venture_entity_get_id(g_ptr_array_index(allocations, 0)), NULL);
	money_field(refund, "amount", "100 USD");
	money_field(refund, "date", "2026-08-10");
	save(f, refund);
	credit = record_new(f, "customer_credit");
	g_object_set(credit, "customer-id", f->customer_id, "kind", "credit_note", NULL);
	money_field(credit, "amount", "100 USD");
	money_field(credit, "date", "2026-08-11");
	save(f, credit);
	allocation = allocation_new(f, 0, venture_entity_get_id(credit),
		venture_entity_get_id(invoice), "100 USD", "2026-08-12");
	save(f, allocation);
	entries = rows(f, "ledger_entry");
	/* Issue, receipt, deposit credit, cash allocation, refund, credit
	 * note and credit allocation each produce their own balanced batch. */
	g_assert_cmpuint(entries->len, ==, 14);
	balances = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	for (i = 0; i < entries->len; i++)
	{
		VentureEntity *entry;
		g_autofree gchar *transaction = NULL;
		g_autofree gchar *source = NULL;
		gint64 *sum;
		gint side;

		entry = g_ptr_array_index(entries, i);
		g_object_get(entry, "transaction-id", &transaction, "source-type", &source, "side", &side, NULL);
		g_assert_nonnull(source);
		sum = g_hash_table_lookup(balances, transaction);
		if (sum == NULL)
		{
			sum = g_new0(gint64, 1);
			g_hash_table_insert(balances, g_strdup(transaction), sum);
		}
		*sum += (side == VENTURE_LEDGER_SIDE_DEBIT ? 1 : -1) * amount_field(entry, "amount");
	}
	g_assert_cmpuint(g_hash_table_size(balances), ==, 7);
	g_hash_table_iter_init(&iter, balances);
	while (g_hash_table_iter_next(&iter, NULL, &balance))
		g_assert_cmpint(*(gint64 *)balance, ==, 0);
}

static gboolean
veto_transition(GObject *machine, VentureEntity *invoice, const gchar *from,
	const gchar *to, gpointer data)
{
	return FALSE;
}

/* The refund edges belong to derivation, not to a writer trying to erase
 * a paid state while leaving the cash and allocations untouched. */
static void
test_direct_reopen_refused(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(VentureEntity) payment = NULL;
	g_autoptr(VentureEntity) stored = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GDateTime) date = NULL;
	g_autofree gchar *before = NULL;
	g_autofree gchar *after = NULL;

	invoice = invoice_new(f, "REOPEN", "2026-07-01", "100 USD");
	payment = payment_new(f, venture_entity_get_id(invoice), "100 USD", "2026-07-10");
	save(f, payment);
	stored = venture_database_get(f->database, VENTURE_TYPE_INVOICE,
		venture_entity_get_id(invoice), NULL);
	before = fingerprint(f);
	if (data != NULL)
	{
		date = venture_time_now();
		g_assert_false(venture_settlement_service_transition(
			venture_settlement_service_get(f->database), VENTURE_INVOICE(stored),
			"sent", date, NULL, &error));
	}
	else
	{
		g_object_set(stored, "status", VENTURE_INVOICE_STATUS_SENT, NULL);
		g_assert_false(venture_database_save(f->database, stored, NULL, &error));
	}
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
	after = fingerprint(f);
	g_assert_cmpstr(before, ==, after);
	assert_status(f, invoice, "paid");
}

/* Calling the public service must preserve the issued document just as
 * the generic save does; its mutable GObject is not a write permit. */
static void
test_transition_freezes_invoice(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GDateTime) date = NULL;
	g_autofree gchar *before = NULL;
	g_autofree gchar *after = NULL;

	invoice = invoice_new(f, "FROZEN", "2026-07-01", "100 USD");
	before = fingerprint(f);
	money_field(invoice, "due-at", "2026-07-20");
	date = venture_time_now();
	g_assert_false(venture_settlement_service_transition(
		venture_settlement_service_get(f->database), VENTURE_INVOICE(invoice),
		"void", date, NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
	after = fingerprint(f);
	g_assert_cmpstr(before, ==, after);
}

static void
test_transition_veto(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(VentureEntity) payment = NULL;
	g_autoptr(GObject) machine = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *before = NULL;
	g_autofree gchar *after = NULL;
	GObject *service;
	GSignalQuery signal;

	invoice = invoice_new(f, "VETO", "2026-07-01", "100 USD");
	service = g_object_get_data(G_OBJECT(f->database), "venture-settlement-service");
	g_assert_nonnull(service);
	g_object_get(service, "state-machine", &machine, NULL);
	g_assert_nonnull(machine);
	g_signal_query(g_signal_lookup("transition", G_OBJECT_TYPE(machine)), &signal);
	g_assert_true((signal.signal_flags & G_SIGNAL_RUN_LAST) != 0);
	g_signal_connect(machine, "transition", G_CALLBACK(veto_transition), NULL);
	payment = payment_new(f, venture_entity_get_id(invoice), "100 USD", "2026-07-10");
	before = fingerprint(f);
	g_assert_false(venture_database_save(f->database, payment, NULL, &error));
	g_assert_nonnull(error);
	after = fingerprint(f);
	g_assert_cmpstr(before, ==, after);
}

static void
test_batch(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) first = NULL;
	g_autoptr(VentureEntity) second = NULL;
	g_autoptr(VentureEntity) payment = NULL;
	g_autoptr(GPtrArray) allocations = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *before = NULL;
	g_autofree gchar *after = NULL;
	VentureSettlementService *service;
	gboolean ok;

	service = venture_settlement_service_get(f->database);
	first = invoice_new(f, "BATCH-1", "2026-07-01", "60 USD");
	second = invoice_new(f, "BATCH-2", "2026-07-01", "40 USD");
	payment = payment_new(f, 0, "100 USD", "2026-07-10");
	allocations = g_ptr_array_new_with_free_func(g_object_unref);
	g_ptr_array_add(allocations, allocation_new(f, 0, 0, venture_entity_get_id(first), "60 USD", "2026-07-10"));
	g_ptr_array_add(allocations, allocation_new(f, 0, 0, venture_entity_get_id(second), data != NULL ? "50 USD" : "40 USD", "2026-07-10"));
	before = fingerprint(f);
	ok = venture_settlement_service_apply_payment(service, VENTURE_PAYMENT(payment), allocations, NULL, &error);
	if (data != NULL)
	{
		g_assert_false(ok);
		g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
		after = fingerprint(f);
		g_assert_cmpstr(before, ==, after);
		g_assert_false(venture_entity_is_persisted(payment));
		g_assert_false(venture_entity_is_persisted(g_ptr_array_index(allocations, 0)));
		assert_status(f, first, "sent");
	}
	else
	{
		g_assert_no_error(error);
		g_assert_true(ok);
		assert_status(f, first, "paid");
		assert_status(f, second, "paid");
	}
}

static void
test_plugin_state(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(VentureEntity) payment = NULL;
	g_autoptr(GDateTime) date = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureMoney) balance = NULL;
	VentureSettlementService *service;
	VentureInvoiceStateMachine *machine;

	service = venture_settlement_service_get(f->database);
	machine = venture_settlement_service_get_state_machine(service);
	invoice = invoice_new(f, "PLUGIN", "2026-07-01", "100 USD");
	g_assert_true(venture_invoice_state_machine_add_state(machine, "held", VENTURE_INVOICE_STATUS_SENT, &error));
	g_assert_no_error(error);
	g_assert_true(venture_invoice_state_machine_add_transition(machine, "sent", "held", &error));
	g_assert_true(venture_invoice_state_machine_add_transition(machine, "held", "sent", &error));
	g_assert_true(venture_invoice_state_machine_add_transition(machine, "held", "paid", &error));
	date = g_date_time_new_from_iso8601("2026-07-02T00:00:00Z", NULL);
	g_assert_true(venture_settlement_service_transition(service, VENTURE_INVOICE(invoice), "held", date, NULL, &error));
	g_assert_true(venture_settlement_service_transition(service, VENTURE_INVOICE(invoice), "sent", date, NULL, &error));
	g_assert_true(venture_settlement_service_transition(service, VENTURE_INVOICE(invoice), "held", date, NULL, &error));
	g_assert_no_error(error);
	balance = venture_settlement_service_invoice_balance(service, venture_entity_get_id(invoice), NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpint(venture_money_get_amount(balance), ==, 10000);
	payment = payment_new(f, venture_entity_get_id(invoice), "100 USD", "2026-07-10");
	save(f, payment);
	assert_status(f, invoice, "paid");
	g_assert_false(venture_invoice_state_machine_add_state(machine, "held", VENTURE_INVOICE_STATUS_SENT, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_ALREADY_EXISTS);
}

/* A future refund must never fund an allocation in an earlier statement. */
static void
test_backdated_allocation(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(VentureEntity) payment = NULL;
	g_autoptr(VentureEntity) deposit = NULL;
	g_autoptr(VentureEntity) refund = NULL;
	g_autoptr(VentureEntity) allocation = NULL;
	g_autoptr(GPtrArray) allocations = NULL;
	g_autoptr(GError) error = NULL;

	invoice = invoice_new(f, "BACKDATE", "2026-07-01", "100 USD");
	payment = payment_new(f, venture_entity_get_id(invoice), "100 USD", "2026-07-20");
	save(f, payment);
	allocations = rows(f, "payment_allocation");
	refund = record_new(f, "refund");
	g_object_set(refund, "customer-id", f->customer_id,
		"allocation-id", venture_entity_get_id(g_ptr_array_index(allocations, 0)), NULL);
	money_field(refund, "date", "2026-08-20");
	money_field(refund, "amount", "50 USD");
	save(f, refund);
	deposit = payment_new(f, 0, "50 USD", "2026-07-01");
	save(f, deposit);
	allocation = allocation_new(f, venture_entity_get_id(deposit), 0,
		venture_entity_get_id(invoice), "50 USD", "2026-07-25");
	g_assert_false(venture_database_save(f->database, allocation, NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
}

/* Deletion writes all columns; an unsaved paid field must not hitch a ride. */
static void
test_delete_cannot_set_paid(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(GError) error = NULL;

	invoice = record_new(f, "invoice");
	g_object_set(invoice, "number", "DELETE-BYPASS", NULL);
	save(f, invoice);
	g_object_set(invoice, "status", VENTURE_INVOICE_STATUS_PAID, NULL);
	g_assert_false(venture_database_delete(f->database, invoice, NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
	assert_status(f, invoice, "draft");
}

static void
test_transition_cannot_edit_issued(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(GDateTime) date = NULL;
	g_autoptr(GError) error = NULL;

	invoice = invoice_new(f, "FROZEN", "2026-07-01", "100 USD");
	money_field(invoice, "issued-at", "2026-06-01");
	date = g_date_time_new_from_iso8601("2026-08-01T00:00:00Z", NULL);
	g_assert_false(venture_settlement_service_transition(venture_settlement_service_get(f->database),
		VENTURE_INVOICE(invoice), "void", date, NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
}

static void
test_statement(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(VentureEntity) payment = NULL;
	g_autoptr(VentureDateRange) period = NULL;
	g_autoptr(VentureMoney) balance = NULL;
	g_autoptr(VentureReportResult) result = NULL;
	g_autoptr(JsonObject) options = NULL;
	g_autoptr(GError) error = NULL;
	VentureReport *report;

	invoice = invoice_new(f, "STATEMENT", "2026-07-01", "100 USD");
	payment = payment_new(f, venture_entity_get_id(invoice), "120 USD", "2026-08-15");
	save(f, payment);
	period = venture_date_range_parse("2026-07", NULL, 1, &error);
	g_assert_no_error(error);
	balance = venture_settlement_service_customer_balance(venture_settlement_service_get(f->database),
		f->organization_id, f->customer_id, venture_date_range_get_end(period), "USD", &error);
	g_assert_no_error(error);
	g_assert_cmpint(venture_money_get_amount(balance), ==, 10000);
	g_clear_pointer(&balance, venture_money_free);
	balance = venture_settlement_service_customer_balance(venture_settlement_service_get(f->database),
		f->organization_id, f->customer_id, NULL, "USD", &error);
	g_assert_no_error(error);
	g_assert_cmpint(venture_money_get_amount(balance), ==, -2000);
	g_clear_pointer(&period, venture_date_range_free);
	period = venture_date_range_parse("2026-08", NULL, 1, &error);
	options = json_object_new();
	json_object_set_int_member(options, "customer_id", f->customer_id);
	report = venture_report_registry_lookup(venture_context_get_report_registry(f->context), "customer_statement");
	g_assert_nonnull(report);
	result = venture_report_generate(report, f->context, period, options, &error);
	g_assert_no_error(error);
	g_assert_nonnull(result);
	g_assert_cmpint(metric_amount(result, "opening"), ==, 10000);
	g_assert_cmpint(metric_amount(result, "balance"), ==, -2000);
	g_assert_cmpuint(venture_report_result_get_row_count(result), ==, 1);
}

static void
test_docs(Fixture *f, gconstpointer data)
{
	g_autofree gchar *index = NULL;
	g_autofree gchar *modules = NULL;
	g_autofree gchar *doc = NULL;

	g_assert_true(g_file_get_contents("docs/receivables.org", &doc, NULL, NULL));
	g_assert_true(g_file_get_contents("docs/index.org", &index, NULL, NULL));
	g_assert_true(g_file_get_contents("docs/modules.org", &modules, NULL, NULL));
	g_assert_nonnull(strstr(index, "file:receivables.org"));
	g_assert_nonnull(strstr(modules, "| =receivables="));
	g_assert_nonnull(strstr(doc, "venture_receivables_post_batch"));
}

typedef struct
{
	GType type;
	guint writes;
} WriteProbe;

static void
observe_write(VentureDatabase *database, VentureEntity *record, gboolean created, gpointer data)
{
	WriteProbe *probe;

	probe = data;
	if (G_OBJECT_TYPE(record) == probe->type)
		probe->writes++;
}

static void
test_operation_rollback(Fixture *f, gconstpointer data)
{
	const gchar *operation;
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(VentureEntity) payment = NULL;
	g_autoptr(VentureEntity) target = NULL;
	g_autoptr(GPtrArray) allocations = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *before = NULL;
	g_autofree gchar *after = NULL;
	WriteProbe probe;
	gulong handler;

	operation = data;
	invoice = invoice_new(f, "ROLLBACK", "2026-07-01", "100 USD");
	if (g_str_equal(operation, "credit"))
	{
		target = record_new(f, "customer_credit");
		g_object_set(target, "customer-id", f->customer_id, "kind", "credit_note", NULL);
		money_field(target, "amount", "40 USD");
		money_field(target, "date", "2026-07-10");
	}
	else if (g_str_equal(operation, "allocation"))
	{
		payment = payment_new(f, 0, "100 USD", "2026-07-10");
		save(f, payment);
		target = allocation_new(f, venture_entity_get_id(payment), 0, venture_entity_get_id(invoice), "40 USD", "2026-07-20");
	}
	else if (g_str_equal(operation, "refund"))
	{
		payment = payment_new(f, venture_entity_get_id(invoice), "100 USD", "2026-07-10");
		save(f, payment);
		allocations = rows(f, "payment_allocation");
		target = record_new(f, "refund");
		g_object_set(target, "customer-id", f->customer_id,
			"allocation-id", venture_entity_get_id(g_ptr_array_index(allocations, 0)), NULL);
		money_field(target, "amount", "40 USD");
		money_field(target, "date", "2026-07-20");
	}
	else
	{
		/* Voiding is also a lifecycle event with an atomic posting. */
		target = g_object_ref(invoice);
		g_object_set(target, "status", VENTURE_INVOICE_STATUS_VOID, NULL);
	}
	before = fingerprint(f);
	probe.type = VENTURE_IS_INVOICE(target) ? VENTURE_TYPE_INVOICE_EVENT : G_OBJECT_TYPE(target);
	probe.writes = 0;
	handler = g_signal_connect(f->database, "entity-saved", G_CALLBACK(observe_write), &probe);
	venture_database_add_save_validator(f->database, VENTURE_TYPE_LEDGER_ENTRY, reject_write, NULL, NULL);
	g_assert_false(venture_database_save(f->database, target, NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_DATABASE);
	g_assert_cmpuint(probe.writes, ==, 1);
	g_signal_handler_disconnect(f->database, handler);
	after = fingerprint(f);
	g_assert_cmpstr(before, ==, after);
	if (!VENTURE_IS_INVOICE(target))
		g_assert_false(venture_entity_is_persisted(target));
}

static void
test_refusals(Fixture *f, gconstpointer data)
{
	const gchar *kind;
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(VentureEntity) payment = NULL;
	g_autoptr(VentureEntity) target = NULL;
	g_autoptr(GPtrArray) credits = NULL;
	g_autoptr(GPtrArray) allocations = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *before = NULL;
	g_autofree gchar *after = NULL;

	kind = data;
	invoice = invoice_new(f, "REFUSAL", "2026-07-01", "100 USD");
	if (g_str_equal(kind, "over-allocation") || g_str_equal(kind, "two-sources") || g_str_equal(kind, "no-source"))
	{
		payment = payment_new(f, 0, "40 USD", "2026-07-10");
		save(f, payment);
		credits = rows(f, "customer_credit");
		target = allocation_new(f, g_str_equal(kind, "no-source") ? 0 : venture_entity_get_id(payment),
			g_str_equal(kind, "two-sources") ? venture_entity_get_id(g_ptr_array_index(credits, 0)) : 0,
			venture_entity_get_id(invoice), "50 USD", "2026-07-20");
	}
	else if (g_str_equal(kind, "over-refund") || g_str_equal(kind, "refund-two-sources"))
	{
		payment = payment_new(f, venture_entity_get_id(invoice), "40 USD", "2026-07-10");
		save(f, payment);
		allocations = rows(f, "payment_allocation");
		credits = rows(f, "customer_credit");
		target = record_new(f, "refund");
		g_object_set(target, "customer-id", f->customer_id,
			"allocation-id", venture_entity_get_id(g_ptr_array_index(allocations, 0)),
			"credit-id", g_str_equal(kind, "refund-two-sources") ? venture_entity_get_id(g_ptr_array_index(credits, 0)) : 0, NULL);
		money_field(target, "date", "2026-07-20");
		money_field(target, "amount", "50 USD");
	}
	else if (g_str_equal(kind, "frozen-line"))
	{
		allocations = rows(f, "invoice_line");
		target = g_object_ref(g_ptr_array_index(allocations, 0));
		money_field(target, "unit-price", "200 USD");
	}
	else if (g_str_equal(kind, "credit-kind") || g_str_equal(kind, "zero-credit"))
	{
		target = record_new(f, "customer_credit");
		g_object_set(target, "customer-id", f->customer_id, "kind",
			g_str_equal(kind, "credit-kind") ? "deposit" : "credit_note", NULL);
		money_field(target, "date", "2026-07-10");
		money_field(target, "amount", g_str_equal(kind, "zero-credit") ? "0 USD" : "40 USD");
	}
	else if (g_str_equal(kind, "insert-paid"))
	{
		target = record_new(f, "invoice");
		g_object_set(target, "number", "DIRECT-INSERT", "status", VENTURE_INVOICE_STATUS_PAID, NULL);
	}
	else
	{
		target = payment_new(f, venture_entity_get_id(invoice), "40 USD",
			g_str_equal(kind, "early-payment") ? "2026-06-01" : "2026-07-10");
		if (g_str_equal(kind, "wrong-customer"))
		{
			g_autoptr(VentureEntity) customer = NULL;

			customer = record_new(f, "company");
			g_object_set(customer, "name", "Another customer", NULL);
			save(f, customer);
			g_object_set(target, "customer-id", venture_entity_get_id(customer), NULL);
		}
		if (g_str_equal(kind, "wrong-organization"))
		{
			g_autoptr(VentureEntity) org = NULL;

			org = record_new(f, "organization");
			g_object_set(org, "name", "Second business", "slug", "second-business", NULL);
			save(f, org);
			venture_entity_set_organization_id(target, venture_entity_get_id(org));
		}
	}
	before = fingerprint(f);
	g_assert_false(venture_database_save(f->database, target, NULL, &error));
	g_assert_nonnull(error);
	after = fingerprint(f);
	g_assert_cmpstr(before, ==, after);
}

static void
test_immutable_history(Fixture *f, gconstpointer data)
{
	static const gchar *const names[] = { "payment", "customer_credit", "payment_allocation", "refund", "invoice_event", NULL };
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(VentureEntity) payment = NULL;
	g_autoptr(VentureEntity) refund = NULL;
	g_autoptr(GPtrArray) allocations = NULL;
	guint i;

	invoice = invoice_new(f, "IMMUTABLE", "2026-07-01", "100 USD");
	payment = payment_new(f, venture_entity_get_id(invoice), "100 USD", "2026-07-10");
	save(f, payment);
	allocations = rows(f, "payment_allocation");
	refund = record_new(f, "refund");
	g_object_set(refund, "customer-id", f->customer_id,
		"allocation-id", venture_entity_get_id(g_ptr_array_index(allocations, 0)), NULL);
	money_field(refund, "amount", "10 USD");
	money_field(refund, "date", "2026-07-20");
	save(f, refund);
	for (i = 0; names[i] != NULL; i++)
	{
		g_autoptr(GPtrArray) records = NULL;
		g_autoptr(GError) error = NULL;
		g_autofree gchar *before = NULL;
		g_autofree gchar *after = NULL;
		VentureEntity *record;

		records = rows(f, names[i]);
		record = g_ptr_array_index(records, 0);
		before = fingerprint(f);
		money_field(record, "amount", "200 USD");
		g_assert_false(venture_database_save(f->database, record, NULL, &error));
		g_assert_nonnull(error);
		g_clear_error(&error);
		g_assert_false(venture_database_delete(f->database, record, NULL, &error));
		g_assert_nonnull(error);
		g_clear_error(&error);
		g_assert_false(venture_database_purge(f->database, record, NULL, &error));
		g_assert_nonnull(error);
		after = fingerprint(f);
		g_assert_cmpstr(before, ==, after);
	}
}

static void
test_external_id_per_organization(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) first = NULL;
	g_autoptr(VentureEntity) second = NULL;
	g_autoptr(VentureEntity) org = NULL;
	g_autoptr(VentureEntity) customer = NULL;
	g_autoptr(VentureEntity) cash = NULL;
	g_autoptr(VentureEntity) receivable = NULL;
	g_autofree gchar *first_key = NULL;
	g_autofree gchar *second_key = NULL;
	gint64 organization_id;

	first = payment_new(f, 0, "10 USD", "2026-07-01");
	g_object_set(first, "external-id", "same-id", NULL);
	save(f, first);
	org = record_new(f, "organization");
	g_object_set(org, "name", "Second organization", "slug", "second-org", NULL);
	save(f, org);
	organization_id = venture_entity_get_id(org);
	customer = record_new(f, "company");
	g_object_set(customer, "name", "Second customer", NULL);
	venture_entity_set_organization_id(customer, organization_id);
	save(f, customer);
	cash = record_new(f, "account");
	g_object_set(cash, "code", "second-1000", "name", "Second cash", "active", TRUE, "kind", VENTURE_ACCOUNT_KIND_ASSET, NULL);
	venture_entity_set_organization_id(cash, organization_id);
	save(f, cash);
	receivable = record_new(f, "account");
	g_object_set(receivable, "code", "second-1100", "name", "Second receivable", "active", TRUE, "kind", VENTURE_ACCOUNT_KIND_ASSET, NULL);
	venture_entity_set_organization_id(receivable, organization_id);
	save(f, receivable);
	g_object_set(venture_settlement_service_get(f->database), "cash-account-id", venture_entity_get_id(cash),
		"receivable-account-id", venture_entity_get_id(receivable), NULL);
	second = payment_new(f, 0, "10 USD", "2026-07-01");
	g_object_set(second, "external-id", "same-id", "customer-id", venture_entity_get_id(customer), NULL);
	venture_entity_set_organization_id(second, organization_id);
	save(f, second);
	g_object_get(first, "external-key", &first_key, NULL);
	g_object_get(second, "external-key", &second_key, NULL);
	g_assert_cmpstr(first_key, !=, second_key);
	g_assert_true((venture_entity_class_get_column_flags(VENTURE_ENTITY_GET_CLASS(first), "external-key") & VENTURE_COLUMN_FLAG_UNIQUE) != 0);
}

typedef struct
{
	gboolean done;
	GBytes *bytes;
	GError *error;
	gchar *out;
	gchar *err;
} SurfaceResult;

static void
http_done(GObject *source, GAsyncResult *result, gpointer data)
{
	SurfaceResult *response;

	response = data;
	response->bytes = soup_session_send_and_read_finish(SOUP_SESSION(source), result, &response->error);
	response->done = TRUE;
}

static guint
http_request(VentureWebServer *server, const gchar *method, const gchar *path,
	const gchar *content_type, const gchar *body, gchar **out)
{
	g_autoptr(SoupSession) session = NULL;
	g_autoptr(SoupMessage) message = NULL;
	g_autofree gchar *url = NULL;
	SurfaceResult response;
	guint status;

	memset(&response, 0, sizeof(response));
	session = soup_session_new_with_options("timeout", 15, NULL);
	url = g_strconcat(venture_web_server_get_base_url(server), path, NULL);
	message = soup_message_new(method, url);
	soup_message_set_flags(message, SOUP_MESSAGE_NO_REDIRECT);
	if (body != NULL)
	{
		g_autoptr(GBytes) bytes = NULL;

		bytes = g_bytes_new(body, strlen(body));
		soup_message_set_request_body_from_bytes(message, content_type, bytes);
	}
	soup_session_send_and_read_async(session, message, G_PRIORITY_DEFAULT, NULL, http_done, &response);
	while (!response.done)
		g_main_context_iteration(NULL, TRUE);
	g_assert_no_error(response.error);
	if (out != NULL)
		*out = g_strndup(g_bytes_get_data(response.bytes, NULL), g_bytes_get_size(response.bytes));
	status = soup_message_get_status(message);
	g_clear_pointer(&response.bytes, g_bytes_unref);
	return status;
}

static void
cli_done(GObject *source, GAsyncResult *result, gpointer data)
{
	SurfaceResult *response;

	response = data;
	g_subprocess_communicate_utf8_finish(G_SUBPROCESS(source), result, &response->out, &response->err, &response->error);
	response->done = TRUE;
}

static gboolean
cli_timeout(gpointer data)
{
	g_subprocess_force_exit(G_SUBPROCESS(data));
	return G_SOURCE_CONTINUE;
}

static gchar *
run_cli(const gchar *const *argv, const gchar *input, gboolean success)
{
	g_autoptr(GSubprocess) process = NULL;
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	g_autoptr(GError) error = NULL;
	SurfaceResult response;
	guint timeout;

	memset(&response, 0, sizeof(response));
	launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDIN_PIPE | G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE);
	/* MCP insists on a token even when the private loopback fixture has
	 * authentication disabled. Never inherit a real install's credential. */
	g_subprocess_launcher_setenv(launcher, "VENTURE_TOKEN", "receivables-test-only", TRUE);
	process = g_subprocess_launcher_spawnv(launcher, argv, &error);
	g_assert_no_error(error);
	timeout = g_timeout_add_seconds(30, cli_timeout, process);
	g_subprocess_communicate_utf8_async(process, input, NULL, cli_done, &response);
	while (!response.done)
		g_main_context_iteration(NULL, TRUE);
	g_source_remove(timeout);
	g_assert_no_error(response.error);
	if (g_subprocess_get_successful(process) != success)
		g_test_message("CLI stdout: %s; stderr: %s", response.out, response.err);
	g_assert_cmpint(g_subprocess_get_successful(process), ==, success);
	g_free(response.err);
	return response.out;
}

static VentureWebServer *
start_server(Fixture *f, gchar **state_dir)
{
	g_autoptr(GError) error = NULL;
	VentureWebServer *server;
	guint16 port;

	*state_dir = g_dir_make_tmp("venture-receivables-XXXXXX", &error);
	g_assert_no_error(error);
	port = 0;
	g_object_set(f->config, "state-dir", *state_dir, "server-bind-address", "127.0.0.1",
		"server-port", (gint64)port, "security-require-auth", FALSE, NULL);
	server = venture_web_server_new(f->context, &error);
	g_assert_no_error(error);
	g_assert_true(venture_web_server_start(server, &error));
	g_assert_no_error(error);
	port = venture_web_server_get_port(server);
	return server;
}

/* IDs and business fields are compared exactly. UUIDs and write clocks are
 * nondeterministic; audit actors deliberately differ between surfaces. */
static gchar *
settlement_rows(Fixture *f)
{
	static const gchar *const types[] = {
		"invoice", "invoice_event", "payment", "customer_credit", "payment_allocation", "sale", "ledger_entry", NULL
	};
	g_autoptr(JsonBuilder) builder = NULL;
	g_autoptr(JsonNode) root = NULL;
	guint t;

	builder = json_builder_new();
	json_builder_begin_object(builder);
	for (t = 0; types[t] != NULL; t++)
	{
		g_autoptr(GPtrArray) records = NULL;
		guint i;

		records = rows(f, types[t]);
		json_builder_set_member_name(builder, types[t]);
		json_builder_begin_array(builder);
		for (i = 0; i < records->len; i++)
		{
			JsonNode *node;
			JsonObject *object;

			node = venture_serializable_to_json(VENTURE_SERIALIZABLE(g_ptr_array_index(records, i)), FALSE);
			object = json_node_get_object(node);
			if (g_str_equal(types[t], "sale"))
			{
				const gchar *external = json_object_get_string_member(object, "external_id");
				g_assert_true(g_str_has_prefix(external, "allocation:"));
				g_assert_true(g_uuid_string_is_valid(external + strlen("allocation:")));
				json_object_set_string_member(object, "external_id", "allocation:<uuid>");
			}
			json_object_remove_member(object, "uuid");
			json_object_remove_member(object, "created_at");
			json_object_remove_member(object, "updated_at");
			if (g_str_equal(types[t], "ledger_entry"))
			{
				g_autofree gchar *transaction = NULL;

				transaction = g_strdup_printf("%s:%" G_GINT64_FORMAT,
					json_object_get_string_member(object, "source_type"), json_object_get_int_member(object, "source_id"));
				json_object_set_string_member(object, "transaction_id", transaction);
			}
			json_builder_add_value(builder, node);
		}
		json_builder_end_array(builder);
	}
	json_builder_end_object(builder);
	root = json_builder_get_root(builder);
	return venture_json_to_string(root, FALSE);
}

static void
test_surfaces(Fixture *unused, gconstpointer data)
{
	g_autofree gchar *expected = NULL;
	g_autofree gchar *date_text = NULL;
	g_autofree gchar *cli_path = NULL;
	guint surface;

	cli_path = g_canonicalize_filename(VENTURE_TEST_BIN_DIR "/venturectl", NULL);
	for (surface = 0; surface < 5; surface++)
	{
		Fixture f;
		g_autoptr(VentureEntity) invoice = NULL;
		g_autoptr(VentureWebServer) server = NULL;
		g_autofree gchar *state_dir = NULL;
		g_autofree gchar *json = NULL;
		g_autofree gchar *actual = NULL;
		g_autofree gchar *response = NULL;

		set_up(&f, NULL);
		invoice = invoice_new(&f, "SURFACE", "2026-07-01", "100 USD");
		server = start_server(&f, &state_dir);
		if (surface == 0)
		{
			g_autoptr(GPtrArray) payments = NULL;
			g_autoptr(GDateTime) date = NULL;

			g_assert_cmpuint(http_request(server, "POST", "/invoices/1/status", "application/x-www-form-urlencoded", "to=paid", NULL), ==, 302);
			payments = rows(&f, "payment");
			g_assert_cmpuint(payments->len, ==, 1);
			g_object_get(g_ptr_array_index(payments, 0), "date", &date, NULL);
			date_text = g_date_time_format_iso8601(date);
		}
		else
		{
			json = g_strdup_printf("{\"customer_id\":1,\"invoice_id\":1,\"date\":\"%s\",\"amount\":\"100 USD\",\"method\":\"manual\"}", date_text);
			if (surface == 1)
				g_assert_cmpuint(http_request(server, "POST", "/api/v1/payment", "application/json", json, &response), ==, 201);
			else if (surface == 2)
			{
				g_autofree gchar *date_arg = NULL;
				const gchar *health_argv[] = { cli_path, "--server", venture_web_server_get_base_url(server), "health", NULL };
				const gchar *describe_argv[] = { cli_path, "--server", venture_web_server_get_base_url(server), "describe", "payment", NULL };
				const gchar *argv[] = { cli_path, "--server", venture_web_server_get_base_url(server), "-f", "json",
					"create", "payment", "customer_id=1", "invoice_id=1", "amount=100 USD", "method=manual", NULL, NULL };

				response = run_cli(health_argv, NULL, TRUE);
				g_clear_pointer(&response, g_free);
				response = run_cli(describe_argv, NULL, TRUE);
				g_assert_nonnull(strstr(response, "customer_id"));
				g_clear_pointer(&response, g_free);
				date_arg = g_strconcat("date=", date_text, NULL);
				argv[G_N_ELEMENTS(argv) - 2] = date_arg;
				response = run_cli(argv, NULL, TRUE);
			}
			else
			{
				g_autofree gchar *input = NULL;
				g_autofree gchar *before = NULL;
				const gchar *argv[] = { cli_path, "--server", venture_web_server_get_base_url(server), "mcp", surface == 3 ? "--apply-writes" : NULL, NULL };

				input = g_strdup_printf("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"2024-11-05\",\"capabilities\":{},\"clientInfo\":{\"name\":\"settlement-test\",\"version\":\"1\"}}}\n"
					"{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}\n"
					"{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{\"name\":\"venture_create\",\"arguments\":{\"type\":\"payment\",\"values\":%s}}}\n", json);
				before = fingerprint(&f);
				response = run_cli(argv, input, TRUE);
				g_assert_null(strstr(response, "\"isError\":true"));
				if (surface == 4)
				{
					g_autofree gchar *after = NULL;
					g_autofree gchar *path = NULL;
					g_autoptr(GPtrArray) pending = NULL;

					after = fingerprint(&f);
					g_assert_cmpstr(before, ==, after);
					pending = venture_confirmation_store_list_pending(venture_context_get_confirmations(f.context));
					g_assert_cmpuint(pending->len, ==, 1);
					path = g_strdup_printf("/api/v1/confirmations/%s/approve", venture_confirmation_get_id(g_ptr_array_index(pending, 0)));
					g_assert_cmpuint(http_request(server, "POST", path, "application/json", "{}", NULL), ==, 200);
				}
			}
		}
		assert_status(&f, invoice, "paid");
		actual = settlement_rows(&f);
		if (expected == NULL)
			expected = g_strdup(actual);
		else
			g_assert_cmpstr(actual, ==, expected);
		/* A generic paid mutation is still refused at the same boundary. */
		{
			g_autoptr(VentureEntity) draft = NULL;

			draft = record_new(&f, "invoice");
			g_object_set(draft, "number", "NO-DIRECT-PAID", NULL);
			save(&f, draft);
			g_clear_pointer(&response, g_free);
			g_assert_cmpuint(http_request(server, "PATCH", "/api/v1/invoice/2", "application/json", "{\"status\":\"paid\"}", &response), ==, 422);
			g_assert_nonnull(strstr(response, "VentureSettlementService"));
		}
		venture_web_server_stop(server);
		g_clear_object(&server);
		tear_down(&f, NULL);
		venture_test_remove_tree(state_dir);
	}
}

static void
test_module_switch(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(VentureEntity) payment = NULL;
	g_autoptr(VentureWebServer) server = NULL;
	g_autofree gchar *state_dir = NULL;
	g_autofree gchar *body = NULL;
	g_autoptr(VentureModuleRegistry) modules = NULL;
	g_autoptr(VentureConfig) config = NULL;
	g_autoptr(GError) error = NULL;

	invoice = invoice_new(f, "SWITCH", "2026-07-01", "100 USD");
	payment = payment_new(f, venture_entity_get_id(invoice), "40 USD", "2026-07-10");
	save(f, payment);
	server = start_server(f, &state_dir);
	g_assert_cmpuint(http_request(server, "GET", "/e/invoice/1", NULL, NULL, &body), ==, 200);
	g_assert_nonnull(strstr(body, "/e/payment/new?invoice_id=1"));
	g_assert_nonnull(strstr(body, ">Net</th>"));
	g_assert_nonnull(strstr(body, ">Tax</th>"));
	g_clear_pointer(&body, g_free);
	venture_config_set_module_enabled(f->config, "receivables", FALSE);
	g_assert_cmpuint(venture_entity_registry_lookup(venture_entity_registry_get_default(), "payment"), ==, G_TYPE_INVALID);
	g_assert_null(venture_report_registry_lookup(venture_context_get_report_registry(f->context), "receivables"));
	g_assert_null(venture_report_registry_lookup(venture_context_get_report_registry(f->context), "customer_statement"));
	g_assert_cmpuint(http_request(server, "GET", "/api/v1/payment", NULL, NULL, NULL), ==, 404);
	g_assert_cmpuint(http_request(server, "POST", "/invoices/1/status", "application/x-www-form-urlencoded", "to=paid", NULL), ==, 404);
	g_assert_cmpuint(http_request(server, "GET", "/api/v1/schema", NULL, NULL, &body), ==, 200);
	g_assert_null(strstr(body, "\"payment\""));
	g_clear_pointer(&body, g_free);
	g_assert_cmpuint(http_request(server, "GET", "/e/invoice/1", NULL, NULL, &body), ==, 200);
	g_assert_null(strstr(body, "/e/payment/new?invoice_id=1"));
	venture_config_set_module_enabled(f->config, "receivables", TRUE);
	g_assert_cmpuint(venture_entity_registry_lookup(venture_entity_registry_get_default(), "payment"), !=, G_TYPE_INVALID);
	g_assert_nonnull(venture_report_registry_lookup(venture_context_get_report_registry(f->context), "customer_statement"));
	venture_web_server_stop(server);
	g_clear_object(&server);
	venture_test_remove_tree(state_dir);
	modules = venture_module_registry_new();
	venture_module_registry_register_builtins(modules);
	config = venture_config_new();
	venture_config_set_module_enabled(config, "invoicing", FALSE);
	g_assert_false(venture_module_registry_configure(modules, config, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG);
	g_assert_nonnull(strstr(error->message, "receivables"));
}

/* Invoicing remains enabled when its optional receivables dependent is off;
 * sending a draft must therefore remain usable. */
static void
test_module_off_invoice(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) invoice = NULL;

	(void)data;
	venture_config_set_module_enabled(f->config, "receivables", FALSE);
	invoice = invoice_new(f, "REVIEW-OFF", "2026-01-10", "100 USD");
	g_assert_nonnull(invoice);
	venture_config_set_module_enabled(f->config, "receivables", TRUE);
}

/* A report requiring customer_id must receive that option through its
 * public endpoint, not only through direct C calls in its unit tests. */
static void
test_statement_options(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureWebServer) server = NULL;
	g_autoptr(VentureEntity) invoice = NULL;
	g_autofree gchar *state_dir = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *body = NULL;
	g_autofree gchar *cli = g_canonicalize_filename(VENTURE_TEST_BIN_DIR "/venturectl", NULL);
	g_autofree gchar *customer = g_strdup_printf("customer_id=%" G_GINT64_FORMAT, f->customer_id);
	g_autofree gchar *response = NULL;
	g_autoptr(JsonNode) expected = NULL;
	g_autoptr(JsonNode) actual = NULL;
	const gchar *argv[] = { cli, "--server", NULL, "-f", "json", "report", "customer_statement", "2026-01", customer, "currency=EUR", NULL };

	(void)data;
	invoice = invoice_new(f, "STATEMENT-OPTIONS", "2026-01-10", "100 EUR");
	server = start_server(f, &state_dir);
	path = g_strdup_printf("/api/v1/reports/customer_statement?period=2026-01&%s&currency=EUR", customer);
	g_assert_cmpuint(http_request(server, "GET", path, NULL, NULL, &body), ==, 200);
	g_assert_nonnull(strstr(body, "Invoice event #1"));
	expected = venture_json_parse(body, NULL);
	argv[2] = venture_web_server_get_base_url(server);
	response = run_cli(argv, NULL, TRUE);
	actual = venture_json_parse(response, NULL);
	g_assert_nonnull(actual);
	g_assert_true(json_node_equal(expected, actual));
	g_clear_pointer(&body, g_free);
	g_clear_pointer(&path, g_free);
	path = g_strdup_printf("/reports/customer_statement?period=2026-01&%s&currency=EUR", customer);
	g_assert_cmpuint(http_request(server, "GET", path, NULL, NULL, &body), ==, 200);
	g_assert_nonnull(strstr(body, "Invoice event #1"));
	g_assert_nonnull(strstr(body, "currency=EUR"));
	venture_web_server_stop(server);
	g_clear_object(&server);
	venture_test_remove_tree(state_dir);
}

static void
test_open_invoices_report(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) future = NULL;
	g_autoptr(VentureEntity) partial = NULL;
	g_autoptr(VentureEntity) paid = NULL;
	g_autoptr(VentureEntity) payment = NULL;
	g_autoptr(VentureWebServer) server = NULL;
	g_autofree gchar *state_dir = NULL;
	g_autofree gchar *body = NULL;
	g_autofree gchar *path = NULL;
	g_autoptr(JsonNode) json = NULL;
	JsonArray *rows;
	JsonObject *row;
	JsonObject *balance;

	(void)data;
	future = invoice_new_due(f, "FUTURE", "2026-07-01", "2027-01-01", "100 USD");
	partial = invoice_new(f, "PARTIAL", "2026-07-01", "100 USD");
	paid = invoice_new(f, "PAID", "2026-07-01", "100 USD");
	payment = payment_new(f, venture_entity_get_id(partial), "40 USD", "2026-08-01");
	save(f, payment);
	g_clear_object(&payment);
	payment = payment_new(f, venture_entity_get_id(paid), "100 USD", "2026-08-01");
	save(f, payment);
	server = start_server(f, &state_dir);
	path = g_strdup_printf("/api/v1/reports/open_invoices?organization_id=%" G_GINT64_FORMAT,
		f->organization_id);
	g_assert_cmpuint(http_request(server, "GET", path, NULL, NULL, &body), ==, 200);
	json = venture_json_parse(body, NULL);
	g_assert_nonnull(json);
	rows = json_object_get_array_member(json_node_get_object(json), "rows");
	g_assert_cmpuint(json_array_get_length(rows), ==, 2);
	row = json_array_get_object_element(rows, 0);
	g_assert_cmpstr(json_object_get_string_member(row, "number"), ==, "FUTURE");
	g_assert_cmpstr(json_object_get_string_member(row, "status"), ==, "sent");
	g_assert_cmpstr(json_object_get_string_member(row, "due_at"), ==, "2027-01-01");
	g_assert_true(json_node_get_value_type(json_object_get_member(row, "id")) == G_TYPE_INT64);
	g_assert_cmpint(json_object_get_int_member(row, "id"), ==, venture_entity_get_id(future));
	balance = json_object_get_object_member(row, "open_balance");
	g_assert_cmpint(json_object_get_int_member(balance, "amount"), ==, 10000);
	g_assert_cmpstr(json_object_get_string_member(balance, "currency"), ==, "USD");
	g_assert_cmpint(json_object_get_int_member(balance, "exponent"), ==, 2);
	g_assert_nonnull(json_object_get_string_member(balance, "formatted"));
	row = json_array_get_object_element(rows, 1);
	g_assert_cmpstr(json_object_get_string_member(row, "number"), ==, "PARTIAL");
	g_assert_cmpstr(json_object_get_string_member(row, "status"), ==, "partially_paid");
	balance = json_object_get_object_member(row, "open_balance");
	g_assert_cmpint(json_object_get_int_member(balance, "amount"), ==, 6000);
	venture_web_server_stop(server);
	venture_test_remove_tree(state_dir);
}

/* Issued invoices past the aggregate bound must not come back short:
 * a missing row would look like a settled customer. */
static void
test_open_invoices_bound(Fixture *f, gconstpointer data)
{
	g_autoptr(JsonObject) options = json_object_new();
	g_autoptr(GError) error = NULL;
	VentureReport *report;
	VentureReportResult *result;

	(void)data;
	g_object_unref(invoice_new(f, "ONE", "2026-07-01", "10 USD"));
	g_object_unref(invoice_new(f, "TWO", "2026-07-01", "10 USD"));
	venture_aggregate_set_max_rows(1);
	json_object_set_int_member(options, "organization_id", f->organization_id);
	report = venture_report_registry_lookup(venture_context_get_report_registry(f->context), "open_invoices");
	g_assert_nonnull(report);
	result = venture_report_generate(report, f->context, NULL, options, &error);
	g_assert_null(result);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT);
	venture_aggregate_set_max_rows(0);
}

static gint64
account_id_for_code(Fixture *f, const gchar *code)
{
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_ACCOUNT);
	g_autoptr(VentureEntity) account = NULL;
	g_autoptr(GError) error = NULL;

	venture_query_set_organization(query, f->organization_id);
	g_assert_true(venture_query_add_filter_string(query, "code", VENTURE_FILTER_OP_EQ, code, &error));
	account = venture_database_find_one(f->database, query, &error);
	g_assert_no_error(error);
	g_assert_nonnull(account);
	return venture_entity_get_id(account);
}

static gint64
account_balance_amount(Fixture *f, gint64 account_id, const gchar *cutoff)
{
	g_autoptr(GDateTime) date = venture_time_from_string(cutoff, NULL);
	g_autoptr(VentureMoney) balance = NULL;
	g_autoptr(GError) error = NULL;

	balance = venture_posting_service_account_balance(venture_database_get_posting_service(f->database),
		account_id, f->organization_id, "USD", date, &error);
	g_assert_no_error(error);
	return venture_money_get_amount(balance);
}

static VentureEntity *
taxed_invoice(Fixture *f, const gchar *number, const gchar *issued, const gchar *price,
	gint64 tax_percent)
{
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(VentureEntity) line = NULL;

	invoice = record_new(f, "invoice");
	g_object_set(invoice, "number", number, "company-id", f->customer_id, NULL);
	money_field(invoice, "issued-at", issued);
	money_field(invoice, "due-at", issued);
	save(f, invoice);
	line = record_new(f, "invoice_line");
	g_object_set(line, "invoice-id", venture_entity_get_id(invoice),
		"description", "Work", "quantity", 1.0, "tax-percent", tax_percent, NULL);
	money_field(line, "unit-price", price);
	save(f, line);
	g_object_set(invoice, "status", VENTURE_INVOICE_STATUS_SENT, NULL);
	save(f, invoice);
	return g_steal_pointer(&invoice);
}

/* 100 net + 5 tax must post AR 105, income 100, tax 5. A receipt moves cash
 * and AR only. Frozen line allocations survive issuance. */
static void
test_tax_issue_receipt(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(VentureEntity) payment = NULL;
	g_autoptr(GPtrArray) events = NULL;
	g_autoptr(GPtrArray) lines = NULL;
	g_autoptr(VentureMoney) income = NULL;
	g_autoptr(VentureMoney) tax = NULL;
	g_autoptr(GError) error = NULL;

	(void)data;
	invoice = taxed_invoice(f, "TAXED", "2026-01-10", "100 USD", 5);
	events = rows(f, "invoice_event");
	g_assert_cmpuint(events->len, ==, 1);
	g_object_get(g_ptr_array_index(events, 0), "net-amount", &income, "tax-amount", &tax, NULL);
	g_assert_cmpint(venture_money_get_amount(income), ==, 10000);
	g_assert_cmpint(venture_money_get_amount(tax), ==, 500);
	g_clear_pointer(&income, venture_money_free);
	g_clear_pointer(&tax, venture_money_free);
	lines = rows(f, "invoice_line");
	g_object_get(g_ptr_array_index(lines, 0), "income-amount", &income, "tax-amount", &tax, NULL);
	g_assert_cmpint(venture_money_get_amount(income), ==, 10000);
	g_assert_cmpint(venture_money_get_amount(tax), ==, 500);
	g_assert_cmpint(account_balance_amount(f, account_id_for_code(f, "1100"), "2026-01-10T23:59:59Z"), ==, 10500);
	g_assert_cmpint(account_balance_amount(f, account_id_for_code(f, "4000"), "2026-01-10T23:59:59Z"), ==, -10000);
	g_assert_cmpint(account_balance_amount(f, account_id_for_code(f, "2100"), "2026-01-10T23:59:59Z"), ==, -500);
	payment = payment_new(f, venture_entity_get_id(invoice), "105 USD", "2026-01-15");
	save(f, payment);
	g_assert_cmpint(account_balance_amount(f, account_id_for_code(f, "1000"), "2026-01-15T23:59:59Z"), ==, 10500);
	g_assert_cmpint(account_balance_amount(f, account_id_for_code(f, "1100"), "2026-01-15T23:59:59Z"), ==, 0);
	g_assert_cmpint(account_balance_amount(f, account_id_for_code(f, "4000"), "2026-01-15T23:59:59Z"), ==, -10000);
	g_assert_cmpint(account_balance_amount(f, account_id_for_code(f, "2100"), "2026-01-15T23:59:59Z"), ==, -500);
	g_assert_no_error(error);
	venture_test_accounting_roundtrip(f->database, f->organization_id);

}

/* A void and a credit note reverse the frozen income and tax legs, not an
 * aggregate income credit of the tax-inclusive total. */
static void
test_tax_exempt_nonprofit(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(VentureEntity) line = NULL;
	g_autoptr(VentureMoney) tax = NULL;
	g_autoptr(GError) error = NULL;
	gboolean exempt = FALSE;
	(void)data;
	{
		g_autoptr(VentureEntity) customer = venture_database_get(f->database, VENTURE_TYPE_COMPANY,
			f->customer_id, NULL);
		g_object_set(customer, "tax-exempt", TRUE, "tax-exempt-reason", "501(c)(3)", NULL);
		save(f, customer);
	}
	invoice = record_new(f, "invoice");
	g_object_set(invoice, "number", "NPE-1", "company-id", f->customer_id, NULL);
	money_field(invoice, "issued-at", "2026-03-01");
	save(f, invoice);
	line = record_new(f, "invoice_line");
	g_object_set(line, "invoice-id", venture_entity_get_id(invoice),
		"description", "Grant work", "quantity", 1.0, "tax-percent", (gint64)5, NULL);
	money_field(line, "unit-price", "100 USD");
	save(f, line);
	g_object_set(invoice, "status", VENTURE_INVOICE_STATUS_SENT, NULL);
	save(f, invoice);
	g_object_get(invoice, "tax-exempt", &exempt, NULL);
	g_assert_true(exempt);
	g_assert_cmpint(account_balance_amount(f, account_id_for_code(f, "1100"), "2026-03-01T23:59:59Z"), ==, 10000);
	g_assert_cmpint(account_balance_amount(f, account_id_for_code(f, "4000"), "2026-03-01T23:59:59Z"), ==, -10000);
	g_assert_cmpint(account_balance_amount(f, account_id_for_code(f, "2100"), "2026-03-01T23:59:59Z"), ==, 0);
	{
		g_autoptr(GPtrArray) events = rows(f, "invoice_event");
		g_object_get(g_ptr_array_index(events, 0), "tax-amount", &tax, NULL);
		g_assert_true(tax == NULL || venture_money_is_zero(tax));
	}
}

static void
test_tax_correction_skips_void(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(GDateTime) date = venture_time_from_string("2026-01-12", NULL);
	g_autoptr(GError) error = NULL;
	VentureActor actor;
	(void)data;
	actor.kind = VENTURE_ACTOR_KIND_USER;
	actor.name = "bookkeeper";
	actor.prompt = NULL;
	actor.request_id = NULL;
	actor.approved_by = NULL;
	invoice = taxed_invoice(f, "VOIDCORR", "2026-01-10", "100 USD", 5);
	g_assert_true(venture_settlement_service_transition(venture_settlement_service_get(f->database),
		VENTURE_INVOICE(invoice), "void", date, &actor, &error));
	g_assert_no_error(error);
	g_assert_true(venture_settlement_service_correct_tax_allocation(
		venture_settlement_service_get(f->database), f->organization_id, date, &actor, &error));
	g_assert_no_error(error);
	g_assert_cmpint(account_balance_amount(f, account_id_for_code(f, "2100"), "2026-01-12T23:59:59Z"), ==, 0);
	g_assert_cmpint(account_balance_amount(f, account_id_for_code(f, "4000"), "2026-01-12T23:59:59Z"), ==, 0);
}

static void
test_tax_void_credit(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(VentureEntity) other = NULL;
	g_autoptr(VentureEntity) credit = NULL;
	g_autoptr(VentureEntity) allocation = NULL;
	g_autoptr(GDateTime) date = venture_time_from_string("2026-01-12", NULL);
	g_autoptr(GError) error = NULL;
	VentureActor actor;

	(void)data;
	actor.kind = VENTURE_ACTOR_KIND_USER;
	actor.name = "bookkeeper";
	actor.prompt = NULL;
	actor.request_id = NULL;
	actor.approved_by = NULL;
	invoice = taxed_invoice(f, "VOIDTAX", "2026-01-10", "100 USD", 5);
	g_assert_true(venture_settlement_service_transition(venture_settlement_service_get(f->database),
		VENTURE_INVOICE(invoice), "void", date, &actor, &error));
	g_assert_no_error(error);
	g_assert_cmpint(account_balance_amount(f, account_id_for_code(f, "1100"), "2026-01-12T23:59:59Z"), ==, 0);
	g_assert_cmpint(account_balance_amount(f, account_id_for_code(f, "4000"), "2026-01-12T23:59:59Z"), ==, 0);
	g_assert_cmpint(account_balance_amount(f, account_id_for_code(f, "2100"), "2026-01-12T23:59:59Z"), ==, 0);
	other = taxed_invoice(f, "CREDTAX", "2026-02-01", "100 USD", 5);
	credit = record_new(f, "customer_credit");
	g_object_set(credit, "customer-id", f->customer_id, "kind", "credit_note", NULL);
	money_field(credit, "amount", "105 USD");
	money_field(credit, "tax-amount", "5 USD");
	money_field(credit, "date", "2026-02-10");
	save(f, credit);
	allocation = record_new(f, "payment_allocation");
	g_object_set(allocation, "credit-id", venture_entity_get_id(credit),
		"invoice-id", venture_entity_get_id(other), NULL);
	money_field(allocation, "amount", "105 USD");
	money_field(allocation, "date", "2026-02-11");
	save(f, allocation);
	g_assert_cmpint(account_balance_amount(f, account_id_for_code(f, "1100"), "2026-02-11T23:59:59Z"), ==, 0);
	g_assert_cmpint(account_balance_amount(f, account_id_for_code(f, "4000"), "2026-02-11T23:59:59Z"), ==, 0);
	g_assert_cmpint(account_balance_amount(f, account_id_for_code(f, "2100"), "2026-02-11T23:59:59Z"), ==, 0);
}

/* Read actual posted balances, not the settlement service's own rollups:
 * a balanced duplicate journal is still a financially wrong result. */
static void
assert_book_balance(Fixture *f, const gchar *code, const gchar *cutoff, gint64 expected)
{
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_ACCOUNT);
	g_autoptr(VentureEntity) account = NULL;
	g_autoptr(GDateTime) date = venture_time_from_string(cutoff, NULL);
	g_autoptr(VentureMoney) balance = NULL;
	g_autoptr(GError) error = NULL;

	venture_query_set_organization(query, f->organization_id);
	venture_query_add_filter_string(query, "code", VENTURE_FILTER_OP_EQ, code, NULL);
	account = venture_database_find_one(f->database, query, &error);
	g_assert_no_error(error);
	g_assert_nonnull(account);
	balance = venture_posting_service_account_balance(venture_database_get_posting_service(f->database),
		venture_entity_get_id(account), f->organization_id, "USD", date, &error);
	g_assert_no_error(error);
	g_assert_cmpint(balance->amount, ==, expected);
}

static void
test_deferred_revenue(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) product = record_new(f, "product");
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(VentureEntity) line = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_DEFERRAL);
	g_autoptr(GPtrArray) deferrals = NULL;
	(void)data;
	g_object_set(product, "name", "Support", "recognition-policy", (gint64)1, "recognition-months", (gint64)2, NULL);
	save(f, product);
	invoice = record_new(f, "invoice");
	g_object_set(invoice, "number", "DEF-1", "company-id", f->customer_id, NULL);
	money_field(invoice, "issued-at", "2026-01-01");
	money_field(invoice, "due-at", "2026-01-01");
	save(f, invoice);
	line = record_new(f, "invoice_line");
	g_object_set(line, "invoice-id", venture_entity_get_id(invoice), "description", "Year of support",
		"quantity", 1.0, "product-id", venture_entity_get_id(product), NULL);
	money_field(line, "unit-price", "100 USD");
	save(f, line);
	g_object_set(invoice, "status", VENTURE_INVOICE_STATUS_SENT, NULL);
	save(f, invoice);
	assert_book_balance(f, "4000", "2026-01-02T00:00:00Z", 0);
	assert_book_balance(f, "2200", "2026-01-02T00:00:00Z", -10000);
	deferrals = venture_database_find(f->database, query, &error);
	g_assert_cmpuint(deferrals->len, ==, 1);
	g_assert_cmpint(venture_asset_service_run_period(venture_asset_service_get(f->database), "2026-01",
		f->organization_id, FALSE, NULL, &error), ==, 1);
	g_assert_no_error(error);
	assert_book_balance(f, "4000", "2026-02-01T00:00:00Z", -5000);
	g_assert_cmpint(venture_asset_service_run_period(venture_asset_service_get(f->database), "2026-02",
		f->organization_id, FALSE, NULL, &error), ==, 1);
	assert_book_balance(f, "4000", "2026-03-01T00:00:00Z", -10000);
	/* Accrual recognition does not become cash revenue until receipt. */
	{
		g_autoptr(JsonObject) options = json_object_new();
		g_autoptr(VentureDateRange) period = venture_date_range_parse("2026-01", NULL, 1, &error);
		g_autoptr(VentureReportResult) result = NULL;
		VentureReport *report = venture_report_registry_lookup(venture_context_get_report_registry(f->context), "income_statement");
		guint i;
		json_object_set_string_member(options, "basis", "cash");
		json_object_set_string_member(options, "currency", "USD");
		result = venture_report_generate(report, f->context, period, options, &error);
		g_assert_no_error(error);
		for (i = 0; i < venture_report_result_get_row_count(result); i++)
		{
			const GValue *key = venture_report_result_get_cell(result, i, "key");
			if (key != NULL && g_strcmp0(g_value_get_string(key), "income") == 0)
			{
				const VentureMoney *value = g_value_get_boxed(venture_report_result_get_cell(result, i, "current"));
				g_assert_cmpint(value->amount, ==, 0);
			}
		}
	}
}

/* The integrated workflow must recognize each receipt once, accept a
 * second partial payment, and refund in February without rewriting January. */
static void
test_accounting_cycle(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(VentureEntity) first = NULL;
	g_autoptr(VentureEntity) second = NULL;
	g_autoptr(VentureEntity) refund = NULL;
	g_autoptr(VentureEntity) sale = NULL;
	g_autoptr(GPtrArray) allocations = NULL;
	g_autoptr(GPtrArray) periods = NULL;
	g_autoptr(VentureFiscalYear) year = NULL;
	g_autoptr(GDateTime) start = venture_time_from_string("2026-01-01", NULL);
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_FISCAL_PERIOD);
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureMoney) gross = venture_money_new_for_currency(99999, "USD");
	VentureActor actor;

	(void)data;
	actor.kind = VENTURE_ACTOR_KIND_USER;
	actor.name = "bookkeeper";
	actor.prompt = NULL;
	actor.request_id = NULL;
	actor.approved_by = NULL;
	year = venture_period_service_generate(venture_period_service_get(f->database),
		f->organization_id, "2026", start, VENTURE_PERIOD_MONTHLY, &actor, &error);
	g_assert_no_error(error);
	g_assert_nonnull(year);
	invoice = invoice_new(f, "INTEGRATED", "2026-01-10", "100 USD");
	first = payment_new(f, venture_entity_get_id(invoice), "40 USD", "2026-01-15");
	save(f, first);
	assert_book_balance(f, "1000", "2026-01-31T23:59:59Z", 4000);
	assert_book_balance(f, "1100", "2026-01-31T23:59:59Z", 6000);
	assert_book_balance(f, "4000", "2026-01-31T23:59:59Z", -10000);
	venture_query_set_organization(query, f->organization_id);
	venture_query_add_order(query, "start-at", VENTURE_SORT_ASCENDING, NULL);
	periods = venture_database_find(f->database, query, &error);
	g_assert_no_error(error);
	g_object_set(g_ptr_array_index(periods, 0), "state", VENTURE_PERIOD_CLOSED, NULL);
	g_assert_true(venture_database_save(f->database, g_ptr_array_index(periods, 0), &actor, &error));
	g_assert_no_error(error);
	second = payment_new(f, venture_entity_get_id(invoice), "60 USD", "2026-02-01");
	save(f, second);
	assert_status(f, invoice, "paid");
	assert_book_balance(f, "1000", "2026-02-02", 10000);
	assert_book_balance(f, "1100", "2026-02-02", 0);
	assert_book_balance(f, "4000", "2026-02-02", -10000);
	allocations = rows(f, "payment_allocation");
	refund = record_new(f, "refund");
	g_object_set(refund, "customer-id", f->customer_id,
		"allocation-id", venture_entity_get_id(g_ptr_array_index(allocations, 0)), NULL);
	money_field(refund, "amount", "10 USD");
	money_field(refund, "date", "2026-02-05");
	save(f, refund);
	assert_book_balance(f, "1000", "2026-02-06", 9000);
	assert_book_balance(f, "1100", "2026-02-06", 1000);
	assert_book_balance(f, "4000", "2026-02-06", -10000);
	assert_book_balance(f, "1000", "2026-01-31T23:59:59Z", 4000);
	{
		gint64 sale_id;
		g_object_get(g_ptr_array_index(allocations, 0), "sale-id", &sale_id, NULL);
		sale = venture_database_get(f->database, VENTURE_TYPE_SALE, sale_id, &error);
		g_assert_no_error(error);
		g_assert_cmpint(amount_field(sale, "gross"), ==, 4000);
		g_object_set(sale, "gross", gross, NULL);
		g_assert_false(venture_database_save(f->database, sale, NULL, &error));
		g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED);
	}
}

static VentureEntity *
tax_code_new(Fixture *f, const gchar *code, gint64 numerator, gint64 denominator,
	gboolean recoverable)
{
	VentureEntity *record;

	record = record_new(f, "tax_code");
	g_object_set(record, "code", code, "name", code, "jurisdiction", "US-NY",
		"rate-numerator", numerator, "rate-denominator", denominator,
		"recoverable", recoverable, "active", TRUE, NULL);
	save(f, record);
	return record;
}

/* A fractional tax code freezes the exact levy and posts it to 2100, not income.
 * The liability report groups that frozen tax by code. Exemption still zeros tax. */
static void
test_tax_code_liability(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) code = NULL;
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(VentureEntity) line = NULL;
	g_autoptr(VentureReportResult) result = NULL;
	g_autoptr(VentureDateRange) period = NULL;
	g_autoptr(GTimeZone) timezone = g_time_zone_new_utc();
	g_autoptr(GError) error = NULL;
	VentureReport *report;
	const GValue *cell;
	guint i;
	gboolean found = FALSE;

	(void)data;
	code = tax_code_new(f, "NY-8875", 8875, 100000, FALSE);
	invoice = record_new(f, "invoice");
	g_object_set(invoice, "number", "CODED", "company-id", f->customer_id, NULL);
	money_field(invoice, "issued-at", "2026-04-01");
	save(f, invoice);
	line = record_new(f, "invoice_line");
	g_object_set(line, "invoice-id", venture_entity_get_id(invoice),
		"description", "Work", "quantity", 1.0,
		"tax-code-id", venture_entity_get_id(code), NULL);
	money_field(line, "unit-price", "80 USD");
	save(f, line);
	g_object_set(invoice, "status", VENTURE_INVOICE_STATUS_SENT, NULL);
	save(f, invoice);
	g_assert_cmpint(account_balance_amount(f, account_id_for_code(f, "1100"), "2026-04-01T23:59:59Z"), ==, 8710);
	g_assert_cmpint(account_balance_amount(f, account_id_for_code(f, "4000"), "2026-04-01T23:59:59Z"), ==, -8000);
	g_assert_cmpint(account_balance_amount(f, account_id_for_code(f, "2100"), "2026-04-01T23:59:59Z"), ==, -710);
	{
		g_autoptr(GPtrArray) lines = rows(f, "invoice_line");
		g_autoptr(VentureMoney) tax = NULL;
		g_object_get(g_ptr_array_index(lines, 0), "tax-amount", &tax, NULL);
		g_assert_cmpint(venture_money_get_amount(tax), ==, 710);
	}
	period = venture_date_range_parse("2026-04", timezone, 1, &error);
	g_assert_no_error(error);
	report = venture_report_registry_lookup(venture_context_get_report_registry(f->context), "tax_liability");
	g_assert_nonnull(report);
	result = venture_report_generate(report, f->context, period, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(venture_report_result_get_row_count(result), >, 0);
	for (i = 0; i < venture_report_result_get_row_count(result); i++)
	{
		cell = venture_report_result_get_cell(result, i, "code");
		if (cell != NULL && g_strcmp0(g_value_get_string(cell), "NY-8875") == 0)
		{
			const VentureMoney *tax;
			found = TRUE;
			tax = g_value_get_boxed(venture_report_result_get_cell(result, i, "tax"));
			g_assert_cmpint(venture_money_get_amount(tax), ==, 710);
			g_assert_cmpstr(g_value_get_string(venture_report_result_get_cell(result, i, "jurisdiction")), ==, "US-NY");
		}
	}
	g_assert_true(found);
	/* The next month's liability excludes this prior-period issue. */
	g_clear_object(&result);
	g_clear_pointer(&period, venture_date_range_free);
	period = venture_date_range_parse("2026-05", timezone, 1, &error);
	g_assert_no_error(error);
	result = venture_report_generate(report, f->context, period, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(venture_report_result_get_row_count(result), ==, 0);
	{
		g_autoptr(VentureEntity) credit = record_new(f, "customer_credit");
		const VentureMoney *liability;
		g_object_set(credit, "customer-id", f->customer_id, "kind", "credit_note", NULL);
		money_field(credit, "date", "2026-05-02");
		money_field(credit, "amount", "10 USD");
		money_field(credit, "tax-amount", "1 USD");
		save(f, credit);
		g_clear_object(&result);
		result = venture_report_generate(report, f->context, period, NULL, &error);
		g_assert_no_error(error);
		g_assert_cmpuint(venture_report_result_get_row_count(result), ==, 1);
		liability = g_value_get_boxed(venture_report_result_get_cell(result, 0, "liability"));
		g_assert_cmpint(liability->amount, ==, -100);
		g_assert_cmpstr(g_value_get_string(venture_report_result_get_cell(result, 0, "code")), ==, "unassigned credit");
	}
}

static void
save_rate(Fixture *f, const gchar *from, const gchar *to, gint64 numerator,
	gint64 denominator, const gchar *when)
{
	g_autoptr(VentureEntity) rate = record_new(f, "exchange_rate");

	g_object_set(rate, "from-currency", from, "to-currency", to,
		"rate-numerator", numerator, "rate-denominator", denominator,
		"source", "manual", "reason", "board rate", NULL);
	money_field(rate, "effective-at", when);
	save(f, rate);
}

/* A EUR invoice is valued in USD books only through a stored rate. Paying
 * USD posts cash, releases the frozen book AR, and books the difference. */
static void
test_foreign_currency_fx(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(VentureEntity) line = NULL;
	g_autoptr(VentureEntity) payment = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) journals = NULL;
	guint i;
	gboolean reversed = FALSE;

	(void)data;
	invoice = record_new(f, "invoice");
	g_object_set(invoice, "number", "EUR-0", "company-id", f->customer_id, NULL);
	money_field(invoice, "issued-at", "2026-01-10");
	save(f, invoice);
	line = record_new(f, "invoice_line");
	g_object_set(line, "invoice-id", venture_entity_get_id(invoice),
		"description", "Work", "quantity", 1.0, NULL);
	money_field(line, "unit-price", "100 EUR");
	save(f, line);
	g_object_set(invoice, "status", VENTURE_INVOICE_STATUS_SENT, NULL);
	save(f, invoice);
	payment = payment_new(f, venture_entity_get_id(invoice), "105 USD", "2026-02-01");
	g_assert_false(venture_database_save(f->database, payment, NULL, &error));
	g_assert_nonnull(error);
	g_assert_nonnull(strstr(error->message, "exchange"));
	g_clear_error(&error);
	g_clear_object(&payment);
	g_clear_object(&invoice);
	g_clear_object(&line);
	save_rate(f, "EUR", "USD", 110, 100, "2026-01-10");
	invoice = record_new(f, "invoice");
	g_object_set(invoice, "number", "EUR-1", "company-id", f->customer_id, NULL);
	money_field(invoice, "issued-at", "2026-01-10");
	save(f, invoice);
	line = record_new(f, "invoice_line");
	g_object_set(line, "invoice-id", venture_entity_get_id(invoice),
		"description", "Work", "quantity", 1.0, NULL);
	money_field(line, "unit-price", "100 EUR");
	save(f, line);
	g_object_set(invoice, "status", VENTURE_INVOICE_STATUS_SENT, NULL);
	save(f, invoice);
	g_assert_cmpint(account_balance_amount(f, account_id_for_code(f, "1100"), "2026-01-10T23:59:59Z"), ==, 11000);
	g_assert_cmpint(account_balance_amount(f, account_id_for_code(f, "4000"), "2026-01-10T23:59:59Z"), ==, -11000);
	save_rate(f, "EUR", "USD", 105, 100, "2026-02-01");
	payment = payment_new(f, venture_entity_get_id(invoice), "105 USD", "2026-02-01");
	save(f, payment);
	assert_status(f, invoice, "paid");
	g_assert_cmpint(account_balance_amount(f, account_id_for_code(f, "1000"), "2026-02-01T23:59:59Z"), ==, 10500);
	g_assert_cmpint(account_balance_amount(f, account_id_for_code(f, "1100"), "2026-02-01T23:59:59Z"), ==, 0);
	g_assert_cmpint(account_balance_amount(f, account_id_for_code(f, "7600"), "2026-02-01T23:59:59Z"), ==, 500);
	journals = rows(f, "journal");
	g_assert_cmpuint(journals->len, >, 0);
	for (i = 0; i < journals->len; i++)
	{
		gint state;
		g_object_get(g_ptr_array_index(journals, i), "state", &state, NULL);
		g_assert_cmpint(state, !=, VENTURE_JOURNAL_DRAFT);
		if (state == VENTURE_JOURNAL_REVERSED)
			reversed = TRUE;
	}
	g_assert_false(reversed);
	venture_test_accounting_roundtrip(f->database, f->organization_id);

}

static void
test_foreign_partial_leaves_balance(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(VentureEntity) line = NULL;
	g_autoptr(VentureEntity) payment = NULL;
	g_autoptr(GError) error = NULL;

	(void)data;
	save_rate(f, "EUR", "USD", 110, 100, "2026-01-10");
	invoice = record_new(f, "invoice");
	g_object_set(invoice, "number", "EUR-P", "company-id", f->customer_id, NULL);
	money_field(invoice, "issued-at", "2026-01-10");
	save(f, invoice);
	line = record_new(f, "invoice_line");
	g_object_set(line, "invoice-id", venture_entity_get_id(invoice),
		"description", "Work", "quantity", 1.0, NULL);
	money_field(line, "unit-price", "100 EUR");
	save(f, line);
	g_object_set(invoice, "status", VENTURE_INVOICE_STATUS_SENT, NULL);
	save(f, invoice);
	save_rate(f, "EUR", "USD", 105, 100, "2026-02-01");
	/* A receipt for another customer must not settle this invoice through
	 * the FX shortcut, and cash cannot arrive before the issue date. */
	{
		g_autoptr(VentureEntity) other = record_new(f, "company");
		g_object_set(other, "name", "Unrelated customer", NULL);
		save(f, other);
		payment = payment_new(f, venture_entity_get_id(invoice), "55 USD", "2026-02-01");
		g_object_set(payment, "customer-id", venture_entity_get_id(other), NULL);
		g_assert_false(venture_database_save(f->database, payment, NULL, &error));
		g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
		g_clear_error(&error);
		g_clear_object(&payment);
		payment = payment_new(f, venture_entity_get_id(invoice), "55 USD", "2026-01-09");
		g_assert_false(venture_database_save(f->database, payment, NULL, &error));
		g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
		g_clear_error(&error);
		g_clear_object(&payment);
	}
	/* Document-currency cash cannot clear receivables frozen in USD. */
	payment = payment_new(f, venture_entity_get_id(invoice), "50 EUR", "2026-02-01");
	g_assert_false(venture_database_save(f->database, payment, NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
	g_clear_error(&error);
	g_clear_object(&payment);
	assert_status(f, invoice, "sent");
	payment = payment_new(f, venture_entity_get_id(invoice), "55 USD", "2026-02-01");
	save(f, payment);
	assert_status(f, invoice, "partially_paid");
	g_assert_cmpint(account_balance_amount(f, account_id_for_code(f, "1000"), "2026-02-01T23:59:59Z"), ==, 5500);
	g_assert_cmpint(account_balance_amount(f, account_id_for_code(f, "1100"), "2026-02-01T23:59:59Z"), !=, 0);
	/* Excess cash must post once and remain refundable as book-currency
	 * credit, without trying to subtract document currency from that credit. */
	g_clear_object(&payment);
	payment = payment_new(f, venture_entity_get_id(invoice), "60 USD", "2026-02-02");
	save(f, payment);
	assert_status(f, invoice, "paid");
	g_assert_cmpint(account_balance_amount(f, account_id_for_code(f, "1000"), "2026-02-02T23:59:59Z"), ==, 11500);
	{
		g_autoptr(GPtrArray) credits = rows(f, "customer_credit");
		g_autoptr(VentureEntity) refund = record_new(f, "refund");
		g_assert_cmpuint(credits->len, ==, 1);
		g_assert_cmpint(amount_field(g_ptr_array_index(credits, 0), "remaining"), ==, 1000);
		g_object_set(refund, "customer-id", f->customer_id,
			"credit-id", venture_entity_get_id(g_ptr_array_index(credits, 0)), NULL);
		money_field(refund, "amount", "10 USD");
		money_field(refund, "date", "2026-02-03");
		save(f, refund);
	}
}

/* An issued "100 EUR" invoice, valued at 1.10 in USD books. */
static VentureEntity *
euro_invoice(Fixture *f, const gchar *number)
{
	VentureEntity *invoice = record_new(f, "invoice");
	g_autoptr(VentureEntity) line = record_new(f, "invoice_line");

	g_object_set(invoice, "number", number, "company-id", f->customer_id, NULL);
	money_field(invoice, "issued-at", "2026-01-10");
	save(f, invoice);
	g_object_set(line, "invoice-id", venture_entity_get_id(invoice),
		"description", "Work", "quantity", 1.0, NULL);
	money_field(line, "unit-price", "100 EUR");
	save(f, line);
	g_object_set(invoice, "status", VENTURE_INVOICE_STATUS_SENT, NULL);
	save(f, invoice);
	return invoice;
}

/* Book-currency cash that settled a foreign invoice comes back as the cash
 * it was, whether it settled exactly or left some over, in parts or whole:
 * the receivable stands at its issued value again and no exchange
 * difference is left behind. */
static void
test_foreign_refund(Fixture *f, gconstpointer data)
{
	static const struct { const gchar *cash; gint64 left_over; } cases[] = {
		{ "105 USD", 0 }, { "112 USD", 700 } };
	static const gchar *const parts[] = { "33.33 EUR", "33.33 EUR", "33.34 EUR" };
	guint c, i;

	(void)data;
	save_rate(f, "EUR", "USD", 110, 100, "2026-01-10");
	save_rate(f, "EUR", "USD", 105, 100, "2026-02-01");
	/* A later rate must not enter the refund. */
	save_rate(f, "EUR", "USD", 150, 100, "2026-02-10");
	for (c = 0; c < G_N_ELEMENTS(cases); c++)
	{
		g_autofree gchar *number = g_strdup_printf("EUR-R%u", c);
		gint64 cash = account_balance_amount(f, account_id_for_code(f, "1000"), "2026-03-31T23:59:59Z");
		gint64 owed = account_balance_amount(f, account_id_for_code(f, "1100"), "2026-03-31T23:59:59Z");
		g_autoptr(VentureEntity) invoice = euro_invoice(f, number);
		g_autoptr(VentureEntity) payment = payment_new(f, venture_entity_get_id(invoice), cases[c].cash, "2026-02-01");
		g_autoptr(GPtrArray) allocations = NULL;
		g_autoptr(GPtrArray) sales = NULL;
		gint64 allocation, gross = 0;

		save(f, payment);
		assert_status(f, invoice, "paid");
		allocations = rows(f, "payment_allocation");
		g_assert_cmpuint(allocations->len, ==, c + 1);
		allocation = venture_entity_get_id(g_ptr_array_index(allocations, 0));
		for (i = 0; i < allocations->len; i++)
			allocation = MAX(allocation, venture_entity_get_id(g_ptr_array_index(allocations, i)));
		for (i = 0; i < G_N_ELEMENTS(parts); i++)
		{
			g_autoptr(VentureEntity) refund = record_new(f, "refund");

			g_object_set(refund, "customer-id", f->customer_id, "allocation-id", allocation, NULL);
			money_field(refund, "amount", parts[i]);
			money_field(refund, "date", "2026-02-15");
			save(f, refund);
			assert_status(f, invoice, i + 1 < G_N_ELEMENTS(parts) ? "partially_paid" : "sent");
		}
		g_assert_cmpint(account_balance_amount(f, account_id_for_code(f, "1000"), "2026-03-31T23:59:59Z"),
			==, cash + cases[c].left_over);
		g_assert_cmpint(account_balance_amount(f, account_id_for_code(f, "1100"), "2026-03-31T23:59:59Z"),
			==, owed + 11000 - cases[c].left_over);
		g_assert_cmpint(account_balance_amount(f, account_id_for_code(f, "7600"), "2026-03-31T23:59:59Z"), ==, 0);
		sales = rows(f, "sale");
		for (i = 0; i < sales->len; i++)
			gross += amount_field(g_ptr_array_index(sales, i), "gross");
		g_assert_cmpint(gross, ==, 0);
		/* Nothing is left of it to refund, and it can be paid again. */
		{
			g_autoptr(VentureEntity) more = record_new(f, "refund");
			g_autoptr(VentureEntity) again = payment_new(f, venture_entity_get_id(invoice), "55 USD", "2026-02-16");
			g_autoptr(VentureEntity) rest = payment_new(f, venture_entity_get_id(invoice), "95 USD", "2026-02-17");
			g_autoptr(GError) error = NULL;

			g_object_set(more, "customer-id", f->customer_id, "allocation-id", allocation, NULL);
			money_field(more, "amount", "0.01 EUR");
			money_field(more, "date", "2026-02-15");
			g_assert_false(venture_database_save(f->database, more, NULL, &error));
			g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
			if (c + 1 < G_N_ELEMENTS(cases))
				continue;
			save(f, again);
			save(f, rest);
			assert_status(f, invoice, "paid");
			/* 150 USD came for a 110 USD receivable; the first is unpaid. */
			g_assert_cmpint(account_balance_amount(f, account_id_for_code(f, "7600"), "2026-03-31T23:59:59Z"), ==, -4000);
			g_assert_cmpint(account_balance_amount(f, account_id_for_code(f, "1100"), "2026-03-31T23:59:59Z"),
				==, 11000 - cases[c].left_over);
		}
	}
	venture_test_accounting_roundtrip(f->database, f->organization_id);
}

/* A payment that came before the invoice was emailed again is entered on its
 * own date; one that would precede other money on the invoice still is not. */
static void
test_payment_before_mail(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) invoice = invoice_new(f, "MAILED", "2026-01-10", "100 USD");
	g_autoptr(VentureEntity) payment = NULL;
	g_autoptr(VentureEntity) earlier = NULL;
	g_autoptr(GError) error = NULL;

	(void)data;
	g_assert_true(venture_settlement_service_record_mail(venture_settlement_service_get(f->database),
		VENTURE_INVOICE(invoice), NULL, &error));
	g_assert_no_error(error);
	payment = payment_new(f, venture_entity_get_id(invoice), "40 USD", "2026-01-20");
	save(f, payment);
	assert_status(f, invoice, "partially_paid");
	earlier = payment_new(f, venture_entity_get_id(invoice), "10 USD", "2026-01-15");
	g_assert_false(venture_database_save(f->database, earlier, NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
}

static void
test_deferred_mixed_terms(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) short_product = record_new(f, "product");
	g_autoptr(VentureEntity) long_product = record_new(f, "product");
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(VentureEntity) first = NULL;
	g_autoptr(VentureEntity) second = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_DEFERRAL);
	g_autoptr(GPtrArray) deferrals = NULL;

	(void)data;
	g_object_set(short_product, "name", "Short", "recognition-policy", (gint64)1,
		"recognition-months", (gint64)2, NULL);
	save(f, short_product);
	g_object_set(long_product, "name", "Long", "recognition-policy", (gint64)1,
		"recognition-months", (gint64)4, NULL);
	save(f, long_product);
	invoice = record_new(f, "invoice");
	g_object_set(invoice, "number", "DEF-MIX", "company-id", f->customer_id, NULL);
	money_field(invoice, "issued-at", "2026-01-01");
	save(f, invoice);
	first = record_new(f, "invoice_line");
	g_object_set(first, "invoice-id", venture_entity_get_id(invoice), "description", "Short",
		"quantity", 1.0, "product-id", venture_entity_get_id(short_product), NULL);
	money_field(first, "unit-price", "40 USD");
	save(f, first);
	second = record_new(f, "invoice_line");
	g_object_set(second, "invoice-id", venture_entity_get_id(invoice), "description", "Long",
		"quantity", 1.0, "product-id", venture_entity_get_id(long_product), NULL);
	money_field(second, "unit-price", "80 USD");
	save(f, second);
	g_object_set(invoice, "status", VENTURE_INVOICE_STATUS_SENT, NULL);
	save(f, invoice);
	deferrals = venture_database_find(f->database, query, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(deferrals->len, ==, 2);
	/* Voiding after one recognition period reverses posted revenue and
	 * retires future schedules, even if product policy changed meanwhile. */
	g_assert_cmpint(venture_asset_service_run_period(venture_asset_service_get(f->database),
		"2026-01", f->organization_id, FALSE, NULL, &error), ==, 2);
	g_assert_no_error(error);
	g_object_set(short_product, "recognition-policy", (gint64)0, NULL);
	save(f, short_product);
	{
		g_autoptr(GDateTime) date = venture_time_from_string("2026-02-01", NULL);
		gint64 invoice_id = venture_entity_get_id(invoice);
		g_clear_object(&invoice);
		invoice = venture_database_get(f->database, VENTURE_TYPE_INVOICE, invoice_id, &error);
		g_assert_no_error(error);
		g_assert_true(venture_settlement_service_transition(venture_settlement_service_get(f->database),
			VENTURE_INVOICE(invoice), "void", date, NULL, &error));
		g_assert_no_error(error);
	}
	assert_book_balance(f, "4000", "2026-02-02T00:00:00Z", 0);
	assert_book_balance(f, "2200", "2026-02-02T00:00:00Z", 0);
	assert_book_balance(f, "1100", "2026-02-02T00:00:00Z", 0);
	g_assert_cmpint(venture_asset_service_run_period(venture_asset_service_get(f->database),
		"2026-02", f->organization_id, FALSE, NULL, &error), ==, 0);
	g_assert_no_error(error);

}

static void
test_write_off_remaining(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(GDateTime) date = venture_time_from_string("2026-03-15", NULL);
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) journals = NULL;
	VentureActor actor;
	guint i;

	(void)data;
	actor.kind = VENTURE_ACTOR_KIND_USER;
	actor.name = "bookkeeper";
	actor.prompt = NULL;
	actor.request_id = NULL;
	actor.approved_by = NULL;
	invoice = invoice_new(f, "BADDEBT", "2026-01-10", "100 USD");
	g_assert_true(venture_settlement_service_write_off(
		venture_settlement_service_get(f->database),
		venture_entity_get_id(invoice), date, &actor, &error));
	g_assert_no_error(error);
	assert_status(f, invoice, "paid");
	g_assert_cmpint(account_balance_amount(f, account_id_for_code(f, "1100"), "2026-03-15T23:59:59Z"), ==, 0);
	g_assert_cmpint(account_balance_amount(f, account_id_for_code(f, "4000"), "2026-03-15T23:59:59Z"), ==, -10000);
	g_assert_cmpint(account_balance_amount(f, account_id_for_code(f, "6800"), "2026-03-15T23:59:59Z"), ==, 10000);
	g_assert_cmpint(account_balance_amount(f, account_id_for_code(f, "1000"), "2026-03-15T23:59:59Z"), ==, 0);
	journals = rows(f, "journal");
	g_assert_cmpuint(journals->len, >=, 2);
	for (i = 0; i < journals->len; i++)
	{
		gint state;
		g_object_get(g_ptr_array_index(journals, i), "state", &state, NULL);
		g_assert_cmpint(state, !=, VENTURE_JOURNAL_DRAFT);
	}
}

static void
test_batch_approval(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) invoice = NULL, payment = NULL, allocation = NULL;
	g_autoptr(VentureAccountingApprovalRule) rule = venture_accounting_approval_rule_new();
	g_autoptr(VentureAccountingApprovalRule) post_rule = venture_accounting_approval_rule_new();
	g_autoptr(GPtrArray) allocations = g_ptr_array_new_with_free_func(g_object_unref);
	VentureActor actor;
	(void)data;
	invoice = invoice_new(f, "APPROVE-BATCH", "2026-08-10", "100 USD");
	g_object_set(rule, "organization-id", f->organization_id, "action", "pay", "require-second-actor", TRUE, NULL);
	save(f, VENTURE_ENTITY(rule));
	g_object_set(post_rule, "organization-id", f->organization_id, "action", "post", "require-second-actor", TRUE, NULL);
	save(f, VENTURE_ENTITY(post_rule));
	payment = payment_new(f, 0, "100 USD", "2026-08-11");
	allocation = allocation_new(f, 0, 0, venture_entity_get_id(invoice), "100 USD", "2026-08-11");
	g_ptr_array_add(allocations, g_object_ref(allocation));
	actor.kind = VENTURE_ACTOR_KIND_USER;
	actor.name = "alice";
	actor.prompt = NULL;
	actor.request_id = NULL;
	actor.approved_by = NULL;
	g_assert_false(venture_settlement_service_apply_payment(venture_settlement_service_get(f->database),
		VENTURE_PAYMENT(payment), allocations, &actor, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED);
	g_clear_error(&error);
	/* The approved intent includes amount and explicit allocations, even
	 * though payment.invoice-id is zero. */
	actor.name = "bob";
	g_assert_true(venture_entity_set_field_from_string(payment, "amount", "50 USD", &error));
	g_assert_true(venture_entity_set_field_from_string(allocation, "amount", "50 USD", &error));
	g_assert_false(venture_settlement_service_apply_payment(venture_settlement_service_get(f->database),
		VENTURE_PAYMENT(payment), allocations, &actor, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED);
	g_clear_error(&error);
	g_assert_true(venture_entity_set_field_from_string(payment, "amount", "100 USD", &error));
	g_assert_true(venture_entity_set_field_from_string(allocation, "amount", "100 USD", &error));
	g_assert_true(venture_settlement_service_apply_payment(venture_settlement_service_get(f->database),
		VENTURE_PAYMENT(payment), allocations, &actor, &error));
	g_assert_no_error(error);
	assert_status(f, invoice, "paid");
}

/* Source commands need consent before issue events obtain database IDs; a
 * second actor must approve the same command without replaying any writes. */
static void
test_whole_issue_approval(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) invoice = record_new(f, "invoice");
	g_autoptr(VentureEntity) line = record_new(f, "invoice_line");
	g_autoptr(VentureEntity) rule = record_new(f, "accounting_approval_rule");
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) evidence = NULL;
	g_autoptr(GDateTime) date = venture_time_from_string("2026-08-12", NULL);
	VentureActor actor;
	(void)data;
	g_object_set(invoice, "number", "WHOLE-ISSUE", "company-id", f->customer_id, NULL);
	money_field(invoice, "issued-at", "2026-08-10");
	save(f, invoice);
	g_object_set(line, "invoice-id", venture_entity_get_id(invoice), "description", "Service", "quantity", 1.0, NULL);
	money_field(line, "unit-price", "100 USD");
	save(f, line);
	g_object_set(rule, "action", "post", "require-second-actor", TRUE, NULL);
	save(f, rule);
	actor.kind = VENTURE_ACTOR_KIND_USER;
	actor.name = "alice";
	actor.prompt = NULL;
	actor.request_id = NULL;
	actor.approved_by = NULL;
	g_object_set(invoice, "status", VENTURE_INVOICE_STATUS_SENT, NULL);
	g_assert_false(venture_database_save(f->database, invoice, &actor, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED);
	g_clear_error(&error);
	assert_status(f, invoice, "draft");
	evidence = rows(f, "invoice_event");
	g_assert_cmpuint(evidence->len, ==, 0);
	g_clear_pointer(&evidence, g_ptr_array_unref);
	evidence = rows(f, "journal");
	g_assert_cmpuint(evidence->len, ==, 0);
	g_clear_pointer(&evidence, g_ptr_array_unref);
	evidence = rows(f, "accounting_approval");
	g_assert_cmpuint(evidence->len, ==, 1);
	actor.name = "bob";
	g_assert_true(venture_database_save(f->database, invoice, &actor, &error));
	g_assert_no_error(error);
	assert_status(f, invoice, "sent");
	/* Void is a separate business command, approved once for its reversal. */
	actor.name = "alice";
	g_assert_false(venture_settlement_service_transition(venture_settlement_service_get(f->database),
		VENTURE_INVOICE(invoice), "void", date, &actor, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED);
	g_clear_error(&error);
	assert_status(f, invoice, "sent");
	actor.name = "bob";
	g_assert_true(venture_settlement_service_transition(venture_settlement_service_get(f->database),
		VENTURE_INVOICE(invoice), "void", date, &actor, &error));
	g_assert_no_error(error);
	assert_status(f, invoice, "void");
	g_clear_pointer(&evidence, g_ptr_array_unref);
	evidence = rows(f, "accounting_approval");
	g_assert_cmpuint(evidence->len, ==, 2);
}

/* Same boundary as payables. venture_time_now() is the UTC clock. Near the
 * end of a UTC day the payment is 23:59:40Z; earlier it is a few seconds
 * ago, which is the same case once the business date has rolled ahead of
 * UTC and that day's encoded midnight is still later than the payment. */
static GDateTime *
boundary_instant(GDateTime *now)
{
	g_autoptr(GTimeZone) utc = NULL;
	g_autoptr(GDateTime) pre = NULL;

	utc = g_time_zone_new_utc();
	pre = g_date_time_new(utc, g_date_time_get_year(now), g_date_time_get_month(now),
		g_date_time_get_day_of_month(now), 23, 59, 40.0);
	g_assert_nonnull(pre);
	if (g_date_time_compare(pre, now) > 0)
		return g_date_time_add_seconds(now, -5);
	return g_steal_pointer(&pre);
}

static VentureEntity *
issue_on(Fixture *f, const gchar *number, const gchar *issued)
{
	return invoice_new(f, number, issued, "100 USD");
}

static void
recv_pay(Fixture *f, VentureEntity *invoice, GDateTime *when, gboolean accept, const gchar *fragment)
{
	g_autoptr(VentureEntity) payment = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *stamp = NULL;
	gboolean ok;

	stamp = g_date_time_format(when, "%Y-%m-%dT%H:%M:%SZ");
	g_assert_nonnull(stamp);
	payment = payment_new(f, venture_entity_get_id(invoice), "10 USD", stamp);
	ok = venture_database_save(f->database, payment, NULL, &error);
	if (accept)
	{
		g_assert_no_error(error);
		g_assert_true(ok);
		return;
	}
	g_assert_false(ok);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
	g_assert_nonnull(error->message);
	g_assert_nonnull(strstr(error->message, fragment));
	g_test_message("refused: %s", error->message);
}

/*
 * An invoice sent at a time of day takes a receipt dated that day (VENTURE
 * #964). The client's date and the form's midnight in the business zone both
 * name the day; the day before is still refused, and so is a real time of day
 * before the invoice went out. A payment naming no customer is a validation
 * error: the lookup that found nothing set no error, and the form answered 500.
 */
static void
test_same_day_as_sent(Fixture *f, gconstpointer data)
{
	static const struct { const gchar *zone, *sent, *day, *midnight, *before, *before_midnight; } cases[] = {
		{ "America/New_York", "2026-01-10T15:00:00Z", "2026-01-10",
		  "2026-01-10T05:00:00Z", "2026-01-09", "2026-01-09T05:00:00Z" },
		/* Nine in the evening in New York is the next day in UTC. */
		{ "America/New_York", "2026-01-11T02:00:00Z", "2026-01-10",
		  "2026-01-10T05:00:00Z", "2026-01-09", "2026-01-09T05:00:00Z" },
		/* Eight in the morning in Kiritimati is the day before in UTC. */
		{ "Pacific/Kiritimati", "2026-01-09T18:00:00Z", "2026-01-10",
		  "2026-01-09T10:00:00Z", "2026-01-09", "2026-01-08T10:00:00Z" },
		{ "UTC", "2026-01-10T15:00:00Z", "2026-01-10",
		  "2026-01-10T00:00:00.000Z", "2026-01-09", "2026-01-09T00:00:00.000Z" }
	};
	gsize i;

	(void)data;
	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autofree gchar *number = g_strdup_printf("SAME-%" G_GSIZE_FORMAT, i);
		g_autoptr(VentureEntity) invoice = NULL;
		g_autoptr(VentureEntity) plain = NULL;
		g_autoptr(VentureEntity) form = NULL;
		g_autoptr(VentureEntity) deposit = NULL;
		g_autoptr(VentureEntity) allocation = NULL;
		const gchar *early[2];
		gsize j;

		g_object_set(f->config, "locale-timezone", cases[i].zone, NULL);
		invoice = issue_on(f, number, cases[i].sent);
		early[0] = cases[i].before;
		early[1] = cases[i].before_midnight;
		for (j = 0; j < G_N_ELEMENTS(early); j++)
		{
			g_autoptr(VentureEntity) payment = payment_new(f, venture_entity_get_id(invoice), "10 USD", early[j]);
			g_autoptr(GError) error = NULL;

			g_assert_false(venture_database_save(f->database, payment, NULL, &error));
			g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
			g_assert_nonnull(strstr(error->message, "must not precede the source event"));
		}
		plain = payment_new(f, venture_entity_get_id(invoice), "30 USD", cases[i].day);
		save(f, plain);
		form = payment_new(f, venture_entity_get_id(invoice), "30 USD", cases[i].midnight);
		save(f, form);
		assert_status(f, invoice, "partially_paid");
		deposit = payment_new(f, 0, "40 USD", cases[i].day);
		save(f, deposit);
		allocation = allocation_new(f, venture_entity_get_id(deposit), 0,
			venture_entity_get_id(invoice), "40 USD", cases[i].day);
		save(f, allocation);
		assert_status(f, invoice, "paid");
	}

	{
		g_autoptr(VentureEntity) invoice = issue_on(f, "SAME-NOBODY", "2026-01-10");
		g_autoptr(VentureEntity) payment = payment_new(f, venture_entity_get_id(invoice), "10 USD", "2026-01-10");
		g_autoptr(GError) error = NULL;

		g_object_set(payment, "customer-id", (gint64)0, NULL);
		g_assert_false(venture_database_save(f->database, payment, NULL, &error));
		g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
		g_assert_nonnull(strstr(error->message, "Choose the customer"));
	}
}

static void
test_midnight_boundary(Fixture *f, gconstpointer data)
{
	static const gchar *const zones[] = {
		"America/New_York", "Europe/Berlin", "Pacific/Kiritimati"
	};
	g_autoptr(GDateTime) now = venture_time_now();
	g_autoptr(GDateTime) boundary = NULL;
	g_autoptr(GDateTime) ahead = NULL;
	g_autoptr(GTimeZone) utc = NULL;
	g_autoptr(GDateTime) midnight = NULL;
	gsize i;

	(void)data;
	g_assert_nonnull(now);
	boundary = boundary_instant(now);
	ahead = g_date_time_add_seconds(now, 120);
	g_assert_nonnull(boundary);
	g_assert_nonnull(ahead);
	g_assert_false(venture_time_is_calendar_date(boundary));

	/* 10:00 still precedes a 15:00 issue stored as a real timestamp. */
	{
		g_autoptr(GDateTime) ten = venture_time_from_string("2026-01-15T10:00:00Z", NULL);
		g_autoptr(VentureEntity) invoice = NULL;

		g_assert_nonnull(ten);
		g_object_set(f->config, "locale-timezone", "America/New_York", NULL);
		invoice = issue_on(f, "MID-ORDER", "2026-01-15T15:00:00Z");
		recv_pay(f, invoice, ten, FALSE, "must not precede the source event");
	}

	for (i = 0; i < G_N_ELEMENTS(zones); i++)
	{
		g_autoptr(VentureEntity) invoice = NULL;
		g_autoptr(GDateTime) today = NULL;
		g_autofree gchar *day = NULL;
		g_autofree gchar *number = g_strdup_printf("MID-%" G_GSIZE_FORMAT, i);

		g_object_set(f->config, "locale-timezone", zones[i], NULL);
		today = venture_settlement_service_today(venture_settlement_service_get(f->database));
		g_assert_nonnull(today);
		day = g_date_time_format(today, "%Y-%m-%d");
		invoice = issue_on(f, number, day);
		recv_pay(f, invoice, boundary, TRUE, NULL);
		recv_pay(f, invoice, ahead, FALSE, "A financial event cannot be dated in the future");
	}

	utc = g_time_zone_new_utc();
	midnight = g_date_time_new(utc, g_date_time_get_year(now), g_date_time_get_month(now),
		g_date_time_get_day_of_month(now), 0, 0, 0.0);
	g_assert_nonnull(midnight);
	if (g_date_time_compare(midnight, now) < 0)
	{
		g_autoptr(GDateTime) today = NULL;
		g_autoptr(VentureEntity) invoice = NULL;
		g_autofree gchar *day = NULL;

		g_object_set(f->config, "locale-timezone", "America/New_York", NULL);
		today = venture_settlement_service_today(venture_settlement_service_get(f->database));
		if (g_date_time_compare(midnight, today) > 0)
		{
			day = g_date_time_format(today, "%Y-%m-%d");
			invoice = issue_on(f, "MID-TRUNC", day);
			recv_pay(f, invoice, midnight, FALSE, "A financial event cannot be dated in the future");
		}
	}
}

/* Where Fedora's libfaketime package puts the preload library. */
#define FAKETIME_LIBRARY "/usr/lib64/libfaketime.so.1"

/* recv_pay() with the date exactly as a client spelled it. */
static void
recv_pay_text(Fixture *f, VentureEntity *invoice, const gchar *date, gboolean accept, const gchar *fragment)
{
	g_autoptr(VentureEntity) payment = NULL;
	g_autoptr(GError) error = NULL;
	gboolean ok;

	payment = payment_new(f, venture_entity_get_id(invoice), "10 USD", date);
	ok = venture_database_save(f->database, payment, NULL, &error);
	if (accept)
	{
		g_assert_no_error(error);
		g_assert_true(ok);
		return;
	}
	g_assert_false(ok);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
	g_test_message("refused %s: %s", date, error->message);
	g_assert_nonnull(strstr(error->message, fragment));
}

/*
 * VENTURE #80 on the receivables side: at the first second of the UTC day D,
 * with the business zone in New York (still D - 1), the instant at midnight
 * UTC spelled as an instant is a receipt from a moment ago and is accepted;
 * "DT00:00:00Z", VENTURE's spelling of the calendar date D, is tomorrow and
 * is refused with a message naming the instant's spelling. The clock is
 * faked by rerunning the test under libfaketime, as in test-payables.
 */
static void
test_midnight_instant(Fixture *f, gconstpointer data)
{
	g_autoptr(GDateTime) now = NULL;
	g_autoptr(GDateTime) today = NULL;
	g_autoptr(VentureEntity) invoice = NULL;
	g_autofree gchar *day = NULL;
	g_autofree gchar *business_day = NULL;
	g_autofree gchar *fraction = NULL;
	g_autofree gchar *offset = NULL;
	g_autofree gchar *canonical = NULL;

	(void)data;
	if (!g_test_subprocess())
	{
		g_auto(GStrv) envp = NULL;
		g_autofree gchar *start = NULL;

		if (!g_file_test(FAKETIME_LIBRARY, G_FILE_TEST_EXISTS))
		{
			g_test_skip("libfaketime is not installed (" FAKETIME_LIBRARY ")");
			return;
		}
		now = venture_time_now();
		start = g_date_time_format(now, "@%Y-%m-%d 00:00:00");
		envp = g_get_environ();
		envp = g_environ_setenv(envp, "LD_PRELOAD", FAKETIME_LIBRARY, TRUE);
		envp = g_environ_setenv(envp, "FAKETIME", start, TRUE);
		envp = g_environ_setenv(envp, "TZ", "UTC", TRUE);
		envp = g_environ_setenv(envp, "FAKETIME_DONT_FAKE_MONOTONIC", "1", TRUE);
		g_test_trap_subprocess_with_envp(NULL, (const gchar * const *)envp, 0,
			G_TEST_SUBPROCESS_INHERIT_STDOUT | G_TEST_SUBPROCESS_INHERIT_STDERR);
		g_test_trap_assert_passed();
		return;
	}

	now = venture_time_now();
	g_assert_cmpint(g_date_time_get_hour(now), ==, 0);
	g_assert_cmpint(g_date_time_get_minute(now), ==, 0);
	g_assert_cmpint(g_date_time_get_second(now), <, 30);
	day = g_date_time_format(now, "%Y-%m-%d");
	fraction = g_strconcat(day, "T00:00:00.000Z", NULL);
	offset = g_strconcat(day, "T00:00:00+00:00", NULL);
	canonical = g_strconcat(day, "T00:00:00Z", NULL);

	g_object_set(f->config, "locale-timezone", "America/New_York", NULL);
	today = venture_settlement_service_today(venture_settlement_service_get(f->database));
	business_day = g_date_time_format(today, "%Y-%m-%d");
	g_assert_cmpstr(business_day, !=, day);
	invoice = issue_on(f, "MID-INSTANT", business_day);
	recv_pay_text(f, invoice, fraction, TRUE, NULL);
	recv_pay_text(f, invoice, offset, TRUE, NULL);
	recv_pay_text(f, invoice, canonical, FALSE, "is a calendar date after today's business date");
	recv_pay_text(f, invoice, canonical, FALSE, fraction);
	/* A date typed without a time is the same calendar date, and the same
	 * refusal. */
	recv_pay_text(f, invoice, day, FALSE, "A financial event cannot be dated in the future");
}

/* The amounts of an invoice's plan parts: asked, paid, remaining. */
static void
assert_part(GPtrArray *parts, guint index, gint64 asked, gint64 paid, gint64 remaining)
{
	VenturePaymentPlanPart *part = g_ptr_array_index(parts, index);

	g_assert_cmpint(part->amount->amount, ==, asked);
	g_assert_cmpint(part->paid->amount, ==, paid);
	g_assert_cmpint(part->remaining->amount, ==, remaining);
}

/*
 * VENTURE #663: an invoice paid in three parts. Partial payments and split
 * receipts already worked; a plan -- each part's amount and due date, what
 * it still owes -- did not exist. The parts add up to the balance to the
 * cent (the last takes the odd cent), payments cover them in order, and a
 * plan never touches the books: the invoice's balance stays the one truth.
 */
static void
test_payment_plan(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(VentureEntity) payment = NULL;
	g_autoptr(VentureEntity) foreign = NULL;
	g_autoptr(GPtrArray) made = NULL;
	g_autoptr(GPtrArray) parts = NULL;
	g_autoptr(GDateTime) first = g_date_time_new_utc(2026, 3, 1, 0, 0, 0);
	g_autoptr(VentureMoney) balance = NULL;
	g_autoptr(GError) error = NULL;
	gint64 total = 0;
	guint i;

	(void)data;
	invoice = invoice_new(f, "INV-PLAN", "2026-02-01", "100.01 USD");
	g_assert_null(venture_payment_plan_create(f->database, invoice, 1, first, 30, NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
	g_clear_error(&error);

	made = venture_payment_plan_create(f->database, invoice, 3, first, 30, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(made->len, ==, 3);
	parts = venture_payment_plan_parts(f->database, venture_entity_get_id(invoice), &error);
	g_assert_no_error(error);
	assert_part(parts, 0, 3333, 0, 3333);
	assert_part(parts, 1, 3333, 0, 3333);
	assert_part(parts, 2, 3335, 0, 3335);
	for (i = 0; i < parts->len; i++)
		total += ((VenturePaymentPlanPart *)g_ptr_array_index(parts, i))->amount->amount;
	g_assert_cmpint(total, ==, 10001);

	/* One plan per invoice; a part in another currency is refused. */
	g_assert_null(venture_payment_plan_create(f->database, invoice, 2, first, 30, NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
	g_clear_error(&error);
	foreign = record_new(f, "invoice_installment");
	g_object_set(foreign, "invoice-id", venture_entity_get_id(invoice), "position", (gint64)4, "due-at", first, NULL);
	money_field(foreign, "amount", "10 EUR");
	g_assert_false(venture_database_save(f->database, foreign, NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
	g_clear_error(&error);

	/* 40.00 paid: the first part is covered, the second partly. */
	payment = payment_new(f, venture_entity_get_id(invoice), "40.00 USD", "2026-03-02");
	save(f, payment);
	g_clear_pointer(&parts, g_ptr_array_unref);
	parts = venture_payment_plan_parts(f->database, venture_entity_get_id(invoice), &error);
	g_assert_no_error(error);
	assert_part(parts, 0, 3333, 3333, 0);
	assert_part(parts, 1, 3333, 667, 2666);
	assert_part(parts, 2, 3335, 0, 3335);

	/* The books are untouched: the balance is still the invoice's own. */
	balance = venture_settlement_service_invoice_balance(venture_settlement_service_get(f->database),
		venture_entity_get_id(invoice), NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpint(balance->amount, ==, 6001);
}

/*
 * Each part still owed is reminded once a day from three days before it
 * falls due; a part the payments covered is not.
 */
static void
test_payment_plan_reminders(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(VentureEntity) customer = NULL;
	g_autoptr(VentureEntity) payment = NULL;
	g_autoptr(GPtrArray) made = NULL;
	g_autoptr(GDateTime) first = g_date_time_new_utc(2026, 3, 10, 0, 0, 0);
	g_autoptr(GDateTime) before = g_date_time_new_utc(2026, 3, 8, 9, 0, 0);
	g_autoptr(GDateTime) next_day = g_date_time_new_utc(2026, 3, 9, 9, 0, 0);
	g_autoptr(GError) error = NULL;
	guint queued = 99;

	(void)data;
	customer = venture_database_get(f->database, VENTURE_TYPE_COMPANY, f->customer_id, &error);
	g_assert_no_error(error);
	g_object_set(customer, "email", "payer@example.test", NULL);
	save(f, customer);
	invoice = invoice_new(f, "INV-PARTS", "2026-02-01", "90 USD");
	made = venture_payment_plan_create(f->database, invoice, 3, first, 30, NULL, &error);
	g_assert_no_error(error);

	/* Two days before the first part: only it is reminded. */
	g_assert_true(venture_payment_plan_remind_due(f->database, f->organization_id, before, TRUE, NULL, &queued, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(queued, ==, 1);
	g_assert_cmpuint(rows(f, "mail_message")->len, ==, 0);
	g_assert_true(venture_payment_plan_remind_due(f->database, f->organization_id, before, FALSE, NULL, &queued, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(queued, ==, 1);
	g_assert_cmpuint(rows(f, "mail_message")->len, ==, 1);
	/* Once a day. */
	g_assert_true(venture_payment_plan_remind_due(f->database, f->organization_id, before, FALSE, NULL, &queued, &error));
	g_assert_cmpuint(queued, ==, 0);

	/* Paid in full, the first part asks for nothing the next day. */
	payment = payment_new(f, venture_entity_get_id(invoice), "30 USD", "2026-03-08");
	save(f, payment);
	g_assert_true(venture_payment_plan_remind_due(f->database, f->organization_id, next_day, FALSE, NULL, &queued, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(queued, ==, 0);
}

/* A transactions report run with @options (JSON object text). */
static VentureReportResult *
transactions_run(Fixture *f, const gchar *options_json, GError **error)
{
	g_autoptr(JsonNode) options = venture_json_parse(options_json, NULL);
	VentureReport *report = venture_report_registry_lookup(venture_context_get_report_registry(f->context), "transactions");

	g_assert_nonnull(report);
	return venture_report_generate(report, f->context, NULL, json_node_get_object(options), error);
}

/*
 * VENTURE #662: every money movement in one list. Payments, refunds,
 * expenses, bill payments and bank lines were five pages; the report reads
 * them all, newest first, money in positive and money out negative, with
 * who recorded each, one net figure per currency, and the filters the page
 * offers.
 */
static void
test_transactions_report(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(VentureEntity) early = NULL;
	g_autoptr(VentureEntity) late = NULL;
	g_autoptr(VentureEntity) expense = NULL;
	g_autoptr(VentureReportResult) all = NULL;
	g_autoptr(VentureReportResult) only = NULL;
	g_autoptr(VentureReportResult) searched = NULL;
	g_autoptr(JsonNode) json = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	gchar *first_kind;

	(void)data;
	invoice = invoice_new(f, "INV-TX", "2026-01-05", "300 USD");
	early = payment_new(f, venture_entity_get_id(invoice), "100 USD", "2026-01-10");
	save(f, early);
	late = payment_new(f, venture_entity_get_id(invoice), "50 USD", "2026-01-20");
	save(f, late);
	expense = record_new(f, "expense");
	g_object_set(expense, "description", "Printer paper", "vendor", "Paper Co", NULL);
	money_field(expense, "amount", "20 USD");
	money_field(expense, "occurred-at", "2026-01-15");
	save(f, expense);

	all = transactions_run(f, "{}", &error);
	g_assert_no_error(error);
	g_assert_cmpuint(venture_report_result_get_row_count(all), ==, 3);
	/* Newest first: the late payment, the expense, the early payment. */
	first_kind = venture_report_result_format_cell(all, 0, "kind");
	g_assert_cmpstr(first_kind, ==, "payment");
	g_free(first_kind);
	json = venture_report_result_to_json(all);
	text = venture_json_to_string(json, FALSE);
	g_assert_nonnull(strstr(text, "Paper Co"));
	g_assert_nonnull(strstr(text, "net_USD"));
	/* 100 + 50 in, 20 out: 130.00 net. */
	g_assert_nonnull(strstr(text, "13000"));

	only = transactions_run(f, "{\"kind\": \"expense\"}", &error);
	g_assert_no_error(error);
	g_assert_cmpuint(venture_report_result_get_row_count(only), ==, 1);
	searched = transactions_run(f, "{\"filter\": \"paper\"}", &error);
	g_assert_no_error(error);
	g_assert_cmpuint(venture_report_result_get_row_count(searched), ==, 1);

	/* "all" is no date filter: the rows an open list has. */
	{
		g_autoptr(VentureDateRange) range = venture_date_range_new_all_time();
		g_autoptr(VentureReportResult) every = venture_report_generate(venture_report_registry_lookup(
			venture_context_get_report_registry(f->context), "transactions"), f->context, range, NULL, &error);
		g_assert_no_error(error);
		g_assert_cmpuint(venture_report_result_get_row_count(every), ==, 3);
	}

	g_assert_null(transactions_run(f, "{\"kind\": \"wire\"}", &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT);
}

int
main(int argc, char **argv)
{
	static const gchar *const refusals[] = {
		"over-allocation", "two-sources", "no-source", "over-refund", "refund-two-sources", "frozen-line",
		"credit-kind", "zero-credit", "insert-paid", "early-payment", "wrong-customer", "wrong-organization", NULL
	};
	static const gchar *const operations[] = { "credit", "allocation", "refund", "void", NULL };
	guint i;

	g_test_init(&argc, &argv, NULL);
#define ADD(name, function) g_test_add("/receivables/" name, Fixture, NULL, set_up, function, tear_down)
	ADD("records", test_records);
	ADD("tax-issue-receipt", test_tax_issue_receipt);
	ADD("tax-exempt-nonprofit", test_tax_exempt_nonprofit);
	ADD("tax-void-credit", test_tax_void_credit);
	ADD("tax-correction-skips-void", test_tax_correction_skips_void);
	ADD("tax-code-liability", test_tax_code_liability);
	ADD("foreign-currency-fx", test_foreign_currency_fx);
	ADD("foreign-refund", test_foreign_refund);
	ADD("payment-before-mail", test_payment_before_mail);
	ADD("foreign-partial", test_foreign_partial_leaves_balance);
	ADD("deferred-mixed-terms", test_deferred_mixed_terms);
	ADD("write-off-remaining", test_write_off_remaining);
	ADD("accounting-cycle", test_accounting_cycle);
	ADD("module-off-invoice", test_module_off_invoice);
	ADD("statement-options", test_statement_options);
	ADD("open-invoices-report", test_open_invoices_report);
	ADD("open-invoices-bound", test_open_invoices_bound);
	ADD("direct-paid-refused", test_direct_paid_refused);
	ADD("partial-full", test_partial_full);
	ADD("atomic-failure", test_atomic_failure);
	ADD("issue-cutoff", test_issue_cutoff);
	ADD("aging-month-end", test_aging_month_end);
	ADD("historical-payment", test_historical_payment);
	ADD("deposit-allocations-refund", test_deposit_allocations_refund);
	ADD("credit-note", test_credit_note);
	ADD("duplicate", test_duplicate);
	ADD("ledger-batches", test_ledger_batches);
	ADD("transition-veto", test_transition_veto);
	ADD("direct-reopen-refused", test_direct_reopen_refused);
	g_test_add("/receivables/service-reopen-refused", Fixture, "service",
		set_up, test_direct_reopen_refused, tear_down);
	ADD("transition-freezes-invoice", test_transition_freezes_invoice);
	ADD("batch", test_batch);
	g_test_add("/receivables/batch-rollback", Fixture, "fail", set_up, test_batch, tear_down);
	ADD("plugin-state", test_plugin_state);
	ADD("deferred-revenue", test_deferred_revenue);
	ADD("backdated-allocation", test_backdated_allocation);
	ADD("delete-cannot-set-paid", test_delete_cannot_set_paid);
	ADD("transition-cannot-edit-issued", test_transition_cannot_edit_issued);
	ADD("statement", test_statement);
	ADD("docs", test_docs);
	ADD("surfaces", test_surfaces);
	ADD("module-switch", test_module_switch);
	ADD("immutable-history", test_immutable_history);
	ADD("external-id-per-organization", test_external_id_per_organization);
	ADD("midnight-boundary", test_midnight_boundary);
	ADD("same-day-as-sent", test_same_day_as_sent);
	ADD("midnight-instant", test_midnight_instant);
	for (i = 0; refusals[i] != NULL; i++)
	{
		g_autofree gchar *path = NULL;

		path = g_strconcat("/receivables/refuse/", refusals[i], NULL);
		g_test_add(path, Fixture, refusals[i], set_up, test_refusals, tear_down);
	}
	for (i = 0; operations[i] != NULL; i++)
	{
		g_autofree gchar *path = NULL;

		path = g_strconcat("/receivables/rollback/", operations[i], NULL);
		g_test_add(path, Fixture, operations[i], set_up, test_operation_rollback, tear_down);
	}
	g_test_add("/receivables/payment-plan", Fixture, NULL, set_up, test_payment_plan, tear_down);
	g_test_add("/receivables/transactions-report", Fixture, NULL, set_up, test_transactions_report, tear_down);
	g_test_add("/receivables/payment-plan-reminders", Fixture, NULL, set_up, test_payment_plan_reminders, tear_down);
	g_test_add("/receivables/zero", Fixture, "0 USD", set_up, test_invalid_amount, tear_down);
	g_test_add("/receivables/negative", Fixture, "-10 USD", set_up, test_invalid_amount, tear_down);
	g_test_add("/receivables/wrong-currency", Fixture, "100 EUR", set_up, test_invalid_amount, tear_down);
	ADD("batch-approval", test_batch_approval);
	ADD("whole-issue-approval", test_whole_issue_approval);
#undef ADD
	return g_test_run();
}
