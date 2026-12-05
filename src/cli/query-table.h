/*
 * query-table.h - venturectl's query result table
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The entity table (venture_cli_print_records) picks id plus a short list of
 * names. A query answer is not an entity list: its columns are whatever the
 * server named, which is often not id. This printer is only that table.
 */

#ifndef VENTURE_CLI_QUERY_TABLE_H
#define VENTURE_CLI_QUERY_TABLE_H

#include <json-glib/json-glib.h>

G_BEGIN_DECLS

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
);

G_END_DECLS

#endif /* VENTURE_CLI_QUERY_TABLE_H */
