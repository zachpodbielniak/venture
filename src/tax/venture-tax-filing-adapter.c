/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "venture.h"
#include <string.h>
#include <json-glib/json-glib.h>

G_DEFINE_INTERFACE(VentureTaxFilingAdapter, venture_tax_filing_adapter, G_TYPE_OBJECT)
static void
venture_tax_filing_adapter_default_init(VentureTaxFilingAdapterInterface *iface)
{
	(void)iface;
}

const gchar *
venture_tax_filing_adapter_get_name(VentureTaxFilingAdapter *self)
{
	g_return_val_if_fail(VENTURE_IS_TAX_FILING_ADAPTER(self), NULL);
	return VENTURE_TAX_FILING_ADAPTER_GET_IFACE(self)->get_name(self);
}

const gchar *
venture_tax_filing_adapter_get_rule_id(VentureTaxFilingAdapter *self)
{
	g_return_val_if_fail(VENTURE_IS_TAX_FILING_ADAPTER(self), NULL);
	if (NULL == VENTURE_TAX_FILING_ADAPTER_GET_IFACE(self)->get_rule_id)
		return NULL;
	return VENTURE_TAX_FILING_ADAPTER_GET_IFACE(self)->get_rule_id(self);
}

const gchar *
venture_tax_filing_adapter_get_country(VentureTaxFilingAdapter *self)
{
	g_return_val_if_fail(VENTURE_IS_TAX_FILING_ADAPTER(self), NULL);
	if (NULL == VENTURE_TAX_FILING_ADAPTER_GET_IFACE(self)->get_country)
		return NULL;
	return VENTURE_TAX_FILING_ADAPTER_GET_IFACE(self)->get_country(self);
}

gboolean
venture_tax_filing_adapter_prepare(VentureTaxFilingAdapter *self, VentureDatabase *database,
	VentureEntity *filing, GError **error)
{
	g_return_val_if_fail(VENTURE_IS_TAX_FILING_ADAPTER(self), FALSE);
	if (NULL == VENTURE_TAX_FILING_ADAPTER_GET_IFACE(self)->prepare)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_UNSUPPORTED,
			"The tax filing adapter cannot prepare a pack");
		return FALSE;
	}
	return VENTURE_TAX_FILING_ADAPTER_GET_IFACE(self)->prepare(self, database, filing, error);
}

struct _VentureTaxFilingAdapterRegistry
{
	GObject parent_instance;
	GHashTable *adapters;
};
G_DEFINE_FINAL_TYPE(VentureTaxFilingAdapterRegistry, venture_tax_filing_adapter_registry, G_TYPE_OBJECT)

static void
venture_tax_filing_adapter_registry_finalize(GObject *object)
{
	g_hash_table_unref(VENTURE_TAX_FILING_ADAPTER_REGISTRY(object)->adapters);
	G_OBJECT_CLASS(venture_tax_filing_adapter_registry_parent_class)->finalize(object);
}
static void
venture_tax_filing_adapter_registry_class_init(VentureTaxFilingAdapterRegistryClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = venture_tax_filing_adapter_registry_finalize;
}
static void
venture_tax_filing_adapter_registry_init(VentureTaxFilingAdapterRegistry *self)
{
	self->adapters = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
}
VentureTaxFilingAdapterRegistry *
venture_tax_filing_adapter_registry_new(void)
{
	return g_object_new(VENTURE_TYPE_TAX_FILING_ADAPTER_REGISTRY, NULL);
}
void
venture_tax_filing_adapter_registry_add(VentureTaxFilingAdapterRegistry *self,
	VentureTaxFilingAdapter *adapter)
{
	const gchar *name;
	g_return_if_fail(VENTURE_IS_TAX_FILING_ADAPTER_REGISTRY(self));
	g_return_if_fail(VENTURE_IS_TAX_FILING_ADAPTER(adapter));
	name = venture_tax_filing_adapter_get_name(adapter);
	g_return_if_fail(NULL != name && '\0' != *name);
	g_hash_table_replace(self->adapters, g_strdup(name), adapter);
}
VentureTaxFilingAdapter *
venture_tax_filing_adapter_registry_lookup(VentureTaxFilingAdapterRegistry *self, const gchar *name)
{
	g_return_val_if_fail(VENTURE_IS_TAX_FILING_ADAPTER_REGISTRY(self), NULL);
	g_return_val_if_fail(NULL != name, NULL);
	return g_hash_table_lookup(self->adapters, name);
}
gboolean
venture_tax_filing_adapter_registry_remove(VentureTaxFilingAdapterRegistry *self, const gchar *name)
{
	g_return_val_if_fail(VENTURE_IS_TAX_FILING_ADAPTER_REGISTRY(self), FALSE);
	return g_hash_table_remove(self->adapters, name);
}
static gint
compare_adapters(gconstpointer a, gconstpointer b)
{
	return g_strcmp0(venture_tax_filing_adapter_get_name(*(VentureTaxFilingAdapter *const *)a),
		venture_tax_filing_adapter_get_name(*(VentureTaxFilingAdapter *const *)b));
}
GPtrArray *
venture_tax_filing_adapter_registry_list(VentureTaxFilingAdapterRegistry *self)
{
	GPtrArray *result = g_ptr_array_new();
	GHashTableIter iter;
	gpointer value;

	g_hash_table_iter_init(&iter, self->adapters);
	while (g_hash_table_iter_next(&iter, NULL, &value))
		g_ptr_array_add(result, value);
	g_ptr_array_sort(result, compare_adapters);
	return result;
}

typedef struct
{
	gchar *code;
	gchar *jurisdiction;
	VentureMoney *taxable;
	VentureMoney *tax;
} TaxLine;

static void
tax_line_free(gpointer data)
{
	TaxLine *row = data;
	g_free(row->code);
	g_free(row->jurisdiction);
	g_clear_pointer(&row->taxable, venture_money_free);
	g_clear_pointer(&row->tax, venture_money_free);
	g_free(row);
}

static const gchar *
country_of(const gchar *jurisdiction)
{
	static gchar buf[8];
	const gchar *dash;
	gsize n;
	if (jurisdiction == NULL || *jurisdiction == '\0')
		return "";
	dash = strchr(jurisdiction, '-');
	n = dash != NULL ? (gsize)(dash - jurisdiction) : strlen(jurisdiction);
	if (n == 0 || n >= sizeof(buf))
		return jurisdiction;
	memcpy(buf, jurisdiction, n);
	buf[n] = '\0';
	return buf;
}

static gboolean
jurisdiction_matches(const gchar *wanted, const gchar *actual)
{
	if (wanted == NULL || *wanted == '\0')
		return TRUE;
	if (actual == NULL)
		return FALSE;
	if (g_strcmp0(wanted, actual) == 0)
		return TRUE;
	if (g_str_has_prefix(actual, wanted) && actual[strlen(wanted)] == '-')
		return TRUE;
	return FALSE;
}

static gboolean
in_period(GDateTime *when, GDateTime *start, GDateTime *end)
{
	if (when == NULL || start == NULL || end == NULL)
		return FALSE;
	return g_date_time_compare(when, start) >= 0 && g_date_time_compare(when, end) < 0;
}

static gboolean
add_amounts(VentureMoney **slot, const VentureMoney *add, const gchar *currency, GError **error)
{
	g_autoptr(VentureMoney) next = NULL;
	if (add == NULL)
		return TRUE;
	/* A tax authority is paid in ISO money. An amount in a currency this
	 * install defined -- points, a game's gold -- has no place on a return,
	 * and the first one would otherwise be copied in under the USD label. */
	if (!venture_currency_is_iso(venture_money_get_currency(add)))
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
			"A tax filing takes ISO 4217 money only; %s is a currency defined here",
			venture_money_get_currency(add));
		return FALSE;
	}
	/* And this return is filed in @currency. A euro organization's
	 * amounts all added up fine among themselves, and the pack then
	 * called euro totals dollars; converting them is the preparer's
	 * decision, not this adapter's guess. */
	if (g_strcmp0(venture_money_get_currency(add), currency) != 0)
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
			"The US sales-tax return is filed in %s; %s amounts cannot be reported "
			"on it without a conversion the preparer makes",
			currency, venture_money_get_currency(add));
		return FALSE;
	}
	if (*slot == NULL)
	{
		*slot = venture_money_copy(add);
		return *slot != NULL;
	}
	next = venture_money_add(*slot, add, error);
	if (next == NULL)
		return FALSE;
	venture_money_free(*slot);
	*slot = g_steal_pointer(&next);
	return TRUE;
}

/* The organization's output tax codes: the ones whose sales are on the pack. */
static GPtrArray *
output_codes(VentureDatabase *database, gint64 org, GError **error)
{
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_TAX_CODE);
	GPtrArray *codes;
	guint i;
	venture_query_set_limit(query, 0);
	venture_query_set_organization(query, org);
	codes = venture_database_find(database, query, error);
	for (i = codes != NULL ? codes->len : 0; i > 0; i--)
	{
		gboolean recoverable = FALSE;
		g_object_get(g_ptr_array_index(codes, i - 1), "recoverable", &recoverable, NULL);
		if (recoverable)
			g_ptr_array_remove_index(codes, i - 1);
	}
	return codes;
}

/*
 * Whether a credit note's tax comes off this return, and @where it is shown.
 *
 * The pack holds the sales that name a tax code, so it can only take back
 * tax those sales put on it. A credit that names its jurisdiction is taken
 * off when that is part of the filing and one of the codes covers it: tax
 * levied by a customer's address is on sales_tax_return, not here. A credit
 * that names none is this filing's only when every code the organization
 * charges is, because then it can be nobody else's. Anything else is for
 * the preparer to decide, and is @disclosed instead of deducted.
 */
static gboolean
credit_belongs(VentureDatabase *database, GPtrArray *codes, const gchar *filed, gint64 jurisdiction_id,
	gchar **where, gboolean *disclosed, GError **error)
{
	g_autofree gchar *named = NULL;
	gboolean all = codes->len > 0, covered = FALSE;
	guint i;
	*where = NULL;
	*disclosed = FALSE;
	if (jurisdiction_id > 0)
	{
		g_autoptr(VentureEntity) record = venture_database_get(database, VENTURE_TYPE_TAX_JURISDICTION,
			jurisdiction_id, error);
		if (record == NULL && error != NULL && *error != NULL)
			return FALSE;
		if (record != NULL)
			g_object_get(record, "code", &named, NULL);
		if (named != NULL && !jurisdiction_matches(filed, named))
			return TRUE;
	}
	for (i = 0; i < codes->len; i++)
	{
		g_autofree gchar *jurisdiction = NULL;
		g_object_get(g_ptr_array_index(codes, i), "jurisdiction", &jurisdiction, NULL);
		if (venture_string_is_empty(jurisdiction) || !jurisdiction_matches(filed, jurisdiction))
			all = FALSE;
		else if (named != NULL && (jurisdiction_matches(jurisdiction, named) || jurisdiction_matches(named, jurisdiction)))
			covered = TRUE;
	}
	if (named != NULL ? covered : all)
		*where = g_strdup(named != NULL ? named : "");
	else
		*disclosed = TRUE;
	return TRUE;
}

static gboolean
us_prepare(VentureTaxFilingAdapter *self, VentureDatabase *database, VentureEntity *filing, GError **error)
{
	g_autofree gchar *country = NULL;
	g_autofree gchar *jurisdiction = NULL;
	g_autoptr(GDateTime) start = NULL;
	g_autoptr(GDateTime) end = NULL;
	g_autoptr(GHashTable) grouped = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, tax_line_free);
	g_autoptr(VentureQuery) events_query = NULL;
	g_autoptr(GPtrArray) events = NULL;
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autoptr(JsonGenerator) generator = NULL;
	g_autoptr(JsonNode) root = NULL;
	g_autoptr(GString) csv = g_string_new("code,jurisdiction,taxable,tax\n");
	g_autoptr(VentureMoney) total_taxable = NULL;
	g_autoptr(VentureMoney) total_tax = NULL;
	g_autoptr(VentureMoney) event_tax = NULL;
	g_autoptr(VentureMoney) unassigned_tax = NULL;
	g_autofree gchar *json = NULL;
	GHashTableIter iter;
	TaxLine *row;
	/* USD on purpose: a US sales-tax return is filed in dollars. */
	const gchar *currency = "USD";
	gint64 org;
	guint i;

	(void)self;
	g_object_get(filing, "country", &country, "jurisdiction", &jurisdiction,
		"period-start", &start, "period-end", &end, NULL);
	org = venture_entity_get_organization_id(filing);
	if (country == NULL || *country == '\0')
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
			"Missing country for jurisdiction %s",
			jurisdiction != NULL && *jurisdiction != '\0' ? jurisdiction : "(unnamed)");
		return FALSE;
	}
	if (g_strcmp0(country, "US") != 0)
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
			"The US sales-tax adapter cannot file jurisdiction %s",
			jurisdiction != NULL ? jurisdiction : country);
		return FALSE;
	}
	events_query = venture_query_new(VENTURE_TYPE_INVOICE_EVENT);
	if (events_query == NULL)
		return FALSE;
	venture_query_set_limit(events_query, 0);
	venture_query_set_organization(events_query, org);
	events = venture_database_find(database, events_query, error);
	if (events == NULL)
		return FALSE;
	for (i = 0; i < events->len; i++)
	{
		VentureEntity *event = g_ptr_array_index(events, i);
		g_autofree gchar *kind = NULL;
		g_autoptr(GDateTime) when = NULL;
		g_autoptr(VentureMoney) frozen = NULL;
		g_autoptr(VentureQuery) lines_query = NULL;
		g_autoptr(GPtrArray) lines = NULL;
		gint64 invoice_id = 0;
		gboolean reversal;
		guint j;
		if (venture_entity_is_deleted(event))
			continue;
		g_object_get(event, "kind", &kind, "date", &when, "invoice-id", &invoice_id,
			"tax-amount", &frozen, NULL);
		reversal = g_strcmp0(kind, "void") == 0;
		if ((g_strcmp0(kind, "issue") != 0 && !reversal) || !in_period(when, start, end))
			continue;
		/* A migrated opening invoice's tax was filed by the source system;
		 * filing it here, or unwinding it when a cutover rolls back, would
		 * double-count or refund tax that was never this system's. */
		{
			g_autoptr(VentureEntity) invoice = venture_database_get(database, VENTURE_TYPE_INVOICE, invoice_id, error);
			g_autoptr(GDateTime) opening = NULL;
			if (invoice == NULL)
				return FALSE;
			g_object_get(invoice, "opening-at", &opening, NULL);
			if (opening != NULL)
				continue;
		}
		/* A void belongs to its own event period and unwinds the frozen issue tax. */
		if (reversal && frozen != NULL)
		{
			VentureMoney *negative = venture_money_negate(frozen);
			g_clear_pointer(&frozen, venture_money_free);
			frozen = negative;
		}
		if (!add_amounts(&event_tax, frozen, currency, error))
			return FALSE;
		lines_query = venture_query_new(VENTURE_TYPE_INVOICE_LINE);
		venture_query_set_limit(lines_query, 0);
		if (!venture_query_add_filter_int(lines_query, "invoice-id", VENTURE_FILTER_OP_EQ,
			invoice_id, error))
			return FALSE;
		lines = venture_database_find(database, lines_query, error);
		if (lines == NULL)
			return FALSE;
		for (j = 0; j < lines->len; j++)
		{
			VentureEntity *line = g_ptr_array_index(lines, j);
			g_autoptr(VentureMoney) taxable = NULL;
			g_autoptr(VentureMoney) tax = NULL;
			g_autoptr(VentureEntity) code = NULL;
			g_autofree gchar *code_name = NULL;
			g_autofree gchar *code_jurisdiction = NULL;
			gboolean recoverable = FALSE;
			gint64 tax_code_id = 0;
			TaxLine *slot;
			if (venture_entity_is_deleted(line))
				continue;
			g_object_get(line, "income-amount", &taxable, "tax-amount", &tax,
				"tax-code-id", &tax_code_id, NULL);
			if (reversal)
			{
				VentureMoney *negative_taxable = taxable != NULL ? venture_money_negate(taxable) : NULL;
				VentureMoney *negative_tax = tax != NULL ? venture_money_negate(tax) : NULL;
				g_clear_pointer(&taxable, venture_money_free);
				g_clear_pointer(&tax, venture_money_free);
				taxable = negative_taxable;
				tax = negative_tax;
			}
			if (tax_code_id == 0)
				continue;
			code = venture_database_get(database, VENTURE_TYPE_TAX_CODE, tax_code_id, error);
			if (code == NULL)
				return FALSE;
			g_object_get(code, "code", &code_name, "jurisdiction", &code_jurisdiction,
				"recoverable", &recoverable, NULL);
			if (code_jurisdiction == NULL || *code_jurisdiction == '\0')
			{
				g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
					"Missing country for jurisdiction %s",
					code_name != NULL ? code_name : "(unnamed)");
				return FALSE;
			}
			if (g_strcmp0(country_of(code_jurisdiction), "US") != 0)
				continue;
			if (!jurisdiction_matches(jurisdiction, code_jurisdiction))
				continue;
			if (recoverable)
				continue;
			slot = g_hash_table_lookup(grouped, GINT_TO_POINTER((gint)tax_code_id));
			if (slot == NULL)
			{
				slot = g_new0(TaxLine, 1);
				slot->code = g_strdup(code_name);
				slot->jurisdiction = g_strdup(code_jurisdiction);
				g_hash_table_insert(grouped, GINT_TO_POINTER((gint)tax_code_id), slot);
			}
			if (!add_amounts(&slot->taxable, taxable, currency, error) ||
				!add_amounts(&slot->tax, tax, currency, error) ||
				!add_amounts(&total_taxable, taxable, currency, error) ||
				!add_amounts(&total_tax, tax, currency, error))
				return FALSE;
		}
	}
	/* Tax handed back by a credit note is not owed: it comes off in the
	 * period of the note, as a void does in its own. */
	if (venture_entity_registry_is_type_enabled(venture_entity_registry_get_default(), "customer_credit"))
	{
		g_autoptr(VentureQuery) credit_query = venture_query_new(VENTURE_TYPE_CUSTOMER_CREDIT);
		g_autoptr(GPtrArray) credits = NULL;
		g_autoptr(GPtrArray) codes = output_codes(database, org, error);
		if (codes == NULL)
			return FALSE;
		venture_query_set_limit(credit_query, 0);
		/* A deleted note is still in the ledger, as on tax_liability. */
		venture_query_set_include_deleted(credit_query, TRUE);
		venture_query_set_organization(credit_query, org);
		if (!venture_query_add_filter_string(credit_query, "kind", VENTURE_FILTER_OP_EQ, "credit_note", error))
			return FALSE;
		credits = venture_database_find(database, credit_query, error);
		if (credits == NULL)
			return FALSE;
		for (i = 0; i < credits->len; i++)
		{
			VentureEntity *credit = g_ptr_array_index(credits, i);
			g_autoptr(GDateTime) when = NULL;
			g_autoptr(GDateTime) opening = NULL;
			g_autoptr(VentureMoney) amount = NULL;
			g_autoptr(VentureMoney) tax = NULL;
			g_autoptr(VentureMoney) net = NULL;
			g_autoptr(VentureMoney) less_tax = NULL;
			g_autofree gchar *where = NULL;
			gboolean disclosed = FALSE;
			gint64 jurisdiction_id = 0;
			gint key;
			TaxLine *slot;
			g_object_get(credit, "date", &when, "opening-at", &opening, "amount", &amount,
				"tax-amount", &tax, "tax-jurisdiction-id", &jurisdiction_id, NULL);
			if (tax == NULL || amount == NULL || venture_money_is_zero(tax) || opening != NULL ||
				!in_period(when, start, end))
				continue;
			if (!credit_belongs(database, codes, jurisdiction, jurisdiction_id, &where, &disclosed, error))
				return FALSE;
			if (disclosed && !add_amounts(&unassigned_tax, tax, currency, error))
				return FALSE;
			if (where == NULL)
				continue;
			net = venture_money_subtract(tax, amount, error);
			less_tax = venture_money_negate(tax);
			if (net == NULL || less_tax == NULL)
				return FALSE;
			/* Below zero, so never a tax code's row. */
			key = -1 - (gint)jurisdiction_id;
			slot = g_hash_table_lookup(grouped, GINT_TO_POINTER(key));
			if (slot == NULL)
			{
				slot = g_new0(TaxLine, 1);
				slot->code = g_strdup("credit notes");
				slot->jurisdiction = g_strdup(where);
				g_hash_table_insert(grouped, GINT_TO_POINTER(key), slot);
			}
			if (!add_amounts(&slot->taxable, net, currency, error) ||
				!add_amounts(&slot->tax, less_tax, currency, error) ||
				!add_amounts(&total_taxable, net, currency, error) ||
				!add_amounts(&total_tax, less_tax, currency, error))
				return FALSE;
		}
	}
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "rule_id");
	json_builder_add_string_value(builder, "us-sales-tax:1");
	json_builder_set_member_name(builder, "country");
	json_builder_add_string_value(builder, country);
	json_builder_set_member_name(builder, "jurisdiction");
	json_builder_add_string_value(builder, jurisdiction != NULL ? jurisdiction : country);
	json_builder_set_member_name(builder, "lines");
	json_builder_begin_array(builder);
	g_hash_table_iter_init(&iter, grouped);
	while (g_hash_table_iter_next(&iter, NULL, (gpointer *)&row))
	{
		g_autofree gchar *taxable_text = row->taxable != NULL ? venture_money_to_string(row->taxable) : g_strdup("0 USD");
		g_autofree gchar *tax_text = row->tax != NULL ? venture_money_to_string(row->tax) : g_strdup("0 USD");
		json_builder_begin_object(builder);
		json_builder_set_member_name(builder, "code");
		json_builder_add_string_value(builder, row->code);
		json_builder_set_member_name(builder, "jurisdiction");
		json_builder_add_string_value(builder, row->jurisdiction);
		json_builder_set_member_name(builder, "taxable");
		json_builder_add_string_value(builder, taxable_text);
		json_builder_set_member_name(builder, "tax");
		json_builder_add_string_value(builder, tax_text);
		json_builder_end_object(builder);
		g_string_append_printf(csv, "%s,%s,%s,%s\n", row->code, row->jurisdiction, taxable_text, tax_text);
	}
	json_builder_end_array(builder);
	{
		g_autofree gchar *taxable_total = total_taxable != NULL ? venture_money_to_string(total_taxable) : g_strdup("0 USD");
		g_autofree gchar *tax_total = total_tax != NULL ? venture_money_to_string(total_tax) : g_strdup("0 USD");
		json_builder_set_member_name(builder, "taxable");
		json_builder_add_string_value(builder, taxable_total);
		json_builder_set_member_name(builder, "tax");
		json_builder_add_string_value(builder, tax_total);
	}
	if (event_tax != NULL)
	{
		g_autofree gchar *frozen = venture_money_to_string(event_tax);
		json_builder_set_member_name(builder, "invoice_event_tax");
		json_builder_add_string_value(builder, frozen);
	}
	/* Credited tax this pack could not place: not deducted above. */
	if (unassigned_tax != NULL)
	{
		g_autofree gchar *undecided = venture_money_to_string(unassigned_tax);
		json_builder_set_member_name(builder, "unassigned_credit_tax");
		json_builder_add_string_value(builder, undecided);
	}
	json_builder_end_object(builder);
	root = json_builder_get_root(builder);
	generator = json_generator_new();
	json_generator_set_root(generator, root);
	json = json_generator_to_data(generator, NULL);
	g_object_set(filing, "json-pack", json, "csv-pack", csv->str, "rule-id", "us-sales-tax:1",
		"adapter", "US", "taxable", total_taxable, "tax", total_tax, "currency", currency, NULL);
	return TRUE;
}

G_DECLARE_FINAL_TYPE(VentureUsSalesTaxAdapter, venture_us_sales_tax_adapter,
	VENTURE, US_SALES_TAX_ADAPTER, GObject)
struct _VentureUsSalesTaxAdapter { GObject parent_instance; };
static void us_iface_init(VentureTaxFilingAdapterInterface *iface);
G_DEFINE_FINAL_TYPE_WITH_CODE(VentureUsSalesTaxAdapter, venture_us_sales_tax_adapter, G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(VENTURE_TYPE_TAX_FILING_ADAPTER, us_iface_init))
static void venture_us_sales_tax_adapter_init(VentureUsSalesTaxAdapter *self) { (void)self; }
static void venture_us_sales_tax_adapter_class_init(VentureUsSalesTaxAdapterClass *klass) { (void)klass; }
static const gchar *us_name(VentureTaxFilingAdapter *self) { (void)self; return "US"; }
static const gchar *us_rule(VentureTaxFilingAdapter *self) { (void)self; return "us-sales-tax:1"; }
static const gchar *us_country(VentureTaxFilingAdapter *self) { (void)self; return "US"; }
static void
us_iface_init(VentureTaxFilingAdapterInterface *iface)
{
	iface->get_name = us_name;
	iface->get_rule_id = us_rule;
	iface->get_country = us_country;
	iface->prepare = us_prepare;
}

VentureTaxFilingAdapter *
venture_us_sales_tax_adapter_new(void)
{
	return g_object_new(venture_us_sales_tax_adapter_get_type(), NULL);
}
