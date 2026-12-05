/*
 * test-cli-query-table.c - the query table prints the server's columns
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * venturectl's entity table always leads with id. A query answer often has
 * no id column (describe, summarize), and that table used to print a lone
 * id header over blank cells. These feed the query renderer the document
 * the server would have sent and read what it prints.
 *
 * The renderer lives in src/cli/query-table.c, which venturectl links and
 * libventure.a does not. This file includes that translation unit, the same
 * way the binary compiles it, because the test pattern rule links only the
 * test object plus libventure.a.
 */

#include <venture.h>
#include <string.h>

#include "cli/query-table.c"

static GString *captured = NULL;

static void
capture_print(
	const gchar	*string
){
	g_string_append(captured, string);
}

static gchar *
render_query(
	const gchar	*json
){
	g_autoptr(JsonNode) document = NULL;
	gchar *text;

	document = venture_json_parse(json, NULL);
	g_assert_nonnull(document);

	captured = g_string_new("");
	g_set_print_handler(capture_print);
	venture_cli_print_query_table(document);
	g_set_print_handler(NULL);

	text = g_string_free(captured, FALSE);
	captured = NULL;

	return text;
}

static void
assert_no_lone_id(
	const gchar	*output
){
	g_auto(GStrv) lines = NULL;
	guint i;

	lines = g_strsplit(output, "\n", -1);

	for (i = 0; NULL != lines[i]; i++)
	{
		g_autofree gchar *stripped = NULL;

		stripped = g_strstrip(g_strdup(lines[i]));
		g_assert_cmpstr(stripped, !=, "id");
	}
}

/*
 * describe's columns are column/type/non_null/nulls. None of them is id,
 * and every value has to show up on its row.
 */
static void
test_describe_columns(void)
{
	g_autofree gchar *output = NULL;
	g_auto(GStrv) lines = NULL;

	output = render_query(
		"{"
		"\"columns\":["
		"{\"name\":\"column\",\"type\":\"String\"},"
		"{\"name\":\"type\",\"type\":\"String\"},"
		"{\"name\":\"non_null\",\"type\":\"Int\"},"
		"{\"name\":\"nulls\",\"type\":\"Int\"}"
		"],"
		"\"rows\":["
		"{\"column\":\"status\",\"type\":\"String\",\"non_null\":10,\"nulls\":2},"
		"{\"column\":\"title\",\"type\":\"String\",\"non_null\":12,\"nulls\":0}"
		"]"
		"}");

	g_test_message("rendered:\n%s", output);
	lines = g_strsplit(output, "\n", -1);
	g_assert_nonnull(lines[0]);
	g_assert_nonnull(lines[1]);
	g_assert_nonnull(lines[2]);
	g_assert_nonnull(strstr(lines[0], "column"));
	g_assert_nonnull(strstr(lines[0], "type"));
	g_assert_nonnull(strstr(lines[0], "non_null"));
	g_assert_nonnull(strstr(lines[0], "nulls"));
	g_assert_null(strstr(lines[0], "id"));
	g_assert_true(strstr(lines[0], "column") < strstr(lines[0], "type"));
	g_assert_true(strstr(lines[0], "type") < strstr(lines[0], "non_null"));
	g_assert_true(strstr(lines[0], "non_null") < strstr(lines[0], "nulls"));
	g_assert_nonnull(strstr(lines[1], "status"));
	g_assert_nonnull(strstr(lines[1], "String"));
	g_assert_nonnull(strstr(lines[1], "10"));
	g_assert_nonnull(strstr(lines[1], "2"));
	g_assert_nonnull(strstr(lines[2], "title"));
	g_assert_nonnull(strstr(lines[2], "String"));
	g_assert_nonnull(strstr(lines[2], "12"));
	g_assert_nonnull(strstr(lines[2], "0"));
	assert_no_lone_id(output);
}

/*
 * summarize n = count() is one column named n, not id.
 */
static void
test_summarize_column(void)
{
	g_autofree gchar *output = NULL;
	g_auto(GStrv) lines = NULL;
	g_autofree gchar *header = NULL;
	g_autofree gchar *value = NULL;

	output = render_query(
		"{"
		"\"columns\":[{\"name\":\"n\",\"type\":\"Int\"}],"
		"\"rows\":[{\"n\":4}]"
		"}");

	g_test_message("rendered:\n%s", output);
	lines = g_strsplit(output, "\n", -1);
	g_assert_nonnull(lines[0]);
	g_assert_nonnull(lines[1]);
	header = g_strstrip(g_strdup(lines[0]));
	value = g_strstrip(g_strdup(lines[1]));
	g_assert_cmpstr(header, ==, "n");
	g_assert_cmpstr(value, ==, "4");
	assert_no_lone_id(output);
}

/*
 * No columns array: the first row's keys, in order. A JSON null and a
 * missing member are blank; a string whose text is "null" is not; a
 * nested object prints as compact JSON.
 */
static void
test_cells_and_fallback(void)
{
	g_autofree gchar *output = NULL;
	g_auto(GStrv) lines = NULL;

	output = render_query(
		"{"
		"\"rows\":["
		"{\"label\":\"null\",\"gone\":null,\"meta\":{\"k\":1}},"
		"{\"label\":\"x\"}"
		"]"
		"}");

	g_test_message("rendered:\n%s", output);
	lines = g_strsplit(output, "\n", -1);
	g_assert_nonnull(lines[0]);
	g_assert_nonnull(lines[1]);
	g_assert_nonnull(lines[2]);
	g_assert_true(g_str_has_prefix(lines[0], "label"));
	g_assert_true(strstr(lines[0], "label") < strstr(lines[0], "gone"));
	g_assert_true(strstr(lines[0], "gone") < strstr(lines[0], "meta"));
	g_assert_true(g_str_has_prefix(lines[1], "null"));
	g_assert_nonnull(strstr(lines[1], "{\"k\":1}"));
	g_assert_true(g_str_has_prefix(lines[2], "x"));
	g_assert_null(strstr(lines[2], "null"));
	assert_no_lone_id(output);
}

int
main(
	int	 argc,
	char	**argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/cli/query-table/describe", test_describe_columns);
	g_test_add_func("/cli/query-table/summarize", test_summarize_column);
	g_test_add_func("/cli/query-table/cells-and-fallback", test_cells_and_fallback);
	return g_test_run();
}
