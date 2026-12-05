/*
 * query-table.c - render a venture.query/1 document as a table
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Entity listings keep venture_cli_print_records(). A query's columns are
 * the ones the server sent, so describe and summarize are readable on a
 * terminal instead of a lone id header over blank cells.
 */

#include "venture.h"

#include "cli/query-table.h"

/*
 * One cell, owned by the caller. Strings are the text itself (not a JSON
 * literal); everything else is compact JSON, and a JSON null is blank.
 * The 40-character clamp is the same one the entity table uses.
 */
static gchar *
venture_cli_query_cell(
	JsonNode	*member
){
	g_autofree gchar *cell = NULL;

	/* A missing member and a JSON null are both blank. Decided on the node,
	 * not on the rendered text, so a string whose text is "null" still
	 * prints as itself. */
	if ((NULL == member) || JSON_NODE_HOLDS_NULL(member))
		return g_strdup("");

	if (JSON_NODE_HOLDS_VALUE(member) &&
	    (G_TYPE_STRING == json_node_get_value_type(member)))
	{
		cell = g_strdup(json_node_get_string(member));
	}
	else
	{
		cell = venture_json_to_string(member, FALSE);
	}

	return venture_truncate(cell, 40);
}

/*
 * The name of one columns-array element: a string, or an object's name.
 * Returns NULL when the element does not name a column.
 */
static const gchar *
venture_cli_query_column_name(
	JsonNode	*element
){
	JsonObject *spec;
	JsonNode *name;

	if (NULL == element)
		return NULL;

	if (JSON_NODE_HOLDS_VALUE(element) &&
	    (G_TYPE_STRING == json_node_get_value_type(element)))
		return json_node_get_string(element);

	if (!JSON_NODE_HOLDS_OBJECT(element))
		return NULL;

	spec = json_node_get_object(element);
	name = json_object_get_member(spec, "name");

	if ((NULL == name) || !JSON_NODE_HOLDS_VALUE(name) ||
	    (G_TYPE_STRING != json_node_get_value_type(name)))
		return NULL;

	return json_node_get_string(name);
}

/*
 * Fills @columns from the document's columns array.
 * Returns FALSE when that array is missing or names nothing, so the caller
 * can fall back to the first row.
 */
static gboolean
venture_cli_query_columns_from_spec(
	JsonObject	*root,
	GPtrArray	*columns
){
	JsonArray *specs = NULL;
	guint i;
	guint n;

	if (!json_object_has_member(root, "columns"))
		return FALSE;

	{
		JsonNode *specs_node;

		specs_node = json_object_get_member(root, "columns");

		if ((NULL == specs_node) || !JSON_NODE_HOLDS_ARRAY(specs_node))
			return FALSE;

		specs = json_node_get_array(specs_node);
	}
	n = json_array_get_length(specs);

	if (0 == n)
		return FALSE;

	for (i = 0; i < n; i++)
	{
		const gchar *name;

		name = venture_cli_query_column_name(json_array_get_element(specs, i));

		if ((NULL != name) && ('\0' != name[0]))
			g_ptr_array_add(columns, g_strdup(name));
	}

	return columns->len > 0;
}

/*
 * Fills @columns with the first row's keys, in object order.
 */
static void
venture_cli_query_columns_from_row(
	JsonArray	*rows,
	GPtrArray	*columns
){
	JsonObject *first;
	g_autoptr(GList) members = NULL;
	GList *iter;

	if ((NULL == rows) || (0 == json_array_get_length(rows)))
		return;

	if (!JSON_NODE_HOLDS_OBJECT(json_array_get_element(rows, 0)))
		return;

	first = json_array_get_object_element(rows, 0);
	members = json_object_get_members(first);

	for (iter = members; NULL != iter; iter = iter->next)
		g_ptr_array_add(columns, g_strdup((const gchar *)iter->data));
}

/**
 * venture_cli_print_query_table:
 * @document: (nullable): a venture.query/1 object, with @columns and @rows
 *
 * Prints @document as an aligned table. Columns come from the @columns
 * array, in that order (each element's @name, or the element itself when
 * it is a string). When @columns is missing or empty, the keys of the
 * first row are used, in their order. A cell is clamped to 40 characters.
 * A null is blank; a number or boolean prints as itself; an object or
 * array prints as compact JSON.
 */
void
venture_cli_print_query_table(
	JsonNode	*document
){
	g_autoptr(GPtrArray) columns = NULL;
	JsonObject *root;
	JsonArray *rows;
	g_autofree gsize *widths = NULL;
	guint i;
	guint j;
	guint n_rows;

	if ((NULL == document) || !JSON_NODE_HOLDS_OBJECT(document))
	{
		g_autofree gchar *text = NULL;

		text = venture_json_to_string(document, TRUE);
		g_print("%s\n", text);
		return;
	}

	root = json_node_get_object(document);
	rows = NULL;

	if (json_object_has_member(root, "rows"))
	{
		JsonNode *rows_node;

		rows_node = json_object_get_member(root, "rows");

		if ((NULL != rows_node) && JSON_NODE_HOLDS_ARRAY(rows_node))
			rows = json_node_get_array(rows_node);
	}

	n_rows = (NULL != rows) ? json_array_get_length(rows) : 0;
	columns = g_ptr_array_new_with_free_func(g_free);

	if (!venture_cli_query_columns_from_spec(root, columns))
		venture_cli_query_columns_from_row(rows, columns);

	if (0 == columns->len)
		return;

	widths = g_new0(gsize, columns->len);

	for (i = 0; i < columns->len; i++)
		widths[i] = strlen((const gchar *)g_ptr_array_index(columns, i));

	for (j = 0; j < n_rows; j++)
	{
		JsonObject *record = NULL;

		if (JSON_NODE_HOLDS_OBJECT(json_array_get_element(rows, j)))
			record = json_array_get_object_element(rows, j);

		for (i = 0; i < columns->len; i++)
		{
			g_autofree gchar *cell = NULL;
			gsize length;

			cell = venture_cli_query_cell(
				(NULL != record)
					? json_object_get_member(record,
						(const gchar *)g_ptr_array_index(columns, i))
					: NULL);
			length = (NULL != cell) ? strlen(cell) : 0;

			if (length > widths[i])
				widths[i] = MIN(length, 40);
		}
	}

	for (i = 0; i < columns->len; i++)
	{
		g_print("%-*s  ", (int)widths[i],
		        (const gchar *)g_ptr_array_index(columns, i));
	}

	g_print("\n");

	for (j = 0; j < n_rows; j++)
	{
		JsonObject *record = NULL;

		if (JSON_NODE_HOLDS_OBJECT(json_array_get_element(rows, j)))
			record = json_array_get_object_element(rows, j);

		for (i = 0; i < columns->len; i++)
		{
			g_autofree gchar *cell = NULL;

			cell = venture_cli_query_cell(
				(NULL != record)
					? json_object_get_member(record,
						(const gchar *)g_ptr_array_index(columns, i))
					: NULL);
			g_print("%-*s  ", (int)widths[i],
			        (NULL != cell) ? cell : "");
		}

		g_print("\n");
	}
}
