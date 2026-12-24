/*
 * venture-query.c - Safe, composable record queries
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The invariant this file maintains: no caller-supplied string ever reaches
 * the compiled SQL as text. Field names are resolved against the record
 * type's real properties and then quoted by the schema layer; operators come
 * from a closed enumeration and map to fixed fragments; values are always
 * bound parameters. Anything that fails to resolve is an error, never a
 * pass-through.
 */

#include "venture.h"

#include <math.h>
#include <string.h>

/*
 * One filter.
 *
 * @as_read: compare the value a record reads back as, not the stored
 *   column (venture_query_add_filter_as_read())
 * @read_default: (nullable): for @as_read, what a NULL column reads as,
 *   in operand text; NULL when it reads NULL, in which case the filter is
 *   the ordinary one
 * @default_passes: for @as_read with a @read_default, whether that value
 *   passes the filter, decided once when the filter is added
 * @amount_column: (nullable): for a currency filter as read, the money's
 *   amount column (a NULL amount is a NULL money, with no currency)
 */
typedef struct
{
	gchar		*column;
	GType		 value_type;
	VentureFilterOp	 op;
	GPtrArray	*values;
	gboolean	 as_read;
	gchar		*read_default;
	gboolean	 default_passes;
	gchar		*amount_column;
} VentureQueryFilterEntry;

typedef struct
{
	gchar			*column;
	VentureSortDirection	 direction;
} VentureQueryOrderEntry;

struct _VentureQuery
{
	GObject parent_instance;

	GType		 entity_type;
	GPtrArray	*filters;
	GPtrArray	*orders;
	gchar		*search;
	guint		 limit;
	guint		 offset;
	gint64		 organization_id;

	/*
	 * Additional organisations to include alongside organization_id.
	 * Entities nest -- a business may hold sub-entities -- and looking at
	 * a parent means looking at everything beneath it.
	 */
	GArray		*organization_tree;
	gboolean	 include_deleted;
	GDateTime	*as_of;
};

G_DEFINE_FINAL_TYPE(VentureQuery, venture_query, G_TYPE_OBJECT)

static void
venture_query_filter_entry_free(gpointer data)
{
	VentureQueryFilterEntry *entry;

	entry = data;

	g_free(entry->column);
	g_clear_pointer(&entry->values, g_ptr_array_unref);
	g_free(entry->read_default);
	g_free(entry->amount_column);
	g_free(entry);
}

static void
venture_query_order_entry_free(gpointer data)
{
	VentureQueryOrderEntry *entry;

	entry = data;

	g_free(entry->column);
	g_free(entry);
}

static void
venture_query_finalize(GObject *object)
{
	VentureQuery *self;

	self = VENTURE_QUERY(object);

	g_clear_pointer(&self->filters, g_ptr_array_unref);
	g_clear_pointer(&self->orders, g_ptr_array_unref);
	g_clear_pointer(&self->organization_tree, g_array_unref);
	g_clear_pointer(&self->search, g_free);
	g_clear_pointer(&self->as_of, g_date_time_unref);

	G_OBJECT_CLASS(venture_query_parent_class)->finalize(object);
}

static void
query_get_property(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
	if (1 == id) g_value_set_boxed(value, VENTURE_QUERY(object)->as_of);
	else G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
}

static void
query_set_property(GObject *object, guint id, const GValue *value, GParamSpec *pspec)
{
	VentureQuery *self = VENTURE_QUERY(object);
	if (1 == id)
	{
		g_clear_pointer(&self->as_of, g_date_time_unref);
		self->as_of = g_value_dup_boxed(value);
	}
	else G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
}

void venture_query_set_as_of(VentureQuery *self, GDateTime *as_of)
{ g_object_set(self, "as-of", as_of, NULL); }

static void
venture_query_class_init(VentureQueryClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = venture_query_finalize;
	G_OBJECT_CLASS(klass)->get_property = query_get_property;
	G_OBJECT_CLASS(klass)->set_property = query_set_property;
	g_object_class_install_property(G_OBJECT_CLASS(klass), 1,
		g_param_spec_boxed("as-of", "As of", "Historical soft-deletion cutoff",
			G_TYPE_DATE_TIME, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
}

static void
venture_query_init(VentureQuery *self)
{
	self->filters = g_ptr_array_new_with_free_func(
		venture_query_filter_entry_free);
	self->orders = g_ptr_array_new_with_free_func(
		venture_query_order_entry_free);
	self->include_deleted = FALSE;
}

VentureQuery *
venture_query_new(GType entity_type)
{
	VentureQuery *self;

	g_return_val_if_fail(g_type_is_a(entity_type, VENTURE_TYPE_ENTITY), NULL);

	self = g_object_new(VENTURE_TYPE_QUERY, NULL);
	self->entity_type = entity_type;

	return self;
}

/*
 * Every member is copied, the filter operands too, so a caller may narrow
 * the copy (the access policy adds its organization bound) without the
 * query it was handed changing underneath whoever owns that one.
 */
VentureQuery *
venture_query_copy(VentureQuery *self)
{
	VentureQuery *copy;
	guint i;

	g_return_val_if_fail(VENTURE_IS_QUERY(self), NULL);

	copy = venture_query_new(self->entity_type);

	for (i = 0; i < self->filters->len; i++)
	{
		const VentureQueryFilterEntry *entry = g_ptr_array_index(self->filters, i);
		VentureQueryFilterEntry *dup = g_new0(VentureQueryFilterEntry, 1);
		guint j;

		dup->column = g_strdup(entry->column);
		dup->value_type = entry->value_type;
		dup->op = entry->op;
		dup->as_read = entry->as_read;
		dup->read_default = g_strdup(entry->read_default);
		dup->default_passes = entry->default_passes;
		dup->amount_column = g_strdup(entry->amount_column);
		if (NULL != entry->values)
		{
			dup->values = g_ptr_array_new_with_free_func(g_free);
			for (j = 0; j < entry->values->len; j++)
				g_ptr_array_add(dup->values,
					g_strdup(g_ptr_array_index(entry->values, j)));
		}
		g_ptr_array_add(copy->filters, dup);
	}

	for (i = 0; i < self->orders->len; i++)
	{
		const VentureQueryOrderEntry *entry = g_ptr_array_index(self->orders, i);
		VentureQueryOrderEntry *dup = g_new0(VentureQueryOrderEntry, 1);

		dup->column = g_strdup(entry->column);
		dup->direction = entry->direction;
		g_ptr_array_add(copy->orders, dup);
	}

	copy->search = g_strdup(self->search);
	copy->limit = self->limit;
	copy->offset = self->offset;
	copy->organization_id = self->organization_id;
	if (NULL != self->organization_tree)
	{
		copy->organization_tree = g_array_sized_new(FALSE, FALSE, sizeof(gint64),
			self->organization_tree->len);
		g_array_append_vals(copy->organization_tree,
			self->organization_tree->data, self->organization_tree->len);
	}
	copy->include_deleted = self->include_deleted;
	if (NULL != self->as_of)
		copy->as_of = g_date_time_ref(self->as_of);

	return copy;
}

VentureQuery *
venture_query_new_for_name(
	VentureEntityRegistry	 *registry,
	const gchar		 *entity_name,
	GError			**error
){
	GType entity_type;

	g_return_val_if_fail(VENTURE_IS_ENTITY_REGISTRY(registry), NULL);
	g_return_val_if_fail(NULL != entity_name, NULL);

	entity_type = venture_entity_registry_lookup(registry, entity_name);

	if (G_TYPE_INVALID == entity_type)
	{
		g_auto(GStrv) known = NULL;
		g_autofree gchar *list = NULL;

		known = venture_entity_registry_list_names(registry);
		list = g_strjoinv(", ", known);

		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND,
		            "There is no record type called \"%s\". Known types: %s",
		            entity_name, list);
		return NULL;
	}

	return venture_query_new(entity_type);
}

GType
venture_query_get_entity_type(VentureQuery *self)
{
	g_return_val_if_fail(VENTURE_IS_QUERY(self), G_TYPE_INVALID);

	return self->entity_type;
}

/* --- Field resolution ---------------------------------------------------- */

/*
 * Resolves a caller-supplied field name to a real column.
 *
 * This is the gate. A name that does not correspond to a property of the
 * record type is rejected outright, which is what stops a REST parameter or
 * an AI-invented field from becoming SQL text. Both spellings are accepted
 * because callers arrive holding either.
 */
static gboolean
venture_query_resolve_field(
	VentureQuery	 *self,
	const gchar	 *field,
	gchar		**out_column,
	GType		 *out_value_type,
	GError		**error
){
	g_autoptr(VentureEntityClass) klass = NULL;
	g_autofree gchar *property_name = NULL;
	GParamSpec *pspec;

	property_name = venture_entity_column_to_property(field);
	klass = g_type_class_ref(self->entity_type);

	pspec = g_object_class_find_property(G_OBJECT_CLASS(klass), property_name);

	if (NULL == pspec)
	{
		g_autoptr(VentureEntity) prototype = NULL;
		g_auto(GStrv) columns = NULL;
		g_autofree gchar *list = NULL;

		prototype = g_object_new(self->entity_type, NULL);
		columns = venture_schema_get_columns(self->entity_type);
		list = g_strjoinv(", ", columns);

		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		            "%s has no field \"%s\". Available fields: %s",
		            venture_entity_get_entity_name(prototype), field, list);
		return FALSE;
	}

	/* A money property is three columns; filtering and sorting act on the
	 * amount, which is the only one an ordering or comparison means. */
	if (VENTURE_TYPE_MONEY == pspec->value_type)
	{
		g_autofree gchar *base = NULL;

		base = venture_entity_property_to_column(pspec->name);
		*out_column = g_strconcat(base,
			VENTURE_SCHEMA_MONEY_AMOUNT_SUFFIX, NULL);
		*out_value_type = G_TYPE_INT64;

		return TRUE;
	}

	*out_column = venture_entity_property_to_column(pspec->name);
	*out_value_type = pspec->value_type;

	return TRUE;
}

gboolean
venture_query_check_caller_field(
	VentureQuery	 *self,
	const gchar	 *field,
	GError		**error
){
	g_autoptr(VentureEntityClass) klass = NULL;
	g_autoptr(VentureEntity) prototype = NULL;
	g_autofree gchar *property_name = NULL;
	GParamSpec *pspec;

	g_return_val_if_fail(VENTURE_IS_QUERY(self), FALSE);
	g_return_val_if_fail(NULL != field, FALSE);

	property_name = venture_entity_column_to_property(field);
	klass = g_type_class_ref(self->entity_type);
	pspec = g_object_class_find_property(G_OBJECT_CLASS(klass), property_name);

	/* An unknown name is refused where it is resolved, which can list the
	 * fields there are. */
	if ((NULL == pspec) ||
	    (0 == (venture_entity_class_get_column_flags(klass, pspec->name) &
	           VENTURE_COLUMN_FLAG_SENSITIVE)))
		return TRUE;

	/* Before the operand is looked at and before any row is read, so the
	 * refusal is the same whatever is stored. */
	prototype = g_object_new(self->entity_type, NULL);
	g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED,
	            "%s.%s is sensitive: it cannot be filtered or sorted on",
	            venture_entity_get_entity_name(prototype), field);
	return FALSE;
}

/* --- Filters ------------------------------------------------------------- */

gboolean
venture_query_add_filter(
	VentureQuery	 *self,
	const gchar	 *field,
	VentureFilterOp	  op,
	GPtrArray	 *values,
	GError		**error
){
	VentureQueryFilterEntry *entry;
	g_autofree gchar *column = NULL;
	GType value_type;
	guint arity;
	guint supplied;

	g_return_val_if_fail(VENTURE_IS_QUERY(self), FALSE);
	g_return_val_if_fail(NULL != field, FALSE);

	if (!venture_query_resolve_field(self, field, &column, &value_type, error))
		return FALSE;

	arity = venture_filter_op_arity(op);
	supplied = (NULL != values) ? values->len : 0;

	/* Checked here so a mistake surfaces as a clear message rather than a
	 * SQL syntax error from three layers down. IN takes a list, so any
	 * non-zero count is fine for it. */
	if ((VENTURE_FILTER_OP_IN != op) && (VENTURE_FILTER_OP_NOT_IN != op) &&
	    (supplied != arity))
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		            "The \"%s\" comparison on %s takes %u value%s, not %u",
		            venture_enum_to_nick(VENTURE_TYPE_FILTER_OP, (gint)op),
		            field, arity, (1 == arity) ? "" : "s", supplied);
		return FALSE;
	}

	if (((VENTURE_FILTER_OP_IN == op) || (VENTURE_FILTER_OP_NOT_IN == op)) &&
	    (0 == supplied))
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		            "The \"%s\" comparison on %s needs at least one value",
		            venture_enum_to_nick(VENTURE_TYPE_FILTER_OP, (gint)op),
		            field);
		return FALSE;
	}

	entry = g_new0(VentureQueryFilterEntry, 1);
	entry->column = g_steal_pointer(&column);
	entry->value_type = value_type;
	entry->op = op;
	entry->values = g_ptr_array_new_with_free_func(g_free);

	if (NULL != values)
	{
		guint i;

		for (i = 0; i < values->len; i++)
		{
			g_ptr_array_add(entry->values,
			                g_strdup(g_ptr_array_index(values, i)));
		}
	}

	g_ptr_array_add(self->filters, entry);

	return TRUE;
}

gboolean
venture_query_add_filter_string(
	VentureQuery	 *self,
	const gchar	 *field,
	VentureFilterOp	  op,
	const gchar	 *value,
	GError		**error
){
	g_autoptr(GPtrArray) values = NULL;

	values = g_ptr_array_new();

	if (NULL != value)
		g_ptr_array_add(values, (gpointer)value);

	return venture_query_add_filter(self, field, op, values, error);
}

gboolean
venture_query_add_money_currency(
	VentureQuery *self,
	const gchar *field,
	const gchar *currency,
	GError **error
){
	g_autoptr(VentureEntityClass) klass = NULL;
	g_autofree gchar *property = NULL, *column = NULL;
	GParamSpec *pspec;
	VentureQueryFilterEntry *entry;

	g_return_val_if_fail(VENTURE_IS_QUERY(self), FALSE);
	g_return_val_if_fail(field != NULL, FALSE);
	g_return_val_if_fail(currency != NULL, FALSE);

	property = venture_entity_column_to_property(field);
	klass = g_type_class_ref(self->entity_type);
	pspec = g_object_class_find_property(G_OBJECT_CLASS(klass), property);
	if (pspec == NULL || pspec->value_type != VENTURE_TYPE_MONEY)
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
			"Currency filtering requires a money field: %s", field);
		return FALSE;
	}
	column = venture_entity_property_to_column(pspec->name);
	entry = g_new0(VentureQueryFilterEntry, 1);
	entry->column = g_strconcat(column, VENTURE_SCHEMA_MONEY_CURRENCY_SUFFIX, NULL);
	entry->value_type = G_TYPE_STRING;
	entry->op = VENTURE_FILTER_OP_EQ;
	entry->values = g_ptr_array_new_with_free_func(g_free);
	g_ptr_array_add(entry->values, g_strdup(currency));
	g_ptr_array_add(self->filters, entry);
	return TRUE;
}

gboolean
venture_query_add_filter_int(
	VentureQuery	 *self,
	const gchar	 *field,
	VentureFilterOp	  op,
	gint64		  value,
	GError		**error
){
	g_autofree gchar *text = NULL;
	g_autofree gchar *column = NULL;
	GType value_type;

	g_return_val_if_fail(VENTURE_IS_QUERY(self), FALSE);
	g_return_val_if_fail(NULL != field, FALSE);

	if (!venture_query_resolve_field(self, field, &column, &value_type, error))
		return FALSE;

	/*
	 * An enum column stores its nick, so an ordinal has to become one
	 * here rather than be printed as a number.
	 *
	 * This function is a convenience wrapper that formatted the integer
	 * and handed it to the string filter, which meant asking the database
	 * whether the text 'todo' equals 1. That is not an error and not a
	 * crash -- it is a valid comparison that never matches, so a counter
	 * built on it reads zero for ever. The dashboard's five open-ticket
	 * figures did exactly that on every install, and "nothing open" is
	 * indistinguishable from a quiet week.
	 *
	 * Translating rather than refusing, because refusing does not
	 * actually help: every caller of this writes `if (!add_filter_int(...))
	 * continue;`, so a returned error is swallowed and the count is still
	 * zero. The caller should not have to know the storage encoding of a
	 * column it named by property.
	 */
	if (G_TYPE_IS_ENUM(value_type))
	{
		g_autoptr(GEnumClass) enum_class = NULL;
		GEnumValue *entry;

		enum_class = g_type_class_ref(value_type);
		entry = g_enum_get_value(enum_class, (gint)value);

		/* An ordinal with no matching member is a genuine mistake and
		 * says so, rather than silently filtering on a number. */
		if (NULL == entry)
		{
			g_set_error(error, VENTURE_ERROR,
			            VENTURE_ERROR_INVALID_ARGUMENT,
			            "%" G_GINT64_FORMAT " is not a valid %s for "
			            "\"%s\"", value, g_type_name(value_type),
			            field);
			return FALSE;
		}

		return venture_query_add_filter_string(self, field, op,
		                                       entry->value_nick, error);
	}

	text = g_strdup_printf("%" G_GINT64_FORMAT, value);

	return venture_query_add_filter_string(self, field, op, text, error);
}

/* --- Filters on the value as read ---------------------------------------- */

/* What a boolean operand's text means, as it is bound. */
static gboolean
venture_query_text_is_true(const gchar *text)
{
	return (0 == g_ascii_strcasecmp(text, "true")) ||
	       (0 == g_strcmp0(text, "1")) ||
	       (0 == g_ascii_strcasecmp(text, "yes"));
}

/*
 * @value as the operand text a filter on its column would carry
 * (venture_query_bind_value() binds it back): NULL for a NULL value. A
 * money value stands for its amount column, which is what a filter on a
 * money field compares. *out_known is FALSE for a value that is not NULL
 * and that no operand stands for: a time, a list, any other boxed value,
 * an unsigned or flags property (none of which a filter binds as such).
 */
static gchar *
venture_query_value_text(
	const GValue	*value,
	gboolean	*out_known
){
	GType value_type;

	value_type = G_VALUE_TYPE(value);
	*out_known = TRUE;

	if (G_TYPE_STRING == value_type)
		return g_value_dup_string(value);

	if (G_TYPE_BOOLEAN == value_type)
		return g_strdup(g_value_get_boolean(value) ? "true" : "false");

	if (G_TYPE_INT == value_type)
		return g_strdup_printf("%d", g_value_get_int(value));

	if (G_TYPE_INT64 == value_type)
		return g_strdup_printf("%" G_GINT64_FORMAT, g_value_get_int64(value));

	if (G_TYPE_DOUBLE == value_type)
	{
		gchar buffer[G_ASCII_DTOSTR_BUF_SIZE];

		return g_strdup(g_ascii_dtostr(buffer, sizeof buffer, g_value_get_double(value)));
	}

	/* The nick the serialiser writes; an ordinal with no member reads
	 * as JSON null (venture_json_node_from_value()), so as NULL here. */
	if (G_TYPE_IS_ENUM(value_type))
		return g_strdup(venture_enum_to_nick(value_type, g_value_get_enum(value)));

	if (VENTURE_TYPE_MONEY == value_type)
	{
		const VentureMoney *money;

		money = g_value_get_boxed(value);

		if (NULL == money)
			return NULL;

		return g_strdup_printf("%" G_GINT64_FORMAT, venture_money_get_amount(money));
	}

	if (G_TYPE_IS_BOXED(value_type) && (NULL == g_value_get_boxed(value)))
		return NULL;

	*out_known = FALSE;
	return NULL;
}

/*
 * How operand text @a orders against @b for a column of @value_type, the
 * way the database orders the bound values: *out_order is negative, zero
 * or positive. Numbers and booleans compare as numbers; text compares
 * only for equality (both backends compare = byte for byte, but order by
 * collation), so FALSE for an @ordering question on text.
 */
static gboolean
venture_query_compare_operands(
	GType		 value_type,
	const gchar	*a,
	const gchar	*b,
	gboolean	 ordering,
	gint		*out_order
){
	if ((G_TYPE_INT64 == value_type) || (G_TYPE_INT == value_type))
	{
		gint64 x = g_ascii_strtoll(a, NULL, 10);
		gint64 y = g_ascii_strtoll(b, NULL, 10);

		*out_order = (x < y) ? -1 : ((x > y) ? 1 : 0);
		return TRUE;
	}

	if (G_TYPE_DOUBLE == value_type)
	{
		gdouble x = g_ascii_strtod(a, NULL);
		gdouble y = g_ascii_strtod(b, NULL);

		if (isnan(x) || isnan(y))
			return FALSE;

		*out_order = (x < y) ? -1 : ((x > y) ? 1 : 0);
		return TRUE;
	}

	if (G_TYPE_BOOLEAN == value_type)
	{
		gint x = venture_query_text_is_true(a) ? 1 : 0;
		gint y = venture_query_text_is_true(b) ? 1 : 0;

		*out_order = x - y;
		return TRUE;
	}

	if (ordering)
		return FALSE;

	*out_order = (0 == g_strcmp0(a, b)) ? 0 : 1;
	return TRUE;
}

/*
 * Whether a row whose column is NULL, and so reads as @entry's
 * read_default, passes @entry. FALSE when that is not decidable the way
 * the database would decide it for a stored value: LIKE, an ordering of
 * text, a missing operand, or an empty text operand (which the stored
 * filter takes to mean "NULL or blank", a different question).
 */
static gboolean
venture_query_default_passes(
	const VentureQueryFilterEntry	*entry,
	gboolean			*out_passes
){
	const gchar *value;
	const gchar *operand;
	gboolean found;
	gint order = 0;
	gint high = 0;
	guint i;

	value = entry->read_default;
	operand = (entry->values->len > 0) ? g_ptr_array_index(entry->values, 0) : NULL;

	switch (entry->op)
	{
	case VENTURE_FILTER_OP_IS_NULL:
		*out_passes = FALSE;
		return TRUE;

	case VENTURE_FILTER_OP_NOT_NULL:
		*out_passes = TRUE;
		return TRUE;

	case VENTURE_FILTER_OP_EQ:
	case VENTURE_FILTER_OP_NE:
		if ((NULL == operand) ||
		    ((G_TYPE_STRING == entry->value_type) && ('\0' == operand[0])) ||
		    !venture_query_compare_operands(entry->value_type, value, operand, FALSE, &order))
			return FALSE;
		*out_passes = (VENTURE_FILTER_OP_EQ == entry->op) ? (0 == order) : (0 != order);
		return TRUE;

	case VENTURE_FILTER_OP_LT:
	case VENTURE_FILTER_OP_LTE:
	case VENTURE_FILTER_OP_GT:
	case VENTURE_FILTER_OP_GTE:
		if ((NULL == operand) ||
		    !venture_query_compare_operands(entry->value_type, value, operand, TRUE, &order))
			return FALSE;
		switch (entry->op)
		{
		case VENTURE_FILTER_OP_LT:  *out_passes = (order < 0); break;
		case VENTURE_FILTER_OP_LTE: *out_passes = (order <= 0); break;
		case VENTURE_FILTER_OP_GT:  *out_passes = (order > 0); break;
		default:                    *out_passes = (order >= 0); break;
		}
		return TRUE;

	case VENTURE_FILTER_OP_BETWEEN:
		if ((entry->values->len < 2) ||
		    !venture_query_compare_operands(entry->value_type, value,
		        g_ptr_array_index(entry->values, 0), TRUE, &order) ||
		    !venture_query_compare_operands(entry->value_type, value,
		        g_ptr_array_index(entry->values, 1), TRUE, &high))
			return FALSE;
		*out_passes = (order >= 0) && (high <= 0);
		return TRUE;

	case VENTURE_FILTER_OP_IN:
	case VENTURE_FILTER_OP_NOT_IN:
		found = FALSE;
		for (i = 0; i < entry->values->len; i++)
		{
			const gchar *item = g_ptr_array_index(entry->values, i);

			if ((NULL == item) ||
			    !venture_query_compare_operands(entry->value_type, value, item, FALSE, &order))
				return FALSE;
			if (0 == order)
				found = TRUE;
		}
		*out_passes = (VENTURE_FILTER_OP_IN == entry->op) ? found : !found;
		return TRUE;

	default:
		return FALSE;
	}
}

/*
 * The single source of truth for what a NULL column reads as: the value
 * of @pspec on a record of @entity_type that nothing was loaded into.
 *
 * That is exactly what a NULL column leaves behind:
 * venture_database_find() makes each record with g_object_new() and
 * venture_schema_populate_property() returns without setting a property
 * whose column is NULL. It is not taken from the GParamSpec default: an
 * unset declared field reads its GType's zero value whatever that says
 * (venture_entity_get_property() leaves the reset GValue alone), so
 * ticket.priority reads "low", the enum's zero member; nor from a field
 * spec's `default`, which only seeds new forms. Reading it through
 * g_object_get_property() is what the list API's JSON, and so LQL, does.
 *
 * Two records are made and compared, so a value made fresh on each read
 * (a generated uuid) is caught as not fixed; a time is never taken as
 * fixed, since two records made within one clock tick would agree.
 *
 * The identity spine's time stamps are the one exception: created-at and
 * updated-at are declared on #VentureEntity, so they are in every table's
 * CREATE TABLE rather than added by a later migration, and every save
 * writes them. Their column never holds the legacy NULL this guards
 * against, so they compare as stored (*@out_text is left %NULL), although
 * a fresh record stamps them with the current time.
 */
static gboolean
venture_query_read_default(
	GType		  entity_type,
	GParamSpec	 *pspec,
	gchar		**out_text,
	GError		**error
){
	g_autoptr(GObject) first = NULL;
	g_autoptr(GObject) second = NULL;
	g_auto(GValue) first_value = G_VALUE_INIT;
	g_auto(GValue) second_value = G_VALUE_INIT;
	g_autofree gchar *first_text = NULL;
	g_autofree gchar *second_text = NULL;
	gboolean first_known;
	gboolean second_known;

	/* The spine's stamps: see above. */
	if ((VENTURE_TYPE_ENTITY == pspec->owner_type) &&
	    (G_TYPE_DATE_TIME == pspec->value_type))
		return TRUE;

	first = g_object_new(entity_type, NULL);
	second = g_object_new(entity_type, NULL);

	g_value_init(&first_value, pspec->value_type);
	g_value_init(&second_value, pspec->value_type);
	g_object_get_property(first, pspec->name, &first_value);
	g_object_get_property(second, pspec->name, &second_value);

	first_text = venture_query_value_text(&first_value, &first_known);
	second_text = venture_query_value_text(&second_value, &second_known);

	if (!first_known || !second_known || (0 != g_strcmp0(first_text, second_text)))
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		            "\"%s\" has no fixed value when its column is NULL, so the "
		            "database cannot filter it as it reads", pspec->name);
		return FALSE;
	}

	*out_text = g_steal_pointer(&first_text);
	return TRUE;
}

/*
 * venture_query_add_filter_as_read() and, with @or_stored, the ?field=
 * list filters' variant of it (venture_query_apply_query_string_as_read()).
 *
 * The two differ only where the database cannot answer the question as
 * read -- no fixed value for a NULL column, or an operator whose outcome
 * for that value is not decidable here (LIKE, an ordering of text, an
 * empty-text match). Without @or_stored that is a refusal, and nothing is
 * added: LQL then evaluates the condition itself. A URL filter has no one
 * to hand it to, and refusing would turn a link that has always worked
 * into an error, so with @or_stored the filter stays the stored-column
 * comparison venture_query_add_filter() writes -- what it always was.
 *
 * A field or operand count venture_query_add_filter() refuses is an error
 * either way.
 */
static gboolean
venture_query_add_filter_as_read_real(
	VentureQuery	 *self,
	const gchar	 *field,
	VentureFilterOp	  op,
	GPtrArray	 *values,
	gboolean	  or_stored,
	GError		**error
){
	g_autoptr(VentureEntityClass) klass = NULL;
	g_autofree gchar *property_name = NULL;
	g_autofree gchar *read_default = NULL;
	g_autoptr(GError) undecidable = NULL;
	VentureQueryFilterEntry *entry;
	GParamSpec *pspec;

	/* The field and the operand count are checked by the ordinary path;
	 * a field it accepted is a property of the type. */
	if (!venture_query_add_filter(self, field, op, values, error))
		return FALSE;

	entry = g_ptr_array_index(self->filters, self->filters->len - 1);
	entry->as_read = TRUE;

	property_name = venture_entity_column_to_property(field);
	klass = g_type_class_ref(self->entity_type);
	pspec = g_object_class_find_property(G_OBJECT_CLASS(klass), property_name);

	/*
	 * The identity spine -- VentureEntity's own id, uuid, organization_id,
	 * created_at, updated_at, deleted_at, version -- is in every table's
	 * CREATE TABLE and has been since the first commit (6b6bf63b), and
	 * every save writes it, so none of it is ever a column added under
	 * older rows: the stored filter means what the record reads. It has
	 * to be said rather than worked out, because created_at and
	 * updated_at start as the time the record is made, which no filter
	 * could match and would refuse every "Created this week" chip.
	 */
	if ((NULL != pspec) && (VENTURE_TYPE_ENTITY == pspec->owner_type))
		return TRUE;

	if (NULL == pspec)
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		            "No field \"%s\"", field);
		g_ptr_array_remove_index(self->filters, self->filters->len - 1);
		return FALSE;
	}

	if (!venture_query_read_default(self->entity_type, pspec, &read_default, &undecidable))
		goto not_as_read;

	/* A NULL column that reads NULL: the stored filter means the same. */
	if (NULL == read_default)
		return TRUE;

	entry->read_default = g_steal_pointer(&read_default);

	if (!venture_query_default_passes(entry, &entry->default_passes))
	{
		g_set_error(&undecidable, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		            "The \"%s\" comparison on %s cannot be answered by the database "
		            "for rows where it is NULL, which read as %s",
		            venture_enum_to_nick(VENTURE_TYPE_FILTER_OP, (gint)op),
		            field, entry->read_default);
		goto not_as_read;
	}

	return TRUE;

not_as_read:
	/* The URL filters keep the stored comparison (see above). */
	if (or_stored)
	{
		g_clear_pointer(&entry->read_default, g_free);
		entry->as_read = FALSE;
		entry->default_passes = FALSE;
		return TRUE;
	}

	g_propagate_error(error, g_steal_pointer(&undecidable));
	g_ptr_array_remove_index(self->filters, self->filters->len - 1);
	return FALSE;
}

gboolean
venture_query_add_filter_as_read(
	VentureQuery	 *self,
	const gchar	 *field,
	VentureFilterOp	  op,
	GPtrArray	 *values,
	GError		**error
){
	g_return_val_if_fail(VENTURE_IS_QUERY(self), FALSE);
	g_return_val_if_fail(NULL != field, FALSE);

	return venture_query_add_filter_as_read_real(self, field, op, values, FALSE, error);
}

gboolean
venture_query_add_filter_string_as_read(
	VentureQuery	 *self,
	const gchar	 *field,
	VentureFilterOp	  op,
	const gchar	 *value,
	GError		**error
){
	g_autoptr(GPtrArray) values = NULL;

	values = g_ptr_array_new();

	if (NULL != value)
		g_ptr_array_add(values, (gpointer)value);

	return venture_query_add_filter_as_read(self, field, op, values, error);
}

gboolean
venture_query_add_money_currency_as_read(
	VentureQuery	 *self,
	const gchar	 *field,
	const gchar	 *currency,
	GError		**error
){
	g_autofree gchar *property_name = NULL;
	g_autofree gchar *column = NULL;
	g_autofree gchar *book = NULL;
	VentureQueryFilterEntry *entry;

	g_return_val_if_fail(VENTURE_IS_QUERY(self), FALSE);
	g_return_val_if_fail(NULL != field, FALSE);
	g_return_val_if_fail(NULL != currency, FALSE);

	if (!venture_query_add_money_currency(self, field, currency, error))
		return FALSE;

	entry = g_ptr_array_index(self->filters, self->filters->len - 1);
	property_name = venture_entity_column_to_property(field);
	column = venture_entity_property_to_column(property_name);

	entry->as_read = TRUE;
	entry->amount_column = g_strconcat(column, VENTURE_SCHEMA_MONEY_AMOUNT_SUFFIX, NULL);

	/* venture_money_store_currency()'s spelling of the default. */
	book = g_ascii_strup(venture_money_get_default_currency(), -1);
	entry->default_passes = (0 == g_strcmp0(currency, book));

	return TRUE;
}

gboolean
venture_query_set_date_range(
	VentureQuery		 *self,
	const gchar		 *field,
	const VentureDateRange	 *range,
	GError			**error
){
	GDateTime *start;
	GDateTime *end;

	g_return_val_if_fail(VENTURE_IS_QUERY(self), FALSE);
	g_return_val_if_fail(NULL != field, FALSE);

	if (NULL == range)
		return TRUE;

	start = venture_date_range_get_start(range);
	end = venture_date_range_get_end(range);

	if (NULL != start)
	{
		g_autofree gchar *text = NULL;

		text = venture_time_to_string(start);

		if (!venture_query_add_filter_string(self, field,
		                                     VENTURE_FILTER_OP_GTE,
		                                     text, error))
			return FALSE;
	}

	if (NULL != end)
	{
		g_autofree gchar *text = NULL;

		text = venture_time_to_string(end);

		/* Strictly less than the end: the range is half open, so a
		 * record exactly on the boundary belongs to the next period
		 * and consecutive periods tile without double counting. */
		if (!venture_query_add_filter_string(self, field,
		                                     VENTURE_FILTER_OP_LT,
		                                     text, error))
			return FALSE;
	}

	return TRUE;
}

void
venture_query_set_search(
	VentureQuery	*self,
	const gchar	*text
){
	g_return_if_fail(VENTURE_IS_QUERY(self));

	g_free(self->search);
	self->search = venture_string_is_empty(text) ? NULL : g_strdup(text);
}

gboolean
venture_query_add_order(
	VentureQuery		 *self,
	const gchar		 *field,
	VentureSortDirection	  direction,
	GError			**error
){
	VentureQueryOrderEntry *entry;
	g_autofree gchar *column = NULL;
	GType value_type;

	g_return_val_if_fail(VENTURE_IS_QUERY(self), FALSE);

	if (!venture_query_resolve_field(self, field, &column, &value_type, error))
		return FALSE;

	entry = g_new0(VentureQueryOrderEntry, 1);
	entry->column = g_steal_pointer(&column);
	entry->direction = direction;

	g_ptr_array_add(self->orders, entry);

	return TRUE;
}

void
venture_query_set_limit(
	VentureQuery	*self,
	guint		 limit
){
	g_return_if_fail(VENTURE_IS_QUERY(self));

	self->limit = limit;
}

void
venture_query_set_offset(
	VentureQuery	*self,
	guint		 offset
){
	g_return_if_fail(VENTURE_IS_QUERY(self));

	self->offset = offset;
}

void
venture_query_set_organization(
	VentureQuery	*self,
	gint64		 organization_id
){
	g_return_if_fail(VENTURE_IS_QUERY(self));

	self->organization_id = organization_id;
}

void
venture_query_set_organization_tree(
	VentureQuery	*self,
	const gint64	*organization_ids,
	gsize		 n_organizations
){
	g_return_if_fail(VENTURE_IS_QUERY(self));

	g_clear_pointer(&self->organization_tree, g_array_unref);

	if ((NULL == organization_ids) || (0 == n_organizations))
		return;

	/* The first is the primary; the rest widen it. Keeping the primary in
	 * organization_id means every existing caller and every code path
	 * that reads it keeps working. */
	self->organization_id = organization_ids[0];

	if (n_organizations < 2)
		return;

	self->organization_tree = g_array_sized_new(FALSE, FALSE, sizeof(gint64),
	                                            (guint)(n_organizations - 1));
	g_array_append_vals(self->organization_tree, organization_ids + 1,
	                    (guint)(n_organizations - 1));
}

void
venture_query_set_include_deleted(
	VentureQuery	*self,
	gboolean	 include_deleted
){
	g_return_if_fail(VENTURE_IS_QUERY(self));

	self->include_deleted = include_deleted;
}

guint
venture_query_get_limit(VentureQuery *self)
{
	g_return_val_if_fail(VENTURE_IS_QUERY(self), 0);

	return self->limit;
}

/* --- JSON and query strings ---------------------------------------------- */

/*
 * One operand out of a JSON filter, as the text a filter carries. A string
 * is its characters: serialised, it would keep its JSON quotes and compare
 * equal to nothing ever stored. Everything else is spelled as JSON spells
 * it, which is what the binder reads back.
 */
static gchar *
venture_query_json_operand(JsonNode *node)
{
	if (JSON_NODE_HOLDS_VALUE(node) &&
	    (G_TYPE_STRING == json_node_get_value_type(node)))
		return g_strdup(json_node_get_string(node));

	return venture_json_to_string(node, FALSE);
}

gboolean
venture_query_apply_json(
	VentureQuery	 *self,
	JsonNode	 *node,
	GError		**error
){
	JsonObject *object;

	g_return_val_if_fail(VENTURE_IS_QUERY(self), FALSE);

	if ((NULL == node) || JSON_NODE_HOLDS_NULL(node))
		return TRUE;

	if (!JSON_NODE_HOLDS_OBJECT(node))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		                    "A query description must be an object");
		return FALSE;
	}

	object = json_node_get_object(node);

	if (json_object_has_member(object, "filters"))
	{
		JsonArray *filters;
		guint i;

		filters = json_object_get_array_member(object, "filters");

		for (i = 0; i < json_array_get_length(filters); i++)
		{
			g_autoptr(GPtrArray) values = NULL;
			JsonObject *filter;
			const gchar *field;
			const gchar *op_nick;
			gint op_value;

			filter = json_array_get_object_element(filters, i);
			field = venture_json_object_get_string(filter, "field", NULL);
			op_nick = venture_json_object_get_string(filter, "op", "eq");

			if (NULL == field)
			{
				g_set_error_literal(error, VENTURE_ERROR,
				                    VENTURE_ERROR_INVALID_ARGUMENT,
				                    "Every filter needs a \"field\"");
				return FALSE;
			}

			if (!venture_enum_from_nick(VENTURE_TYPE_FILTER_OP,
			                            op_nick, &op_value))
			{
				g_auto(GStrv) nicks = NULL;
				g_autofree gchar *list = NULL;

				nicks = venture_enum_list_nicks(VENTURE_TYPE_FILTER_OP);
				list = g_strjoinv(", ", nicks);

				g_set_error(error, VENTURE_ERROR,
				            VENTURE_ERROR_INVALID_ARGUMENT,
				            "\"%s\" is not a comparison. Use one of: %s",
				            op_nick, list);
				return FALSE;
			}

			values = g_ptr_array_new_with_free_func(g_free);

			/* Accept a single "value" or a "values" array, since
			 * both read naturally depending on the operator. */
			if (json_object_has_member(filter, "values"))
			{
				JsonArray *list;
				guint j;

				list = json_object_get_array_member(filter, "values");

				for (j = 0; j < json_array_get_length(list); j++)
				{
					g_ptr_array_add(values, venture_query_json_operand(
						json_array_get_element(list, j)));
				}
			}
			else if (json_object_has_member(filter, "value"))
			{
				g_ptr_array_add(values, venture_query_json_operand(
					json_object_get_member(filter, "value")));
			}

			if (!venture_query_check_caller_field(self, field, error) ||
			    !venture_query_add_filter(self, field,
			                              (VentureFilterOp)op_value,
			                              values, error))
				return FALSE;
		}
	}

	if (json_object_has_member(object, "search"))
	{
		venture_query_set_search(self,
			venture_json_object_get_string(object, "search", NULL));
	}

	/* A period is expressed in the same vocabulary the CLI and the AI use
	 * everywhere else, so "this_month" means one thing in this system. */
	if (json_object_has_member(object, "period"))
	{
		g_autoptr(VentureDateRange) range = NULL;
		const gchar *period;
		const gchar *period_field;

		period = venture_json_object_get_string(object, "period", NULL);
		period_field = venture_json_object_get_string(object, "period_field",
		                                              "occurred_at");

		range = venture_date_range_parse(period, NULL, 1, error);

		if (NULL == range)
			return FALSE;

		if (!venture_query_check_caller_field(self, period_field, error) ||
		    !venture_query_set_date_range(self, period_field, range, error))
			return FALSE;
	}

	if (json_object_has_member(object, "order"))
	{
		JsonArray *orders;
		guint i;

		orders = json_object_get_array_member(object, "order");

		for (i = 0; i < json_array_get_length(orders); i++)
		{
			JsonObject *order;
			const gchar *field;
			const gchar *direction_nick;
			gint direction_value;

			order = json_array_get_object_element(orders, i);
			field = venture_json_object_get_string(order, "field", NULL);
			direction_nick = venture_json_object_get_string(order,
			                                                "direction", "asc");

			if (NULL == field)
				continue;

			if (!venture_enum_from_nick(VENTURE_TYPE_SORT_DIRECTION,
			                            direction_nick, &direction_value))
				direction_value = VENTURE_SORT_ASCENDING;

			if (!venture_query_check_caller_field(self, field, error) ||
			    !venture_query_add_order(self, field,
			                             (VentureSortDirection)direction_value,
			                             error))
				return FALSE;
		}
	}

	venture_query_set_limit(self,
		(guint)venture_json_object_get_int(object, "limit",
		                                   (gint64)self->limit));
	venture_query_set_offset(self,
		(guint)venture_json_object_get_int(object, "offset",
		                                   (gint64)self->offset));
	venture_query_set_include_deleted(self,
		venture_json_object_get_bool(object, "include_deleted",
		                             self->include_deleted));

	return TRUE;
}

/*
 * venture_query_apply_query_string() and, with @as_read,
 * venture_query_apply_query_string_as_read(): one parser, so the two can
 * only differ in how a filter compares, never in which parameters are
 * filters or how their operands are split.
 */
static gboolean
venture_query_apply_query_string_real(
	VentureQuery	 *self,
	GHashTable	 *params,
	gboolean	  as_read,
	GError		**error
){
	GHashTableIter iter;
	gpointer key;
	gpointer value;

	if (NULL == params)
		return TRUE;

	g_hash_table_iter_init(&iter, params);

	while (g_hash_table_iter_next(&iter, &key, &value))
	{
		g_autofree gchar *field = NULL;
		g_autoptr(GPtrArray) values = NULL;
		const gchar *name;
		const gchar *separator;
		const gchar *text;
		VentureFilterOp op;
		gint op_value;

		name = key;
		text = value;

		/* Paging and ordering are reserved names rather than filters. */
		if (0 == g_strcmp0(name, "limit"))
		{
			venture_query_set_limit(self,
				(guint)g_ascii_strtoull(text, NULL, 10));
			continue;
		}

		if (0 == g_strcmp0(name, "offset"))
		{
			venture_query_set_offset(self,
				(guint)g_ascii_strtoull(text, NULL, 10));
			continue;
		}

		/*
		 * The web UI's spelling of offset. It cannot be translated here
		 * -- the page size is not decided until the caller has applied
		 * its default limit -- so it is reserved and the web layer does
		 * the arithmetic. Left unreserved, ?page=2 would be read as a
		 * filter on a "page" field and refuse the whole request.
		 */
		if (0 == g_strcmp0(name, "page"))
			continue;

		if (0 == g_strcmp0(name, "search"))
		{
			venture_query_set_search(self, text);
			continue;
		}

		if (0 == g_strcmp0(name, "include_deleted"))
		{
			venture_query_set_include_deleted(self,
				(0 == g_strcmp0(text, "true")) ||
				(0 == g_strcmp0(text, "1")));
			continue;
		}

		if (0 == g_strcmp0(name, "order"))
		{
			g_auto(GStrv) fields = NULL;
			gsize i;

			fields = g_strsplit(text, ",", -1);

			for (i = 0; NULL != fields[i]; i++)
			{
				VentureSortDirection direction;
				const gchar *order_field;

				/* A leading minus reverses, which is the
				 * convention every REST API uses. */
				direction = ('-' == fields[i][0])
					? VENTURE_SORT_DESCENDING
					: VENTURE_SORT_ASCENDING;
				order_field = ('-' == fields[i][0])
					? (fields[i] + 1) : fields[i];

				if (!venture_query_check_caller_field(self, order_field, error) ||
				    !venture_query_add_order(self, order_field,
				                             direction, error))
					return FALSE;
			}

			continue;
		}

		if (0 == g_strcmp0(name, "period"))
		{
			g_autoptr(VentureDateRange) range = NULL;
			const gchar *period_field;

			period_field = g_hash_table_lookup(params, "period_field");

			if (NULL == period_field)
				period_field = "occurred_at";

			if (!venture_query_check_caller_field(self, period_field, error))
				return FALSE;

			range = venture_date_range_parse(text, NULL, 1, error);

			if (NULL == range)
				return FALSE;

			if (!venture_query_set_date_range(self, period_field, range, error))
				return FALSE;

			continue;
		}

		if (0 == g_strcmp0(name, "period_field"))
			continue;

		/* Everything else is a filter: `field=value` or
		 * `field__op=value`. */
		separator = strstr(name, "__");
		op = VENTURE_FILTER_OP_EQ;

		if (NULL != separator)
		{
			field = g_strndup(name, (gsize)(separator - name));

			if (!venture_enum_from_nick(VENTURE_TYPE_FILTER_OP,
			                            separator + 2, &op_value))
			{
				g_set_error(error, VENTURE_ERROR,
				            VENTURE_ERROR_INVALID_ARGUMENT,
				            "\"%s\" is not a comparison", separator + 2);
				return FALSE;
			}

			op = (VentureFilterOp)op_value;
		}
		else
		{
			field = g_strdup(name);
		}

		if (!venture_query_check_caller_field(self, field, error))
			return FALSE;

		values = g_ptr_array_new_with_free_func(g_free);

		if ((VENTURE_FILTER_OP_IN == op) || (VENTURE_FILTER_OP_NOT_IN == op))
		{
			g_auto(GStrv) parts = NULL;
			gsize i;

			parts = g_strsplit(text, ",", -1);

			for (i = 0; NULL != parts[i]; i++)
				g_ptr_array_add(values, g_strdup(parts[i]));
		}
		else if (0 != venture_filter_op_arity(op))
		{
			g_ptr_array_add(values, g_strdup(text));
		}

		if (as_read)
		{
			if (!venture_query_add_filter_as_read_real(self, field, op, values,
			                                           TRUE, error))
				return FALSE;
		}
		else if (!venture_query_add_filter(self, field, op, values, error))
			return FALSE;
	}

	return TRUE;
}

gboolean
venture_query_apply_query_string(
	VentureQuery	 *self,
	GHashTable	 *params,
	GError		**error
){
	g_return_val_if_fail(VENTURE_IS_QUERY(self), FALSE);

	return venture_query_apply_query_string_real(self, params, FALSE, error);
}

gboolean
venture_query_apply_query_string_as_read(
	VentureQuery	 *self,
	GHashTable	 *params,
	GError		**error
){
	g_return_val_if_fail(VENTURE_IS_QUERY(self), FALSE);

	return venture_query_apply_query_string_real(self, params, TRUE, error);
}

/* --- Compilation --------------------------------------------------------- */

/*
 * Converts one operand to a bound parameter of the right SQL type. Values
 * arrive as text from every caller, so the column's declared type is what
 * decides how to bind them.
 */
static OrmValue *
venture_query_bind_value(
	GType		 value_type,
	const gchar	*text
){
	if (NULL == text)
		return orm_value_new_null();

	if (G_TYPE_BOOLEAN == value_type)
		return orm_value_new_boolean(venture_query_text_is_true(text));

	if ((G_TYPE_INT64 == value_type) || (G_TYPE_INT == value_type))
		return orm_value_new_integer(g_ascii_strtoll(text, NULL, 10));

	if (G_TYPE_DOUBLE == value_type)
		return orm_value_new_float(g_ascii_strtod(text, NULL));

	/* Timestamps and enumerations are stored as text, and so are their
	 * comparison operands. */
	return orm_value_new_string(text);
}

/*
 * The SQL fragment for an operator. Fixed strings, chosen by enumeration
 * value, never assembled from caller input.
 */
static const gchar *
venture_query_op_sql(VentureFilterOp op)
{
	switch (op)
	{
	case VENTURE_FILTER_OP_NE:       return "<>";
	case VENTURE_FILTER_OP_LT:       return "<";
	case VENTURE_FILTER_OP_LTE:      return "<=";
	case VENTURE_FILTER_OP_GT:       return ">";
	case VENTURE_FILTER_OP_GTE:      return ">=";
	case VENTURE_FILTER_OP_LIKE:     return "LIKE";
	case VENTURE_FILTER_OP_ILIKE:    return "LIKE";
	case VENTURE_FILTER_OP_EQ:
	default:                         return "=";
	}
}

/*
 * Appends the placeholder for the next bound parameter. PostgreSQL numbers
 * them and SQLite does not, which is the one place the two dialects differ
 * in generated statements here.
 */
static void
venture_query_append_placeholder(
	GString		*sql,
	OrmDialectType	 dialect,
	guint		*index
){
	if (ORM_DIALECT_POSTGRES == dialect)
		g_string_append_printf(sql, "$%u", *index);
	else
		g_string_append_c(sql, '?');

	*index += 1;
}

/*
 * Comparing times stored as text.
 *
 * Times are stored as ISO 8601 as GLib writes it, which leaves out a
 * fraction of zero: "2026-02-01T00:00:00Z", but "2026-02-01T00:00:00.500000Z"
 * half a second later. Compared as text, '.' sorts before 'Z', so within any
 * one second the whole second sorts *after* every fraction of it. A report
 * for February asked for ">= 2026-02-01T00:00:00Z" and left out a sale half
 * a second into February, and January's "< 2026-02-01T00:00:00Z" took it
 * in. Every hand-built cutoff in every report had the same edge.
 *
 * Two repairs, applied here so every caller -- a period, an as-of date, a
 * filter typed into the API -- gets them:
 *
 * - The operand is always written with all six fraction digits. That alone
 *   makes ">=" and "<" right against both spellings: ".5Z" is after
 *   ".000000Z" by its digit, and a bare "Z" is after it too.
 * - ">", "<=" and BETWEEN also have to put the bare second before its
 *   fractions, which only padding the column can do. Those are rare and
 *   give up the index; ">=" and "<", which every period uses, keep it.
 */
static gboolean
venture_query_is_time_range(const VentureQueryFilterEntry *entry)
{
	if (G_TYPE_DATE_TIME != entry->value_type)
		return FALSE;

	switch (entry->op)
	{
	case VENTURE_FILTER_OP_LT:
	case VENTURE_FILTER_OP_LTE:
	case VENTURE_FILTER_OP_GT:
	case VENTURE_FILTER_OP_GTE:
	case VENTURE_FILTER_OP_BETWEEN:
		return TRUE;

	default:
		return FALSE;
	}
}

/*
 * A time operand with all six fraction digits, in UTC. Text that does not
 * parse as a time is passed through for the database to compare as it is,
 * which is what happened to every operand before.
 */
static OrmValue *
venture_query_bind_time(const gchar *text)
{
	g_autoptr(GDateTime) when = NULL;
	g_autoptr(GDateTime) utc = NULL;
	g_autofree gchar *padded = NULL;

	if (NULL == text)
		return orm_value_new_null();

	when = venture_time_from_string(text, NULL);

	if (NULL == when)
		return orm_value_new_string(text);

	utc = g_date_time_to_utc(when);
	padded = g_date_time_format(utc, "%Y-%m-%dT%H:%M:%S.%fZ");

	return orm_value_new_string(padded);
}

/* The filter on the stored column, as every caller had it before
 * venture_query_add_filter_as_read(). */
static void
venture_query_append_stored_filter(
	VentureQuery			*self,
	const VentureQueryFilterEntry	*entry,
	GString				*sql,
	OrmDialectType			 dialect,
	guint				*index,
	GList				**params
){
	g_autofree gchar *quoted = NULL;

	(void)self;

	quoted = venture_schema_quote_identifier(entry->column);

	if (venture_query_is_time_range(entry))
	{
		/* See venture_query_is_time_range() for why. A stored value of
		 * exactly twenty characters is a whole second with its fraction
		 * left out. */
		if ((VENTURE_FILTER_OP_GTE == entry->op) ||
		    (VENTURE_FILTER_OP_LT == entry->op))
			g_string_append(sql, quoted);
		else
			g_string_append_printf(sql,
				"(CASE WHEN LENGTH(%s) = 20 THEN "
				"REPLACE(%s, 'Z', '.000000Z') ELSE %s END)",
				quoted, quoted, quoted);

		if (VENTURE_FILTER_OP_BETWEEN == entry->op)
		{
			g_string_append(sql, " BETWEEN ");
			venture_query_append_placeholder(sql, dialect, index);
			g_string_append(sql, " AND ");
			venture_query_append_placeholder(sql, dialect, index);
			*params = g_list_append(*params, venture_query_bind_time(
				g_ptr_array_index(entry->values, 0)));
			*params = g_list_append(*params, venture_query_bind_time(
				g_ptr_array_index(entry->values, 1)));
			return;
		}

		g_string_append_printf(sql, " %s ", venture_query_op_sql(entry->op));
		venture_query_append_placeholder(sql, dialect, index);
		*params = g_list_append(*params, venture_query_bind_time(
			(entry->values->len > 0) ? g_ptr_array_index(entry->values, 0)
			                         : NULL));
		return;
	}

	switch (entry->op)
	{
	case VENTURE_FILTER_OP_IS_NULL:
		g_string_append_printf(sql, "%s IS NULL", quoted);
		return;

	case VENTURE_FILTER_OP_NOT_NULL:
		g_string_append_printf(sql, "%s IS NOT NULL", quoted);
		return;

	case VENTURE_FILTER_OP_BETWEEN:
		g_string_append_printf(sql, "%s BETWEEN ", quoted);
		venture_query_append_placeholder(sql, dialect, index);
		g_string_append(sql, " AND ");
		venture_query_append_placeholder(sql, dialect, index);

		*params = g_list_append(*params,
			venture_query_bind_value(entry->value_type,
			                         g_ptr_array_index(entry->values, 0)));
		*params = g_list_append(*params,
			venture_query_bind_value(entry->value_type,
			                         g_ptr_array_index(entry->values, 1)));
		return;

	case VENTURE_FILTER_OP_IN:
	case VENTURE_FILTER_OP_NOT_IN:
	{
		guint i;

		g_string_append_printf(sql, "%s %sIN (", quoted,
			(VENTURE_FILTER_OP_NOT_IN == entry->op) ? "NOT " : "");

		for (i = 0; i < entry->values->len; i++)
		{
			if (i > 0)
				g_string_append(sql, ", ");

			venture_query_append_placeholder(sql, dialect, index);
			*params = g_list_append(*params,
				venture_query_bind_value(entry->value_type,
					g_ptr_array_index(entry->values, i)));
		}

		g_string_append_c(sql, ')');
		return;
	}

	case VENTURE_FILTER_OP_ILIKE:
	{
		const gchar *pattern;

		/* SQLite's LIKE is case insensitive for ASCII already;
		 * PostgreSQL needs ILIKE. Lowering both sides would defeat any
		 * index, so the dialect's own operator is used. */
		pattern = g_ptr_array_index(entry->values, 0);

		if (ORM_DIALECT_POSTGRES == dialect)
			g_string_append_printf(sql, "%s ILIKE ", quoted);
		else
			g_string_append_printf(sql, "%s LIKE ", quoted);

		venture_query_append_placeholder(sql, dialect, index);
		*params = g_list_append(*params, orm_value_new_string(pattern));
		return;
	}

	case VENTURE_FILTER_OP_EQ:
	case VENTURE_FILTER_OP_NE:
	{
		const gchar *text;

		text = (entry->values->len > 0)
			? g_ptr_array_index(entry->values, 0) : NULL;

		/*
		 * "Nobody has it" is one question with two answers in the
		 * table.
		 *
		 * A text column that was never written is NULL; one that was
		 * written and then cleared is the empty string. Nothing about
		 * a ticket's assignee makes those different -- both mean the
		 * field is blank -- but `assignee=` matched only the second,
		 * so a dashboard card counting unassigned work read zero
		 * while the list beside it showed two. Which of the two a row
		 * holds depends on whether the field was ever filled in,
		 * which is not something anybody writing a filter knows or
		 * should have to.
		 *
		 * So an empty value means empty: null or blank, and the
		 * negation means neither.
		 */
		if ((G_TYPE_STRING == entry->value_type) &&
		    ((NULL == text) || ('\0' == text[0])))
		{
			if (VENTURE_FILTER_OP_EQ == entry->op)
				g_string_append_printf(sql,
					"(%s IS NULL OR %s = '')", quoted, quoted);
			else
				g_string_append_printf(sql,
					"(%s IS NOT NULL AND %s <> '')", quoted, quoted);

			return;
		}

		G_GNUC_FALLTHROUGH;
	}

	default:
		g_string_append_printf(sql, "%s %s ", quoted,
		                       venture_query_op_sql(entry->op));
		venture_query_append_placeholder(sql, dialect, index);
		*params = g_list_append(*params,
			venture_query_bind_value(entry->value_type,
				(entry->values->len > 0)
					? g_ptr_array_index(entry->values, 0)
					: NULL));
		return;
	}
}

/*
 * One filter. An ordinary one compares the stored column. One added as
 * read (venture_query_add_filter_as_read()) compares what a loaded record
 * holds, which differs only where the column is NULL:
 *
 *   is_null      a NULL column reads as a value, so no row is NULL: 1 = 0
 *   not_null     and every row is not NULL: 1 = 1
 *   others       when the value a NULL column reads as passes the filter,
 *                (<stored filter> OR column IS NULL); when it does not,
 *                the stored filter, which leaves NULL out already (every
 *                comparison with NULL is NULL)
 *
 * A currency as read is the stored match on a money that is not NULL (a
 * NULL amount is a NULL money), and, asking for the default currency, a
 * currency column that is NULL or empty: venture_money_new() reads either
 * as the default.
 *
 * Every extra fragment is fixed text around the quoted column; no operand
 * is added, so the bound parameters are those of the stored filter.
 */
static void
venture_query_append_filter(
	VentureQuery			*self,
	const VentureQueryFilterEntry	*entry,
	GString				*sql,
	OrmDialectType			 dialect,
	guint				*index,
	GList				**params
){
	g_autofree gchar *quoted = NULL;

	if (!entry->as_read ||
	    ((NULL == entry->read_default) && (NULL == entry->amount_column)))
	{
		venture_query_append_stored_filter(self, entry, sql, dialect, index, params);
		return;
	}

	quoted = venture_schema_quote_identifier(entry->column);

	if (NULL != entry->amount_column)
	{
		g_autofree gchar *amount = NULL;

		amount = venture_schema_quote_identifier(entry->amount_column);
		g_string_append_printf(sql, "(%s IS NOT NULL AND (", amount);
		venture_query_append_stored_filter(self, entry, sql, dialect, index, params);

		if (entry->default_passes)
			g_string_append_printf(sql, " OR %s IS NULL OR %s = ''", quoted, quoted);

		g_string_append(sql, "))");
		return;
	}

	if ((VENTURE_FILTER_OP_IS_NULL == entry->op) ||
	    (VENTURE_FILTER_OP_NOT_NULL == entry->op))
	{
		g_string_append(sql, entry->default_passes ? "1 = 1" : "1 = 0");
		return;
	}

	if (!entry->default_passes)
	{
		venture_query_append_stored_filter(self, entry, sql, dialect, index, params);
		return;
	}

	g_string_append_c(sql, '(');
	venture_query_append_stored_filter(self, entry, sql, dialect, index, params);
	g_string_append_printf(sql, " OR %s IS NULL)", quoted);
}

/**
 * venture_query_escape_like:
 * @text: the text a person typed into a search box
 *
 * Escapes @text for use inside a LIKE or ILIKE pattern that carries an
 * explicit ESCAPE '\' clause: a backslash, a percent sign and an underscore
 * each get a backslash in front, so they match themselves rather than
 * acting as the escape character or a wildcard. The backslash is escaped
 * first so the ones added for % and _ are not escaped again.
 *
 * Returns: (transfer full): the escaped text, free with g_free()
 */
static gchar *
venture_query_escape_like(const gchar *text)
{
	GString *escaped;
	const gchar *cursor;

	escaped = g_string_sized_new(strlen(text) + 8);

	for (cursor = text; '\0' != *cursor; cursor++)
	{
		if (('\\' == *cursor) || ('%' == *cursor) || ('_' == *cursor))
			g_string_append_c(escaped, '\\');
		g_string_append_c(escaped, *cursor);
	}

	return g_string_free(escaped, FALSE);
}

/*
 * A search that reads as a phone number -- digits and the separators
 * people type between them, seven digits or more -- returns those digits;
 * otherwise %NULL. "319-555-0177", "(319) 555 0177" and "5550177" are
 * phone numbers; "Q-1" and "Mill St" are not. A date such as 2026-10-20
 * also qualifies, harmlessly: it only adds matches whose digits agree.
 */
static gchar *
venture_query_search_digits(const gchar *text)
{
	g_autoptr(GString) digits = g_string_new(NULL);
	const gchar *p;

	for (p = text; *p != '\0'; p++)
	{
		if (g_ascii_isdigit(*p))
			g_string_append_c(digits, *p);
		else if (NULL == strchr(" -.()+", *p))
			return NULL;
	}
	if (digits->len < 7)
		return NULL;
	return g_string_free(g_steal_pointer(&digits), FALSE);
}

/*
 * Appends the free-text search: an OR across every column the record type
 * flagged searchable. A type with none matches nothing: leaving it out of
 * the WHERE clause would match every row, which is how a search for a name
 * listed every subscription and membership in the business. A phone-shaped
 * search also matches each column with its separators taken out, so a
 * number typed one way finds it stored another.
 *
 * A reference flagged searchable matches by the name of what it points at:
 * a contact is found by its company's name, because "the people at Blue
 * Pine" is how an owner looks for them.
 */
static gchar *
venture_query_search_reference_table(GType entity_type, const gchar *property)
{
	g_autoptr(VentureEntity) prototype = g_object_new(entity_type, NULL);
	g_autoptr(GPtrArray) specs = venture_entity_get_field_specs(prototype);
	guint i;

	for (i = 0; i < specs->len; i++)
	{
		VentureFieldSpec *spec = g_ptr_array_index(specs, i);
		g_autoptr(VentureEntity) target = NULL;
		GType type;

		if ((0 != g_strcmp0(venture_field_spec_get_name(spec), property)) ||
		    (VENTURE_FIELD_KIND_REFERENCE != venture_field_spec_get_kind(spec)))
			continue;
		type = venture_entity_registry_lookup_any(venture_entity_registry_get_default(),
			venture_field_spec_get_reference_type(spec));
		if (G_TYPE_INVALID == type)
			return NULL;
		target = g_object_new(type, NULL);
		if (NULL == g_object_class_find_property(G_OBJECT_GET_CLASS(target), "name"))
			return NULL;
		return venture_schema_quote_identifier(venture_entity_get_table_name(target));
	}
	return NULL;
}

static void
venture_query_append_search(
	VentureQuery	 *self,
	GString		 *sql,
	OrmDialectType	  dialect,
	guint		 *index,
	GList		**params,
	gboolean	 *first
){
	g_autoptr(VentureEntityClass) klass = NULL;
	g_autofree GParamSpec **properties = NULL;
	g_autofree gchar *escaped = NULL;
	g_autofree gchar *pattern = NULL;
	g_autofree gchar *digits = NULL;
	guint n_properties;
	guint n_searchable;
	guint i;

	if (NULL == self->search)
		return;

	klass = g_type_class_ref(self->entity_type);
	properties = venture_entity_class_list_persistent_properties(klass,
	                                                             &n_properties);
	/* The typed text, with LIKE's own characters made literal. */
	escaped = venture_query_escape_like(self->search);
	pattern = g_strdup_printf("%%%s%%", escaped);
	digits = venture_query_search_digits(self->search);
	n_searchable = 0;

	for (i = 0; i < n_properties; i++)
	{
		VentureColumnFlags flags;
		g_autofree gchar *column = NULL;
		g_autofree gchar *quoted = NULL;

		flags = venture_entity_class_get_column_flags(klass,
		                                              properties[i]->name);

		/* Searchable or not, a sensitive column is never searched: a hit
		 * would say what it holds. */
		if ((0 == (flags & VENTURE_COLUMN_FLAG_SEARCHABLE)) ||
		    (0 != (flags & VENTURE_COLUMN_FLAG_SENSITIVE)))
			continue;

		if (G_TYPE_INT64 == properties[i]->value_type)
		{
			g_autofree gchar *table = venture_query_search_reference_table(
				self->entity_type, properties[i]->name);

			if (NULL == table)
				continue;
			column = venture_entity_property_to_column(properties[i]->name);
			quoted = venture_schema_quote_identifier(column);
			g_string_append(sql, (0 == n_searchable) ? (*first ? " WHERE (" : " AND (") : " OR ");
			*first = FALSE;
			g_string_append_printf(sql, "%s IN (SELECT \"id\" FROM %s WHERE \"name\" %s ",
				quoted, table, (ORM_DIALECT_POSTGRES == dialect) ? "ILIKE" : "LIKE");
			venture_query_append_placeholder(sql, dialect, index);
			g_string_append(sql, " ESCAPE '\\')");
			*params = g_list_append(*params, orm_value_new_string(pattern));
			n_searchable++;
			continue;
		}

		if (G_TYPE_STRING != properties[i]->value_type)
			continue;

		if (0 == n_searchable)
		{
			g_string_append(sql, *first ? " WHERE (" : " AND (");
			*first = FALSE;
		}
		else
		{
			g_string_append(sql, " OR ");
		}

		column = venture_entity_property_to_column(properties[i]->name);
		quoted = venture_schema_quote_identifier(column);

		if (ORM_DIALECT_POSTGRES == dialect)
			g_string_append_printf(sql, "%s ILIKE ", quoted);
		else
			g_string_append_printf(sql, "%s LIKE ", quoted);

		venture_query_append_placeholder(sql, dialect, index);
		g_string_append(sql, " ESCAPE '\\'");
		*params = g_list_append(*params, orm_value_new_string(pattern));

		if (NULL != digits)
		{
			g_autofree gchar *digit_pattern = g_strdup_printf("%%%s%%", digits);

			g_string_append_printf(sql, " OR REPLACE(REPLACE(REPLACE(REPLACE(REPLACE(REPLACE("
				"%s, ' ', ''), '-', ''), '.', ''), '(', ''), ')', ''), '+', '') LIKE ", quoted);
			venture_query_append_placeholder(sql, dialect, index);
			g_string_append(sql, " ESCAPE '\\'");
			*params = g_list_append(*params, orm_value_new_string(digit_pattern));
		}

		n_searchable++;
	}

	if (n_searchable > 0)
		g_string_append_c(sql, ')');
	else
	{
		g_string_append(sql, *first ? " WHERE 1 = 0" : " AND 1 = 0");
		*first = FALSE;
	}
}

gchar *
venture_query_to_sql(
	VentureQuery	 *self,
	OrmDialectType	  dialect,
	gboolean	  count_only,
	GList		**out_params
){
	g_autoptr(VentureEntity) prototype = NULL;
	g_autoptr(GString) sql = NULL;
	g_autofree gchar *table = NULL;
	GList *params = NULL;
	gboolean first;
	guint index;
	guint i;

	g_return_val_if_fail(VENTURE_IS_QUERY(self), NULL);
	g_return_val_if_fail(NULL != out_params, NULL);

	prototype = g_object_new(self->entity_type, NULL);
	table = venture_schema_quote_identifier(
		venture_entity_get_table_name(prototype));

	sql = g_string_new(NULL);
	g_string_append_printf(sql, "SELECT %s FROM %s",
	                       count_only ? "COUNT(*)" : "*", table);

	first = TRUE;
	index = 1;

	/* Soft deletion is invisible by default. Without this every list view
	 * would show the records the operator thought they had removed. */
	if (!self->include_deleted && (NULL == self->as_of))
	{
		g_string_append(sql, " WHERE \"deleted_at\" IS NULL");
		first = FALSE;
	}

	if (NULL != self->as_of)
	{
		g_autoptr(GDateTime) utc = g_date_time_to_utc(self->as_of);
		g_autofree gchar *as_of = g_date_time_format(utc, "%Y-%m-%dT%H:%M:%S.%fZ");
		/* ISO output omits a zero fractional part. Pad those stored values
		 * before comparing: otherwise .500000Z sorts before the same
		 * second's Z and a later deletion disappears from the cutoff. */
		g_string_append(sql, " WHERE (\"deleted_at\" IS NULL OR "
			"(CASE WHEN LENGTH(\"deleted_at\") = 20 "
			"THEN REPLACE(\"deleted_at\", 'Z', '.000000Z') "
			"ELSE \"deleted_at\" END) > ");
		venture_query_append_placeholder(sql, dialect, &index);
		params = g_list_append(params, orm_value_new_string(as_of));
		g_string_append_c(sql, ')');
		first = FALSE;
	}

	if (0 != self->organization_id)
	{
		g_string_append(sql, first ? " WHERE " : " AND ");

		if ((NULL == self->organization_tree) ||
		    (0 == self->organization_tree->len))
		{
			g_string_append(sql, "\"organization_id\" = ");
			venture_query_append_placeholder(sql, dialect, &index);
			params = g_list_append(params,
				orm_value_new_integer(self->organization_id));
		}
		else
		{
			guint tree_index;

			/* Every identifier is bound, never interpolated, so a set
			 * of them is no more of an injection surface than one. */
			g_string_append(sql, "\"organization_id\" IN (");
			venture_query_append_placeholder(sql, dialect, &index);
			params = g_list_append(params,
				orm_value_new_integer(self->organization_id));

			for (tree_index = 0;
			     tree_index < self->organization_tree->len;
			     tree_index++)
			{
				g_string_append(sql, ", ");
				venture_query_append_placeholder(sql, dialect, &index);
				params = g_list_append(params,
					orm_value_new_integer(g_array_index(
						self->organization_tree, gint64, tree_index)));
			}

			g_string_append_c(sql, ')');
		}

		first = FALSE;
	}

	for (i = 0; i < self->filters->len; i++)
	{
		g_string_append(sql, first ? " WHERE " : " AND ");
		venture_query_append_filter(self,
		                            g_ptr_array_index(self->filters, i),
		                            sql, dialect, &index, &params);
		first = FALSE;
	}

	venture_query_append_search(self, sql, dialect, &index, &params, &first);

	if (!count_only)
	{
		if (self->orders->len > 0)
		{
			g_string_append(sql, " ORDER BY ");

			for (i = 0; i < self->orders->len; i++)
			{
				const VentureQueryOrderEntry *order;
				g_autofree gchar *quoted = NULL;

				order = g_ptr_array_index(self->orders, i);

				if (i > 0)
					g_string_append(sql, ", ");

				quoted = venture_schema_quote_identifier(order->column);

				/* Blank values go last, said outright, because the
				 * two backends disagree when it is left to them:
				 * SQLite treats NULL as the smallest value and
				 * PostgreSQL as the largest, so "newest first" on a
				 * nullable date led with the undated rows on one
				 * and ended with them on the other -- and under a
				 * limit, showed different rows. Both accept the
				 * clause (SQLite from 3.30). */
				g_string_append_printf(sql, "%s %s NULLS LAST", quoted,
					(VENTURE_SORT_DESCENDING == order->direction)
						? "DESC" : "ASC");
			}
		}
		else
		{
			/* A stable default order matters for paging: without
			 * one, two requests for the same page can legitimately
			 * return different rows. */
			g_string_append(sql, " ORDER BY \"id\" DESC");
		}

		/* The limit and offset are integers held in the query object,
		 * never caller text, so formatting them is safe. */
		if (self->limit > 0)
			g_string_append_printf(sql, " LIMIT %u", self->limit);

		if (self->offset > 0)
		{
			/* SQLite requires a LIMIT before an OFFSET; -1 means
			 * unlimited and is the idiomatic way to say so. */
			if (0 == self->limit)
				g_string_append(sql, " LIMIT -1");

			g_string_append_printf(sql, " OFFSET %u", self->offset);
		}
	}

	*out_params = params;

	return g_string_free(g_steal_pointer(&sql), FALSE);
}

gchar *
venture_query_describe(VentureQuery *self)
{
	g_autoptr(VentureEntity) prototype = NULL;
	g_autoptr(GString) text = NULL;
	guint i;

	g_return_val_if_fail(VENTURE_IS_QUERY(self), NULL);

	prototype = g_object_new(self->entity_type, NULL);
	text = g_string_new(NULL);

	g_string_append_printf(text, "%s records",
	                       venture_entity_get_entity_name(prototype));

	for (i = 0; i < self->filters->len; i++)
	{
		const VentureQueryFilterEntry *entry;

		entry = g_ptr_array_index(self->filters, i);

		g_string_append_printf(text, "%s %s %s",
			(0 == i) ? " where" : " and",
			entry->column,
			venture_enum_to_nick(VENTURE_TYPE_FILTER_OP, (gint)entry->op));

		if (entry->values->len > 0)
		{
			g_autofree gchar *joined = NULL;

			g_ptr_array_add(entry->values, NULL);
			joined = g_strjoinv(", ", (gchar **)entry->values->pdata);
			g_ptr_array_remove_index(entry->values,
			                         entry->values->len - 1);

			g_string_append_printf(text, " %s", joined);
		}
	}

	if (NULL != self->search)
		g_string_append_printf(text, " matching \"%s\"", self->search);

	if (self->limit > 0)
		g_string_append_printf(text, ", at most %u", self->limit);

	return g_string_free(g_steal_pointer(&text), FALSE);
}

guint
venture_query_get_offset(VentureQuery *self)
{
	return self->offset;
}
