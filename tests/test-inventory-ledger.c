/* Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later */
#include <venture.h>

#include "goods/venture-stock-engine.h"
#include <string.h>
#include "venture-test-util.h"
#include "venture-test-ready-database.h"

typedef struct {
	VentureDatabase *db;
	VentureContext *context;
	VentureConfig *config;
	gint64 org;
	gint64 vendor;
	gint64 product;
	gint64 item;
	gint64 item_b;
	gint64 venture;
} Fixture;

static GType
type(const gchar *name)
{
	GType result = venture_entity_registry_lookup(venture_entity_registry_get_default(), name);
	g_assert_cmpuint(result, !=, G_TYPE_INVALID);
	return result;
}

static VentureEntity *
record(Fixture *f, const gchar *name)
{
	VentureEntity *r = g_object_new(type(name), NULL);
	venture_entity_set_organization_id(r, f->org);
	return r;
}

static void
save(Fixture *f, VentureEntity *r)
{
	g_autoptr(GError) error = NULL;
	gboolean ok = venture_database_save(f->db, r, NULL, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
}

static void
field(VentureEntity *r, const gchar *key, const gchar *value)
{
	g_autoptr(GError) error = NULL;
	g_assert_true(venture_entity_set_field_from_string(r, key, value, &error));
	g_assert_no_error(error);
}

static gint64
account_id(Fixture *f, const gchar *code)
{
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_ACCOUNT);
	g_autoptr(GPtrArray) found = NULL;
	g_autofree gchar *scoped = g_strdup_printf("%" G_GINT64_FORMAT ":%s", f->org, code);
	guint i;
	venture_query_set_organization(query, f->org);
	venture_query_set_limit(query, 0);
	found = venture_database_find(f->db, query, NULL);
	g_assert_nonnull(found);
	for (i = 0; i < found->len; i++)
	{
		g_autofree gchar *actual = NULL;
		g_object_get(g_ptr_array_index(found, i), "code", &actual, NULL);
		if (g_strcmp0(actual, code) == 0 || g_strcmp0(actual, scoped) == 0)
			return venture_entity_get_id(g_ptr_array_index(found, i));
	}
	return 0;
}

static gint64
balance(Fixture *f, const gchar *code)
{
	g_autoptr(GDateTime) as_of = g_date_time_new_now_utc();
	g_autoptr(VentureMoney) amount = NULL;
	gint64 id = account_id(f, code);
	g_assert_cmpint(id, !=, 0);
	amount = venture_posting_service_account_balance(venture_database_get_posting_service(f->db),
		id, f->org, "USD", as_of, NULL);
	g_assert_nonnull(amount);
	return venture_money_get_amount(amount);
}

static void
setup(Fixture *f, gconstpointer unused)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) vendor = NULL;
	g_autoptr(VentureEntity) product = NULL;
	g_autoptr(VentureEntity) item = NULL;
	g_autoptr(VentureEntity) item_b = NULL;
	g_autoptr(VentureEntity) venture = NULL;
	(void)unused;
	f->config = venture_config_new();
	f->db = venture_database_new("sqlite://:memory:", &error);
	g_assert_no_error(error);
	g_assert_true(venture_test_database_make_ready(f->db, &error));
	f->context = venture_context_new(f->config, f->db);
	f->org = venture_context_get_default_organization_id(f->context);
	vendor = record(f, "company");
	field(vendor, "name", "Supplier");
	field(vendor, "kind", "supplier");
	save(f, vendor);
	f->vendor = venture_entity_get_id(vendor);
	venture = record(f, "venture");
	field(venture, "name", "Shop");
	save(f, venture);
	f->venture = venture_entity_get_id(venture);
	product = record(f, "product");
	g_object_set(product, "name", "Widget", "venture-id", f->venture, NULL);
	field(product, "cost", "4 USD");
	save(f, product);
	f->product = venture_entity_get_id(product);
	item = record(f, "inventory_item");
	g_object_set(item, "product-id", f->product, "sku", "W-1", "location", "WH", "reorder-point", (gint64)5, NULL);
	save(f, item);
	f->item = venture_entity_get_id(item);
	item_b = record(f, "inventory_item");
	g_object_set(item_b, "product-id", f->product, "sku", "W-2", "location", "SHOP", "reorder-point", (gint64)0, NULL);
	save(f, item_b);
	f->item_b = venture_entity_get_id(item_b);
}

static void
teardown(Fixture *f, gconstpointer unused)
{
	(void)unused;
	g_clear_object(&f->context);
	g_clear_object(&f->db);
	g_clear_object(&f->config);
}

static gint64
po_line(Fixture *f, gint64 qty, const gchar *number, const gchar *price)
{
	g_autoptr(VentureEntity) po = record(f, "purchase_order");
	g_autoptr(VentureEntity) line = record(f, "purchase_order_line");
	g_autoptr(GError) error = NULL;
	g_autoptr(GDateTime) date = venture_time_from_string("2026-04-01", NULL);
	gint64 line_id;
	g_object_set(po, "number", number, "vendor-id", f->vendor, "currency", "USD", "status", "draft", NULL);
	field(po, "ordered-at", "2026-04-01");
	save(f, po);
	g_object_set(line, "purchase-order-id", venture_entity_get_id(po),
		"product-id", f->product, "inventory-item-id", f->item,
		"description", "Widget", "quantity", qty, NULL);
	field(line, "unit-price", price);
	save(f, line);
	line_id = venture_entity_get_id(line);
	g_assert_true(venture_purchasing_service_approve(venture_purchasing_service_get(f->db),
		venture_entity_get_id(po), date, NULL, &error));
	g_assert_true(venture_purchasing_service_send(venture_purchasing_service_get(f->db),
		venture_entity_get_id(po), date, NULL, &error));
	return line_id;
}

static void
test_fifo_and_gl(Fixture *f, gconstpointer unused)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GDateTime) date = venture_time_from_string("2026-04-02", NULL);
	g_autoptr(GPtrArray) valuation = NULL;
	gint64 first = po_line(f, 2, "PO-A", "10 USD");
	gint64 second = po_line(f, 3, "PO-B", "12 USD");
	g_autoptr(GPtrArray) cogs = NULL;
	(void)unused;

	g_assert_true(venture_purchasing_service_receive_line(venture_purchasing_service_get(f->db),
		first, 2, date, NULL, &error));
	g_assert_true(venture_purchasing_service_receive_line(venture_purchasing_service_get(f->db),
		second, 3, date, NULL, &error));
	g_assert_cmpint(venture_inventory_service_on_hand(venture_inventory_service_get(f->db), f->item, NULL, &error), ==, 5);
	valuation = venture_inventory_service_valuation(venture_inventory_service_get(f->db), f->org, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(valuation->len, ==, 1);
	g_assert_cmpint(venture_money_get_amount(g_ptr_array_index(valuation, 0)), ==, 2 * 1000 + 3 * 1200);
	g_assert_cmpint(balance(f, "1200"), ==, venture_money_get_amount(g_ptr_array_index(valuation, 0)));

	g_assert_true(venture_inventory_service_issue(venture_inventory_service_get(f->db),
		f->item, 3, date, "inventory_txn", 0, NULL, &cogs, &error));
	g_assert_no_error(error);
	/* FIFO: 2 @ 10.00 then 1 @ 12.00 */
	g_assert_cmpuint(cogs->len, ==, 1);
	g_assert_cmpint(venture_money_get_amount(g_ptr_array_index(cogs, 0)), ==, 2000 + 1200);
	g_assert_cmpint(balance(f, "5000"), ==, 3200);
	g_clear_pointer(&valuation, g_ptr_array_unref);
	valuation = venture_inventory_service_valuation(venture_inventory_service_get(f->db), f->org, NULL, &error);
	g_assert_cmpint(venture_money_get_amount(g_ptr_array_index(valuation, 0)), ==, 2 * 1200);
	g_assert_cmpint(balance(f, "1200"), ==, venture_money_get_amount(g_ptr_array_index(valuation, 0)));
}

static void
test_negative_refused(Fixture *f, gconstpointer unused)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GDateTime) date = venture_time_from_string("2026-04-02", NULL);
	g_autoptr(VentureEntity) txn = record(f, "inventory_txn");
	(void)unused;
	g_object_set(txn, "inventory-item-id", f->item, "kind", VENTURE_INVENTORY_TXN_KIND_SALE,
		"quantity", (gint64)-1, NULL);
	field(txn, "occurred-at", "2026-04-02");
	g_assert_false(venture_database_save(f->db, txn, NULL, &error));
	g_assert_nonnull(strstr(error->message, "negative"));
	g_clear_error(&error);
	g_assert_false(venture_inventory_service_issue(venture_inventory_service_get(f->db),
		f->item, 1, date, "inventory_txn", 0, NULL, NULL, &error));
	g_assert_nonnull(error);
}

static void
test_transfer_and_reorder(Fixture *f, gconstpointer unused)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GDateTime) date = venture_time_from_string("2026-04-02", NULL);
	gint64 line = po_line(f, 4, "PO-C", "5 USD");
	VentureReport *report;
	g_autoptr(VentureReportResult) result = NULL;
	(void)unused;
	g_assert_true(venture_purchasing_service_receive_line(venture_purchasing_service_get(f->db),
		line, 4, date, NULL, &error));
	g_assert_true(venture_inventory_service_transfer(venture_inventory_service_get(f->db),
		f->item, f->item_b, 2, date, NULL, &error));
	g_assert_no_error(error);
	g_assert_cmpint(venture_inventory_service_on_hand(venture_inventory_service_get(f->db), f->item, NULL, &error), ==, 2);
	g_assert_cmpint(venture_inventory_service_on_hand(venture_inventory_service_get(f->db), f->item_b, NULL, &error), ==, 2);
	{
		g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_INVENTORY_TXN);
		g_autoptr(GPtrArray) rows = NULL;
		guint i;
		gboolean found = FALSE;
		venture_query_set_organization(query, f->org);
		venture_query_add_filter_int(query, "inventory-item-id", VENTURE_FILTER_OP_EQ, f->item_b, NULL);
		rows = venture_database_find(f->db, query, NULL);
		g_assert_nonnull(rows);
		for (i = 0; i < rows->len; i++)
		{
			gint kind = 0;
			g_autoptr(VentureMoney) unit = NULL;
			g_object_get(g_ptr_array_index(rows, i), "kind", &kind, "unit-cost", &unit, NULL);
			if (kind != VENTURE_INVENTORY_TXN_KIND_TRANSFER)
				continue;
			g_assert_nonnull(unit);
			g_assert_cmpint(venture_money_get_amount(unit), ==, 500);
			found = TRUE;
		}
		g_assert_true(found);
	}
	report = venture_report_registry_lookup(venture_context_get_report_registry(f->context), "reorder_worklist");
	g_assert_nonnull(report);
	result = venture_report_generate(report, f->context, NULL, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(venture_report_result_get_row_count(result), >=, 1);
}


static void
test_restore_without_receipt(Fixture *f, gconstpointer unused)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GDateTime) date = venture_time_from_string("2026-04-02", NULL);
	g_autoptr(VentureMoney) unit = venture_money_new_for_currency(500, "USD");
	gint64 line = po_line(f, 2, "PO-E", "5 USD");
	(void)unused;
	g_assert_true(venture_purchasing_service_receive_line(venture_purchasing_service_get(f->db),
		line, 2, date, NULL, &error));
	g_assert_true(venture_inventory_service_restore(venture_inventory_service_get(f->db),
		f->item, 1, unit, date, 0, "return", NULL, &error));
	g_assert_no_error(error);
	g_assert_cmpint(venture_inventory_service_on_hand(venture_inventory_service_get(f->db), f->item, NULL, &error), ==, 1);
}

static void
test_autojournal_no_double(Fixture *f, gconstpointer unused)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GDateTime) date = venture_time_from_string("2026-04-02", NULL);
	g_autoptr(VentureEntity) sale = record(f, "sale");
	gint64 line = po_line(f, 2, "PO-D", "4 USD");
	(void)unused;
	g_assert_true(venture_purchasing_service_receive_line(venture_purchasing_service_get(f->db),
		line, 2, date, NULL, &error));
	g_object_set(sale, "venture-id", f->venture, "product-id", f->product, "quantity", (gint64)1, NULL);
	field(sale, "occurred-at", "2026-04-03");
	field(sale, "gross", "10 USD");
	save(f, sale);
	g_assert_cmpint(balance(f, "5000"), ==, 400);
	g_assert_cmpint(balance(f, "1200"), ==, 400);
}

/* An issued invoice for @quantity widgets at 20.00, dated @date. */
static VentureEntity *
invoice_goods(Fixture *f, const gchar *number, gint64 quantity, const gchar *date)
{
	g_autoptr(VentureEntity) invoice = record(f, "invoice");
	g_autoptr(VentureEntity) line = record(f, "invoice_line");

	g_object_set(invoice, "number", number, "company-id", f->vendor, NULL);
	field(invoice, "issued-at", date);
	field(invoice, "due-at", date);
	save(f, invoice);
	g_object_set(line, "invoice-id", venture_entity_get_id(invoice), "product-id", f->product,
		"description", "Widget", "quantity", (gdouble)quantity, NULL);
	field(line, "unit-price", "20 USD");
	save(f, line);
	g_object_set(invoice, "status", VENTURE_INVOICE_STATUS_SENT, NULL);
	save(f, invoice);
	return g_steal_pointer(&invoice);
}

static gboolean
void_on(Fixture *f, VentureEntity *invoice, const gchar *date, GError **error)
{
	g_autoptr(GDateTime) when = venture_time_from_string(date, NULL);
	g_autoptr(VentureEntity) stored = venture_database_get(f->db, VENTURE_TYPE_INVOICE,
		venture_entity_get_id(invoice), NULL);

	return venture_settlement_service_transition(venture_settlement_service_get(f->db),
		VENTURE_INVOICE(stored), "void", when, NULL, error);
}

/* The stock ledger rows of @kind, oldest first. */
static GPtrArray *
txns_of(Fixture *f, gint kind)
{
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_INVENTORY_TXN);
	g_autoptr(GPtrArray) all = NULL;
	GPtrArray *found = g_ptr_array_new_with_free_func(g_object_unref);
	guint i;

	venture_query_set_limit(query, 0);
	venture_query_add_order(query, "id", VENTURE_SORT_ASCENDING, NULL);
	all = venture_database_find(f->db, query, NULL);
	g_assert_nonnull(all);
	for (i = 0; i < all->len; i++)
	{
		gint got = 0;
		g_object_get(g_ptr_array_index(all, i), "kind", &got, NULL);
		if (got == kind)
			g_ptr_array_add(found, g_object_ref(g_ptr_array_index(all, i)));
	}
	return found;
}

/* Two receipts at different costs: 2 at 10.00, and a day later 3 at 12.00. */
static void
receive_two(Fixture *f)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GDateTime) date = venture_time_from_string("2026-04-01", NULL);
	g_autoptr(GDateTime) later = venture_time_from_string("2026-04-02", NULL);
	gint64 first = po_line(f, 2, "PO-V1", "10 USD");
	gint64 second = po_line(f, 3, "PO-V2", "12 USD");

	g_assert_true(venture_purchasing_service_receive_line(venture_purchasing_service_get(f->db),
		first, 2, date, NULL, &error));
	g_assert_no_error(error);
	g_assert_true(venture_purchasing_service_receive_line(venture_purchasing_service_get(f->db),
		second, 3, later, NULL, &error));
	g_assert_no_error(error);
}

static void
check_mirror(Fixture *f)
{
	g_autoptr(GError) error = NULL;

	g_assert_true(venture_stock_engine_check_mirror(f->db, f->item, &error));
	g_assert_no_error(error);
}

/* A void returns the units and their cost, exactly, on its own date, to
 * lots that are used in the order they were before. */
static void
test_void_returns_stock(Fixture *f, gconstpointer unused)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(VentureEntity) again = NULL;
	g_autoptr(GPtrArray) returned = NULL;
	g_autoptr(GDateTime) voided = venture_time_from_string("2026-04-05", NULL);
	guint i;
	(void)unused;

	receive_two(f);
	invoice = invoice_goods(f, "INV-V1", 3, "2026-04-03");
	g_assert_cmpint(balance(f, "5000"), ==, 2000 + 1200);
	g_assert_cmpint(venture_inventory_service_on_hand(venture_inventory_service_get(f->db), f->item, NULL, NULL), ==, 2);

	g_assert_true(void_on(f, invoice, "2026-04-05", &error));
	g_assert_no_error(error);
	g_assert_cmpint(venture_inventory_service_on_hand(venture_inventory_service_get(f->db), f->item, NULL, NULL), ==, 5);
	g_assert_cmpint(balance(f, "5000"), ==, 0);
	g_assert_cmpint(balance(f, "1200"), ==, 2 * 1000 + 3 * 1200);
	check_mirror(f);
	/* One row for each lot the units came out of, dated by the void. */
	returned = txns_of(f, VENTURE_INVENTORY_TXN_KIND_RETURN);
	g_assert_cmpuint(returned->len, ==, 2);
	for (i = 0; i < returned->len; i++)
	{
		g_autoptr(GDateTime) when = NULL;
		gint64 invoice_id = 0;
		g_object_get(g_ptr_array_index(returned, i), "occurred-at", &when, "invoice-id", &invoice_id, NULL);
		g_assert_cmpint(invoice_id, ==, venture_entity_get_id(invoice));
		g_assert_true(g_date_time_equal(when, voided));
	}
	/* Returning once more returns nothing. */
	g_assert_true(venture_inventory_service_return_invoice(venture_inventory_service_get(f->db), invoice,
		voided, NULL, &error));
	g_assert_no_error(error);
	g_assert_cmpint(venture_inventory_service_on_hand(venture_inventory_service_get(f->db), f->item, NULL, NULL), ==, 5);

	/* The cheap units are first in, first out again: the same sale costs
	 * the same, as when a quote is revised and accepted anew. */
	again = invoice_goods(f, "INV-V2", 3, "2026-04-06");
	g_assert_cmpint(balance(f, "5000"), ==, 2000 + 1200);
	check_mirror(f);
}

/* The day of the void may be the day of the issue. */
static void
test_void_same_day(Fixture *f, gconstpointer unused)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) invoice = NULL;
	(void)unused;

	receive_two(f);
	invoice = invoice_goods(f, "INV-S1", 3, "2026-04-03");
	g_assert_true(void_on(f, invoice, "2026-04-03", &error));
	g_assert_no_error(error);
	g_assert_cmpint(balance(f, "5000"), ==, 0);
	g_assert_cmpint(venture_inventory_service_on_hand(venture_inventory_service_get(f->db), f->item, NULL, NULL), ==, 5);
}

/* An invoice issued before movements named their invoice: its own stock
 * comes back, and not that of the invoice issued after it. */
static void
test_void_older_issue(Fixture *f, gconstpointer unused)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) first = NULL;
	g_autoptr(VentureEntity) second = NULL;
	(void)unused;

	receive_two(f);
	first = invoice_goods(f, "INV-O1", 2, "2026-04-03");
	second = invoice_goods(f, "INV-O2", 2, "2026-04-03");
	g_assert_cmpint(balance(f, "5000"), ==, 2000 + 2400);
	g_assert_true(venture_database_execute(f->db,
		"UPDATE inventory_txns SET invoice_id = 0, stock_movement_id = 0", NULL, &error));
	g_assert_no_error(error);
	g_assert_true(void_on(f, first, "2026-04-05", &error));
	g_assert_no_error(error);
	g_assert_cmpint(balance(f, "5000"), ==, 2400);
	g_assert_cmpint(balance(f, "1200"), ==, 2 * 1000 + 1200);
	g_assert_cmpint(venture_inventory_service_on_hand(venture_inventory_service_get(f->db), f->item, NULL, NULL), ==, 3);
	g_assert_true(void_on(f, second, "2026-04-05", &error));
	g_assert_no_error(error);
	g_assert_cmpint(balance(f, "5000"), ==, 0);
	g_assert_cmpint(balance(f, "1200"), ==, 2 * 1000 + 3 * 1200);
	check_mirror(f);
}

/* What a void returns names its invoice; nobody types that. */
static void
test_void_link_is_owned(Fixture *f, gconstpointer unused)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) txn = record(f, "inventory_txn");
	(void)unused;

	g_object_set(txn, "inventory-item-id", f->item, "kind", VENTURE_INVENTORY_TXN_KIND_ADJUSTMENT,
		"quantity", (gint64)3, "invoice-id", (gint64)1, NULL);
	field(txn, "occurred-at", "2026-04-02");
	g_assert_false(venture_database_save(f->db, txn, NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_test_add("/inventory-ledger/fifo-gl", Fixture, NULL, setup, test_fifo_and_gl, teardown);
	g_test_add("/inventory-ledger/negative", Fixture, NULL, setup, test_negative_refused, teardown);
	g_test_add("/inventory-ledger/transfer-reorder", Fixture, NULL, setup, test_transfer_and_reorder, teardown);
	g_test_add("/inventory-ledger/autojournal", Fixture, NULL, setup, test_autojournal_no_double, teardown);
	g_test_add("/inventory-ledger/restore-without-receipt", Fixture, NULL, setup, test_restore_without_receipt, teardown);
	g_test_add("/inventory-ledger/void-returns-stock", Fixture, NULL, setup, test_void_returns_stock, teardown);
	g_test_add("/inventory-ledger/void-same-day", Fixture, NULL, setup, test_void_same_day, teardown);
	g_test_add("/inventory-ledger/void-older-issue", Fixture, NULL, setup, test_void_older_issue, teardown);
	g_test_add("/inventory-ledger/void-link-owned", Fixture, NULL, setup, test_void_link_is_owned, teardown);
	return g_test_run();
}
