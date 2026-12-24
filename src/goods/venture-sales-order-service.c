/* Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later */
#include "venture.h"
#include "db/venture-database-context-private.h"
#include <string.h>

struct _VentureSalesOrderService {
	GObject parent_instance;
	VentureDatabase *database;
	VentureEntity *writing;
};
G_DEFINE_FINAL_TYPE(VentureSalesOrderService, venture_sales_order_service, G_TYPE_OBJECT)

static gboolean
refuse(GError **error, const gchar *message)
{
	g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION, "VentureSalesOrderService: %s", message);
	return FALSE;
}

static void
get_property(GObject *object, guint id, GValue *value, GParamSpec *spec)
{
	if (id == 1)
		g_value_set_object(value, VENTURE_SALES_ORDER_SERVICE(object)->database);
	else
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, spec);
}

static void
set_property(GObject *object, guint id, const GValue *value, GParamSpec *spec)
{
	VentureSalesOrderService *self = VENTURE_SALES_ORDER_SERVICE(object);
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
	VentureSalesOrderService *self = VENTURE_SALES_ORDER_SERVICE(object);
	if (self->database != NULL)
		g_object_remove_weak_pointer(G_OBJECT(self->database), (gpointer *)&self->database);
	G_OBJECT_CLASS(venture_sales_order_service_parent_class)->finalize(object);
}

static void
venture_sales_order_service_class_init(VentureSalesOrderServiceClass *klass)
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
venture_sales_order_service_init(VentureSalesOrderService *self)
{
	(void)self;
}

VentureSalesOrderService *
venture_sales_order_service_get(VentureDatabase *database)
{
	VentureSalesOrderService *self;
	g_return_val_if_fail(VENTURE_IS_DATABASE(database), NULL);
	self = g_object_get_data(G_OBJECT(database), "venture-sales-order-service");
	if (self == NULL)
	{
		self = g_object_new(VENTURE_TYPE_SALES_ORDER_SERVICE, "database", database, NULL);
		g_object_set_data_full(G_OBJECT(database), "venture-sales-order-service", self, g_object_unref);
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
save_owned(VentureSalesOrderService *self, VentureEntity *record, const VentureActor *actor, GError **error)
{
	VentureEntity *previous = self->writing;
	gboolean ok;
	venture_database_turn_take(self->database);
	previous = self->writing;
	self->writing = record;
	venture_database_permit_set(self->database, VENTURE_DB_PERMIT_SALES_ORDER_WRITING, record);
	ok = venture_database_save(self->database, record, actor, error);
	venture_database_permit_set(self->database, VENTURE_DB_PERMIT_SALES_ORDER_WRITING, previous);
	self->writing = previous;
	venture_database_turn_give(self->database);
	return ok;
}

static GPtrArray *
find_rows(VentureSalesOrderService *self, GType type, const gchar *field, gint64 id, GError **error)
{
	g_autoptr(VentureQuery) query = venture_query_new(type);
	venture_query_set_limit(query, 0);
	if (!venture_query_add_filter_int(query, field, VENTURE_FILTER_OP_EQ, id, error))
		return NULL;
	return venture_database_find(self->database, query, error);
}

static gboolean
require_open(VentureEntity *order, GError **error)
{
	g_autofree gchar *status = NULL;
	g_object_get(order, "status", &status, NULL);
	return g_strcmp0(status, "cancelled") != 0 || refuse(error, "cancelled sales orders cannot be processed");
}

static gboolean
refresh_status(VentureSalesOrderService *self, VentureEntity *order, const VentureActor *actor, GError **error)
{
	g_autoptr(GPtrArray) lines = NULL;
	gint64 ordered = 0, allocated = 0, fulfilled = 0, invoiced = 0;
	guint i;
	const gchar *status = "draft";
	lines = find_rows(self, VENTURE_TYPE_SALES_ORDER_LINE, "sales-order-id",
		venture_entity_get_id(order), error);
	if (lines == NULL)
		return FALSE;
	for (i = 0; i < lines->len; i++)
	{
		ordered += get_int(g_ptr_array_index(lines, i), "quantity");
		allocated += get_int(g_ptr_array_index(lines, i), "allocated-qty");
		fulfilled += get_int(g_ptr_array_index(lines, i), "fulfilled-qty");
		invoiced += get_int(g_ptr_array_index(lines, i), "invoiced-qty");
	}
	if (invoiced >= ordered && ordered > 0)
		status = "invoiced";
	else if (fulfilled >= ordered && ordered > 0)
		status = "fulfilled";
	else if (fulfilled > 0)
		status = "partial";
	else if (allocated > 0)
		status = "allocated";
	g_object_set(order, "status", status, NULL);
	return save_owned(self, order, actor, error);
}

gboolean
venture_sales_order_service_allocate(VentureSalesOrderService *self, gint64 sales_order_id,
	GDateTime *date, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureEntity) order = NULL;
	g_autoptr(GPtrArray) lines = NULL;
	guint i;
	g_return_val_if_fail(VENTURE_IS_SALES_ORDER_SERVICE(self), FALSE);
	(void)date;
	order = venture_database_get(self->database, VENTURE_TYPE_SALES_ORDER, sales_order_id, error);
	if (order == NULL || !require_open(order, error))
		return FALSE;
	lines = find_rows(self, VENTURE_TYPE_SALES_ORDER_LINE, "sales-order-id", sales_order_id, error);
	if (lines == NULL)
		return FALSE;
	if (!venture_database_begin(self->database, error))
		return FALSE;
	for (i = 0; i < lines->len; i++)
	{
		VentureEntity *line = g_ptr_array_index(lines, i);
		gboolean service = FALSE;
		gint64 item_id, qty, on_hand;
		g_autoptr(GPtrArray) reservations = NULL;
		guint j;
		g_object_get(line, "is-service", &service, NULL);
		if (service)
		{
			g_object_set(line, "allocated-qty", get_int(line, "quantity"), NULL);
			if (!save_owned(self, line, actor, error))
				goto fail;
			continue;
		}
		item_id = get_id(line, "inventory-item-id");
		qty = get_int(line, "quantity");
		if (item_id <= 0)
			goto fail_msg;
		on_hand = venture_inventory_service_on_hand(venture_inventory_service_get(self->database),
			item_id, NULL, error);
		if (error != NULL && *error != NULL)
			goto fail;
		/* Existing unshipped allocations already promise these units to another line. */
		reservations = find_rows(self, VENTURE_TYPE_SALES_ORDER_LINE, "inventory-item-id", item_id, error);
		if (reservations == NULL)
			goto fail;
		for (j = 0; j < reservations->len; j++)
		{
			VentureEntity *other = g_ptr_array_index(reservations, j);
			g_autoptr(VentureEntity) other_order = NULL;
			g_autofree gchar *status = NULL;
			gint64 reserved;
			if (venture_entity_get_id(other) == venture_entity_get_id(line))
				continue;
			other_order = venture_database_get(self->database, VENTURE_TYPE_SALES_ORDER,
				get_id(other, "sales-order-id"), error);
			if (other_order == NULL)
				goto fail;
			g_object_get(other_order, "status", &status, NULL);
			if (g_strcmp0(status, "cancelled") == 0)
				continue;
			reserved = MAX((gint64)0, get_int(other, "allocated-qty") - get_int(other, "fulfilled-qty"));
			on_hand -= MIN(MAX((gint64)0, on_hand), reserved);
		}
		if (on_hand < qty - get_int(line, "fulfilled-qty"))
		{
			refuse(error, "not enough stock to allocate");
			goto fail;
		}
		g_object_set(line, "allocated-qty", qty, NULL);
		if (!save_owned(self, line, actor, error))
			goto fail;
	}
	if (!refresh_status(self, order, actor, error) || !venture_database_commit(self->database, error))
		goto fail;
	return TRUE;
fail_msg:
	refuse(error, "stocked lines need an inventory item");
fail:
	venture_database_rollback(self->database);
	return FALSE;
}

static gboolean
venture_sales_order_service_ship_line_impl(VentureSalesOrderService *self, gint64 sales_order_line_id,
	gint64 quantity, GDateTime *date, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureEntity) line = NULL;
	g_autoptr(VentureEntity) order = NULL;
	g_autoptr(VentureFulfillment) fulfillment = NULL;
	g_autoptr(GDateTime) when = NULL;
	gboolean service = FALSE;
	gint64 allocated, fulfilled, open, item_id;
	g_return_val_if_fail(VENTURE_IS_SALES_ORDER_SERVICE(self), FALSE);
	if (quantity <= 0)
		return refuse(error, "ship a positive quantity");
	line = venture_database_get(self->database, VENTURE_TYPE_SALES_ORDER_LINE, sales_order_line_id, error);
	if (line == NULL)
		return FALSE;
	g_object_get(line, "is-service", &service, NULL);
	if (service)
		return refuse(error, "service lines are not shipped");
	allocated = get_int(line, "allocated-qty");
	fulfilled = get_int(line, "fulfilled-qty");
	open = allocated - fulfilled;
	if (quantity > open)
		return refuse(error, "cannot ship more than the allocated remainder");
	item_id = get_id(line, "inventory-item-id");
	when = date != NULL ? g_date_time_ref(date) : venture_time_now();
	order = venture_database_get(self->database, VENTURE_TYPE_SALES_ORDER, get_id(line, "sales-order-id"), error);
	if (order == NULL || !require_open(order, error))
		return FALSE;
	if (!venture_database_begin(self->database, error))
		return FALSE;
	if (!venture_inventory_service_issue(venture_inventory_service_get(self->database), item_id, quantity, when,
		"fulfillment", sales_order_line_id, actor, NULL, error))
		goto fail;
	fulfillment = venture_fulfillment_new();
	g_object_set(fulfillment, "sales-order-id", venture_entity_get_id(order),
		"sales-order-line-id", sales_order_line_id, "quantity", quantity,
		"shipped-at", when, "status", "shipped", NULL);
	venture_entity_set_organization_id(VENTURE_ENTITY(fulfillment), venture_entity_get_organization_id(order));
	if (!save_owned(self, VENTURE_ENTITY(fulfillment), actor, error))
		goto fail;
	g_object_set(line, "fulfilled-qty", fulfilled + quantity, NULL);
	if (!save_owned(self, line, actor, error) || !refresh_status(self, order, actor, error) ||
		!venture_database_commit(self->database, error))
		goto fail;
	return TRUE;
fail:
	venture_database_rollback(self->database);
	return FALSE;
}

/*
 * Names, on each line of @invoice, the order line it bills. The document
 * service wrote one invoice line per billed line, in the same order; an
 * order may be billed by several invoices, so its own invoice-id could not
 * say which of them billed what.
 */
static gboolean
link_lines(VentureSalesOrderService *self, VentureEntity *invoice, GPtrArray *billed,
	const VentureActor *actor, GError **error)
{
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_INVOICE_LINE);
	g_autoptr(GPtrArray) lines = NULL;
	guint i;
	venture_query_set_limit(query, 0);
	if (!venture_query_add_filter_int(query, "invoice-id", VENTURE_FILTER_OP_EQ, venture_entity_get_id(invoice), error) ||
		!venture_query_add_order(query, "position", VENTURE_SORT_ASCENDING, error) ||
		!venture_query_add_order(query, "id", VENTURE_SORT_ASCENDING, error))
		return FALSE;
	lines = venture_database_find(self->database, query, error);
	if (lines == NULL)
		return FALSE;
	if (lines->len != billed->len)
		return refuse(error, "the invoice does not have one line per billed order line");
	for (i = 0; i < lines->len; i++)
	{
		g_object_set(g_ptr_array_index(lines, i), "sales-order-line-id",
			venture_entity_get_id(g_ptr_array_index(billed, i)), NULL);
		if (!save_owned(self, g_ptr_array_index(lines, i), actor, error))
			return FALSE;
	}
	return TRUE;
}

static gboolean
invoice_qty(VentureSalesOrderService *self, gint64 sales_order_id, gboolean fulfilled_only,
	GDateTime *date, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureEntity) order = NULL;
	g_autoptr(GPtrArray) lines = NULL;
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autoptr(JsonNode) spec = NULL;
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(GDateTime) when = NULL;
	g_autoptr(GPtrArray) billed = g_ptr_array_new();
	gboolean any = FALSE;
	guint i;
	order = venture_database_get(self->database, VENTURE_TYPE_SALES_ORDER, sales_order_id, error);
	if (order == NULL || !require_open(order, error))
		return FALSE;
	lines = find_rows(self, VENTURE_TYPE_SALES_ORDER_LINE, "sales-order-id", sales_order_id, error);
	if (lines == NULL)
		return FALSE;
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "company_id");
	json_builder_add_int_value(builder, get_id(order, "company-id"));
	json_builder_set_member_name(builder, "lines");
	json_builder_begin_array(builder);
	for (i = 0; i < lines->len; i++)
	{
		VentureEntity *line = g_ptr_array_index(lines, i);
		g_autofree gchar *description = NULL;
		g_autoptr(VentureMoney) price = NULL;
		g_autofree gchar *price_text = NULL;
		gboolean service = FALSE;
		gint64 billable, invoiced, remaining;
		g_object_get(line, "is-service", &service, "description", &description, "unit-price", &price, NULL);
		invoiced = get_int(line, "invoiced-qty");
		billable = service ? get_int(line, "quantity") : get_int(line, "fulfilled-qty");
		if (!service && !fulfilled_only)
			billable = get_int(line, "quantity");
		remaining = billable - invoiced;
		if (remaining <= 0)
			continue;
		if (!service && get_int(line, "fulfilled-qty") < remaining && !service)
		{
			if (!fulfilled_only)
				return refuse(error, "cannot invoice more than the fulfilled quantity");
		}
		if (!service && fulfilled_only == FALSE && get_int(line, "fulfilled-qty") < get_int(line, "quantity") - invoiced)
			return refuse(error, "cannot invoice more than the fulfilled quantity");
		any = TRUE;
		json_builder_begin_object(builder);
		json_builder_set_member_name(builder, "description");
		json_builder_add_string_value(builder, description != NULL ? description : "Item");
		json_builder_set_member_name(builder, "quantity");
		json_builder_add_int_value(builder, remaining);
		json_builder_set_member_name(builder, "product_id");
		json_builder_add_int_value(builder, get_id(line, "product-id"));
		if (price != NULL)
		{
			price_text = venture_money_to_string(price);
			json_builder_set_member_name(builder, "unit_price");
			json_builder_add_string_value(builder, price_text);
		}
		json_builder_end_object(builder);
		g_object_set(line, "invoiced-qty", invoiced + remaining, NULL);
		g_ptr_array_add(billed, line);
	}
	json_builder_end_array(builder);
	json_builder_set_member_name(builder, "send");
	json_builder_add_boolean_value(builder, FALSE);
	json_builder_end_object(builder);
	if (!any)
		return refuse(error, "nothing remains to invoice");
	if (!fulfilled_only)
	{
		for (i = 0; i < lines->len; i++)
		{
			gboolean service = FALSE;
			g_object_get(g_ptr_array_index(lines, i), "is-service", &service, NULL);
			if (!service && get_int(g_ptr_array_index(lines, i), "fulfilled-qty") <
				get_int(g_ptr_array_index(lines, i), "quantity"))
				return refuse(error, "cannot invoice more than the fulfilled quantity");
		}
	}
	spec = json_builder_get_root(builder);
	when = date != NULL ? g_date_time_ref(date) : venture_time_now();
	(void)when;
	if (!venture_database_begin(self->database, error))
		return FALSE;
	invoice = venture_document_service_compose_invoice(venture_document_service_get(self->database),
		venture_entity_get_organization_id(order), json_node_get_object(spec), actor, error);
	if (invoice == NULL || !link_lines(self, invoice, billed, actor, error))
		goto fail;
	for (i = 0; i < lines->len; i++)
	{
		if (!save_owned(self, g_ptr_array_index(lines, i), actor, error))
			goto fail;
	}
	g_object_set(order, "invoice-id", venture_entity_get_id(invoice), NULL);
	if (!save_owned(self, order, actor, error))
		goto fail;
	if (!venture_settlement_service_transition(venture_settlement_service_get(self->database),
		VENTURE_INVOICE(invoice), "sent", date, actor, error))
		goto fail;
	if (!refresh_status(self, order, actor, error) || !venture_database_commit(self->database, error))
		goto fail;
	return TRUE;
fail:
	venture_database_rollback(self->database);
	return FALSE;
}

/* The order line that invoice line @line billed, for an invoice from before
 * lines named it: the one with the same product, wording and price that
 * still counts at least as many units. @taken holds the lines used so far. */
static VentureEntity *
guess_line(GPtrArray *order_lines, GHashTable *taken, VentureEntity *line, gint64 quantity)
{
	g_autofree gchar *text = NULL;
	g_autoptr(VentureMoney) price = NULL;
	guint i;
	g_object_get(line, "description", &text, "unit-price", &price, NULL);
	for (i = 0; i < order_lines->len; i++)
	{
		VentureEntity *candidate = g_ptr_array_index(order_lines, i);
		g_autofree gchar *wording = NULL;
		g_autoptr(VentureMoney) unit = NULL;
		g_object_get(candidate, "description", &wording, "unit-price", &unit, NULL);
		if (g_hash_table_contains(taken, candidate) ||
			get_id(candidate, "product-id") != get_id(line, "product-id") ||
			g_strcmp0(wording != NULL ? wording : "Item", text) != 0 ||
			price == NULL || unit == NULL || !venture_money_equal(price, unit) ||
			get_int(candidate, "invoiced-qty") < quantity)
			continue;
		return candidate;
	}
	return NULL;
}

/* Takes @quantity billed units off @line. */
static gboolean
unbill_line(VentureSalesOrderService *self, VentureEntity *line, gint64 quantity,
	const VentureActor *actor, GError **error)
{
	g_object_set(line, "invoiced-qty", MAX((gint64)0, get_int(line, "invoiced-qty") - quantity), NULL);
	return save_owned(self, line, actor, error);
}

static gint64
line_units(VentureEntity *line)
{
	gdouble quantity = 0;
	g_object_get(line, "quantity", &quantity, NULL);
	/* Order quantities are whole units; the invoice line holds the same
	 * number in the shape every invoice line has. */
	return (gint64)(quantity + 0.5);
}

/* The status and the invoice link of an order after some of it is unbilled. */
static gboolean
release_order(VentureSalesOrderService *self, VentureEntity *order, gint64 invoice_id,
	const VentureActor *actor, GError **error)
{
	if (get_id(order, "invoice-id") == invoice_id)
		g_object_set(order, "invoice-id", (gint64)0, NULL);
	return refresh_status(self, order, actor, error);
}

static gboolean
release_invoice(VentureSalesOrderService *self, VentureEntity *invoice, const VentureActor *actor, GError **error)
{
	g_autoptr(GPtrArray) lines = find_rows(self, VENTURE_TYPE_INVOICE_LINE, "invoice-id",
		venture_entity_get_id(invoice), error);
	g_autoptr(GPtrArray) orders = NULL;
	g_autoptr(GHashTable) released = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
	GHashTableIter iter;
	gpointer key;
	guint i, j;
	if (lines == NULL)
		return FALSE;
	for (i = 0; i < lines->len; i++)
	{
		VentureEntity *line = g_ptr_array_index(lines, i);
		g_autoptr(VentureEntity) order_line = NULL;
		gint64 order_id, line_id = get_id(line, "sales-order-line-id");
		if (line_id == 0 || venture_entity_is_deleted(line))
			continue;
		order_line = venture_database_get(self->database, VENTURE_TYPE_SALES_ORDER_LINE, line_id, error);
		if (order_line == NULL)
			return error == NULL || *error != NULL ? FALSE :
				refuse(error, "the sales order line the invoice billed does not exist");
		if (venture_entity_get_organization_id(order_line) != venture_entity_get_organization_id(invoice))
			return refuse(error, "the invoice billed another organization's sales order");
		if (!unbill_line(self, order_line, line_units(line), actor, error))
			return FALSE;
		order_id = get_id(order_line, "sales-order-id");
		g_hash_table_add(released, g_memdup2(&order_id, sizeof order_id));
	}
	g_hash_table_iter_init(&iter, released);
	while (g_hash_table_iter_next(&iter, &key, NULL))
	{
		g_autoptr(VentureEntity) order = venture_database_get(self->database, VENTURE_TYPE_SALES_ORDER,
			*(gint64 *)key, error);
		if (order == NULL)
			return error == NULL || *error != NULL ? FALSE : refuse(error, "the billed sales order does not exist");
		if (!release_order(self, order, venture_entity_get_id(invoice), actor, error))
			return FALSE;
	}
	if (g_hash_table_size(released) > 0)
		return TRUE;
	/* An invoice from before the lines were named: its order still points at
	 * it when it was the order's last one. */
	orders = find_rows(self, VENTURE_TYPE_SALES_ORDER, "invoice-id", venture_entity_get_id(invoice), error);
	if (orders == NULL)
		return FALSE;
	for (i = 0; i < orders->len; i++)
	{
		VentureEntity *order = g_ptr_array_index(orders, i);
		g_autoptr(GPtrArray) order_lines = NULL;
		g_autoptr(GHashTable) taken = g_hash_table_new(NULL, NULL);
		if (venture_entity_get_organization_id(order) != venture_entity_get_organization_id(invoice))
			continue;
		order_lines = find_rows(self, VENTURE_TYPE_SALES_ORDER_LINE, "sales-order-id",
			venture_entity_get_id(order), error);
		if (order_lines == NULL)
			return FALSE;
		for (j = 0; j < lines->len; j++)
		{
			VentureEntity *line = g_ptr_array_index(lines, j);
			gint64 units = line_units(line);
			VentureEntity *order_line = venture_entity_is_deleted(line) ? NULL :
				guess_line(order_lines, taken, line, units);
			if (order_line == NULL)
				continue;
			g_hash_table_add(taken, order_line);
			if (!unbill_line(self, order_line, units, actor, error))
				return FALSE;
		}
		/* An imported order whose lines the invoice does not repeat keeps
		 * its counters: nothing here says what to take off. */
		if (g_hash_table_size(taken) > 0 &&
			!release_order(self, order, venture_entity_get_id(invoice), actor, error))
			return FALSE;
	}
	return TRUE;
}

gboolean
venture_sales_order_service_release_invoice(VentureSalesOrderService *self, VentureEntity *invoice,
	const VentureActor *actor, GError **error)
{
	g_return_val_if_fail(VENTURE_IS_SALES_ORDER_SERVICE(self), FALSE);
	g_return_val_if_fail(VENTURE_IS_INVOICE(invoice), FALSE);
	if (self->database == NULL)
		return refuse(error, "the database is unavailable");
	/* Without the goods types there are no orders to release. */
	if (venture_entity_registry_lookup(venture_entity_registry_get_default(), "sales_order") == G_TYPE_INVALID)
		return TRUE;
	if (!venture_database_begin(self->database, error))
		return FALSE;
	if (!release_invoice(self, invoice, actor, error))
	{
		venture_database_rollback(self->database);
		return FALSE;
	}
	return venture_database_commit(self->database, error);
}

static gboolean
venture_sales_order_service_invoice_impl(VentureSalesOrderService *self, gint64 sales_order_id,
	GDateTime *date, const VentureActor *actor, GError **error)
{
	g_return_val_if_fail(VENTURE_IS_SALES_ORDER_SERVICE(self), FALSE);
	return invoice_qty(self, sales_order_id, FALSE, date, actor, error);
}

static gboolean
venture_sales_order_service_invoice_fulfilled_impl(VentureSalesOrderService *self, gint64 sales_order_id,
	GDateTime *date, const VentureActor *actor, GError **error)
{
	g_return_val_if_fail(VENTURE_IS_SALES_ORDER_SERVICE(self), FALSE);
	return invoice_qty(self, sales_order_id, TRUE, date, actor, error);
}

gboolean
venture_sales_order_service_cancel(VentureSalesOrderService *self, gint64 sales_order_id,
	GDateTime *date, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureEntity) order = NULL;
	g_autoptr(GPtrArray) lines = NULL;
	guint i;
	g_return_val_if_fail(VENTURE_IS_SALES_ORDER_SERVICE(self), FALSE);
	(void)date;
	order = venture_database_get(self->database, VENTURE_TYPE_SALES_ORDER, sales_order_id, error);
	if (order == NULL)
		return FALSE;
	lines = find_rows(self, VENTURE_TYPE_SALES_ORDER_LINE, "sales-order-id", sales_order_id, error);
	if (lines == NULL)
		return FALSE;
	for (i = 0; i < lines->len; i++)
	{
		if (get_int(g_ptr_array_index(lines, i), "fulfilled-qty") > 0 ||
			get_int(g_ptr_array_index(lines, i), "invoiced-qty") > 0)
			return refuse(error, "fulfilled or invoiced sales orders cannot be cancelled");
	}
	g_object_set(order, "status", "cancelled", NULL);
	return save_owned(self, order, actor, error);
}

/* Bind consent before this operation creates derived rows or enters nested
 * transactions. All generated financial effects share this root proposal. */
gboolean
venture_sales_order_service_ship_line(VentureSalesOrderService *self, gint64 sales_order_line_id,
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
	subject = venture_database_get(db, VENTURE_TYPE_SALES_ORDER_LINE, sales_order_line_id, error);
	if (subject == NULL)
		return FALSE;
	date_text = date != NULL ? g_date_time_format_iso8601(date) : NULL;
	g_variant_builder_init(&arguments, G_VARIANT_TYPE_VARDICT);
	g_variant_builder_add(&arguments, "{sv}", "sales_order_line_id", g_variant_new_int64((gint64)sales_order_line_id));
	g_variant_builder_add(&arguments, "{sv}", "quantity", g_variant_new_int64((gint64)quantity));
	g_variant_builder_add(&arguments, "{sv}", "date", g_variant_new_maybe(G_VARIANT_TYPE_STRING, date_text != NULL ? g_variant_new_string(date_text) : NULL));
	operation = venture_accounting_operation_begin(db, "sales-order-ship-line", subject, NULL,
		g_variant_builder_end(&arguments), venture_entity_get_organization_id(subject), actor, error);
	if (operation == NULL)
		return FALSE;
	result = venture_sales_order_service_ship_line_impl(self, sales_order_line_id, quantity, date, actor, error);
	if (!result)
		return FALSE;
	if (!venture_accounting_operation_finish(operation, error))
		return FALSE;
	return result;
}

/* Bind consent before this operation creates derived rows or enters nested
 * transactions. All generated financial effects share this root proposal. */
gboolean
venture_sales_order_service_invoice(VentureSalesOrderService *self, gint64 sales_order_id,
	GDateTime *date, const VentureActor *actor, GError **error)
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
	subject = venture_database_get(db, VENTURE_TYPE_SALES_ORDER, sales_order_id, error);
	if (subject == NULL)
		return FALSE;
	date_text = date != NULL ? g_date_time_format_iso8601(date) : NULL;
	g_variant_builder_init(&arguments, G_VARIANT_TYPE_VARDICT);
	g_variant_builder_add(&arguments, "{sv}", "sales_order_id", g_variant_new_int64((gint64)sales_order_id));
	g_variant_builder_add(&arguments, "{sv}", "date", g_variant_new_maybe(G_VARIANT_TYPE_STRING, date_text != NULL ? g_variant_new_string(date_text) : NULL));
	operation = venture_accounting_operation_begin(db, "sales-order-invoice", subject, NULL,
		g_variant_builder_end(&arguments), venture_entity_get_organization_id(subject), actor, error);
	if (operation == NULL)
		return FALSE;
	result = venture_sales_order_service_invoice_impl(self, sales_order_id, date, actor, error);
	if (!result)
		return FALSE;
	if (!venture_accounting_operation_finish(operation, error))
		return FALSE;
	return result;
}

/* Bind consent before this operation creates derived rows or enters nested
 * transactions. All generated financial effects share this root proposal. */
gboolean
venture_sales_order_service_invoice_fulfilled(VentureSalesOrderService *self, gint64 sales_order_id,
	GDateTime *date, const VentureActor *actor, GError **error)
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
	subject = venture_database_get(db, VENTURE_TYPE_SALES_ORDER, sales_order_id, error);
	if (subject == NULL)
		return FALSE;
	date_text = date != NULL ? g_date_time_format_iso8601(date) : NULL;
	g_variant_builder_init(&arguments, G_VARIANT_TYPE_VARDICT);
	g_variant_builder_add(&arguments, "{sv}", "sales_order_id", g_variant_new_int64((gint64)sales_order_id));
	g_variant_builder_add(&arguments, "{sv}", "date", g_variant_new_maybe(G_VARIANT_TYPE_STRING, date_text != NULL ? g_variant_new_string(date_text) : NULL));
	operation = venture_accounting_operation_begin(db, "sales-order-invoice-fulfilled", subject, NULL,
		g_variant_builder_end(&arguments), venture_entity_get_organization_id(subject), actor, error);
	if (operation == NULL)
		return FALSE;
	result = venture_sales_order_service_invoice_fulfilled_impl(self, sales_order_id, date, actor, error);
	if (!result)
		return FALSE;
	if (!venture_accounting_operation_finish(operation, error))
		return FALSE;
	return result;
}

gboolean
venture_sales_order_service_set_draft_deleted(VentureSalesOrderService *self,
	VentureEntity *record, gboolean deleted, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureEntity) stored = NULL;
	g_autoptr(VentureEntity) parent = NULL;
	g_autoptr(GPtrArray) lines = NULL;
	g_autofree gchar *status = NULL;
	VentureEntity *previous;
	gboolean ok;
	g_return_val_if_fail(VENTURE_IS_SALES_ORDER_SERVICE(self), FALSE);
	if (!VENTURE_IS_SALES_ORDER(record) && !VENTURE_IS_SALES_ORDER_LINE(record))
		return refuse(error, "only sales order drafts can be retired here");
	if (!venture_database_begin(self->database, error)) return FALSE;
	stored = venture_database_get(self->database, G_OBJECT_TYPE(record), venture_entity_get_id(record), error);
	if (stored == NULL) goto fail;
	parent = VENTURE_IS_SALES_ORDER(stored) ? g_object_ref(stored) :
		venture_database_get(self->database, VENTURE_TYPE_SALES_ORDER, get_id(stored, "sales-order-id"), error);
	if (parent == NULL) goto fail;
	g_object_get(parent, "status", &status, NULL);
	if (g_strcmp0(status, "draft") != 0)
	{
		refuse(error, "only a draft sales order can be retired");
		goto fail;
	}
	if (VENTURE_IS_SALES_ORDER_LINE(stored))
	{
		if (!deleted && venture_entity_is_deleted(parent))
		{
			refuse(error, "restore the draft parent before its lines");
			goto fail;
		}
		if (get_int(stored, "allocated-qty") != 0 || get_int(stored, "fulfilled-qty") != 0 || get_int(stored, "invoiced-qty") != 0)
		{
			refuse(error, "a line with goods history cannot be retired");
			goto fail;
		}
	}
	else if (deleted)
	{
		lines = find_rows(self, VENTURE_TYPE_SALES_ORDER_LINE, "sales-order-id", venture_entity_get_id(stored), error);
		if (lines == NULL) goto fail;
		if (lines->len > 0)
		{
			refuse(error, "retire the draft's own lines before its header");
			goto fail;
		}
	}
	previous = self->writing;
	venture_database_turn_take(self->database);
	previous = self->writing;
	self->writing = stored;
	venture_database_permit_set(self->database, VENTURE_DB_PERMIT_SALES_ORDER_WRITING, stored);
	ok = deleted ? venture_database_delete(self->database, stored, actor, error) :
		venture_database_restore(self->database, stored, actor, error);
	venture_database_permit_set(self->database, VENTURE_DB_PERMIT_SALES_ORDER_WRITING, previous);
	self->writing = previous;
	venture_database_turn_give(self->database);
	if (!ok || !venture_database_commit(self->database, error)) goto fail;
	return TRUE;
fail:
	venture_database_rollback(self->database);
	return FALSE;
}

/* A source CRM shipment is historical evidence, not a request to consume
 * today's inventory. Imported lines deliberately carry no inventory item. */
gboolean
venture_sales_order_service_import_history(VentureSalesOrderService *self, VentureSalesOrder *order,
	const gchar *status, GDateTime *shipped_at, GPtrArray *lines,
	const VentureActor *actor, GError **error)
{
	g_autoptr(VentureEntity) stored = NULL;
	g_autofree gchar *old_status = NULL;
	VentureEntity *record = VENTURE_ENTITY(order);
	gint64 org = venture_entity_get_organization_id(record);
	gboolean ok = FALSE;
	g_autoptr(GDateTime) ordered_at = NULL, now = g_date_time_new_now_utc();
	gint64 total = 0, shipped = 0, billed = 0, reserved = 0;
	guint i;
	if (g_strcmp0(status, "allocated") && g_strcmp0(status, "partial") &&
		g_strcmp0(status, "fulfilled") && g_strcmp0(status, "invoiced") && g_strcmp0(status, "cancelled"))
		return refuse(error, "invalid source sales order status");
	g_object_get(record, "ordered-at", &ordered_at, NULL);
	if (ordered_at == NULL || g_date_time_compare(ordered_at, now) > 0 ||
		(shipped_at != NULL && (g_date_time_compare(shipped_at, ordered_at) < 0 || g_date_time_compare(shipped_at, now) > 0)))
		return refuse(error, "historical orders need ordered original dates");
	if (!venture_database_begin(self->database, error)) return FALSE;
	stored = venture_database_get(self->database, VENTURE_TYPE_SALES_ORDER, venture_entity_get_id(record), error);
	if (stored == NULL) goto done;
	g_object_get(stored, "status", &old_status, NULL);
	if (g_strcmp0(old_status, "draft") || venture_entity_get_version(record) != venture_entity_get_version(stored)) {
		refuse(error, "historical order requires an unchanged draft"); goto done;
	}
	for (i = 0; i < lines->len; i++) {
		VentureEntity *line = g_ptr_array_index(lines, i);
		gint64 quantity, allocated, fulfilled, invoiced;
		if (!VENTURE_IS_SALES_ORDER_LINE(line) || venture_entity_get_organization_id(line) != org ||
			get_id(line, "sales-order-id") != venture_entity_get_id(record) || get_id(line, "inventory-item-id") != 0) {
			refuse(error, "source order lines must belong to this order without current inventory reservations"); goto done;
		}
		quantity = get_int(line, "quantity"); allocated = get_int(line, "allocated-qty");
		fulfilled = get_int(line, "fulfilled-qty"); invoiced = get_int(line, "invoiced-qty");
		if (quantity <= 0 || allocated < 0 || allocated > quantity || fulfilled < 0 || fulfilled > quantity ||
			invoiced < 0 || invoiced > quantity || (fulfilled > 0 && shipped_at == NULL)) {
			refuse(error, "historical order quantities or shipment date are invalid"); goto done;
		}
		total += quantity; shipped += fulfilled; billed += invoiced; reserved += allocated;
		if (!save_owned(self, line, actor, error)) goto done;
		if (fulfilled > 0) {
			g_autoptr(VentureFulfillment) shipment = venture_fulfillment_new();
			venture_entity_set_organization_id(VENTURE_ENTITY(shipment), org);
			g_object_set(shipment, "sales-order-id", venture_entity_get_id(record), "sales-order-line-id", venture_entity_get_id(line),
				"quantity", fulfilled, "shipped-at", shipped_at, "status", "shipped", "memo", "Imported CRM shipment", NULL);
			if (!save_owned(self, VENTURE_ENTITY(shipment), actor, error)) goto done;
		}
	}
	if ((!g_strcmp0(status, "fulfilled") && (total <= 0 || shipped != total)) ||
		(!g_strcmp0(status, "partial") && (shipped <= 0 || shipped >= total)) ||
		(!g_strcmp0(status, "invoiced") && (total <= 0 || billed != total)) ||
		(!g_strcmp0(status, "allocated") && reserved <= 0)) {
		refuse(error, "source order quantities do not reconcile to its status"); goto done;
	}
	if (!g_strcmp0(status, "invoiced") && get_id(record, "invoice-id") == 0) {
		refuse(error, "an invoiced source order needs its imported or matched invoice"); goto done;
	}
	g_object_set(record, "status", status, NULL);
	ok = save_owned(self, record, actor, error);
done:
	if (ok) return venture_database_commit(self->database, error);
	venture_database_rollback(self->database);
	return FALSE;
}
