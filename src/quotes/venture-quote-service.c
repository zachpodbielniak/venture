/* Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later */
#include "venture.h"
#include "db/venture-database-context-private.h"
#include "venture-quote-mail.h"
#include <sys/random.h>
#include <errno.h>
#include <string.h>

struct _VentureQuoteService {
	GObject parent_instance;
	VentureDatabase *database;
	VentureEntity *writing;
	VentureEntity *removing;
	gboolean busy;
	gchar *base_url;
	GWeakRef context;
	VentureEntity *approved_request;
};
G_DEFINE_FINAL_TYPE(VentureQuoteService, venture_quote_service, G_TYPE_OBJECT)

static GError *discount_gate(VentureQuoteService *self, VentureEntity *q, const gchar *verb, gpointer data);

static gboolean
refuse(GError **error, VentureError code, const gchar *message)
{
	g_set_error(error, VENTURE_ERROR, code, "VentureQuoteService: %s", message);
	return FALSE;
}

static void
get_property(GObject *object, guint id, GValue *value, GParamSpec *spec)
{
	VentureQuoteService *self = VENTURE_QUOTE_SERVICE(object);
	if (id == 1) g_value_set_object(value, self->database);
	else if (id == 2) g_value_set_string(value, self->base_url);
	else G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, spec);
}

static void
set_property(GObject *object, guint id, const GValue *value, GParamSpec *spec)
{
	VentureQuoteService *self = VENTURE_QUOTE_SERVICE(object);
	if (id == 1)
	{
		self->database = g_value_get_object(value);
		if (self->database != NULL)
			g_object_add_weak_pointer(G_OBJECT(self->database), (gpointer *)&self->database);
	}
	else if (id == 2) {
		g_free(self->base_url);
		self->base_url = g_value_dup_string(value);
	}
	else G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, spec);
}

static void
finalize(GObject *object)
{
	VentureQuoteService *self = VENTURE_QUOTE_SERVICE(object);
	g_free(self->base_url);
	g_weak_ref_clear(&self->context);
	if (self->database != NULL)
		g_object_remove_weak_pointer(G_OBJECT(self->database), (gpointer *)&self->database);
	G_OBJECT_CLASS(venture_quote_service_parent_class)->finalize(object);
}

static gboolean
first_error(GSignalInvocationHint *hint, GValue *accumulator, const GValue *value, gpointer data)
{
	(void)hint;
	(void)data;
	if (g_value_get_boxed(value) == NULL) return TRUE;
	g_value_copy(value, accumulator);
	return FALSE;
}

static void
venture_quote_service_class_init(VentureQuoteServiceClass *klass)
{
	GObjectClass *object = G_OBJECT_CLASS(klass);
	object->get_property = get_property;
	object->set_property = set_property;
	object->finalize = finalize;
	/**
	 * VentureQuoteService::before-action:
	 * @self: the service
	 * @quote: detached snapshot of the current quote
	 * @action: the requested business action
	 *
	 * Emitted inside the transaction after concurrency validation, before
	 * evidence or financial writes. The first error vetoes the action.
	 * Returns: (transfer full) (nullable): an error to veto, or NULL
	 */
	g_signal_new("before-action", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
		0, first_error, NULL, NULL, G_TYPE_ERROR, 2, VENTURE_TYPE_ENTITY, G_TYPE_STRING);
	g_object_class_install_property(object, 1,
		g_param_spec_object("database", "Database", "Owning database", VENTURE_TYPE_DATABASE,
		G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS));
	g_object_class_install_property(object, 2,
		g_param_spec_string("base-url", "Base URL", "Public address for quote acceptance", "",
			G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
}

static void
venture_quote_service_init(VentureQuoteService *self)
{
	g_weak_ref_init(&self->context, NULL);
	g_signal_connect(self, "before-action", G_CALLBACK(discount_gate), NULL);
}

static gint64
integer(VentureEntity *r, const gchar *field)
{
	gint64 value;
	g_object_get(r, field, &value, NULL);
	return value;
}

static gint
state(VentureEntity *r)
{
	gint value;
	g_object_get(r, "status", &value, NULL);
	return value;
}

static GPtrArray *
find(VentureQuoteService *self, GType type, gint64 org, const gchar *field, gint64 id, GError **error)
{
	g_autoptr(VentureQuery) query = venture_query_new(type);
	venture_query_set_organization(query, org);
	venture_query_set_limit(query, 0);
	if (field != NULL && !venture_query_add_filter_int(query, field, VENTURE_FILTER_OP_EQ, id, error))
		return NULL;
	if (!venture_query_add_order(query, "id", VENTURE_SORT_ASCENDING, error))
		return NULL;
	return venture_database_find(self->database, query, error);
}

static VentureEntity *
get(VentureQuoteService *self, GType type, gint64 org, gint64 id, GError **error)
{
	VentureEntity *r = venture_database_get(self->database, type, id, error);
	if (r == NULL && (error == NULL || *error == NULL))
		refuse(error, VENTURE_ERROR_NOT_FOUND, "record not found in this organization");
	if (r != NULL && (venture_entity_get_organization_id(r) != org || venture_entity_is_deleted(r)))
	{
		g_object_unref(r);
		refuse(error, VENTURE_ERROR_NOT_FOUND, "record not found in this organization");
		return NULL;
	}
	return r;
}

/* The permit is consumed before any save callback can reenter the service. */
static gboolean
write_record(VentureQuoteService *self, VentureEntity *r, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureEntity) snapshot = g_object_new(G_OBJECT_TYPE(r), NULL);
	g_autoptr(JsonNode) diff = NULL;
	gboolean ok;
	venture_entity_copy_properties_from(snapshot, r, FALSE);
	venture_database_turn_take(self->database);
	self->writing = r;
	ok = venture_database_save(self->database, r, actor, error);
	self->writing = NULL;
	venture_database_turn_give(self->database);
	if (ok)
	{
		diff = venture_entity_diff(snapshot, r);
		if (json_object_get_size(json_node_get_object(diff)) != 0 ||
			venture_entity_get_organization_id(snapshot) != venture_entity_get_organization_id(r))
			ok = refuse(error, VENTURE_ERROR_VALIDATION, "a callback changed service-owned fields during persistence");
	}
	if (!ok) venture_entity_copy_properties_from(r, snapshot, FALSE);
	return ok;
}

static gboolean
add(VentureMoney **sum, VentureMoney *value, GError **error)
{
	VentureMoney *next = venture_money_add(*sum, value, error);
	if (next == NULL) return FALSE;
	venture_money_free(*sum);
	*sum = next;
	return TRUE;
}

/*
 * The rate the quote's invoice will charge @line, asked of the same selector
 * settlement asks at issue, on detached records so nothing is written: nothing
 * for an exempt customer, the line's own rate record, else the customer's
 * address and the product's exemption, else the whole percent already in
 * @numerator. @applied, an unsaved invoice line, carries the jurisdiction;
 * without it only the rate the line itself names is used.
 */
static gboolean
line_tax_rate(VentureQuoteService *self, VentureEntity *q, VentureEntity *line, VentureEntity *applied,
	gint64 *numerator, gint64 *denominator, GError **error)
{
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(GDateTime) today = NULL;
	gint64 org = venture_entity_get_organization_id(q);
	gint64 code = integer(line, "tax-code-id");
	gboolean exempt = FALSE;
	if (applied != NULL && integer(q, "company-id") != 0)
	{
		g_autoptr(VentureEntity) company = get(self, VENTURE_TYPE_COMPANY, org, integer(q, "company-id"), error);
		if (company == NULL)
			return FALSE;
		g_object_get(company, "tax-exempt", &exempt, NULL);
	}
	if (exempt)
	{
		*numerator = 0;
		*denominator = 100;
	}
	if (code != 0)
	{
		g_autoptr(VentureEntity) rate = NULL;
		if (exempt)
			return TRUE;
		rate = get(self, VENTURE_TYPE_TAX_CODE, org, code, error);
		return rate != NULL && venture_tax_code_get_rate(VENTURE_TAX_CODE(rate), numerator, denominator, error);
	}
	if (applied == NULL)
		return TRUE;
	today = venture_settlement_service_today(venture_settlement_service_get(self->database));
	if (today == NULL)
		return refuse(error, VENTURE_ERROR_FAILED, "today's date is unavailable");
	invoice = g_object_new(VENTURE_TYPE_INVOICE, "company-id", integer(q, "company-id"), NULL);
	venture_entity_set_organization_id(invoice, org);
	g_object_set(applied, "product-id", integer(line, "product-id"), NULL);
	return venture_sales_tax_service_freeze_line(venture_sales_tax_service_get(self->database),
		invoice, applied, today, exempt, numerator, denominator, error);
}

/*
 * A line's amounts. A rate record, when the line names one, is used
 * exactly as an invoice line uses it -- numerator over denominator, the
 * discount taken first -- so the invoice an accepted quote becomes asks
 * for the same total. Without one the customer's address decides, and
 * without that the old whole percent still applies.
 */
static gboolean
line_amounts(VentureQuoteService *self, VentureEntity *q, VentureEntity *line, VentureEntity *applied,
	VentureMoney **subtotal, VentureMoney **discount, VentureMoney **tax,
	VentureMoney **total, GError **error)
{
	g_autoptr(VentureMoney) unit = NULL;
	gint64 quantity = integer(line, "quantity");
	gint64 dp = integer(line, "discount-percent");
	gint64 tp = integer(line, "tax-percent");
	gint64 numerator = tp;
	gint64 denominator = 100;
	g_object_get(line, "unit-price", &unit, NULL);
	if (quantity <= 0 || quantity > 1000000000 || dp < 0 || dp > 100 || tp < 0 || tp > 100 ||
		unit == NULL || venture_money_get_amount(unit) < 0)
		return refuse(error, VENTURE_ERROR_VALIDATION, "positive quantity and price, and percentages 0..100 required");
	if (integer(line, "plan-price-id") != 0)
	{
		/* A subscription line quotes what its first invoice will charge,
		 * which billing decides: exemption, the price's code, else the
		 * customer's address rate as it stands today. */
		g_autoptr(VentureEntity) plan_price = get(self, VENTURE_TYPE_PLAN_PRICE,
			venture_entity_get_organization_id(q), integer(line, "plan-price-id"), error);
		g_autoptr(GDateTime) today = NULL;
		if (plan_price == NULL)
			return FALSE;
		today = venture_settlement_service_today(venture_settlement_service_get(self->database));
		if (!venture_billing_service_price_tax_rate(venture_billing_service_get(self->database),
			VENTURE_PLAN_PRICE(plan_price), integer(q, "company-id"), today, &numerator, &denominator, error))
			return FALSE;
	}
	else if (!line_tax_rate(self, q, line, applied, &numerator, &denominator, error))
		return FALSE;
	*subtotal = venture_money_multiply_int(unit, quantity, error);
	if (*subtotal == NULL) return FALSE;
	return venture_quote_rate_parts(*subtotal, dp, numerator, denominator,
		discount, NULL, tax, total, error);
}

/* Where a quote's tax comes from when it is totalled. */
typedef enum
{
	/* The tax its invoice would charge today. */
	QUOTE_TAX_TODAY,
	/* The same, written on each line: the quote is being sent. */
	QUOTE_TAX_FREEZE,
	/* Only the rates its lines name: history another system quoted. */
	QUOTE_TAX_AS_WRITTEN
} QuoteTax;

/* Forgets what a line was quoted for tax; sending freezes it again. */
static void
clear_line_tax(VentureEntity *line)
{
	g_object_set(line, "tax-amount", NULL, "tax-jurisdiction-id", (gint64)0,
		"tax-rate-scaled", (gint64)0, "tax-exempt", FALSE, NULL);
}

gchar *
venture_quote_service_describe_tax(VentureQuoteService *self, VentureEntity *quote, VentureEntity *line)
{
	g_autoptr(VentureEntity) applied = NULL;
	g_autoptr(VentureEntity) jurisdiction = NULL;
	g_autoptr(VentureMoney) frozen = NULL;
	g_autofree gchar *name = NULL;
	gchar percent[32];
	VentureEntity *source = line;
	gboolean exempt = FALSE;
	gint64 rate;
	gsize end;
	g_return_val_if_fail(VENTURE_IS_QUOTE_SERVICE(self), NULL);
	g_return_val_if_fail(VENTURE_IS_QUOTE(quote), NULL);
	g_return_val_if_fail(VENTURE_IS_QUOTE_LINE(line), NULL);
	if (self->database == NULL)
		return NULL;
	g_object_get(line, "tax-amount", &frozen, NULL);
	if (frozen == NULL)
	{
		gint64 numerator = integer(line, "tax-percent");
		gint64 denominator = 100;
		/* Sent before the tax was frozen: it asked for its own percent. */
		if (state(quote) != VENTURE_QUOTE_DRAFT || integer(line, "plan-price-id") != 0)
			return NULL;
		applied = VENTURE_ENTITY(venture_invoice_line_new());
		if (!line_tax_rate(self, quote, line, applied, &numerator, &denominator, NULL))
			return NULL;
		source = applied;
	}
	g_object_get(source, "tax-exempt", &exempt, NULL);
	if (exempt)
		return g_strdup("Exempt");
	if (integer(source, "tax-jurisdiction-id") == 0)
		return NULL;
	jurisdiction = venture_database_get(self->database, VENTURE_TYPE_TAX_JURISDICTION,
		integer(source, "tax-jurisdiction-id"), NULL);
	if (jurisdiction != NULL && venture_entity_get_organization_id(jurisdiction) == venture_entity_get_organization_id(quote))
		g_object_get(jurisdiction, "name", &name, NULL);
	/* Four decimals exactly, without the trailing zeros. */
	rate = integer(source, "tax-rate-scaled");
	g_snprintf(percent, sizeof percent, "%" G_GINT64_FORMAT ".%04" G_GINT64_FORMAT, rate / 10000, rate % 10000);
	for (end = strlen(percent); percent[end - 1] == '0'; end--)
		percent[end - 1] = '\0';
	if (percent[end - 1] == '.')
		percent[end - 1] = '\0';
	return venture_string_is_empty(name) ? g_strconcat(percent, "%", NULL) : g_strconcat(name, " (", percent, "%)", NULL);
}

/* Totals the quote. Freezing also writes on each line the tax it was quoted
 * at: acceptance asks for that, whatever the rates have become by then. */
static gboolean
compute(VentureQuoteService *self, VentureEntity *q, QuoteTax mode, const VentureActor *actor, GError **error)
{
	g_autofree gchar *currency = NULL;
	g_autoptr(GPtrArray) lines = NULL;
	g_autoptr(VentureMoney) subtotal = NULL;
	g_autoptr(VentureMoney) discount = NULL;
	g_autoptr(VentureMoney) tax = NULL;
	g_autoptr(VentureMoney) total = NULL;
	guint i;
	g_object_get(q, "currency", &currency, NULL);
	if (!venture_currency_is_valid(currency))
		return refuse(error, VENTURE_ERROR_VALIDATION, "a currency code is required");
	if (!venture_currency_is_normalised(currency))
		return refuse(error, VENTURE_ERROR_VALIDATION, "currency must be uppercase");
	subtotal = venture_money_new_zero(currency);
	discount = venture_money_new_zero(currency);
	tax = venture_money_new_zero(currency);
	total = venture_money_new_zero(currency);
	lines = find(self, VENTURE_TYPE_QUOTE_LINE, venture_entity_get_organization_id(q),
		"quote-id", venture_entity_get_id(q), error);
	if (lines == NULL) return FALSE;
	for (i = 0; i < lines->len; i++)
	{
		g_autoptr(VentureMoney) s = NULL;
		g_autoptr(VentureMoney) d = NULL;
		g_autoptr(VentureMoney) t = NULL;
		g_autoptr(VentureMoney) a = NULL;
		g_autoptr(VentureEntity) applied = VENTURE_ENTITY(venture_invoice_line_new());
		VentureEntity *line = g_ptr_array_index(lines, i);
		if (!line_amounts(self, q, line, mode == QUOTE_TAX_AS_WRITTEN ? NULL : applied, &s, &d, &t, &a, error) ||
			!add(&subtotal, s, error) || !add(&discount, d, error) ||
			!add(&tax, t, error) || !add(&total, a, error)) return FALSE;
		if (mode == QUOTE_TAX_FREEZE)
		{
			gboolean exempt = FALSE;
			g_object_get(applied, "tax-exempt", &exempt, NULL);
			g_object_set(line, "tax-amount", t, "tax-jurisdiction-id", integer(applied, "tax-jurisdiction-id"),
				"tax-rate-scaled", integer(applied, "tax-rate-scaled"), "tax-exempt", exempt, NULL);
			if (!write_record(self, line, actor, error)) return FALSE;
		}
	}
	g_object_set(q, "subtotal", subtotal, "discount", discount, "tax", tax, "total", total, NULL);
	return TRUE;
}

static gboolean
check_refs(VentureQuoteService *self, VentureEntity *r, GError **error)
{
	g_autoptr(GPtrArray) specs = venture_entity_get_field_specs(r);
	guint i;
	for (i = 0; i < specs->len; i++)
	{
		VentureFieldSpec *spec = g_ptr_array_index(specs, i);
		const gchar *target = venture_field_spec_get_reference_type(spec);
		gint64 id;
		GType type;
		g_autoptr(VentureEntity) other = NULL;
		if (target == NULL || g_strcmp0(target, "organization") == 0) continue;
		id = integer(r, venture_field_spec_get_name(spec));
		if (id == 0) continue;
		type = venture_entity_registry_lookup(venture_entity_registry_get_default(), target);
		if (type == G_TYPE_INVALID)
			return refuse(error, VENTURE_ERROR_VALIDATION, "referenced module is disabled");
		/* The authenticated author is service-owned; ordinary reference
		 * validation checks a newly written id without exposing user rows. */
		if (g_strcmp0(target, "user") == 0 && g_strcmp0(venture_field_spec_get_name(spec), "author-user-id") == 0) continue;
		other = get(self, type, venture_entity_get_organization_id(r), id, error);
		if (other == NULL) return FALSE;
	}
	return TRUE;
}

static gboolean
price(VentureQuoteService *self, VentureEntity *line, VentureEntity *q, GError **error)
{
	g_autoptr(VentureMoney) unit = NULL;
	g_autoptr(GPtrArray) lists = NULL;
	g_autofree gchar *currency = NULL;
	gint64 product = integer(line, "product-id");
	gint64 org = venture_entity_get_organization_id(q);
	gint64 best = -1;
	gint64 selected = 0;
	guint i;
	g_object_get(line, "unit-price", &unit, NULL);
	if (unit != NULL || product == 0) return TRUE;
	g_object_get(q, "currency", &currency, NULL);
	if (integer(q, "company-id") != 0)
	{
		g_autoptr(VentureEntity) company = get(self, VENTURE_TYPE_COMPANY, org, integer(q, "company-id"), error);
		if (company == NULL) return FALSE;
		selected = integer(company, "default-price-list-id");
		if (selected != 0)
		{
			g_autoptr(VentureEntity) chosen = get(self, VENTURE_TYPE_PRICE_LIST, org, selected, error);
			g_autofree gchar *chosen_currency = NULL;
			if (chosen == NULL) return FALSE;
			g_object_get(chosen, "currency", &chosen_currency, NULL);
			if (g_strcmp0(chosen_currency, currency) != 0)
				return refuse(error, VENTURE_ERROR_VALIDATION, "customer price list currency differs from the quote");
		}
	}
	lists = find(self, VENTURE_TYPE_PRICE_LIST, org, NULL, 0, error);
	if (lists == NULL) return FALSE;
	for (i = 0; i < lists->len; i++)
	{
		VentureEntity *list = g_ptr_array_index(lists, i);
		gboolean is_default;
		g_autofree gchar *lc = NULL;
		g_autoptr(GPtrArray) items = NULL;
		guint j;
		g_object_get(list, "is-default", &is_default, "currency", &lc, NULL);
		if ((selected != 0 ? venture_entity_get_id(list) != selected : !is_default) || g_strcmp0(lc, currency) != 0) continue;
		items = find(self, VENTURE_TYPE_PRICE_LIST_ITEM, org, "price-list-id", venture_entity_get_id(list), error);
		if (items == NULL) return FALSE;
		for (j = 0; j < items->len; j++)
		{
			VentureEntity *item = g_ptr_array_index(items, j);
			gint64 min = integer(item, "min-quantity");
			if (integer(item, "product-id") == product && min <= integer(line, "quantity") && min > best)
			{
				g_clear_pointer(&unit, venture_money_free);
				g_object_get(item, "unit-price", &unit, NULL);
				best = min;
			}
		}
	}
	if (unit == NULL)
	{
		g_autoptr(VentureEntity) p = get(self, VENTURE_TYPE_PRODUCT, org, product, error);
		if (p == NULL) return FALSE;
		g_object_get(p, "list-price", &unit, NULL);
	}
	g_object_set(line, "unit-price", unit, NULL);
	return TRUE;
}

/*
 * A line naming a plan price is a subscription the quote proposes: its
 * quantity is the seats and its price is the plan's, so the proposal says
 * what the subscription will charge. It takes no discount or tax of its
 * own because the subscription's invoices would not charge them; it
 * carries the price's tax code, and line_amounts() taxes it as the first
 * invoice will. A quote proposes one subscription, which is what Start
 * subscription starts.
 */
static gboolean
plan_line(VentureQuoteService *self, VentureEntity *line, VentureEntity *q, GError **error)
{
	g_autoptr(VentureEntity) plan_price = NULL;
	g_autoptr(GPtrArray) siblings = NULL;
	g_autoptr(VentureMoney) amount = NULL;
	g_autoptr(VentureMoney) unit = NULL;
	g_autofree gchar *currency = NULL;
	g_autofree gchar *price_currency = NULL;
	gint64 org = venture_entity_get_organization_id(q);
	gboolean active = FALSE, per_seat = FALSE;
	gint64 price_code = 0;
	guint i;
	if (integer(line, "plan-price-id") == 0) return TRUE;
	if (venture_entity_registry_lookup(venture_entity_registry_get_default(), "plan_price") == G_TYPE_INVALID)
		return refuse(error, VENTURE_ERROR_VALIDATION, "a subscription line needs the billing module");
	plan_price = get(self, VENTURE_TYPE_PLAN_PRICE, org, integer(line, "plan-price-id"), error);
	if (plan_price == NULL) return FALSE;
	g_object_get(plan_price, "active", &active, "per-seat", &per_seat, "amount", &amount, "currency", &price_currency,
		"tax-code-id", &price_code, NULL);
	g_object_get(q, "currency", &currency, NULL);
	g_object_get(line, "unit-price", &unit, NULL);
	if (!active || amount == NULL)
		return refuse(error, VENTURE_ERROR_VALIDATION, "that plan price is not offered");
	if (g_strcmp0(currency, price_currency) != 0)
		return refuse(error, VENTURE_ERROR_VALIDATION, "the plan price is in another currency than the quote");
	/* Its tax is the plan price's own, charged on each invoice. */
	if (integer(line, "discount-percent") != 0 || integer(line, "tax-percent") != 0 ||
		(integer(line, "tax-code-id") != 0 && integer(line, "tax-code-id") != price_code))
		return refuse(error, VENTURE_ERROR_VALIDATION,
			"a subscription line takes no discount or tax of its own; its invoices charge the plan price");
	if (integer(line, "quantity") < 1 || (!per_seat && integer(line, "quantity") != 1))
		return refuse(error, VENTURE_ERROR_VALIDATION,
			"a subscription line's quantity is its seats: one or more for a per-seat price, one otherwise");
	if (unit != NULL && !venture_money_equal(unit, amount))
		return refuse(error, VENTURE_ERROR_VALIDATION, "a subscription line is priced at its plan price");
	siblings = find(self, VENTURE_TYPE_QUOTE_LINE, org, "quote-id", venture_entity_get_id(q), error);
	if (siblings == NULL) return FALSE;
	for (i = 0; i < siblings->len; i++)
	{
		VentureEntity *other = g_ptr_array_index(siblings, i);
		if (venture_entity_get_id(other) != venture_entity_get_id(line) && integer(other, "plan-price-id") != 0)
			return refuse(error, VENTURE_ERROR_VALIDATION, "a quote proposes one subscription; it already has a plan line");
	}
	g_object_set(line, "unit-price", amount, "tax-code-id", price_code, NULL);
	return TRUE;
}

/* The quote's plan line, or NULL with no error when it has none. */
static VentureEntity *
find_plan_line(VentureQuoteService *self, gint64 org, gint64 quote_id, GError **error)
{
	g_autoptr(GPtrArray) lines = find(self, VENTURE_TYPE_QUOTE_LINE, org, "quote-id", quote_id, error);
	guint i;
	if (lines == NULL) return NULL;
	for (i = 0; i < lines->len; i++)
		if (integer(g_ptr_array_index(lines, i), "plan-price-id") != 0)
			return g_object_ref(g_ptr_array_index(lines, i));
	return NULL;
}

/*
 * Start subscription is the billing service's own start, with the line's
 * price and seats and the quote's customer, so every rule of a start
 * applies. The billing service also refuses a quote that already has a
 * subscription, which catches a start made around the quote.
 */
static gboolean
start_subscription(VentureQuoteService *self, VentureEntity *q, VentureEntity *request, GDateTime *now,
	const VentureActor *actor, GError **error)
{
	g_autoptr(VentureEntity) line = NULL;
	g_autoptr(VentureBillingRequest) start = NULL;
	g_autoptr(GError) missing = NULL;
	gint64 org = venture_entity_get_organization_id(q);
	gint64 subscription_id = 0;
	if (integer(q, "subscription-id") != 0)
		return refuse(error, VENTURE_ERROR_VALIDATION, "a subscription was already started from this quote");
	if (venture_entity_registry_lookup(venture_entity_registry_get_default(), "customer_subscription") == G_TYPE_INVALID)
		return refuse(error, VENTURE_ERROR_VALIDATION, "starting a subscription needs the billing module");
	line = find_plan_line(self, org, venture_entity_get_id(q), &missing);
	if (line == NULL)
	{
		if (missing != NULL)
		{
			g_propagate_error(error, g_steal_pointer(&missing));
			return FALSE;
		}
		return refuse(error, VENTURE_ERROR_VALIDATION, "the quote has no line naming a plan price");
	}
	if (integer(q, "company-id") == 0)
		return refuse(error, VENTURE_ERROR_VALIDATION, "a subscription needs the quote's customer");
	start = venture_billing_request_new();
	venture_entity_set_organization_id(VENTURE_ENTITY(start), org);
	g_object_set(start, "action", "start", "company-id", integer(q, "company-id"),
		"contact-id", integer(q, "contact-id"), "plan-price-id", integer(line, "plan-price-id"),
		"seats", integer(line, "quantity"), "at", now, "quote-id", venture_entity_get_id(q), NULL);
	if (!venture_billing_service_execute(venture_billing_service_get(self->database), start, actor, error))
		return FALSE;
	g_object_get(start, "subscription-id", &subscription_id, NULL);
	g_object_set(q, "subscription-id", subscription_id, NULL);
	g_object_set(request, "result-subscription-id", subscription_id, NULL);
	return TRUE;
}

static gboolean
save_draft(VentureQuoteService *self, VentureEntity *r, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureEntity) previous = NULL;
	g_autoptr(VentureEntity) q = NULL;
	gboolean ok = FALSE;
	if (!venture_database_begin(self->database, error)) return FALSE;
	if (venture_entity_is_persisted(r))
	{
		previous = get(self, G_OBJECT_TYPE(r), venture_entity_get_organization_id(r), venture_entity_get_id(r), error);
		if (previous == NULL) goto done;
	}
	if (!check_refs(self, r, error)) goto done;
	if (VENTURE_IS_QUOTE(r))
	{
		const VentureAuthPrincipal *principal = venture_access_policy_get_actor(venture_database_get_access_policy(self->database));
		if (previous == NULL)
			g_object_set(r, "author-user-id", principal != NULL ? principal->user_id : (gint64)0, NULL);
		else if (integer(r, "author-user-id") != integer(previous, "author-user-id"))
		{
			refuse(error, VENTURE_ERROR_PERMISSION_DENIED, "the quote author cannot be changed");
			goto done;
		}
		if (state(r) != VENTURE_QUOTE_DRAFT || (previous != NULL && state(previous) != VENTURE_QUOTE_DRAFT))
		{
			refuse(error, VENTURE_ERROR_VALIDATION, "status and sent proposals are service-owned");
			goto done;
		}
		if (previous == NULL)
		{
			g_autofree gchar *currency = NULL;
			/* A new quote that names no currency is in the organization's
			 * book currency, as every other amount that names none is. It
			 * used to be refused outright, and every caller then guessed
			 * "USD" to get past that. */
			g_object_get(r, "currency", &currency, NULL);
			if (venture_string_is_empty(currency))
			{
				g_autofree gchar *book = venture_database_get_book_currency(self->database,
					venture_entity_get_organization_id(r));
				g_object_set(r, "currency", book, NULL);
			}
			g_object_set(r, "revision", (gint64)1, "parent-id", (gint64)0,
				"invoice-id", (gint64)0, "subscription-id", (gint64)0, "acceptance-token", NULL, "issued-at", NULL, NULL);
		}
		else if (integer(r, "revision") != integer(previous, "revision") ||
			integer(r, "parent-id") != integer(previous, "parent-id") || integer(r, "invoice-id") != 0 ||
			integer(r, "subscription-id") != 0)
		{
			refuse(error, VENTURE_ERROR_VALIDATION, "revision and handoff fields are service-owned");
			goto done;
		}
		if (!compute(self, r, QUOTE_TAX_TODAY, actor, error) || !write_record(self, r, actor, error)) goto done;
	}
	else
	{
		q = get(self, VENTURE_TYPE_QUOTE, venture_entity_get_organization_id(r), integer(r, "quote-id"), error);
		if (q == NULL) goto done;
		if (state(q) != VENTURE_QUOTE_DRAFT || (previous != NULL && integer(previous, "quote-id") != integer(r, "quote-id")))
		{
			refuse(error, VENTURE_ERROR_VALIDATION, "lines of sent proposals are frozen; moving lines is refused");
			goto done;
		}
		clear_line_tax(r);
		if (!plan_line(self, r, q, error) || !price(self, r, q, error) || !write_record(self, r, actor, error) ||
			!compute(self, q, QUOTE_TAX_TODAY, actor, error) || !write_record(self, q, actor, error)) goto done;
	}
	ok = TRUE;
done:
	if (ok) return venture_database_commit(self->database, error);
	venture_database_rollback(self->database);
	return FALSE;
}

static gchar *
secret(GError **error)
{
	guchar bytes[32];
	gchar *result;
	gsize used = 0;
	guint i;
	while (used < sizeof(bytes))
	{
		ssize_t n = getrandom(bytes + used, sizeof(bytes) - used, 0);
		if (n < 0 && errno == EINTR) continue;
		if (n <= 0)
		{
			refuse(error, VENTURE_ERROR_FAILED, "cannot obtain secure random bytes");
			return NULL;
		}
		used += (gsize)n;
	}
	result = g_malloc(65);
	for (i = 0; i < sizeof(bytes); i++) g_snprintf(result + 2 * i, 3, "%02x", bytes[i]);
	return result;
}

static gboolean
event(VentureQuoteService *self, VentureEntity *q, const gchar *kind, VentureEntity *request,
	const gchar *method, const gchar *ip, GDateTime *now, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureEntity) r = VENTURE_ENTITY(venture_quote_event_new());
	const gchar *fields[] = { "subtotal", "discount", "tax", "total" };
	g_autofree gchar *by = NULL;
	g_autofree gchar *reason = NULL;
	guint i;
	venture_entity_set_organization_id(r, venture_entity_get_organization_id(q));
	g_object_get(request, "accepted-by", &by, "reason", &reason, NULL);
	g_object_set(r, "quote-id", venture_entity_get_id(q), "kind", kind, "occurred-at", now,
		"reason", reason, NULL);
	if (g_strcmp0(kind, "accept") == 0)
		g_object_set(r, "accepted-by", by, "accepted-at", now, "method", method, "ip", ip, NULL);
	for (i = 0; i < G_N_ELEMENTS(fields); i++)
	{
		g_autoptr(VentureMoney) amount = NULL;
		g_object_get(q, fields[i], &amount, NULL);
		g_object_set(r, fields[i], amount, NULL);
	}
	return write_record(self, r, actor, error);
}

static gboolean win_deal(VentureQuoteService *self, VentureEntity *q, GDateTime *now, const VentureActor *actor, GError **error);

/*
 * Puts on @target, the invoice line made from quote line @l, the amounts the
 * customer accepted, which issuing keeps. A line sent before its tax was
 * frozen was quoted at its own rate or percent, and is asked for that.
 */
static gboolean
carry_accepted(VentureQuoteService *self, VentureEntity *l, VentureEntity *target, GError **error)
{
	g_autoptr(VentureMoney) unit = NULL;
	g_autoptr(VentureMoney) subtotal = NULL;
	g_autoptr(VentureMoney) net = NULL;
	g_autoptr(VentureMoney) quoted = NULL;
	g_autoptr(VentureMoney) frozen = NULL;
	gint64 numerator = integer(l, "tax-percent");
	gint64 denominator = 100;
	gboolean exempt = FALSE;
	g_object_get(l, "unit-price", &unit, "tax-amount", &frozen, "tax-exempt", &exempt, NULL);
	if (frozen == NULL && integer(l, "tax-code-id") != 0)
	{
		g_autoptr(VentureEntity) rate = get(self, VENTURE_TYPE_TAX_CODE,
			venture_entity_get_organization_id(l), integer(l, "tax-code-id"), error);
		if (rate == NULL ||
			!venture_tax_code_get_rate(VENTURE_TAX_CODE(rate), &numerator, &denominator, error))
			return FALSE;
	}
	subtotal = venture_money_multiply_int(unit, integer(l, "quantity"), error);
	if (subtotal == NULL ||
		!venture_quote_rate_parts(subtotal, integer(l, "discount-percent"), numerator, denominator,
			NULL, &net, &quoted, NULL, error))
		return FALSE;
	g_object_set(target, "income-amount", net, "tax-amount", frozen != NULL ? frozen : quoted,
		"tax-jurisdiction-id", integer(l, "tax-jurisdiction-id"),
		"tax-rate-scaled", integer(l, "tax-rate-scaled"), "tax-exempt", exempt, NULL);
	return TRUE;
}

static gboolean
handoff(VentureQuoteService *self, VentureEntity *q, GDateTime *now, const VentureActor *actor, GError **error)
{
	g_autofree gchar *mode = NULL;
	g_autoptr(VentureEntity) invoice = VENTURE_ENTITY(venture_invoice_new());
	g_autoptr(GPtrArray) lines = NULL;
	g_autofree gchar *number = NULL;
	g_autofree gchar *invoice_number = NULL;
	g_autofree gchar *terms = NULL;
	g_autoptr(GDateTime) due = NULL;
	g_autoptr(GDateTime) issue_date = NULL;
	gint64 org = venture_entity_get_organization_id(q);
	guint i, one_off = 0;
	gboolean after_work;
	g_object_get(q, "billing-mode", &mode, NULL);
	if (g_strcmp0(mode, "progress") == 0)
		return TRUE;
	/* Billed after the work: the invoice is drawn up now, as a draft the
	 * job issues once it is done, so no reminder chases the customer for
	 * a visit that has not happened. */
	after_work = g_strcmp0(mode, "after_work") == 0;
	lines = find(self, VENTURE_TYPE_QUOTE_LINE, org, "quote-id", venture_entity_get_id(q), error);
	if (lines == NULL) return FALSE;
	/* A plan line is billed by the subscription it starts, from its first
	 * invoice; invoicing it here too would charge the first period twice.
	 * A quote that is only a subscription issues no acceptance invoice. */
	for (i = 0; i < lines->len; i++)
		if (integer(g_ptr_array_index(lines, i), "plan-price-id") == 0)
			one_off++;
	if (one_off == 0)
		return win_deal(self, q, now, actor, error);
	/* The quote acceptance is an instant; the invoice is issued for a
	 * calendar day in the business zone so an ordinary same-day receipt
	 * is not backdated. */
	issue_date = venture_settlement_service_today(venture_settlement_service_get(self->database));
	if (issue_date == NULL) return FALSE;
	venture_entity_set_organization_id(invoice, org);
	g_object_get(q, "number", &number, "terms", &terms, NULL);
	/* Due on the composer's default terms, thirty days from issue. Quote
	 * validity is not a payment date, and an invoice with none never
	 * ages: the receivables report files it under "No due date" and no
	 * reminder ever falls due. */
	due = g_date_time_add_days(issue_date, 30);
	invoice_number = g_strdup_printf("QUOTE-%s", number);
	g_object_set(invoice, "number", invoice_number, "company-id", integer(q, "company-id"),
		"contact-id", integer(q, "contact-id"), "venture-id", integer(q, "venture-id"),
		"terms", terms, NULL);
	if (!after_work)
		g_object_set(invoice, "issued-at", issue_date, "due-at", due, NULL);
	if (!venture_database_save(self->database, invoice, actor, error)) return FALSE;
	for (i = 0; i < lines->len; i++)
	{
		VentureEntity *l = g_ptr_array_index(lines, i);
		g_autoptr(VentureEntity) r = NULL;
		g_autofree gchar *description = NULL;
		g_autoptr(VentureMoney) unit = NULL;
		if (integer(l, "plan-price-id") != 0) continue;
		r = VENTURE_ENTITY(venture_invoice_line_new());
		g_object_get(l, "description", &description, "unit-price", &unit, NULL);
		venture_entity_set_organization_id(r, org);
		g_object_set(r, "invoice-id", venture_entity_get_id(invoice), "description", description,
			"quantity", (gdouble)integer(l, "quantity"), "unit-price", unit,
			"position", integer(l, "position"), "discount-percent", integer(l, "discount-percent"),
			"tax-percent", integer(l, "tax-percent"), "product-id", integer(l, "product-id"),
			"tax-code-id", integer(l, "tax-code-id"), NULL);
		/* A draft billed after the work stays editable, so its amounts are
		 * worked out when it is issued, at that day's rates. */
		if (!after_work && !carry_accepted(self, l, r, error)) return FALSE;
		if (!venture_database_save(self->database, r, actor, error)) return FALSE;
	}
	if (!after_work && !venture_settlement_service_transition(venture_settlement_service_get(self->database),
		VENTURE_INVOICE(invoice), "sent", issue_date, actor, error)) return FALSE;
	g_object_set(q, "invoice-id", venture_entity_get_id(invoice), NULL);
	return win_deal(self, q, now, actor, error);
}

/* Acceptance wins the quote's deal, invoice or not. */
static gboolean
win_deal(VentureQuoteService *self, VentureEntity *q, GDateTime *now, const VentureActor *actor, GError **error)
{
	gint64 org = venture_entity_get_organization_id(q);
	if (integer(q, "deal-id") != 0)
	{
		g_autoptr(VentureEntity) deal = get(self, VENTURE_TYPE_DEAL, org, integer(q, "deal-id"), error);
		if (deal == NULL) return FALSE;
		if (venture_entity_registry_lookup(venture_entity_registry_get_default(), "pipeline") != G_TYPE_INVALID)
		{
			g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_PIPELINE_STAGE);
			g_autoptr(VentureEntity) won = NULL;
			g_autoptr(VentureDeal) moved = NULL;
			/* Acceptance uses the configured process, including required fields
			 * and history, inside the invoice transaction. */
			venture_query_set_organization(query, org);
			venture_query_add_filter_int(query, "pipeline-id", VENTURE_FILTER_OP_EQ, integer(deal, "pipeline-id"), NULL);
			venture_query_add_filter_string(query, "kind", VENTURE_FILTER_OP_EQ, "won", NULL);
			venture_query_add_order(query, "position", VENTURE_SORT_ASCENDING, NULL);
			venture_query_add_order(query, "id", VENTURE_SORT_ASCENDING, NULL);
			won = venture_database_find_one(self->database, query, error);
			if (won == NULL)
			{
				if (error == NULL || *error == NULL)
					refuse(error, VENTURE_ERROR_VALIDATION, "deal pipeline has no won stage");
				return FALSE;
			}
			moved = venture_deal_service_move_stage(venture_database_get_deal_service(self->database),
				VENTURE_DEAL(deal), venture_entity_get_id(won), "Quote accepted", actor, error);
			if (moved == NULL) return FALSE;
		}
		else
		{
			g_object_set(deal, "stage", VENTURE_DEAL_STAGE_WON, "closed-at", now, NULL);
			if (!venture_database_save(self->database, deal, actor, error)) return FALSE;
		}
	}
	return TRUE;
}

static gboolean
revise(VentureQuoteService *self, VentureEntity *q, VentureEntity *request, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureEntity) next = venture_entity_duplicate(q);
	g_autoptr(GPtrArray) lines = NULL;
	g_autofree gchar *number = NULL;
	g_autofree gchar *new_number = NULL;
	gint64 revision = integer(q, "revision") + 1;
	const VentureAuthPrincipal *principal = venture_access_policy_get_actor(venture_database_get_access_policy(self->database));
	guint i;
	g_object_get(q, "number", &number, NULL);
	new_number = g_strdup_printf("%s-R%" G_GINT64_FORMAT, number, revision);
	venture_entity_set_organization_id(next, venture_entity_get_organization_id(q));
	g_object_set(next, "author-user-id", principal != NULL ? principal->user_id : (gint64)0, "number", new_number, "revision", revision, "parent-id", venture_entity_get_id(q),
		"status", VENTURE_QUOTE_DRAFT, "issued-at", NULL, "valid-until", NULL,
		"acceptance-token", NULL, "invoice-id", (gint64)0, "subscription-id", (gint64)0, NULL);
	if (!write_record(self, next, actor, error)) return FALSE;
	lines = find(self, VENTURE_TYPE_QUOTE_LINE, venture_entity_get_organization_id(q), "quote-id", venture_entity_get_id(q), error);
	if (lines == NULL) return FALSE;
	for (i = 0; i < lines->len; i++)
	{
		g_autoptr(VentureEntity) l = venture_entity_duplicate(g_ptr_array_index(lines, i));
		venture_entity_set_organization_id(l, venture_entity_get_organization_id(q));
		g_object_set(l, "quote-id", venture_entity_get_id(next), NULL);
		clear_line_tax(l);
		if (!write_record(self, l, actor, error)) return FALSE;
	}
	g_object_set(request, "result-quote-id", venture_entity_get_id(next), NULL);
	g_object_set(q, "status", VENTURE_QUOTE_SUPERSEDED, NULL);
	return TRUE;
}

static gboolean
venture_quote_service_execute_impl(VentureQuoteService *self, VentureEntity *request,
	const gchar *method, const gchar *ip, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureEntity) q = NULL;
	g_autoptr(GDateTime) now = venture_time_now();
	g_autoptr(GDateTime) until = NULL;
	g_autofree gchar *verb = NULL;
	g_autofree gchar *by = NULL;
	g_autofree gchar *reason = NULL;
	gboolean ok = FALSE;
	gint64 org = venture_entity_get_organization_id(request);
	if (self->database == NULL || self->busy || !VENTURE_IS_QUOTE_ACTION(request) || venture_entity_is_persisted(request))
		return refuse(error, VENTURE_ERROR_CONFLICT, "action cannot be replayed or reentered");
	if (venture_entity_registry_lookup(venture_entity_registry_get_default(), "quote") == G_TYPE_INVALID)
		return refuse(error, VENTURE_ERROR_NOT_FOUND, "quotes module is disabled");
	if (g_strcmp0(method, "manual") != 0 && g_strcmp0(method, "web") != 0)
		return refuse(error, VENTURE_ERROR_VALIDATION, "unknown acceptance method");
	if (!venture_database_begin(self->database, error)) return FALSE;
	self->busy = TRUE;
	q = get(self, VENTURE_TYPE_QUOTE, org, integer(request, "quote-id"), error);
	if (q == NULL) goto done;
	if (integer(request, "expected-version") != venture_entity_get_version(q))
	{
		refuse(error, VENTURE_ERROR_CONFLICT, "quote changed; stage the action again");
		goto done;
	}
	g_object_get(request, "action", &verb, "accepted-by", &by, "reason", &reason, NULL);
	g_object_get(q, "valid-until", &until, NULL);
	{
		g_autoptr(VentureEntity) snapshot = g_object_new(G_OBJECT_TYPE(q), NULL);
		GError *veto = NULL;
		venture_entity_copy_properties_from(snapshot, q, FALSE);
		venture_accounting_operation_suspend(self->database);
		g_signal_emit_by_name(self, "before-action", snapshot, verb, &veto);
		venture_accounting_operation_resume(self->database);
		if (veto != NULL)
		{
			g_propagate_error(error, veto);
			goto done;
		}
	}
	if (by != NULL) g_strstrip(by);
	/* "share" issues the quote exactly as "send" does, but the customer's
	 * link is handed over by whoever shares it: a link delivery, no mail. */
	if ((g_strcmp0(verb, "send") == 0 || g_strcmp0(verb, "share") == 0) && state(q) == VENTURE_QUOTE_DRAFT)
	{
		gboolean share = g_strcmp0(verb, "share") == 0;
		g_autofree gchar *token = secret(error);
		g_autofree gchar *url = NULL;
		g_autoptr(VentureEntity) delivery = VENTURE_ENTITY(venture_quote_delivery_new());
		g_autoptr(GPtrArray) lines = find(self, VENTURE_TYPE_QUOTE_LINE, org, "quote-id", venture_entity_get_id(q), error);
		if (token == NULL || lines == NULL) goto done;
		if (lines->len == 0)
		{
			refuse(error, VENTURE_ERROR_VALIDATION, "a quote needs at least one line");
			goto done;
		}
		if (until == NULL)
		{
			g_autoptr(VentureEntity) organization = venture_database_get(self->database, VENTURE_TYPE_ORGANIZATION, org, error);
			gint64 days;
			if (organization == NULL) goto done;
			days = integer(organization, "quote-valid-days");
			if (days == 0) days = 30;
			if (days < 1 || days > 3650)
			{
				refuse(error, VENTURE_ERROR_VALIDATION, "quote validity must be 1..3650 days");
				goto done;
			}
			until = g_date_time_add_days(now, (gint)days);
		}
		if (g_date_time_compare(until, now) <= 0)
		{
			refuse(error, VENTURE_ERROR_VALIDATION, "validity must end in the future");
			goto done;
		}
		if (!compute(self, q, QUOTE_TAX_FREEZE, actor, error)) goto done;
		g_object_set(q, "status", VENTURE_QUOTE_SENT, "issued-at", now, "valid-until", until,
			"acceptance-token", token, NULL);
		if (!event(self, q, verb, request, method, ip, now, actor, error)) goto done;
		url = g_strconcat("/q/", token, NULL);
		venture_entity_set_organization_id(delivery, org);
		g_object_set(delivery, "quote-id", venture_entity_get_id(q), "channel", share ? "link" : "email", "acceptance-url", url, NULL);
		if (!share && !venture_quote_mail_enqueue(self->database, q, delivery, self->base_url, actor, error)) goto done;
		if (!write_record(self, delivery, actor, error)) goto done;
	}
	else if (g_strcmp0(verb, "remind") == 0 && state(q) == VENTURE_QUOTE_SENT)
	{
		/* The customer is reminded with the link they were sent; a quote that
		 * was never mailed, or has lapsed, has nothing to remind them of. */
		g_autoptr(GPtrArray) deliveries = find(self, VENTURE_TYPE_QUOTE_DELIVERY, org, "quote-id", venture_entity_get_id(q), error);
		g_autofree gchar *day = g_date_time_format(now, "%Y-%m-%d");
		VentureEntity *delivery = NULL;
		guint i;
		if (deliveries == NULL) goto done;
		for (i = 0; i < deliveries->len; i++)
		{
			g_autofree gchar *channel = NULL;
			g_object_get(g_ptr_array_index(deliveries, i), "channel", &channel, NULL);
			if (!g_strcmp0(channel, "email")) delivery = g_ptr_array_index(deliveries, i);
		}
		if (delivery == NULL || until == NULL || g_date_time_compare(until, now) <= 0)
		{
			refuse(error, VENTURE_ERROR_VALIDATION, "only an unexpired quote that was emailed can be reminded");
			goto done;
		}
		if (!venture_quote_mail_remind(self->database, q, delivery, self->base_url, day, actor, error) ||
			!event(self, q, verb, request, method, ip, now, actor, error)) goto done;
	}
	else if (g_strcmp0(verb, "accept") == 0 && state(q) == VENTURE_QUOTE_SENT)
	{
		if (venture_string_is_empty(by) || strlen(by) > 200 || until == NULL || g_date_time_compare(until, now) <= 0)
		{
			refuse(error, VENTURE_ERROR_VALIDATION, "acceptance requires a typed name and an unexpired quote");
			goto done;
		}
		if (!event(self, q, verb, request, method, ip, now, actor, error) || !handoff(self, q, now, actor, error)) goto done;
		g_object_set(q, "status", VENTURE_QUOTE_ACCEPTED, NULL);
	}
	else if (g_strcmp0(verb, "start-subscription") == 0 && state(q) == VENTURE_QUOTE_ACCEPTED)
	{
		if (!start_subscription(self, q, request, now, actor, error) ||
			!event(self, q, verb, request, method, ip, now, actor, error)) goto done;
	}
	else if (g_strcmp0(verb, "decline") == 0 && state(q) == VENTURE_QUOTE_SENT)
	{
		if (venture_string_is_empty(reason))
		{
			refuse(error, VENTURE_ERROR_VALIDATION, "decline requires a reason");
			goto done;
		}
		if (!event(self, q, verb, request, method, ip, now, actor, error)) goto done;
		g_object_set(q, "status", VENTURE_QUOTE_DECLINED, NULL);
	}
	else if (g_strcmp0(verb, "revise") == 0 && state(q) != VENTURE_QUOTE_ACCEPTED && state(q) != VENTURE_QUOTE_SUPERSEDED)
	{
		if (!revise(self, q, request, actor, error)) goto done;
	}
	/* An accepted quote changed afterwards goes back to the customer to
	 * accept again (VENTURE #661): the revision is a new draft to send,
	 * and the invoice the acceptance issued is voided with it -- but only
	 * while nothing has been paid on it and no subscription started. Money
	 * received is corrected with a credit note, never a silent edit. */
	else if (g_strcmp0(verb, "revise") == 0 && state(q) == VENTURE_QUOTE_ACCEPTED)
	{
		gint64 invoice_id = integer(q, "invoice-id");
		if (integer(q, "subscription-id") != 0)
		{
			refuse(error, VENTURE_ERROR_VALIDATION, "this accepted quote started a subscription; change the subscription instead");
			goto done;
		}
		if (invoice_id != 0)
		{
			g_autoptr(VentureEntity) invoice = get(self, VENTURE_TYPE_INVOICE, org, invoice_id, error);
			gint invoice_status = 0;
			if (invoice == NULL) goto done;
			g_object_get(invoice, "status", &invoice_status, NULL);
			if (invoice_status == VENTURE_INVOICE_STATUS_PAID || invoice_status == VENTURE_INVOICE_STATUS_PARTIALLY_PAID)
			{
				refuse(error, VENTURE_ERROR_VALIDATION,
					"the invoice from this acceptance has been paid; correct it with a credit note rather than revising the quote");
				goto done;
			}
			if (invoice_status != VENTURE_INVOICE_STATUS_VOID &&
			    !venture_settlement_service_transition(venture_settlement_service_get(self->database),
			        VENTURE_INVOICE(invoice), "void", now, actor, error))
				goto done;
		}
		if (!revise(self, q, request, actor, error)) goto done;
	}
	else if (g_strcmp0(verb, "expire") == 0 && state(q) == VENTURE_QUOTE_SENT && until != NULL && g_date_time_compare(until, now) <= 0)
	{
		if (!event(self, q, verb, request, method, ip, now, actor, error)) goto done;
		g_object_set(q, "status", VENTURE_QUOTE_EXPIRED, NULL);
	}
	else
	{
		refuse(error, VENTURE_ERROR_VALIDATION, "action is not allowed in the current status");
		goto done;
	}
	if (!write_record(self, q, actor, error) || !write_record(self, request, actor, error)) goto done;
	if (!g_strcmp0(verb, "accept") && !venture_mail_confirm_money(self->database, q, actor, error)) goto done;
	ok = TRUE;
done:
	self->busy = FALSE;
	if (ok) return venture_database_commit(self->database, error);
	venture_database_rollback(self->database);
	return FALSE;
}

gboolean
venture_quotes_save_hook(VentureDatabase *db, VentureEntity *r, const VentureActor *actor,
	gboolean *handled, GError **error)
{
	VentureQuoteService *self;
	*handled = FALSE;
	if (!VENTURE_IS_QUOTE(r) && !VENTURE_IS_QUOTE_LINE(r) && !VENTURE_IS_QUOTE_EVENT(r) &&
		!VENTURE_IS_QUOTE_DELIVERY(r) && !VENTURE_IS_QUOTE_ACTION(r) &&
		!VENTURE_IS_PRICE_LIST(r) && !VENTURE_IS_PRICE_LIST_ITEM(r)) return TRUE;
	self = venture_database_get_quote_service(db);
	if (self->writing == r)
	{
		self->writing = NULL;
		return TRUE;
	}
	if (VENTURE_IS_PRICE_LIST(r) || VENTURE_IS_PRICE_LIST_ITEM(r)) return check_refs(self, r, error);
	*handled = TRUE;
	if (VENTURE_IS_QUOTE_ACTION(r)) return venture_quote_service_execute(self, r, "manual", NULL, actor, error);
	if (VENTURE_IS_QUOTE_EVENT(r) || VENTURE_IS_QUOTE_DELIVERY(r))
		return refuse(error, VENTURE_ERROR_VALIDATION, "events and deliveries are immutable service evidence");
	return save_draft(self, r, actor, error);
}

gboolean
venture_quotes_check_removal(VentureDatabase *db, VentureEntity *r, GError **error)
{
	if (VENTURE_IS_QUOTE_EVENT(r) || VENTURE_IS_QUOTE_DELIVERY(r) || VENTURE_IS_QUOTE_ACTION(r))
		return refuse(error, VENTURE_ERROR_VALIDATION, "service evidence cannot be removed");
	if (VENTURE_IS_QUOTE(r) || VENTURE_IS_QUOTE_LINE(r))
	{
		g_autoptr(VentureEntity) stored = venture_database_get(db, G_OBJECT_TYPE(r), venture_entity_get_id(r), error);
		g_autoptr(VentureEntity) q = NULL;
		if (stored == NULL) return refuse(error, VENTURE_ERROR_NOT_FOUND, "record not found");
		if (VENTURE_IS_QUOTE_LINE(r) && integer(r, "quote-id") != integer(stored, "quote-id"))
			return refuse(error, VENTURE_ERROR_VALIDATION, "a removal cannot move a line");
		q = venture_database_get_existing(db, VENTURE_TYPE_QUOTE,
			VENTURE_IS_QUOTE(stored) ? venture_entity_get_id(stored) : integer(stored, "quote-id"), error);
		if (q == NULL) return FALSE;
		if (state(q) != VENTURE_QUOTE_DRAFT)
			return refuse(error, VENTURE_ERROR_VALIDATION, "sent quote history cannot be removed");

	}
	return TRUE;
}

gint
venture_quote_service_sweep(VentureQuoteService *self, gint64 org, GDateTime *now, GError **error)
{
	g_autoptr(GPtrArray) quotes = find(self, VENTURE_TYPE_QUOTE, org, NULL, 0, error);
	guint i;
	gint count = 0;
	if (quotes == NULL) return -1;
	for (i = 0; i < quotes->len; i++)
	{
		VentureEntity *q = g_ptr_array_index(quotes, i);
		g_autoptr(GDateTime) until = NULL;
		g_autoptr(VentureEntity) request = NULL;
		g_object_get(q, "valid-until", &until, NULL);
		if (state(q) != VENTURE_QUOTE_SENT || until == NULL || g_date_time_compare(until, now) > 0) continue;
		request = VENTURE_ENTITY(venture_quote_action_new());
		venture_entity_set_organization_id(request, org);
		g_object_set(request, "quote-id", venture_entity_get_id(q), "action", "expire",
			"expected-version", venture_entity_get_version(q), NULL);
		if (!venture_quote_service_execute(self, request, "manual", NULL, NULL, error)) return -1;
		count++;
	}
	return count;
}

/* Removal and the new draft total share the same transaction. */
gboolean
venture_quotes_remove_hook(VentureDatabase *db, VentureEntity *r, guint operation,
	const VentureActor *actor, gboolean *handled, GError **error)
{
	VentureQuoteService *self;
	g_autoptr(VentureEntity) q = NULL;
	g_autoptr(VentureEntity) snapshot = NULL;
	gboolean ok = FALSE;
	*handled = FALSE;
	if (!VENTURE_IS_QUOTE_LINE(r)) return TRUE;
	self = venture_database_get_quote_service(db);
	if (self->removing == r)
	{
		self->removing = NULL;
		return TRUE;
	}
	*handled = TRUE;
	if (!venture_database_begin(db, error)) return FALSE;
	if (!venture_quotes_check_removal(db, r, error)) goto done;
	q = get(self, VENTURE_TYPE_QUOTE, venture_entity_get_organization_id(r), integer(r, "quote-id"), error);
	if (q == NULL) goto done;
	snapshot = g_object_new(G_OBJECT_TYPE(r), NULL);
	venture_entity_copy_properties_from(snapshot, r, FALSE);
	venture_database_turn_take(db);
	self->removing = r;
	if (operation == 0) ok = venture_database_delete(db, r, actor, error);
	else if (operation == 1) ok = venture_database_restore(db, r, actor, error);
	else ok = venture_database_purge(db, r, actor, error);
	self->removing = NULL;
	venture_database_turn_give(db);
	if (ok) ok = compute(self, q, QUOTE_TAX_TODAY, actor, error) && write_record(self, q, actor, error);
done:
	if (ok) return venture_database_commit(db, error);
	venture_database_rollback(db);
	if (snapshot != NULL) venture_entity_copy_properties_from(r, snapshot, FALSE);
	return FALSE;
}

/* Whether starting the quote's subscription issues an invoice now. */
static gboolean
subscription_posts(VentureQuoteService *self, VentureEntity *q)
{
	g_autoptr(VentureEntity) line = find_plan_line(self, venture_entity_get_organization_id(q), venture_entity_get_id(q), NULL);
	g_autoptr(VentureEntity) plan = NULL;
	if (line == NULL) return FALSE;
	plan = get(self, VENTURE_TYPE_PLAN_PRICE, venture_entity_get_organization_id(q), integer(line, "plan-price-id"), NULL);
	return plan == NULL || integer(plan, "trial-days") == 0;
}

#include "venture-quote-approval.inc"

/* Bind consent before this operation creates derived rows or enters nested
 * transactions. All generated financial effects share this root proposal. */
gboolean
venture_quote_service_execute(VentureQuoteService *self, VentureEntity *request,
	const gchar *method, const gchar *ip, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureAccountingOperation) operation = NULL;
	VentureDatabase * db = self->database;
	GVariantBuilder arguments;
	gboolean result;
	g_autofree gchar *verb = NULL;
	g_autofree gchar *billing_mode = NULL;
	g_autoptr(VentureEntity) quote = NULL;
	if (db == NULL)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION, "Database is unavailable");
		return FALSE;
	}
	g_return_val_if_fail(VENTURE_IS_ENTITY(request), FALSE);
	if (!VENTURE_IS_QUOTE_ACTION(request))
		return venture_quote_service_execute_impl(self, request, method, ip, actor, error);
	g_object_get(request, "action", &verb, NULL);
	if (g_strcmp0(verb, "accept") != 0 && g_strcmp0(verb, "start-subscription") != 0)
		return execute_with_discount(self, request, method, ip, actor, error);
	quote = get(self, VENTURE_TYPE_QUOTE, venture_entity_get_organization_id(request), integer(request, "quote-id"), error);
	if (quote == NULL)
		return FALSE;
	g_object_get(quote, "billing-mode", &billing_mode, NULL);
	/* Progress acceptance creates no invoice; its later billing operation
	 * obtains consent when it actually posts the receivable. */
	if (g_strcmp0(verb, "accept") == 0 &&
	    (g_strcmp0(billing_mode, "progress") == 0 || g_strcmp0(billing_mode, "after_work") == 0))
		return venture_quote_service_execute_impl(self, request, method, ip, actor, error);
	/* A subscription's first invoice posts inside the quote's transaction,
	 * and consent must precede it; a start into a free trial posts nothing. */
	if (g_strcmp0(verb, "start-subscription") == 0 && !subscription_posts(self, quote))
		return venture_quote_service_execute_impl(self, request, method, ip, actor, error);
	g_variant_builder_init(&arguments, G_VARIANT_TYPE_VARDICT);
	g_variant_builder_add(&arguments, "{sv}", "method", g_variant_new_maybe(G_VARIANT_TYPE_STRING, method != NULL ? g_variant_new_string(method) : NULL));
	g_variant_builder_add(&arguments, "{sv}", "ip", g_variant_new_maybe(G_VARIANT_TYPE_STRING, ip != NULL ? g_variant_new_string(ip) : NULL));
	operation = venture_accounting_operation_begin(db, "quote-execute", VENTURE_ENTITY(request), NULL,
		g_variant_builder_end(&arguments), venture_entity_get_organization_id(VENTURE_ENTITY(request)), actor, error);
	if (operation == NULL)
		return FALSE;
	result = venture_quote_service_execute_impl(self, request, method, ip, actor, error);
	if (!result)
		return FALSE;
	if (!venture_accounting_operation_finish(operation, error))
		return FALSE;
	return result;
}

/* Migration records an event that already happened. In particular acceptance
 * must not run handoff(), charge a customer, start work, or send mail. */
gboolean
venture_quote_service_import_history(VentureQuoteService *self, VentureQuote *quote,
	gint status, GDateTime *issued, GDateTime *changed, const gchar *by,
	const VentureActor *actor, GError **error)
{
	g_autoptr(VentureEntity) stored = NULL;
	g_autoptr(VentureEntity) request = VENTURE_ENTITY(venture_quote_action_new());
	const gchar *kind;
	gboolean ok = FALSE;
	g_autoptr(GDateTime) now = g_date_time_new_now_utc();
	VentureEntity *q = VENTURE_ENTITY(quote);
	if (issued == NULL || changed == NULL || g_date_time_compare(changed, issued) < 0 || g_date_time_compare(changed, now) > 0)
		return refuse(error, VENTURE_ERROR_VALIDATION, "historical quotes need ordered issue and state dates");
	switch (status) {
	case VENTURE_QUOTE_SENT: kind = "send"; break;
	case VENTURE_QUOTE_ACCEPTED: kind = "accept"; break;
	case VENTURE_QUOTE_DECLINED: kind = "decline"; break;
	case VENTURE_QUOTE_EXPIRED: kind = "expire"; break;
	case VENTURE_QUOTE_SUPERSEDED: kind = "revise"; break;
	default: return refuse(error, VENTURE_ERROR_VALIDATION, "invalid historical quote state");
	}
	if (!venture_database_begin(self->database, error)) return FALSE;
	stored = get(self, VENTURE_TYPE_QUOTE, venture_entity_get_organization_id(q), venture_entity_get_id(q), error);
	if (stored == NULL) goto done;
	if (state(stored) != VENTURE_QUOTE_DRAFT || venture_entity_get_version(stored) != venture_entity_get_version(q)) {
		refuse(error, VENTURE_ERROR_CONFLICT, "history requires the unchanged imported draft"); goto done;
	}
	g_object_set(request, "accepted-by", by, "reason", "Imported source history", NULL);
	if (!check_refs(self, q, error) || !compute(self, q, QUOTE_TAX_AS_WRITTEN, actor, error) ||
		!event(self, q, "send", request, "import", NULL, issued, actor, error)) goto done;
	if (status != VENTURE_QUOTE_SENT && !event(self, q, kind, request, "import", NULL, changed, actor, error)) goto done;
	g_object_set(q, "status", status, "issued-at", issued, "acceptance-token", NULL, NULL);
	ok = write_record(self, q, actor, error);
done:
	if (ok) return venture_database_commit(self->database, error);
	venture_database_rollback(self->database);
	return FALSE;
}
