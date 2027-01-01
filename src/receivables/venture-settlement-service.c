/* Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later */
#include "venture.h"
#include "db/venture-database-context-private.h"
#include "receivables/venture-settlement-private.h"
#include "util/venture-time-util-private.h"

#include <vk-kernels.h>

#include <string.h>

struct _VentureSettlementService
{
	GObject parent_instance;
	/* The database owns this service. A retained service cannot keep its
	 * database alive forever, or dereference it after destruction. */
	VentureDatabase *database;
	VentureInvoiceStateMachine *machine;
	VentureEntity *writing;
	gboolean busy;
	gint64 cash_account;
	gint64 receivable_account;
	gint64 income_account;
	gint64 tax_account;
	/* The business zone every generated calendar date is read in; bound
	 * from locale.timezone by the context, local when unbound. */
	gchar *timezone;
};

/* Bind service-level account overrides as well as persisted policy to consent.
 * Nested operations inherit the already authorized whole-command scope. */
static VentureAccountingOperation *
accounting_operation(VentureSettlementService *self, const gchar *name, VentureEntity *subject,
	GPtrArray *details, GVariant *arguments, gint64 org, const VentureActor *actor, GError **error)
{
	return venture_accounting_operation_begin(self->database, name, subject, details,
		g_variant_new("(xxxxv)", self->cash_account, self->receivable_account, self->income_account, self->tax_account,
			arguments != NULL ? arguments : g_variant_new_tuple(NULL, 0)), org, actor, error);
}

/* ISO dates preserve explicit instants without introducing generated IDs. */
static GVariant *
operation_date(GDateTime *date, const gchar *state)
{
	g_autofree gchar *text = date != NULL ? g_date_time_format_iso8601(date) : NULL;
	return g_variant_new("(ss)", text != NULL ? text : "", state != NULL ? state : "");
}

enum
{
	PROP_0,
	PROP_DATABASE,
	PROP_STATE_MACHINE,
	PROP_CASH_ACCOUNT,
	PROP_RECEIVABLE_ACCOUNT,
	PROP_INCOME_ACCOUNT,
	PROP_TAX_ACCOUNT,
	PROP_TIMEZONE,
	N_PROPERTIES
};

G_DEFINE_FINAL_TYPE(VentureSettlementService, venture_settlement_service, G_TYPE_OBJECT)

static gboolean check_invoice_edit(VentureSettlementService *self, VentureEntity *record,
	VentureEntity *previous, GError **error);

/* How a migrated document reaches the ledger. It keeps its own issue and due
 * dates for aging, statements and chronology, but its journal posts at the
 * cutover instant against opening clearing rather than income and tax: that
 * revenue and tax were recognised, and possibly filed, by the source system.
 * Posting them again on the document date would put last year's sales into
 * this year's P&L and last quarter's tax into this quarter's return. */
typedef struct
{
	GDateTime *opening_at;
	gint64 clearing_account;
	const gchar *number_suffix;
} OpeningPosting;

static gboolean
refuse(GError **error, VentureError code, const gchar *message)
{
	g_set_error(error, VENTURE_ERROR, code, "VentureSettlementService: %s", message);
	return FALSE;
}

static void
service_get_property(GObject *object, guint id, GValue *value, GParamSpec *spec)
{
	VentureSettlementService *self;

	self = VENTURE_SETTLEMENT_SERVICE(object);
	switch (id)
	{
	case PROP_DATABASE: g_value_set_object(value, self->database); break;
	case PROP_STATE_MACHINE: g_value_set_object(value, self->machine); break;
	case PROP_CASH_ACCOUNT: g_value_set_int64(value, self->cash_account); break;
	case PROP_RECEIVABLE_ACCOUNT: g_value_set_int64(value, self->receivable_account); break;
	case PROP_INCOME_ACCOUNT: g_value_set_int64(value, self->income_account); break;
	case PROP_TAX_ACCOUNT: g_value_set_int64(value, self->tax_account); break;
	case PROP_TIMEZONE: g_value_set_string(value, self->timezone); break;
	default: G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, spec);
	}
}

static void
service_set_property(GObject *object, guint id, const GValue *value, GParamSpec *spec)
{
	VentureSettlementService *self;

	self = VENTURE_SETTLEMENT_SERVICE(object);
	switch (id)
	{
	case PROP_DATABASE:
		self->database = g_value_get_object(value);
		if (self->database != NULL)
			g_object_add_weak_pointer(G_OBJECT(self->database), (gpointer *)&self->database);
		break;
	case PROP_CASH_ACCOUNT: self->cash_account = g_value_get_int64(value); break;
	case PROP_RECEIVABLE_ACCOUNT: self->receivable_account = g_value_get_int64(value); break;
	case PROP_INCOME_ACCOUNT: self->income_account = g_value_get_int64(value); break;
	case PROP_TAX_ACCOUNT: self->tax_account = g_value_get_int64(value); break;
	case PROP_TIMEZONE:
		g_free(self->timezone);
		self->timezone = g_value_dup_string(value);
		/* Empty is the process zone, which venture_time_today(NULL)
		 * already is, so it is not a business calendar to follow. */
		venture_time_watch_business_service(self,
			(NULL != self->timezone) && ('\0' != self->timezone[0]));
		break;
	default: G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, spec);
	}
}

static void
service_finalize(GObject *object)
{
	VentureSettlementService *self;

	self = VENTURE_SETTLEMENT_SERVICE(object);
	if (self->database != NULL)
		g_object_remove_weak_pointer(G_OBJECT(self->database), (gpointer *)&self->database);
	g_clear_object(&self->machine);
	g_clear_pointer(&self->timezone, g_free);
	G_OBJECT_CLASS(venture_settlement_service_parent_class)->finalize(object);
}

/* The parser asks this instead of naming the settlement type. The core
 * library is compiled without that type, and this is the one function
 * that already answers the business date. */
static GDateTime *
settlement_business_today(gpointer service)
{
	return venture_settlement_service_today(VENTURE_SETTLEMENT_SERVICE(service));
}

static void
venture_settlement_service_class_init(VentureSettlementServiceClass *klass)
{
	GObjectClass *object_class;

	object_class = G_OBJECT_CLASS(klass);
	object_class->get_property = service_get_property;
	object_class->set_property = service_set_property;
	object_class->finalize = service_finalize;
	venture_time_set_business_today(settlement_business_today);
	g_object_class_install_property(object_class, PROP_DATABASE,
		g_param_spec_object("database", "Database", "Owning database",
			VENTURE_TYPE_DATABASE, G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS));
	g_object_class_install_property(object_class, PROP_STATE_MACHINE,
		g_param_spec_object("state-machine", "State machine", "Invoice lifecycle",
			VENTURE_TYPE_INVOICE_STATE_MACHINE, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS));
	g_object_class_install_property(object_class, PROP_CASH_ACCOUNT,
		g_param_spec_int64("cash-account-id", "Cash account", "Zero resolves code 1000 in the organization",
			0, G_MAXINT64, 0, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
	g_object_class_install_property(object_class, PROP_RECEIVABLE_ACCOUNT,
		g_param_spec_int64("receivable-account-id", "Receivable account", "Zero resolves code 1100; unused receipts are credit balances here",
			0, G_MAXINT64, 0, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
	g_object_class_install_property(object_class, PROP_INCOME_ACCOUNT,
		g_param_spec_int64("income-account-id", "Income account", "Zero resolves code 4000 in the organization",
			0, G_MAXINT64, 0, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
	g_object_class_install_property(object_class, PROP_TAX_ACCOUNT,
		g_param_spec_int64("tax-account-id", "Tax account", "Zero resolves code 2100 sales tax payable",
			0, G_MAXINT64, 0, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
	g_object_class_install_property(object_class, PROP_TIMEZONE,
		g_param_spec_string("timezone", "Timezone", "IANA zone generated calendar dates are read in; empty means the process zone",
			NULL, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
}

static void
venture_settlement_service_init(VentureSettlementService *self)
{
	self->machine = venture_invoice_state_machine_new();
}

VentureSettlementService *
venture_settlement_service_get(VentureDatabase *database)
{
	VentureSettlementService *self;

	g_return_val_if_fail(VENTURE_IS_DATABASE(database), NULL);
	self = g_object_get_data(G_OBJECT(database), "venture-settlement-service");
	if (self == NULL)
	{
		self = g_object_new(VENTURE_TYPE_SETTLEMENT_SERVICE, "database", database, NULL);
		g_object_set_data_full(G_OBJECT(database), "venture-settlement-service", self, g_object_unref);
	}
	return self;
}

GDateTime *
venture_settlement_service_today(VentureSettlementService *self)
{
	g_autoptr(GTimeZone) zone = NULL;

	g_return_val_if_fail(VENTURE_IS_SETTLEMENT_SERVICE(self), NULL);
	zone = venture_time_get_timezone(self->timezone);
	return venture_time_today(zone);
}

VentureInvoiceStateMachine *
venture_settlement_service_get_state_machine(VentureSettlementService *self)
{
	g_return_val_if_fail(VENTURE_IS_SETTLEMENT_SERVICE(self), NULL);
	return self->machine;
}

/* Rows of @type whose @field is @id, or one of @ids when @ids is given. */
static GPtrArray *
find_rows_among(VentureSettlementService *self, GType type, const gchar *field,
	gint64 id, GPtrArray *ids, GDateTime *cutoff, GError **error)
{
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(VentureEntity) prototype = g_object_new(type, NULL);

	/* A never-enabled optional module has no tables. A disabled module
	 * with existing history must still count toward invoice balances. */
	if (G_TYPE_INVALID == venture_entity_registry_lookup(venture_entity_registry_get_default(),
		venture_entity_get_entity_name(prototype)))
	{
		gboolean exists = FALSE;
		if (!venture_database_has_table(self->database, venture_entity_get_table_name(prototype), &exists, error))
			return NULL;
		if (!exists)
			return g_ptr_array_new_with_free_func(g_object_unref);
	}

	query = venture_query_new(type);
	venture_query_set_limit(query, 0);
	venture_query_set_include_deleted(query, TRUE);
	if (ids != NULL && !venture_query_add_filter(query, field, VENTURE_FILTER_OP_IN, ids, error))
		return NULL;
	if (ids == NULL && field != NULL && !venture_query_add_filter_int(query, field, VENTURE_FILTER_OP_EQ, id, error))
		return NULL;
	if (cutoff != NULL)
	{
		g_autofree gchar *text = NULL;

		text = g_date_time_format_iso8601(cutoff);
		if (!venture_query_add_filter_string(query, "date", VENTURE_FILTER_OP_LT, text, error))
			return NULL;
	}
	return venture_database_find(self->database, query, error);
}

static GPtrArray *
find_rows(VentureSettlementService *self, GType type, const gchar *field,
	gint64 id, GDateTime *cutoff, GError **error)
{
	return find_rows_among(self, type, field, id, NULL, cutoff, error);
}

static gint64
get_id(VentureEntity *record, const gchar *field)
{
	gint64 id;

	g_object_get(record, field, &id, NULL);
	return id;
}

/* Shared by the transition and the check a staged send makes first. */
#define NO_AMOUNT "The invoice has no amount"

static gboolean
accumulate(VentureMoney **total, const VentureMoney *amount, gboolean subtract, GError **error)
{
	VentureMoney *next;

	if (amount == NULL)
		return refuse(error, VENTURE_ERROR_VALIDATION, "An event has no amount");
	if (*total == NULL)
		*total = venture_money_new(0, venture_money_get_currency(amount), venture_money_get_exponent(amount));
	next = subtract ? venture_money_subtract(*total, amount, error) : venture_money_add(*total, amount, error);
	if (next == NULL)
		return FALSE;
	venture_money_free(*total);
	*total = next;
	return TRUE;
}

static gboolean
accumulate_record(VentureMoney **total, VentureEntity *record, gboolean subtract, GError **error)
{
	g_autoptr(VentureMoney) amount = NULL;

	g_object_get(record, "amount", &amount, NULL);
	return accumulate(total, amount, subtract, error);
}

static VentureEntity *
issue_event(VentureSettlementService *self, gint64 invoice_id, GDateTime *cutoff, GError **error)
{
	g_autoptr(GPtrArray) events = NULL;
	guint i;

	events = find_rows(self, VENTURE_TYPE_INVOICE_EVENT, "invoice-id", invoice_id, cutoff, error);
	if (events == NULL)
		return NULL;
	for (i = 0; i < events->len; i++)
	{
		VentureEntity *event;
		g_autofree gchar *state = NULL;

		event = g_ptr_array_index(events, i);
		g_object_get(event, "kind", &state, NULL);
		if (g_strcmp0(state, "issue") == 0)
			return g_object_ref(event);
	}
	return NULL;
}

/* --- Open balances: the records the vk_settlement kernel folds ---------- */

struct _VentureSettlementRecords
{
	/* the error prefix of the service that reads them */
	gchar *who;
	/* VkSettlementRecord *, in fold order */
	GPtrArray *records;
	/* VentureMoney * or NULL, parallel to records: the codes and the
	 * currency an answer is in */
	GPtrArray *amounts;
};

static void
money_free0(gpointer money)
{
	if (money != NULL)
		venture_money_free(money);
}

VentureSettlementRecords *
venture_settlement_records_new(const gchar *who)
{
	VentureSettlementRecords *self = g_new0(VentureSettlementRecords, 1);

	self->who = g_strdup(who);
	self->records = g_ptr_array_new_with_free_func((GDestroyNotify)vk_settlement_record_free);
	self->amounts = g_ptr_array_new_with_free_func(money_free0);
	return self;
}

void
venture_settlement_records_free(VentureSettlementRecords *self)
{
	if (self == NULL)
		return;
	g_free(self->who);
	g_ptr_array_unref(self->records);
	g_ptr_array_unref(self->amounts);
	g_free(self);
}

/* The number of @amount's currency: the position of the first amount
 * already added in the same currency, compared case-insensitively as
 * adding VentureMoney compares it, or the next position for a new one. */
static gint64
records_currency(VentureSettlementRecords *self, const VentureMoney *amount)
{
	guint i;

	for (i = 0; i < self->amounts->len; i++)
	{
		const VentureMoney *seen = g_ptr_array_index(self->amounts, i);

		if (seen != NULL && g_ascii_strcasecmp(venture_money_get_currency(seen),
			venture_money_get_currency(amount)) == 0)
			return (gint64)i;
	}
	return (gint64)self->amounts->len;
}

/* Adds @record's "amount" as a record of @kind; an unset amount is kept
 * as one, which the kernel refuses only if it counts it. */
static void
records_add(VentureSettlementRecords *self, VkSettlementKind kind, VentureEntity *record)
{
	g_autoptr(VentureMoney) amount = NULL;

	g_object_get(record, "amount", &amount, NULL);
	if (amount == NULL)
		g_ptr_array_add(self->records, vk_settlement_record_new_unset(kind));
	else
		g_ptr_array_add(self->records, vk_settlement_record_new_money(kind, venture_money_get_amount(amount),
			(gint64)venture_money_get_exponent(amount), records_currency(self, amount)));
	g_ptr_array_add(self->amounts, g_steal_pointer(&amount));
}

void
venture_settlement_records_add_events(VentureSettlementRecords *self, GPtrArray *events, gboolean late_fees)
{
	guint i;

	g_return_if_fail(self != NULL && events != NULL);
	for (i = 0; i < events->len; i++)
	{
		VentureEntity *event = g_ptr_array_index(events, i);
		g_autofree gchar *state = NULL;

		g_object_get(event, "kind", &state, NULL);
		if (g_strcmp0(state, "issue") == 0)
			records_add(self, VK_SETTLEMENT_KIND_ISSUE, event);
		else if (g_strcmp0(state, "void") == 0)
			records_add(self, VK_SETTLEMENT_KIND_VOID, event);
		/* A late fee is a separate adjustment on top of the frozen
		 * issue; it never edits the invoice's lines. */
		else if (late_fees && g_strcmp0(state, VENTURE_INVOICE_EVENT_LATE_FEE) == 0)
			records_add(self, VK_SETTLEMENT_KIND_LATE_FEE, event);
	}
}

void
venture_settlement_records_add_allocation(VentureSettlementRecords *self, VentureEntity *allocation, GPtrArray *refunds)
{
	guint i;

	g_return_if_fail(self != NULL && allocation != NULL);
	records_add(self, VK_SETTLEMENT_KIND_ALLOCATION, allocation);
	for (i = 0; refunds != NULL && i < refunds->len; i++)
		records_add(self, VK_SETTLEMENT_KIND_REFUND, g_ptr_array_index(refunds, i));
}

/* The currency code of the record at @at. */
static const gchar *
records_code(VentureSettlementRecords *self, gint64 at)
{
	const VentureMoney *amount = g_ptr_array_index(self->amounts, (guint)at);

	return amount != NULL ? venture_money_get_currency(amount) : NULL;
}

VentureMoney *
venture_settlement_records_balance(VentureSettlementRecords *self, gboolean *open, GError **error)
{
	g_autoptr(VkSettlementBalance) balance = NULL;
	VkSettlementRecord *record;

	g_return_val_if_fail(self != NULL, NULL);
	if (open != NULL)
		*open = FALSE;
	balance = vk_settlement_balance(self->records);
	switch (balance->tag)
	{
	case VK_SETTLEMENT_BALANCE_NOT_ISSUED:
		return venture_money_new_zero(NULL);
	case VK_SETTLEMENT_BALANCE_VOIDED:
		return venture_money_new(0, records_code(self, balance->u.voided.first), (guint8)balance->u.voided.exponent);
	case VK_SETTLEMENT_BALANCE_OPEN:
		if (open != NULL)
			*open = TRUE;
		return venture_money_new(balance->u.open_.amount, records_code(self, balance->u.open_.first),
			(guint8)balance->u.open_.exponent);
	case VK_SETTLEMENT_BALANCE_MISSING:
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION, "%s: An event has no amount", self->who);
		return NULL;
	case VK_SETTLEMENT_BALANCE_MISMATCH:
		/* worded as venture_money_add() words it */
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
			"Cannot combine %s and %s: no exchange rate is available and guessing one would be wrong",
			records_code(self, balance->u.mismatch.first), records_code(self, balance->u.mismatch.at));
		return NULL;
	case VK_SETTLEMENT_BALANCE_OVERFLOW:
	default:
		record = g_ptr_array_index(self->records, (guint)balance->u.overflow.at);
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
			vk_settlement_kind_of(record) == VK_SETTLEMENT_KIND_ALLOCATION
			? "Monetary subtraction overflows a 64-bit minor-unit amount"
			: "Monetary addition overflows a 64-bit minor-unit amount");
		return NULL;
	}
}

static GHashTable *
rows_by_id_new(void)
{
	return g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, (GDestroyNotify)g_ptr_array_unref);
}

/* @rows grouped by their @field. */
static void
rows_group(GHashTable *groups, GPtrArray *rows, const gchar *field)
{
	guint i;

	for (i = 0; i < rows->len; i++)
	{
		VentureEntity *row = g_ptr_array_index(rows, i);
		gint64 key = get_id(row, field);
		GPtrArray *group = g_hash_table_lookup(groups, &key);

		if (group == NULL)
		{
			group = g_ptr_array_new_with_free_func(g_object_unref);
			g_hash_table_insert(groups, g_memdup2(&key, sizeof key), group);
		}
		g_ptr_array_add(group, g_object_ref(row));
	}
}

/* An invoice's records as of @as_of (NULL: all), its payments read only
 * when it is open, as the balance needs them. */
VentureMoney *
venture_settlement_service_invoice_balance(VentureSettlementService *self,
	gint64 invoice_id, GDateTime *as_of, GError **error)
{
	g_autoptr(GPtrArray) events = NULL;
	g_autoptr(GPtrArray) allocations = NULL;
	g_autoptr(VentureSettlementRecords) records = venture_settlement_records_new("VentureSettlementService");
	g_autoptr(VentureMoney) issued = NULL;
	gboolean open;
	guint i;

	events = find_rows(self, VENTURE_TYPE_INVOICE_EVENT, "invoice-id", invoice_id, as_of, error);
	if (events == NULL)
		return NULL;
	venture_settlement_records_add_events(records, events, TRUE);
	issued = venture_settlement_records_balance(records, &open, error);
	if (issued == NULL || !open)
		return g_steal_pointer(&issued);
	allocations = find_rows(self, VENTURE_TYPE_PAYMENT_ALLOCATION, "invoice-id", invoice_id, as_of, error);
	if (allocations == NULL)
		return NULL;
	for (i = 0; i < allocations->len; i++)
	{
		VentureEntity *allocation = g_ptr_array_index(allocations, i);
		g_autoptr(GPtrArray) returned = NULL;

		returned = find_rows(self, VENTURE_TYPE_REFUND, "allocation-id",
			venture_entity_get_id(allocation), as_of, error);
		if (returned == NULL)
			return NULL;
		venture_settlement_records_add_allocation(records, allocation, returned);
	}
	return venture_settlement_records_balance(records, NULL, error);
}

GHashTable *
venture_settlement_service_invoice_balances(VentureSettlementService *self,
	const gint64 *invoice_ids, guint n_invoices, GError **error)
{
	g_autoptr(GHashTable) balances = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free,
		(GDestroyNotify)venture_money_free);
	g_autoptr(GHashTable) events = rows_by_id_new();
	g_autoptr(GHashTable) allocations = rows_by_id_new();
	g_autoptr(GHashTable) refunds = rows_by_id_new();
	g_autoptr(GPtrArray) ids = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GPtrArray) open = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GPtrArray) allocated = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GPtrArray) rows = NULL;
	g_autoptr(GPtrArray) none = g_ptr_array_new();
	/* invoice id -> its VentureSettlementRecords, for the open ones */
	g_autoptr(GHashTable) pending = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free,
		(GDestroyNotify)venture_settlement_records_free);
	GHashTableIter iter;
	gpointer key, value;
	guint i, j;

	g_return_val_if_fail(VENTURE_IS_SETTLEMENT_SERVICE(self), NULL);
	if (n_invoices == 0)
		return g_steal_pointer(&balances);
	for (i = 0; i < n_invoices; i++)
		g_ptr_array_add(ids, g_strdup_printf("%" G_GINT64_FORMAT, invoice_ids[i]));
	/* One statement per kind of record, as the single balance reads them. */
	rows = find_rows_among(self, VENTURE_TYPE_INVOICE_EVENT, "invoice-id", 0, ids, NULL, error);
	if (rows == NULL)
		return NULL;
	rows_group(events, rows, "invoice-id");
	for (i = 0; i < n_invoices; i++)
	{
		GPtrArray *own = g_hash_table_lookup(events, &invoice_ids[i]);
		g_autoptr(VentureSettlementRecords) records = NULL;
		g_autoptr(VentureMoney) issued = NULL;
		gboolean is_open;

		if (g_hash_table_contains(balances, &invoice_ids[i]) || g_hash_table_contains(pending, &invoice_ids[i]))
			continue;
		records = venture_settlement_records_new("VentureSettlementService");
		venture_settlement_records_add_events(records, own != NULL ? own : none, TRUE);
		issued = venture_settlement_records_balance(records, &is_open, error);
		if (issued == NULL)
			return NULL;
		if (!is_open)
		{
			g_hash_table_insert(balances, g_memdup2(&invoice_ids[i], sizeof(gint64)), g_steal_pointer(&issued));
			continue;
		}
		g_hash_table_insert(pending, g_memdup2(&invoice_ids[i], sizeof(gint64)), g_steal_pointer(&records));
		g_ptr_array_add(open, g_strdup_printf("%" G_GINT64_FORMAT, invoice_ids[i]));
	}
	if (open->len > 0)
	{
		g_clear_pointer(&rows, g_ptr_array_unref);
		rows = find_rows_among(self, VENTURE_TYPE_PAYMENT_ALLOCATION, "invoice-id", 0, open, NULL, error);
		if (rows == NULL)
			return NULL;
		rows_group(allocations, rows, "invoice-id");
		for (i = 0; i < rows->len; i++)
			g_ptr_array_add(allocated, g_strdup_printf("%" G_GINT64_FORMAT,
				venture_entity_get_id(g_ptr_array_index(rows, i))));
	}
	if (allocated->len > 0)
	{
		g_clear_pointer(&rows, g_ptr_array_unref);
		rows = find_rows_among(self, VENTURE_TYPE_REFUND, "allocation-id", 0, allocated, NULL, error);
		if (rows == NULL)
			return NULL;
		rows_group(refunds, rows, "allocation-id");
	}
	g_hash_table_iter_init(&iter, pending);
	while (g_hash_table_iter_next(&iter, &key, &value))
	{
		GPtrArray *own = g_hash_table_lookup(allocations, key);
		VentureSettlementRecords *records = value;
		VentureMoney *total;

		for (j = 0; own != NULL && j < own->len; j++)
		{
			VentureEntity *allocation = g_ptr_array_index(own, j);
			gint64 id = venture_entity_get_id(allocation);

			venture_settlement_records_add_allocation(records, allocation, g_hash_table_lookup(refunds, &id));
		}
		total = venture_settlement_records_balance(records, NULL, error);
		if (total == NULL)
			return NULL;
		g_hash_table_insert(balances, g_memdup2(key, sizeof(gint64)), total);
	}
	return g_steal_pointer(&balances);
}

static gboolean
same_owner(VentureEntity *a, VentureEntity *b, GError **error)
{
	if (venture_entity_get_organization_id(a) == 0 ||
		venture_entity_get_organization_id(a) != venture_entity_get_organization_id(b))
		return refuse(error, VENTURE_ERROR_VALIDATION, "Records must belong to the same organization");
	return TRUE;
}

static gboolean
check_customer(VentureSettlementService *self, VentureEntity *record, GError **error)
{
	g_autoptr(VentureEntity) customer = NULL;

	/* A lookup that finds nothing sets no error, so say it here: a receipt
	 * form sent without a customer used to answer 500. */
	if (get_id(record, "customer-id") <= 0)
	{
		venture_set_error_validation(error, "customer-id", "Choose the customer");
		return FALSE;
	}
	customer = venture_database_get(self->database, VENTURE_TYPE_COMPANY, get_id(record, "customer-id"), error);
	if (customer == NULL)
	{
		if (error != NULL && *error == NULL)
			venture_set_error_validation(error, "customer-id", "That customer does not exist");
		return FALSE;
	}
	return same_owner(record, customer, error);
}

/*
 * A calendar date after today's business date, whose midnight UTC has
 * already passed: only west of UTC, in the hours before the business day
 * catches up. "YYYY-MM-DDT00:00:00Z" is how VENTURE writes a calendar date,
 * so a client that meant the instant at that midnight -- a clock read in the
 * first second of the UTC day -- lands here too (VENTURE #80). Say which
 * day it was read as and how to send the instant instead.
 */
static gboolean
refuse_future_calendar_date(GDateTime *date, GDateTime *today, GError **error)
{
	g_autoptr(GDateTime) date_utc = g_date_time_to_utc(date);
	g_autoptr(GDateTime) today_utc = g_date_time_to_utc(today);
	g_autofree gchar *day = g_date_time_format(date_utc, "%Y-%m-%d");
	g_autofree gchar *business_day = g_date_time_format(today_utc, "%Y-%m-%d");
	g_autofree gchar *message = NULL;

	message = g_strdup_printf("A financial event cannot be dated in the future: %s is a calendar "
		"date after today's business date %s (%sT00:00:00Z is how a calendar date is written). "
		"To mean the instant at midnight UTC, send %sT00:00:00.000Z or a time with an offset",
		day, business_day, day, day);
	return refuse(error, VENTURE_ERROR_VALIDATION, message);
}

static gboolean
check_date(VentureSettlementService *self, GDateTime *date, GDateTime *earliest, GError **error)
{
	g_autoptr(GDateTime) now = NULL;
	g_autoptr(GDateTime) today = NULL;

	g_autoptr(GTimeZone) zone = NULL;

	now = venture_time_now();
	zone = venture_time_get_timezone(self->timezone);
	/* Same day-rule as payables: a calendar date is the business day, so a
	 * timestamp from earlier that day does not precede it. */
	if (date == NULL || (earliest != NULL && venture_time_precedes(date, earliest, zone)))
		return refuse(error, VENTURE_ERROR_VALIDATION, "The date must not precede the source event");
	/* A calendar date is midnight UTC on the business zone's date. East of
	 * UTC today's encoded midnight is later than the current instant, so
	 * exactly today's date is allowed; west of UTC tomorrow's encoded
	 * midnight can already have passed as an instant, so a calendar date
	 * after today is still refused. Never a future time or tomorrow's date. */
	today = venture_settlement_service_today(self);
	if (venture_time_equal(date, today))
		return TRUE;
	if (g_date_time_compare(date, now) > 0)
		return refuse(error, VENTURE_ERROR_VALIDATION, "A financial event cannot be dated in the future");
	if (venture_time_is_calendar_date(date) && g_date_time_compare(date, today) > 0)
		return refuse_future_calendar_date(date, today, error);
	return TRUE;
}

static gboolean
check_amount(const VentureMoney *amount, GError **error)
{
	if (amount == NULL || venture_money_get_amount(amount) <= 0)
		return refuse(error, VENTURE_ERROR_VALIDATION, "The amount must be positive");
	return TRUE;
}

static gboolean
check_rows_not_later(GPtrArray *records, GDateTime *date, GTimeZone *zone, GError **error)
{
	guint i;

	for (i = 0; i < records->len; i++)
	{
		g_autoptr(GDateTime) event_date = NULL;
		g_autofree gchar *kind = NULL;

		/* The order kept is that of the money and of the invoice's state,
		 * which a later statement has already shown. Sending the invoice
		 * again changes neither: a cheque that came on Monday may be
		 * entered after Tuesday's email. */
		if (VENTURE_IS_INVOICE_EVENT(g_ptr_array_index(records, i)))
			g_object_get(g_ptr_array_index(records, i), "kind", &kind, NULL);
		if (g_strcmp0(kind, "mail_queued") == 0)
			continue;
		g_object_get(g_ptr_array_index(records, i), "date", &event_date, NULL);
		if (event_date != NULL && venture_time_precedes(date, event_date, zone))
			return refuse(error, VENTURE_ERROR_VALIDATION, "A settlement cannot precede a later event on the same invoice");
	}
	return TRUE;
}

static gboolean
check_invoice_chronology(VentureSettlementService *self, gint64 invoice_id, GDateTime *date, GError **error)
{
	g_autoptr(GPtrArray) events = NULL;
	g_autoptr(GPtrArray) allocations = NULL;
	guint i;

	g_autoptr(GTimeZone) zone = venture_time_get_timezone(self->timezone);

	events = find_rows(self, VENTURE_TYPE_INVOICE_EVENT, "invoice-id", invoice_id, NULL, error);
	if (events == NULL || !check_rows_not_later(events, date, zone, error))
		return FALSE;
	allocations = find_rows(self, VENTURE_TYPE_PAYMENT_ALLOCATION, "invoice-id", invoice_id, NULL, error);
	if (allocations == NULL || !check_rows_not_later(allocations, date, zone, error))
		return FALSE;
	for (i = 0; i < allocations->len; i++)
	{
		g_autoptr(GPtrArray) refunds = NULL;

		refunds = find_rows(self, VENTURE_TYPE_REFUND, "allocation-id",
			venture_entity_get_id(g_ptr_array_index(allocations, i)), NULL, error);
		if (refunds == NULL || !check_rows_not_later(refunds, date, zone, error))
			return FALSE;
	}
	return TRUE;
}

static gboolean
within(const VentureMoney *amount, const VentureMoney *available, GError **error)
{
	g_autoptr(VentureMoney) left = NULL;

	if (!check_amount(amount, error))
		return FALSE;
	left = venture_money_subtract(available, amount, error);
	if (left == NULL)
		return FALSE;
	if (venture_money_get_amount(left) < 0)
		return refuse(error, VENTURE_ERROR_VALIDATION, "The amount exceeds the available balance");
	return TRUE;
}

static gboolean
write_record(VentureSettlementService *self, VentureEntity *record,
	const VentureActor *actor, GError **error)
{
	gboolean ok;

	if (VENTURE_IS_PAYMENT(record) && !venture_entity_is_persisted(record)) {
		g_object_set(record, "cash-account-id", self->cash_account, NULL);
		if (get_id(record, "invoice-id") > 0 &&
			(venture_access_policy_get_declared_owner(venture_database_get_access_policy(self->database), record) != 0))
			return refuse(error, VENTURE_ERROR_VALIDATION,
				"Shared invoices use a shared account; personal receipts stay separate.");
	}
	/* A one-use permit for this exact object. A signal handler saving a
	 * different record during the transaction cannot borrow this authority. */
	venture_database_turn_take(self->database);
	self->writing = record;
	ok = venture_database_save(self->database, record, actor, error);
	self->writing = NULL;
	venture_database_turn_give(self->database);
	return ok;
}

gboolean
venture_receivables_is_projection_write(VentureDatabase *database, VentureEntity *record)
{
	VentureSettlementService *self = g_object_get_data(G_OBJECT(database), "venture-settlement-service");

	/* Only the current service-owned object may bypass source posting. The
	 * database hook consumes the permit before validators or signals run. */
	return VENTURE_IS_SALE(record) && self != NULL && self->busy && self->writing == record;
}

gboolean
venture_receivables_check_sale(VentureDatabase *database, VentureEntity *record, GError **error)
{
	g_autoptr(GPtrArray) allocations = NULL;

	if (!venture_entity_is_persisted(record))
		return TRUE;
	allocations = find_rows(venture_settlement_service_get(database), VENTURE_TYPE_PAYMENT_ALLOCATION,
		"sale-id", venture_entity_get_id(record), NULL, error);
	if (NULL == allocations)
		return FALSE;
	if (allocations->len != 0)
		return refuse(error, VENTURE_ERROR_PERMISSION_DENIED, "Settlement sales are derived; change them through a refund");
	g_clear_pointer(&allocations, g_ptr_array_unref);
	allocations = find_rows(venture_settlement_service_get(database), VENTURE_TYPE_REFUND,
		"sale-id", venture_entity_get_id(record), NULL, error);
	if (allocations == NULL)
		return FALSE;
	if (allocations->len != 0)
		return refuse(error, VENTURE_ERROR_PERMISSION_DENIED, "Refund cash adjustments are immutable");
	return TRUE;
}

static gint64
account_id(VentureSettlementService *self, gint64 configured, const gchar *code,
	VentureAccountKind kind, gint64 organization_id, GError **error)
{
	g_autoptr(VentureEntity) account = NULL;
	g_autoptr(VentureQuery) query = NULL;
	gboolean active;
	gint actual_kind;

	if (configured != 0)
		account = venture_database_get(self->database, VENTURE_TYPE_ACCOUNT, configured, error);
	else
	{
		g_autofree gchar *scoped = g_strdup_printf("%" G_GINT64_FORMAT ":%s", organization_id, code);
		query = venture_query_new(VENTURE_TYPE_ACCOUNT);
		venture_query_set_organization(query, organization_id);
		if (!venture_query_add_filter_string(query, "code", VENTURE_FILTER_OP_EQ, code, error))
			return 0;
		account = venture_database_find_one(self->database, query, error);
		if (account == NULL && (error == NULL || *error == NULL))
		{
			g_clear_object(&query);
			query = venture_query_new(VENTURE_TYPE_ACCOUNT);
			venture_query_set_organization(query, organization_id);
			if (!venture_query_add_filter_string(query, "code", VENTURE_FILTER_OP_EQ, scoped, error))
				return 0;
			account = venture_database_find_one(self->database, query, error);
		}
	}
	if (account == NULL)
	{
		if (error == NULL || *error == NULL)
			refuse(error, VENTURE_ERROR_CONFIG, "Configure the cash, receivable and income accounts for this organization");
		return 0;
	}
	g_object_get(account, "active", &active, "kind", &actual_kind, NULL);
	if (!active || actual_kind != (gint)kind || venture_entity_get_organization_id(account) != organization_id)
	{
		refuse(error, VENTURE_ERROR_VALIDATION, "The posting account must be active, of the right class, and in the same organization");
		return 0;
	}
	return venture_entity_get_id(account);
}

/**
 * venture_receivables_post_batch:
 * @self: the settlement service
 * @entries: (element-type VentureLedgerEntry): the balanced source batch
 * @actor: (nullable): the actor
 * @error: (out) (optional): the error
 *
 * The SINGLE posting seam for receivables. Re-point this one call at the
 * journal posting service when it lands; no other receivables code calls
 * venture_database_save_ledger_transaction(). The caller already owns the
 * encompassing settlement transaction.
 * Returns: TRUE if the balanced batch was saved
 */
static gboolean
venture_receivables_post_batch(VentureSettlementService *self, GPtrArray *entries,
	VentureExchangePolicy *policy, const VentureActor *actor, GError **error)
{
	return venture_posting_service_post_entries(venture_database_get_posting_service(self->database),
		entries, policy, actor, error);
}

static gchar *
book_currency(VentureSettlementService *self, gint64 organization_id, GError **error)
{
	g_autoptr(VentureEntity) organization = NULL;
	gchar *currency = NULL;

	organization = venture_database_get(self->database, VENTURE_TYPE_ORGANIZATION, organization_id, error);
	if (organization == NULL)
		return NULL;
	g_object_get(organization, "default-currency", &currency, NULL);
	if (currency == NULL || *currency == '\0')
	{
		g_free(currency);
		currency = g_strdup(venture_money_get_default_currency());
	}
	return currency;
}

/* Whether the ledger's currency rule values @amount into the book currency
 * on @date: a valued currency with a stored rate. Anything else keeps the
 * document's currency. */
static gboolean
converts(VentureSettlementService *self, gint64 organization_id, const VentureMoney *amount, GDateTime *date)
{
	VentureBookRoute route = VENTURE_BOOK_ROUTE_BOOK;

	if (amount == NULL)
		return FALSE;
	if (!venture_posting_service_route_currency(venture_database_get_posting_service(self->database),
		organization_id, venture_money_get_currency(amount), date, &route, NULL, NULL))
		return FALSE;
	return route == VENTURE_BOOK_ROUTE_CONVERTED;
}

/* These are source-document legs, not a second posting engine. Unapplied
 * cash is a credit balance in AR. Allocation transfers between the unused
 * credit and the invoice within that control account, with zero net GL. */
static gboolean
resolve_code(VentureSettlementService *self, const gchar *code, gint64 organization_id,
	gint64 *account, GError **error)
{
	gint64 configured;
	VentureAccountKind kind;
	if (g_str_equal(code, "1000"))
	{
		configured = self->cash_account;
		kind = VENTURE_ACCOUNT_KIND_ASSET;
	}
	else if (g_str_equal(code, "1100"))
	{
		configured = self->receivable_account;
		kind = VENTURE_ACCOUNT_KIND_ASSET;
	}
	else if (g_str_equal(code, "2100"))
	{
		configured = self->tax_account;
		kind = VENTURE_ACCOUNT_KIND_LIABILITY;
	}
	else if (g_str_equal(code, "6800") || g_str_equal(code, "7600"))
	{
		configured = 0;
		kind = VENTURE_ACCOUNT_KIND_EXPENSE;
	}
	else if (g_str_equal(code, "2200"))
	{
		configured = 0;
		kind = VENTURE_ACCOUNT_KIND_LIABILITY;
	}
	else
	{
		configured = self->income_account;
		kind = VENTURE_ACCOUNT_KIND_INCOME;
	}
	if (configured == 0)
	{
		const gchar *role = NULL;
		if (g_str_equal(code, "1000"))
			role = "cash";
		else if (g_str_equal(code, "1100"))
			role = "receivables";
		else if (g_str_equal(code, "2100"))
			role = "tax";
		else if (g_str_equal(code, "4000"))
			role = "income";
		else if (g_str_equal(code, "2200"))
			role = "deferred";
		if (role != NULL)
		{
			gint64 mapped = venture_setup_resolve_account(self->database, organization_id,
				role, "organization", 0, NULL, error);
			if (mapped != 0)
				configured = mapped;
			else if (error != NULL && *error != NULL)
				return FALSE;
		}
	}
	*account = account_id(self, configured, code, kind, organization_id, error);
	return *account != 0;
}

static gboolean
add_leg(GPtrArray *entries, VentureEntity *source, GDateTime *date, const gchar *transaction,
	gint64 account, VentureLedgerSide side, const VentureMoney *amount)
{
	VentureLedgerEntry *entry;
	if (amount == NULL || venture_money_is_zero(amount))
		return TRUE;
	entry = venture_ledger_entry_new();
	g_object_set(entry, "transaction-id", transaction, "account-id", account,
		"side", side, "amount", amount, "occurred-at", date,
		"source-type", venture_entity_get_entity_name(source), "source-id", venture_entity_get_id(source), NULL);
	venture_entity_set_organization_id(VENTURE_ENTITY(entry), venture_entity_get_organization_id(source));
	g_ptr_array_add(entries, entry);
	return TRUE;
}

/* One extra income-side leg of an issue journal: a line naming its own
 * income account, or the discount a line names a discount account for. */
typedef struct
{
	gint64 account;
	VentureLedgerSide side;
	VentureMoney *amount;
} IncomeLeg;

static void
income_leg_free(gpointer data)
{
	IncomeLeg *leg = data;
	venture_money_free(leg->amount);
	g_free(leg);
}

static gboolean
post_split(VentureSettlementService *self, VentureEntity *source, GDateTime *date,
	const VentureMoney *debit_ar, const VentureMoney *credit_income, const VentureMoney *credit_tax,
	gboolean reverse, const VentureMoney *credit_deferred, GPtrArray *income_legs,
	const VentureActor *actor, GError **error)
{
	g_autoptr(GPtrArray) entries = g_ptr_array_new_with_free_func(g_object_unref);
	g_autoptr(VentureExchangePolicy) policy = NULL;
	g_autofree gchar *transaction = NULL;
	g_autofree gchar *book = NULL;
	gint64 ar = 0, income = 0, tax = 0, deferred = 0;
	gint64 org = venture_entity_get_organization_id(source);
	if (debit_ar != NULL && !venture_money_is_zero(debit_ar) && !check_amount(debit_ar, error))
		return FALSE;
	if (!resolve_code(self, "1100", org, &ar, error) ||
		!resolve_code(self, "4000", org, &income, error))
		return FALSE;
	if (credit_tax != NULL && !venture_money_is_zero(credit_tax) &&
		!resolve_code(self, "2100", org, &tax, error))
		return FALSE;
	book = book_currency(self, org, error);
	if (book == NULL)
		return FALSE;
	if (debit_ar != NULL && g_strcmp0(venture_money_get_currency(debit_ar), book) != 0)
	{
		/* Keep document currency rather than inventing a rate -- and
		 * rather than converting a separate-book currency that has one.
		 * The posting service's rule decides, not a trial conversion. */
		if (converts(self, org, debit_ar, date))
			policy = venture_rate_table_policy_new(self->database, org);
	}
	if (credit_deferred != NULL && !venture_money_is_zero(credit_deferred) &&
		!resolve_code(self, "2200", org, &deferred, error))
		return FALSE;
	transaction = g_strdup_printf("receivables:%s:%s", venture_entity_get_entity_name(source),
		venture_entity_get_uuid(source));
	if (reverse)
	{
		add_leg(entries, source, date, transaction, income, VENTURE_LEDGER_SIDE_DEBIT, credit_income);
		add_leg(entries, source, date, transaction, deferred, VENTURE_LEDGER_SIDE_DEBIT, credit_deferred);
		add_leg(entries, source, date, transaction, tax, VENTURE_LEDGER_SIDE_DEBIT, credit_tax);
		add_leg(entries, source, date, transaction, ar, VENTURE_LEDGER_SIDE_CREDIT, debit_ar);
	}
	else
	{
		add_leg(entries, source, date, transaction, ar, VENTURE_LEDGER_SIDE_DEBIT, debit_ar);
		add_leg(entries, source, date, transaction, income, VENTURE_LEDGER_SIDE_CREDIT, credit_income);
		if (income_legs != NULL)
		{
			guint i;
			for (i = 0; i < income_legs->len; i++)
			{
				IncomeLeg *leg = g_ptr_array_index(income_legs, i);
				add_leg(entries, source, date, transaction, leg->account, leg->side, leg->amount);
			}
		}
		add_leg(entries, source, date, transaction, deferred, VENTURE_LEDGER_SIDE_CREDIT, credit_deferred);
		add_leg(entries, source, date, transaction, tax, VENTURE_LEDGER_SIDE_CREDIT, credit_tax);
	}
	return entries->len == 0 || venture_receivables_post_batch(self, entries, policy, actor, error);
}

static gboolean
post(VentureSettlementService *self, VentureEntity *source, GDateTime *date,
	const VentureMoney *amount, const gchar *debit_code, const gchar *credit_code,
	const VentureActor *actor, GError **error)
{
	g_autoptr(GPtrArray) entries = NULL;
	g_autofree gchar *transaction = NULL;
	gint64 debit = 0, credit = 0;
	if (!check_amount(amount, error))
		return FALSE;
	if (!resolve_code(self, debit_code, venture_entity_get_organization_id(source), &debit, error) ||
		!resolve_code(self, credit_code, venture_entity_get_organization_id(source), &credit, error))
		return FALSE;
	entries = g_ptr_array_new_with_free_func(g_object_unref);
	transaction = g_strdup_printf("receivables:%s:%s", venture_entity_get_entity_name(source), venture_entity_get_uuid(source));
	add_leg(entries, source, date, transaction, debit, VENTURE_LEDGER_SIDE_DEBIT, amount);
	add_leg(entries, source, date, transaction, credit, VENTURE_LEDGER_SIDE_CREDIT, amount);
	return venture_receivables_post_batch(self, entries, NULL, actor, error);
}

/* One opening leg pair at the cutover instant: receivables against the
 * opening clearing account. A foreign document is valued at the cutover's
 * stored rate when one exists, exactly as an ordinary issue would be. */
static gboolean
post_opening(VentureSettlementService *self, VentureEntity *source, GDateTime *date,
	const VentureMoney *amount, gint64 clearing, gboolean debit_receivable,
	const VentureActor *actor, GError **error)
{
	g_autoptr(GPtrArray) entries = g_ptr_array_new_with_free_func(g_object_unref);
	g_autoptr(VentureExchangePolicy) policy = NULL;
	g_autofree gchar *transaction = NULL;
	g_autofree gchar *book = NULL;
	gint64 ar = 0, org = venture_entity_get_organization_id(source);
	if (!check_amount(amount, error))
		return FALSE;
	if (clearing <= 0)
		return refuse(error, VENTURE_ERROR_VALIDATION, "An opening document needs an opening clearing account");
	if (!resolve_code(self, "1100", org, &ar, error))
		return FALSE;
	book = book_currency(self, org, error);
	if (book == NULL)
		return FALSE;
	if (g_strcmp0(venture_money_get_currency(amount), book) != 0)
	{
		if (converts(self, org, amount, date))
			policy = venture_rate_table_policy_new(self->database, org);
	}
	transaction = g_strdup_printf("receivables:%s:%s:opening", venture_entity_get_entity_name(source),
		venture_entity_get_uuid(source));
	add_leg(entries, source, date, transaction, debit_receivable ? ar : clearing, VENTURE_LEDGER_SIDE_DEBIT, amount);
	add_leg(entries, source, date, transaction, debit_receivable ? clearing : ar, VENTURE_LEDGER_SIDE_CREDIT, amount);
	return venture_receivables_post_batch(self, entries, policy, actor, error);
}

static gboolean
opening_invoice(VentureEntity *invoice)
{
	g_autoptr(GDateTime) opening = NULL;
	if (invoice == NULL)
		return FALSE;
	g_object_get(invoice, "opening-at", &opening, NULL);
	return opening != NULL;
}

static gboolean
begin_operation(VentureSettlementService *self, const gchar *type, GError **error)
{
	if (self->database == NULL)
		return refuse(error, VENTURE_ERROR_DATABASE, "The database has been closed");
	if (self->busy)
		return refuse(error, VENTURE_ERROR_CONFLICT, "A settlement is already in progress");
	if (venture_entity_registry_lookup(venture_entity_registry_get_default(), type) == G_TYPE_INVALID)
		return refuse(error, VENTURE_ERROR_CONFIG, "The receivables module is disabled (modules.receivables.enabled)");
	if (!venture_database_begin(self->database, error))
		return FALSE;
	self->busy = TRUE;
	return TRUE;
}

static gboolean
finish_operation(VentureSettlementService *self, gboolean ok, GError **error)
{
	if (ok)
		ok = venture_database_commit(self->database, error);
	else
		venture_database_rollback(self->database);
	self->busy = FALSE;
	return ok;
}

static VentureEntity *
snapshot(VentureEntity *record)
{
	VentureEntity *copy;

	copy = g_object_new(G_OBJECT_TYPE(record), NULL);
	venture_entity_copy_properties_from(copy, record, FALSE);
	return copy;
}

static gchar *
invoice_state(VentureEntity *invoice)
{
	gchar *state;
	gint status;

	g_object_get(invoice, "workflow-state", &state, "status", &status, NULL);
	if (state == NULL || *state == '\0')
	{
		g_free(state);
		state = g_strdup(venture_enum_to_nick(VENTURE_TYPE_INVOICE_STATUS, status));
	}
	return state;
}

static gboolean
add_late_fees(VentureSettlementService *self, gint64 invoice_id, VentureMoney **total, GError **error)
{
	g_autoptr(GPtrArray) events = find_rows(self, VENTURE_TYPE_INVOICE_EVENT, "invoice-id", invoice_id, NULL, error);
	guint i;

	if (events == NULL)
		return FALSE;
	for (i = 0; i < events->len; i++)
	{
		g_autofree gchar *kind = NULL;

		g_object_get(g_ptr_array_index(events, i), "kind", &kind, NULL);
		if (g_strcmp0(kind, VENTURE_INVOICE_EVENT_LATE_FEE) == 0 &&
			!accumulate_record(total, g_ptr_array_index(events, i), FALSE, error))
			return FALSE;
	}
	/* A waiver cancels its fee rather than paying it: what it applied
	 * comes off what was charged, so a waived invoice reads exactly as it
	 * did before the fee, not as part paid. */
	{
		g_autoptr(GPtrArray) allocations = find_rows(self, VENTURE_TYPE_PAYMENT_ALLOCATION, "invoice-id", invoice_id, NULL, error);
		if (allocations == NULL)
			return FALSE;
		for (i = 0; i < allocations->len; i++)
		{
			VentureEntity *allocation = g_ptr_array_index(allocations, i);
			g_autoptr(VentureEntity) credit = NULL;
			g_autofree gchar *kind = NULL;
			if (get_id(allocation, "credit-id") == 0)
				continue;
			credit = venture_database_get(self->database, VENTURE_TYPE_CUSTOMER_CREDIT, get_id(allocation, "credit-id"), error);
			if (credit == NULL)
				return FALSE;
			g_object_get(credit, "kind", &kind, NULL);
			if (g_strcmp0(kind, VENTURE_CREDIT_KIND_LATE_FEE_WAIVER) == 0 && !accumulate_record(total, allocation, TRUE, error))
				return FALSE;
		}
	}
	return TRUE;
}

VentureMoney *
venture_settlement_service_invoice_late_fees(VentureSettlementService *self, gint64 invoice_id, GError **error)
{
	g_autoptr(VentureMoney) balance = venture_settlement_service_invoice_balance(self, invoice_id, NULL, error);
	g_autoptr(VentureMoney) total = NULL;

	/* The balance only says the currency here. */
	if (balance == NULL)
		return NULL;
	total = venture_money_new(0, venture_money_get_currency(balance), venture_money_get_exponent(balance));
	if (!add_late_fees(self, invoice_id, &total, error))
		return NULL;
	return g_steal_pointer(&total);
}

static gboolean
derive_invoice(VentureSettlementService *self, VentureEntity *invoice, GDateTime *date,
	const VentureActor *actor, GError **error)
{
	g_autoptr(VentureEntity) issued = NULL;
	g_autoptr(VentureMoney) total = NULL;
	g_autoptr(VentureMoney) balance = NULL;
	g_autofree gchar *from = NULL;
	const gchar *to;
	VentureInvoiceStatus status;

	issued = issue_event(self, venture_entity_get_id(invoice), NULL, error);
	if (issued == NULL)
		return refuse(error, VENTURE_ERROR_VALIDATION, "Issue the invoice before allocating a payment");
	g_object_get(issued, "amount", &total, NULL);
	/* What was charged is the issue plus its late fees: a fee on top is not
	 * a part payment. */
	if (!add_late_fees(self, venture_entity_get_id(invoice), &total, error))
		return FALSE;
	balance = venture_settlement_service_invoice_balance(self, venture_entity_get_id(invoice), NULL, error);
	if (balance == NULL)
		return FALSE;
	status = venture_money_is_zero(balance) ? VENTURE_INVOICE_STATUS_PAID :
		(venture_money_equal(total, balance) ? VENTURE_INVOICE_STATUS_SENT : VENTURE_INVOICE_STATUS_PARTIALLY_PAID);
	to = venture_enum_to_nick(VENTURE_TYPE_INVOICE_STATUS, status);
	from = invoice_state(invoice);
	if (g_strcmp0(from, to) != 0 && !venture_invoice_state_machine_check(self->machine, VENTURE_INVOICE(invoice), from, to, error))
		return FALSE;
	g_object_set(invoice, "status", status, "workflow-state", to,
		"paid-at", status == VENTURE_INVOICE_STATUS_PAID ? date : NULL, NULL);
	return write_record(self, invoice, actor, error);
}

gboolean
venture_settlement_service_refresh_invoice(VentureSettlementService *self,
	gint64 invoice_id, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureEntity) invoice = venture_database_get(self->database, VENTURE_TYPE_INVOICE, invoice_id, error);
	g_autoptr(VentureEntity) issued = NULL;
	g_autoptr(VentureAccountingOperation) operation = NULL;
	g_autoptr(GPtrArray) allocations = NULL;
	g_autoptr(GDateTime) effective = NULL;
	gboolean ok;
	guint i;
	if (!invoice) return FALSE;
	operation = accounting_operation(self, "receivables.refresh_invoice", invoice, NULL, NULL,
		venture_entity_get_organization_id(invoice), actor, error);
	if (!operation) return FALSE;
	if (!begin_operation(self, "invoice", error)) return FALSE;
	issued = issue_event(self, invoice_id, NULL, error);
	if (!issued)
	{
		if (!error || !*error) refuse(error, VENTURE_ERROR_VALIDATION, "Only an issued invoice has financial status to restore");
		return finish_operation(self, FALSE, error);
	}
	g_object_get(issued, "date", &effective, NULL);
	allocations = find_rows(self, VENTURE_TYPE_PAYMENT_ALLOCATION, "invoice-id", invoice_id, NULL, error);
	if (!allocations) return finish_operation(self, FALSE, error);
	for (i = 0; i < allocations->len; i++)
	{
		g_autoptr(GDateTime) date = NULL;
		g_object_get(g_ptr_array_index(allocations, i), "date", &date, NULL);
		if (date && (!effective || g_date_time_compare(date, effective) > 0))
		{
			g_clear_pointer(&effective, g_date_time_unref);
			effective = g_date_time_ref(date);
		}
	}
	ok = derive_invoice(self, invoice, effective, actor, error);
	ok = finish_operation(self, ok, error);
	return ok && venture_accounting_operation_finish(operation, error);
}

static gint64
line_account(VentureSettlementService *self, VentureEntity *invoice, VentureEntity *line,
	const gchar *field, GError **error)
{
	g_autoptr(VentureEntity) account = NULL;
	gboolean active = FALSE;
	gint64 id = get_id(line, field);
	if (id <= 0)
		return 0;
	account = venture_database_get(self->database, VENTURE_TYPE_ACCOUNT, id, error);
	if (account == NULL)
	{
		if (error == NULL || *error == NULL)
			refuse(error, VENTURE_ERROR_NOT_FOUND, "The invoice line names an account that does not exist");
		return -1;
	}
	g_object_get(account, "active", &active, NULL);
	if (!active || venture_entity_get_organization_id(account) != venture_entity_get_organization_id(invoice))
	{
		refuse(error, VENTURE_ERROR_VALIDATION,
			"An invoice line account must be active and in the invoice's organization");
		return -1;
	}
	return id;
}

/*
 * The issue journal's extra income legs, read from the frozen lines. A line
 * naming an income account credits it with its net instead of the
 * organization's income account; a line naming a discount account credits
 * income before the discount and debits the discount there, so a source
 * ledger that keeps discounts apart (Zoho Books' Discount account) is
 * reproduced exactly. @moved is the net taken away from the default income
 * credit, NULL when no line names either account.
 */
static gboolean
line_income_legs(VentureSettlementService *self, VentureEntity *invoice, GPtrArray **legs,
	VentureMoney **moved, GError **error)
{
	g_autoptr(GPtrArray) lines = find_rows(self, VENTURE_TYPE_INVOICE_LINE, "invoice-id",
		venture_entity_get_id(invoice), NULL, error);
	gint64 org = venture_entity_get_organization_id(invoice);
	guint i;
	*legs = NULL;
	*moved = NULL;
	if (lines == NULL)
		return FALSE;
	for (i = 0; i < lines->len; i++)
	{
		VentureEntity *line = g_ptr_array_index(lines, i);
		g_autoptr(VentureMoney) net = NULL;
		g_autoptr(VentureMoney) discount = NULL;
		g_autoptr(VentureMoney) credit = NULL;
		gint64 income, discount_account;
		IncomeLeg *leg;
		if (venture_entity_is_deleted(line))
			continue;
		income = line_account(self, invoice, line, "income-account-id", error);
		discount_account = line_account(self, invoice, line, "discount-account-id", error);
		if (income < 0 || discount_account < 0)
			return FALSE;
		if (income == 0 && discount_account == 0)
			continue;
		g_object_get(line, "income-amount", &net, "discount-amount", &discount, NULL);
		if (net == NULL)
			continue;
		if (income == 0 && !resolve_code(self, "4000", org, &income, error))
			return FALSE;
		if (!accumulate(moved, net, FALSE, error))
			return FALSE;
		credit = discount_account != 0 && discount != NULL ? venture_money_add(net, discount, error) : venture_money_copy(net);
		if (credit == NULL)
			return FALSE;
		if (*legs == NULL)
			*legs = g_ptr_array_new_with_free_func(income_leg_free);
		leg = g_new0(IncomeLeg, 1);
		leg->account = income;
		leg->side = VENTURE_LEDGER_SIDE_CREDIT;
		/* A line that takes something off -- a discount or a rounding cent
		 * on a line of its own -- is a debit: no ledger line is negative. */
		if (venture_money_is_negative(credit))
		{
			leg->side = VENTURE_LEDGER_SIDE_DEBIT;
			leg->amount = venture_money_negate(credit);
		}
		else
			leg->amount = g_steal_pointer(&credit);
		g_ptr_array_add(*legs, leg);
		if (discount_account != 0 && discount != NULL && !venture_money_is_zero(discount))
		{
			leg = g_new0(IncomeLeg, 1);
			leg->account = discount_account;
			leg->side = VENTURE_LEDGER_SIDE_DEBIT;
			leg->amount = g_steal_pointer(&discount);
			g_ptr_array_add(*legs, leg);
		}
	}
	return TRUE;
}

static gboolean
invoice_parts(VentureSettlementService *self, VentureEntity *invoice, GDateTime *date,
	const VentureMoney *adjustment,
	VentureMoney **total, VentureMoney **net, VentureMoney **tax, VentureMoney **discount,
	VentureMoney **shipping, const VentureActor *actor, GError **error)
{
	g_autoptr(GPtrArray) lines = NULL;
	g_autoptr(VentureMoney) ship = NULL;
	g_autoptr(VentureEntity) company = NULL;
	g_autofree gchar *exempt_reason = NULL;
	const gchar *currency = NULL;
	gboolean exempt = FALSE;
	guint i;
	lines = find_rows(self, VENTURE_TYPE_INVOICE_LINE, "invoice-id", venture_entity_get_id(invoice), NULL, error);
	if (lines == NULL)
		return FALSE;
	g_object_get(invoice, "shipping-amount", &ship, "tax-exempt", &exempt,
		"tax-exempt-reason", &exempt_reason, NULL);
	if (!exempt && get_id(invoice, "company-id") > 0)
	{
		company = venture_database_get(self->database, VENTURE_TYPE_COMPANY, get_id(invoice, "company-id"), error);
		if (company == NULL)
			return FALSE;
		g_clear_pointer(&exempt_reason, g_free);
		g_object_get(company, "tax-exempt", &exempt, "tax-exempt-reason", &exempt_reason, NULL);
		if (exempt)
			g_object_set(invoice, "tax-exempt", TRUE, "tax-exempt-reason", exempt_reason, NULL);
	}
	for (i = 0; i < lines->len; i++)
	{
		VentureEntity *line = g_ptr_array_index(lines, i);
		g_autoptr(VentureMoney) unit = NULL;
		g_autoptr(VentureMoney) subtotal = NULL;
		g_autoptr(VentureMoney) line_discount = NULL;
		g_autoptr(VentureMoney) line_net = NULL;
		g_autoptr(VentureMoney) line_tax = NULL;
		g_autoptr(VentureMoney) line_total = NULL;
		gdouble quantity;
		gint64 thousandths, discount_percent, tax_percent;
		if (venture_entity_is_deleted(line))
			continue;
		if (!same_owner(invoice, line, error))
			return FALSE;
		g_object_get(line, "quantity", &quantity, "unit-price", &unit,
			"discount-percent", &discount_percent, "tax-percent", &tax_percent,
			"income-amount", &line_net, "tax-amount", &line_tax, NULL);
		if (unit == NULL)
			return refuse(error, VENTURE_ERROR_VALIDATION, "The line has no unit price");
		currency = venture_money_get_currency(unit);
		thousandths = (gint64)(quantity * 1000.0 + ((quantity >= 0.0) ? 0.5 : -0.5));
		subtotal = venture_money_multiply_rational(unit, thousandths, 1000, error);
		if (subtotal == NULL)
			return FALSE;
		if (exempt)
			tax_percent = 0;
		if (!exempt && line_net != NULL && line_tax != NULL)
		{
			line_total = venture_money_add(line_net, line_tax, error);
			if (line_total == NULL ||
				!venture_quote_percentage_parts(subtotal, discount_percent, 0,
					&line_discount, NULL, NULL, NULL, error))
				return FALSE;
		}
		else
		{
			gint64 tax_numerator = tax_percent;
			gint64 tax_denominator = 100;
			gint64 tax_code_id = get_id(line, "tax-code-id");
			g_clear_pointer(&line_net, venture_money_free);
			g_clear_pointer(&line_tax, venture_money_free);
			if (!exempt && tax_code_id != 0)
			{
				g_autoptr(VentureEntity) tax_code = venture_database_get(self->database,
					VENTURE_TYPE_TAX_CODE, tax_code_id, error);
				if (tax_code == NULL || !same_owner(invoice, tax_code, error) ||
					!venture_tax_code_get_rate(VENTURE_TAX_CODE(tax_code),
						&tax_numerator, &tax_denominator, error))
					return FALSE;
			}
			/* A line without an explicit tax code takes the jurisdiction rate
			 * the customer's address selects; the answer is frozen below with
			 * the rest of the line. */
			if (tax_code_id == 0 &&
				!venture_sales_tax_service_freeze_line(venture_sales_tax_service_get(self->database),
					invoice, line, date, exempt, &tax_numerator, &tax_denominator, error))
				return FALSE;
			if (!venture_quote_rate_parts(subtotal, discount_percent, tax_numerator, tax_denominator,
				&line_discount, &line_net, &line_tax, &line_total, error))
				return FALSE;
			if (exempt)
				g_object_set(line, "tax-percent", (gint64)0, NULL);
		}
		if (!accumulate(total, line_total, FALSE, error) ||
			!accumulate(net, line_net, FALSE, error) ||
			!accumulate(tax, line_tax, FALSE, error) ||
			!accumulate(discount, line_discount, FALSE, error))
			return FALSE;
		{
			g_autoptr(VentureMoney) zero_ship = venture_money_new_zero(currency);
			g_object_set(line, "income-amount", line_net, "discount-amount", line_discount,
				"tax-amount", line_tax, "shipping-amount", zero_ship, NULL);
		}
		if (!write_record(self, line, actor, error))
			return FALSE;
	}
	if (ship != NULL && !venture_money_is_zero(ship))
	{
		if (!accumulate(total, ship, FALSE, error) || !accumulate(net, ship, FALSE, error) ||
			!accumulate(shipping, ship, FALSE, error))
			return FALSE;
	}
	if (*total == NULL)
		return refuse(error, VENTURE_ERROR_VALIDATION, NO_AMOUNT);
	if (*net == NULL)
		*net = venture_money_new_zero(venture_money_get_currency(*total));
	if (*tax == NULL)
		*tax = venture_money_new_zero(venture_money_get_currency(*total));
	if (*discount == NULL)
		*discount = venture_money_new_zero(venture_money_get_currency(*total));
	if (*shipping == NULL)
		*shipping = ship != NULL ? venture_money_copy(ship) : venture_money_new_zero(venture_money_get_currency(*total));
	if (adjustment != NULL && !accumulate(total, adjustment, FALSE, error))
		return FALSE;
	return check_amount(*total, error);
}

static gboolean
deferred_portion(VentureSettlementService *self, VentureEntity *invoice, VentureMoney **deferred, GError **error)
{
	g_autoptr(GPtrArray) lines = NULL;
	guint i;
	*deferred = NULL;
	lines = find_rows(self, VENTURE_TYPE_INVOICE_LINE, "invoice-id", venture_entity_get_id(invoice), NULL, error);
	if (lines == NULL)
		return FALSE;
	for (i = 0; i < lines->len; i++)
	{
		VentureEntity *line = g_ptr_array_index(lines, i);
		g_autoptr(VentureEntity) product = NULL;
		g_autoptr(VentureMoney) net = NULL;
		gint64 product_id = 0, months = 0, policy = 0;
		if (venture_entity_is_deleted(line))
			continue;
		g_object_get(line, "product-id", &product_id, "income-amount", &net, NULL);
		if (product_id <= 0 || net == NULL)
			continue;
		product = venture_database_get(self->database, VENTURE_TYPE_PRODUCT, product_id, error);
		if (product == NULL)
			return FALSE;
		g_object_get(product, "recognition-policy", &policy, "recognition-months", &months, NULL);
		if (policy == 0 || months < 1)
			continue;
		if (!accumulate(deferred, net, FALSE, error))
			return FALSE;
	}
	return TRUE;
}

static gboolean
schedule_recognition(VentureSettlementService *self, VentureEntity *invoice, const VentureMoney *deferred,
	GDateTime *date, const VentureActor *actor, GError **error)
{
	g_autoptr(GPtrArray) lines = NULL;
	gint64 source = 0, target = 0, org = venture_entity_get_organization_id(invoice);
	guint i;
	if (deferred == NULL || venture_money_is_zero(deferred))
		return TRUE;
	if (venture_entity_registry_lookup(venture_entity_registry_get_default(), "deferral") == G_TYPE_INVALID)
		return refuse(error, VENTURE_ERROR_CONFIG, "Deferred recognition requires the assets module");
	lines = find_rows(self, VENTURE_TYPE_INVOICE_LINE, "invoice-id", venture_entity_get_id(invoice), NULL, error);
	if (lines == NULL)
		return FALSE;
	if (!resolve_code(self, "2200", org, &source, error) || !resolve_code(self, "4000", org, &target, error))
		return FALSE;
	{
		g_autoptr(VentureDeferralService) deferrals = venture_deferral_service_new(self->database);
		for (i = 0; i < lines->len; i++)
		{
			VentureEntity *line = g_ptr_array_index(lines, i);
			g_autoptr(VentureEntity) product = NULL;
			g_autoptr(VentureMoney) net = NULL;
			g_autoptr(VentureEntity) row = NULL;
			gint64 product_id = 0, policy = 0, line_months = 0;
			if (venture_entity_is_deleted(line))
				continue;
			g_object_get(line, "product-id", &product_id, "income-amount", &net, NULL);
			if (product_id <= 0 || net == NULL || venture_money_is_zero(net))
				continue;
			product = venture_database_get(self->database, VENTURE_TYPE_PRODUCT, product_id, error);
			if (product == NULL)
				return FALSE;
			g_object_get(product, "recognition-policy", &policy, "recognition-months", &line_months, NULL);
			if (policy == 0 || line_months < 1)
				continue;
			row = VENTURE_ENTITY(venture_deferral_new());
			venture_entity_set_organization_id(row, org);
			g_object_set(row, "kind", VENTURE_DEFERRAL_KIND_ACCRUAL, "description", "Invoice revenue recognition",
				"total", net, "start", date, "months", line_months, "source-account-id", source,
				"target-account-id", target, "source-invoice-id", venture_entity_get_id(invoice),
				"status", VENTURE_DEFERRAL_STATUS_ACTIVE, NULL);
			if (!venture_deferral_service_schedule(deferrals, row, actor, error))
				return FALSE;
		}
		return TRUE;
	}
}

static gchar *
waiver_reference(gint64 event_id)
{
	return g_strdup_printf("Late fee event #%" G_GINT64_FORMAT " waived", event_id);
}

/* The waiver credit naming @event_id, if one was ever written. */
static VentureEntity *
find_waiver(VentureSettlementService *self, gint64 customer_id, gint64 event_id, GError **error)
{
	g_autoptr(GPtrArray) credits = find_rows(self, VENTURE_TYPE_CUSTOMER_CREDIT, "customer-id", customer_id, NULL, error);
	g_autofree gchar *wanted = waiver_reference(event_id);
	guint i;

	for (i = 0; credits != NULL && i < credits->len; i++)
	{
		g_autofree gchar *kind = NULL;
		g_autofree gchar *reference = NULL;

		g_object_get(g_ptr_array_index(credits, i), "kind", &kind, "reference", &reference, NULL);
		if (g_strcmp0(kind, VENTURE_CREDIT_KIND_LATE_FEE_WAIVER) == 0 && reference != NULL &&
			g_str_has_prefix(reference, wanted))
			return g_object_ref(g_ptr_array_index(credits, i));
	}
	return NULL;
}

static gboolean
late_fees_standing(VentureSettlementService *self, VentureEntity *invoice, gboolean *standing, GError **error)
{
	g_autoptr(GPtrArray) events = find_rows(self, VENTURE_TYPE_INVOICE_EVENT, "invoice-id", venture_entity_get_id(invoice), NULL, error);
	guint i;

	*standing = FALSE;
	if (events == NULL)
		return FALSE;
	for (i = 0; i < events->len && !*standing; i++)
	{
		g_autofree gchar *kind = NULL;
		g_autoptr(VentureEntity) waiver = NULL;
		g_autoptr(GError) local = NULL;

		g_object_get(g_ptr_array_index(events, i), "kind", &kind, NULL);
		if (g_strcmp0(kind, VENTURE_INVOICE_EVENT_LATE_FEE) != 0)
			continue;
		waiver = find_waiver(self, get_id(invoice, "company-id"), venture_entity_get_id(g_ptr_array_index(events, i)), &local);
		if (local != NULL)
		{
			g_propagate_error(error, g_steal_pointer(&local));
			return FALSE;
		}
		*standing = waiver == NULL;
	}
	return TRUE;
}

/*
 * The one place where a void gives back what its invoice consumed. Every
 * void reaches it through perform_transition(), inside the void's own
 * transaction, whoever asked: a person, a quote's revision, an import's
 * rollback. What an invoice took by writing somewhere else is returned
 * here. What it took by being named on an allocation -- a progress slice,
 * a project's time and costs -- needs no write: those readers skip an
 * allocation whose invoice is void
 * (venture_settlement_service_invoice_is_void()), which also frees what
 * voids before this rule had left taken.
 */
static gboolean
release_dependents(VentureSettlementService *self, VentureEntity *invoice, GDateTime *date,
	const VentureActor *actor, GError **error)
{
	return venture_inventory_service_return_invoice(venture_inventory_service_get(self->database),
			invoice, date, actor, error) &&
		venture_sales_order_service_release_invoice(venture_sales_order_service_get(self->database),
			invoice, actor, error);
}

static gboolean
perform_transition(VentureSettlementService *self, VentureEntity *invoice,
	const gchar *state, GDateTime *date, const OpeningPosting *opening,
	const VentureActor *actor, GError **error)
{
	g_autoptr(VentureEntity) previous = NULL;
	g_autoptr(VentureEntity) issued = NULL;
	g_autoptr(VentureInvoiceEvent) event = NULL;
	g_autoptr(VentureMoney) total = NULL;
	g_autoptr(GDateTime) issue_date = NULL;
	g_autoptr(GDateTime) due = NULL;
	g_autofree gchar *from = NULL;
	VentureInvoiceStatus phase;
	VentureInvoiceStatus old_phase;
	gboolean first_issue;

	previous = venture_database_get(self->database, VENTURE_TYPE_INVOICE, venture_entity_get_id(invoice), error);
	if (previous == NULL)
		return FALSE;
	if (venture_entity_get_version(previous) != venture_entity_get_version(invoice))
		return refuse(error, VENTURE_ERROR_CONFLICT, "The invoice changed; read it again");
	if (!check_invoice_edit(self, invoice, previous, error))
		return FALSE;
	if (!venture_invoice_state_machine_get_phase(self->machine, state, &phase, error))
		return FALSE;
	if (phase == VENTURE_INVOICE_STATUS_PAID || phase == VENTURE_INVOICE_STATUS_PARTIALLY_PAID)
		return refuse(error, VENTURE_ERROR_VALIDATION, "Financial status is derived; create a payment or allocation through this service");
	/* A void reverses the issue only; a fee left standing would be owed on
	 * an invoice that no longer exists. */
	if (phase == VENTURE_INVOICE_STATUS_VOID && opening == NULL)
	{
		gboolean standing = FALSE;
		if (!late_fees_standing(self, invoice, &standing, error))
			return FALSE;
		if (standing)
			return refuse(error, VENTURE_ERROR_VALIDATION, "Waive the invoice's late fees before voiding it");
	}
	from = invoice_state(previous);
	if (!venture_invoice_state_machine_get_phase(self->machine, from, &old_phase, error))
		return FALSE;
	/* An opening void may find the invoice settled by an opening credit
	 * whose posting the same rollback reversed; the balance check below
	 * decides whether that is all that settled it. */
	if ((old_phase == VENTURE_INVOICE_STATUS_PAID || old_phase == VENTURE_INVOICE_STATUS_PARTIALLY_PAID) &&
		g_strcmp0(state, "disputed") != 0 && !(opening != NULL && phase == VENTURE_INVOICE_STATUS_VOID))
		return refuse(error, VENTURE_ERROR_VALIDATION, "Refund allocations through VentureSettlementService to reopen a settled invoice");
	if (old_phase != VENTURE_INVOICE_STATUS_DRAFT && phase == VENTURE_INVOICE_STATUS_DRAFT)
		return refuse(error, VENTURE_ERROR_VALIDATION, "An issued invoice cannot become a draft");
	issued = issue_event(self, venture_entity_get_id(invoice), NULL, error);
	if (error != NULL && *error != NULL)
		return FALSE;
	if (issued != NULL)
		g_object_get(issued, "date", &issue_date, "amount", &total, NULL);
	if (!check_date(self, date, issue_date, error) ||
		!check_invoice_chronology(self, venture_entity_get_id(invoice), date, error) ||
		/* A rollback undoes the migration whatever workflow state the
		 * invoice reached since, so its void is checked as one from sent. */
		!venture_invoice_state_machine_check(self->machine, VENTURE_INVOICE(invoice),
			opening != NULL && phase == VENTURE_INVOICE_STATUS_VOID ? "sent" : from, state, error))
		return FALSE;
	first_issue = issued == NULL && phase == VENTURE_INVOICE_STATUS_SENT;
	if (opening != NULL && !first_issue && phase != VENTURE_INVOICE_STATUS_VOID)
		return refuse(error, VENTURE_ERROR_VALIDATION, "An opening invoice can only be issued or voided through its opening path");
	/* An ordinary void would reverse the opening journal into the clearing
	 * account long after the cutover balanced it. Settle an unwanted opening
	 * invoice with a write-off or credit note, or roll back its batch. */
	if (opening == NULL && phase == VENTURE_INVOICE_STATUS_VOID && opening_invoice(previous))
		return refuse(error, VENTURE_ERROR_VALIDATION,
			"A migrated opening invoice cannot be voided; write it off, credit it, or roll back its cutover batch");
	if (opening != NULL && first_issue && (opening->opening_at == NULL ||
		g_date_time_compare(date, opening->opening_at) >= 0))
		return refuse(error, VENTURE_ERROR_VALIDATION, "An opening invoice must be dated before its cutover instant");
	{
		g_autoptr(VentureMoney) net = NULL;
		g_autoptr(VentureMoney) tax = NULL;
		g_autoptr(VentureMoney) discount = NULL;
		g_autoptr(VentureMoney) shipping = NULL;
		if (first_issue)
		{
			g_autoptr(VentureMoney) adjustment = NULL;
			if (opening != NULL)
				g_object_get(invoice, "opening-adjustment", &adjustment, NULL);
			if (!invoice_parts(self, invoice, date, adjustment, &total, &net, &tax, &discount, &shipping, actor, error))
				return FALSE;
		}
		else if (issued != NULL)
		{
			g_object_get(issued, "net-amount", &net, "tax-amount", &tax,
				"discount-amount", &discount, "shipping-amount", &shipping, NULL);
			if (net == NULL && total != NULL)
				net = venture_money_copy(total);
		}
		if (phase == VENTURE_INVOICE_STATUS_VOID && total != NULL)
		{
			g_autoptr(VentureMoney) balance = NULL;
			balance = venture_settlement_service_invoice_balance(self, venture_entity_get_id(invoice), NULL, error);
			if (balance == NULL)
				return FALSE;
			/* Rolling back a migration may void an opening invoice that an
			 * opening credit note of the same migration settled: that
			 * credit's posting is already reversed, so its allocation no
			 * longer carries any balance in the ledger. Anything else
			 * applied must be refunded first, or AR would drift from the
			 * subledger. */
			if (opening != NULL && !venture_money_equal(balance, total))
			{
				g_autoptr(GPtrArray) allocations = find_rows(self, VENTURE_TYPE_PAYMENT_ALLOCATION, "invoice-id",
					venture_entity_get_id(invoice), NULL, error);
				guint a;
				if (allocations == NULL)
					return FALSE;
				for (a = 0; a < allocations->len; a++)
				{
					VentureEntity *allocation = g_ptr_array_index(allocations, a);
					g_autoptr(VentureEntity) credit = NULL;
					if (get_id(allocation, "credit-id") == 0)
						continue;
					credit = venture_database_get(self->database, VENTURE_TYPE_CUSTOMER_CREDIT,
						get_id(allocation, "credit-id"), error);
					if (credit == NULL)
						return FALSE;
					if (get_id(credit, "payment-id") != 0 ||
						!venture_posting_service_source_has_reversal(venture_database_get_posting_service(self->database),
							"customer_credit", venture_entity_get_id(credit), venture_entity_get_organization_id(credit), error))
					{
						if (error != NULL && *error != NULL)
							return FALSE;
						continue;
					}
					if (!accumulate_record(&balance, allocation, FALSE, error))
						return FALSE;
				}
			}
			if (!venture_money_equal(balance, total))
				return refuse(error, VENTURE_ERROR_VALIDATION, "Refund allocated money before voiding the invoice");
		}
		if (total == NULL)
			total = venture_money_new_zero(NULL);
		/* A draft that was never dated (an estimate billed after the work,
		 * or a blank send) takes ordinary terms: thirty days from this
		 * issue date, so it ages and reminders can fall due. A draft that
		 * already has an issue date and no due date stays undated. That is
		 * due_days of zero, and the cash outlook's undated bucket. An
		 * opening invoice keeps the date its migration supplied, including
		 * none. A due date already on the invoice is left alone. */
		if (first_issue && opening == NULL && date != NULL)
		{
			g_autoptr(GDateTime) existing_due = NULL;
			g_autoptr(GDateTime) previous_issued = NULL;
			g_autoptr(GDateTime) terms = NULL;

			g_object_get(invoice, "due-at", &existing_due, NULL);
			g_object_get(previous, "issued-at", &previous_issued, NULL);
			if (existing_due == NULL && previous_issued == NULL)
			{
				terms = g_date_time_add_days(date, 30);
				if (terms == NULL)
					return refuse(error, VENTURE_ERROR_VALIDATION,
						"Due date is outside the supported calendar");
				g_object_set(invoice, "due-at", terms, NULL);
			}
		}
		g_object_get(invoice, "due-at", &due, NULL);
		event = venture_invoice_event_new();
		{
			g_autoptr(VentureMoney) book_total = NULL;
			g_autofree gchar *book = book_currency(self, venture_entity_get_organization_id(invoice), error);
			if (book == NULL)
				return FALSE;
			if (g_strcmp0(venture_money_get_currency(total), book) == 0)
				book_total = venture_money_copy(total);
			else
			{
				g_autoptr(VentureExchangePolicy) policy = venture_rate_table_policy_new(self->database,
					venture_entity_get_organization_id(invoice));
				g_autoptr(GError) missing = NULL;
				/* An opening invoice is valued where its journal posts. */
				book_total = venture_exchange_policy_convert(policy, total, book,
					opening != NULL && opening->opening_at != NULL && first_issue ? opening->opening_at : date, &missing);
				if (book_total == NULL)
					book_total = venture_money_copy(total);
			}
			g_object_set(event, "invoice-id", venture_entity_get_id(invoice),
				"customer-id", get_id(invoice, "company-id"), "date", date,
				"kind", first_issue ? "issue" : (phase == VENTURE_INVOICE_STATUS_VOID ? "void" : "transition"),
				"state", first_issue ? "sent" : state, "due-at", due, "amount", total,
				"book-amount", book_total,
				"net-amount", net, "tax-amount", tax, "discount-amount", discount, "shipping-amount", shipping,
				"venture-id", get_id(invoice, "venture-id"), NULL);
		}
		venture_entity_set_organization_id(VENTURE_ENTITY(event), venture_entity_get_organization_id(invoice));
		if (!check_customer(self, VENTURE_ENTITY(event), error) ||
			!write_record(self, VENTURE_ENTITY(event), actor, error))
			return FALSE;
		if (first_issue && opening != NULL)
		{
			/* No income, tax, deferral schedule or stock movement: the
			 * source system already recognised all of them. */
			if (!post_opening(self, VENTURE_ENTITY(event), opening->opening_at, total,
				opening->clearing_account, TRUE, actor, error))
				return FALSE;
		}
		else if (first_issue)
		{
			g_autoptr(VentureMoney) deferred = NULL;
			g_autoptr(VentureMoney) income = NULL;
			g_autoptr(GPtrArray) income_legs = NULL;
			g_autoptr(VentureMoney) moved = NULL;
			g_autoptr(VentureMoney) remaining = NULL;
			if (!deferred_portion(self, invoice, &deferred, error))
				return FALSE;
			if (deferred != NULL && net != NULL)
			{
				income = venture_money_subtract(net, deferred, error);
				if (income == NULL)
					return FALSE;
			}
			if (!line_income_legs(self, invoice, &income_legs, &moved, error))
				return FALSE;
			if (moved != NULL)
			{
				if (deferred != NULL && !venture_money_is_zero(deferred))
					return refuse(error, VENTURE_ERROR_VALIDATION,
						"A line naming its own income or discount account cannot defer revenue");
				remaining = venture_money_subtract(income != NULL ? income : net, moved, error);
				if (remaining == NULL)
					return FALSE;
			}
			/* The stock leaves on the invoice's own date, not on whatever
			 * date the draft carried, or the clock's when it had none. */
			g_object_set(invoice, "issued-at", date, NULL);
			if (!post_split(self, VENTURE_ENTITY(event), date, total,
				remaining != NULL ? remaining : (income != NULL ? income : net), tax, FALSE, deferred,
				income_legs, actor, error) ||
				!schedule_recognition(self, invoice, deferred, date, actor, error) ||
				!venture_inventory_service_issue_invoice(venture_inventory_service_get(self->database),
					invoice, actor, error))
				return FALSE;
		}
		if (phase == VENTURE_INVOICE_STATUS_VOID && !venture_money_is_zero(total))
		{
			g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_JOURNAL);
			g_autoptr(VentureEntity) journal = NULL;
			g_autoptr(VentureJournal) reversal = NULL;
			g_autoptr(VentureDeferralService) deferrals = venture_deferral_service_new(self->database);

			if (!venture_deferral_service_cancel_invoice(deferrals,
				venture_entity_get_id(invoice), date, actor, error))
				return FALSE;
			/* A void reverses the actual issue valuation and account split.
			 * Current exchange rates and product policies cannot rewrite it. */
			venture_query_set_organization(query, venture_entity_get_organization_id(invoice));
			if (!venture_query_add_filter_string(query, "source-type", VENTURE_FILTER_OP_EQ, "invoice_event", error) ||
				!venture_query_add_filter_int(query, "source-id", VENTURE_FILTER_OP_EQ, venture_entity_get_id(issued), error))
				return FALSE;
			journal = venture_database_find_one(self->database, query, error);
			if (journal == NULL)
			{
				if (error != NULL && *error != NULL)
					return FALSE;
				return refuse(error, VENTURE_ERROR_VALIDATION, "The invoice has no issue journal to reverse");
			}
			reversal = venture_posting_service_reverse(venture_database_get_posting_service(self->database),
				venture_entity_get_id(journal), date, "Invoice void", actor, error);
			if (reversal == NULL)
				return FALSE;
		}
	}
	/* A migrated invoice took nothing here, so its rollback gives nothing
	 * back. */
	if (phase == VENTURE_INVOICE_STATUS_VOID && opening == NULL && !release_dependents(self, invoice, date, actor, error))
		return FALSE;
	g_object_set(invoice, "status", phase, "workflow-state", state, "paid-at", NULL, NULL);
	if (first_issue)
		g_object_set(invoice, "issued-at", date, NULL);
	if (first_issue && opening != NULL)
		g_object_set(invoice, "opening-at", opening->opening_at, NULL);
	/* A rolled-back migration frees the number so the corrected batch can
	 * issue the same document again; the void keeps its history. */
	if (phase == VENTURE_INVOICE_STATUS_VOID && opening != NULL && opening->number_suffix != NULL)
	{
		g_autofree gchar *number = NULL;
		g_autofree gchar *renamed = NULL;
		g_object_get(invoice, "number", &number, NULL);
		renamed = g_strconcat(number != NULL ? number : "", opening->number_suffix, NULL);
		g_object_set(invoice, "number", renamed, NULL);
	}
	return write_record(self, invoice, actor, error);
}

gboolean
venture_settlement_service_invoice_is_void(VentureSettlementService *self, gint64 invoice_id,
	gboolean *is_void, GError **error)
{
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(GError) cause = NULL;
	VentureInvoiceStatus status;

	g_return_val_if_fail(VENTURE_IS_SETTLEMENT_SERVICE(self), FALSE);
	g_return_val_if_fail(is_void != NULL, FALSE);
	*is_void = FALSE;
	if (invoice_id <= 0)
		return TRUE;
	invoice = venture_database_get(self->database, VENTURE_TYPE_INVOICE, invoice_id, &cause);
	if (cause != NULL)
	{
		g_propagate_error(error, g_steal_pointer(&cause));
		return FALSE;
	}
	/* An invoice that cannot be found is not known to be void: what it was
	 * allocated stays taken rather than being billed twice. */
	if (invoice == NULL)
		return TRUE;
	g_object_get(invoice, "status", &status, NULL);
	*is_void = status == VENTURE_INVOICE_STATUS_VOID;
	return TRUE;
}

gboolean
venture_settlement_service_transition(VentureSettlementService *self,
	VentureInvoice *invoice, const gchar *state, GDateTime *date,
	const VentureActor *actor, GError **error)
{
	g_autoptr(VentureAccountingOperation) operation = NULL;
	g_autoptr(VentureEntity) original = NULL;
	gboolean ok;

	operation = accounting_operation(self, "receivables.transition", VENTURE_ENTITY(invoice), NULL,
		operation_date(date, state), venture_entity_get_organization_id(VENTURE_ENTITY(invoice)), actor, error);
	if (operation == NULL) return FALSE;
	if (!begin_operation(self, "invoice", error))
		return FALSE;
	original = snapshot(VENTURE_ENTITY(invoice));
	ok = perform_transition(self, VENTURE_ENTITY(invoice), state, date, NULL, actor, error);
	ok = finish_operation(self, ok, error);
	if (ok) ok = venture_accounting_operation_finish(operation, error);
	if (!ok)
		venture_entity_copy_properties_from(VENTURE_ENTITY(invoice), original, FALSE);
	return ok;
}

gboolean
venture_settlement_service_save_and_send(VentureSettlementService *self,
	VentureInvoice *invoice, const VentureActor *actor, GError **error)
{
	g_autoptr(GDateTime) issued = NULL;
	g_autoptr(VentureEntity) before = NULL;

	g_return_val_if_fail(VENTURE_IS_SETTLEMENT_SERVICE(self), FALSE);
	g_return_val_if_fail(VENTURE_IS_INVOICE(invoice), FALSE);
	/* The save gives @invoice an id and a version that a refused send
	 * rolls back out of the database but not out of the object; put the
	 * object back as it was, so a caller holding it (a staged change
	 * waiting for approval) can try again without updating a row that
	 * does not exist. */
	before = snapshot(VENTURE_ENTITY(invoice));
	g_object_get(invoice, "issued-at", &issued, NULL);
	if (issued == NULL)
	{
		issued = venture_settlement_service_today(self);
		g_object_set(invoice, "issued-at", issued, NULL);
	}
	if (!venture_database_begin(self->database, error))
		return FALSE;
	if (!venture_database_save(self->database, VENTURE_ENTITY(invoice), actor, error) ||
		!venture_settlement_service_transition(self, invoice, "sent", issued, actor, error) ||
		!venture_database_commit(self->database, error))
	{
		venture_database_rollback(self->database);
		venture_entity_copy_properties_from(VENTURE_ENTITY(invoice), before, FALSE);
		return FALSE;
	}
	return TRUE;
}

gboolean
venture_settlement_service_check_new_send(VentureSettlementService *self,
	VentureInvoice *invoice, GError **error)
{
	g_autoptr(VentureMoney) ship = NULL;

	g_return_val_if_fail(VENTURE_IS_SETTLEMENT_SERVICE(self), FALSE);
	g_return_val_if_fail(VENTURE_IS_INVOICE(invoice), FALSE);
	/* An invoice not yet saved has no lines, so what sending would total
	 * is its shipping alone. */
	g_object_get(invoice, "shipping-amount", &ship, NULL);
	if (ship == NULL || venture_money_is_zero(ship))
		return refuse(error, VENTURE_ERROR_VALIDATION, NO_AMOUNT);
	return TRUE;
}

static VentureEntity *
payment_credit(VentureSettlementService *self, gint64 payment_id, GError **error)
{
	g_autoptr(GPtrArray) credits = NULL;

	credits = find_rows(self, VENTURE_TYPE_CUSTOMER_CREDIT, "payment-id", payment_id, NULL, error);
	if (credits == NULL)
		return NULL;
	if (credits->len != 1)
	{
		refuse(error, VENTURE_ERROR_VALIDATION, "The receipt has no unique source credit");
		return NULL;
	}
	return g_object_ref(g_ptr_array_index(credits, 0));
}

static VentureMoney *
credit_remaining(VentureSettlementService *self, VentureEntity *credit,
	GDateTime *cutoff, GError **error)
{
	g_autoptr(VentureMoney) remaining = NULL;
	g_autoptr(GPtrArray) allocations = NULL;
	g_autoptr(GPtrArray) refunds = NULL;
	gint64 payment_id;
	guint i;

	g_object_get(credit, "amount", &remaining, NULL);
	/* A reversed credit-note posting (cutover rollback) still has its
	 * original amount and no allocations; treat it as consumed. */
	if (remaining != NULL && get_id(credit, "payment-id") == 0 &&
		venture_posting_service_source_has_reversal(venture_database_get_posting_service(self->database),
			venture_entity_get_entity_name(credit), venture_entity_get_id(credit),
			venture_entity_get_organization_id(credit), error))
		return venture_money_new_zero(venture_money_get_currency(remaining));
	if (error != NULL && *error != NULL)
		return NULL;
	allocations = find_rows(self, VENTURE_TYPE_PAYMENT_ALLOCATION, "credit-id", venture_entity_get_id(credit), cutoff, error);
	if (allocations == NULL)
		return NULL;
	for (i = 0; i < allocations->len; i++)
		if (!accumulate_record(&remaining, g_ptr_array_index(allocations, i), TRUE, error))
			return NULL;
	payment_id = get_id(credit, "payment-id");
	if (payment_id != 0)
	{
		g_clear_pointer(&allocations, g_ptr_array_unref);
		allocations = find_rows(self, VENTURE_TYPE_PAYMENT_ALLOCATION, "payment-id", payment_id, cutoff, error);
		if (allocations == NULL)
			return NULL;
		for (i = 0; i < allocations->len; i++)
		{
			g_autoptr(VentureMoney) applied = NULL;

			g_object_get(g_ptr_array_index(allocations, i), "amount", &applied, NULL);
			/* An FX receipt's credit starts at its unused book-currency
			 * cash; its document-currency allocation is already excluded. */
			if (applied != NULL && remaining != NULL &&
				g_strcmp0(applied->currency, remaining->currency) != 0)
				continue;
			if (!accumulate_record(&remaining, g_ptr_array_index(allocations, i), TRUE, error))
				return NULL;
		}
	}
	refunds = find_rows(self, VENTURE_TYPE_REFUND, "credit-id", venture_entity_get_id(credit), cutoff, error);
	if (refunds == NULL)
		return NULL;
	for (i = 0; i < refunds->len; i++)
		if (!accumulate_record(&remaining, g_ptr_array_index(refunds, i), TRUE, error))
			return NULL;
	return g_steal_pointer(&remaining);
}

static gboolean
update_credit(VentureSettlementService *self, VentureEntity *credit,
	const VentureActor *actor, GError **error)
{
	g_autoptr(VentureMoney) remaining = NULL;

	remaining = credit_remaining(self, credit, NULL, error);
	if (remaining == NULL)
		return FALSE;
	g_object_set(credit, "remaining", remaining, NULL);
	return write_record(self, credit, actor, error);
}

static gboolean
perform_allocation(VentureSettlementService *self, VentureEntity *allocation,
	const VentureActor *actor, GError **error)
{
	g_autoptr(VentureEntity) credit = NULL;
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(VentureEntity) issued = NULL;
	g_autoptr(VentureMoney) remaining = NULL;
	g_autoptr(VentureMoney) balance = NULL;
	g_autoptr(VentureMoney) amount = NULL;
	g_autoptr(VentureMoney) issued_amount = NULL, issued_book = NULL;
	g_autoptr(GDateTime) date = NULL;
	g_autoptr(GDateTime) source_date = NULL;
	g_autoptr(GDateTime) issue_date = NULL;
	gint64 payment_id;
	gint64 credit_id;
	gint status;

	if (venture_entity_is_persisted(allocation))
		return refuse(error, VENTURE_ERROR_VALIDATION, "Allocations are immutable; record a refund");
	payment_id = get_id(allocation, "payment-id");
	credit_id = get_id(allocation, "credit-id");
	if ((payment_id == 0) == (credit_id == 0))
		return refuse(error, VENTURE_ERROR_VALIDATION, "An allocation requires exactly one payment or credit");
	if (get_id(allocation, "sale-id") != 0)
		return refuse(error, VENTURE_ERROR_VALIDATION, "The sale is derived by the settlement service");
	credit = payment_id != 0 ? payment_credit(self, payment_id, error) :
		venture_database_get(self->database, VENTURE_TYPE_CUSTOMER_CREDIT, credit_id, error);
	if (credit == NULL)
		return FALSE;
	invoice = venture_database_get(self->database, VENTURE_TYPE_INVOICE, get_id(allocation, "invoice-id"), error);
	if (invoice == NULL || !same_owner(allocation, invoice, error) || !same_owner(allocation, credit, error))
		return FALSE;
	if (venture_access_policy_get_declared_owner(venture_database_get_access_policy(self->database), credit) !=
		venture_access_policy_get_declared_owner(venture_database_get_access_policy(self->database), invoice))
		return refuse(error, VENTURE_ERROR_VALIDATION,
			"A personal receipt cannot settle a shared invoice. Use a shared account for shared invoices.");
	if (get_id(invoice, "company-id") != get_id(credit, "customer-id"))
		return refuse(error, VENTURE_ERROR_VALIDATION, "A payment or credit may only settle its own customer's invoices");
	g_object_get(invoice, "status", &status, NULL);
	if (status == VENTURE_INVOICE_STATUS_DRAFT || status == VENTURE_INVOICE_STATUS_VOID)
		return refuse(error, VENTURE_ERROR_VALIDATION, "Only an issued, non-void invoice accepts allocations");
	issued = issue_event(self, venture_entity_get_id(invoice), NULL, error);
	if (issued == NULL)
		return refuse(error, VENTURE_ERROR_VALIDATION, "The invoice has no issue event");
	/* The ordinary allocation clears document-currency receivables. A
	 * book-valued foreign invoice must use the FX receipt path instead. */
	g_object_get(issued, "amount", &issued_amount, "book-amount", &issued_book, NULL);
	if (issued_amount != NULL && issued_book != NULL &&
		g_strcmp0(venture_money_get_currency(issued_amount), venture_money_get_currency(issued_book)))
		return refuse(error, VENTURE_ERROR_VALIDATION,
			"Pay a book-valued foreign invoice directly in the organization book currency; document-currency and explicit credit allocations are unsupported");
	g_object_get(allocation, "amount", &amount, "date", &date, NULL);
	g_object_get(credit, "date", &source_date, NULL);
	g_object_get(issued, "date", &issue_date, NULL);
	if (!check_date(self, date, source_date, error) || !check_date(self, date, issue_date, error))
		return FALSE;
	if (!check_invoice_chronology(self, venture_entity_get_id(invoice), date, error))
		return FALSE;
	remaining = credit_remaining(self, credit, NULL, error);
	if (remaining == NULL || !within(amount, remaining, error))
		return FALSE;
	balance = venture_settlement_service_invoice_balance(self, venture_entity_get_id(invoice), NULL, error);
	if (balance == NULL || !within(amount, balance, error))
		return FALSE;
	/* Legacy cash reports still read sale. Each applied cash amount creates
	 * one sale, including receipts applied from an earlier deposit. Credit
	 * notes have no cash proceeds and create no fictitious sale, and nor does
	 * collecting a migrated opening invoice: the source system already
	 * counted that revenue, and a sale here would count it twice. */
	if (get_id(credit, "payment-id") != 0 && !opening_invoice(invoice))
	{
		g_autoptr(VentureSale) sale = NULL;
		g_autofree gchar *external = g_strdup_printf("allocation:%s", venture_entity_get_uuid(allocation));

		sale = venture_sale_new();
		g_object_set(sale, "venture-id", get_id(invoice, "venture-id"), "gross", amount,
			"occurred-at", date, "channel", "invoice", "external-id", external, NULL);
		venture_entity_set_organization_id(VENTURE_ENTITY(sale), venture_entity_get_organization_id(invoice));
		if (!write_record(self, VENTURE_ENTITY(sale), actor, error))
			return FALSE;
		g_object_set(allocation, "sale-id", venture_entity_get_id(VENTURE_ENTITY(sale)), NULL);
	}
	return write_record(self, allocation, actor, error) &&
		post(self, allocation, date, amount, "1100", "1100", actor, error) &&
		update_credit(self, credit, actor, error) && derive_invoice(self, invoice, date, actor, error);
}

static gboolean
perform_credit(VentureSettlementService *self, VentureEntity *credit,
	const VentureActor *actor, GError **error)
{
	g_autoptr(VentureMoney) amount = NULL;
	g_autoptr(GDateTime) date = NULL;
	g_autofree gchar *kind = NULL;

	if (venture_entity_is_persisted(credit))
		return refuse(error, VENTURE_ERROR_VALIDATION, "Credits and their derived remaining balances are immutable");
	if (opening_invoice(credit))
		return refuse(error, VENTURE_ERROR_VALIDATION, "An opening credit is created by the cutover through VentureSettlementService");
	g_object_get(credit, "amount", &amount, "date", &date, "kind", &kind, NULL);
	if ((g_strcmp0(kind, "credit_note") != 0 && g_strcmp0(kind, "write_off") != 0) || get_id(credit, "payment-id") != 0)
		return refuse(error, VENTURE_ERROR_VALIDATION, "Create a payment for a deposit or overpayment; only credit_note or write_off may be entered directly");
	if (!check_amount(amount, error) || !check_date(self, date, NULL, error) || !check_customer(self, credit, error))
		return FALSE;
	g_object_set(credit, "remaining", amount, NULL);
	if (g_strcmp0(kind, "write_off") == 0)
		return write_record(self, credit, actor, error) && post(self, credit, date, amount, "6800", "1100", actor, error);
	{
		g_autoptr(VentureMoney) tax = NULL;
		g_autoptr(VentureMoney) net = NULL;
		g_object_get(credit, "tax-amount", &tax, NULL);
		if (tax != NULL && !venture_money_is_zero(tax))
		{
			net = venture_money_subtract(amount, tax, error);
			if (net == NULL)
				return FALSE;
			return write_record(self, credit, actor, error) &&
				post_split(self, credit, date, amount, net, tax, TRUE, NULL, NULL, actor, error);
		}
	}
	return write_record(self, credit, actor, error) && post(self, credit, date, amount, "4000", "1100", actor, error);
}

static gboolean
post_fx_receipt(VentureSettlementService *self, VentureEntity *source, GDateTime *date,
	const VentureMoney *cash, const VentureMoney *released, const VentureActor *actor, GError **error)
{
	g_autoptr(GPtrArray) entries = g_ptr_array_new_with_free_func(g_object_unref);
	g_autoptr(VentureMoney) difference = NULL;
	g_autofree gchar *transaction = NULL;
	gint64 cash_account = 0, ar = 0, fx = 0;
	gint64 org = venture_entity_get_organization_id(source);

	if (!check_amount(cash, error) || !check_amount(released, error))
		return FALSE;
	if (!resolve_code(self, "1000", org, &cash_account, error) ||
		!resolve_code(self, "1100", org, &ar, error) ||
		!resolve_code(self, "7600", org, &fx, error))
		return FALSE;
	difference = venture_money_subtract(cash, released, error);
	if (difference == NULL)
		return FALSE;
	transaction = g_strdup_printf("receivables:%s:%s", venture_entity_get_entity_name(source),
		venture_entity_get_uuid(source));
	add_leg(entries, source, date, transaction, cash_account, VENTURE_LEDGER_SIDE_DEBIT, cash);
	add_leg(entries, source, date, transaction, ar, VENTURE_LEDGER_SIDE_CREDIT, released);
	if (venture_money_get_amount(difference) > 0)
		add_leg(entries, source, date, transaction, fx, VENTURE_LEDGER_SIDE_CREDIT, difference);
	else if (venture_money_get_amount(difference) < 0)
	{
		g_autoptr(VentureMoney) zero = venture_money_new_zero(venture_money_get_currency(difference));
		g_autoptr(VentureMoney) loss = venture_money_subtract(zero, difference, error);
		if (loss == NULL)
			return FALSE;
		add_leg(entries, source, date, transaction, fx, VENTURE_LEDGER_SIDE_DEBIT, loss);
	}
	return venture_receivables_post_batch(self, entries, NULL, actor, error);
}

static gboolean
settle_foreign_payment(VentureSettlementService *self, VentureEntity *payment,
	VentureEntity *invoice, const VentureMoney *cash, GDateTime *date,
	const VentureActor *actor, GError **error)
{
	g_autoptr(VentureEntity) issued = NULL;
	g_autoptr(GDateTime) issue_date = NULL;
	g_autoptr(VentureMoney) remaining = NULL;
	g_autoptr(VentureMoney) issued_total = NULL;
	g_autoptr(VentureMoney) issued_book = NULL;
	g_autoptr(VentureMoney) released = NULL;
	g_autoptr(VenturePaymentAllocation) allocation = NULL;
	g_autoptr(VentureSale) sale = NULL;
	g_autofree gchar *book = NULL;
	g_autofree gchar *external = NULL;

	/* The FX branch bypasses perform_allocation, so preserve its ownership
	 * and chronology checks before writing derived settlement evidence. */
	if (!same_owner(payment, invoice, error))
		return FALSE;
	if (get_id(payment, "customer-id") != get_id(invoice, "company-id"))
		return refuse(error, VENTURE_ERROR_VALIDATION, "The payment and invoice belong to different customers");
	book = book_currency(self, venture_entity_get_organization_id(invoice), error);
	if (book == NULL)
		return FALSE;
	if (g_strcmp0(venture_money_get_currency(cash), book) != 0)
		return refuse(error, VENTURE_ERROR_VALIDATION,
			"Pay a foreign invoice in the organization book currency; mixed currencies require an exchange_rate");
	remaining = venture_settlement_service_invoice_balance(self, venture_entity_get_id(invoice), NULL, error);
	if (remaining == NULL || !check_amount(remaining, error))
		return FALSE;
	issued = issue_event(self, venture_entity_get_id(invoice), NULL, error);
	if (issued == NULL)
		return refuse(error, VENTURE_ERROR_VALIDATION, "The invoice has no issue event");
	g_object_get(issued, "amount", &issued_total, "book-amount", &issued_book, "date", &issue_date, NULL);
	if (!check_date(self, date, issue_date, error) ||
		!check_invoice_chronology(self, venture_entity_get_id(invoice), date, error))
		return FALSE;
	if (issued_book == NULL)
		issued_book = venture_money_copy(issued_total);
	if (issued_total == NULL || venture_money_is_zero(issued_total))
		return refuse(error, VENTURE_ERROR_VALIDATION, "The invoice has no issued amount");
	if (g_strcmp0(venture_money_get_currency(issued_book), venture_money_get_currency(cash)) != 0)
		return refuse(error, VENTURE_ERROR_VALIDATION,
			"No exchange rate valued this invoice into the book currency; record an exchange_rate");
	{
		g_autoptr(VentureExchangePolicy) policy = NULL;
		g_autoptr(VentureMoney) remaining_book = NULL;
		g_autoptr(VentureMoney) applied_doc = NULL;
		g_autoptr(VentureMoney) applied_cash = NULL;
		g_autoptr(VentureMoney) leftover = NULL;
		gint64 org = venture_entity_get_organization_id(invoice);
		policy = venture_rate_table_policy_new(self->database, org);
		remaining_book = venture_exchange_policy_convert(policy, remaining, book, date, error);
		if (remaining_book == NULL)
			return FALSE;
		if (venture_money_get_amount(cash) >= venture_money_get_amount(remaining_book))
		{
			applied_doc = venture_money_copy(remaining);
			applied_cash = venture_money_copy(remaining_book);
		}
		else
		{
			applied_doc = venture_money_multiply_rational(remaining, cash->amount, remaining_book->amount, error);
			applied_cash = venture_money_copy(cash);
		}
		if (applied_doc == NULL || applied_cash == NULL)
			return FALSE;
		{
			g_autoptr(VentureMoney) before = NULL;
			g_autoptr(VentureMoney) after = NULL;
			gint64 settled = issued_total->amount - remaining->amount;

			/* Difference cumulative rounded valuations, so the final partial
			 * receipt releases the last book cent instead of stranding it. */
			before = venture_money_multiply_rational(issued_book, settled, issued_total->amount, error);
			if (before == NULL)
				return FALSE;
			after = venture_money_multiply_rational(issued_book, settled + applied_doc->amount, issued_total->amount, error);
			if (after == NULL)
				return FALSE;
			released = venture_money_subtract(after, before, error);
			if (released == NULL)
				return FALSE;
		}
		leftover = venture_money_subtract(cash, applied_cash, error);
		if (leftover == NULL)
			return FALSE;
		if (venture_money_get_amount(leftover) < 0)
		{
			g_clear_pointer(&leftover, venture_money_free);
			leftover = venture_money_new_zero(book);
		}
		allocation = venture_payment_allocation_new();
		g_object_set(allocation, "payment-id", venture_entity_get_id(payment),
			"invoice-id", venture_entity_get_id(invoice), "amount", applied_doc, "date", date, NULL);
		venture_entity_set_organization_id(VENTURE_ENTITY(allocation), org);
		external = g_strdup_printf("allocation:%s", venture_entity_get_uuid(VENTURE_ENTITY(allocation)));
		sale = venture_sale_new();
		g_object_set(sale, "venture-id", get_id(invoice, "venture-id"), "gross", applied_cash,
			"occurred-at", date, "channel", "invoice", "external-id", external, NULL);
		venture_entity_set_organization_id(VENTURE_ENTITY(sale), org);
		if (!write_record(self, VENTURE_ENTITY(sale), actor, error))
			return FALSE;
		g_object_set(allocation, "sale-id", venture_entity_get_id(VENTURE_ENTITY(sale)), NULL);
		if (!write_record(self, VENTURE_ENTITY(allocation), actor, error))
			return FALSE;
		{
			g_autoptr(VentureMoney) credited = venture_money_add(released, leftover, error);

			/* Post the whole receipt once: its unused cash remains a credit
			 * in AR, while only the allocated cash contributes to FX. */
			if (credited == NULL || !post_fx_receipt(self, payment, date, cash, credited, actor, error))
				return FALSE;
		}
		if (venture_money_get_amount(leftover) > 0)
		{
			g_autoptr(VentureCustomerCredit) credit = venture_customer_credit_new();
			g_object_set(credit, "customer-id", get_id(invoice, "company-id"), "date", date,
				"amount", leftover, "remaining", leftover, "payment-id", venture_entity_get_id(payment),
				"kind", "overpayment", NULL);
			venture_entity_set_organization_id(VENTURE_ENTITY(credit), org);
			if (!write_record(self, VENTURE_ENTITY(credit), actor, error))
				return FALSE;
		}
		return derive_invoice(self, invoice, date, actor, error);
	}
}

static gboolean
perform_payment(VentureSettlementService *self, VentureEntity *payment,
	GPtrArray *allocations, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureCustomerCredit) credit = NULL;
	g_autoptr(VentureMoney) amount = NULL;
	g_autoptr(GDateTime) date = NULL;
	g_autofree gchar *external = NULL;
	g_autofree gchar *key = NULL;
	gint64 invoice_id;
	guint i;

	if (venture_entity_is_persisted(payment))
		return refuse(error, VENTURE_ERROR_VALIDATION, "Payments are immutable; allocate unused funds or record a refund");
	g_object_get(payment, "amount", &amount, "date", &date, "external-id", &external, NULL);
	if (!check_amount(amount, error) || !check_date(self, date, NULL, error) || !check_customer(self, payment, error))
		return FALSE;
	if (external != NULL && *external != '\0')
	{
		g_autoptr(VentureQuery) query = NULL;
		gint64 count;

		query = venture_query_new(VENTURE_TYPE_PAYMENT);
		venture_query_set_include_deleted(query, TRUE);
		venture_query_set_organization(query, venture_entity_get_organization_id(payment));
		if (!venture_query_add_filter_string(query, "external-id", VENTURE_FILTER_OP_EQ, external, error))
			return FALSE;
		count = venture_database_count(self->database, query, error);
		if (count < 0)
			return FALSE;
		if (count > 0)
			return refuse(error, VENTURE_ERROR_ALREADY_EXISTS, "That external ID already exists in this organization");
		key = g_strdup_printf("%" G_GINT64_FORMAT ":%s", venture_entity_get_organization_id(payment), external);
	}
	g_object_set(payment, "external-key", key, NULL);
	if (!write_record(self, payment, actor, error))
		return FALSE;
	invoice_id = get_id(payment, "invoice-id");
	if (invoice_id != 0 && allocations == NULL)
	{
		g_autoptr(VentureEntity) invoice = venture_database_get(self->database, VENTURE_TYPE_INVOICE, invoice_id, error);
		g_autoptr(VentureMoney) remaining = NULL;
		if (invoice == NULL)
			return FALSE;
		remaining = venture_settlement_service_invoice_balance(self, invoice_id, NULL, error);
		if (remaining == NULL)
			return FALSE;
		if (g_strcmp0(venture_money_get_currency(amount), venture_money_get_currency(remaining)) != 0)
			return settle_foreign_payment(self, payment, invoice, amount, date, actor, error);
	}
	credit = venture_customer_credit_new();
	invoice_id = get_id(payment, "invoice-id");
	g_object_set(credit, "customer-id", get_id(payment, "customer-id"), "date", date,
		"amount", amount, "remaining", amount, "payment-id", venture_entity_get_id(payment),
		"kind", invoice_id != 0 || (allocations != NULL && allocations->len > 0) ? "overpayment" : "deposit", NULL);
	venture_entity_set_organization_id(VENTURE_ENTITY(credit), venture_entity_get_organization_id(payment));
	if (!write_record(self, VENTURE_ENTITY(credit), actor, error) ||
		!post(self, payment, date, amount, "1000", "1100", actor, error) ||
		!post(self, VENTURE_ENTITY(credit), date, amount, "1100", "1100", actor, error))
		return FALSE;
	if (allocations != NULL)
	{
		if (invoice_id != 0)
			return refuse(error, VENTURE_ERROR_VALIDATION, "Supply invoice-id or an allocation batch, not both");
		for (i = 0; i < allocations->len; i++)
		{
			VentureEntity *allocation;

			allocation = g_ptr_array_index(allocations, i);
			if (!VENTURE_IS_PAYMENT_ALLOCATION(allocation) || get_id(allocation, "payment-id") != 0 || get_id(allocation, "credit-id") != 0)
				return refuse(error, VENTURE_ERROR_VALIDATION, "A receipt batch requires new allocations without an existing source");
			g_object_set(allocation, "payment-id", venture_entity_get_id(payment), "date", date, NULL);
			venture_entity_set_organization_id(allocation, venture_entity_get_organization_id(payment));
			if (!perform_allocation(self, allocation, actor, error))
				return FALSE;
		}
	}
	else if (invoice_id != 0)
	{
		g_autoptr(VenturePaymentAllocation) allocation = NULL;
		g_autoptr(VentureMoney) balance = NULL;
		g_autoptr(VentureMoney) difference = NULL;
		const VentureMoney *applied;

		balance = venture_settlement_service_invoice_balance(self, invoice_id, NULL, error);
		if (balance == NULL || !check_amount(balance, error))
			return FALSE;
		difference = venture_money_subtract(amount, balance, error);
		if (difference == NULL)
			return FALSE;
		applied = venture_money_get_amount(difference) < 0 ? amount : balance;
		allocation = venture_payment_allocation_new();
		g_object_set(allocation, "payment-id", venture_entity_get_id(payment), "invoice-id", invoice_id,
			"amount", applied, "date", date, NULL);
		venture_entity_set_organization_id(VENTURE_ENTITY(allocation), venture_entity_get_organization_id(payment));
		if (!perform_allocation(self, VENTURE_ENTITY(allocation), actor, error))
			return FALSE;
	}
	return TRUE;
}

gboolean
venture_settlement_service_apply_payment(VentureSettlementService *self,
	VenturePayment *payment, GPtrArray *allocations, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureAccountingOperation) operation = NULL;
	g_autoptr(VentureEntity) approval = NULL;
	g_autoptr(VentureEntity) original = NULL;
	g_autoptr(GPtrArray) originals = NULL;
	gboolean ok;
	guint i;

	operation = accounting_operation(self, "receivables.apply_payment", VENTURE_ENTITY(payment), allocations,
		NULL, venture_entity_get_organization_id(VENTURE_ENTITY(payment)), actor, error);
	if (operation == NULL) return FALSE;
	if (!venture_accounting_approval_allow(self->database, "pay", VENTURE_ENTITY(payment),
		allocations, actor, &approval, error))
		return FALSE;
	if (!begin_operation(self, "payment", error))
		return FALSE;
	original = snapshot(VENTURE_ENTITY(payment));
	originals = g_ptr_array_new_with_free_func(g_object_unref);
	if (allocations != NULL)
		for (i = 0; i < allocations->len; i++)
		{
			if (!VENTURE_IS_PAYMENT_ALLOCATION(g_ptr_array_index(allocations, i)))
			{
				refuse(error, VENTURE_ERROR_VALIDATION, "The batch may only contain payment allocations");
				return finish_operation(self, FALSE, error);
			}
			g_ptr_array_add(originals, snapshot(g_ptr_array_index(allocations, i)));
		}
	ok = perform_payment(self, VENTURE_ENTITY(payment), allocations, actor, error);
	if (ok)
		ok = venture_accounting_approval_consume(self->database, approval, actor, error);
	ok = finish_operation(self, ok, error);
	if (ok) ok = venture_accounting_operation_finish(operation, error);
	if (!ok)
	{
		venture_entity_copy_properties_from(VENTURE_ENTITY(payment), original, FALSE);
		for (i = 0; i < originals->len; i++)
			venture_entity_copy_properties_from(g_ptr_array_index(allocations, i), g_ptr_array_index(originals, i), FALSE);
	}
	return ok;
}

/* The share of @whole that passes when a cumulative figure out of @total
 * moves from @before to @after. Each end is rounded and the two subtracted,
 * so all the steps together make exactly @whole. */
static VentureMoney *
cumulative_share(const VentureMoney *whole, gint64 before, gint64 after, gint64 total, GError **error)
{
	g_autoptr(VentureMoney) low = venture_money_multiply_rational(whole, before, total, error);
	g_autoptr(VentureMoney) high = low != NULL ? venture_money_multiply_rational(whole, after, total, error) : NULL;

	return high != NULL ? venture_money_subtract(high, low, error) : NULL;
}

/*
 * What refunding @amount of @allocation gives back when book-currency cash
 * settled a foreign invoice. The refund is in the invoice's currency, like
 * its allocation; @cash is the same share of the money that came in, in the
 * currency it came in, and @restored the receivable at the value frozen when
 * the invoice was issued. No rate of today enters: the exchange gain or loss
 * of the receipt is taken back with it. Both stay NULL for an allocation in
 * the currency of its cash.
 */
static gboolean
foreign_refund(VentureSettlementService *self, VentureEntity *allocation, VentureEntity *invoice,
	const VentureMoney *amount, const VentureMoney *available, VentureMoney **cash,
	VentureMoney **restored, GError **error)
{
	g_autoptr(VentureEntity) sale = NULL;
	g_autoptr(VentureEntity) issued = NULL;
	g_autoptr(VentureMoney) gross = NULL;
	g_autoptr(VentureMoney) applied = NULL;
	g_autoptr(VentureMoney) issued_total = NULL;
	g_autoptr(VentureMoney) issued_book = NULL;
	g_autoptr(VentureMoney) balance = NULL;
	g_autoptr(GError) cause = NULL;
	gint64 refunded, settled;

	if (get_id(allocation, "sale-id") == 0)
		return TRUE;
	sale = venture_database_get(self->database, VENTURE_TYPE_SALE, get_id(allocation, "sale-id"), &cause);
	if (cause != NULL)
	{
		g_propagate_error(error, g_steal_pointer(&cause));
		return FALSE;
	}
	if (sale == NULL)
		return TRUE;
	g_object_get(sale, "gross", &gross, NULL);
	g_object_get(allocation, "amount", &applied, NULL);
	if (gross == NULL || applied == NULL ||
		g_strcmp0(venture_money_get_currency(gross), venture_money_get_currency(applied)) == 0)
		return TRUE;
	if (!check_amount(amount, error) || !within(amount, available, error))
		return FALSE;
	issued = issue_event(self, venture_entity_get_id(invoice), NULL, error);
	if (issued == NULL)
		return (error != NULL && *error != NULL) ? FALSE :
			refuse(error, VENTURE_ERROR_VALIDATION, "The invoice has no issue event");
	g_object_get(issued, "amount", &issued_total, "book-amount", &issued_book, NULL);
	balance = venture_settlement_service_invoice_balance(self, venture_entity_get_id(invoice), NULL, error);
	if (balance == NULL)
		return FALSE;
	if (issued_total == NULL || venture_money_is_zero(issued_total) || issued_book == NULL ||
		g_strcmp0(venture_money_get_currency(issued_book), venture_money_get_currency(gross)) != 0)
		return refuse(error, VENTURE_ERROR_VALIDATION, "The invoice has no frozen value in the currency it was paid in");
	refunded = applied->amount - available->amount;
	*cash = cumulative_share(gross, refunded, refunded + amount->amount, applied->amount, error);
	if (*cash == NULL)
		return FALSE;
	/* The mirror of what a receipt releases: the receivable is worth the
	 * issued value less the rounded value of what is settled, always. */
	settled = issued_total->amount - balance->amount;
	*restored = cumulative_share(issued_book, settled - amount->amount, settled, issued_total->amount, error);
	return *restored != NULL;
}

/* The opposite of post_fx_receipt(): the receivable returns at its frozen
 * value, the cash leaves, and account 7600 takes the difference back. */
static gboolean
post_fx_refund(VentureSettlementService *self, VentureEntity *refund, GDateTime *date,
	const VentureMoney *cash, const VentureMoney *restored, const VentureActor *actor, GError **error)
{
	g_autoptr(GPtrArray) entries = g_ptr_array_new_with_free_func(g_object_unref);
	g_autoptr(VentureMoney) gain = NULL;
	g_autoptr(VentureMoney) loss = NULL;
	g_autofree gchar *transaction = NULL;
	gint64 cash_account = 0, ar = 0, fx = 0;
	gint64 org = venture_entity_get_organization_id(refund);

	if (!resolve_code(self, "1000", org, &cash_account, error) ||
		!resolve_code(self, "1100", org, &ar, error) ||
		!resolve_code(self, "7600", org, &fx, error))
		return FALSE;
	gain = venture_money_subtract(cash, restored, error);
	loss = gain != NULL ? venture_money_subtract(restored, cash, error) : NULL;
	if (loss == NULL)
		return FALSE;
	transaction = g_strdup_printf("receivables:%s:%s", venture_entity_get_entity_name(refund),
		venture_entity_get_uuid(refund));
	add_leg(entries, refund, date, transaction, ar, VENTURE_LEDGER_SIDE_DEBIT, restored);
	add_leg(entries, refund, date, transaction, cash_account, VENTURE_LEDGER_SIDE_CREDIT, cash);
	if (venture_money_get_amount(gain) > 0)
		add_leg(entries, refund, date, transaction, fx, VENTURE_LEDGER_SIDE_DEBIT, gain);
	else
		add_leg(entries, refund, date, transaction, fx, VENTURE_LEDGER_SIDE_CREDIT, loss);
	/* A few minor units of the invoice may be worth none of the book's. */
	return entries->len == 0 || venture_receivables_post_batch(self, entries, NULL, actor, error);
}

static gboolean
perform_refund(VentureSettlementService *self, VentureEntity *refund,
	const VentureActor *actor, GError **error)
{
	g_autoptr(VentureEntity) payment = NULL;
	g_autoptr(VentureMoney) cash_back = NULL;
	g_autoptr(VentureMoney) restored = NULL;
	VentureEntity *source;
	g_autoptr(VentureEntity) allocation = NULL;
	g_autoptr(VentureEntity) credit = NULL;
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(VentureMoney) available = NULL;
	g_autoptr(VentureMoney) amount = NULL;
	g_autoptr(GDateTime) date = NULL;
	g_autoptr(GDateTime) source_date = NULL;
	gint64 allocation_id;
	gint64 credit_id;

	if (get_id(refund, "sale-id") != 0)
		return refuse(error, VENTURE_ERROR_VALIDATION, "The refund cash adjustment is derived");
	if (venture_entity_is_persisted(refund))
		return refuse(error, VENTURE_ERROR_VALIDATION, "Refunds are immutable");
	allocation_id = get_id(refund, "allocation-id");
	credit_id = get_id(refund, "credit-id");
	if ((allocation_id == 0) == (credit_id == 0))
		return refuse(error, VENTURE_ERROR_VALIDATION, "A refund requires exactly one allocation or unused credit");
	g_object_get(refund, "amount", &amount, "date", &date, NULL);
	if (allocation_id != 0)
	{
		g_autoptr(GPtrArray) refunds = NULL;
		gint64 payment_id;
		guint i;

		allocation = venture_database_get(self->database, VENTURE_TYPE_PAYMENT_ALLOCATION, allocation_id, error);
		if (allocation == NULL || !same_owner(refund, allocation, error))
			return FALSE;
		payment_id = get_id(allocation, "payment-id");
		invoice = venture_database_get(self->database, VENTURE_TYPE_INVOICE, get_id(allocation, "invoice-id"), error);
		if (invoice == NULL)
			return FALSE;
		g_object_get(allocation, "amount", &available, "date", &source_date, NULL);
		refunds = find_rows(self, VENTURE_TYPE_REFUND, "allocation-id", allocation_id, NULL, error);
		if (refunds == NULL)
			return FALSE;
		for (i = 0; i < refunds->len; i++)
			if (!accumulate_record(&available, g_ptr_array_index(refunds, i), TRUE, error))
				return FALSE;
		if (!foreign_refund(self, allocation, invoice, amount, available, &cash_back, &restored, error))
			return FALSE;
		/* Cash that settled a foreign invoice left a credit only when there
		 * was too much of it, and that credit is not what is refunded here:
		 * the receipt itself is the source. */
		if (cash_back == NULL)
		{
			credit = payment_id != 0 ? payment_credit(self, payment_id, error) :
				venture_database_get(self->database, VENTURE_TYPE_CUSTOMER_CREDIT, get_id(allocation, "credit-id"), error);
			if (credit == NULL)
				return FALSE;
			if (get_id(credit, "payment-id") == 0)
				return refuse(error, VENTURE_ERROR_VALIDATION, "An applied credit note is not a cash receipt to refund");
		}
		else
		{
			payment = venture_database_get(self->database, VENTURE_TYPE_PAYMENT, payment_id, error);
			if (payment == NULL)
				return (error != NULL && *error != NULL) ? FALSE :
					refuse(error, VENTURE_ERROR_VALIDATION, "The receipt of this allocation is missing");
		}
	}
	else
	{
		credit = venture_database_get(self->database, VENTURE_TYPE_CUSTOMER_CREDIT, credit_id, error);
		if (credit == NULL)
			return FALSE;
		g_object_get(credit, "date", &source_date, NULL);
		available = credit_remaining(self, credit, NULL, error);
		if (available == NULL)
			return FALSE;
	}
	if (payment == NULL && get_id(credit, "payment-id") > 0) {
		payment = venture_database_get(self->database, VENTURE_TYPE_PAYMENT, get_id(credit, "payment-id"), error);
		if (!payment) return FALSE;
	}
	if (payment != NULL) {
		g_autoptr(VentureEntity) cash = NULL;
		VentureAccessPolicy *policy = venture_database_get_access_policy(self->database);
		gint64 cash_owner = 0;
		if (self->cash_account > 0) {
			cash = venture_database_get(self->database, VENTURE_TYPE_ACCOUNT, self->cash_account, error);
			if (!cash) return FALSE;
			cash_owner = venture_access_policy_get_declared_owner(policy, cash);
		}
		if ((cash_owner != 0 || venture_access_policy_get_declared_owner(policy, payment) != 0) &&
			get_id(payment, "cash-account-id") != self->cash_account)
			return refuse(error, VENTURE_ERROR_VALIDATION,
				"Refund a personal receipt from its original account; record account transfers separately");
	}
	source = credit != NULL ? credit : payment;
	if (!same_owner(refund, source, error) || !check_customer(self, refund, error))
		return FALSE;
	if (get_id(refund, "customer-id") != get_id(source, "customer-id"))
		return refuse(error, VENTURE_ERROR_VALIDATION, "The refund must belong to the source customer");
	if (!check_date(self, date, source_date, error) || !within(amount, available, error))
		return FALSE;
	if (invoice != NULL && !check_invoice_chronology(self, venture_entity_get_id(invoice), date, error))
		return FALSE;
	if (!write_record(self, refund, actor, error))
		return FALSE;
	if (cash_back != NULL ? !post_fx_refund(self, refund, date, cash_back, restored, actor, error) :
		!post(self, refund, date, amount, "1100", "1000", actor, error))
		return FALSE;
	/* A foreign receipt always counted a sale, whatever the invoice. */
	if (allocation != NULL && cash_back == NULL && opening_invoice(invoice))
	{
		if (!derive_invoice(self, invoice, date, actor, error))
			return FALSE;
	}
	else if (allocation != NULL)
	{
		g_autoptr(VentureSale) adjustment = venture_sale_new();
		const VentureMoney *paid_out = cash_back != NULL ? cash_back : amount;
		g_autoptr(VentureMoney) zero = venture_money_new_zero(paid_out->currency);
		g_autoptr(VentureMoney) negative = venture_money_subtract(zero, paid_out, error);
		g_autofree gchar *external = g_strdup_printf("refund:%s", venture_entity_get_uuid(refund));

		/* A later refund belongs to its own cash-report period. Rewriting
		 * the old sale would change the figures of an already closed month. */
		if (negative == NULL)
			return FALSE;
		g_object_set(adjustment, "organization-id", venture_entity_get_organization_id(refund),
			"venture-id", get_id(invoice, "venture-id"), "occurred-at", date,
			"gross", negative, "channel", "invoice", "external-id", external, NULL);
		if (!write_record(self, VENTURE_ENTITY(adjustment), actor, error))
			return FALSE;
		g_object_set(refund, "sale-id", venture_entity_get_id(VENTURE_ENTITY(adjustment)), NULL);
		if (!write_record(self, refund, actor, error) || !derive_invoice(self, invoice, date, actor, error))
			return FALSE;
	}
	return credit == NULL || update_credit(self, credit, actor, error);
}

static gboolean
has_changed(VentureEntity *previous, VentureEntity *record, const gchar *const *fields)
{
	g_autoptr(JsonNode) diff = NULL;
	guint i;

	diff = venture_entity_diff(previous, record);
	for (i = 0; fields[i] != NULL; i++)
		if (json_object_has_member(json_node_get_object(diff), fields[i]))
			return TRUE;
	return FALSE;
}

static gboolean
check_invoice_edit(VentureSettlementService *self, VentureEntity *record,
	VentureEntity *previous, GError **error)
{
	static const gchar *const financial[] = {
		"company_id", "organization_id", "venture_id", "issued_at", "due_at", "number", NULL
	};
	static const gchar *const derived[] = { "paid_at", "workflow_state", "deleted_at", "opening_at", "opening_adjustment", NULL };
	gint status;
	gint old_status;

	g_object_get(record, "status", &status, NULL);
	old_status = VENTURE_INVOICE_STATUS_DRAFT;
	if (previous != NULL)
		g_object_get(previous, "status", &old_status, NULL);
	if ((previous == NULL || status != old_status) &&
		(status == VENTURE_INVOICE_STATUS_PAID || status == VENTURE_INVOICE_STATUS_PARTIALLY_PAID))
		return refuse(error, VENTURE_ERROR_VALIDATION, "Use VentureSettlementService to apply a payment; status=paid is derived from allocations");
	if (previous == NULL)
	{
		g_autoptr(VentureMoney) adjustment = NULL;
		g_autoptr(GDateTime) paid = NULL;
		g_autofree gchar *workflow = NULL;

		g_object_get(record, "paid-at", &paid, "workflow-state", &workflow, "opening-adjustment", &adjustment, NULL);
		if (status != VENTURE_INVOICE_STATUS_DRAFT || paid != NULL || (workflow != NULL && *workflow != '\0') ||
			opening_invoice(record) || adjustment != NULL)
			return refuse(error, VENTURE_ERROR_VALIDATION, "Create a draft, add its lines, then issue it through VentureSettlementService");
	}
	else
	{
		if (has_changed(previous, record, derived))
			return refuse(error, VENTURE_ERROR_VALIDATION, "Paid time, workflow state and deletion are controlled by VentureSettlementService");
		if (old_status != VENTURE_INVOICE_STATUS_DRAFT && has_changed(previous, record, financial))
			return refuse(error, VENTURE_ERROR_VALIDATION, "The issued invoice's customer, dates and amount are frozen");
	}
	return TRUE;
}

static gboolean
check_line(VentureSettlementService *self, VentureEntity *record, VentureEntity *previous, GError **error)
{
	g_autoptr(VentureEntity) invoice = NULL;
	gint64 invoice_id = get_id(record, "invoice-id");
	gint status;

	/* venture_database_get() answers a missing row with NULL and no error,
	 * so both cases are said here -- a bare FALSE reached a person as a 500
	 * reading "Unknown error". */
	if (invoice_id <= 0)
	{
		venture_set_error_validation(error, "invoice_id", "An invoice line needs the invoice it belongs to");
		return FALSE;
	}
	invoice = venture_database_get(self->database, VENTURE_TYPE_INVOICE, invoice_id, error);
	if (invoice == NULL)
	{
		if (error != NULL && *error == NULL)
			venture_set_error_validation(error, "invoice_id", "Invoice #%" G_GINT64_FORMAT " does not exist", invoice_id);
		return FALSE;
	}
	if (!same_owner(record, invoice, error))
		return FALSE;
	g_object_get(invoice, "status", &status, NULL);
	if (status != VENTURE_INVOICE_STATUS_DRAFT)
		return refuse(error, VENTURE_ERROR_VALIDATION, "Lines on an issued invoice are frozen; use VentureSettlementService for credits");
	if (previous != NULL && get_id(previous, "invoice-id") != get_id(record, "invoice-id"))
	{
		g_clear_object(&invoice);
		invoice = venture_database_get(self->database, VENTURE_TYPE_INVOICE, get_id(previous, "invoice-id"), error);
		if (invoice == NULL)
			return FALSE;
		g_object_get(invoice, "status", &status, NULL);
		if (status != VENTURE_INVOICE_STATUS_DRAFT)
			return refuse(error, VENTURE_ERROR_VALIDATION, "An issued invoice line cannot be moved to a draft");
	}
	return TRUE;
}

static gboolean
is_history(VentureEntity *record)
{
	return VENTURE_IS_PAYMENT(record) || VENTURE_IS_PAYMENT_ALLOCATION(record) ||
		VENTURE_IS_CUSTOMER_CREDIT(record) || VENTURE_IS_REFUND(record) || VENTURE_IS_INVOICE_EVENT(record);
}

gboolean
venture_receivables_check_removal(VentureDatabase *database, VentureEntity *record, GError **error)
{
	g_autoptr(VentureEntity) stored = NULL;
	gint status;

	if (VENTURE_IS_SALE(record))
		return venture_receivables_check_sale(database, record, error);
	if (is_history(record))
		return refuse(error, VENTURE_ERROR_VALIDATION, "Settlement history cannot be deleted, restored or purged");
	if (!VENTURE_IS_INVOICE(record) && !VENTURE_IS_INVOICE_LINE(record))
		return TRUE;
	stored = venture_database_get_existing(database, VENTURE_IS_INVOICE(record) ? VENTURE_TYPE_INVOICE : VENTURE_TYPE_INVOICE_LINE,
		venture_entity_get_id(record), error);
	if (stored == NULL)
		return FALSE;
	if (VENTURE_IS_INVOICE_LINE(record))
		return check_line(venture_settlement_service_get(database), stored, NULL, error);
	{
		g_autoptr(JsonNode) diff = NULL;

		diff = venture_entity_diff(stored, record);
		if (json_object_get_size(json_node_get_object(diff)) != 0)
			return refuse(error, VENTURE_ERROR_VALIDATION, "Save invoice edits before requesting deletion");
	}
	g_object_get(stored, "status", &status, NULL);
	if (status != VENTURE_INVOICE_STATUS_DRAFT)
		return refuse(error, VENTURE_ERROR_VALIDATION, "Issued invoices are history; void them through VentureSettlementService");
	return TRUE;
}

gboolean
venture_receivables_save_hook(VentureDatabase *database, VentureEntity *record,
	const VentureActor *actor, gboolean *handled, gboolean *authorized, GError **error)
{
	g_autoptr(VentureAccountingOperation) operation = NULL;
	VentureSettlementService *self;
	g_autoptr(VentureEntity) previous = NULL;
	g_autoptr(VentureEntity) original = NULL;
	g_autoptr(VentureEntity) approval = NULL;
	gboolean ok;

	*handled = FALSE;
	*authorized = FALSE;
	if (!is_history(record) && !VENTURE_IS_INVOICE(record) && !VENTURE_IS_INVOICE_LINE(record) && !VENTURE_IS_SALE(record))
		return TRUE;
	self = venture_settlement_service_get(database);
	if (self->writing == record)
	{
		self->writing = NULL;
		*authorized = TRUE;
		return TRUE;
	}
	if (VENTURE_IS_SALE(record))
		return venture_receivables_check_sale(database, record, error);
	if (self->busy)
		return refuse(error, VENTURE_ERROR_CONFLICT, "A settlement is already in progress");
	if (venture_entity_is_persisted(record))
	{
		previous = venture_database_get(database, G_OBJECT_TYPE(record), venture_entity_get_id(record), error);
		if (previous == NULL)
			return FALSE;
		if (venture_entity_get_version(previous) != venture_entity_get_version(record))
			return refuse(error, VENTURE_ERROR_CONFLICT, "The record changed; read it again");
	}
	if (VENTURE_IS_INVOICE_LINE(record))
		return check_line(self, record, previous, error);
	if (VENTURE_IS_INVOICE(record))
	{
		gint status;
		gint old_status;
		g_autoptr(GDateTime) date = NULL;

		if (!check_invoice_edit(self, record, previous, error))
			return FALSE;
		g_object_get(record, "status", &status, NULL);
		old_status = VENTURE_INVOICE_STATUS_DRAFT;
		if (previous != NULL)
			g_object_get(previous, "status", &old_status, NULL);
		if (status == old_status)
			return TRUE;
		*handled = TRUE;
		operation = accounting_operation(self, "receivables.save_transition", record, NULL, NULL,
			venture_entity_get_organization_id(record), actor, error);
		if (operation == NULL) return FALSE;
		if (status == VENTURE_INVOICE_STATUS_SENT && old_status == VENTURE_INVOICE_STATUS_DRAFT)
			g_object_get(record, "issued-at", &date, NULL);
		if (date == NULL)
			date = venture_time_now();
		return venture_settlement_service_transition(self, VENTURE_INVOICE(record),
			venture_enum_to_nick(VENTURE_TYPE_INVOICE_STATUS, status), date, actor, error) &&
			venture_accounting_operation_finish(operation, error);
	}
	*handled = TRUE;
	if (VENTURE_IS_PAYMENT(record))
		return venture_settlement_service_apply_payment(self, VENTURE_PAYMENT(record), NULL, actor, error);
	operation = accounting_operation(self, "receivables.save", record, NULL, NULL,
		venture_entity_get_organization_id(record), actor, error);
	if (operation == NULL) return FALSE;
	if (!venture_accounting_approval_allow(database, "pay", record, NULL, actor, &approval, error))
		return FALSE;
	if (!begin_operation(self, "payment", error))
		return FALSE;
	original = snapshot(record);
	if (VENTURE_IS_PAYMENT_ALLOCATION(record))
		ok = perform_allocation(self, record, actor, error);
	else if (VENTURE_IS_CUSTOMER_CREDIT(record))
		ok = perform_credit(self, record, actor, error);
	else if (VENTURE_IS_REFUND(record))
		ok = perform_refund(self, record, actor, error);
	else
		ok = refuse(error, VENTURE_ERROR_VALIDATION, "Invoice events can only be written by VentureSettlementService");
	if (ok)
		ok = venture_accounting_approval_consume(database, approval, actor, error);
	ok = finish_operation(self, ok, error);
	if (ok) ok = venture_accounting_operation_finish(operation, error);
	if (!ok)
		venture_entity_copy_properties_from(record, original, FALSE);
	return ok;
}

static gboolean
write_off_impl(VentureSettlementService *self,
	gint64 invoice_id, GDateTime *date, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(VentureMoney) balance = NULL;
	g_autoptr(VentureCustomerCredit) credit = NULL;
	g_autoptr(VenturePaymentAllocation) allocation = NULL;
	gboolean ok;

	if (!begin_operation(self, "payment", error))
		return FALSE;
	invoice = venture_database_get(self->database, VENTURE_TYPE_INVOICE, invoice_id, error);
	ok = invoice != NULL;
	if (ok)
	{
		balance = venture_settlement_service_invoice_balance(self, invoice_id, NULL, error);
		ok = balance != NULL && check_amount(balance, error);
	}
	if (ok)
	{
		credit = venture_customer_credit_new();
		g_object_set(credit, "customer-id", get_id(invoice, "company-id"), "kind", "write_off",
			"date", date, "amount", balance, "remaining", balance,
			"reference", "Bad-debt write-off", NULL);
		venture_entity_set_organization_id(VENTURE_ENTITY(credit), venture_entity_get_organization_id(invoice));
		ok = perform_credit(self, VENTURE_ENTITY(credit), actor, error);
	}
	if (ok)
	{
		allocation = venture_payment_allocation_new();
		g_object_set(allocation, "credit-id", venture_entity_get_id(VENTURE_ENTITY(credit)),
			"invoice-id", invoice_id, "amount", balance, "date", date, NULL);
		venture_entity_set_organization_id(VENTURE_ENTITY(allocation), venture_entity_get_organization_id(invoice));
		ok = perform_allocation(self, VENTURE_ENTITY(allocation), actor, error);
	}
	return finish_operation(self, ok, error);
}

/* The command owns approval before constructing any payment or credit. */
gboolean
venture_settlement_service_write_off(VentureSettlementService *self,
	gint64 invoice_id, GDateTime *date, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureEntity) subject = NULL;
	g_autoptr(VentureAccountingOperation) operation = NULL;
	subject = venture_database_get(self->database, VENTURE_TYPE_INVOICE, invoice_id, error);
	if (subject == NULL) return FALSE;
	operation = accounting_operation(self, "receivables.write_off", subject, NULL, operation_date(date, NULL),
		venture_entity_get_organization_id(subject), actor, error);
	if (operation == NULL) return FALSE;
	return write_off_impl(self, invoice_id, date, actor, error) &&
		venture_accounting_operation_finish(operation, error);
}

static gboolean
settle_invoice_impl(VentureSettlementService *self,
	gint64 invoice_id, GDateTime *date, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(VentureMoney) balance = NULL;
	g_autoptr(VenturePayment) payment = NULL;

	invoice = venture_database_get_existing(self->database, VENTURE_TYPE_INVOICE, invoice_id, error);
	if (invoice == NULL)
		return FALSE;
	balance = venture_settlement_service_invoice_balance(self, invoice_id, NULL, error);
	if (balance == NULL || !check_amount(balance, error))
		return FALSE;
	payment = venture_payment_new();
	g_object_set(payment, "customer-id", get_id(invoice, "company-id"), "invoice-id", invoice_id,
		"date", date, "method", "manual", "amount", balance, NULL);
	venture_entity_set_organization_id(VENTURE_ENTITY(payment), venture_entity_get_organization_id(invoice));
	return venture_settlement_service_apply_payment(self, payment, NULL, actor, error);
}

/* The command owns approval before constructing any payment or credit. */
gboolean
venture_settlement_service_settle_invoice(VentureSettlementService *self,
	gint64 invoice_id, GDateTime *date, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureEntity) subject = NULL;
	g_autoptr(VentureAccountingOperation) operation = NULL;
	subject = venture_database_get_existing(self->database, VENTURE_TYPE_INVOICE, invoice_id, error);
	if (subject == NULL) return FALSE;
	operation = accounting_operation(self, "receivables.settle_invoice", subject, NULL, operation_date(date, NULL),
		venture_entity_get_organization_id(subject), actor, error);
	if (operation == NULL) return FALSE;
	return settle_invoice_impl(self, invoice_id, date, actor, error) &&
		venture_accounting_operation_finish(operation, error);
}

/* The kinds of record that move a customer's balance, in counting order. */
#define BALANCE_KINDS 4

static void
balance_types(GType types[BALANCE_KINDS])
{
	types[0] = VENTURE_TYPE_INVOICE_EVENT;
	types[1] = VENTURE_TYPE_PAYMENT;
	types[2] = VENTURE_TYPE_CUSTOMER_CREDIT;
	types[3] = VENTURE_TYPE_REFUND;
}

/* One customer's balance in @currency from its rows: @records[t] holds
 * the rows of the t-th kind of balance_types(). */
static VentureMoney *
balance_of(gint64 organization_id, GPtrArray *const records[BALANCE_KINDS], const gchar *currency, GError **error)
{
	g_autoptr(VentureMoney) total = NULL;
	guint t;

	total = venture_money_new_zero(currency);
	for (t = 0; t < BALANCE_KINDS; t++)
	{
		guint i;

		for (i = 0; i < records[t]->len; i++)
		{
			VentureEntity *record;
			g_autoptr(VentureMoney) amount = NULL;
			g_autofree gchar *kind = NULL;
			gboolean subtract;

			record = g_ptr_array_index(records[t], i);
			if (venture_entity_get_organization_id(record) != organization_id)
				continue;
			if (t == 2 && get_id(record, "payment-id") != 0)
				continue;
			subtract = t == 1 || t == 2;
			if (t == 0)
			{
				g_object_get(record, "kind", &kind, NULL);
				if (!venture_invoice_event_kind_moves_balance(kind))
					continue;
				subtract = g_strcmp0(kind, "void") == 0;
			}
			g_object_get(record, "amount", &amount, NULL);
			if (amount == NULL)
			{
				refuse(error, VENTURE_ERROR_VALIDATION, "An event has no monetary amount");
				return NULL;
			}
			if (g_strcmp0(venture_money_get_currency(amount), venture_money_get_currency(total)) != 0)
				continue;
			if (!accumulate(&total, amount, subtract, error))
				return NULL;
		}
	}
	return g_steal_pointer(&total);
}

VentureMoney *
venture_settlement_service_customer_balance(VentureSettlementService *self,
	gint64 organization_id, gint64 customer_id, GDateTime *as_of,
	const gchar *currency, GError **error)
{
	GType types[BALANCE_KINDS];
	GPtrArray *records[BALANCE_KINDS] = { NULL };
	VentureMoney *total = NULL;
	guint t;

	balance_types(types);
	for (t = 0; t < BALANCE_KINDS; t++)
		if ((records[t] = find_rows(self, types[t], "customer-id", customer_id, as_of, error)) == NULL)
			break;
	if (t == BALANCE_KINDS)
		total = balance_of(organization_id, records, currency, error);
	for (t = 0; t < BALANCE_KINDS; t++)
		if (records[t] != NULL)
			g_ptr_array_unref(records[t]);
	return total;
}

GHashTable *
venture_settlement_service_customer_balances(VentureSettlementService *self,
	gint64 organization_id, GHashTable *currencies, GError **error)
{
	GType types[BALANCE_KINDS];
	GHashTable *groups[BALANCE_KINDS] = { NULL };
	g_autoptr(GPtrArray) ids = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GPtrArray) none = g_ptr_array_new();
	g_autoptr(GHashTable) balances = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free,
		(GDestroyNotify)venture_money_free);
	GHashTableIter iter;
	gpointer key, value;
	gboolean ok = TRUE;
	guint t, i;

	g_return_val_if_fail(VENTURE_IS_SETTLEMENT_SERVICE(self), NULL);
	g_return_val_if_fail(currencies != NULL, NULL);
	if (g_hash_table_size(currencies) == 0)
		return g_steal_pointer(&balances);
	balance_types(types);
	g_hash_table_iter_init(&iter, currencies);
	while (g_hash_table_iter_next(&iter, &key, NULL))
		g_ptr_array_add(ids, g_strdup_printf("%" G_GINT64_FORMAT, *(gint64 *)key));
	/* One statement per kind for every customer, grouped by customer. */
	for (t = 0; ok && t < BALANCE_KINDS; t++)
	{
		g_autoptr(GPtrArray) rows = find_rows_among(self, types[t], "customer-id", 0, ids, NULL, error);

		groups[t] = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, (GDestroyNotify)g_ptr_array_unref);
		ok = rows != NULL;
		for (i = 0; ok && i < rows->len; i++)
		{
			VentureEntity *record = g_ptr_array_index(rows, i);
			gint64 customer = get_id(record, "customer-id");
			GPtrArray *group = g_hash_table_lookup(groups[t], &customer);

			if (group == NULL)
			{
				group = g_ptr_array_new_with_free_func(g_object_unref);
				g_hash_table_insert(groups[t], g_memdup2(&customer, sizeof customer), group);
			}
			g_ptr_array_add(group, g_object_ref(record));
		}
	}
	g_hash_table_iter_init(&iter, currencies);
	while (ok && g_hash_table_iter_next(&iter, &key, &value))
	{
		GPtrArray *records[BALANCE_KINDS];
		VentureMoney *total;

		for (t = 0; t < BALANCE_KINDS; t++)
		{
			records[t] = g_hash_table_lookup(groups[t], key);
			if (records[t] == NULL)
				records[t] = none;
		}
		total = balance_of(organization_id, records, value, error);
		ok = total != NULL;
		if (ok)
			g_hash_table_insert(balances, g_memdup2(key, sizeof(gint64)), total);
	}
	for (t = 0; t < BALANCE_KINDS; t++)
		if (groups[t] != NULL)
			g_hash_table_unref(groups[t]);
	return ok ? g_steal_pointer(&balances) : NULL;
}

static gboolean
perform_issue_opening(VentureSettlementService *self, VentureEntity *invoice, GPtrArray *lines,
	const OpeningPosting *opening, const VentureActor *actor, GError **error)
{
	g_autoptr(GDateTime) date = NULL;
	gint status;
	guint i;
	if (venture_entity_is_persisted(invoice))
		return refuse(error, VENTURE_ERROR_VALIDATION, "An opening invoice is written by the service from an unsaved draft");
	g_object_get(invoice, "issued-at", &date, "status", &status, NULL);
	if (date == NULL || status != VENTURE_INVOICE_STATUS_DRAFT || lines == NULL || lines->len == 0)
		return refuse(error, VENTURE_ERROR_VALIDATION, "An opening invoice needs a draft, its issue date and at least one line");
	/* The draft is written under this service's permit so the fiscal guard
	 * judges the cutover instant, not a source-system date that may lie in a
	 * period this organization has already closed. */
	if (!write_record(self, invoice, actor, error))
		return FALSE;
	for (i = 0; i < lines->len; i++)
	{
		VentureEntity *line = g_ptr_array_index(lines, i);
		if (!VENTURE_IS_INVOICE_LINE(line) || venture_entity_is_persisted(line))
			return refuse(error, VENTURE_ERROR_VALIDATION, "Opening invoice lines must be unsaved invoice lines");
		g_object_set(line, "invoice-id", venture_entity_get_id(invoice), NULL);
		venture_entity_set_organization_id(line, venture_entity_get_organization_id(invoice));
		if (!write_record(self, line, actor, error))
			return FALSE;
	}
	return perform_transition(self, invoice, "sent", date, opening, actor, error);
}

/**
 * venture_settlement_service_issue_opening:
 * @self: the service
 * @invoice: an unsaved draft carrying its source number, customer, issue and due dates
 * @lines: (element-type VentureInvoiceLine): unsaved lines with frozen income and tax
 * @opening_at: the cutover instant; the issue date must precede it
 * @clearing_account_id: the opening balance clearing account
 * @actor: (nullable): the audit actor
 * @error: (out) (optional): the error
 *
 * Issues a migrated invoice. Its event keeps the source issue and due dates,
 * but its only journal debits receivables and credits @clearing_account_id at
 * @opening_at, and the invoice is stamped with opening-at so tax filing and
 * cash-report sales never count it again.
 * Returns: TRUE when the draft, lines, event and journal committed together
 */
gboolean
venture_settlement_service_issue_opening(VentureSettlementService *self, VentureInvoice *invoice,
	GPtrArray *lines, GDateTime *opening_at, gint64 clearing_account_id,
	const VentureActor *actor, GError **error)
{
	g_autoptr(VentureAccountingOperation) operation = NULL;
	g_autoptr(VentureEntity) original = NULL;
	OpeningPosting opening;
	gboolean ok;

	g_return_val_if_fail(VENTURE_IS_SETTLEMENT_SERVICE(self), FALSE);
	if (opening_at == NULL || clearing_account_id <= 0)
		return refuse(error, VENTURE_ERROR_VALIDATION, "An opening invoice needs its cutover instant and clearing account");
	operation = accounting_operation(self, "receivables.issue_opening", VENTURE_ENTITY(invoice), lines,
		operation_date(opening_at, "sent"), venture_entity_get_organization_id(VENTURE_ENTITY(invoice)), actor, error);
	if (operation == NULL)
		return FALSE;
	if (!begin_operation(self, "invoice", error))
		return FALSE;
	opening.opening_at = opening_at;
	opening.clearing_account = clearing_account_id;
	opening.number_suffix = NULL;
	original = snapshot(VENTURE_ENTITY(invoice));
	ok = perform_issue_opening(self, VENTURE_ENTITY(invoice), lines, &opening, actor, error);
	ok = finish_operation(self, ok, error);
	if (ok)
		ok = venture_accounting_operation_finish(operation, error);
	if (!ok)
		venture_entity_copy_properties_from(VENTURE_ENTITY(invoice), original, FALSE);
	return ok;
}

/**
 * venture_settlement_service_void_opening:
 * @self: the service
 * @invoice: a migrated invoice
 * @date: the void date; on or after the cutover and every later event
 * @number_suffix: (nullable): appended to the number so the source number can be issued again
 * @actor: (nullable): the audit actor
 * @error: (out) (optional): the error
 *
 * Voids a migrated invoice when its cutover is rolled back, reversing its
 * opening journal. Cash receipts must already be refunded; allocations from
 * opening credit notes whose postings were reversed by the same rollback no
 * longer hold a balance and do not block the void.
 * Returns: TRUE on success
 */
gboolean
venture_settlement_service_void_opening(VentureSettlementService *self, VentureInvoice *invoice,
	GDateTime *date, const gchar *number_suffix, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureAccountingOperation) operation = NULL;
	g_autoptr(VentureEntity) original = NULL;
	OpeningPosting opening;
	gboolean ok;

	g_return_val_if_fail(VENTURE_IS_SETTLEMENT_SERVICE(self), FALSE);
	if (!opening_invoice(VENTURE_ENTITY(invoice)))
		return refuse(error, VENTURE_ERROR_VALIDATION, "Only a migrated opening invoice has an opening void");
	operation = accounting_operation(self, "receivables.void_opening", VENTURE_ENTITY(invoice), NULL,
		operation_date(date, number_suffix), venture_entity_get_organization_id(VENTURE_ENTITY(invoice)), actor, error);
	if (operation == NULL)
		return FALSE;
	if (!begin_operation(self, "invoice", error))
		return FALSE;
	g_object_get(invoice, "opening-at", &opening.opening_at, NULL);
	opening.clearing_account = 0;
	opening.number_suffix = number_suffix;
	original = snapshot(VENTURE_ENTITY(invoice));
	ok = perform_transition(self, VENTURE_ENTITY(invoice), "void", date, &opening, actor, error);
	g_clear_pointer(&opening.opening_at, g_date_time_unref);
	ok = finish_operation(self, ok, error);
	if (ok)
		ok = venture_accounting_operation_finish(operation, error);
	if (!ok)
		venture_entity_copy_properties_from(VENTURE_ENTITY(invoice), original, FALSE);
	return ok;
}

static gboolean
perform_credit_opening(VentureSettlementService *self, VentureEntity *credit, GDateTime *opening_at,
	gint64 clearing, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureMoney) amount = NULL;
	g_autoptr(VentureMoney) tax = NULL;
	g_autoptr(GDateTime) date = NULL;
	g_autofree gchar *kind = NULL;

	if (venture_entity_is_persisted(credit))
		return refuse(error, VENTURE_ERROR_VALIDATION, "Credits and their derived remaining balances are immutable");
	g_object_get(credit, "amount", &amount, "date", &date, "kind", &kind, "tax-amount", &tax, NULL);
	if (g_strcmp0(kind, "credit_note") != 0 || get_id(credit, "payment-id") != 0)
		return refuse(error, VENTURE_ERROR_VALIDATION, "An opening credit is a credit note");
	/* A credit note's tax was reported by the source system; an opening
	 * credit carrying tax would reduce this system's liability a second time. */
	if (tax != NULL && !venture_money_is_zero(tax))
		return refuse(error, VENTURE_ERROR_VALIDATION, "An opening credit note carries no tax of its own");
	if (!check_amount(amount, error) || !check_date(self, date, NULL, error) || !check_customer(self, credit, error))
		return FALSE;
	if (g_date_time_compare(date, opening_at) >= 0)
		return refuse(error, VENTURE_ERROR_VALIDATION, "An opening credit must be dated before its cutover instant");
	g_object_set(credit, "remaining", amount, "opening-at", opening_at, NULL);
	return write_record(self, credit, actor, error) &&
		post_opening(self, credit, opening_at, amount, clearing, FALSE, actor, error);
}

/**
 * venture_settlement_service_credit_opening:
 * @self: the service
 * @credit: an unsaved credit_note for a customer, dated in the source system
 * @opening_at: the cutover instant; the credit date must precede it
 * @clearing_account_id: the opening balance clearing account
 * @actor: (nullable): the audit actor
 * @error: (out) (optional): the error
 *
 * Records an unapplied migrated credit note. Its journal debits the clearing
 * account, not income, at @opening_at, so the source system's credited
 * revenue is not reduced a second time.
 * Returns: TRUE on success
 */
gboolean
venture_settlement_service_credit_opening(VentureSettlementService *self, VentureCustomerCredit *credit,
	GDateTime *opening_at, gint64 clearing_account_id, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureAccountingOperation) operation = NULL;
	g_autoptr(VentureEntity) original = NULL;
	gboolean ok;

	g_return_val_if_fail(VENTURE_IS_SETTLEMENT_SERVICE(self), FALSE);
	if (opening_at == NULL || clearing_account_id <= 0)
		return refuse(error, VENTURE_ERROR_VALIDATION, "An opening credit needs its cutover instant and clearing account");
	operation = accounting_operation(self, "receivables.credit_opening", VENTURE_ENTITY(credit), NULL,
		operation_date(opening_at, NULL), venture_entity_get_organization_id(VENTURE_ENTITY(credit)), actor, error);
	if (operation == NULL)
		return FALSE;
	if (!begin_operation(self, "payment", error))
		return FALSE;
	original = snapshot(VENTURE_ENTITY(credit));
	ok = perform_credit_opening(self, VENTURE_ENTITY(credit), opening_at, clearing_account_id, actor, error);
	ok = finish_operation(self, ok, error);
	if (ok)
		ok = venture_accounting_operation_finish(operation, error);
	if (!ok)
		venture_entity_copy_properties_from(VENTURE_ENTITY(credit), original, FALSE);
	return ok;
}

gboolean
venture_settlement_service_refresh_credit(VentureSettlementService *self, gint64 credit_id,
	const VentureActor *actor, GError **error)
{
	g_autoptr(VentureAccountingOperation) operation = NULL;
	g_autoptr(VentureEntity) credit = NULL;
	gboolean ok;

	g_return_val_if_fail(VENTURE_IS_SETTLEMENT_SERVICE(self), FALSE);
	credit = venture_database_get(self->database, VENTURE_TYPE_CUSTOMER_CREDIT, credit_id, error);
	if (credit == NULL)
		return FALSE;
	operation = accounting_operation(self, "receivables.refresh_credit", credit, NULL, NULL,
		venture_entity_get_organization_id(credit), actor, error);
	if (operation == NULL)
		return FALSE;
	if (!begin_operation(self, "payment", error))
		return FALSE;
	ok = update_credit(self, credit, actor, error);
	ok = finish_operation(self, ok, error);
	if (ok)
		ok = venture_accounting_operation_finish(operation, error);
	return ok;
}

static gboolean
correct_tax_allocation_impl(VentureSettlementService *self,
	gint64 organization_id, GDateTime *date, const VentureActor *actor, GError **error)
{
	g_autoptr(GPtrArray) events = NULL;
	guint i;
	if (!begin_operation(self, "invoice", error))
		return FALSE;
	events = find_rows(self, VENTURE_TYPE_INVOICE_EVENT, NULL, 0, NULL, error);
	if (events == NULL)
		return finish_operation(self, FALSE, error);
	for (i = 0; i < events->len; i++)
	{
		VentureEntity *event = g_ptr_array_index(events, i);
		g_autoptr(VentureEntity) invoice = NULL;
		g_autoptr(VentureMoney) tax = NULL;
		g_autoptr(VentureMoney) net = NULL;
		g_autoptr(VentureMoney) total = NULL;
		g_autoptr(VentureMoney) discount = NULL;
		g_autoptr(VentureMoney) shipping = NULL;
		g_autofree gchar *kind = NULL;
		g_autofree gchar *transaction = NULL;
		g_autoptr(GPtrArray) entries = NULL;
		g_autoptr(GDateTime) issued_at = NULL;
		gint64 income = 0, tax_account = 0;
		if (venture_entity_get_organization_id(event) != organization_id)
			continue;
		g_object_get(event, "kind", &kind, "tax-amount", &tax, "date", &issued_at, NULL);
		if (g_strcmp0(kind, "issue") != 0)
			continue;
		if (tax != NULL && !venture_money_is_zero(tax))
			continue;
		invoice = venture_database_get(self->database, VENTURE_TYPE_INVOICE, get_id(event, "invoice-id"), error);
		if (invoice == NULL)
			return finish_operation(self, FALSE, error);
		{
			gint status = 0;
			gboolean exempt = FALSE;
			g_object_get(invoice, "status", &status, "tax-exempt", &exempt, NULL);
			if (status == VENTURE_INVOICE_STATUS_VOID || exempt)
				continue;
		}
		/* Rates are re-derived as of the original issue, not the correction. */
		if (!invoice_parts(self, invoice, issued_at != NULL ? issued_at : date, NULL,
				&total, &net, &tax, &discount, &shipping, actor, error))
			return finish_operation(self, FALSE, error);
		if (tax == NULL || venture_money_is_zero(tax))
			continue;
		g_object_set(event, "net-amount", net, "tax-amount", tax, "discount-amount", discount,
			"shipping-amount", shipping, NULL);
		if (!write_record(self, event, actor, error))
			return finish_operation(self, FALSE, error);
		if (!resolve_code(self, "4000", organization_id, &income, error) ||
			!resolve_code(self, "2100", organization_id, &tax_account, error))
			return finish_operation(self, FALSE, error);
		transaction = g_strdup_printf("receivables:tax-correction:%s", venture_entity_get_uuid(event));
		entries = g_ptr_array_new_with_free_func(g_object_unref);
		add_leg(entries, event, date, transaction, income, VENTURE_LEDGER_SIDE_DEBIT, tax);
		add_leg(entries, event, date, transaction, tax_account, VENTURE_LEDGER_SIDE_CREDIT, tax);
		if (!venture_receivables_post_batch(self, entries, NULL, actor, error))
		{
			if (error != NULL && *error != NULL && (*error)->code == VENTURE_ERROR_ALREADY_EXISTS)
				g_clear_error(error);
			else
				return finish_operation(self, FALSE, error);
		}
	}
	return finish_operation(self, TRUE, error);
}

gboolean
venture_settlement_service_correct_tax_allocation(VentureSettlementService *self,
	gint64 organization_id, GDateTime *date, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureAccountingOperation) operation = accounting_operation(self,
		"receivables.correct_tax_allocation", NULL, NULL, operation_date(date, NULL), organization_id, actor, error);
	if (operation == NULL) return FALSE;
	return correct_tax_allocation_impl(self, organization_id, date, actor, error) &&
		venture_accounting_operation_finish(operation, error);
}

gboolean venture_settlement_service_record_mail(VentureSettlementService *self, VentureInvoice *invoice, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureInvoiceEvent) event = venture_invoice_event_new();
	g_autoptr(GDateTime) now = venture_time_now();
	g_autofree gchar *state = invoice_state(VENTURE_ENTITY(invoice));
	gboolean ok;
	if (!begin_operation(self, "invoice", error)) return FALSE;
	g_object_set(event, "organization-id", venture_entity_get_organization_id(VENTURE_ENTITY(invoice)),
		"invoice-id", venture_entity_get_id(VENTURE_ENTITY(invoice)),
		"customer-id", get_id(VENTURE_ENTITY(invoice), "company-id"), "date", now,
		"kind", "mail_queued", "state", state, NULL);
	ok = check_customer(self, VENTURE_ENTITY(event), error) && write_record(self, VENTURE_ENTITY(event), actor, error);
	return finish_operation(self, ok, error);
}

gboolean
venture_invoice_event_kind_moves_balance(const gchar *kind)
{
	return g_strcmp0(kind, "issue") == 0 || g_strcmp0(kind, "void") == 0 ||
		g_strcmp0(kind, VENTURE_INVOICE_EVENT_LATE_FEE) == 0;
}

static VentureEntity *
add_late_fee_impl(VentureSettlementService *self, gint64 invoice_id, const VentureMoney *amount,
	GDateTime *date, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(VentureEntity) issued = NULL;
	g_autoptr(VentureEntity) event = NULL;
	g_autoptr(VentureMoney) issued_amount = NULL;
	g_autoptr(VentureMoney) issued_book = NULL;
	g_autoptr(GDateTime) issue_date = NULL;
	g_autofree gchar *state = NULL;
	gboolean ok;
	gint status = 0;

	if (!begin_operation(self, "payment", error))
		return NULL;
	invoice = venture_database_get(self->database, VENTURE_TYPE_INVOICE, invoice_id, error);
	ok = invoice != NULL;
	if (ok)
	{
		g_object_get(invoice, "status", &status, NULL);
		if (status != VENTURE_INVOICE_STATUS_SENT && status != VENTURE_INVOICE_STATUS_PARTIALLY_PAID)
			ok = refuse(error, VENTURE_ERROR_VALIDATION, "A late fee needs an issued invoice with an open balance");
	}
	if (ok && opening_invoice(invoice))
		ok = refuse(error, VENTURE_ERROR_VALIDATION, "A migrated opening invoice takes no late fee here");
	if (ok)
	{
		issued = issue_event(self, invoice_id, NULL, error);
		ok = issued != NULL || refuse(error, VENTURE_ERROR_VALIDATION, "The invoice has no issue event");
	}
	if (ok)
	{
		g_object_get(issued, "amount", &issued_amount, "book-amount", &issued_book, "date", &issue_date, NULL);
		/* Cross-currency is refused, never converted. */
		if (amount == NULL || issued_amount == NULL ||
			g_strcmp0(venture_money_get_currency(amount), venture_money_get_currency(issued_amount)) != 0)
			ok = refuse(error, VENTURE_ERROR_VALIDATION, "A late fee must be in the invoice's currency");
		else if (issued_book != NULL && g_strcmp0(venture_money_get_currency(issued_amount), venture_money_get_currency(issued_book)) != 0)
			ok = refuse(error, VENTURE_ERROR_VALIDATION, "A book-valued foreign invoice takes no late fee");
	}
	ok = ok && check_amount(amount, error) && check_date(self, date, issue_date, error);
	if (ok)
	{
		state = invoice_state(invoice);
		event = g_object_new(VENTURE_TYPE_INVOICE_EVENT, NULL);
		venture_entity_set_organization_id(event, venture_entity_get_organization_id(invoice));
		g_object_set(event, "invoice-id", invoice_id, "customer-id", get_id(invoice, "company-id"),
			"state", state, "kind", VENTURE_INVOICE_EVENT_LATE_FEE, "date", date, "amount", amount,
			"venture-id", get_id(invoice, "venture-id"), NULL);
		ok = write_record(self, event, actor, error) &&
			post(self, event, date, amount, "1100", "4000", actor, error) &&
			derive_invoice(self, invoice, date, actor, error);
	}
	if (!finish_operation(self, ok, error))
		return NULL;
	return g_steal_pointer(&event);
}

VentureEntity *
venture_settlement_service_add_late_fee(VentureSettlementService *self, gint64 invoice_id,
	const VentureMoney *amount, GDateTime *date, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureEntity) subject = NULL;
	g_autoptr(VentureAccountingOperation) operation = NULL;
	g_autoptr(VentureEntity) event = NULL;
	g_autofree gchar *text = NULL;

	g_return_val_if_fail(VENTURE_IS_SETTLEMENT_SERVICE(self), NULL);
	subject = venture_database_get(self->database, VENTURE_TYPE_INVOICE, invoice_id, error);
	if (subject == NULL)
		return NULL;
	text = amount != NULL ? venture_money_to_string(amount) : g_strdup("");
	operation = accounting_operation(self, "receivables.late_fee", subject, NULL, operation_date(date, text),
		venture_entity_get_organization_id(subject), actor, error);
	if (operation == NULL)
		return NULL;
	event = add_late_fee_impl(self, invoice_id, amount, date, actor, error);
	if (event == NULL || !venture_accounting_operation_finish(operation, error))
		return NULL;
	return g_steal_pointer(&event);
}

static VentureEntity *
waive_late_fee_impl(VentureSettlementService *self, VentureEntity *event, GDateTime *date,
	const gchar *reason, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(VentureEntity) existing = NULL;
	g_autoptr(VentureCustomerCredit) credit = NULL;
	g_autoptr(VentureMoney) amount = NULL;
	g_autoptr(VentureMoney) balance = NULL;
	g_autofree gchar *reference = NULL;
	g_autofree gchar *base = NULL;
	gint64 invoice_id = get_id(event, "invoice-id");
	gboolean ok;

	if (!begin_operation(self, "payment", error))
		return NULL;
	invoice = venture_database_get(self->database, VENTURE_TYPE_INVOICE, invoice_id, error);
	ok = invoice != NULL;
	if (ok)
		existing = find_waiver(self, get_id(event, "customer-id"), venture_entity_get_id(event), error);
	if (ok && existing != NULL)
		ok = refuse(error, VENTURE_ERROR_CONFLICT, "This late fee was already waived");
	if (ok)
	{
		g_object_get(event, "amount", &amount, NULL);
		base = waiver_reference(venture_entity_get_id(event));
		reference = reason != NULL && *reason != '\0' ? g_strdup_printf("%s: %s", base, reason) : g_strdup(base);
		credit = venture_customer_credit_new();
		g_object_set(credit, "customer-id", get_id(event, "customer-id"), "kind", VENTURE_CREDIT_KIND_LATE_FEE_WAIVER,
			"date", date, "amount", amount, "remaining", amount, "reference", reference, NULL);
		venture_entity_set_organization_id(VENTURE_ENTITY(credit), venture_entity_get_organization_id(event));
		ok = check_amount(amount, error) && check_date(self, date, NULL, error) &&
			write_record(self, VENTURE_ENTITY(credit), actor, error) &&
			post(self, VENTURE_ENTITY(credit), date, amount, "4000", "1100", actor, error);
	}
	if (ok)
	{
		balance = venture_settlement_service_invoice_balance(self, invoice_id, NULL, error);
		ok = balance != NULL;
	}
	/* Applied to the invoice up to what it still owes; a fee the customer
	 * already paid leaves the rest as their credit, refundable like any. */
	if (ok && venture_money_get_amount(balance) > 0)
	{
		g_autoptr(VenturePaymentAllocation) allocation = venture_payment_allocation_new();
		const VentureMoney *applied = venture_money_compare(balance, amount) < 0 ? balance : amount;

		g_object_set(allocation, "credit-id", venture_entity_get_id(VENTURE_ENTITY(credit)),
			"invoice-id", invoice_id, "amount", applied, "date", date, NULL);
		venture_entity_set_organization_id(VENTURE_ENTITY(allocation), venture_entity_get_organization_id(invoice));
		ok = perform_allocation(self, VENTURE_ENTITY(allocation), actor, error);
	}
	else if (ok)
		ok = derive_invoice(self, invoice, date, actor, error);
	if (!finish_operation(self, ok, error))
		return NULL;
	return VENTURE_ENTITY(g_steal_pointer(&credit));
}

VentureEntity *
venture_settlement_service_waive_late_fee(VentureSettlementService *self, gint64 event_id,
	GDateTime *date, const gchar *reason, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureEntity) event = NULL;
	g_autoptr(VentureEntity) subject = NULL;
	g_autoptr(VentureAccountingOperation) operation = NULL;
	g_autoptr(VentureEntity) credit = NULL;
	g_autofree gchar *kind = NULL;

	g_return_val_if_fail(VENTURE_IS_SETTLEMENT_SERVICE(self), NULL);
	event = venture_database_get(self->database, VENTURE_TYPE_INVOICE_EVENT, event_id, error);
	if (event == NULL)
		return NULL;
	g_object_get(event, "kind", &kind, NULL);
	if (g_strcmp0(kind, VENTURE_INVOICE_EVENT_LATE_FEE) != 0)
	{
		refuse(error, VENTURE_ERROR_VALIDATION, "Only a late fee adjustment can be waived");
		return NULL;
	}
	subject = venture_database_get(self->database, VENTURE_TYPE_INVOICE, get_id(event, "invoice-id"), error);
	if (subject == NULL)
		return NULL;
	operation = accounting_operation(self, "receivables.waive_late_fee", subject, NULL, operation_date(date, reason),
		venture_entity_get_organization_id(subject), actor, error);
	if (operation == NULL)
		return NULL;
	credit = waive_late_fee_impl(self, event, date, reason, actor, error);
	if (credit == NULL || !venture_accounting_operation_finish(operation, error))
		return NULL;
	return g_steal_pointer(&credit);
}

gboolean
venture_settlement_service_free_number(VentureSettlementService *self, VentureInvoice *invoice,
	const gchar *suffix, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureEntity) stored = NULL;
	g_autofree gchar *number = NULL;
	g_autofree gchar *renamed = NULL;
	gint status = 0;
	gboolean ok;

	g_return_val_if_fail(VENTURE_IS_SETTLEMENT_SERVICE(self), FALSE);
	if (suffix == NULL || *suffix == '\0')
		return refuse(error, VENTURE_ERROR_VALIDATION, "Freeing an invoice number needs a suffix");
	stored = venture_database_get(self->database, VENTURE_TYPE_INVOICE, venture_entity_get_id(VENTURE_ENTITY(invoice)), error);
	if (stored == NULL)
		return FALSE;
	g_object_get(stored, "status", &status, "number", &number, NULL);
	/* Only a void keeps no claim on its number: an open or paid invoice is
	 * still the document a customer holds. */
	if (status != VENTURE_INVOICE_STATUS_VOID)
		return refuse(error, VENTURE_ERROR_VALIDATION, "Only a void invoice can give up its number");
	if (number != NULL && g_str_has_suffix(number, suffix))
		return TRUE;
	if (!begin_operation(self, "invoice", error))
		return FALSE;
	renamed = g_strconcat(number != NULL ? number : "", suffix, NULL);
	g_object_set(stored, "number", renamed, NULL);
	ok = finish_operation(self, write_record(self, stored, actor, error), error);
	if (ok)
		venture_entity_copy_properties_from(VENTURE_ENTITY(invoice), stored, FALSE);
	return ok;
}
