/* Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later */
#include "venture.h"
#include "db/venture-database-context-private.h"
#include <string.h>
#include <stdlib.h>

struct _VenturePurchasingService {
	GObject parent_instance;
	VentureDatabase *database;
	VentureEntity *writing;
};
G_DEFINE_FINAL_TYPE(VenturePurchasingService, venture_purchasing_service, G_TYPE_OBJECT)

static gboolean
refuse(GError **error, const gchar *message)
{
	g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION, "VenturePurchasingService: %s", message);
	return FALSE;
}

static void
get_property(GObject *object, guint id, GValue *value, GParamSpec *spec)
{
	if (id == 1)
		g_value_set_object(value, VENTURE_PURCHASING_SERVICE(object)->database);
	else
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, spec);
}

static void
set_property(GObject *object, guint id, const GValue *value, GParamSpec *spec)
{
	VenturePurchasingService *self = VENTURE_PURCHASING_SERVICE(object);
	if (id == 1)
	{
		self->database = g_value_get_object(value);
		if (self->database != NULL)
			g_object_add_weak_pointer(G_OBJECT(self->database), (gpointer *)&self->database);
	}
	else
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, spec);
}

static void
finalize(GObject *object)
{
	VenturePurchasingService *self = VENTURE_PURCHASING_SERVICE(object);
	if (self->database != NULL)
		g_object_remove_weak_pointer(G_OBJECT(self->database), (gpointer *)&self->database);
	G_OBJECT_CLASS(venture_purchasing_service_parent_class)->finalize(object);
}

static void
venture_purchasing_service_class_init(VenturePurchasingServiceClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);
	object_class->get_property = get_property;
	object_class->set_property = set_property;
	object_class->finalize = finalize;
	g_object_class_install_property(object_class, 1,
		g_param_spec_object("database", "Database", "Owning database", VENTURE_TYPE_DATABASE,
			G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS));
}

static void
venture_purchasing_service_init(VenturePurchasingService *self)
{
	(void)self;
}

VenturePurchasingService *
venture_purchasing_service_get(VentureDatabase *database)
{
	VenturePurchasingService *self;
	g_return_val_if_fail(VENTURE_IS_DATABASE(database), NULL);
	self = g_object_get_data(G_OBJECT(database), "venture-purchasing-service");
	if (self == NULL)
	{
		self = g_object_new(VENTURE_TYPE_PURCHASING_SERVICE, "database", database, NULL);
		g_object_set_data_full(G_OBJECT(database), "venture-purchasing-service", self, g_object_unref);
	}
	return self;
}

static gint64
get_id(VentureEntity *record, const gchar *field)
{
	gint64 id = 0;
	g_object_get(record, field, &id, NULL);
	return id;
}

static gint64
get_int(VentureEntity *record, const gchar *field)
{
	gint64 value = 0;
	g_object_get(record, field, &value, NULL);
	return value;
}

static gboolean
save_owned(VenturePurchasingService *self, VentureEntity *record, const VentureActor *actor, GError **error)
{
	VentureEntity *previous = self->writing;
	gboolean ok;
	venture_database_turn_take(self->database);
	previous = self->writing;
	self->writing = record;
	venture_database_permit_set(self->database, VENTURE_DB_PERMIT_PURCHASING_WRITING, record);
	ok = venture_database_save(self->database, record, actor, error);
	venture_database_permit_set(self->database, VENTURE_DB_PERMIT_PURCHASING_WRITING, previous);
	self->writing = previous;
	venture_database_turn_give(self->database);
	return ok;
}

static GPtrArray *
find_rows(VenturePurchasingService *self, GType type, const gchar *field, gint64 id, GError **error)
{
	g_autoptr(VentureQuery) query = venture_query_new(type);
	venture_query_set_limit(query, 0);
	if (field != NULL && !venture_query_add_filter_int(query, field, VENTURE_FILTER_OP_EQ, id, error))
		return NULL;
	return venture_database_find(self->database, query, error);
}

static VentureEntity *
load_po(VenturePurchasingService *self, gint64 id, GError **error)
{
	VentureEntity *po = venture_database_get(self->database, VENTURE_TYPE_PURCHASE_ORDER, id, error);
	if (po == NULL)
		refuse(error, "purchase order not found");
	return po;
}

static gchar *
status_of(VentureEntity *record)
{
	gchar *status = NULL;
	g_object_get(record, "status", &status, NULL);
	return status;
}

static gboolean
set_status(VenturePurchasingService *self, VentureEntity *po, const gchar *status,
	const VentureActor *actor, GError **error)
{
	g_object_set(po, "status", status, NULL);
	return save_owned(self, po, actor, error);
}

static gint64
received_for_line(VenturePurchasingService *self, gint64 po_line_id, GError **error)
{
	g_autoptr(GPtrArray) rows = find_rows(self, VENTURE_TYPE_GOODS_RECEIPT_LINE,
		"purchase-order-line-id", po_line_id, error);
	gint64 total = 0;
	guint i;
	if (rows == NULL)
		return 0;
	for (i = 0; i < rows->len; i++)
	{
		g_autoptr(VentureEntity) receipt = NULL;
		g_autofree gchar *status = NULL;
		receipt = venture_database_get(self->database, VENTURE_TYPE_GOODS_RECEIPT,
			get_id(g_ptr_array_index(rows, i), "goods-receipt-id"), error);
		if (receipt == NULL)
			return 0;
		g_object_get(receipt, "status", &status, NULL);
		if (g_strcmp0(status, "cancelled") == 0)
			continue;
		total += get_int(g_ptr_array_index(rows, i), "quantity") -
			get_int(g_ptr_array_index(rows, i), "returned-qty");
	}
	return total;
}

static gboolean
refresh_po_status(VenturePurchasingService *self, VentureEntity *po, const VentureActor *actor, GError **error)
{
	g_autoptr(GPtrArray) lines = NULL;
	gint64 ordered = 0, received = 0;
	guint i;
	lines = find_rows(self, VENTURE_TYPE_PURCHASE_ORDER_LINE, "purchase-order-id",
		venture_entity_get_id(po), error);
	if (lines == NULL)
		return FALSE;
	for (i = 0; i < lines->len; i++)
	{
		gint64 qty = get_int(g_ptr_array_index(lines, i), "quantity");
		gint64 got = received_for_line(self, venture_entity_get_id(g_ptr_array_index(lines, i)), error);
		if (error != NULL && *error != NULL)
			return FALSE;
		ordered += qty;
		received += got;
	}
	if (received <= 0)
		return set_status(self, po, "sent", actor, error);
	return set_status(self, po, received >= ordered ? "received" : "partial", actor, error);
}

static gchar *
next_number(VenturePurchasingService *self, gint64 org, GType type, const gchar *prefix)
{
	g_autoptr(VentureQuery) query = venture_query_new(type);
	gint64 count;
	venture_query_set_organization(query, org);
	venture_query_set_include_deleted(query, TRUE);
	count = venture_database_count(self->database, query, NULL);
	return g_strdup_printf("%s%" G_GINT64_FORMAT, prefix, count + 1);
}

gboolean
venture_purchasing_service_approve(VenturePurchasingService *self, gint64 purchase_order_id,
	GDateTime *date, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureEntity) po = NULL;
	g_autofree gchar *status = NULL;
	g_return_val_if_fail(VENTURE_IS_PURCHASING_SERVICE(self), FALSE);
	(void)date;
	po = load_po(self, purchase_order_id, error);
	if (po == NULL)
		return FALSE;
	status = status_of(po);
	if (g_strcmp0(status, "draft") != 0)
		return refuse(error, "only a draft purchase order can be approved");
	return set_status(self, po, "approved", actor, error);
}

gboolean
venture_purchasing_service_send(VenturePurchasingService *self, gint64 purchase_order_id,
	GDateTime *date, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureEntity) po = NULL;
	g_autofree gchar *status = NULL;
	g_return_val_if_fail(VENTURE_IS_PURCHASING_SERVICE(self), FALSE);
	(void)date;
	po = load_po(self, purchase_order_id, error);
	if (po == NULL)
		return FALSE;
	status = status_of(po);
	if (g_strcmp0(status, "approved") != 0 && g_strcmp0(status, "sent") != 0)
		return refuse(error, "approve the purchase order before sending it");
	return set_status(self, po, "sent", actor, error);
}

static gboolean
venture_purchasing_service_receive_line_impl(VenturePurchasingService *self, gint64 purchase_order_line_id,
	gint64 quantity, GDateTime *date, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureEntity) line = NULL;
	g_autoptr(VentureEntity) po = NULL;
	g_autoptr(VentureGoodsReceipt) receipt = NULL;
	g_autoptr(VentureGoodsReceiptLine) receipt_line = NULL;
	g_autoptr(VentureMoney) unit = NULL;
	g_autoptr(GDateTime) when = NULL;
	g_autofree gchar *status = NULL;
	g_autofree gchar *number = NULL;
	gint64 ordered, already, item_id, org;
	g_return_val_if_fail(VENTURE_IS_PURCHASING_SERVICE(self), FALSE);
	if (quantity <= 0)
		return refuse(error, "receive a positive quantity");
	line = venture_database_get(self->database, VENTURE_TYPE_PURCHASE_ORDER_LINE, purchase_order_line_id, error);
	if (line == NULL)
		return FALSE;
	po = load_po(self, get_id(line, "purchase-order-id"), error);
	if (po == NULL)
		return FALSE;
	status = status_of(po);
	if (g_strcmp0(status, "sent") != 0 && g_strcmp0(status, "partial") != 0 && g_strcmp0(status, "approved") != 0)
		return refuse(error, "receive against a sent purchase order");
	ordered = get_int(line, "quantity");
	already = received_for_line(self, purchase_order_line_id, error);
	if (error != NULL && *error != NULL)
		return FALSE;
	if (already + quantity > ordered)
		return refuse(error, "cannot receive more than the ordered quantity");
	g_object_get(line, "unit-price", &unit, NULL);
	item_id = get_id(line, "inventory-item-id");
	if (item_id <= 0 || unit == NULL)
		return refuse(error, "a receipt line needs an inventory item and unit price");
	when = date != NULL ? g_date_time_ref(date) : venture_time_now();
	org = venture_entity_get_organization_id(po);
	if (!venture_database_begin(self->database, error))
		return FALSE;
	receipt = venture_goods_receipt_new();
	number = next_number(self, org, VENTURE_TYPE_GOODS_RECEIPT, "GR-");
	g_object_set(receipt, "number", number, "purchase-order-id", venture_entity_get_id(po),
		"received-at", when, "status", "posted", NULL);
	venture_entity_set_organization_id(VENTURE_ENTITY(receipt), org);
	if (!save_owned(self, VENTURE_ENTITY(receipt), actor, error))
		goto fail;
	receipt_line = venture_goods_receipt_line_new();
	g_object_set(receipt_line, "goods-receipt-id", venture_entity_get_id(VENTURE_ENTITY(receipt)),
		"purchase-order-line-id", purchase_order_line_id, "inventory-item-id", item_id,
		"quantity", quantity, "unit-cost", unit, "returned-qty", (gint64)0, NULL);
	venture_entity_set_organization_id(VENTURE_ENTITY(receipt_line), org);
	if (!save_owned(self, VENTURE_ENTITY(receipt_line), actor, error))
		goto fail;
	if (!venture_inventory_service_receive(venture_inventory_service_get(self->database), item_id, quantity,
		unit, when, venture_entity_get_id(VENTURE_ENTITY(receipt_line)),
		number, actor, error))
		goto fail;
	if (!refresh_po_status(self, po, actor, error) || !venture_database_commit(self->database, error))
		goto fail;
	return TRUE;
fail:
	venture_database_rollback(self->database);
	return FALSE;
}

static gint64
abs_amount(const VentureMoney *amount)
{
	gint64 value = venture_money_get_amount(amount);
	return value < 0 ? -value : value;
}

static gboolean
within_tolerance(const VentureMoney *expected, const VentureMoney *actual, gint64 percent, GError **error)
{
	g_autoptr(VentureMoney) diff = NULL;
	g_autoptr(VentureMoney) allowed = NULL;
	gint64 gap, limit;
	if (expected == NULL || actual == NULL)
		return refuse(error, "three-way match needs amounts");
	diff = venture_money_subtract(expected, actual, error);
	if (diff == NULL)
		return FALSE;
	allowed = venture_money_multiply_rational(expected, percent, 100, error);
	if (allowed == NULL)
		return FALSE;
	gap = abs_amount(diff);
	limit = abs_amount(allowed);
	return gap <= limit;
}

/* A bill quantity in thousandths of a unit, rounded up so a finer fraction
 * can never pass as less than it is. -1 when it is no number we can hold. */
static gint64
billed_milli(VentureEntity *line)
{
	g_autofree gchar *text = NULL;
	const gchar *p;
	gint64 milli = 0;
	guint decimals = 0;
	gboolean point = FALSE, digit = FALSE, finer = FALSE;
	g_object_get(line, "quantity", &text, NULL);
	for (p = text != NULL ? text : ""; *p != '\0'; p++)
	{
		if (*p == '.' && !point)
		{
			point = TRUE;
			continue;
		}
		if (!g_ascii_isdigit(*p))
			return -1;
		digit = TRUE;
		if (point && decimals == 3)
		{
			finer = finer || *p != '0';
			continue;
		}
		if (milli > (G_MAXINT64 - (*p - '0')) / 10)
			return -1;
		milli = milli * 10 + (*p - '0');
		if (point)
			decimals++;
	}
	if (!digit)
		return -1;
	for (; decimals < 3; decimals++)
	{
		if (milli > G_MAXINT64 / 10)
			return -1;
		milli *= 10;
	}
	if (finer && milli == G_MAXINT64)
		return -1;
	return finer ? milli + 1 : milli;
}

static gboolean
add_to(VentureMoney **total, const VentureMoney *amount, GError **error)
{
	VentureMoney *next = *total == NULL ? venture_money_copy(amount) : venture_money_add(*total, amount, error);
	if (next == NULL)
		return FALSE;
	venture_money_free(*total);
	*total = next;
	return TRUE;
}

/* One order line and what has been claimed against it so far. */
typedef struct
{
	gint64 id;
	gint64 received_milli;
	gint64 billed_milli;	/* by every live bill, this one included */
	VentureMoney *unit;
} OrderLine;

static void
order_line_free(gpointer data)
{
	OrderLine *line = data;
	venture_money_free(line->unit);
	g_free(line);
}

static OrderLine *
order_line(GPtrArray *lines, gint64 id)
{
	guint i;
	for (i = 0; i < lines->len; i++)
		if (((OrderLine *)g_ptr_array_index(lines, i))->id == id)
			return g_ptr_array_index(lines, i);
	return NULL;
}

/* Counts @milli against @line; FALSE once more is billed than was received. */
static gboolean
claim_quantity(OrderLine *line, gint64 milli)
{
	if (milli < 0 || line->billed_milli > G_MAXINT64 - milli)
		return FALSE;
	line->billed_milli += milli;
	return line->billed_milli <= line->received_milli;
}

/* The other bills that have a claim on @po: those that name it, and those
 * whose lines name its lines without having been matched yet. A void bill
 * claims nothing; a draft does, or two copies of one invoice would each
 * look right until both had been paid. */
static GHashTable *
other_bills(VenturePurchasingService *self, VentureEntity *po, GPtrArray *lines, gint64 bill_id, GError **error)
{
	g_autoptr(GHashTable) bills = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_object_unref);
	g_autoptr(GPtrArray) named = find_rows(self, VENTURE_TYPE_VENDOR_BILL, "purchase-order-id",
		venture_entity_get_id(po), error);
	guint i, j;
	if (named == NULL)
		return NULL;
	for (i = 0; i < lines->len; i++)
	{
		g_autoptr(GPtrArray) rows = find_rows(self, VENTURE_TYPE_VENDOR_BILL_LINE, "purchase-order-line-id",
			((OrderLine *)g_ptr_array_index(lines, i))->id, error);
		if (rows == NULL)
			return NULL;
		for (j = 0; j < rows->len; j++)
		{
			g_autoptr(GError) local = NULL;
			VentureEntity *found = venture_database_get(self->database, VENTURE_TYPE_VENDOR_BILL,
				get_id(g_ptr_array_index(rows, j), "bill-id"), &local);
			if (local != NULL)
			{
				g_propagate_error(error, g_steal_pointer(&local));
				return NULL;
			}
			if (found != NULL)
				g_ptr_array_add(named, found);
		}
	}
	for (i = 0; i < named->len; i++)
	{
		VentureEntity *bill = g_ptr_array_index(named, i);
		g_autofree gchar *status = NULL;
		gint64 id = venture_entity_get_id(bill);
		g_object_get(bill, "status", &status, NULL);
		if (id == bill_id || venture_entity_is_deleted(bill) || g_strcmp0(status, "void") == 0)
			continue;
		g_hash_table_insert(bills, g_memdup2(&id, sizeof id), g_object_ref(bill));
	}
	return g_steal_pointer(&bills);
}

/*
 * The three-way match of @bill against everything @po has received, less
 * what its other bills already claim:
 *
 *  - no order line may be billed for more than was received of it;
 *  - what is billed in all may not exceed the received value, beyond the
 *    tolerance;
 *  - this bill's order lines must be at the ordered price, within the
 *    tolerance. Part of a delivery is a fair bill, so the price is judged
 *    on the quantity billed, not on everything received;
 *  - a bill with no order lines cannot show which goods it is for, so it
 *    must bring the total billed to the received value.
 */
static gboolean
match_result(VenturePurchasingService *self, VentureEntity *po, VentureEntity *bill,
	gboolean *matched, GError **error)
{
	g_autoptr(GPtrArray) po_lines = NULL;
	g_autoptr(GPtrArray) bill_lines = NULL;
	g_autoptr(GPtrArray) lines = g_ptr_array_new_with_free_func(order_line_free);
	g_autoptr(GHashTable) others = NULL;
	g_autoptr(VentureMoney) received_value = NULL;
	g_autoptr(VentureMoney) billed_value = NULL;
	g_autoptr(VentureMoney) linked_value = NULL;
	g_autoptr(VentureMoney) ordered_value = NULL;
	g_autoptr(GError) local = NULL;
	GHashTableIter iter;
	gpointer value;
	gint64 tolerance;
	guint i;
	*matched = FALSE;
	g_object_get(po, "match-tolerance-percent", &tolerance, NULL);
	if (tolerance < 0)
		tolerance = 0;
	po_lines = find_rows(self, VENTURE_TYPE_PURCHASE_ORDER_LINE, "purchase-order-id",
		venture_entity_get_id(po), error);
	if (po_lines == NULL)
		return FALSE;
	bill_lines = find_rows(self, VENTURE_TYPE_VENDOR_BILL_LINE, "bill-id",
		venture_entity_get_id(bill), error);
	if (bill_lines == NULL)
		return FALSE;
	for (i = 0; i < po_lines->len; i++)
	{
		g_autoptr(VentureMoney) slice = NULL;
		OrderLine *line = g_new0(OrderLine, 1);
		gint64 received;
		g_ptr_array_add(lines, line);
		line->id = venture_entity_get_id(g_ptr_array_index(po_lines, i));
		received = received_for_line(self, line->id, &local);
		if (local != NULL)
		{
			g_propagate_error(error, g_steal_pointer(&local));
			return FALSE;
		}
		g_object_get(g_ptr_array_index(po_lines, i), "unit-price", &line->unit, NULL);
		if (line->unit == NULL || received < 0 || received > G_MAXINT64 / 1000)
			return refuse(error, "three-way match needs received quantity and price");
		line->received_milli = received * 1000;
		slice = venture_money_multiply_int(line->unit, received, error);
		if (slice == NULL || !add_to(&received_value, slice, error))
			return FALSE;
	}
	others = other_bills(self, po, lines, venture_entity_get_id(bill), error);
	if (others == NULL)
		return FALSE;
	g_hash_table_iter_init(&iter, others);
	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
		g_autoptr(GPtrArray) rows = find_rows(self, VENTURE_TYPE_VENDOR_BILL_LINE, "bill-id",
			venture_entity_get_id(value), error);
		gboolean ours = get_id(value, "purchase-order-id") == venture_entity_get_id(po);
		if (rows == NULL)
			return FALSE;
		for (i = 0; i < rows->len; i++)
		{
			VentureEntity *row = g_ptr_array_index(rows, i);
			gint64 line_id = get_id(row, "purchase-order-line-id");
			OrderLine *line = order_line(lines, line_id);
			g_autoptr(VentureMoney) amount = NULL;
			/* A bill may cover several orders: only its lines for this
			 * one count, and lines naming no order when the bill does. */
			if (line == NULL && (line_id != 0 || !ours))
				continue;
			/* A quantity we cannot read leaves nothing certain to bill. */
			if (line != NULL)
			{
				gint64 milli = billed_milli(row);
				line->billed_milli = milli < 0 || line->billed_milli > G_MAXINT64 - milli ?
					G_MAXINT64 : line->billed_milli + milli;
			}
			amount = venture_vendor_bill_line_get_amount(VENTURE_VENDOR_BILL_LINE(row), error);
			if (amount == NULL || !add_to(&billed_value, amount, error))
				return FALSE;
		}
	}
	for (i = 0; i < bill_lines->len; i++)
	{
		VentureEntity *row = g_ptr_array_index(bill_lines, i);
		gint64 line_id = get_id(row, "purchase-order-line-id");
		OrderLine *line = order_line(lines, line_id);
		g_autoptr(VentureMoney) amount = venture_vendor_bill_line_get_amount(VENTURE_VENDOR_BILL_LINE(row), error);
		g_autoptr(VentureMoney) expected = NULL;
		gint64 milli;
		if (amount == NULL || !add_to(&billed_value, amount, error))
			return FALSE;
		if (line_id == 0)
			continue;
		/* A line for goods another order bought cannot be matched here. */
		if (line == NULL)
			return TRUE;
		milli = billed_milli(row);
		if (!claim_quantity(line, milli))
			return TRUE;
		expected = venture_money_multiply_rational(line->unit, milli, 1000, error);
		if (expected == NULL || !add_to(&ordered_value, expected, error) || !add_to(&linked_value, amount, error))
			return FALSE;
	}
	if (received_value == NULL || billed_value == NULL)
		return TRUE;
	if (linked_value != NULL && !within_tolerance(ordered_value, linked_value, tolerance, &local))
		goto out;
	/* Less than the received value is part of the delivery; more never is. */
	{
		g_autoptr(VentureMoney) left = venture_money_subtract(received_value, billed_value, error);
		if (left == NULL)
			return FALSE;
		*matched = (linked_value != NULL && venture_money_get_amount(left) >= 0) ||
			within_tolerance(received_value, billed_value, tolerance, &local);
	}
out:
	if (local != NULL)
	{
		*matched = FALSE;
		g_propagate_error(error, g_steal_pointer(&local));
		return FALSE;
	}
	return TRUE;
}

gboolean
venture_purchasing_service_match(VenturePurchasingService *self, gint64 purchase_order_id,
	gint64 vendor_bill_id, gboolean exception, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureEntity) po = NULL;
	g_autoptr(VentureEntity) bill = NULL;
	g_autoptr(GPtrArray) bill_lines = NULL;
	gboolean matched = FALSE;
	gint64 grni = 0;
	guint i;
	g_return_val_if_fail(VENTURE_IS_PURCHASING_SERVICE(self), FALSE);
	po = load_po(self, purchase_order_id, error);
	bill = venture_database_get(self->database, VENTURE_TYPE_VENDOR_BILL, vendor_bill_id, error);
	if (po == NULL || bill == NULL)
		return FALSE;
	if (get_id(po, "vendor-id") != get_id(bill, "company-id"))
		return refuse(error, "the bill vendor must match the purchase order");
	if (!match_result(self, po, bill, &matched, error))
		return FALSE;
	if (!matched && !exception)
		g_object_set(po, "match-status", "mismatch", "match-exception", FALSE,
			"vendor-bill-id", vendor_bill_id, NULL);
	else if (!matched && exception)
		g_object_set(po, "match-status", "exception", "match-exception", TRUE,
			"vendor-bill-id", vendor_bill_id, NULL);
	else
		g_object_set(po, "match-status", "matched", "match-exception", FALSE,
			"vendor-bill-id", vendor_bill_id, NULL);
	if (g_object_class_find_property(G_OBJECT_GET_CLASS(bill), "purchase-order-id") != NULL)
		g_object_set(bill, "purchase-order-id", purchase_order_id, NULL);
	/* Linking the order, allocating GRNI and linking the bill are one match result. */
	if (!venture_database_begin(self->database, error))
		return FALSE;
	if (!save_owned(self, po, actor, error))
		goto fail;
	{
		g_autoptr(GError) ignored = NULL;
		g_autoptr(VentureQuery) query = NULL;
		g_autoptr(VentureEntity) found = NULL;
		g_autofree gchar *scoped = g_strdup_printf("%" G_GINT64_FORMAT ":2010",
			venture_entity_get_organization_id(po));
		grni = venture_setup_resolve_account(self->database, venture_entity_get_organization_id(po),
			"grni", "organization", 0, NULL, &ignored);
		if (grni == 0)
		{
			query = venture_query_new(VENTURE_TYPE_ACCOUNT);
			venture_query_set_organization(query, venture_entity_get_organization_id(po));
			venture_query_add_filter_string(query, "code", VENTURE_FILTER_OP_EQ, "2010", NULL);
			found = venture_database_find_one(self->database, query, NULL);
			if (found == NULL)
			{
				g_clear_object(&query);
				query = venture_query_new(VENTURE_TYPE_ACCOUNT);
				venture_query_set_organization(query, venture_entity_get_organization_id(po));
				venture_query_add_filter_string(query, "code", VENTURE_FILTER_OP_EQ, scoped, NULL);
				found = venture_database_find_one(self->database, query, NULL);
			}
			if (found != NULL)
				grni = venture_entity_get_id(found);
		}
		if (grni == 0)
		{
			refuse(error, "the goods-received-not-invoiced control account is missing");
			goto fail;
		}
	}
	bill_lines = find_rows(self, VENTURE_TYPE_VENDOR_BILL_LINE, "bill-id", vendor_bill_id, error);
	if (bill_lines == NULL)
		goto fail;
	for (i = 0; i < bill_lines->len; i++)
	{
		if (grni != 0)
			g_object_set(g_ptr_array_index(bill_lines, i), "account-id", grni, NULL);
		if (!save_owned(self, g_ptr_array_index(bill_lines, i), actor, error))
			goto fail;
	}
	if (!save_owned(self, bill, actor, error) || !venture_database_commit(self->database, error))
		goto fail;
	return TRUE;
fail:
	venture_database_rollback(self->database);
	return FALSE;
}

gboolean
venture_purchasing_check_bill_approval(VentureDatabase *database, VentureEntity *bill, GError **error)
{
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(VentureEntity) po = NULL;
	gint64 po_id = 0;
	g_autofree gchar *match = NULL;
	gboolean exception = FALSE;
	if (bill == NULL || database == NULL)
		return TRUE;
	if (g_object_class_find_property(G_OBJECT_GET_CLASS(bill), "purchase-order-id") != NULL)
		g_object_get(bill, "purchase-order-id", &po_id, NULL);
	if (po_id <= 0)
	{
		query = venture_query_new(VENTURE_TYPE_PURCHASE_ORDER);
		venture_query_set_organization(query, venture_entity_get_organization_id(bill));
		if (!venture_query_add_filter_int(query, "vendor-bill-id", VENTURE_FILTER_OP_EQ,
			venture_entity_get_id(bill), error))
			return FALSE;
		po = venture_database_find_one(database, query, error);
	}
	else
		po = venture_database_get(database, VENTURE_TYPE_PURCHASE_ORDER, po_id, error);
	if (po == NULL && (error == NULL || *error == NULL))
	{
		g_autoptr(VentureQuery) lines = venture_query_new(VENTURE_TYPE_VENDOR_BILL_LINE);
		g_autoptr(GPtrArray) rows = NULL;
		guint i;
		venture_query_set_limit(lines, 0);
		if (!venture_query_add_filter_int(lines, "bill-id", VENTURE_FILTER_OP_EQ,
			venture_entity_get_id(bill), error))
			return FALSE;
		rows = venture_database_find(database, lines, error);
		if (rows == NULL)
			return FALSE;
		for (i = 0; i < rows->len && po == NULL; i++)
		{
			gint64 line_id = 0;
			g_autoptr(VentureEntity) po_line = NULL;
			if (g_object_class_find_property(G_OBJECT_GET_CLASS(g_ptr_array_index(rows, i)),
				"purchase-order-line-id") == NULL)
				continue;
			g_object_get(g_ptr_array_index(rows, i), "purchase-order-line-id", &line_id, NULL);
			if (line_id <= 0)
				continue;
			po_line = venture_database_get(database, VENTURE_TYPE_PURCHASE_ORDER_LINE, line_id, error);
			if (po_line == NULL)
			{
				if (error != NULL && *error != NULL)
					return FALSE;
				continue;
			}
			po_id = 0;
			g_object_get(po_line, "purchase-order-id", &po_id, NULL);
			if (po_id > 0)
				po = venture_database_get(database, VENTURE_TYPE_PURCHASE_ORDER, po_id, error);
		}
	}
	if (po == NULL)
		return error != NULL && *error != NULL ? FALSE : TRUE;
	g_object_get(po, "match-status", &match, "match-exception", &exception, NULL);
	/* The order remembers one result, that of the bill matched last. It
	 * says nothing about any other bill, however good it was. */
	if (get_id(po, "vendor-bill-id") != 0 && get_id(po, "vendor-bill-id") != venture_entity_get_id(bill))
		return refuse(error, "match the supplier bill to the purchase order before approval; its last match was for another bill");
	if (g_strcmp0(match, "exception") == 0 && exception)
		return TRUE;
	if (g_strcmp0(match, "matched") == 0)
	{
		VenturePurchasingService *self = venture_purchasing_service_get(database);
		gboolean matched = FALSE;
		/* Goods may have gone back, and other bills may have come in,
		 * since the match: approval is what makes the money owed. */
		if (!match_result(self, po, bill, &matched, error))
			return FALSE;
		return matched ? TRUE : refuse(error, "three-way match no longer holds; match the bill again");
	}
	if (g_strcmp0(match, "mismatch") == 0)
		return refuse(error, "three-way match failed; approve a match exception first");
	return refuse(error, "match the supplier bill to the purchase order before approval");
}

gboolean
venture_purchasing_service_cancel(VenturePurchasingService *self, gint64 purchase_order_id,
	GDateTime *date, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureEntity) po = NULL;
	g_autofree gchar *status = NULL;
	g_autoptr(GPtrArray) lines = NULL;
	guint i;
	g_return_val_if_fail(VENTURE_IS_PURCHASING_SERVICE(self), FALSE);
	(void)date;
	po = load_po(self, purchase_order_id, error);
	if (po == NULL)
		return FALSE;
	status = status_of(po);
	if (g_strcmp0(status, "cancelled") == 0 || g_strcmp0(status, "received") == 0)
		return refuse(error, "this purchase order cannot be cancelled");
	lines = find_rows(self, VENTURE_TYPE_PURCHASE_ORDER_LINE, "purchase-order-id", purchase_order_id, error);
	if (lines == NULL)
		return FALSE;
	for (i = 0; i < lines->len; i++)
	{
		if (received_for_line(self, venture_entity_get_id(g_ptr_array_index(lines, i)), error) > 0)
			return refuse(error, "return received quantity before cancelling");
		if (error != NULL && *error != NULL)
			return FALSE;
	}
	return set_status(self, po, "cancelled", actor, error);
}

static gboolean
venture_purchasing_service_return_line_impl(VenturePurchasingService *self, gint64 purchase_order_line_id,
	gint64 quantity, GDateTime *date, const VentureActor *actor, GError **error)
{
	g_autoptr(GPtrArray) rows = NULL;
	g_autoptr(GDateTime) when = NULL;
	gint64 remaining = quantity;
	guint i;
	g_return_val_if_fail(VENTURE_IS_PURCHASING_SERVICE(self), FALSE);
	if (quantity <= 0)
		return refuse(error, "return a positive quantity");
	when = date != NULL ? g_date_time_ref(date) : venture_time_now();
	rows = find_rows(self, VENTURE_TYPE_GOODS_RECEIPT_LINE, "purchase-order-line-id",
		purchase_order_line_id, error);
	if (rows == NULL)
		return FALSE;
	if (!venture_database_begin(self->database, error))
		return FALSE;
	for (i = 0; i < rows->len && remaining > 0; i++)
	{
		VentureEntity *row = g_ptr_array_index(rows, i);
		g_autoptr(VentureMoney) unit = NULL;
		gint64 open = get_int(row, "quantity") - get_int(row, "returned-qty");
		gint64 take;
		if (open <= 0)
			continue;
		take = open < remaining ? open : remaining;
		g_object_get(row, "unit-cost", &unit, NULL);
		g_object_set(row, "returned-qty", get_int(row, "returned-qty") + take, NULL);
		if (!save_owned(self, row, actor, error) ||
			!venture_inventory_service_restore(venture_inventory_service_get(self->database),
				get_id(row, "inventory-item-id"), take, unit, when,
				venture_entity_get_id(row), "return", actor, error))
		{
			venture_database_rollback(self->database);
			return FALSE;
		}
		remaining -= take;
	}
	if (remaining > 0)
	{
		venture_database_rollback(self->database);
		return refuse(error, "cannot return more than was received");
	}
	{
		g_autoptr(VentureEntity) line = venture_database_get(self->database, VENTURE_TYPE_PURCHASE_ORDER_LINE,
			purchase_order_line_id, error);
		g_autoptr(VentureEntity) po = NULL;
		if (line == NULL)
		{
			venture_database_rollback(self->database);
			return FALSE;
		}
		po = load_po(self, get_id(line, "purchase-order-id"), error);
		if (po == NULL || !refresh_po_status(self, po, actor, error))
		{
			venture_database_rollback(self->database);
			return FALSE;
		}
	}
	return venture_database_commit(self->database, error);
}

/* Bind consent before this operation creates derived rows or enters nested
 * transactions. All generated financial effects share this root proposal. */
gboolean
venture_purchasing_service_receive_line(VenturePurchasingService *self, gint64 purchase_order_line_id,
	gint64 quantity, GDateTime *date, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureAccountingOperation) operation = NULL;
	VentureDatabase * db = self->database;
	GVariantBuilder arguments;
	g_autoptr(VentureEntity) subject = NULL;
	gboolean result;
	g_autofree gchar *date_text = NULL;
	if (db == NULL)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION, "Database is unavailable");
		return FALSE;
	}
	subject = venture_database_get(db, VENTURE_TYPE_PURCHASE_ORDER_LINE, purchase_order_line_id, error);
	if (subject == NULL)
		return FALSE;
	date_text = date != NULL ? g_date_time_format_iso8601(date) : NULL;
	g_variant_builder_init(&arguments, G_VARIANT_TYPE_VARDICT);
	g_variant_builder_add(&arguments, "{sv}", "purchase_order_line_id", g_variant_new_int64((gint64)purchase_order_line_id));
	g_variant_builder_add(&arguments, "{sv}", "quantity", g_variant_new_int64((gint64)quantity));
	g_variant_builder_add(&arguments, "{sv}", "date", g_variant_new_maybe(G_VARIANT_TYPE_STRING, date_text != NULL ? g_variant_new_string(date_text) : NULL));
	operation = venture_accounting_operation_begin(db, "purchasing-receive-line", subject, NULL,
		g_variant_builder_end(&arguments), venture_entity_get_organization_id(subject), actor, error);
	if (operation == NULL)
		return FALSE;
	result = venture_purchasing_service_receive_line_impl(self, purchase_order_line_id, quantity, date, actor, error);
	if (!result)
		return FALSE;
	if (!venture_accounting_operation_finish(operation, error))
		return FALSE;
	return result;
}

/* Bind consent before this operation creates derived rows or enters nested
 * transactions. All generated financial effects share this root proposal. */
gboolean
venture_purchasing_service_return_line(VenturePurchasingService *self, gint64 purchase_order_line_id,
	gint64 quantity, GDateTime *date, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureAccountingOperation) operation = NULL;
	VentureDatabase * db = self->database;
	GVariantBuilder arguments;
	g_autoptr(VentureEntity) subject = NULL;
	gboolean result;
	g_autofree gchar *date_text = NULL;
	if (db == NULL)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION, "Database is unavailable");
		return FALSE;
	}
	subject = venture_database_get(db, VENTURE_TYPE_PURCHASE_ORDER_LINE, purchase_order_line_id, error);
	if (subject == NULL)
		return FALSE;
	date_text = date != NULL ? g_date_time_format_iso8601(date) : NULL;
	g_variant_builder_init(&arguments, G_VARIANT_TYPE_VARDICT);
	g_variant_builder_add(&arguments, "{sv}", "purchase_order_line_id", g_variant_new_int64((gint64)purchase_order_line_id));
	g_variant_builder_add(&arguments, "{sv}", "quantity", g_variant_new_int64((gint64)quantity));
	g_variant_builder_add(&arguments, "{sv}", "date", g_variant_new_maybe(G_VARIANT_TYPE_STRING, date_text != NULL ? g_variant_new_string(date_text) : NULL));
	operation = venture_accounting_operation_begin(db, "purchasing-return-line", subject, NULL,
		g_variant_builder_end(&arguments), venture_entity_get_organization_id(subject), actor, error);
	if (operation == NULL)
		return FALSE;
	result = venture_purchasing_service_return_line_impl(self, purchase_order_line_id, quantity, date, actor, error);
	if (!result)
		return FALSE;
	if (!venture_accounting_operation_finish(operation, error))
		return FALSE;
	return result;
}

/* --- A line is in its document's currency ------------------------------------
 *
 * An order or a bill states one currency and totals its lines in it. A line
 * in another currency used to be accepted on a purchase order all the way to
 * receipt, where its cost became an inventory layer in a currency the order
 * never named. A vendor bill caught it only when issued. Both are save
 * validators, so the form, the API, an approved staged change and the
 * assistant are held to it alike.
 */

typedef struct
{
	GType		(*line_type)(void);
	GType		(*parent_type)(void);
	const gchar	*parent_field;
	const gchar	*noun;
	const gchar	*money[3];
} LineCurrencyRule;

static const LineCurrencyRule line_currency_rules[] = {
	{ venture_purchase_order_line_get_type, venture_purchase_order_get_type,
	  "purchase-order-id", "purchase order", { "unit-price", NULL, NULL } },
	{ venture_vendor_bill_line_get_type, venture_vendor_bill_get_type,
	  "bill-id", "vendor bill", { "unit-price", "tax-amount", NULL } }
};

/* The first of @line's money fields that is not in @currency, or NULL. */
static const gchar *
line_currency_mismatch(const LineCurrencyRule *rule, VentureEntity *line, const gchar *currency,
	gchar **found)
{
	guint i;

	for (i = 0; rule->money[i] != NULL; i++)
	{
		g_autoptr(VentureMoney) value = NULL;

		g_object_get(line, rule->money[i], &value, NULL);
		if (value != NULL && g_strcmp0(venture_money_get_currency(value), currency) != 0)
		{
			*found = g_strdup(venture_money_get_currency(value));
			return rule->money[i];
		}
	}
	return NULL;
}

static gboolean
validate_line_currency(VentureDatabase *database, VentureEntity *entity, VentureEntity *previous,
	gpointer user_data, GError **error)
{
	const LineCurrencyRule *rule = user_data;
	g_autoptr(VentureEntity) parent = NULL;
	g_autofree gchar *currency = NULL;
	g_autofree gchar *found = NULL;
	const gchar *field;

	(void)previous;
	/* A missing parent is the reference check's and the owning service's
	 * refusal, with their own words; this rule has nothing to compare. */
	parent = venture_database_get(database, rule->parent_type(), get_id(entity, rule->parent_field), NULL);
	if (parent == NULL)
		return TRUE;
	g_object_get(parent, "currency", &currency, NULL);
	if (currency == NULL || *currency == '\0')
		return TRUE;
	field = line_currency_mismatch(rule, entity, currency, &found);
	if (field == NULL)
		return TRUE;
	g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
		"This line's %s is in %s, but its %s is in %s; a line takes its %s's currency",
		field, found, rule->noun, currency, rule->noun);
	return FALSE;
}

static gboolean
validate_parent_currency(VentureDatabase *database, VentureEntity *entity, VentureEntity *previous,
	gpointer user_data, GError **error)
{
	const LineCurrencyRule *rule = user_data;
	g_autofree gchar *currency = NULL;
	g_autofree gchar *before = NULL;
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GPtrArray) lines = NULL;
	guint i;

	/* Only a change can strand lines: a new document has none yet. */
	if (previous == NULL)
		return TRUE;
	g_object_get(entity, "currency", &currency, NULL);
	g_object_get(previous, "currency", &before, NULL);
	if (currency == NULL || *currency == '\0' || g_strcmp0(currency, before) == 0)
		return TRUE;
	query = venture_query_new(rule->line_type());
	venture_query_set_limit(query, 0);
	if (!venture_query_add_filter_int(query, rule->parent_field, VENTURE_FILTER_OP_EQ,
		venture_entity_get_id(entity), error))
		return FALSE;
	lines = venture_database_find(database, query, error);
	if (lines == NULL)
		return FALSE;
	for (i = 0; i < lines->len; i++)
	{
		g_autofree gchar *found = NULL;

		if (line_currency_mismatch(rule, g_ptr_array_index(lines, i), currency, &found) != NULL)
		{
			g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
				"This %s has lines in %s; change them before moving it to %s",
				rule->noun, found, currency);
			return FALSE;
		}
	}
	return TRUE;
}

void
venture_purchasing_install_validators(VentureDatabase *database)
{
	guint i;

	g_return_if_fail(VENTURE_IS_DATABASE(database));
	/* Validators are per database, and the tests build several contexts
	 * over one; the second must add nothing. */
	if (g_object_get_data(G_OBJECT(database), "venture-line-currency-validators") != NULL)
		return;
	g_object_set_data(G_OBJECT(database), "venture-line-currency-validators", GINT_TO_POINTER(1));
	for (i = 0; i < G_N_ELEMENTS(line_currency_rules); i++)
	{
		venture_database_add_save_validator(database, line_currency_rules[i].line_type(),
			validate_line_currency, (gpointer)&line_currency_rules[i], NULL);
		venture_database_add_save_validator(database, line_currency_rules[i].parent_type(),
			validate_parent_currency, (gpointer)&line_currency_rules[i], NULL);
	}
}
