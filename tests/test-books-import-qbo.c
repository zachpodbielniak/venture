/*
 * test-books-import-qbo.c - A QuickBooks Online history, replayed and
 * reconciled (VENTURE #655).
 *
 * tests/fixtures/qbo/company.json is a recorded set of Accounting API
 * answers for an invented company: a chart with Undeposited Funds and an
 * account number, two customers and two vendors, paid, part-paid and
 * voided invoices (one with a discount line), a sales receipt with no
 * customer, a payment that waits in Undeposited Funds until a bank deposit
 * moves it, an owner's deposit, bills with tax, a bill payment by check,
 * expenses (one with two lines and tax), a transfer, a journal entry, an
 * open credit memo, an estimate (which has no home), and the trial
 * balance and aging reports QuickBooks gives for 2025-03-31.
 *
 * The books those answers describe were worked out by hand; the test holds
 * the import to them, and the reconcile step to QuickBooks' own reports.
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <venture.h>
#include <libsoup/soup.h>
#include <stdio.h>
#include <string.h>
#include "books-import/venture-books-import-quickbooks.h"
#include "venture-test-util.h"
#include "venture-test-accounting.h"
#include "venture-test-fiber.h"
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
	f->db = venture_test_accounting_database(&error);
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
	venture_test_accounting_database_cleanup(f->db);
	g_clear_object(&f->db);
	g_clear_object(&f->config);
}

/* The recorded company, with @edit applied to its text first (NULL: as
 * recorded). */
static JsonObject *
manifest_editing(const gchar *from, const gchar *to)
{
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	JsonObject *manifest = json_object_new();
	JsonArray *opening = json_array_new();
	JsonObject *row;
	g_assert_true(g_file_get_contents("tests/fixtures/qbo/company.json", &text, NULL, &error));
	g_assert_no_error(error);
	if (from != NULL)
	{
		gchar *at = strstr(text, from);
		g_autoptr(GString) edited = g_string_new(NULL);
		g_assert_nonnull(at);
		g_string_append_len(edited, text, at - text);
		g_string_append(edited, to);
		g_string_append(edited, at + strlen(from));
		g_free(text);
		text = g_string_free(g_steal_pointer(&edited), FALSE);
	}
	g_assert_true(json_parser_load_from_data(parser, text, -1, &error));
	g_assert_no_error(error);
	json_object_set_string_member(manifest, "source", "quickbooks_online");
	json_object_set_string_member(manifest, "start", "2025-01-01");
	json_object_set_string_member(manifest, "export_date", "2025-03-31");
	json_object_set_string_member(manifest, "currency", "USD");
	json_object_set_member(manifest, "quickbooks", json_node_copy(json_parser_get_root(parser)));
	row = json_object_new();
	json_object_set_string_member(row, "account", "Checking");
	json_object_set_string_member(row, "debit", "250.00");
	json_array_add_object_element(opening, row);
	row = json_object_new();
	json_object_set_string_member(row, "account", "Opening Balance Adjustments");
	json_object_set_string_member(row, "credit", "250.00");
	json_array_add_object_element(opening, row);
	json_object_set_array_member(manifest, "opening", opening);
	return manifest;
}

static VentureBooksImportService *
service(Fixture *f)
{
	return venture_books_import_service_get(f->db);
}

static VentureBooksImport *
preview_of(Fixture *f, JsonObject *manifest)
{
	g_autoptr(GError) error = NULL;
	VentureEntity *batch = venture_books_import_service_preview(service(f), f->org, manifest, NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(batch);
	return VENTURE_BOOKS_IMPORT(batch);
}

static gchar *
report(Fixture *f, VentureBooksImport *batch)
{
	g_autoptr(VentureEntity) stored = venture_database_get(f->db, VENTURE_TYPE_BOOKS_IMPORT,
		venture_entity_get_id(VENTURE_ENTITY(batch)), NULL);
	gchar *text = NULL;
	g_object_get(stored, "report", &text, NULL);
	return text;
}

static void
import(Fixture *f, VentureBooksImport *batch)
{
	g_autoptr(GError) error = NULL;
	gboolean ok = venture_books_import_service_import(service(f), batch, NULL, &error);
	if (!ok)
	{
		g_autofree gchar *text = report(f, batch);
		g_test_message("%s", text != NULL ? text : "");
	}
	g_assert_no_error(error);
	g_assert_true(ok);
}

/* The importer matches the starter chart ignoring case. */
static gint64
account_named(Fixture *f, const gchar *name)
{
	g_autoptr(VentureQuery) q = venture_query_new(VENTURE_TYPE_ACCOUNT);
	g_autoptr(GPtrArray) found = NULL;
	g_autofree gchar *wanted = g_utf8_casefold(name, -1);
	gint64 id = 0;
	guint i, matches = 0;
	venture_query_set_organization(q, f->org);
	venture_query_set_limit(q, 0);
	found = venture_database_find(f->db, q, NULL);
	for (i = 0; i < found->len; i++)
	{
		g_autofree gchar *candidate = NULL;
		g_autofree gchar *folded = NULL;
		g_object_get(g_ptr_array_index(found, i), "name", &candidate, NULL);
		folded = g_utf8_casefold(candidate != NULL ? candidate : "", -1);
		if (g_strcmp0(folded, wanted) == 0)
		{
			id = venture_entity_get_id(g_ptr_array_index(found, i));
			matches++;
		}
	}
	g_assert_cmpuint(matches, ==, 1);
	return id;
}

static gint64
account_coded(Fixture *f, const gchar *code)
{
	g_autoptr(VentureQuery) q = venture_query_new(VENTURE_TYPE_ACCOUNT);
	g_autoptr(GPtrArray) found = NULL;
	venture_query_set_organization(q, f->org);
	g_assert_true(venture_query_add_filter_string(q, "code", VENTURE_FILTER_OP_EQ, code, NULL));
	found = venture_database_find(f->db, q, NULL);
	g_assert_cmpuint(found->len, ==, 1);
	return venture_entity_get_id(g_ptr_array_index(found, 0));
}

static gint64
balance_at(Fixture *f, gint64 account, const gchar *when)
{
	g_autoptr(GDateTime) as_of = g_date_time_new_from_iso8601(when, NULL);
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureMoney) value = venture_posting_service_account_balance(venture_database_get_posting_service(f->db),
		account, f->org, "USD", as_of, &error);
	g_assert_no_error(error);
	return venture_money_get_amount(value);
}

static gint64
balance(Fixture *f, const gchar *name)
{
	return balance_at(f, account_named(f, name), "2025-03-31T23:59:59Z");
}

static VentureEntity *
invoice_numbered_or_null(Fixture *f, const gchar *number)
{
	g_autoptr(VentureQuery) q = venture_query_new(VENTURE_TYPE_INVOICE);
	g_autoptr(GPtrArray) found = NULL;
	venture_query_set_organization(q, f->org);
	g_assert_true(venture_query_add_filter_string(q, "number", VENTURE_FILTER_OP_EQ, number, NULL));
	found = venture_database_find(f->db, q, NULL);
	return found->len > 0 ? g_object_ref(g_ptr_array_index(found, 0)) : NULL;
}

static VentureEntity *
invoice_numbered(Fixture *f, const gchar *number)
{
	g_autoptr(VentureQuery) q = venture_query_new(VENTURE_TYPE_INVOICE);
	g_autoptr(GPtrArray) found = NULL;
	venture_query_set_organization(q, f->org);
	g_assert_true(venture_query_add_filter_string(q, "number", VENTURE_FILTER_OP_EQ, number, NULL));
	found = venture_database_find(f->db, q, NULL);
	g_assert_cmpuint(found->len, ==, 1);
	return g_object_ref(g_ptr_array_index(found, 0));
}

/*
 * The preview of a QuickBooks company reads like a backup's: ready to
 * import, every kind counted, what has no home named. Breaks if a
 * translation emits a column the planner does not read, or a document the
 * planner refuses.
 */
static void
test_preview(Fixture *f, gconstpointer data)
{
	g_autoptr(JsonObject) manifest = manifest_editing(NULL, NULL);
	g_autoptr(VentureBooksImport) batch = preview_of(f, manifest);
	g_autofree gchar *text = report(f, batch);
	g_autofree gchar *source = NULL;
	(void)data;
	g_test_message("%s", text);
	g_assert_nonnull(strstr(text, "Result: ready to import"));
	g_assert_nonnull(strstr(text, "QuickBooks Estimate: 1 not imported"));
	g_assert_nonnull(strstr(text, "QuickBooks invoice INV-104 was voided"));
	g_object_get(batch, "source", &source, NULL);
	g_assert_cmpstr(source, ==, "quickbooks_online");
	g_assert_null(strstr(text, "PROBLEM"));
}

/*
 * The whole history imports to the books worked out by hand, and the
 * reconcile holds it to QuickBooks' trial balance and aging as well as to
 * the documents. Breaks if a translation posts to the wrong account, drops
 * a document, or reads the reports wrongly.
 */
static void
test_import_reconcile(Fixture *f, gconstpointer data)
{
	g_autoptr(JsonObject) manifest = manifest_editing(NULL, NULL);
	g_autoptr(VentureBooksImport) batch = preview_of(f, manifest);
	g_autoptr(VentureEntity) voided = NULL;
	g_autoptr(VentureEntity) open = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	gint status = -1;
	gboolean ok;
	(void)data;
	import(f, batch);
	g_assert_cmpint(balance(f, "Checking"), ==, 166370);
	g_assert_cmpint(balance(f, "Stripe Clearing"), ==, 10000);
	g_assert_cmpint(balance(f, "Undeposited Funds"), ==, 0);
	g_assert_cmpint(balance(f, "Sales"), ==, -135000);
	g_assert_cmpint(balance(f, "Late Fee Income"), ==, -500);
	g_assert_cmpint(balance(f, "Discount"), ==, 20000);
	g_assert_cmpint(balance(f, "Software"), ==, 21000);
	g_assert_cmpint(balance(f, "Tax Paid Expense"), ==, 1500);
	g_assert_cmpint(balance(f, "Other Expenses"), ==, 7000);
	g_assert_cmpint(balance(f, "Card Fees"), ==, 900);
	g_assert_cmpint(balance(f, "Owner's Equity"), ==, -100000);
	g_assert_cmpint(balance(f, "Opening Balance Adjustments"), ==, -25000);
	g_assert_cmpint(balance_at(f, account_coded(f, "1100"), "2025-03-31T23:59:59Z"), ==, 38000);
	g_assert_cmpint(balance_at(f, account_coded(f, "2000"), "2025-03-31T23:59:59Z"), ==, -4270);
	/* The payment sat in Undeposited Funds until the deposit moved it. */
	g_assert_cmpint(balance_at(f, account_named(f, "Undeposited Funds"), "2025-03-05T00:00:00Z"), ==, 40000);
	/* A voided invoice comes back zeroed from QuickBooks and is named in
	 * the preview, not imported. */
	voided = invoice_numbered_or_null(f, "INV-104");
	g_assert_null(voided);
	open = invoice_numbered(f, "INV-102");
	g_object_get(open, "status", &status, NULL);
	g_assert_cmpint(status, ==, VENTURE_INVOICE_STATUS_PARTIALLY_PAID);
	ok = venture_books_import_service_reconcile(service(f), batch, NULL, &error);
	g_assert_no_error(error);
	text = report(f, batch);
	g_test_message("%s", text);
	g_assert_true(ok);
	g_assert_nonnull(strstr(text, "Result: reconciled"));
	g_assert_nonnull(strstr(text, "PASS trial balance Checking at 2025-03-31: QuickBooks 1663.70"));
	g_assert_nonnull(strstr(text, "PASS receivables aging at 2025-03-31"));
	g_assert_nonnull(strstr(text, "PASS payables aging at 2025-03-31"));
	g_assert_null(strstr(text, "FAIL"));
}

typedef struct
{
	const gchar *from;
	const gchar *to;
	const gchar *number;
	gdouble quantity;
	gint64 price;
	guint exponent;
} PriceCase;

static const PriceCase price_cases[] = {
	/* A fraction of a cent, whole and with the product to round. */
	{ "\"UnitPrice\": 150, \"Qty\": 2 }", "\"UnitPrice\": 0.0125, \"Qty\": 24000 }", "INV-101", 24000, 125, 4 },
	{ "\"UnitPrice\": 150, \"Qty\": 2 }", "\"UnitPrice\": 0.33333, \"Qty\": 900 }", "INV-101", 900, 33333, 5 },
	/* A quantity finer than VENTURE holds: the Amount is what counts. */
	{ "\"UnitPrice\": 150, \"Qty\": 2 }", "\"UnitPrice\": 900, \"Qty\": 0.33333 }", "INV-101", 1, 30000, 2 },
	/* A whole percent off such a price. */
	{ "\"UnitPrice\": 1000, \"Qty\": 1 }", "\"UnitPrice\": 0.0625, \"Qty\": 16000 }", "INV-102", 16000, 625, 4 },
};

/*
 * The unit price arrives as QuickBooks states it, to the fraction of a
 * cent, and the line comes to QuickBooks' Amount. Breaks if the price is
 * rounded to cents before it is multiplied: 24000 at 0.0125 was then 240.00
 * for a line of 300.00 and the difference went to the discount account.
 */
static void
test_unit_prices(Fixture *f, gconstpointer data)
{
	const PriceCase *c = data;
	g_autoptr(JsonObject) manifest = manifest_editing(c->from, c->to);
	g_autoptr(VentureBooksImport) batch = preview_of(f, manifest);
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_INVOICE_LINE);
	g_autoptr(VentureEntity) line = NULL;
	g_autoptr(VentureMoney) price = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	gdouble quantity = 0;
	import(f, batch);
	g_assert_cmpint(balance(f, "Sales"), ==, -135000);
	g_assert_cmpint(balance(f, "Discount"), ==, 20000);
	g_assert_cmpint(balance_at(f, account_coded(f, "1100"), "2025-03-31T23:59:59Z"), ==, 38000);
	invoice = invoice_numbered(f, c->number);
	g_assert_true(venture_query_add_filter_int(query, "invoice-id", VENTURE_FILTER_OP_EQ, venture_entity_get_id(invoice), NULL));
	venture_query_add_order(query, "position", VENTURE_SORT_ASCENDING, NULL);
	line = venture_database_find_one(f->db, query, NULL);
	g_assert_nonnull(line);
	g_object_get(line, "quantity", &quantity, "unit-price", &price, NULL);
	g_assert_cmpfloat(quantity, ==, c->quantity);
	g_assert_cmpint(price->amount, ==, c->price);
	g_assert_cmpuint(price->exponent, ==, c->exponent);
	(void)venture_books_import_service_reconcile(service(f), batch, NULL, &error);
	text = report(f, batch);
	g_test_message("%s", text);
	g_assert_no_error(error);
	g_assert_nonnull(strstr(text, "Result: reconciled"));
	g_assert_true(venture_books_import_service_rollback(service(f), batch, NULL, &error));
	g_assert_no_error(error);
}

/*
 * A trial balance that disagrees with the history is a failed reconcile,
 * named by account: the check is QuickBooks' own figure, not the
 * documents read back. Breaks if the check is skipped or compares the
 * documents with themselves.
 */
static void
test_trial_balance_disagrees(Fixture *f, gconstpointer data)
{
	g_autoptr(JsonObject) manifest = manifest_editing("{ \"value\": \"1663.70\" }", "{ \"value\": \"1663.71\" }");
	g_autoptr(VentureBooksImport) batch = preview_of(f, manifest);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	(void)data;
	import(f, batch);
	/* A failed reconcile is a report, whatever the call returns. */
	(void)venture_books_import_service_reconcile(service(f), batch, NULL, &error);
	if (error != NULL)
		g_test_message("reconcile: %s", error->message);
	g_clear_error(&error);
	text = report(f, batch);
	g_test_message("%s", text);
	g_assert_nonnull(strstr(text, "FAIL trial balance Checking at 2025-03-31: QuickBooks 1663.71 USD, VENTURE 1663.70 USD"));
	g_assert_nonnull(strstr(text, "Result: FAILED"));
	g_assert_null(strstr(text, "Result: reconciled"));
}

/*
 * Rollback takes a QuickBooks import back out like a Zoho one, and the
 * same company imports, reconciles and activates again.
 */
static void
test_rollback_and_activate(Fixture *f, gconstpointer data)
{
	g_autoptr(JsonObject) manifest = manifest_editing(NULL, NULL);
	g_autoptr(VentureBooksImport) batch = preview_of(f, manifest);
	g_autoptr(VentureBooksImport) again = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GDateTime) today = venture_time_now();
	g_autoptr(GDateTime) tomorrow = g_date_time_add_days(today, 1);
	g_autofree gchar *when = g_date_time_format_iso8601(tomorrow);
	(void)data;
	import(f, batch);
	g_assert_true(venture_books_import_service_rollback(service(f), batch, NULL, &error));
	g_assert_no_error(error);
	g_assert_cmpint(balance_at(f, account_named(f, "Checking"), when), ==, 0);
	g_assert_cmpint(balance_at(f, account_coded(f, "1100"), when), ==, 0);
	again = preview_of(f, manifest);
	import(f, again);
	g_assert_true(venture_books_import_service_reconcile(service(f), again, NULL, &error));
	g_assert_no_error(error);
	g_assert_true(venture_books_import_service_activate(service(f), again, NULL, &error));
	g_assert_no_error(error);
}

/* A manifest that names QuickBooks but carries no company is refused before
 * anything is planned. */
static void
test_no_company(Fixture *f, gconstpointer data)
{
	g_autoptr(JsonObject) manifest = json_object_new();
	g_autoptr(GError) error = NULL;
	VentureEntity *batch;
	(void)data;
	json_object_set_string_member(manifest, "source", "quickbooks_online");
	json_object_set_string_member(manifest, "start", "2025-01-01");
	batch = venture_books_import_service_preview(service(f), f->org, manifest, NULL, &error);
	g_assert_null(batch);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
	g_assert_nonnull(strstr(error->message, "quickbooks"));
}

/* Marks the list record @id of @entity as QuickBooks marks a deleted one. */
static void
retire(JsonObject *company, const gchar *entity, const gchar *id)
{
	JsonArray *rows = json_object_get_array_member(company, entity);
	guint i;
	for (i = 0; i < json_array_get_length(rows); i++)
	{
		JsonObject *row = json_array_get_object_element(rows, i);
		if (g_strcmp0(json_object_get_string_member(row, "Id"), id) == 0)
		{
			json_object_set_boolean_member(row, "Active", FALSE);
			return;
		}
	}
	g_assert_not_reached();
}

static gboolean
is_active(Fixture *f, GType type, const gchar *name)
{
	g_autoptr(VentureQuery) q = venture_query_new(type);
	g_autoptr(VentureEntity) found = NULL;
	gboolean active = FALSE;
	venture_query_set_organization(q, f->org);
	g_assert_true(venture_query_add_filter_string(q, "name", VENTURE_FILTER_OP_EQ, name, NULL));
	found = venture_database_find_one(f->db, q, NULL);
	g_assert_nonnull(found);
	g_object_get(found, "active", &active, NULL);
	return active;
}

/*
 * What QuickBooks has retired arrives with its history and arrives
 * retired: the documents post to its accounts, which are inactive once the
 * import is done, and a rollback and a second import find them that way
 * and still work. Breaks if a document posts to an account that is already
 * closed, or a retired one comes back to life in the chart.
 */
static void
test_retired_records(Fixture *f, gconstpointer data)
{
	g_autoptr(JsonObject) manifest = manifest_editing(NULL, NULL);
	JsonObject *company = json_object_get_object_member(manifest, "quickbooks");
	guint round;
	(void)data;
	retire(company, "Account", "2");
	retire(company, "Account", "8");
	retire(company, "Account", "9");
	retire(company, "Account", "10");
	retire(company, "Customer", "2");
	retire(company, "Vendor", "51");
	for (round = 0; round < 2; round++)
	{
		g_autoptr(VentureBooksImport) batch = preview_of(f, manifest);
		g_autoptr(GError) error = NULL;
		import(f, batch);
		/* A rollback is dated today, so in March both rounds stand. */
		g_assert_cmpint(balance(f, "Stripe Clearing"), ==, 10000 * (round + 1));
		g_assert_cmpint(balance(f, "Late Fee Income"), ==, -500 * ((gint64)round + 1));
		g_assert_cmpint(balance(f, "Discount"), ==, 20000 * (round + 1));
		g_assert_cmpint(balance(f, "Software"), ==, 21000 * (round + 1));
		g_assert_false(is_active(f, VENTURE_TYPE_ACCOUNT, "Stripe Clearing"));
		g_assert_false(is_active(f, VENTURE_TYPE_ACCOUNT, "Late Fee Income"));
		g_assert_true(is_active(f, VENTURE_TYPE_ACCOUNT, "Card Fees"));
		g_assert_false(is_active(f, VENTURE_TYPE_COMPANY, "Bluebird Bakery"));
		g_assert_false(is_active(f, VENTURE_TYPE_COMPANY, "Hosting Hut"));
		g_assert_true(is_active(f, VENTURE_TYPE_COMPANY, "Acme Widgets"));
		g_assert_true(venture_books_import_service_reconcile(service(f), batch, NULL, &error));
		g_assert_no_error(error);
		if (round == 0)
			g_assert_true(venture_books_import_service_rollback(service(f), batch, NULL, &error));
		else
			g_assert_true(venture_books_import_service_activate(service(f), batch, NULL, &error));
		g_assert_no_error(error);
	}
}

/* --- Connect: a fake Intuit on its own thread -------------------------------- */

typedef struct
{
	GThread *thread;
	GMainContext *context;
	GMainLoop *loop;
	SoupServer *server;
	GMutex lock;
	GCond ready;
	gchar *base;		/* http://127.0.0.1:PORT, set once listening */
	gint token_calls;	/* atomic */
	gint revoked;		/* atomic: the refresh token came back */
	gint bad_bearer;	/* atomic: a query without the token */
	JsonObject *company;	/* parsed on the server's own thread */
	guint stall_ms;		/* how long each report answer takes */
} FakeIntuit;

#define FAKE_CODE "code-from-intuit"
#define FAKE_ACCESS "access-1f3e"
#define FAKE_REFRESH "refresh-9a7c"
#define FAKE_CLIENT "client-abc"
#define FAKE_SECRET "secret-xyz"
#define FAKE_ESTIMATES (1001)

static void
fake_json(SoupServerMessage *message, guint status, JsonNode *node)
{
	g_autofree gchar *text = json_to_string(node, FALSE);
	soup_server_message_set_status(message, status, NULL);
	soup_server_message_set_response(message, "application/json", SOUP_MEMORY_COPY, text, strlen(text));
}

/* The rows a query on @entity is answered with. Like Intuit, a list leaves
 * out its inactive records unless Active is asked for, and a transaction
 * has no Active to ask for. */
static JsonArray *
fake_rows(FakeIntuit *fake, const gchar *entity, gboolean asked)
{
	static const gchar *const lists[] = { "Account", "Customer", "Vendor", "Item", NULL };
	JsonArray *all, *rows = json_array_new();
	guint i;
	g_assert_true(!asked || g_strv_contains(lists, entity));
	if (!json_object_has_member(fake->company, entity))
		return rows;
	all = json_object_get_array_member(fake->company, entity);
	for (i = 0; i < json_array_get_length(all); i++)
		if (asked || json_object_get_boolean_member_with_default(json_array_get_object_element(all, i), "Active", TRUE))
			json_array_add_element(rows, json_node_copy(json_array_get_element(all, i)));
	return rows;
}

static void
fake_handler(SoupServer *server, SoupServerMessage *message, const char *path, GHashTable *query, gpointer data)
{
	FakeIntuit *fake = data;
	const gchar *auth = soup_message_headers_get_one(soup_server_message_get_request_headers(message), "Authorization");
	g_autofree gchar *basic_pair = g_strdup_printf("%s:%s", FAKE_CLIENT, FAKE_SECRET);
	g_autofree gchar *basic_encoded = g_base64_encode((const guchar *)basic_pair, strlen(basic_pair));
	g_autofree gchar *basic = g_strconcat("Basic ", basic_encoded, NULL);
	SoupMessageBody *body = soup_server_message_get_request_body(message);
	g_autoptr(GBytes) bytes = soup_message_body_flatten(body);
	g_autofree gchar *text = g_strndup(g_bytes_get_data(bytes, NULL), g_bytes_get_size(bytes));
	(void)server;
	if (g_strcmp0(path, "/oauth2/v1/tokens/bearer") == 0)
	{
		g_autoptr(JsonNode) answer = json_from_string("{\"access_token\":\"" FAKE_ACCESS "\",\"refresh_token\":\"" FAKE_REFRESH
			"\",\"token_type\":\"bearer\",\"expires_in\":3600}", NULL);
		g_atomic_int_inc(&fake->token_calls);
		if (g_strcmp0(auth, basic) != 0 || strstr(text, "code=" FAKE_CODE) == NULL)
		{
			soup_server_message_set_status(message, 401, NULL);
			return;
		}
		fake_json(message, 200, answer);
		return;
	}
	if (g_strcmp0(path, "/v2/oauth2/tokens/revoke") == 0)
	{
		g_autoptr(JsonNode) answer = json_from_string("{}", NULL);
		if (g_strcmp0(auth, basic) == 0 && strstr(text, FAKE_REFRESH) != NULL)
			g_atomic_int_set(&fake->revoked, 1);
		fake_json(message, 200, answer);
		return;
	}
	if (g_strcmp0(auth, "Bearer " FAKE_ACCESS) != 0)
	{
		g_atomic_int_set(&fake->bad_bearer, 1);
		soup_server_message_set_status(message, 401, NULL);
		return;
	}
	if (g_str_has_suffix(path, "/query"))
	{
		const gchar *statement = query != NULL ? g_hash_table_lookup(query, "query") : NULL;
		gchar entity[64] = "";
		guint start = 1, size = 0, i;
		g_autoptr(JsonBuilder) builder = json_builder_new();
		g_autoptr(JsonNode) answer = NULL;
		g_autoptr(JsonArray) rows = NULL;
		gboolean asked;
		g_assert_nonnull(statement);
		asked = strstr(statement, " where Active in (true, false) ") != NULL;
		g_assert_cmpint(asked
			? sscanf(statement, "select * from %63s where Active in (true, false) startposition %u maxresults %u", entity, &start, &size)
			: sscanf(statement, "select * from %63s startposition %u maxresults %u", entity, &start, &size), ==, 3);
		rows = fake_rows(fake, entity, asked);
		json_builder_begin_object(builder);
		json_builder_set_member_name(builder, "QueryResponse");
		json_builder_begin_object(builder);
		json_builder_set_member_name(builder, entity);
		json_builder_begin_array(builder);
		if (g_strcmp0(entity, "Estimate") == 0)
			for (i = start; i < start + size && i <= FAKE_ESTIMATES; i++)
			{
				json_builder_begin_object(builder);
				json_builder_set_member_name(builder, "Id");
				json_builder_add_string_value(builder, "e");
				json_builder_end_object(builder);
			}
		else if (g_strcmp0(entity, "CompanyInfo") == 0)
		{
			json_builder_begin_object(builder);
			json_builder_set_member_name(builder, "CompanyStartDate");
			json_builder_add_string_value(builder, "2025-01-01");
			json_builder_end_object(builder);
		}
		else
			for (i = start; i < start + size && i <= json_array_get_length(rows); i++)
				json_builder_add_value(builder, json_node_copy(json_array_get_element(rows, i - 1)));
		json_builder_end_array(builder);
		json_builder_end_object(builder);
		json_builder_end_object(builder);
		answer = json_builder_get_root(builder);
		fake_json(message, 200, answer);
		return;
	}
	if (strstr(path, "/reports/") != NULL)
	{
		JsonObject *reports = json_object_get_object_member(fake->company, "reports");
		/* A slow far end: this thread is the fake's own, so it may sleep. */
		if (fake->stall_ms > 0)
			g_usleep((gulong)fake->stall_ms * 1000);
		const gchar *name = strrchr(path, '/') + 1;
		if (!json_object_has_member(reports, name))
		{
			soup_server_message_set_status(message, 400, NULL);
			return;
		}
		fake_json(message, 200, json_object_get_member(reports, name));
		return;
	}
	soup_server_message_set_status(message, 404, NULL);
}

static gpointer
fake_thread(gpointer data)
{
	FakeIntuit *fake = data;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *text = NULL;
	GSList *uris;
	g_main_context_push_thread_default(fake->context);
	g_assert_true(g_file_get_contents("tests/fixtures/qbo/company.json", &text, NULL, NULL));
	g_assert_true(json_parser_load_from_data(parser, text, -1, NULL));
	fake->company = json_object_ref(json_node_get_object(json_parser_get_root(parser)));
	retire(fake->company, "Account", "8");
	retire(fake->company, "Customer", "2");
	retire(fake->company, "Vendor", "51");
	fake->server = soup_server_new(NULL, NULL);
	soup_server_add_handler(fake->server, NULL, fake_handler, fake, NULL);
	g_assert_true(soup_server_listen_local(fake->server, 0, SOUP_SERVER_LISTEN_IPV4_ONLY, &error));
	uris = soup_server_get_uris(fake->server);
	g_mutex_lock(&fake->lock);
	fake->base = g_strdup_printf("http://127.0.0.1:%d", g_uri_get_port(uris->data));
	g_cond_signal(&fake->ready);
	g_mutex_unlock(&fake->lock);
	g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);
	g_main_loop_run(fake->loop);
	soup_server_disconnect(fake->server);
	g_clear_object(&fake->server);
	json_object_unref(fake->company);
	g_main_context_pop_thread_default(fake->context);
	return NULL;
}

static FakeIntuit *
fake_start(void)
{
	FakeIntuit *fake = g_new0(FakeIntuit, 1);
	g_mutex_init(&fake->lock);
	g_cond_init(&fake->ready);
	fake->context = g_main_context_new();
	fake->loop = g_main_loop_new(fake->context, FALSE);
	fake->thread = g_thread_new("fake-intuit", fake_thread, fake);
	g_mutex_lock(&fake->lock);
	while (fake->base == NULL)
		g_cond_wait(&fake->ready, &fake->lock);
	g_mutex_unlock(&fake->lock);
	return fake;
}

static void
fake_stop(FakeIntuit *fake)
{
	g_main_loop_quit(fake->loop);
	g_main_context_wakeup(fake->context);
	g_thread_join(fake->thread);
	g_main_loop_unref(fake->loop);
	g_main_context_unref(fake->context);
	g_mutex_clear(&fake->lock);
	g_cond_clear(&fake->ready);
	g_free(fake->base);
	g_free(fake);
}

/* The state in a sign-in address. */
static gchar *
state_of_url(const gchar *url)
{
	const gchar *at = strstr(url, "state=");
	g_assert_nonnull(at);
	return g_strdup(at + strlen("state="));
}

/*
 * Connect asks Intuit for the accounting scope with a one-use state, and
 * is refused without a client id or with an override that is not
 * loopback. Breaks if a configured override could send the secret to
 * another host.
 */
static void
test_connect_url(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *url = NULL;
	(void)data;
	url = venture_quickbooks_begin(f->db, f->config, f->org, 7, "https://venture.example.test/cb", NULL, NULL, &error);
	g_assert_null(url);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_NOT_CONFIGURED);
	g_clear_error(&error);
	g_object_set(f->config, "quickbooks-client-id", FAKE_CLIENT, "quickbooks-endpoint-override", "http://intuit.evil.test", NULL);
	url = venture_quickbooks_begin(f->db, f->config, f->org, 7, "https://venture.example.test/cb", NULL, NULL, &error);
	g_assert_null(url);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_ENDPOINT_NOT_ALLOWED);
	g_clear_error(&error);
	g_object_set(f->config, "quickbooks-endpoint-override", "", NULL);
	url = venture_quickbooks_begin(f->db, f->config, f->org, 7, "https://venture.example.test/cb", "2025-01-01", NULL, &error);
	g_assert_no_error(error);
	g_assert_true(g_str_has_prefix(url, "https://appcenter.intuit.com/connect/oauth2?"));
	g_assert_nonnull(strstr(url, "scope=com.intuit.quickbooks.accounting"));
	g_assert_nonnull(strstr(url, "client_id=" FAKE_CLIENT));
	g_assert_nonnull(strstr(url, "redirect_uri=https%3A%2F%2Fventure.example.test%2Fcb"));
	g_assert_nonnull(strstr(url, "state="));
	g_assert_null(venture_quickbooks_begin(f->db, f->config, f->org, 7, "https://x.test/cb", "2025-13-45", NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
}

/*
 * The callback reads the whole company from (fake) Intuit -- every page of
 * an entity, the reports -- revokes the token and makes the preview; the
 * state is spent and was only ever the connecting person's. Breaks if the
 * read stops at the first page, keeps the token, or lets a state be used
 * twice or by somebody else.
 */
static void
test_connect_reads_company(Fixture *f, gconstpointer data)
{
	FakeIntuit *fake = fake_start();
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) batch = NULL;
	g_autofree gchar *url = NULL, *state = NULL, *text = NULL, *source = NULL, *other_url = NULL, *other_state = NULL;
	(void)data;
	g_setenv("VENTURE_QUICKBOOKS_CLIENT_SECRET", FAKE_SECRET, TRUE);
	g_object_set(f->config, "quickbooks-client-id", FAKE_CLIENT, "quickbooks-endpoint-override", fake->base, NULL);
	/* Somebody else's sign-in cannot be finished by this user. */
	other_url = venture_quickbooks_begin(f->db, f->config, f->org, 8, "http://127.0.0.1/cb", NULL, "2025-03-31", &error);
	g_assert_no_error(error);
	other_state = state_of_url(other_url);
	g_assert_null(venture_quickbooks_complete(f->db, f->config, other_state, FAKE_CODE, "4620816365", 7,
		"http://127.0.0.1/cb", NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_UNAUTHENTICATED);
	g_clear_error(&error);
	g_assert_cmpint(g_atomic_int_get(&fake->token_calls), ==, 0);

	url = venture_quickbooks_begin(f->db, f->config, f->org, 7, "http://127.0.0.1/cb", NULL, "2025-03-31", &error);
	g_assert_no_error(error);
	g_assert_true(g_str_has_prefix(url, fake->base));
	state = state_of_url(url);
	batch = venture_quickbooks_complete(f->db, f->config, state, FAKE_CODE, "4620816365", 7, "http://127.0.0.1/cb", NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(batch);
	g_assert_cmpint(g_atomic_int_get(&fake->revoked), ==, 1);
	g_assert_cmpint(g_atomic_int_get(&fake->bad_bearer), ==, 0);
	g_object_get(batch, "source", &source, "report", &text, NULL);
	g_assert_cmpstr(source, ==, "quickbooks_online");
	g_assert_nonnull(strstr(text, "Result: ready to import"));
	/* Every page: 1001 estimates is two pages of a thousand. */
	g_assert_nonnull(strstr(text, "QuickBooks Estimate: 1001 not imported"));
	/* Retired records came too: documents still name them. */
	{
		static const struct { const gchar *entity; guint rows; } lists[] = {
			{ "Account", 15 }, { "Customer", 2 }, { "Vendor", 2 }
		};
		g_autofree gchar *manifest = NULL;
		g_autoptr(JsonNode) node = NULL;
		JsonObject *company;
		guint i;
		g_object_get(batch, "manifest", &manifest, NULL);
		node = json_from_string(manifest, NULL);
		company = json_object_get_object_member(json_node_get_object(node), "quickbooks");
		for (i = 0; i < G_N_ELEMENTS(lists); i++)
			g_assert_cmpuint(json_array_get_length(json_object_get_array_member(company, lists[i].entity)), ==, lists[i].rows);
	}
	/* The token is nowhere in what was kept. */
	{
		g_autofree gchar *manifest = NULL;
		g_object_get(batch, "manifest", &manifest, NULL);
		g_assert_null(strstr(manifest, FAKE_ACCESS));
		g_assert_null(strstr(manifest, FAKE_REFRESH));
		g_assert_null(strstr(manifest, FAKE_SECRET));
	}
	/* Spent: a second use of the same state reads nothing. */
	g_assert_null(venture_quickbooks_complete(f->db, f->config, state, FAKE_CODE, "4620816365", 7, "http://127.0.0.1/cb", NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_UNAUTHENTICATED);
	g_assert_cmpint(g_atomic_int_get(&fake->token_calls), ==, 1);
	g_unsetenv("VENTURE_QUICKBOOKS_CLIENT_SECRET");
	fake_stop(fake);
}

typedef struct
{
	Fixture *f;
	gchar *state;
	VentureEntity *batch;
	GError *error;
} StallCall;

static void
stall_call(gpointer data)
{
	StallCall *call = data;
	call->batch = venture_quickbooks_complete(call->f->db, call->f->config, call->state, FAKE_CODE, "4620816365", 7,
		"http://127.0.0.1/cb", NULL, &call->error);
}

static gboolean
heartbeat(gpointer data)
{
	(*(guint *)data)++;
	return G_SOURCE_CONTINUE;
}

/*
 * The read happens on a worker and the request yields: a loop heartbeat
 * keeps firing while Intuit takes its time over the reports. Breaks if the
 * read is moved onto the loop's thread (every request would wait on Intuit).
 */
static void
test_connect_does_not_stall_the_loop(Fixture *f, gconstpointer data)
{
	FakeIntuit *fake = fake_start();
	StallCall call = { f, NULL, NULL, NULL };
	g_autofree gchar *url = NULL;
	g_autoptr(GError) error = NULL;
	guint beats = 0, source;
	(void)data;
	fake->stall_ms = 500;
	g_setenv("VENTURE_QUICKBOOKS_CLIENT_SECRET", FAKE_SECRET, TRUE);
	g_object_set(f->config, "quickbooks-client-id", FAKE_CLIENT, "quickbooks-endpoint-override", fake->base, NULL);
	url = venture_quickbooks_begin(f->db, f->config, f->org, 7, "http://127.0.0.1/cb", NULL, "2025-03-31", &error);
	g_assert_no_error(error);
	call.state = state_of_url(url);
	source = g_timeout_add(50, heartbeat, &beats);
	venture_test_on_fiber(stall_call, &call);
	g_source_remove(source);
	g_assert_no_error(call.error);
	g_assert_nonnull(call.batch);
	/* Three reports at half a second each: well over ten beats. */
	g_assert_cmpuint(beats, >=, 10);
	g_object_unref(call.batch);
	g_free(call.state);
	g_unsetenv("VENTURE_QUICKBOOKS_CLIENT_SECRET");
	fake_stop(fake);
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_test_add("/books-import-qbo/preview", Fixture, NULL, setup, test_preview, teardown);
	g_test_add("/books-import-qbo/import-reconcile", Fixture, NULL, setup, test_import_reconcile, teardown);
	g_test_add("/books-import-qbo/unit-price/fraction", Fixture, &price_cases[0], setup, test_unit_prices, teardown);
	g_test_add("/books-import-qbo/unit-price/rounded", Fixture, &price_cases[1], setup, test_unit_prices, teardown);
	g_test_add("/books-import-qbo/unit-price/fine-quantity", Fixture, &price_cases[2], setup, test_unit_prices, teardown);
	g_test_add("/books-import-qbo/unit-price/discounted", Fixture, &price_cases[3], setup, test_unit_prices, teardown);
	g_test_add("/books-import-qbo/trial-balance-disagrees", Fixture, NULL, setup, test_trial_balance_disagrees, teardown);
	g_test_add("/books-import-qbo/rollback-and-activate", Fixture, NULL, setup, test_rollback_and_activate, teardown);
	g_test_add("/books-import-qbo/retired-records", Fixture, NULL, setup, test_retired_records, teardown);
	g_test_add("/books-import-qbo/no-company", Fixture, NULL, setup, test_no_company, teardown);
	g_test_add("/books-import-qbo/connect-url", Fixture, NULL, setup, test_connect_url, teardown);
	g_test_add("/books-import-qbo/connect-reads-company", Fixture, NULL, setup, test_connect_reads_company, teardown);
	g_test_add("/books-import-qbo/connect-does-not-stall-the-loop", Fixture, NULL, setup, test_connect_does_not_stall_the_loop, teardown);
	return g_test_run();
}
