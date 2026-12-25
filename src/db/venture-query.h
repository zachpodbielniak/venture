/*
 * venture-query.h - Safe, composable record queries
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A #VentureQuery describes what to fetch: which record type, which filters,
 * what order, how many. It compiles to parameterised SQL.
 *
 * The reason this type exists rather than a function taking a WHERE clause
 * is that three of its four callers are not trustworthy in the relevant
 * sense. A REST client sends query parameters; the CLI passes flags through;
 * the AI writes filters from a natural-language request. None of them may be
 * allowed to contribute SQL text.
 *
 * So they cannot. A filter names a field, an operator from a closed
 * enumeration, and values. Field names are checked against the record type's
 * actual properties and then quoted; operators map to fixed SQL fragments;
 * values only ever become bound parameters. There is no path by which caller
 * input reaches the statement as text, which makes injection structurally
 * impossible rather than merely unlikely.
 */

#ifndef VENTURE_QUERY_H
#define VENTURE_QUERY_H

#if !defined(VENTURE_INSIDE) && !defined(VENTURE_COMPILATION)
#error "Only <venture.h> can be included directly."
#endif

#include <glib-object.h>
#include <json-glib/json-glib.h>
#include <orm.h>

G_BEGIN_DECLS

#define VENTURE_TYPE_QUERY (venture_query_get_type())

G_DECLARE_FINAL_TYPE(VentureQuery, venture_query, VENTURE, QUERY, GObject)

/**
 * venture_query_set_as_of:
 * @self: the query
 * @as_of: (nullable): historical visibility cutoff; %NULL means live
 *
 * Includes rows whose soft deletion occurred strictly after @as_of.
 * Business-date bounds remain independent; this is not a created-at filter.
 */
void venture_query_set_as_of(VentureQuery *self, GDateTime *as_of);

/**
 * venture_query_new:
 * @entity_type: the record type to query
 *
 * Returns: (transfer full): a new query over @entity_type
 */
VentureQuery *
venture_query_new(GType entity_type);

/**
 * venture_query_copy:
 * @self: a #VentureQuery
 *
 * Makes an independent copy: filters, orders, search, paging, the
 * organization scope, deleted rows and the as-of cutoff.
 *
 * Returns: (transfer full): a new query equal to @self
 */
VentureQuery *
venture_query_copy(VentureQuery *self);

/**
 * venture_query_new_for_name:
 * @registry: the registry to resolve @entity_name in
 * @entity_name: the record type name
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: (transfer full) (nullable): a new query, or %NULL if the name is
 *   not a registered record type
 */
VentureQuery *
venture_query_new_for_name(
	VentureEntityRegistry	 *registry,
	const gchar		 *entity_name,
	GError			**error
);

/**
 * venture_query_get_entity_type:
 * @self: a #VentureQuery
 *
 * Returns: the record type being queried
 */
GType
venture_query_get_entity_type(VentureQuery *self);

/**
 * venture_query_add_filter:
 * @self: a #VentureQuery
 * @field: a field name, in either property or column spelling
 * @op: the comparison
 * @values: (element-type utf8): the operand values as text
 * @error: (out) (optional): return location for a #GError
 *
 * Adds a filter. The field must exist on the record type and the operand
 * count must match the operator's arity, both of which are checked here
 * rather than discovered as a SQL syntax error later.
 *
 * Returns: %TRUE if the filter was accepted
 */
gboolean
venture_query_add_filter(
	VentureQuery	 *self,
	const gchar	 *field,
	VentureFilterOp	  op,
	GPtrArray	 *values,
	GError		**error
);

/**
 * venture_query_add_filter_string:
 * @self: a #VentureQuery
 * @field: a field name
 * @op: the comparison
 * @value: (nullable): the single operand
 * @error: (out) (optional): return location for a #GError
 *
 * Convenience for the common single-operand filter.
 *
 * Returns: %TRUE if the filter was accepted
 */
gboolean
venture_query_add_filter_string(
	VentureQuery	 *self,
	const gchar	 *field,
	VentureFilterOp	  op,
	const gchar	 *value,
	GError		**error
);

/**
 * venture_query_add_money_currency:
 * @self: a #VentureQuery
 * @field: a money property in property or column spelling
 * @currency: the currency to match exactly
 * @error: (out) (optional): return location for a #GError
 *
 * Restricts a money property's currency before limiting rows. Ordinary
 * filters on money properties compare their integer minor-unit amount.
 * The field must be declared as money; the currency is a bound parameter.
 *
 * Returns: %TRUE if the filter was accepted
 */
gboolean
venture_query_add_money_currency(
	VentureQuery *self,
	const gchar *field,
	const gchar *currency,
	GError **error
);

/**
 * venture_query_add_filter_as_read:
 * @self: a #VentureQuery
 * @field: a field name, in either property or column spelling
 * @op: the comparison
 * @values: (nullable) (element-type utf8): the operand values as text
 * @error: (out) (optional): return location for a #GError
 *
 * As venture_query_add_filter(), but the filter compares the value a
 * record reads back as rather than the stored column. The two differ for
 * a column that holds NULL -- typically one a later migration added, so
 * every older row has NULL in it -- on a field whose loaded record does
 * not read NULL there: an enum reads its zero member ("low" for
 * ticket.priority), an integer 0, a boolean FALSE.
 *
 * What a NULL column reads as is taken from a freshly constructed record
 * of the type, which is exactly what loading a row leaves in place when
 * the column is NULL. A filter that would hold for that value also keeps
 * the NULL rows; is_null on such a field matches no row and not_null
 * every row. Where that value is NULL the filter is the same SQL
 * venture_query_add_filter() writes.
 *
 * Refused, with nothing added, when the database cannot answer the
 * question as read: the NULL value is not fixed (it differs between two
 * fresh records, or is a time), or it is compared by an operator whose
 * outcome for it is not decidable here (an ordering of text, LIKE, an
 * empty-text match). The caller should then evaluate the condition
 * itself.
 *
 * The ?field= filters of the record lists, their CSV export, the ticket
 * views and the list API compare the same way, through
 * venture_query_apply_query_string_as_read(); internal queries built with
 * venture_query_add_filter() or venture_query_apply_query_string() still
 * compare stored columns.
 *
 * Returns: %TRUE if the filter was accepted
 */
gboolean
venture_query_add_filter_as_read(
	VentureQuery	 *self,
	const gchar	 *field,
	VentureFilterOp	  op,
	GPtrArray	 *values,
	GError		**error
);

/**
 * venture_query_add_filter_string_as_read:
 * @self: a #VentureQuery
 * @field: a field name
 * @op: the comparison
 * @value: (nullable): the single operand
 * @error: (out) (optional): return location for a #GError
 *
 * venture_query_add_filter_as_read() with at most one operand.
 *
 * Returns: %TRUE if the filter was accepted
 */
gboolean
venture_query_add_filter_string_as_read(
	VentureQuery	 *self,
	const gchar	 *field,
	VentureFilterOp	  op,
	const gchar	 *value,
	GError		**error
);

/**
 * venture_query_add_money_currency_as_read:
 * @self: a #VentureQuery
 * @field: a money property in property or column spelling
 * @currency: the currency, as a loaded money value spells it (upper case)
 * @error: (out) (optional): return location for a #GError
 *
 * As venture_query_add_money_currency(), but on the currency a loaded
 * record reads: a money value whose amount is NULL is NULL and has no
 * currency, and one whose currency column is NULL or empty reads as the
 * default currency (venture_money_get_default_currency()), so asking for
 * that currency keeps those rows too.
 *
 * Returns: %TRUE if the filter was accepted
 */
gboolean
venture_query_add_money_currency_as_read(
	VentureQuery	 *self,
	const gchar	 *field,
	const gchar	 *currency,
	GError		**error
);

/**
 * venture_query_add_filter_int:
 * @self: a #VentureQuery
 * @field: a field name
 * @op: the comparison
 * @value: the operand
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: %TRUE if the filter was accepted
 */
gboolean
venture_query_add_filter_int(
	VentureQuery	 *self,
	const gchar	 *field,
	VentureFilterOp	  op,
	gint64		  value,
	GError		**error
);

/**
 * venture_query_set_date_range:
 * @self: a #VentureQuery
 * @field: the timestamp field to bound
 * @range: (nullable): the period; %NULL clears any bound
 * @error: (out) (optional): return location for a #GError
 *
 * Restricts the query to records whose @field falls in @range, applying the
 * half-open rule so adjacent periods do not both claim a boundary record.
 *
 * Returns: %TRUE if the bound was accepted
 */
gboolean
venture_query_set_date_range(
	VentureQuery		 *self,
	const gchar		 *field,
	const VentureDateRange	 *range,
	GError			**error
);

/**
 * venture_query_check_caller_field:
 * @self: a #VentureQuery
 * @field: a field name somebody outside the server supplied
 * @error: (out) (optional): return location for a #GError
 *
 * Refuses a field flagged %VENTURE_COLUMN_FLAG_SENSITIVE. Filtering or
 * sorting on a value reads it, one comparison at a time, although no
 * response carries it.
 *
 * This is the boundary between a caller's query and the server's own:
 * venture_query_apply_json() and venture_query_apply_query_string() call it
 * for every field they read. venture_query_add_filter() and
 * venture_query_add_order() do not, because the server looks tokens up by
 * their hash; code that hands those a name from a request, a saved widget or
 * anything else a person typed calls this first. An unknown name passes, for
 * the add functions to refuse.
 *
 * Returns: %TRUE if a caller may name @field
 */
gboolean
venture_query_check_caller_field(
	VentureQuery	 *self,
	const gchar	 *field,
	GError		**error
);

/**
 * venture_query_set_search:
 * @self: a #VentureQuery
 * @text: (nullable): free text to match
 *
 * Matches @text case-insensitively against every field the record type
 * flagged searchable. Clearing it removes the constraint.
 */
void
venture_query_set_search(
	VentureQuery	*self,
	const gchar	*text
);

/**
 * venture_query_add_order:
 * @self: a #VentureQuery
 * @field: the field to sort by
 * @direction: ascending or descending
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: %TRUE if the field exists
 */
gboolean
venture_query_add_order(
	VentureQuery		 *self,
	const gchar		 *field,
	VentureSortDirection	  direction,
	GError			**error
);

/**
 * venture_query_set_limit:
 * @self: a #VentureQuery
 * @limit: the maximum number of rows, or 0 for no limit
 */
void
venture_query_set_limit(
	VentureQuery	*self,
	guint		 limit
);

/**
 * venture_query_set_offset:
 * @self: a #VentureQuery
 * @offset: how many rows to skip
 */
void
venture_query_set_offset(
	VentureQuery	*self,
	guint		 offset
);

/**
 * venture_query_set_organization:
 * @self: a #VentureQuery
 * @organization_id: the owning organisation, or 0 for every organisation
 *
 * Scopes the query to one organisation. This is applied to every query the
 * web and CLI layers issue, which is what keeps a personal entity's records
 * out of a business's reports.
 */
void
venture_query_set_organization(
	VentureQuery	*self,
	gint64		 organization_id
);

/**
 * venture_query_set_organization_tree:
 * @self: a #VentureQuery
 * @organization_ids: (array length=n_organizations): the entities to include,
 *   the first being the primary one
 * @n_organizations: how many
 *
 * Restricts the query to a set of entities rather than one.
 *
 * Entities nest: a business may hold sub-entities, and looking at the parent
 * should show everything beneath it rather than only what was filed directly
 * against the parent. Every identifier is bound as a parameter.
 */
void
venture_query_set_organization_tree(
	VentureQuery	*self,
	const gint64	*organization_ids,
	gsize		 n_organizations
);

/**
 * venture_query_set_include_deleted:
 * @self: a #VentureQuery
 * @include_deleted: whether soft-deleted records are returned
 *
 * Off by default. Records are never physically removed, so without this
 * every query would otherwise return the deleted ones too.
 */
void
venture_query_set_include_deleted(
	VentureQuery	*self,
	gboolean	 include_deleted
);

/**
 * venture_query_get_limit:
 * @self: a #VentureQuery
 *
 * Returns: the row limit, or 0 for none
 */
guint
venture_query_get_limit(VentureQuery *self);

/**
 * venture_query_apply_json:
 * @self: a #VentureQuery
 * @node: a JSON object describing filters, ordering and paging
 * @error: (out) (optional): return location for a #GError
 *
 * Applies a query description. This is the form the AI's query tool and the
 * REST API's request body both use:
 *
 * |[
 * {
 *   "filters": [ {"field": "status", "op": "eq", "value": "active"} ],
 *   "search":  "etsy",
 *   "order":   [ {"field": "occurred_at", "direction": "desc"} ],
 *   "limit":   50,
 *   "offset":  0,
 *   "period":  "this_month",
 *   "period_field": "occurred_at"
 * }
 * ]|
 *
 * Every part is validated against the record type, so a model that invents a
 * field name is told so rather than silently returning everything.
 *
 * Returns: %TRUE if the description was accepted
 */
gboolean
venture_query_apply_json(
	VentureQuery	 *self,
	JsonNode	 *node,
	GError		**error
);

/**
 * venture_query_apply_query_string:
 * @self: a #VentureQuery
 * @params: (element-type utf8 utf8): decoded URL query parameters
 * @error: (out) (optional): return location for a #GError
 *
 * Applies filters from URL query parameters. A bare `field=value` is an
 * equality test; `field__op=value` uses the named operator, so
 * `?occurred_at__gte=2026-01-01&status__in=active,paused` works.
 *
 * Returns: %TRUE if every parameter was accepted
 */
gboolean
venture_query_apply_query_string(
	VentureQuery	 *self,
	GHashTable	 *params,
	GError		**error
);

/**
 * venture_query_apply_query_string_as_read:
 * @self: a #VentureQuery
 * @params: (element-type utf8 utf8): decoded URL query parameters
 * @error: (out) (optional): return location for a #GError
 *
 * As venture_query_apply_query_string(), with every filter comparing the
 * value a record reads back as (venture_query_add_filter_as_read()): a
 * column that is NULL -- typically one a later migration added under
 * older rows -- on a field that reads a fixed value there matches what it
 * reads. `?priority=low` keeps a ticket whose priority column is NULL,
 * since it reads "low"; `?priority=high` and `?priority__is_null=true`
 * leave it out. This is what the user-facing list filters use, so they
 * agree with the record's own GET and with the LQL filter bar.
 *
 * Where the database cannot answer a filter as read (the NULL value is
 * not fixed, or the operator is like, ilike, an ordering of text or an
 * empty-text match on such a field), that one filter compares the stored
 * column, as venture_query_apply_query_string() would, rather than being
 * refused.
 *
 * Returns: %TRUE if every parameter was accepted
 */
gboolean
venture_query_apply_query_string_as_read(
	VentureQuery	 *self,
	GHashTable	 *params,
	GError		**error
);

/**
 * venture_query_to_sql:
 * @self: a #VentureQuery
 * @dialect: the target SQL dialect
 * @count_only: build a `SELECT COUNT(*)` instead of selecting rows
 * @out_params: (out) (transfer full) (element-type OrmValue): the bound
 *   parameters, in placeholder order
 *
 * Compiles the query. Every caller-supplied value is a bound parameter; no
 * caller input is ever interpolated into the returned text.
 *
 * Returns: (transfer full): the SQL statement
 */
gchar *
venture_query_to_sql(
	VentureQuery	 *self,
	OrmDialectType	  dialect,
	gboolean	  count_only,
	GList		**out_params
);

/**
 * venture_query_describe:
 * @self: a #VentureQuery
 *
 * Produces a human-readable summary of what the query will fetch, used in
 * AI confirmations and in the CLI's dry-run output so it is obvious what a
 * destructive bulk operation is about to touch.
 *
 * Returns: (transfer full): the description
 */
gchar *
venture_query_describe(VentureQuery *self);

/**
 * venture_query_get_offset:
 * @self: query
 *
 * Returns: number of rows skipped after authorization
 */
guint venture_query_get_offset(VentureQuery *self);
G_END_DECLS

#endif /* VENTURE_QUERY_H */
