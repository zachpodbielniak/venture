/*
 * main.c - venturectl, the VENTURE command-line client
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * venturectl drives the server over its REST API. It deliberately does not
 * open the database: one writer, one set of validation rules, one audit
 * trail. A second process writing directly would bypass all three.
 *
 * It links only libventure-core.a and yaml-glib, so `make venturectl` works
 * on a machine that cannot build the server at all.
 *
 * The output is designed to be piped. Every subcommand takes --format, the
 * default is a table for a terminal and JSON when stdout is not one, and a
 * failure sets a distinct exit code so a shell script can branch on it.
 */

#include "venture.h"

#include "cli/query-table.h"

#include <libsoup/soup.h>
#include <stdio.h>
#include <yaml-glib.h>

#include <locale.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <errno.h>

typedef struct
{
	SoupSession		*session;
	gchar			*base_url;
	gchar			*token;
	const gchar		*session_cookie;
	VentureOutputFormat	 format;
	gboolean		 quiet;

	/* Whether -f was given. The default switches to JSON when stdout is
	 * not a terminal, which is right for listings and wrong for `token
	 * mint`, whose secret is exactly the thing somebody pipes. */
	gboolean		 format_from_argv;

	/* Whether --server and --token came from the command line rather than
	 * the environment. `mcp` has to tell the difference: it refuses a
	 * token in argv, and silently ignoring one somebody passed would be
	 * worse than refusing it. */
	gboolean		 server_from_argv;
	gboolean		 token_from_argv;

	/* `mcp` only: let its write tools apply rather than hold. */
	gboolean		 apply_writes;
	gboolean		 apply_low_risk;

	/* Propose a write instead of making it. Create, update, delete and
	 * act honour it, and passing it to anything else is refused. */
	gboolean		 stage;
} VentureCli;

/* A session is interactive authority. Its private descriptor carries an exact
 * origin binding so selecting another server cannot silently disclose it. */
static gchar *
venture_cli_read_session(const gchar *path, const gchar *server, GError **error)
{
	g_autoptr(GUri) origin = NULL;
	g_autoptr(GInetAddress) address = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *contents = NULL;
	JsonNode *root, *origin_node, *cookie_node;
	JsonObject *object;
	const gchar *bound, *cookie, *host, *cursor;
	struct stat info;
	gsize used = 0;
	gint descriptor;
	gboolean valid = FALSE;
	descriptor = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
	if (descriptor < 0) goto refused;
	if (fstat(descriptor, &info) != 0 || !S_ISREG(info.st_mode) || info.st_uid != geteuid() ||
	    (info.st_mode & 0077) != 0 || info.st_nlink != 1 || info.st_size < 1 || info.st_size > 8192) goto close_file;
	contents = g_malloc0(8193);
	while (used < 8193) {
		ssize_t count = read(descriptor, contents + used, 8193 - used);
		if (count < 0 && errno == EINTR) continue;
		if (count < 0) goto close_file;
		if (count == 0) break;
		used += (gsize)count;
	}
	valid = used <= 8192 && !memchr(contents, '\0', used);
close_file:
	close(descriptor);
	if (!valid || !json_parser_load_from_data(parser, contents, used, NULL)) goto refused;
	root = json_parser_get_root(parser);
	if (!root || !JSON_NODE_HOLDS_OBJECT(root)) goto refused;
	object = json_node_get_object(root);
	origin_node = json_object_get_member(object, "origin");
	cookie_node = json_object_get_member(object, "cookie");
	if (!origin_node || !cookie_node || !JSON_NODE_HOLDS_VALUE(origin_node) || !JSON_NODE_HOLDS_VALUE(cookie_node) ||
	    json_node_get_value_type(origin_node) != G_TYPE_STRING || json_node_get_value_type(cookie_node) != G_TYPE_STRING) goto refused;
	bound = json_node_get_string(origin_node); cookie = json_node_get_string(cookie_node);
	if (g_strcmp0(bound, server) != 0) goto refused;
	origin = g_uri_parse(bound, G_URI_FLAGS_NONE, NULL);
	if (!origin || !g_uri_get_scheme(origin) || !g_uri_get_host(origin) || g_uri_get_userinfo(origin) ||
	    g_uri_get_query(origin) || g_uri_get_fragment(origin) || !venture_string_is_empty(g_uri_get_path(origin))) goto refused;
	host = g_uri_get_host(origin);
	address = g_inet_address_new_from_string(host);
	if (!g_str_equal(g_uri_get_scheme(origin), "https") &&
	    !(g_str_equal(g_uri_get_scheme(origin), "http") && address && g_inet_address_get_is_loopback(address))) goto refused;
	if (!g_str_has_prefix(cookie, "venture_session=") || !cookie[strlen("venture_session=")]) goto refused;
	for (cursor = cookie + strlen("venture_session="); *cursor; cursor++)
		if (!g_ascii_isalnum(*cursor) && !strchr(":%._~-", *cursor)) goto refused;
	return g_strdup(cookie);
refused:
	g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		"Session file must be a bounded private single-link regular JSON file with the exact HTTPS (or numeric loopback) server origin and one venture_session cookie");
	return NULL;
}

/* --- Output -------------------------------------------------------------- */

/*
 * Chooses the default output format. A terminal gets a table; a pipe gets
 * JSON, so `venturectl list sale | jq` works without a flag.
 */
static VentureOutputFormat
venture_cli_default_format(void)
{
	return isatty(STDOUT_FILENO) ? VENTURE_OUTPUT_FORMAT_TABLE
	                             : VENTURE_OUTPUT_FORMAT_JSON;
}

static void
venture_cli_print_error(const GError *error)
{
	g_printerr("venturectl: %s\n",
	           (NULL != error) ? error->message : "unknown failure");
}

/*
 * Renders an array of records as an aligned table, choosing columns from
 * what the records actually contain rather than from a hardcoded list.
 */
static void
venture_cli_print_records(
	VentureCli	*cli,
	JsonNode	*node
){
	g_autoptr(GPtrArray) columns = NULL;
	JsonArray *records;
	JsonObject *root;
	guint i;
	guint j;

	if (!JSON_NODE_HOLDS_OBJECT(node))
	{
		g_autofree gchar *text = NULL;

		text = venture_json_to_string(node, TRUE);
		g_print("%s\n", text);
		return;
	}

	root = json_node_get_object(node);

	if (!json_object_has_member(root, "records"))
	{
		g_autofree gchar *text = NULL;

		text = venture_json_to_string(node, TRUE);
		g_print("%s\n", text);
		return;
	}

	records = json_object_get_array_member(root, "records");

	if (0 == json_array_get_length(records))
	{
		if (!cli->quiet)
			g_print("No records.\n");

		return;
	}

	/*
	 * A record has forty fields and a terminal has eighty columns, so
	 * only the few that identify a row are shown. --format=json is there
	 * for everything else.
	 */
	columns = g_ptr_array_new_with_free_func(g_free);
	g_ptr_array_add(columns, g_strdup("id"));

	{
		static const gchar *const preferred[] = {
			"name", "title", "display_name", "description", "status",
			"occurred_at", NULL
		};
		JsonObject *first;
		gsize k;

		first = json_array_get_object_element(records, 0);

		for (k = 0; NULL != preferred[k]; k++)
		{
			if (json_object_has_member(first, preferred[k]))
				g_ptr_array_add(columns, g_strdup(preferred[k]));
		}
	}

	{
		g_autofree gsize *widths = NULL;

		widths = g_new0(gsize, columns->len);

		for (i = 0; i < columns->len; i++)
			widths[i] = strlen(g_ptr_array_index(columns, i));

		for (j = 0; j < json_array_get_length(records); j++)
		{
			JsonObject *record;

			record = json_array_get_object_element(records, j);

			for (i = 0; i < columns->len; i++)
			{
				g_autofree gchar *cell = NULL;
				gsize length;

				cell = venture_json_to_string(
					json_object_get_member(record,
					                       g_ptr_array_index(columns, i)),
					FALSE);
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

		for (j = 0; j < json_array_get_length(records); j++)
		{
			JsonObject *record;

			record = json_array_get_object_element(records, j);

			for (i = 0; i < columns->len; i++)
			{
				g_autofree gchar *cell = NULL;
				g_autofree gchar *trimmed = NULL;
				JsonNode *member;

				member = json_object_get_member(record,
					g_ptr_array_index(columns, i));

				if ((NULL != member) && JSON_NODE_HOLDS_VALUE(member) &&
				    (G_TYPE_STRING == json_node_get_value_type(member)))
					cell = g_strdup(json_node_get_string(member));
				else
					cell = venture_json_to_string(member, FALSE);

				if (0 == g_strcmp0(cell, "null"))
				{
					g_free(cell);
					cell = g_strdup("");
				}

				trimmed = venture_truncate(cell, 40);
				g_print("%-*s  ", (int)widths[i],
				        (NULL != trimmed) ? trimmed : "");
			}

			g_print("\n");
		}
	}

	if (!cli->quiet && json_object_has_member(root, "total"))
	{
		g_print("\n%" G_GINT64_FORMAT " total\n",
		        json_object_get_int_member(root, "total"));
	}
}

/*
 * One CSV cell from one JSON member. Money and anything else structured
 * that carries a formatted twin prints that; other structures print as
 * compact JSON, which a spreadsheet can at least hold without corrupting.
 */
static gchar *
venture_cli_csv_cell(JsonNode *member)
{
	if ((NULL == member) || JSON_NODE_HOLDS_NULL(member))
		return g_strdup("");

	if (JSON_NODE_HOLDS_VALUE(member) &&
	    (G_TYPE_STRING == json_node_get_value_type(member)))
		return g_strdup(json_node_get_string(member));

	if (JSON_NODE_HOLDS_OBJECT(member))
	{
		JsonObject *object;

		object = json_node_get_object(member);

		if (json_object_has_member(object, "formatted"))
		{
			return g_strdup(json_object_get_string_member(object,
			                                              "formatted"));
		}
	}

	return venture_json_to_string(member, FALSE);
}

/*
 * Renders a response as CSV: a list's records as rows, a single record as
 * one row. Columns come from the first record in wire order, so the header
 * matches what `describe` documents. Unlike the table, nothing is truncated
 * and every field appears -- CSV is for the spreadsheet, not the eye.
 */
static void
venture_cli_print_csv(JsonNode *node)
{
	g_autoptr(JsonArray) wrapped = NULL;
	g_autoptr(GList) members = NULL;
	JsonArray *records;
	JsonObject *root;
	JsonObject *first;
	GList *iter;
	guint length;
	guint j;

	if (!JSON_NODE_HOLDS_OBJECT(node))
	{
		g_autofree gchar *text = NULL;

		text = venture_json_to_string(node, TRUE);
		g_print("%s\n", text);
		return;
	}

	root = json_node_get_object(node);

	if (json_object_has_member(root, "records"))
	{
		records = json_object_get_array_member(root, "records");
	}
	else
	{
		/* A single record becomes a one-row sheet with the same header
		 * a list would have, so `get` and `list` outputs concatenate. */
		wrapped = json_array_new();
		json_array_add_object_element(wrapped, json_object_ref(root));
		records = wrapped;
	}

	length = json_array_get_length(records);

	if (0 == length)
		return;

	first = json_array_get_object_element(records, 0);
	members = json_object_get_members(first);

	for (iter = members; NULL != iter; iter = iter->next)
	{
		g_autofree gchar *escaped = NULL;

		escaped = venture_csv_escape(iter->data);
		g_print("%s%s", (iter == members) ? "" : ",", escaped);
	}

	g_print("\n");

	for (j = 0; j < length; j++)
	{
		JsonObject *record;

		record = json_array_get_object_element(records, j);

		for (iter = members; NULL != iter; iter = iter->next)
		{
			g_autofree gchar *cell = NULL;
			g_autofree gchar *escaped = NULL;

			cell = venture_cli_csv_cell(
				json_object_get_member(record, iter->data));
			escaped = venture_csv_escape(cell);
			g_print("%s%s", (iter == members) ? "" : ",", escaped);
		}

		g_print("\n");
	}
}

static void
venture_cli_output(
	VentureCli	*cli,
	JsonNode	*node
){
	switch (cli->format)
	{
	case VENTURE_OUTPUT_FORMAT_JSON:
	{
		g_autofree gchar *text = NULL;

		text = venture_json_to_string(node, TRUE);
		g_print("%s\n", text);
		return;
	}

	case VENTURE_OUTPUT_FORMAT_CSV:
		venture_cli_print_csv(node);
		return;

	case VENTURE_OUTPUT_FORMAT_YAML:
	{
		g_autoptr(YamlDocument) document = NULL;
		g_autoptr(YamlGenerator) generator = NULL;
		g_autofree gchar *text = NULL;

		document = yaml_document_from_json_node(node);

		if (NULL == document)
		{
			text = venture_json_to_string(node, TRUE);
			g_print("%s\n", text);
			return;
		}

		generator = yaml_generator_new();
		yaml_generator_set_document(generator, document);
		yaml_generator_set_indent(generator, 2);
		text = yaml_generator_to_data(generator, NULL, NULL);
		g_print("%s", (NULL != text) ? text : "");
		return;
	}

	case VENTURE_OUTPUT_FORMAT_TABLE:
	default:
		venture_cli_print_records(cli, node);
		return;
	}
}

/* --- HTTP ---------------------------------------------------------------- */

/*
 * Sends one request and returns the raw response body with its status.
 * Everything both decoders need -- the URL check, the bearer token, the
 * body encoding -- lives here once.
 */
static GBytes *
venture_cli_send_bytes(
	VentureCli	 *cli,
	const gchar	 *method,
	const gchar	 *path,
	GBytes		 *body,
	const gchar	 *content_type,
	guint		 *out_status,
	GError		**error
){
	g_autoptr(SoupMessage) message = NULL;
	g_autoptr(GError) local_error = NULL;
	g_autofree gchar *url = NULL;
	GBytes *response;

	url = g_strconcat(cli->base_url, path, NULL);
	message = soup_message_new(method, url);

	if (NULL == message)
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		            "\"%s\" is not a usable URL", url);
		return NULL;
	}

	if (cli->session_cookie) {
		soup_message_set_flags(message, SOUP_MESSAGE_NO_REDIRECT);
		soup_message_headers_append(soup_message_get_request_headers(message), "Cookie", cli->session_cookie);
	}

	if (NULL != cli->token)
	{
		g_autofree gchar *authorization = NULL;

		authorization = g_strconcat("Bearer ", cli->token, NULL);
		soup_message_headers_append(soup_message_get_request_headers(message),
		                            "Authorization", authorization);
	}

	if (NULL != body)
		soup_message_set_request_body_from_bytes(message, content_type, body);

	response = soup_session_send_and_read(cli->session, message, NULL,
	                                      &local_error);

	if (NULL == response)
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_NETWORK,
		            "Cannot reach %s: %s", cli->base_url,
		            local_error->message);
		return NULL;
	}

	*out_status = soup_message_get_status(message);

	return response;
}

/* Sends a JSON body, or none. */
static GBytes *
venture_cli_send(
	VentureCli	 *cli,
	const gchar	 *method,
	const gchar	 *path,
	JsonNode	 *body,
	guint		 *out_status,
	GError		**error
){
	g_autoptr(GBytes) bytes = NULL;

	if (NULL != body)
	{
		g_autofree gchar *encoded = NULL;

		encoded = venture_json_to_string(body, FALSE);
		bytes = g_bytes_new(encoded, strlen(encoded));
	}

	return venture_cli_send_bytes(cli, method, path, bytes, "application/json", out_status, error);
}

/*
 * Copies a response body into a string, never NULL.
 *
 * An empty GBytes may carry a NULL data pointer, and g_strndup(NULL, 0)
 * returns NULL -- which reached venture_json_parse() and aborted the
 * client on a 302 with no body (VENTURE #647). An empty body is "".
 */
static gchar *
venture_cli_bytes_text(
	GBytes	*response
){
	gconstpointer data;
	gsize size;

	data = g_bytes_get_data(response, &size);

	if ((NULL == data) || (0 == size))
		return g_strdup("");

	return g_strndup((const gchar *)data, size);
}

/*
 * Turns a JSON error body back into a real #GError with its original code,
 * so a failure deep in the server surfaces here with the same meaning and
 * the same exit status it would have had locally.
 */
static void
venture_cli_error_from_body(
	const gchar	 *text,
	GError		**error
){
	g_autoptr(JsonNode) node = NULL;
	JsonObject *object = NULL;
	const gchar *slug;
	const gchar *message_text;
	VentureError code;

	/* An empty error body is still an error, just one with nothing to
	 * decode; parsing it would only complain. */
	if ((NULL != text) && ('\0' != text[0]))
		node = venture_json_parse(text, NULL);

	if ((NULL != node) && JSON_NODE_HOLDS_OBJECT(node))
		object = json_node_get_object(node);

	slug = (NULL != object)
		? venture_json_object_get_string(object, "error", NULL) : NULL;
	message_text = (NULL != object)
		? venture_json_object_get_string(object, "message", NULL) : NULL;

	if ((NULL == slug) || !venture_error_from_slug(slug, &code))
		code = VENTURE_ERROR_FAILED;

	g_set_error(error, VENTURE_ERROR, code, "%s",
	            (NULL != message_text) ? message_text
	                                   : "the request failed");
}

/*
 * Performs a request and decodes the JSON response.
 */
static JsonNode *
venture_cli_request(
	VentureCli	 *cli,
	const gchar	 *method,
	const gchar	 *path,
	JsonNode	 *body,
	GError		**error
){
	g_autoptr(GBytes) response = NULL;
	g_autofree gchar *text = NULL;
	JsonNode *node;
	guint status;

	response = venture_cli_send(cli, method, path, body, &status, error);

	if (NULL == response)
		return NULL;

	text = venture_cli_bytes_text(response);

	if (status >= 400)
	{
		venture_cli_error_from_body(text, error);
		return NULL;
	}

	if ('\0' == text[0])
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_SERIALIZATION,
		            "The server returned an empty response (HTTP %u)",
		            status);
		return NULL;
	}

	node = venture_json_parse(text, NULL);

	if (NULL == node)
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_SERIALIZATION,
		            "The server returned something that is not JSON (HTTP %u)",
		            status);
		return NULL;
	}

	return node;
}

/*
 * Fetches a path and returns the body untouched, for responses the server
 * has already rendered -- a report's CSV comes back exactly as the web
 * export would produce it. Failures still decode as JSON errors.
 */
static gchar *
venture_cli_request_text(
	VentureCli	 *cli,
	const gchar	 *path,
	GError		**error
){
	g_autoptr(GBytes) response = NULL;
	g_autofree gchar *text = NULL;
	guint status;

	response = venture_cli_send(cli, "GET", path, NULL, &status, error);

	if (NULL == response)
		return NULL;

	text = venture_cli_bytes_text(response);

	if (status >= 400)
	{
		venture_cli_error_from_body(text, error);
		return NULL;
	}

	return g_steal_pointer(&text);
}

/*
 * Fetches a path and returns the bytes untouched.
 *
 * Distinct from venture_cli_request_text() because an archive is not text:
 * g_strndup'ing it is fine, but every consumer of that string measures it
 * with strlen and stops at the first NUL, which for a zip is within the
 * first few bytes. Failures are still JSON, and are decoded from a copy.
 */
static GBytes *
venture_cli_request_bytes(
	VentureCli	 *cli,
	const gchar	 *method,
	const gchar	 *path,
	GError		**error
){
	g_autoptr(GBytes) response = NULL;
	guint status;

	response = venture_cli_send(cli, method, path, NULL, &status, error);

	if (NULL == response)
		return NULL;

	if (status >= 400)
	{
		g_autofree gchar *text = NULL;

		text = venture_cli_bytes_text(response);
		venture_cli_error_from_body(text, error);

		return NULL;
	}

	return g_steal_pointer(&response);
}

/* --- Subcommands --------------------------------------------------------- */

/*
 * Turns `key=value` arguments into a JSON object for create and update.
 * Values stay strings; the server's decoder is tolerant and knows each
 * field's real type, so the CLI does not have to guess.
 *
 * `attributes.NAME=value` goes into the nested `attributes` object instead.
 * That bag is where a venture type's declared fields live, and a type that
 * declares a required one refuses a venture created without it -- so it has
 * to be writable in the same request that creates the record, not patched
 * on afterwards. It is generic: any record's attribute bag, no per-type verb.
 *
 * Only pairs get here: venture_cli_check_args() has refused anything else
 * before the command ran, so there is nothing to report.
 */
static JsonNode *
venture_cli_values_from_args(
	gchar	**args,
	gint	  first
){
	g_autoptr(JsonObject) object = NULL;
	JsonNode *root;
	gint i;

	object = json_object_new();

	for (i = first; (NULL != args) && (NULL != args[i]); i++)
	{
		g_auto(GStrv) parts = NULL;

		parts = g_strsplit(args[i], "=", 2);

		if ((NULL == parts[0]) || (NULL == parts[1]))
			continue;

		if (g_str_has_prefix(parts[0], "attributes.") &&
		    ('\0' != parts[0][strlen("attributes.")]))
		{
			JsonObject *attributes;

			if (!json_object_has_member(object, "attributes") ||
			    !JSON_NODE_HOLDS_OBJECT(json_object_get_member(object,
			                                                   "attributes")))
			{
				json_object_set_object_member(object, "attributes",
				                              json_object_new());
			}

			attributes = json_object_get_object_member(object,
			                                           "attributes");
			json_object_set_string_member(attributes,
				parts[0] + strlen("attributes."), parts[1]);
			continue;
		}

		json_object_set_string_member(object, parts[0], parts[1]);
	}

	root = json_node_new(JSON_NODE_OBJECT);
	json_node_set_object(root, object);

	return root;
}

#include "cli/venture-cli-arguments.inc"
#include "payables/venture-payables-cli.inc"
#include "goods/venture-goods-cli.inc"
#include "portal/venture-supplier-portal-cli.inc"
#include "fields/venture-custom-fields-cli.inc"
#include "close/venture-close-cli.inc"
#include "tax/venture-tax-cli.inc"
#include "capture/venture-capture-cli.inc"
#include "cutover/venture-cutover-cli.inc"
#include "claims/venture-claims-cli.inc"
#include "payroll/venture-payroll-cli.inc"
#include "accounting/venture-accounting-cli.inc"
#include "budgets/venture-budget-cli.inc"
#include "equity/venture-equity-cli.inc"
#include "group/venture-group-cli.inc"

static gint
venture_cli_command_list(
	VentureCli	 *cli,
	gchar		**args,
	GError		**error
){
	g_autoptr(JsonNode) node = NULL;
	g_autoptr(GString) path = NULL;
	gint i;

	if ((NULL == args) || (NULL == args[1]))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		                    "Which record type? Try: venturectl types");
		return -1;
	}

	path = g_string_new("/api/v1/");
	g_string_append_uri_escaped(path, args[1], NULL, FALSE);

	/* Remaining `key=value` arguments become query parameters, so
	 * `venturectl list sale status__eq=active limit=10` reads naturally. */
	for (i = 2; NULL != args[i]; i++)
	{
		g_auto(GStrv) parts = NULL;

		parts = g_strsplit(args[i], "=", 2);

		if ((NULL == parts[0]) || (NULL == parts[1]))
			continue;

		g_string_append_c(path, (2 == i) ? '?' : '&');
		g_string_append_uri_escaped(path, parts[0], NULL, FALSE);
		g_string_append_c(path, '=');
		g_string_append_uri_escaped(path, parts[1], NULL, FALSE);
	}

	node = venture_cli_request(cli, "GET", path->str, NULL, error);

	if (NULL == node)
		return -1;

	venture_cli_output(cli, node);

	return 0;
}

static gint
venture_cli_command_get(
	VentureCli	 *cli,
	gchar		**args,
	GError		**error
){
	g_autoptr(JsonNode) node = NULL;
	g_autofree gchar *path = NULL;

	if ((NULL == args) || (NULL == args[1]) || (NULL == args[2]))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		                    "Usage: venturectl get <type> <id>");
		return -1;
	}

	path = g_strdup_printf("/api/v1/%s/%s", args[1], args[2]);
	node = venture_cli_request(cli, "GET", path, NULL, error);

	if (NULL == node)
		return -1;

	/* A single record has nothing to tabulate, so the table default
	 * prints it in full as JSON. An explicitly requested format is
	 * honoured: -f csv on a get produces a one-row sheet. */
	if (VENTURE_OUTPUT_FORMAT_TABLE == cli->format)
	{
		g_autofree gchar *text = NULL;

		text = venture_json_to_string(node, TRUE);
		g_print("%s\n", text);
	}
	else
	{
		venture_cli_output(cli, node);
	}

	return 0;
}

/*
 * The path a write goes to, with `?stage=1` when --stage was passed.
 *
 * One function for the three write commands, so they cannot disagree about
 * the spelling -- and so a command that forgot it would be a missing call
 * rather than a missing string.
 */
static gchar *
venture_cli_write_path(
	VentureCli	*cli,
	const gchar	*path
){
	if (cli->stage)
		return g_strconcat(path, "?stage=1", NULL);

	return g_strdup(path);
}

/*
 * Whether a reply says the change was staged rather than made.
 *
 * Read from the reply, never from the flag: a server that ignored the
 * parameter answers with the record it just wrote, and reporting that as
 * waiting for approval would send somebody looking for a decision nobody
 * has to make while the figure sits in the accounts.
 */
static gboolean
venture_cli_report_staged(
	VentureCli	*cli,
	JsonNode	*node
){
	JsonObject *object;
	JsonObject *confirmation;

	if (!JSON_NODE_HOLDS_OBJECT(node))
		return FALSE;

	object = json_node_get_object(node);

	if (!json_object_get_boolean_member_with_default(object, "staged", FALSE))
		return FALSE;

	if (cli->quiet)
		return TRUE;

	confirmation = json_object_has_member(object, "confirmation")
		? json_object_get_object_member(object, "confirmation") : NULL;

	{
		const gchar *id;

		id = (NULL != confirmation)
			? venture_json_object_get_string(confirmation, "id", "?") : "?";

		g_print("Not applied. It is waiting for approval as %s.\n", id);
		g_print("  approve: POST /api/v1/confirmations/%s/approve\n", id);
		g_print("  reject:  POST /api/v1/confirmations/%s/reject\n", id);
	}

	return TRUE;
}

static gint
venture_cli_command_create(
	VentureCli	 *cli,
	gchar		**args,
	GError		**error
){
	g_autoptr(JsonNode) values = NULL;
	g_autoptr(JsonNode) node = NULL;
	g_autofree gchar *path = NULL;

	if ((NULL == args) || (NULL == args[1]))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		                    "Usage: venturectl create <type> field=value ...");
		return -1;
	}

	values = venture_cli_values_from_args(args, 2);
	{
		g_autofree gchar *base = NULL;

		base = g_strdup_printf("/api/v1/%s", args[1]);
		path = venture_cli_write_path(cli, base);
	}

	node = venture_cli_request(cli, "POST", path, values, error);

	if (NULL == node)
		return -1;

	venture_cli_report_staged(cli, node);

	{
		g_autofree gchar *text = NULL;

		text = venture_json_to_string(node, TRUE);
		g_print("%s\n", text);
	}

	return 0;
}

static gint
venture_cli_command_update(
	VentureCli	 *cli,
	gchar		**args,
	GError		**error
){
	g_autoptr(JsonNode) values = NULL;
	g_autoptr(JsonNode) node = NULL;
	g_autofree gchar *path = NULL;

	if ((NULL == args) || (NULL == args[1]) || (NULL == args[2]))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		                    "Usage: venturectl update <type> <id> field=value ...");
		return -1;
	}

	/* An update of nothing is answered with the record as it was, which
	 * reads like a change that took. */
	if (NULL == args[3])
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		                    "No field to change. Usage: venturectl update <type> <id> field=value ...");
		return -1;
	}

	values = venture_cli_values_from_args(args, 3);
	{
		g_autofree gchar *base = NULL;

		base = g_strdup_printf("/api/v1/%s/%s", args[1], args[2]);
		path = venture_cli_write_path(cli, base);
	}

	node = venture_cli_request(cli, "PATCH", path, values, error);

	if (NULL == node)
		return -1;

	venture_cli_report_staged(cli, node);

	{
		g_autofree gchar *text = NULL;

		text = venture_json_to_string(node, TRUE);
		g_print("%s\n", text);
	}

	return 0;
}

static gint
venture_cli_command_delete(
	VentureCli	 *cli,
	gchar		**args,
	GError		**error
){
	g_autoptr(JsonNode) node = NULL;
	g_autofree gchar *path = NULL;

	if ((NULL == args) || (NULL == args[1]) || (NULL == args[2]))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		                    "Usage: venturectl delete <type> <id>");
		return -1;
	}

	{
		g_autofree gchar *base = NULL;

		base = g_strdup_printf("/api/v1/%s/%s", args[1], args[2]);
		path = venture_cli_write_path(cli, base);
	}

	node = venture_cli_request(cli, "DELETE", path, NULL, error);

	if (NULL == node)
		return -1;

	/* Never "Deleted" for a change that is only waiting to be: the
	 * sentence is the whole of what most callers read. */
	if (venture_cli_report_staged(cli, node))
		return 0;

	if (!cli->quiet)
		g_print("Deleted %s %s. This is recoverable.\n", args[1], args[2]);

	return 0;
}

static gint
venture_cli_command_restore(
	VentureCli	 *cli,
	gchar		**args,
	GError		**error
){
	g_autoptr(JsonNode) node = NULL;
	g_autofree gchar *path = NULL;

	if ((NULL == args) || (NULL == args[1]) || (NULL == args[2]))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		                    "Usage: venturectl restore <type> <id>");
		return -1;
	}

	path = g_strdup_printf("/api/v1/%s/%s/restore", args[1], args[2]);
	node = venture_cli_request(cli, "POST", path, NULL, error);

	if (NULL == node)
		return -1;

	venture_cli_output(cli, node);

	return 0;
}

/*
 * Reads a secret from standard input.
 *
 * Not from argv, and there is no flag to put one there. A command line is
 * visible to every process on the host through /proc and lands in the
 * shell's history file; a secret that has been in either is a secret that
 * has to be rotated. Standard input goes to this process and nowhere else.
 *
 *   venturectl forge settings 1 < protected-settings.json
 *
 * A trailing newline is stripped, because every way of producing one of
 * these adds it and no forge token ends in whitespace.
 */
static gchar *
venture_cli_read_secret(GError **error)
{
	g_autoptr(GString) buffer = NULL;
	gchar chunk[1024];
	gsize got;

	buffer = g_string_new(NULL);

	while (0 < (got = fread(chunk, 1, sizeof(chunk), stdin)))
	{
		if (buffer->len + got > 32768)
		{
			g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION, "Credential settings input exceeds 32 KiB");
			return NULL;
		}
		g_string_append_len(buffer, chunk, (gssize)got);
	}

	if (ferror(stdin))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_FAILED,
		                    "Could not read the secret from standard input");
		return NULL;
	}

	while ((buffer->len > 0) &&
	       (('\n' == buffer->str[buffer->len - 1]) ||
	        ('\r' == buffer->str[buffer->len - 1])))
		g_string_truncate(buffer, buffer->len - 1);

	return g_string_free(g_steal_pointer(&buffer), FALSE);
}

/*
 * venturectl forge settings|verify ID (legacy setters refuse)
 *
 * The one command group that is not generic over record types, and it earns
 * the exception: a credential is not a field with a flag on it. Each kind
 * has its own correct way of being set -- a password must be hashed, a
 * forge token must not be -- so a generic "write this sensitive field"
 * command would be a way to get one of them wrong.
 */
static gint
venture_cli_command_forge(
	VentureCli	 *cli,
	gchar		**args,
	GError		**error
){
	g_autoptr(JsonNode) node = NULL;
	g_autoptr(JsonNode) body = NULL;
	g_autofree gchar *secret = NULL;
	g_autofree gchar *path = NULL;
	const gchar *action;
	const gchar *id;

	action = (NULL != args[1]) ? args[1] : NULL;
	id = (NULL != args[1]) ? args[2] : NULL;

	if ((NULL == action) || (NULL == id))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		                    "Usage: venturectl forge settings|verify <id>\n"
		                    "       settings reads a JSON body from standard "
		                    "input; set-token and set-secret are retired");
		return -1;
	}

	if (0 == g_strcmp0(action, "settings"))
	{
		secret = venture_cli_read_secret(error);
		if (!secret) return -1;
		body = venture_json_parse(secret, error);
		if (!body) return -1;
		path = g_strdup_printf("/api/v1/forge/%s/settings", id);
		node = venture_cli_request(cli, "POST", path, body, error);
		if (!node) return -1;
		venture_cli_output(cli, node);
		return 0;
	}

	if (0 == g_strcmp0(action, "verify"))
	{
		path = g_strdup_printf("/api/v1/forge/%s/verify", id);
		node = venture_cli_request(cli, "POST", path, NULL, error);

		if (NULL == node)
			return -1;

		venture_cli_output(cli, node);

		return 0;
	}

	if ((0 == g_strcmp0(action, "set-token")) ||
	    (0 == g_strcmp0(action, "set-secret")))
	{
		/* Retired: credentials live in the organization-scoped binding.
		 * Refuse before reading standard input so no secret is read
		 * only to be sent to an endpoint that no longer accepts it. */
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		            "\"%s\" is retired. Use forge settings <id> with a "
		            "JSON body on standard input.", action);
		return -1;
	}

	g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
	            "\"%s\" is not a forge action. Try settings "
	            "or verify.", action);
	return -1;
}

/*
 * `query LQL [explain=true] [organization_id=N]` - one LQL query, through
 * POST /api/v1/query, so the rows are exactly the API's (docs/lql.org).
 *
 * -f json prints the venture.query/1 document as the server sent it; -f
 * csv asks the server for its CSV and prints it untouched, so the file is
 * the API's own; -f yaml is the document as YAML; the table prints the
 * rows (or the plan, with explain=true).
 */
static gint
venture_cli_command_query(
	VentureCli	 *cli,
	gchar		**args,
	GError		**error
){
	g_autoptr(JsonBuilder) builder = NULL;
	g_autoptr(JsonNode) body = NULL;
	g_autoptr(JsonNode) node = NULL;
	g_autoptr(GString) path = NULL;
	gboolean explain = FALSE;
	gboolean csv;
	guint i;

	if ((NULL == args[1]) || ('\0' == args[1][0]))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		                    "Which query? venturectl query 'fetch ticket | summarize "
		                    "n = count(), by: {status}'");
		return -1;
	}

	path = g_string_new("/api/v1/query");

	/* key=value after the query, as every other command takes options. */
	for (i = 2; NULL != args[i]; i++)
	{
		if (0 == g_strcmp0(args[i], "explain=true"))
		{
			explain = TRUE;
		}
		else if (g_str_has_prefix(args[i], "organization_id="))
		{
			g_string_append(path, "?organization_id=");
			g_string_append_uri_escaped(path, args[i] + strlen("organization_id="), NULL, FALSE);
		}
		else
		{
			g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
			            "\"%s\" is not a query option; query takes explain=true and "
			            "organization_id=N after the query (quote the query as one argument)",
			            args[i]);
			return -1;
		}
	}

	csv = (VENTURE_OUTPUT_FORMAT_CSV == cli->format) && !explain;

	builder = json_builder_new();
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "query");
	json_builder_add_string_value(builder, args[1]);
	json_builder_set_member_name(builder, "format");
	json_builder_add_string_value(builder, csv ? "csv" : "json");
	json_builder_set_member_name(builder, "explain");
	json_builder_add_boolean_value(builder, explain);
	json_builder_end_object(builder);
	body = json_builder_get_root(builder);

	/* CSV is the server's rendering, printed as it came. */
	if (csv)
	{
		g_autoptr(GBytes) response = NULL;
		g_autofree gchar *text = NULL;
		guint status = 0;

		response = venture_cli_send(cli, "POST", path->str, body, &status, error);

		if (NULL == response)
			return -1;

		text = venture_cli_bytes_text(response);

		if (status >= 400)
		{
			venture_cli_error_from_body(text, error);
			return -1;
		}

		g_print("%s", text);
		return 0;
	}

	node = venture_cli_request(cli, "POST", path->str, body, error);

	if (NULL == node)
		return -1;

	if (VENTURE_OUTPUT_FORMAT_TABLE != cli->format)
	{
		venture_cli_output(cli, node);
		return 0;
	}

	/* The table: the plan, or the rows under the answer's own columns. */
	{
		JsonObject *root = json_node_get_object(node);
		JsonNode *rows_node = NULL;
		JsonArray *rows = NULL;

		if (explain && json_object_has_member(root, "explain") &&
		    !json_object_get_null_member(root, "explain"))
		{
			g_print("%s\n", json_object_get_string_member(root, "explain"));
			return 0;
		}

		if (json_object_has_member(root, "rows"))
			rows_node = json_object_get_member(root, "rows");

		if ((NULL != rows_node) && JSON_NODE_HOLDS_ARRAY(rows_node))
			rows = json_node_get_array(rows_node);

		if ((NULL == rows) || (0 == json_array_get_length(rows)))
		{
			g_print("(no rows)\n");
			return 0;
		}

		venture_cli_print_query_table(node);
	}

	return 0;
}

static gint venture_cli_command_report_packs(VentureCli *cli, gchar **args, GError **error);

static gint
venture_cli_command_report(
	VentureCli	 *cli,
	gchar		**args,
	GError		**error
){
	g_autoptr(JsonNode) node = NULL;
	g_autoptr(GString) path = NULL;
	gboolean omitted;

	/* "packs" is a business action on scheduled packs, not a report name. */
	if ((NULL != args) && (NULL != args[1]) && (0 == g_strcmp0(args[1], "packs")))
		return venture_cli_command_report_packs(cli, args, error);

	if ((NULL == args) || (NULL == args[1]))
	{
		/* With no report named, list what there is rather than erroring:
		 * that is what the operator wanted to know. */
		node = venture_cli_request(cli, "GET", "/api/v1/reports", NULL, error);

		if (NULL == node)
			return -1;

		{
			JsonArray *reports;
			guint i;

			reports = json_node_get_array(node);

			for (i = 0; i < json_array_get_length(reports); i++)
			{
				JsonObject *report;

				report = json_array_get_object_element(reports, i);
				g_print("%-14s %s\n",
				        json_object_get_string_member(report, "name"),
				        json_object_get_string_member(report, "description"));
			}
		}

		return 0;
	}

	path = g_string_new("/api/v1/reports/");
	g_string_append_uri_escaped(path, args[1], NULL, FALSE);

	/* A period never contains "=", so "report holdings organization_id=2"
	 * is options with the report's default period, not a period nobody
	 * recognises. The first option then opens the query string. */
	omitted = (NULL != args[2]) && (NULL != strchr(args[2], '='));
	g_string_append(path, "?period=");

	if ((NULL != args[2]) && !omitted)
		g_string_append_uri_escaped(path, args[2], NULL, FALSE);
	else
		g_string_append(path, "this_month");

	if (NULL != args[2])
	{
		guint i;
		for (i = omitted ? 2 : 3; NULL != args[i]; i++)
		{
			g_auto(GStrv) parts = g_strsplit(args[i], "=", 2);
			if ((NULL == parts[1]) ||
				((0 != g_strcmp0(parts[0], "as_of")) && (0 != g_strcmp0(parts[0], "organization_id")) &&
				 (0 != g_strcmp0(parts[0], "customer_id")) && (0 != g_strcmp0(parts[0], "currency")) &&
				 (0 != g_strcmp0(parts[0], "venture_id")) && (0 != g_strcmp0(parts[0], "group_by")) &&
				 (0 != g_strcmp0(parts[0], "compare_to")) && (0 != g_strcmp0(parts[0], "account_id")) &&
				 (0 != g_strcmp0(parts[0], "basis")) && (0 != g_strcmp0(parts[0], "dimension")) &&
				 (0 != g_strcmp0(parts[0], "vendor_id")) && (0 != g_strcmp0(parts[0], "pipeline_id")) && (0 != g_strcmp0(parts[0], "owner")) &&
				 (0 != g_strcmp0(parts[0], "days")) &&
				 (0 != g_strcmp0(parts[0], "by")) &&
				 (0 != g_strcmp0(parts[0], "weeks")) &&
				 (0 != g_strcmp0(parts[0], "band_size")) &&
				 (0 != g_strcmp0(parts[0], "band")) &&
				 (0 != g_strcmp0(parts[0], "sort")) &&
				 (0 != g_strcmp0(parts[0], "min_tickets")) &&
				 (0 != g_strcmp0(parts[0], "company")) &&
				 (0 != g_strcmp0(parts[0], "product")) &&
				 (0 != g_strcmp0(parts[0], "bucket")) &&
				 (0 != g_strcmp0(parts[0], "model")) &&
				 (0 != g_strcmp0(parts[0], "details")) &&
				 (0 != g_strcmp0(parts[0], "type")) &&
				 (0 != g_strcmp0(parts[0], "measure")) &&
				 (0 != g_strcmp0(parts[0], "aggregate")) &&
				 (0 != g_strcmp0(parts[0], "date_field")) &&
				 (0 != g_strcmp0(parts[0], "filter")) &&
				 (0 != g_strcmp0(parts[0], "per")) &&
				 (0 != g_strcmp0(parts[0], "category_depth")) &&
				 (0 != g_strcmp0(parts[0], "product_id")) &&
				 (0 != g_strcmp0(parts[0], "source")) &&
				 (0 != g_strcmp0(parts[0], "price_source")) &&
				 (0 != g_strcmp0(parts[0], "category_id")) &&
				 (0 != g_strcmp0(parts[0], "goal_id")) &&
				 (0 != g_strcmp0(parts[0], "milestone_id")) &&
				 (0 != g_strcmp0(parts[0], "form_id")) &&
				 (0 != g_strcmp0(parts[0], "language")) &&
				 (0 != g_strcmp0(parts[0], "location_id")) &&
				 (0 != g_strcmp0(parts[0], "status")) &&
				 (0 != g_strcmp0(parts[0], "include_on_hand")) &&
				 (0 != g_strcmp0(parts[0], "data_source_id")) &&
				 (0 != g_strcmp0(parts[0], "venue")) &&
				 (0 != g_strcmp0(parts[0], "group_key")) &&
				 (0 != g_strcmp0(parts[0], "category_path")) &&
				 (0 != g_strcmp0(parts[0], "min_value")) &&
				 (0 != g_strcmp0(parts[0], "max_pct")) &&
				 (0 != g_strcmp0(parts[0], "top")) &&
				 (0 != g_strcmp0(parts[0], "watchlist_id")) &&
				 (0 != g_strcmp0(parts[0], "strategy")) &&
				 (0 != g_strcmp0(parts[0], "kind")) &&
				 (0 != g_strcmp0(parts[0], "buy_venues")) &&
				 (0 != g_strcmp0(parts[0], "sell_venues")) &&
				 (0 != g_strcmp0(parts[0], "instrument")) &&
				 (0 != g_strcmp0(parts[0], "sell_basis")) &&
				 (0 != g_strcmp0(parts[0], "total_stake")) &&
				 (0 != g_strcmp0(parts[0], "min_profit")) &&
				 (0 != g_strcmp0(parts[0], "min_roi")) &&
				 (0 != g_strcmp0(parts[0], "min_sale_rate")) &&
				 (0 != g_strcmp0(parts[0], "max_capital")) &&
				 (0 != g_strcmp0(parts[0], "max_buy_pct")) &&
				 (0 != g_strcmp0(parts[0], "min_confidence")) &&
				 (0 != g_strcmp0(parts[0], "share")) &&
				 (0 != g_strcmp0(parts[0], "preset_id")) &&
				 (0 != g_strcmp0(parts[0], "recipe_id")) &&
				 (0 != g_strcmp0(parts[0], "recipe_category_id")) &&
				 (0 != g_strcmp0(parts[0], "units")) &&
				 (0 != g_strcmp0(parts[0], "buy_sources")) &&
				 (0 != g_strcmp0(parts[0], "max_age_hours")) &&
				 (0 != g_strcmp0(parts[0], "account_key")) &&
				 (0 != g_strcmp0(parts[0], "place")) &&
				 (0 != g_strcmp0(parts[0], "expiring_hours")) &&
				 (0 != g_strcmp0(parts[0], "mail_days")) &&
				 (0 != g_strcmp0(parts[0], "stale_days")) &&
				 (0 != g_strcmp0(parts[0], "dead_days")) &&
				 (0 != g_strcmp0(parts[0], "login"))))
			{
				g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
					"Report options after the period: as_of, organization_id, customer_id, currency, venture_id, group_by, compare_to, account_id, vendor_id, pipeline_id, owner, basis, dimension, days, by, weeks, band_size, band, sort, min_tickets, company, product, bucket, model, details, type, measure, aggregate, date_field, filter, per, category_depth, product_id, source, price_source, category_id, goal_id, milestone_id, location_id, status, include_on_hand, data_source_id, venue, group_key, category_path, min_value, max_pct, top, watchlist_id, strategy, kind, buy_venues, sell_venues, instrument, sell_basis, total_stake, min_profit, min_roi, min_sale_rate, max_capital, max_buy_pct, min_confidence, share, preset_id, recipe_id, recipe_category_id, units, buy_sources, max_age_hours, account_key, place, expiring_hours, mail_days, stale_days, dead_days, login, form_id, language");
				return -1;
			}
			g_string_append_c(path, '&');
			g_string_append_uri_escaped(path, parts[0], NULL, FALSE);
			g_string_append_c(path, '=');
			g_string_append_uri_escaped(path, parts[1], NULL, FALSE);
		}
	}

	/* The server already renders a report as CSV for the web export, so
	 * -f csv passes the body through rather than re-deriving it here and
	 * risking two renderings that disagree. */
	if (VENTURE_OUTPUT_FORMAT_CSV == cli->format)
	{
		g_autofree gchar *text = NULL;

		g_string_append(path, "&format=csv");

		text = venture_cli_request_text(cli, path->str, error);

		if (NULL == text)
			return -1;

		g_print("%s", text);

		return 0;
	}

	node = venture_cli_request(cli, "GET", path->str, NULL, error);

	if (NULL == node)
		return -1;

	{
		g_autofree gchar *text = NULL;

		text = venture_json_to_string(node, TRUE);
		g_print("%s\n", text);
	}

	return 0;
}

static gint
venture_cli_command_types(
	VentureCli	 *cli,
	gchar		**args,
	GError		**error
){
	g_autoptr(JsonNode) node = NULL;
	g_autofree gchar *path = NULL;

	path = (NULL != args[1])
		? g_strdup_printf("/api/v1/schema/%s", args[1])
		: g_strdup("/api/v1/schema");

	node = venture_cli_request(cli, "GET", path, NULL, error);

	if (NULL == node)
		return -1;

	if (NULL != args[1])
	{
		JsonObject *description;
		JsonArray *fields;
		guint i;

		description = json_node_get_object(node);
		fields = json_object_get_array_member(description, "fields");

		g_print("%s (table %s)\n\n",
		        json_object_get_string_member(description, "name"),
		        json_object_get_string_member(description, "table"));

		for (i = 0; i < json_array_get_length(fields); i++)
		{
			JsonObject *field;
			g_autoptr(GString) detail = NULL;
			g_autofree gchar *wire = NULL;
			const gchar *name;
			const gchar *type;

			field = json_array_get_object_element(fields, i);
			name = json_object_get_string_member(field, "name");
			type = json_object_get_string_member(field, "type");

			/*
			 * Printed in the spelling you have to type.
			 *
			 * Properties are `forge-id` in C and `forge_id` on the
			 * wire, and this is the one place a person or an agent
			 * looks up a field name before using it. Showing the C
			 * spelling here sends them to write `forge-id=1`, which
			 * the server ignores field by field -- the record saves
			 * and the value simply is not there.
			 */
			wire = g_strdelimit(g_strdup(name), "-", '_');

			detail = g_string_new(NULL);

			if (json_object_get_boolean_member(field, "required"))
				g_string_append(detail, " required");

			/* What a reference points at. Without this the type says
			 * "reference" and leaves you to guess which table. */
			if (json_object_has_member(field, "references"))
			{
				g_string_append_printf(detail, " -> %s",
					json_object_get_string_member(field, "references"));
			}

			/* And what an enum will actually accept. */
			if (json_object_has_member(field, "choices"))
			{
				JsonArray *choices;
				guint c;

				choices = json_object_get_array_member(field, "choices");
				g_string_append(detail, " [");

				for (c = 0; c < json_array_get_length(choices); c++)
				{
					JsonObject *choice;

					choice = json_array_get_object_element(choices, c);

					if (c > 0)
						g_string_append_c(detail, '|');

					g_string_append(detail,
						json_object_get_string_member(choice, "value"));
				}

				g_string_append_c(detail, ']');
			}

			g_print("  %-26s %-10s%s\n", wire, type, detail->str);

			if (json_object_has_member(field, "help"))
			{
				const gchar *help;

				help = json_object_get_string_member(field, "help");

				if ((NULL != help) && ('\0' != help[0]))
					g_print("  %-26s %s\n", "", help);
			}
		}

		return 0;
	}

	{
		JsonArray *types;
		guint i;

		types = json_node_get_array(node);

		for (i = 0; i < json_array_get_length(types); i++)
		{
			JsonObject *type;

			type = json_array_get_object_element(types, i);
			g_print("%s\n", json_object_get_string_member(type, "name"));
		}
	}

	return 0;
}

/*
 * venturectl kb search|sync|reindex|export
 *
 * A verb family rather than a per-type subcommand: knowledge bases are
 * ordinary record types, so `list kb_article` and `create knowledge_base`
 * already work and nothing here duplicates them. What these four do is the
 * part that is not CRUD -- retrieval, and the three operations that keep an
 * index in step with the world.
 */
static gint
venture_cli_command_kb(
	VentureCli	 *cli,
	gchar		**args,
	GError		**error
){
	const gchar *action;

	action = (NULL != args[1]) ? args[1] : NULL;

	if (venture_string_is_empty(action))
	{
		g_printerr("Usage: venturectl kb search QUERY [--kb SLUG] "
		           "[--limit N]\n"
		           "       venturectl kb sync KB_ID\n"
		           "       venturectl kb reindex [KB_ID] [--force]\n"
		           "       venturectl kb export KB_ID [--format zip|tar.gz]"
		           "\n");
		g_set_error_literal(error, VENTURE_ERROR,
		                    VENTURE_ERROR_INVALID_ARGUMENT,
		                    "no kb action given");
		return -1;
	}

	if (0 == g_strcmp0(action, "search"))
	{
		g_autoptr(JsonNode) node = NULL;
		g_autofree gchar *path = NULL;
		g_autofree gchar *escaped = NULL;
		g_autoptr(GString) url = NULL;
		g_autofree gchar *text = NULL;
		const gchar *query;
		gsize i;

		query = args[2];

		if (venture_string_is_empty(query))
		{
			g_set_error_literal(error, VENTURE_ERROR,
			                    VENTURE_ERROR_INVALID_ARGUMENT,
			                    "Say what to search for");
			return -1;
		}

		escaped = g_uri_escape_string(query, NULL, TRUE);
		url = g_string_new("/api/v1/kb/search?q=");
		g_string_append(url, escaped);

		/*
		 * Flags are read off the tail, where main() puts the ones
		 * GOption took (venture_cli_append_flag()).
		 */
		for (i = 3; NULL != args[i]; i++)
		{
			if ((0 == g_strcmp0(args[i], "--kb")) && (NULL != args[i + 1]))
			{
				g_autofree gchar *value = NULL;

				value = g_uri_escape_string(args[i + 1], NULL, TRUE);
				g_string_append_printf(url, "&kb=%s", value);
				i++;
			}
			else if ((0 == g_strcmp0(args[i], "--limit")) &&
			         (NULL != args[i + 1]))
			{
				g_autofree gchar *value = NULL;

				value = g_uri_escape_string(args[i + 1], NULL, TRUE);
				g_string_append_printf(url, "&limit=%s", value);
				i++;
			}
		}

		node = venture_cli_request(cli, "GET", url->str, NULL, error);

		if (NULL == node)
			return -1;

		text = venture_json_to_string(node, TRUE);
		g_print("%s\n", text);

		return 0;
	}

	if ((0 == g_strcmp0(action, "sync")) ||
	    (0 == g_strcmp0(action, "reindex")))
	{
		g_autoptr(JsonNode) node = NULL;
		g_autoptr(GString) url = NULL;
		g_autofree gchar *text = NULL;
		const gchar *id;
		gsize i;

		/* The id may be left out before --force: every base. */
		id = ((NULL != args[2]) && !g_str_has_prefix(args[2], "--")) ? args[2] : "0";

		if ((0 == g_strcmp0(action, "sync")) &&
		    (0 == g_strcmp0(id, "0")))
		{
			g_set_error_literal(error, VENTURE_ERROR,
			                    VENTURE_ERROR_INVALID_ARGUMENT,
			                    "Say which knowledge base to sync");
			return -1;
		}

		url = g_string_new(NULL);
		g_string_append_printf(url, "/api/v1/kb/%s/%s", id, action);

		for (i = 2; NULL != args[i]; i++)
		{
			if (0 == g_strcmp0(args[i], "--force"))
				g_string_append(url, "?force=true");
		}

		node = venture_cli_request(cli, "POST", url->str, NULL, error);

		if (NULL == node)
			return -1;

		text = venture_json_to_string(node, TRUE);
		g_print("%s\n", text);

		return 0;
	}

	if ((0 == g_strcmp0(action, "crossref")) ||
	    (0 == g_strcmp0(action, "article")))
	{
		g_autoptr(JsonNode) node = NULL;
		g_autoptr(JsonNode) body = NULL;
		g_autoptr(GString) url = NULL;
		g_autofree gchar *text = NULL;
		const gchar *type_name;
		const gchar *id;

		type_name = args[2];
		id = args[3];

		if (venture_string_is_empty(type_name) || venture_string_is_empty(id))
		{
			g_printerr("Usage: venturectl kb %s TYPE ID%s\n", action,
			           (0 == g_strcmp0(action, "article"))
			               ? " --kb KB_ID" : "");
			g_set_error_literal(error, VENTURE_ERROR,
			                    VENTURE_ERROR_INVALID_ARGUMENT,
			                    "say which record");
			return -1;
		}

		url = g_string_new(NULL);

		if (0 == g_strcmp0(action, "crossref"))
		{
			g_string_append_printf(url, "/api/v1/kb/crossref/%s/%s",
			                       type_name, id);
		}
		else
		{
			g_autoptr(JsonBuilder) builder = NULL;
			const gchar *kb_id = NULL;
			gsize i;

			for (i = 4; NULL != args[i]; i++)
			{
				if ((0 == g_strcmp0(args[i], "--kb")) &&
				    (NULL != args[i + 1]))
				{
					kb_id = args[i + 1];
					i++;
				}
			}

			if (venture_string_is_empty(kb_id))
			{
				g_set_error_literal(error, VENTURE_ERROR,
				                    VENTURE_ERROR_INVALID_ARGUMENT,
				                    "Say which knowledge base with --kb");
				return -1;
			}

			g_string_append_printf(url, "/api/v1/kb/from/%s/%s",
			                       type_name, id);

			builder = json_builder_new();
			json_builder_begin_object(builder);
			json_builder_set_member_name(builder, "kb_id");
			json_builder_add_int_value(builder,
				g_ascii_strtoll(kb_id, NULL, 10));
			json_builder_end_object(builder);
			body = json_builder_get_root(builder);
		}

		node = venture_cli_request(cli, "POST", url->str, body, error);

		if (NULL == node)
			return -1;

		text = venture_json_to_string(node, TRUE);
		g_print("%s\n", text);

		return 0;
	}

	if (0 == g_strcmp0(action, "export"))
	{
		g_autoptr(GBytes) archive = NULL;
		g_autoptr(GString) url = NULL;
		const gchar *format = "zip";
		const gchar *id;
		gconstpointer data;
		gsize size = 0;
		gsize i;

		id = args[2];

		if (venture_string_is_empty(id))
		{
			g_set_error_literal(error, VENTURE_ERROR,
			                    VENTURE_ERROR_INVALID_ARGUMENT,
			                    "Say which knowledge base to export");
			return -1;
		}

		for (i = 3; NULL != args[i]; i++)
		{
			if ((0 == g_strcmp0(args[i], "--format")) &&
			    (NULL != args[i + 1]))
			{
				format = args[i + 1];
				i++;
			}
		}

		if ((0 != g_strcmp0(format, "zip")) && (0 != g_strcmp0(format, "tar.gz")))
		{
			g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
			            "kb export writes an archive: --format zip or tar.gz, not \"%s\"",
			            format);
			return -1;
		}

		url = g_string_new(NULL);
		g_string_append_printf(url, "/api/v1/kb/%s/export?format=%s", id,
		                       format);

		archive = venture_cli_request_bytes(cli, "GET", url->str, error);

		if (NULL == archive)
			return -1;

		/*
		 * Written to stdout so it can be redirected, which is what
		 * every other export in this CLI does. Writing a file here
		 * would mean inventing a name and a directory policy.
		 */
		data = g_bytes_get_data(archive, &size);

		if (size != fwrite(data, 1, size, stdout))
		{
			g_set_error_literal(error, VENTURE_ERROR,
			                    VENTURE_ERROR_FAILED,
			                    "Could not write the archive to stdout");
			return -1;
		}

		return 0;
	}

	g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
	            "\"%s\" is not a kb action. Try search, sync, reindex, "
	            "export, crossref or article.", action);

	return -1;
}

static gint
venture_cli_command_health(
	VentureCli	 *cli,
	gchar		**args,
	GError		**error
){
	g_autoptr(JsonNode) node = NULL;
	g_autofree gchar *text = NULL;

	node = venture_cli_request(cli, "GET", "/api/v1/health", NULL, error);

	if (NULL == node)
		return -1;

	text = venture_json_to_string(node, TRUE);
	g_print("%s\n", text);

	return 0;
}

/*
 * venturectl links TYPE ID
 *
 * Every link touching a record, read from it.
 */
static gint
venture_cli_command_links(
	VentureCli	 *cli,
	gchar		**args,
	GError		**error
){
	g_autoptr(JsonNode) node = NULL;
	g_autofree gchar *path = NULL;
	JsonArray *links;
	guint i;

	if ((NULL == args[1]) || (NULL == args[2]))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		                    "usage: venturectl links TYPE ID");
		return -1;
	}

	path = g_strdup_printf("/api/v1/links/%s/%s", args[1], args[2]);
	node = venture_cli_request(cli, "GET", path, NULL, error);

	if (NULL == node)
		return -1;

	if (VENTURE_OUTPUT_FORMAT_TABLE != cli->format)
	{
		venture_cli_output(cli, node);
		return 0;
	}

	links = json_node_get_array(node);

	if (0 == json_array_get_length(links))
	{
		g_print("No links.\n");
		return 0;
	}

	g_print("%-6s %-14s %-16s %-6s %s\n", "LINK", "KIND", "TYPE", "ID",
	        "RECORD");

	for (i = 0; i < json_array_get_length(links); i++)
	{
		JsonObject *link;
		const gchar *note;

		link = json_array_get_object_element(links, i);
		note = venture_json_object_get_string(link, "note", "");

		g_print("%-6" G_GINT64_FORMAT " %-14s %-16s %-6" G_GINT64_FORMAT
		        " %s%s%s%s\n",
		        venture_json_object_get_int(link, "id", 0),
		        venture_json_object_get_string(link, "kind", "?"),
		        venture_json_object_get_string(link, "other_type", "?"),
		        venture_json_object_get_int(link, "other_id", 0),
		        venture_json_object_get_string(link, "other_label", ""),
		        venture_json_object_get_bool(link, "other_exists", TRUE)
		                ? "" : " (unavailable)",
		        venture_string_is_empty(note) ? "" : "  -- ",
		        venture_string_is_empty(note) ? "" : note);
	}

	return 0;
}

/*
 * venturectl dashboards
 *
 * The dashboards the token may see, with their widget counts.
 */
static gint
venture_cli_command_dashboards(
	VentureCli	 *cli,
	gchar		**args,
	GError		**error
){
	g_autoptr(JsonNode) node = NULL;
	JsonArray *dashboards;
	guint i;

	(void)args;

	node = venture_cli_request(cli, "GET", "/api/v1/dashboards", NULL, error);

	if (NULL == node)
		return -1;

	if (VENTURE_OUTPUT_FORMAT_TABLE != cli->format)
	{
		venture_cli_output(cli, node);
		return 0;
	}

	dashboards = json_node_get_array(node);

	if (0 == json_array_get_length(dashboards))
	{
		g_print("No dashboards. Make one at /dashboards, or "
		        "`venturectl dashboard create TEMPLATE`.\n");
		return 0;
	}

	g_print("%-20s %-10s %-7s %-6s %s\n", "SLUG", "PURPOSE", "WIDGETS",
	        "HOME", "NAME");

	for (i = 0; i < json_array_get_length(dashboards); i++)
	{
		JsonObject *dashboard;
		JsonArray *widgets;

		dashboard = json_array_get_object_element(dashboards, i);
		widgets = json_object_has_member(dashboard, "widgets")
			? json_object_get_array_member(dashboard, "widgets") : NULL;

		g_print("%-20s %-10s %-7u %-6s %s\n",
		        venture_json_object_get_string(dashboard, "slug", "?"),
		        venture_json_object_get_string(dashboard, "purpose", "?"),
		        (NULL != widgets) ? json_array_get_length(widgets) : 0,
		        venture_json_object_get_bool(dashboard, "home", FALSE)
		                ? "yes" : "",
		        venture_json_object_get_string(dashboard, "name", ""));
	}

	return 0;
}

/*
 * The optional trailing organization_id=N of `dashboard create` and
 * `dashboard import`: anything else after the template or file is a
 * mistake worth refusing rather than ignoring.
 */
static gboolean
venture_cli_dashboard_organization(
	gchar		**args,
	guint		  first,
	const gchar	 *usage,
	gint64		 *out,
	GError		**error
){
	guint i;

	*out = 0;

	for (i = first; NULL != args[i]; i++)
	{
		if (!g_str_has_prefix(args[i], "organization_id=") || (0 != *out))
		{
			g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
			            "%s (\"%s\" is not organization_id=N, or repeats it)", usage, args[i]);
			return FALSE;
		}

		if (!g_ascii_string_to_signed(args[i] + strlen("organization_id="), 10, 1, G_MAXINT64, out, NULL))
		{
			g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
			            "organization_id is a positive whole number, not \"%s\"",
			            args[i] + strlen("organization_id="));
			return FALSE;
		}
	}

	return TRUE;
}

/*
 * venturectl dashboard SLUG            every widget, with what it shows
 * venturectl dashboard export SLUG     the definition, for a file
 * venturectl dashboard import FILE [organization_id=N]     a definition from a file (- for stdin)
 * venturectl dashboard create TEMPLATE [organization_id=N] one of the shipped templates
 * venturectl dashboard templates       what create accepts
 * venturectl dashboard kinds           the widget kinds
 */
static gint
venture_cli_command_dashboard(
	VentureCli	 *cli,
	gchar		**args,
	GError		**error
){
	g_autoptr(JsonNode) node = NULL;
	g_autofree gchar *path = NULL;
	const gchar *verb;

	verb = args[1];

	if (NULL == verb)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		                    "usage: venturectl dashboard SLUG | export SLUG | "
		                    "import FILE | create TEMPLATE | templates | "
		                    "kinds");
		return -1;
	}

	if (0 == g_strcmp0(verb, "templates"))
	{
		node = venture_cli_request(cli, "GET", "/api/v1/dashboard-templates",
		                           NULL, error);
	}
	else if (0 == g_strcmp0(verb, "kinds"))
	{
		node = venture_cli_request(cli, "GET", "/api/v1/widget-kinds", NULL,
		                           error);
	}
	else if (0 == g_strcmp0(verb, "export"))
	{
		if (NULL == args[2])
		{
			g_set_error_literal(error, VENTURE_ERROR,
			                    VENTURE_ERROR_INVALID_ARGUMENT,
			                    "usage: venturectl dashboard export SLUG");
			return -1;
		}

		path = g_strdup_printf("/api/v1/dashboards/%s/export", args[2]);
		node = venture_cli_request(cli, "GET", path, NULL, error);
	}
	else if (0 == g_strcmp0(verb, "create"))
	{
		g_autoptr(JsonBuilder) builder = NULL;
		g_autoptr(JsonNode) body = NULL;
		gint64 organization_id = 0;

		if ((NULL == args[2]) ||
		    !venture_cli_dashboard_organization(args, 3,
		                                        "usage: venturectl dashboard create TEMPLATE [organization_id=N]",
		                                        &organization_id, error))
		{
			if ((NULL != error) && (NULL == *error))
				g_set_error_literal(error, VENTURE_ERROR,
				                    VENTURE_ERROR_INVALID_ARGUMENT,
				                    "usage: venturectl dashboard create TEMPLATE [organization_id=N]");
			return -1;
		}

		builder = json_builder_new();
		json_builder_begin_object(builder);
		json_builder_set_member_name(builder, "template");
		json_builder_add_string_value(builder, args[2]);

		if (organization_id > 0)
		{
			json_builder_set_member_name(builder, "organization_id");
			json_builder_add_int_value(builder, organization_id);
		}

		json_builder_end_object(builder);
		body = json_builder_get_root(builder);
		node = venture_cli_request(cli, "POST",
		                           "/api/v1/dashboards/from-template", body,
		                           error);
	}
	else if (0 == g_strcmp0(verb, "import"))
	{
		g_autoptr(JsonNode) body = NULL;
		g_autofree gchar *text = NULL;
		g_autofree gchar *import_path = NULL;
		gint64 organization_id = 0;

		if ((NULL == args[2]) ||
		    !venture_cli_dashboard_organization(args, 3,
		                                        "usage: venturectl dashboard import FILE [organization_id=N]",
		                                        &organization_id, error))
		{
			if ((NULL != error) && (NULL == *error))
				g_set_error_literal(error, VENTURE_ERROR,
				                    VENTURE_ERROR_INVALID_ARGUMENT,
				                    "usage: venturectl dashboard import FILE [organization_id=N]");
			return -1;
		}

		if (0 == g_strcmp0(args[2], "-"))
		{
			g_autoptr(GIOChannel) channel = NULL;
			gsize length = 0;

			channel = g_io_channel_unix_new(0);

			if (G_IO_STATUS_NORMAL != g_io_channel_read_to_end(channel, &text,
			                                                   &length, error))
				return -1;
		}
		else if (!g_file_get_contents(args[2], &text, NULL, error))
		{
			return -1;
		}

		body = venture_json_parse(text, error);

		if (NULL == body)
			return -1;

		/* The definition is the file's, whole: the organization travels in
		 * the query rather than being written into somebody's export. */
		import_path = (organization_id > 0)
			? g_strdup_printf("/api/v1/dashboards/import?organization_id=%" G_GINT64_FORMAT,
			                  organization_id)
			: g_strdup("/api/v1/dashboards/import");
		node = venture_cli_request(cli, "POST", import_path, body, error);
	}
	else
	{
		path = g_strdup_printf("/api/v1/dashboards/%s", verb);
		node = venture_cli_request(cli, "GET", path, NULL, error);
	}

	if (NULL == node)
		return -1;

	if ((VENTURE_OUTPUT_FORMAT_TABLE != cli->format) ||
	    !JSON_NODE_HOLDS_OBJECT(node) ||
	    !json_object_has_member(json_node_get_object(node), "widgets"))
	{
		venture_cli_output(cli, node);
		return 0;
	}

	/* A dashboard as a table: one row per widget, with its answer
	 * summarised in a line. The JSON has the whole of it. */
	{
		JsonObject *dashboard;
		JsonArray *widgets;
		guint i;

		dashboard = json_node_get_object(node);
		widgets = json_object_get_array_member(dashboard, "widgets");

		g_print("%s  (%s)\n\n",
		        venture_json_object_get_string(dashboard, "name", "?"),
		        venture_json_object_get_string(dashboard, "path", ""));
		g_print("%-6s %-14s %-32s %s\n", "ID", "KIND", "TITLE", "SHOWS");

		for (i = 0; i < json_array_get_length(widgets); i++)
		{
			JsonObject *widget;
			g_autofree gchar *shows = NULL;
			const gchar *problem;
			JsonNode *data;

			widget = json_array_get_object_element(widgets, i);
			problem = venture_json_object_get_string(widget, "error", NULL);
			data = json_object_has_member(widget, "data")
				? json_object_get_member(widget, "data") : NULL;

			if (NULL != problem)
			{
				shows = g_strdup_printf("error: %s", problem);
			}
			else if ((NULL != data) && JSON_NODE_HOLDS_OBJECT(data) &&
			         json_object_has_member(json_node_get_object(data),
			                                "count"))
			{
				shows = g_strdup_printf("%" G_GINT64_FORMAT,
					venture_json_object_get_int(json_node_get_object(data),
					                            "count", 0));
			}
			else if ((NULL != data) && JSON_NODE_HOLDS_OBJECT(data) &&
			         json_object_has_member(json_node_get_object(data),
			                                "formatted"))
			{
				shows = g_strdup(venture_json_object_get_string(
					json_node_get_object(data), "formatted", ""));
			}
			else if ((NULL != data) && JSON_NODE_HOLDS_OBJECT(data) &&
			         json_object_has_member(json_node_get_object(data),
			                                "rows"))
			{
				shows = g_strdup_printf("%u rows", json_array_get_length(
					json_object_get_array_member(json_node_get_object(data),
					                             "rows")));
			}
			else if ((NULL != data) && JSON_NODE_HOLDS_ARRAY(data))
			{
				shows = g_strdup_printf("%u items",
					json_array_get_length(json_node_get_array(data)));
			}
			else
			{
				shows = g_strdup("");
			}

			g_print("%-6" G_GINT64_FORMAT " %-14s %-32.32s %s\n",
			        venture_json_object_get_int(widget, "id", 0),
			        venture_json_object_get_string(widget, "kind", "?"),
			        venture_json_object_get_string(widget, "resolved_title",
			                                       ""),
			        shows);
		}
	}

	return 0;
}

/*
 * venturectl factory
 *
 * The loop at a glance.
 */
/* Federation operations use the same core service through the local server.
 * The JSON operation allows future record types without per-type commands. */
static gint
venture_cli_command_federation(VentureCli *cli, gchar **args, GError **error)
{
	g_autoptr(JsonNode) operation = NULL;
	g_autoptr(JsonNode) answer = NULL;
	if (!args[1] || args[2])
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
			"Usage: venturectl federation '{\"action\":\"identity\"}'");
		return -1;
	}
	operation = venture_json_parse(args[1], error);
	if (!operation) return -1;
	answer = venture_cli_request(cli, "POST", "/api/v1/federation", operation, error);
	if (!answer) return -1;
	venture_cli_output(cli, answer);
	return 0;
}

static gint
venture_cli_command_factory(
	VentureCli	 *cli,
	gchar		**args,
	GError		**error
){
	g_autoptr(JsonNode) node = NULL;
	JsonObject *status;
	JsonArray *rows;
	guint i;

	/* What needs somebody, and the same read aloud. */
	if ((0 == g_strcmp0(args[1], "actions")) ||
	    (0 == g_strcmp0(args[1], "briefing")))
	{
		g_autofree gchar *path = NULL;

		path = g_strdup_printf("/api/v1/factory/%s", args[1]);
		node = venture_cli_request(cli, "GET", path, NULL, error);

		if (NULL == node)
			return -1;

		if ((VENTURE_OUTPUT_FORMAT_TABLE != cli->format) ||
		    (0 == g_strcmp0(args[1], "actions") && !JSON_NODE_HOLDS_ARRAY(node)) ||
		    (0 == g_strcmp0(args[1], "briefing") && !JSON_NODE_HOLDS_OBJECT(node)))
		{
			venture_cli_output(cli, node);
			return 0;
		}

		if (0 == g_strcmp0(args[1], "briefing"))
		{
			g_print("%s\n", venture_json_object_get_string(
				json_node_get_object(node), "briefing", ""));
			return 0;
		}

		rows = json_node_get_array(node);

		if (0 == json_array_get_length(rows))
			g_print("Nothing in the factory needs you.\n");

		for (i = 0; i < json_array_get_length(rows); i++)
		{
			JsonObject *row;

			row = json_array_get_object_element(rows, i);
			g_print("%-7s %s\n        %s\n        %s #%" G_GINT64_FORMAT
			        "  ->  %s\n",
			        venture_json_object_get_string(row, "priority", ""),
			        venture_json_object_get_string(row, "title", ""),
			        venture_json_object_get_string(row, "detail", ""),
			        venture_json_object_get_string(row, "record_type", ""),
			        venture_json_object_get_int(row, "record_id", 0),
			        venture_json_object_get_string(row, "action", ""));
		}

		return 0;
	}

	if (NULL != args[1])
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		                    "usage: venturectl factory [actions|briefing]");
		return -1;
	}

	node = venture_cli_request(cli, "GET", "/api/v1/factory", NULL, error);

	if (NULL == node)
		return -1;

	if ((VENTURE_OUTPUT_FORMAT_TABLE != cli->format) ||
	    !JSON_NODE_HOLDS_OBJECT(node))
	{
		venture_cli_output(cli, node);
		return 0;
	}

	status = json_node_get_object(node);

	rows = json_object_get_array_member(status, "milestones");
	g_print("MILESTONES\n");

	if (0 == json_array_get_length(rows))
		g_print("  none open\n");

	for (i = 0; i < json_array_get_length(rows); i++)
	{
		JsonObject *row;

		row = json_array_get_object_element(rows, i);
		g_print("  #%-5" G_GINT64_FORMAT " %-24s %-10s %" G_GINT64_FORMAT
		        "/%" G_GINT64_FORMAT " done (%" G_GINT64_FORMAT "%%)  due %s\n",
		        venture_json_object_get_int(row, "id", 0),
		        venture_json_object_get_string(row, "label", ""),
		        venture_json_object_get_string(row, "status", ""),
		        venture_json_object_get_int(row, "done", 0),
		        venture_json_object_get_int(row, "tickets", 0),
		        venture_json_object_get_int(row, "percent", 0),
		        venture_json_object_get_string(row, "due_on", "-"));
	}

	rows = json_object_get_array_member(status, "environments");
	g_print("\nENVIRONMENTS\n");

	if (0 == json_array_get_length(rows))
		g_print("  none\n");

	for (i = 0; i < json_array_get_length(rows); i++)
	{
		JsonObject *row;
		const gchar *release;

		row = json_array_get_object_element(rows, i);
		release = venture_json_object_get_string(row, "release", NULL);
		g_print("  #%-5" G_GINT64_FORMAT " %-24s %-12s running %s\n",
		        venture_json_object_get_int(row, "id", 0),
		        venture_json_object_get_string(row, "label", ""),
		        venture_json_object_get_string(row, "kind", ""),
		        (NULL != release) ? release : "nothing");
	}

	rows = json_object_get_array_member(status, "releases");
	g_print("\nRELEASES\n");

	if (0 == json_array_get_length(rows))
		g_print("  none\n");

	for (i = 0; i < json_array_get_length(rows); i++)
	{
		JsonObject *row;

		row = json_array_get_object_element(rows, i);
		g_print("  #%-5" G_GINT64_FORMAT " %-16s %-10s %s\n",
		        venture_json_object_get_int(row, "id", 0),
		        venture_json_object_get_string(row, "number", ""),
		        venture_json_object_get_string(row, "status", ""),
		        venture_json_object_get_string(row, "released_at", ""));
	}

	rows = json_object_get_array_member(status, "builds");
	g_print("\nBUILDS\n");

	if (0 == json_array_get_length(rows))
		g_print("  none\n");

	for (i = 0; i < json_array_get_length(rows); i++)
	{
		JsonObject *row;

		row = json_array_get_object_element(rows, i);
		g_print("  #%-5" G_GINT64_FORMAT " %-10s %-12s %-16s %s\n",
		        venture_json_object_get_int(row, "id", 0),
		        venture_json_object_get_string(row, "status", ""),
		        venture_json_object_get_string(row, "workflow", ""),
		        venture_json_object_get_string(row, "ref", ""),
		        venture_json_object_get_string(row, "label", ""));
	}

	rows = json_object_get_array_member(status, "incidents");
	g_print("\nOPEN INCIDENTS\n");

	if (0 == json_array_get_length(rows))
		g_print("  nothing is on fire\n");

	for (i = 0; i < json_array_get_length(rows); i++)
	{
		JsonObject *row;

		row = json_array_get_object_element(rows, i);
		g_print("  #%-5" G_GINT64_FORMAT " %-5s %-10s %s\n",
		        venture_json_object_get_int(row, "id", 0),
		        venture_json_object_get_string(row, "severity", ""),
		        venture_json_object_get_string(row, "status", ""),
		        venture_json_object_get_string(row, "label", ""));
	}

	return 0;
}

/*
 * venturectl release changelog ID [--replace]
 * venturectl release publish ID [--prerelease]
 */
#include "mail/venture-mail-cli.inc"
#include "calendar/venture-calendar-cli.inc"
#include "banking/venture-bank-cli.inc"
#include "bankfeed/venture-bankfeed-cli.inc"
#include "feeds/venture-feeds-cli.inc"
#include "marketdata/venture-marketdata-cli.inc"
#include "marketdata/venture-marketdata-accounts-cli.inc"
#include "commerce/venture-commerce-cli.inc"

static gint
venture_cli_command_invoice(VentureCli *cli, gchar **args, GError **error)
{
	g_autofree gchar *path = NULL;
	g_autoptr(JsonNode) node = NULL;
	if (!args[1] || g_strcmp0(args[1], "checkout") || !args[2] || args[3])
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT, "usage: venturectl invoice checkout ID");
		return -1;
	}
	path = g_strdup_printf("/api/v1/invoices/%s/checkout", args[2]);
	node = venture_cli_request(cli, "POST", path, NULL, error);
	if (!node) return -1;
	venture_cli_output(cli, node);
	return 0;
}

static gint
venture_cli_command_release(
	VentureCli	 *cli,
	gchar		**args,
	gboolean	  replace,
	gboolean	  prerelease,
	GError		**error
){
	g_autoptr(JsonBuilder) builder = NULL;
	g_autoptr(JsonNode) body = NULL;
	g_autoptr(JsonNode) node = NULL;
	g_autofree gchar *path = NULL;
	const gchar *verb;
	const gchar *flag;
	gboolean changelog;
	gboolean set;

	verb = args[1];
	changelog = (0 == g_strcmp0(verb, "changelog"));

	/* The three that are not the forge's business. */
	if ((NULL != args[2]) && !replace && !prerelease &&
	    ((0 == g_strcmp0(verb, "readiness")) ||
	     (0 == g_strcmp0(verb, "deploy")) ||
	     (0 == g_strcmp0(verb, "notes"))))
	{
		if (0 == g_strcmp0(verb, "readiness"))
		{
			JsonObject *object;
			JsonArray *checks;
			guint i;

			path = g_strdup_printf("/api/v1/releases/%s/readiness", args[2]);
			node = venture_cli_request(cli, "GET", path, NULL, error);

			if (NULL == node)
				return -1;

			if ((VENTURE_OUTPUT_FORMAT_TABLE != cli->format) ||
			    !JSON_NODE_HOLDS_OBJECT(node))
			{
				venture_cli_output(cli, node);
				return 0;
			}

			object = json_node_get_object(node);
			checks = json_object_get_array_member(object, "checks");
			g_print("Release %s: %s (%" G_GINT64_FORMAT "/100)\n",
			        venture_json_object_get_string(object, "number", ""),
			        venture_json_object_get_bool(object, "ready", FALSE)
			            ? "ready" : "not ready",
			        venture_json_object_get_int(object, "score", 0));

			for (i = 0; i < json_array_get_length(checks); i++)
			{
				JsonObject *check;

				check = json_array_get_object_element(checks, i);
				g_print("  %-4s %-11s %s\n",
				        venture_json_object_get_string(check, "state", ""),
				        venture_json_object_get_string(check, "label", ""),
				        venture_json_object_get_string(check, "detail", ""));
			}

			return 0;
		}

		builder = json_builder_new();
		json_builder_begin_object(builder);

		if (0 == g_strcmp0(verb, "deploy"))
		{
			if ((NULL == args[3]) || (g_ascii_strtoll(args[3], NULL, 10) <= 0))
			{
				g_set_error_literal(error, VENTURE_ERROR,
				                    VENTURE_ERROR_INVALID_ARGUMENT,
				                    "usage: venturectl release deploy ID "
				                    "ENVIRONMENT_ID [NOTES]");
				return -1;
			}

			json_builder_set_member_name(builder, "environment_id");
			json_builder_add_int_value(builder,
			                           g_ascii_strtoll(args[3], NULL, 10));

			if (NULL != args[4])
			{
				json_builder_set_member_name(builder, "notes");
				json_builder_add_string_value(builder, args[4]);
			}
		}
		else if (NULL != args[3])
		{
			json_builder_set_member_name(builder, "audience");
			json_builder_add_string_value(builder, args[3]);
		}

		json_builder_end_object(builder);
		body = json_builder_get_root(builder);
		path = g_strdup_printf("/api/v1/releases/%s/%s", args[2], verb);
		node = venture_cli_request(cli, "POST", path, body, error);

		if (NULL == node)
			return -1;

		if ((0 == g_strcmp0(verb, "notes")) &&
		    (VENTURE_OUTPUT_FORMAT_TABLE == cli->format) &&
		    JSON_NODE_HOLDS_OBJECT(node))
			g_print("%s\n", venture_json_object_get_string(
				json_node_get_object(node), "notes", ""));
		else
			venture_cli_output(cli, node);

		return 0;
	}

	/* Anything after the id is refused rather than ignored. Publishing
	 * cannot be undone, and "--pre-release" quietly read as no flag at
	 * all publishes a full release. */
	if ((NULL == verb) || (NULL == args[2]) || (NULL != args[3]) ||
	    (!changelog && (0 != g_strcmp0(verb, "publish"))))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		                    "usage: venturectl release changelog ID "
		                    "[--replace] | release publish ID "
		                    "[--prerelease] | release readiness ID | "
		                    "release deploy ID ENVIRONMENT_ID [NOTES] | "
		                    "release notes ID [AUDIENCE]");
		return -1;
	}

	/* Each flag belongs to one verb, and on the other it is a mistake
	 * worth stopping for, not a synonym. */
	if ((changelog && prerelease) || (!changelog && replace))
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		            "--%s does not apply to release %s",
		            changelog ? "prerelease" : "replace", verb);
		return -1;
	}

	flag = changelog ? "replace" : "prerelease";
	set = changelog ? replace : prerelease;

	builder = json_builder_new();
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, flag);
	json_builder_add_boolean_value(builder, set);
	json_builder_end_object(builder);
	body = json_builder_get_root(builder);

	path = g_strdup_printf("/api/v1/releases/%s/%s", args[2], verb);
	node = venture_cli_request(cli, "POST", path, body, error);

	if (NULL == node)
		return -1;

	venture_cli_output(cli, node);

	return 0;
}

/* Asset actions use the same service endpoints as the web controls. */
static gint
venture_cli_command_assets(VentureCli *cli, gchar **args, gboolean dry_run, GError **error)
{
	g_autoptr(JsonNode) body = NULL;
	g_autoptr(JsonNode) result = NULL;
	g_autofree gchar *path = NULL;
	const gchar *verb;
	if (args[1] == NULL || args[2] == NULL)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
			"usage: asset place|dispose|write-off ID [proceeds=..] or assets run-period YYYY-MM [organization_id=..] [--dry-run]");
		return -1;
	}
	body = venture_cli_values_from_args(args, 3);
	if (g_str_equal(args[0], "assets") && (g_str_equal(args[1], "run-period") || g_str_equal(args[1], "run-tax-period")))
	{
		path = g_strdup(g_str_equal(args[1], "run-tax-period") ? "/api/v1/assets/run-tax-period" : "/api/v1/assets/run-period");
		json_object_set_string_member(json_node_get_object(body), "period", args[2]);
		if (dry_run || g_strv_contains((const gchar *const *)args, "--dry-run"))
			json_object_set_boolean_member(json_node_get_object(body), "dry_run", TRUE);
	}
	else if (g_str_equal(args[0], "asset") &&
		(g_str_equal(args[1], "place") || g_str_equal(args[1], "dispose") || g_str_equal(args[1], "write-off")))
	{
		verb = g_str_equal(args[1], "place") ? "place-in-service" : args[1];
		path = g_strdup_printf("/api/v1/fixed_assets/%s/%s", args[2], verb);
		if (json_object_has_member(json_node_get_object(body), "proceeds"))
			json_object_set_string_member(json_node_get_object(body), "disposal_proceeds",
				json_object_get_string_member(json_node_get_object(body), "proceeds"));
	}
	else
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT, "Unknown assets action");
		return -1;
	}
	result = venture_cli_request(cli, "POST", path, body, error);
	if (result == NULL)
		return -1;
	venture_cli_output(cli, result);
	return 0;
}

/* The service owns posting and proposal authority; the client only carries it. */
static gint
venture_cli_command_journal(VentureCli *cli, gchar **args, GError **error)
{
	g_autofree gchar *path = NULL;
	g_autoptr(JsonNode) node = NULL;
	g_autoptr(JsonNode) body = NULL;
	gchar *end = NULL;
	gint64 id;
	if (0 != g_strcmp0(args[1], "post") || NULL == args[2])
		goto usage;
	id = g_ascii_strtoll(args[2], &end, 10);
	if (id <= 0 || NULL == end || '\0' != *end || NULL != args[3])
		goto usage;
	path = g_strdup_printf("/api/v1/journals/%" G_GINT64_FORMAT "/post%s", id, cli->stage ? "?stage=1" : "");
	body = venture_json_parse("{}", error);
	node = venture_cli_request(cli, "POST", path, body, error);
	if (NULL == node)
		return -1;
	venture_cli_output(cli, node);
	return 0;
usage:
	g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT, "usage: venturectl [--stage] journal post ID");
	return -1;
}
#include "leads/venture-lead-cli.inc"
#include "activities/venture-activity-cli.inc"
#include "pipelines/venture-pipeline-cli.inc"

/*
 * venturectl settings list | get KEY | set KEY VALUE | reset KEY
 * [organization_id=N]: the workflow settings (docs/settings.org), through
 * /api/v1/workflow-settings, the same API as the settings screen.
 */
static gint
venture_cli_command_settings(
	VentureCli	 *cli,
	gchar		**args,
	GError		**error
){
	g_autoptr(GPtrArray) words = g_ptr_array_new();
	g_autoptr(JsonNode) node = NULL;
	g_autoptr(JsonNode) body = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *query = NULL;
	g_autofree gchar *escaped = NULL;
	const gchar *verb;
	guint i;

	for (i = 1; NULL != args[i]; i++)
	{
		if (g_str_has_prefix(args[i], "organization_id="))
		{
			g_free(query);
			query = g_strdup_printf("?organization_id=%" G_GINT64_FORMAT,
				g_ascii_strtoll(args[i] + strlen("organization_id="), NULL, 10));
		}
		else
			g_ptr_array_add(words, args[i]);
	}

	verb = (words->len > 0) ? g_ptr_array_index(words, 0) : "list";

	if ((0 == g_strcmp0(verb, "list")) && (words->len <= 1))
		path = g_strdup_printf("/api/v1/workflow-settings%s", (NULL != query) ? query : "");
	else if (((words->len == 2) &&
	          ((0 == g_strcmp0(verb, "get")) || (0 == g_strcmp0(verb, "reset")))) ||
	         ((words->len == 3) && (0 == g_strcmp0(verb, "set"))))
	{
		escaped = g_uri_escape_string(g_ptr_array_index(words, 1), NULL, FALSE);
		path = g_strdup_printf("/api/v1/workflow-settings/%s%s", escaped, (NULL != query) ? query : "");
	}
	else
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
			"usage: venturectl settings list | get KEY | set KEY VALUE | reset KEY [organization_id=N]");
		return -1;
	}

	if ((0 == g_strcmp0(verb, "set")) || (0 == g_strcmp0(verb, "reset")))
	{
		g_autoptr(JsonBuilder) builder = json_builder_new();

		json_builder_begin_object(builder);
		if (0 == g_strcmp0(verb, "set"))
		{
			/* Sent as text: the server types it against the setting's
			 * registration, so a switch, a number and words all work. */
			json_builder_set_member_name(builder, "value");
			json_builder_add_string_value(builder, g_ptr_array_index(words, 2));
		}
		else
		{
			json_builder_set_member_name(builder, "reset");
			json_builder_add_boolean_value(builder, TRUE);
		}
		json_builder_end_object(builder);
		body = json_builder_get_root(builder);
		node = venture_cli_request(cli, "PUT", path, body, error);
	}
	else
		node = venture_cli_request(cli, "GET", path, NULL, error);

	if (NULL == node)
		return -1;

	if ((VENTURE_OUTPUT_FORMAT_TABLE != cli->format) || !JSON_NODE_HOLDS_OBJECT(node))
	{
		venture_cli_output(cli, node);
		return 0;
	}

	if (json_object_has_member(json_node_get_object(node), "items"))
	{
		JsonArray *rows = json_object_get_array_member(json_node_get_object(node), "items");

		g_print("%-34s %-24s %s\n", "KEY", "VALUE", "DEFAULT");
		for (i = 0; i < json_array_get_length(rows); i++)
		{
			JsonObject *row = json_array_get_object_element(rows, i);
			g_autofree gchar *value = venture_json_to_string(json_object_get_member(row, "value"), FALSE);
			g_autofree gchar *fallback = venture_json_to_string(json_object_get_member(row, "default"), FALSE);

			g_print("%-34s %-24.24s %s%s\n", venture_json_object_get_string(row, "key", ""), value,
			        fallback, venture_json_object_get_bool(row, "is_default", FALSE) ? "" : "  (changed)");
		}
		return 0;
	}

	venture_cli_output(cli, node);
	return 0;
}

/* --- The workdesk ---------------------------------------------------------- */

/*
 * venturectl inbox [--all] | inbox read ID|all
 */
static gint
venture_cli_command_inbox(
	VentureCli	 *cli,
	gchar		**args,
	GError		**error
){
	g_autoptr(JsonNode) node = NULL;
	JsonObject *root;
	JsonArray *rows;
	guint i;

	if ((NULL != args[1]) && (0 == g_strcmp0(args[1], "read")))
	{
		g_autoptr(JsonBuilder) builder = NULL;
		g_autoptr(JsonNode) body = NULL;

		if (NULL == args[2])
		{
			g_set_error_literal(error, VENTURE_ERROR,
			                    VENTURE_ERROR_INVALID_ARGUMENT,
			                    "usage: venturectl inbox read ID|all");
			return -1;
		}

		builder = json_builder_new();
		json_builder_begin_object(builder);
		json_builder_set_member_name(builder, "id");
		json_builder_add_int_value(builder,
			(0 == g_strcmp0(args[2], "all"))
				? 0 : g_ascii_strtoll(args[2], NULL, 10));
		json_builder_end_object(builder);
		body = json_builder_get_root(builder);

		node = venture_cli_request(cli, "POST", "/api/v1/inbox/read", body,
		                           error);

		if (NULL == node)
			return -1;

		venture_cli_output(cli, node);
		return 0;
	}

	node = venture_cli_request(cli, "GET",
		((NULL != args[1]) && (0 == g_strcmp0(args[1], "--all")))
			? "/api/v1/inbox?unread=0" : "/api/v1/inbox",
		NULL, error);

	if (NULL == node)
		return -1;

	if ((VENTURE_OUTPUT_FORMAT_TABLE != cli->format) ||
	    !JSON_NODE_HOLDS_OBJECT(node))
	{
		venture_cli_output(cli, node);
		return 0;
	}

	root = json_node_get_object(node);
	rows = json_object_get_array_member(root, "notifications");

	if (0 == json_array_get_length(rows))
	{
		g_print("Nothing unread. `venturectl inbox --all` shows everything.\n");
		return 0;
	}

	g_print("%-6s %-9s %-4s %-18s %s\n", "ID", "KIND", "READ", "WHEN", "TITLE");

	for (i = 0; i < json_array_get_length(rows); i++)
	{
		JsonObject *row;
		const gchar *when;

		row = json_array_get_object_element(rows, i);
		when = venture_json_object_get_string(row, "occurred_at", "");
		g_print("%-6" G_GINT64_FORMAT " %-9s %-4s %-18.18s %s\n",
		        venture_json_object_get_int(row, "id", 0),
		        venture_json_object_get_string(row, "kind", ""),
		        venture_json_object_get_bool(row, "read", FALSE) ? "yes" : "",
		        when, venture_json_object_get_string(row, "title", ""));
	}

	return 0;
}

/*
 * venturectl runs [--state S] | budgets
 */
static gint
venture_cli_command_runs(
	VentureCli	 *cli,
	gchar		**args,
	GError		**error
){
	g_autoptr(JsonNode) node = NULL;
	g_autofree gchar *path = NULL;
	JsonObject *root;
	JsonObject *totals;
	JsonArray *rows;
	const gchar *state = "all";
	g_autofree gchar *escaped = NULL;
	guint i;

	if ((NULL != args[1]) && (0 == g_strcmp0(args[1], "--state")) &&
	    (NULL != args[2]))
		state = args[2];

	escaped = g_uri_escape_string(state, NULL, FALSE);
	path = g_strdup_printf("/api/v1/runs?state=%s", escaped);
	node = venture_cli_request(cli, "GET", path, NULL, error);

	if (NULL == node)
		return -1;

	if ((VENTURE_OUTPUT_FORMAT_TABLE != cli->format) ||
	    !JSON_NODE_HOLDS_OBJECT(node))
	{
		venture_cli_output(cli, node);
		return 0;
	}

	root = json_node_get_object(node);
	rows = json_object_get_array_member(root, "runs");
	totals = json_object_get_object_member(root, "totals");

	if (0 == json_array_get_length(rows))
	{
		g_print("No runs.\n");
		return 0;
	}

	g_print("%-6s %-11s %-7s %-24s %-8s %-10s %s\n", "RUN", "STATE", "RUNNER",
	        "MODEL", "TOKENS", "COST", "TICKET");

	for (i = 0; i < json_array_get_length(rows); i++)
	{
		JsonObject *row;

		row = json_array_get_object_element(rows, i);
		g_print("%-6" G_GINT64_FORMAT " %-11s %-7s %-24.24s %-8" G_GINT64_FORMAT
		        " %-10s %s\n",
		        venture_json_object_get_int(row, "id", 0),
		        venture_json_object_get_string(row, "state", ""),
		        venture_json_object_get_string(row, "runner", ""),
		        venture_json_object_get_string(row, "model", ""),
		        venture_json_object_get_int(row, "input_tokens", 0)
		        + venture_json_object_get_int(row, "output_tokens", 0),
		        venture_json_object_get_string(row, "cost_display", ""),
		        venture_json_object_get_string(row, "ticket", ""));
	}

	g_print("\n%" G_GINT64_FORMAT " live, %" G_GINT64_FORMAT " succeeded, %"
	        G_GINT64_FORMAT " failed, %" G_GINT64_FORMAT " pull requests; "
	        "cost %s, per success %s\n",
	        venture_json_object_get_int(totals, "live", 0),
	        venture_json_object_get_int(totals, "succeeded", 0),
	        venture_json_object_get_int(totals, "failed", 0),
	        venture_json_object_get_int(totals, "pull_requests", 0),
	        venture_json_object_get_string(totals, "cost_display", "-"),
	        venture_json_object_get_string(totals, "cost_per_success_display",
	                                       "-"));

	return 0;
}

static gint
venture_cli_command_budgets(
	VentureCli	 *cli,
	gchar		**args,
	GError		**error
){
	g_autoptr(JsonNode) node = NULL;
	JsonArray *rows;
	guint i;

	(void)args;

	node = venture_cli_request(cli, "GET", "/api/v1/budgets", NULL, error);

	if (NULL == node)
		return -1;

	if ((VENTURE_OUTPUT_FORMAT_TABLE != cli->format) ||
	    !JSON_NODE_HOLDS_ARRAY(node))
	{
		venture_cli_output(cli, node);
		return 0;
	}

	rows = json_node_get_array(node);

	if (0 == json_array_get_length(rows))
	{
		g_print("No agent budgets. `venturectl create agent_budget "
		        "name=... limit=25.00 period=monthly hard_stop=true`.\n");
		return 0;
	}

	g_print("%-6s %-24s %-9s %-12s %-12s %-5s %s\n", "ID", "NAME", "PERIOD",
	        "SPENT", "LIMIT", "PCT", "STATE");

	for (i = 0; i < json_array_get_length(rows); i++)
	{
		JsonObject *row;

		row = json_array_get_object_element(rows, i);
		g_print("%-6" G_GINT64_FORMAT " %-24.24s %-9s %-12s %-12s %-5"
		        G_GINT64_FORMAT " %s\n",
		        venture_json_object_get_int(row, "id", 0),
		        venture_json_object_get_string(row, "name", ""),
		        venture_json_object_get_string(row, "period", ""),
		        venture_json_object_get_string(row, "spent_display", ""),
		        venture_json_object_get_string(row, "limit_display", ""),
		        venture_json_object_get_int(row, "percent", 0),
		        venture_json_object_get_bool(row, "exhausted", FALSE)
		        	? "exhausted"
		        	: venture_json_object_get_bool(row, "warning", FALSE)
		        		? "warning" : "ok");
	}

	return 0;
}

/*
 * venturectl ticket ID sla|activity|macro NAME|worklog HOURS [NOTE]
 */
static gint
venture_cli_command_ticket(
	VentureCli	 *cli,
	gchar		**args,
	GError		**error
){
	g_autoptr(JsonNode) node = NULL;
	g_autofree gchar *path = NULL;
	const gchar *verb;

	if ((NULL == args[1]) || (NULL == args[2]))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		                    "usage: venturectl ticket ID sla|activity|"
		                    "macro NAME|worklog HOURS [NOTE]");
		return -1;
	}

	verb = args[2];

	if (0 == g_strcmp0(verb, "sla"))
	{
		path = g_strdup_printf("/api/v1/tickets/%s/sla", args[1]);
		node = venture_cli_request(cli, "GET", path, NULL, error);
	}
	else if (0 == g_strcmp0(verb, "activity"))
	{
		path = g_strdup_printf("/api/v1/activity/ticket/%s", args[1]);
		node = venture_cli_request(cli, "GET", path, NULL, error);
	}
	else if ((0 == g_strcmp0(verb, "macro")) && (NULL != args[3]))
	{
		g_autoptr(JsonBuilder) builder = NULL;
		g_autoptr(JsonNode) body = NULL;

		builder = json_builder_new();
		json_builder_begin_object(builder);
		json_builder_set_member_name(builder, "macro");
		json_builder_add_string_value(builder, args[3]);
		json_builder_end_object(builder);
		body = json_builder_get_root(builder);

		path = g_strdup_printf("/api/v1/tickets/%s/macro", args[1]);
		node = venture_cli_request(cli, "POST", path, body, error);
	}
	else if ((0 == g_strcmp0(verb, "triage")) ||
	         (0 == g_strcmp0(verb, "summary")) ||
	         (0 == g_strcmp0(verb, "draft")))
	{
		if (0 == g_strcmp0(verb, "summary"))
		{
			path = g_strdup_printf("/api/v1/tickets/%s/summary", args[1]);
			node = venture_cli_request(cli, "GET", path, NULL, error);
		}
		else if (0 == g_strcmp0(verb, "draft"))
		{
			g_autoptr(JsonBuilder) builder = NULL;
			g_autoptr(JsonNode) body = NULL;

			builder = json_builder_new();
			json_builder_begin_object(builder);
			json_builder_set_member_name(builder, "instruction");
			json_builder_add_string_value(builder,
			                              (NULL != args[3]) ? args[3] : "");
			json_builder_end_object(builder);
			body = json_builder_get_root(builder);

			path = g_strdup_printf("/api/v1/tickets/%s/draft", args[1]);
			node = venture_cli_request(cli, "POST", path, body, error);
		}
		else
		{
			g_autoptr(JsonBuilder) builder = NULL;
			g_autoptr(JsonNode) body = NULL;

			builder = json_builder_new();
			json_builder_begin_object(builder);
			json_builder_set_member_name(builder, "apply");
			json_builder_add_boolean_value(builder,
				(NULL != args[3]) && (0 == g_strcmp0(args[3], "--apply")));
			json_builder_end_object(builder);
			body = json_builder_get_root(builder);

			path = g_strdup_printf("/api/v1/tickets/%s/triage", args[1]);
			node = venture_cli_request(cli, "POST", path, body, error);
		}

		if (NULL == node)
			return -1;

		/*
		 * A summary and a draft are prose, and a table around a
		 * paragraph helps nobody: print the text and let it be piped.
		 */
		if ((VENTURE_OUTPUT_FORMAT_TABLE == cli->format) &&
		    JSON_NODE_HOLDS_OBJECT(node) &&
		    (0 != g_strcmp0(verb, "triage")))
		{
			g_print("%s\n", venture_json_object_get_string(
				json_node_get_object(node),
				(0 == g_strcmp0(verb, "draft")) ? "draft" : "summary", ""));
			return 0;
		}

		venture_cli_output(cli, node);

		return 0;
	}
	else if ((0 == g_strcmp0(verb, "worklog")) && (NULL != args[3]))
	{
		g_autoptr(JsonBuilder) builder = NULL;
		g_autoptr(JsonNode) body = NULL;

		builder = json_builder_new();
		json_builder_begin_object(builder);
		json_builder_set_member_name(builder, "hours");
		json_builder_add_double_value(builder, g_ascii_strtod(args[3], NULL));
		json_builder_set_member_name(builder, "note");
		json_builder_add_string_value(builder,
			(NULL != args[4]) ? args[4] : "");
		json_builder_end_object(builder);
		body = json_builder_get_root(builder);

		path = g_strdup_printf("/api/v1/tickets/%s/worklog", args[1]);
		node = venture_cli_request(cli, "POST", path, body, error);
	}
	else
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		                    "usage: venturectl ticket ID sla|activity|"
		                    "triage [--apply]|summary|draft [AIM]|"
		                    "macro NAME|worklog HOURS [NOTE]");
		return -1;
	}

	if (NULL == node)
		return -1;

	venture_cli_output(cli, node);

	return 0;
}

/*
 * venturectl sprints | sprint ID
 */
static gint
venture_cli_command_sprints(
	VentureCli	 *cli,
	gchar		**args,
	GError		**error
){
	g_autoptr(JsonNode) node = NULL;
	g_autofree gchar *path = NULL;
	JsonArray *rows;
	guint i;

	if (NULL != args[1])
	{
		path = g_strdup_printf("/api/v1/sprints/%s", args[1]);
		node = venture_cli_request(cli, "GET", path, NULL, error);

		if (NULL == node)
			return -1;

		venture_cli_output(cli, node);
		return 0;
	}

	node = venture_cli_request(cli, "GET", "/api/v1/sprints", NULL, error);

	if (NULL == node)
		return -1;

	if ((VENTURE_OUTPUT_FORMAT_TABLE != cli->format) ||
	    !JSON_NODE_HOLDS_ARRAY(node))
	{
		venture_cli_output(cli, node);
		return 0;
	}

	rows = json_node_get_array(node);

	if (0 == json_array_get_length(rows))
	{
		g_print("No sprints.\n");
		return 0;
	}

	g_print("%-6s %-24s %-10s %-8s %-10s %-6s %s\n", "ID", "NAME", "STATUS",
	        "TICKETS", "POINTS", "PCT", "ENDS");

	for (i = 0; i < json_array_get_length(rows); i++)
	{
		JsonObject *row;
		g_autofree gchar *tickets = NULL;
		g_autofree gchar *points = NULL;

		row = json_array_get_object_element(rows, i);
		tickets = g_strdup_printf("%" G_GINT64_FORMAT "/%" G_GINT64_FORMAT,
		                          venture_json_object_get_int(row, "done", 0),
		                          venture_json_object_get_int(row, "tickets", 0));
		points = g_strdup_printf("%" G_GINT64_FORMAT "/%" G_GINT64_FORMAT,
		                         venture_json_object_get_int(row, "points_done", 0),
		                         venture_json_object_get_int(row, "points", 0));
		g_print("%-6" G_GINT64_FORMAT " %-24.24s %-10s %-8s %-10s %-6"
		        G_GINT64_FORMAT " %s\n",
		        venture_json_object_get_int(row, "id", 0),
		        venture_json_object_get_string(row, "name", ""),
		        venture_json_object_get_string(row, "status", ""),
		        tickets, points,
		        venture_json_object_get_int(row, "percent", 0),
		        venture_json_object_get_string(row, "ends_on", "-"));
	}

	return 0;
}

/* Resolve generic printing operations to API routes, validating the record ID
 * before constructing the request instead of sending untyped values. */
static gint
venture_cli_command_printing(
	VentureCli	*cli,
	gchar		**args,
	GError		**error
){
	g_autofree gchar	*path = NULL;
	g_autoptr(JsonNode)	body = NULL;
	g_autoptr(JsonNode)	reply = NULL;
	const gchar			*method = "GET";
	guint				count = g_strv_length(args);

	if (!g_strcmp0(args[0], "printers"))
	{
		if (count == 1 || (count == 2 && !g_strcmp0(args[1], "list")))
		{
			path = g_strdup("/api/v1/printers");
		}
		else if (count == 3 && (!g_strcmp0(args[1], "test") || !g_strcmp0(args[1], "status")))
		{
			g_autofree gchar	*name = g_uri_escape_string(args[2], NULL, FALSE);

			path = g_strdup_printf("/api/v1/printers/%s/%s", name, args[1]);
			if (!g_strcmp0(args[1], "test"))
			{
				method = "POST";
			}
		}
		else
		{
			goto invalid;
		}
	}
	else
	{
		gint64	id;
		gchar	*end;

		if (count < 3 || count > 4 ||
		   (g_strcmp0(args[1], "payment") && g_strcmp0(args[1], "invoice")))
		{
			goto invalid;
		}
		errno = 0;
		id = g_ascii_strtoll(args[2], &end, 10);
		if (errno || *end || id <= 0)
		{
			goto invalid;
		}
		path = g_strdup_printf("/api/v1/print/%s/%" G_GINT64_FORMAT, args[1], id);
		method = "POST";
		body = json_node_new(JSON_NODE_OBJECT);
		json_node_take_object(body, json_object_new());
		if (count == 4)
		{
			json_object_set_string_member(json_node_get_object(body), "printer", args[3]);
		}
	}
	reply = venture_cli_request(cli, method, path, body, error);
	if (!reply)
	{
		return -1;
	}
	venture_cli_output(cli, reply);
	return 0;
invalid:
	g_set_error_literal(
		error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		"usage: venturectl printers [list|test NAME|status NAME] | print TYPE ID [PRINTER]");
	return -1;
}

/*
 * The body of a comment from the command line: the argument, or standard
 * input when it is "-", so a long comment can come from a file or a pipe
 * without fighting the shell's quoting.
 */
static gchar *
venture_cli_comment_body(
	const gchar	 *argument,
	GError		**error
){
	g_autoptr(GString) text = NULL;
	gchar buffer[4096];
	gsize got;

	if (NULL == argument)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		                    "a comment needs something to say: BODY, or - for "
		                    "standard input");
		return NULL;
	}

	if (0 != g_strcmp0(argument, "-"))
		return g_strdup(argument);

	text = g_string_new(NULL);

	while (0 < (got = fread(buffer, 1, sizeof(buffer), stdin)))
	{
		g_string_append_len(text, buffer, (gssize)got);

		/* The server refuses a body past 20,000 bytes; reading far
		 * beyond that would only waste time. */
		if (text->len > (64 * 1024))
			break;
	}

	return g_string_free(g_steal_pointer(&text), FALSE);
}

/* One comment, as a transcript reads: who, when, then the words. */
static void
venture_cli_print_comment(
	JsonObject	*comment,
	const gchar	*indent
){
	g_auto(GStrv) lines = NULL;
	const gchar *body;
	gsize i;

	if (venture_json_object_get_bool(comment, "deleted", FALSE))
	{
		g_print("%s#%" G_GINT64_FORMAT "  (deleted)\n", indent,
		        venture_json_object_get_int(comment, "id", 0));
		return;
	}

	g_print("%s#%" G_GINT64_FORMAT "  %s  %s%s\n", indent,
	        venture_json_object_get_int(comment, "id", 0),
	        venture_json_object_get_string(comment, "author_name", "?"),
	        venture_json_object_get_string(comment, "created_at", ""),
	        (NULL != venture_json_object_get_string(comment, "edited_at", NULL))
	        	? "  (edited)" : "");

	body = venture_json_object_get_string(comment, "body", "");
	lines = g_strsplit(body, "\n", -1);

	for (i = 0; NULL != lines[i]; i++)
		g_print("%s    %s\n", indent, lines[i]);
}

/*
 * Whether the arguments are `comments add ticket ...`: the one comment
 * verb that writes an ordinary record, so the one --stage and --internal
 * mean something to.
 */
static gboolean
venture_cli_comments_ticket_add(gchar **args)
{
	if ((0 != g_strcmp0(args[0], "comments")) &&
	    (0 != g_strcmp0(args[0], "comment")))
		return FALSE;

	/* args[2] is at worst the terminating NULL once args[1] matched. */
	return (0 == g_strcmp0(args[1], "add")) &&
	       (0 == g_strcmp0(args[2], "ticket"));
}

/*
 * Reads the ticket a thread belongs to: it must exist, and its
 * organization is where its comments are filed and listed.
 */
static gboolean
venture_cli_ticket_for_thread(
	VentureCli	 *cli,
	const gchar	 *id_text,
	gint64		 *out_id,
	gint64		 *out_organization_id,
	GError		**error
){
	g_autoptr(JsonNode) ticket = NULL;
	g_autofree gchar *path = NULL;

	if (!g_ascii_string_to_signed(id_text, 10, 1, G_MAXINT64, out_id, NULL))
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		            "\"%s\" is not a ticket id", id_text);
		return FALSE;
	}

	path = g_strdup_printf("/api/v1/ticket/%" G_GINT64_FORMAT, *out_id);
	ticket = venture_cli_request(cli, "GET", path, NULL, error);

	if (NULL == ticket)
		return FALSE;

	if (!JSON_NODE_HOLDS_OBJECT(ticket))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_SERIALIZATION,
		                    "The server returned something that is not a ticket");
		return FALSE;
	}

	*out_organization_id = venture_json_object_get_int(
		json_node_get_object(ticket), "organization_id", 0);

	return TRUE;
}

/*
 * `comments add ticket ID BODY`: a ticket takes no generic comment, its
 * conversation is ticket_comment records. This is the route `create
 * ticket_comment` uses, so staging behaves as it does there. The ticket's
 * organization and the time are sent because the page's Comment button
 * writes them and the generic route would not: it files a record that
 * names no organization in the default one.
 */
static gint
venture_cli_ticket_comment_add(
	VentureCli	 *cli,
	const gchar	 *id_text,
	const gchar	 *argument,
	gboolean	  internal,
	GError		**error
){
	g_autoptr(JsonBuilder) builder = NULL;
	g_autoptr(JsonNode) body = NULL;
	g_autoptr(JsonNode) node = NULL;
	g_autoptr(GDateTime) now = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *when = NULL;
	g_autofree gchar *path = NULL;
	gint64 ticket_id = 0;
	gint64 organization_id = 0;

	text = venture_cli_comment_body(argument, error);

	if (NULL == text)
		return -1;

	if (venture_string_is_empty(text))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		                    "A comment needs a body");
		return -1;
	}

	/* The reader stops past 64 KiB, and nothing on the server would
	 * refuse what is left of a ticket comment. */
	if (strlen(text) > (64 * 1024))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		                    "A ticket comment from venturectl is at most 64 KiB");
		return -1;
	}

	if (!venture_cli_ticket_for_thread(cli, id_text, &ticket_id,
	                                   &organization_id, error))
		return -1;

	now = venture_time_now();
	when = venture_time_to_string(now);

	builder = json_builder_new();
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "organization_id");
	json_builder_add_int_value(builder, organization_id);
	json_builder_set_member_name(builder, "ticket_id");
	json_builder_add_int_value(builder, ticket_id);
	json_builder_set_member_name(builder, "body");
	json_builder_add_string_value(builder, text);
	json_builder_set_member_name(builder, "internal");
	json_builder_add_boolean_value(builder, internal);
	json_builder_set_member_name(builder, "occurred_at");
	json_builder_add_string_value(builder, when);
	json_builder_end_object(builder);
	body = json_builder_get_root(builder);

	path = venture_cli_write_path(cli, "/api/v1/ticket_comment");
	node = venture_cli_request(cli, "POST", path, body, error);

	if (NULL == node)
		return -1;

	venture_cli_report_staged(cli, node);
	venture_cli_output(cli, node);

	return 0;
}

/*
 * `comments list ticket ID`: the ticket's whole ticket_comment thread,
 * oldest first, a page at a time. A table-format run reads as a
 * transcript; the others get {total, count, records}.
 */
static gint
venture_cli_ticket_comment_list(
	VentureCli	 *cli,
	const gchar	 *id_text,
	GError		**error
){
	g_autoptr(JsonArray) records = NULL;
	g_autoptr(JsonObject) result = NULL;
	g_autoptr(JsonNode) node = NULL;
	gint64 ticket_id = 0;
	gint64 organization_id = 0;
	gint64 total = 0;
	guint count;
	guint i;

	if (!venture_cli_ticket_for_thread(cli, id_text, &ticket_id,
	                                   &organization_id, error))
		return -1;

	records = json_array_new();

	do
	{
		g_autoptr(JsonNode) page = NULL;
		g_autofree gchar *path = NULL;
		JsonArray *rows;

		path = g_strdup_printf("/api/v1/ticket_comment?ticket_id=%" G_GINT64_FORMAT
		                       "&organization_id=%" G_GINT64_FORMAT
		                       "&order=id&limit=200&offset=%u",
		                       ticket_id, organization_id,
		                       json_array_get_length(records));
		page = venture_cli_request(cli, "GET", path, NULL, error);

		if (NULL == page)
			return -1;

		total = venture_json_object_get_int(json_node_get_object(page), "total", 0);
		rows = json_object_get_array_member(json_node_get_object(page), "records");
		count = json_array_get_length(rows);

		for (i = 0; i < count; i++)
			json_array_add_element(records, json_array_dup_element(rows, i));
	}
	while ((0 != count) && ((gint64)json_array_get_length(records) < total));

	count = json_array_get_length(records);

	if (VENTURE_OUTPUT_FORMAT_TABLE != cli->format)
	{
		result = json_object_new();
		json_object_set_int_member(result, "total", total);
		json_object_set_int_member(result, "count", count);
		json_object_set_array_member(result, "records", json_array_ref(records));
		node = json_node_new(JSON_NODE_OBJECT);
		json_node_set_object(node, result);
		venture_cli_output(cli, node);
		return 0;
	}

	if (0 == count)
	{
		g_print("Nothing said yet. `venturectl comments add ticket %s BODY` "
		        "starts the conversation.\n", id_text);
		return 0;
	}

	/* The ids are ticket_comment ids, a different series from the ids
	 * `comments edit|delete` take, so each line says which it is. */
	for (i = 0; i < count; i++)
	{
		JsonObject *comment = json_array_get_object_element(records, i);
		g_auto(GStrv) lines = NULL;
		gsize j;

		g_print("%sticket_comment #%" G_GINT64_FORMAT "  %s  %s  internal=%s\n",
		        (0 == i) ? "" : "\n",
		        venture_json_object_get_int(comment, "id", 0),
		        venture_json_object_get_string(comment, "author", "?"),
		        venture_json_object_get_string(comment, "created_at", ""),
		        venture_json_object_get_bool(comment, "internal", FALSE)
			? "true" : "false");

		lines = g_strsplit(venture_json_object_get_string(comment, "body", ""),
		                   "\n", -1);

		for (j = 0; NULL != lines[j]; j++)
			g_print("    %s\n", lines[j]);
	}

	return 0;
}

/*
 * `comments reply|get|edit|delete` take only an id, and a ticket_comment
 * id is from another series, so say where one goes when nothing is found.
 */
static void
venture_cli_comment_hint(
	const gchar	 *verb,
	GError		**error
){
	g_autofree gchar *message = NULL;

	if ((NULL == error) ||
	    !g_error_matches(*error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND))
		return;

	message = g_strdup((*error)->message);
	g_clear_error(error);
	g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND,
	            "%s (comments %s takes a comment id; for a ticket's conversation "
	            "use `venturectl get|update|delete ticket_comment ID`, or answer "
	            "with `venturectl comments add ticket TICKET_ID BODY`)",
	            message, verb);
}

/*
 * venturectl comments list TYPE ID | add TYPE ID BODY | reply ID BODY |
 * get ID | edit ID BODY | delete ID
 *
 * A comment is not a record you create with `create`: the server takes
 * its author from the token, places it on its record and tells the people
 * it names, and the generic routes refuse it. Nothing here stages: a
 * comment changes no business record. A ticket is the exception to all of
 * that: list and add work on its ticket_comment records.
 */
static gint
venture_cli_command_comments(
	VentureCli	 *cli,
	gchar		**args,
	gboolean	  internal,
	GError		**error
){
	g_autoptr(JsonNode) node = NULL;
	g_autofree gchar *path = NULL;
	const gchar *verb = args[1];

	if (NULL == verb)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
			"usage: venturectl comments list TYPE ID | add TYPE ID BODY | "
			"reply ID BODY | get ID | edit ID BODY | delete ID  (comments help)");
		return -1;
	}

	if (0 == g_strcmp0(verb, "help"))
	{
		g_print(
			"usage:\n"
			"  venturectl comments list TYPE ID        a record's discussion\n"
			"  venturectl comments add TYPE ID BODY    start a thread; BODY - reads stdin\n"
			"  venturectl comments reply ID BODY       answer a comment, in its thread\n"
			"  venturectl comments get ID              one comment\n"
			"  venturectl comments edit ID BODY        change your own comment\n"
			"  venturectl comments delete ID           yours, or any as an owner/admin\n"
			"\n"
			"Bodies are markdown. @username tells somebody who may read the\n"
			"record; #type/id links a record.\n"
			"\n"
			"A ticket's conversation is ticket_comment records:\n"
			"  venturectl comments add ticket ID BODY  a comment, as the page's button writes\n"
			"                                          it; --internal makes it a note\n"
			"  venturectl comments list ticket ID      the conversation, with internal=\n"
			"add takes --stage there. reply, get, edit and delete do NOT take a\n"
			"ticket_comment id (the same number may be an unrelated comment): use\n"
			"`venturectl get|update|delete ticket_comment ID`.\n"
			"\n"
			"Examples:\n"
			"  venturectl comments add ticket 7 'Fixed in the next release.'\n"
			"  venturectl comments add ticket 7 'Asked billing first.' --internal\n"
			"  venturectl comments add invoice 12 'Sent a reminder, @bob -- see #payment/4'\n"
			"  venturectl comments reply 31 'Paid this morning.'\n"
			"  git log -1 --format=%%B | venturectl comments add release 3 -\n");
		return 0;
	}

	if (venture_cli_comments_ticket_add(args) && (NULL != args[3]))
		return venture_cli_ticket_comment_add(cli, args[3], args[4], internal, error);

	if ((0 == g_strcmp0(verb, "list")) && (0 == g_strcmp0(args[2], "ticket")) &&
	    (NULL != args[3]))
		return venture_cli_ticket_comment_list(cli, args[3], error);

	if ((0 == g_strcmp0(verb, "list")) && (NULL != args[2]) && (NULL != args[3]))
	{
		g_autofree gchar *type = g_uri_escape_string(args[2], NULL, FALSE);
		g_autofree gchar *id = g_uri_escape_string(args[3], NULL, FALSE);
		JsonArray *threads;
		guint i;

		path = g_strdup_printf("/api/v1/comments?subject_type=%s&subject_id=%s",
		                       type, id);
		node = venture_cli_request(cli, "GET", path, NULL, error);

		if (NULL == node)
			return -1;

		if ((VENTURE_OUTPUT_FORMAT_TABLE != cli->format) ||
		    !JSON_NODE_HOLDS_OBJECT(node))
		{
			venture_cli_output(cli, node);
			return 0;
		}

		threads = json_object_get_array_member(json_node_get_object(node),
		                                       "comments");

		if (0 == json_array_get_length(threads))
		{
			g_print("Nothing said yet. `venturectl comments add %s %s BODY` "
			        "starts the discussion.\n", args[2], args[3]);
			return 0;
		}

		for (i = 0; i < json_array_get_length(threads); i++)
		{
			JsonObject *top = json_array_get_object_element(threads, i);
			JsonArray *replies = json_object_get_array_member(top, "replies");
			guint j;

			if (i > 0)
				g_print("\n");

			venture_cli_print_comment(top, "");

			for (j = 0; j < json_array_get_length(replies); j++)
				venture_cli_print_comment(
					json_array_get_object_element(replies, j), "  > ");
		}

		return 0;
	}

	if (((0 == g_strcmp0(verb, "add")) && (NULL != args[2]) && (NULL != args[3])) ||
	    ((0 == g_strcmp0(verb, "reply")) && (NULL != args[2])))
	{
		g_autoptr(JsonBuilder) builder = NULL;
		g_autoptr(JsonNode) body = NULL;
		g_autoptr(JsonNode) parent = NULL;
		g_autofree gchar *text = NULL;
		const gchar *subject_type = args[2];
		gint64 subject_id;
		gint64 parent_id = 0;
		gboolean reply = (0 == g_strcmp0(verb, "reply"));

		text = venture_cli_comment_body(reply ? args[3] : args[4], error);

		if (NULL == text)
			return -1;

		/* A reply is filed on the comment's own record. */
		if (reply)
		{
			JsonObject *object;

			parent_id = g_ascii_strtoll(args[2], NULL, 10);
			path = g_strdup_printf("/api/v1/comments/%" G_GINT64_FORMAT, parent_id);
			parent = venture_cli_request(cli, "GET", path, NULL, error);

			if ((NULL == parent) || !JSON_NODE_HOLDS_OBJECT(parent))
			{
				venture_cli_comment_hint(verb, error);
				return -1;
			}

			object = json_node_get_object(parent);
			subject_type = venture_json_object_get_string(object, "subject_type", "");
			subject_id = venture_json_object_get_int(object, "subject_id", 0);
		}
		else
		{
			subject_id = g_ascii_strtoll(args[3], NULL, 10);
		}

		/* Typed, not stringly: the server reads ids as numbers. */
		builder = json_builder_new();
		json_builder_begin_object(builder);
		json_builder_set_member_name(builder, "subject_type");
		json_builder_add_string_value(builder, subject_type);
		json_builder_set_member_name(builder, "subject_id");
		json_builder_add_int_value(builder, subject_id);
		json_builder_set_member_name(builder, "parent_id");
		json_builder_add_int_value(builder, parent_id);
		json_builder_set_member_name(builder, "body");
		json_builder_add_string_value(builder, text);
		json_builder_end_object(builder);
		body = json_builder_get_root(builder);

		node = venture_cli_request(cli, "POST", "/api/v1/comments", body, error);
	}
	else if ((0 == g_strcmp0(verb, "get")) && (NULL != args[2]))
	{
		path = g_strdup_printf("/api/v1/comments/%" G_GINT64_FORMAT,
		                       g_ascii_strtoll(args[2], NULL, 10));
		node = venture_cli_request(cli, "GET", path, NULL, error);
	}
	else if ((0 == g_strcmp0(verb, "edit")) && (NULL != args[2]))
	{
		g_autoptr(JsonBuilder) builder = NULL;
		g_autoptr(JsonNode) body = NULL;
		g_autofree gchar *text = NULL;

		text = venture_cli_comment_body(args[3], error);

		if (NULL == text)
			return -1;

		builder = json_builder_new();
		json_builder_begin_object(builder);
		json_builder_set_member_name(builder, "body");
		json_builder_add_string_value(builder, text);
		json_builder_end_object(builder);
		body = json_builder_get_root(builder);

		path = g_strdup_printf("/api/v1/comments/%" G_GINT64_FORMAT,
		                       g_ascii_strtoll(args[2], NULL, 10));
		node = venture_cli_request(cli, "PATCH", path, body, error);
	}
	else if ((0 == g_strcmp0(verb, "delete")) && (NULL != args[2]))
	{
		path = g_strdup_printf("/api/v1/comments/%" G_GINT64_FORMAT,
		                       g_ascii_strtoll(args[2], NULL, 10));
		node = venture_cli_request(cli, "DELETE", path, NULL, error);
	}
	else
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
			"usage: venturectl comments list TYPE ID | add TYPE ID BODY | "
			"reply ID BODY | get ID | edit ID BODY | delete ID");
		return -1;
	}

	if (NULL == node)
	{
		if (0 != g_strcmp0(verb, "add"))
			venture_cli_comment_hint(verb, error);

		return -1;
	}

	venture_cli_output(cli, node);

	return 0;
}

/* Follow record activity using the same type/ID arguments as other commands. */
static gint
venture_cli_command_watch(
	VentureCli	 *cli,
	gchar		**args,
	GError		**error
){
	g_autoptr(JsonNode) node = NULL;

	if ((NULL == args[1]) || (NULL == args[2]))
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		            "usage: venturectl %s TYPE ID", args[0]);
		return -1;
	}

	if (0 == g_strcmp0(args[0], "activity"))
	{
		g_autofree gchar *path = NULL;

		path = g_strdup_printf("/api/v1/activity/%s/%s", args[1], args[2]);
		node = venture_cli_request(cli, "GET", path, NULL, error);
	}
	else
	{
		g_autoptr(JsonBuilder) builder = NULL;
		g_autoptr(JsonNode) body = NULL;

		builder = json_builder_new();
		json_builder_begin_object(builder);
		json_builder_set_member_name(builder, "type");
		json_builder_add_string_value(builder, args[1]);
		json_builder_set_member_name(builder, "id");
		json_builder_add_int_value(builder, g_ascii_strtoll(args[2], NULL, 10));
		json_builder_set_member_name(builder, "watch");
		json_builder_add_boolean_value(builder,
			(0 == g_strcmp0(args[0], "watch")));
		json_builder_end_object(builder);
		body = json_builder_get_root(builder);

		node = venture_cli_request(cli, "POST", "/api/v1/watch", body, error);
	}

	if (NULL == node)
		return -1;

	venture_cli_output(cli, node);

	return 0;
}

/*
 * venturectl bulk TYPE ID,ID,... field=value ... | --delete
 *
 * One request, one transaction: a value one record refuses leaves all of
 * them as they were, which is what makes it safe to run over a filter's
 * worth of ids.
 */
static gint
venture_cli_command_bulk(
	VentureCli	 *cli,
	gchar		**args,
	GError		**error
){
	g_autoptr(JsonBuilder) builder = NULL;
	g_autoptr(JsonNode) body = NULL;
	g_autoptr(JsonNode) node = NULL;
	g_autofree gchar *path = NULL;
	g_auto(GStrv) ids = NULL;
	gboolean remove = FALSE;
	gsize i;

	if ((NULL == args[1]) || (NULL == args[2]) || (NULL == args[3]))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		                    "usage: venturectl bulk TYPE ID,ID,... "
		                    "field=value ... | --delete");
		return -1;
	}

	builder = json_builder_new();
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "ids");
	json_builder_begin_array(builder);
	/* Removing and changing at once: one of the two was not meant. */
	if ((0 == g_strcmp0(args[3], "--delete")) && (NULL != args[4]))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		                    "bulk takes --delete or field=value, not both");
		return -1;
	}

	ids = g_strsplit(args[2], ",", -1);

	for (i = 0; NULL != ids[i]; i++)
	{
		if ('\0' != ids[i][0])
			json_builder_add_int_value(builder,
				g_ascii_strtoll(ids[i], NULL, 10));
	}

	json_builder_end_array(builder);

	if (0 == g_strcmp0(args[3], "--delete"))
	{
		remove = TRUE;
		json_builder_set_member_name(builder, "delete");
		json_builder_add_boolean_value(builder, TRUE);
	}
	else
	{
		json_builder_set_member_name(builder, "changes");
		json_builder_begin_object(builder);

		for (i = 3; NULL != args[i]; i++)
		{
			gchar *equals;

			equals = strchr(args[i], '=');

			if (NULL == equals)
			{
				g_set_error(error, VENTURE_ERROR,
				            VENTURE_ERROR_INVALID_ARGUMENT,
				            "\"%s\" is not field=value", args[i]);
				return -1;
			}

			*equals = '\0';
			json_builder_set_member_name(builder, args[i]);
			json_builder_add_string_value(builder, equals + 1);
		}

		json_builder_end_object(builder);
	}

	json_builder_end_object(builder);
	body = json_builder_get_root(builder);

	path = g_strdup_printf("/api/v1/%s/bulk", args[1]);
	node = venture_cli_request(cli, "POST", path, body, error);

	if (NULL == node)
		return -1;

	if (!cli->quiet && JSON_NODE_HOLDS_OBJECT(node))
		g_print("%" G_GINT64_FORMAT " %s.\n",
		        venture_json_object_get_int(json_node_get_object(node),
		                                    "changed", 0),
		        remove ? "removed" : "changed");
	else
		venture_cli_output(cli, node);

	return 0;
}

/*
 * venturectl incident ID ticket
 */
static gint
venture_cli_command_incident(
	VentureCli	 *cli,
	gchar		**args,
	GError		**error
){
	g_autoptr(JsonNode) node = NULL;
	g_autofree gchar *path = NULL;

	if ((NULL == args[1]) ||
	    ((0 != g_strcmp0(args[2], "ticket")) &&
	     (0 != g_strcmp0(args[2], "postmortem"))))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		                    "usage: venturectl incident ID ticket | "
		                    "incident ID postmortem");
		return -1;
	}

	path = g_strdup_printf("/api/v1/incidents/%s/%s", args[1], args[2]);
	node = venture_cli_request(cli, "POST", path, NULL, error);

	if (NULL == node)
		return -1;

	venture_cli_output(cli, node);

	return 0;
}

/*
 * venturectl environment ID rollback [REASON]
 * venturectl milestone ID forecast
 * venturectl build ID triage | build ID ticket
 *
 * The factory's verbs on a record that is not a release, in the shape
 * `incident ID ticket` already has: the record, then what to do to it.
 */
static gint
venture_cli_command_factory_record(
	VentureCli	 *cli,
	gchar		**args,
	GError		**error
){
	g_autoptr(JsonBuilder) builder = NULL;
	g_autoptr(JsonNode) body = NULL;
	g_autoptr(JsonNode) node = NULL;
	g_autofree gchar *path = NULL;
	const gchar *noun;
	const gchar *verb;
	const gchar *method;

	noun = args[0];
	verb = (NULL != args[1]) ? args[2] : NULL;
	method = "POST";

	if ((0 == g_strcmp0(noun, "environment")) &&
	    (0 == g_strcmp0(verb, "rollback")))
	{
		builder = json_builder_new();
		json_builder_begin_object(builder);
		json_builder_set_member_name(builder, "reason");
		json_builder_add_string_value(builder,
		                              (NULL != args[3]) ? args[3] : "");
		json_builder_end_object(builder);
		body = json_builder_get_root(builder);
		path = g_strdup_printf("/api/v1/environments/%s/rollback", args[1]);
	}
	else if ((0 == g_strcmp0(noun, "milestone")) &&
	         (0 == g_strcmp0(verb, "forecast")))
	{
		method = "GET";
		path = g_strdup_printf("/api/v1/milestones/%s/forecast", args[1]);
	}
	else if ((0 == g_strcmp0(noun, "build")) &&
	         ((0 == g_strcmp0(verb, "triage")) ||
	          (0 == g_strcmp0(verb, "ticket"))))
	{
		path = g_strdup_printf("/api/v1/builds/%s/%s", args[1], verb);
	}
	else
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		                    "usage: venturectl environment ID rollback "
		                    "[REASON] | milestone ID forecast | build ID "
		                    "triage | build ID ticket");
		return -1;
	}

	node = venture_cli_request(cli, method, path, body, error);

	if (NULL == node)
		return -1;

	venture_cli_output(cli, node);

	return 0;
}

/*
 * venturectl token mint [name=NAME] [user=USERNAME | user_id=N]
 *                       [expires_in_days=N]
 *
 * Mints an API token through POST /api/v1/tokens. With user= or user_id=
 * an administrator mints it for that account: it carries that account's
 * role and organization memberships, not the administrator's.
 *
 * The body is built typed rather than through venture_cli_values_from_args(),
 * which sends every value as a string: the server refuses a string
 * expires_in_days or user_id outright, so a number has to go out as one.
 *
 * Unless -f names a format, only the secret goes to standard output --
 * piped or not, since being piped is the point -- so it can be captured or
 * handed straight to whatever keeps it; who it belongs to and the once-only
 * warning go to standard error. -f json (or yaml) prints the whole answer.
 */
static gint
venture_cli_command_token(
	VentureCli	 *cli,
	gchar		**args,
	GError		**error
){
	g_autoptr(JsonBuilder) builder = NULL;
	g_autoptr(JsonNode) body = NULL;
	g_autoptr(JsonNode) node = NULL;
	JsonObject *answer;
	gint i;

	if ((NULL == args[1]) || (0 != g_strcmp0(args[1], "mint")))
	{
		g_set_error_literal(error, VENTURE_ERROR,
		                    VENTURE_ERROR_INVALID_ARGUMENT,
		                    "usage: venturectl token mint [name=NAME] "
		                    "[user=USERNAME | user_id=N] "
		                    "[expires_in_days=N]");
		return -1;
	}

	builder = json_builder_new();
	json_builder_begin_object(builder);

	for (i = 2; NULL != args[i]; i++)
	{
		g_auto(GStrv) parts = NULL;
		const gchar *key;
		const gchar *value;

		parts = g_strsplit(args[i], "=", 2);

		if ((NULL == parts[0]) || (NULL == parts[1]))
		{
			g_set_error(error, VENTURE_ERROR,
			            VENTURE_ERROR_INVALID_ARGUMENT,
			            "expected key=value, got '%s'", args[i]);
			return -1;
		}

		key = parts[0];
		value = parts[1];

		/* The two numbers: checked here so a typo is refused before
		 * anything is sent, rather than minting with no expiry. */
		if ((0 == g_strcmp0(key, "user_id")) ||
		    (0 == g_strcmp0(key, "expires_in_days")))
		{
			guint64 number = 0;

			if (!g_ascii_string_to_unsigned(value, 10, 1, G_MAXINT32,
			                                &number, NULL))
			{
				g_set_error(error, VENTURE_ERROR,
				            VENTURE_ERROR_INVALID_ARGUMENT,
				            "%s must be a positive whole number", key);
				return -1;
			}

			json_builder_set_member_name(builder, key);
			json_builder_add_int_value(builder, (gint64)number);
		}
		else if ((0 == g_strcmp0(key, "user")) ||
		         (0 == g_strcmp0(key, "username")))
		{
			json_builder_set_member_name(builder, "username");
			json_builder_add_string_value(builder, value);
		}
		else if (0 == g_strcmp0(key, "name"))
		{
			json_builder_set_member_name(builder, "name");
			json_builder_add_string_value(builder, value);
		}
		else
		{
			g_set_error(error, VENTURE_ERROR,
			            VENTURE_ERROR_INVALID_ARGUMENT,
			            "unknown option '%s': token mint takes name, "
			            "user, user_id and expires_in_days", key);
			return -1;
		}
	}

	json_builder_end_object(builder);
	body = json_builder_get_root(builder);

	node = venture_cli_request(cli, "POST", "/api/v1/tokens", body, error);

	if (NULL == node)
		return -1;

	if ((cli->format_from_argv &&
	     (VENTURE_OUTPUT_FORMAT_TABLE != cli->format)) ||
	    !JSON_NODE_HOLDS_OBJECT(node))
	{
		venture_cli_output(cli, node);
		return 0;
	}

	answer = json_node_get_object(node);
	g_print("%s\n", venture_json_object_get_string(answer, "token", ""));
	g_printerr("Token %" G_GINT64_FORMAT " for user %" G_GINT64_FORMAT
	           " (%s). This is the only time it is shown.\n",
	           venture_json_object_get_int(answer, "id", 0),
	           venture_json_object_get_int(answer, "user_id", 0),
	           venture_json_object_get_string(answer, "role", "?"));

	return 0;
}

/*
 * venturectl webhooks | webhook test ID | webhook secret ID | webhook token ID
 *
 * A push webhook's token is read from standard input, never argv: argv is
 * readable by every process on the host and lands in shell history.
 */
static gint
venture_cli_command_webhooks(
	VentureCli	 *cli,
	gchar		**args,
	GError		**error
){
	g_autoptr(JsonNode) node = NULL;
	g_autofree gchar *path = NULL;
	JsonArray *rows;
	guint i;

	if (0 == g_strcmp0(args[0], "webhook"))
	{
		const gchar *verb;

		verb = args[1];

		if ((NULL == verb) || (NULL == args[2]) ||
		    ((0 != g_strcmp0(verb, "test")) &&
		     (0 != g_strcmp0(verb, "secret")) &&
		     (0 != g_strcmp0(verb, "token"))))
		{
			g_set_error_literal(error, VENTURE_ERROR,
			                    VENTURE_ERROR_INVALID_ARGUMENT,
			                    "usage: venturectl webhook test ID | "
			                    "webhook secret ID | webhook token ID < token-file");
			return -1;
		}

		if (0 == g_strcmp0(verb, "token"))
		{
			g_autofree gchar *token = NULL;
			g_autoptr(JsonBuilder) builder = NULL;
			g_autoptr(JsonNode) body = NULL;

			token = venture_cli_read_secret(error);

			if (NULL == token)
				return -1;

			builder = json_builder_new();
			json_builder_begin_object(builder);
			json_builder_set_member_name(builder, "token");
			json_builder_add_string_value(builder, token);
			json_builder_end_object(builder);
			body = json_builder_get_root(builder);
			path = g_strdup_printf("/api/v1/webhooks/%s/token", args[2]);
			node = venture_cli_request(cli, "POST", path, body, error);

			if (NULL == node)
				return -1;

			venture_cli_output(cli, node);

			return 0;
		}

		path = g_strdup_printf("/api/v1/webhooks/%s/%s", args[2],
		                       (0 == g_strcmp0(verb, "test")) ? "test"
		                                                      : "secret");
		node = venture_cli_request(cli, "POST", path, NULL, error);

		if (NULL == node)
			return -1;

		venture_cli_output(cli, node);

		return 0;
	}

	node = venture_cli_request(cli, "GET", "/api/v1/webhooks", NULL, error);

	if (NULL == node)
		return -1;

	if ((VENTURE_OUTPUT_FORMAT_TABLE != cli->format) ||
	    !JSON_NODE_HOLDS_ARRAY(node))
	{
		venture_cli_output(cli, node);
		return 0;
	}

	rows = json_node_get_array(node);

	if (0 == json_array_get_length(rows))
	{
		g_print("Nothing is listening. `venturectl create webhook "
		        "name=... url=https://... events='ticket.*'`, then "
		        "`venturectl webhook secret ID`.\n");
		return 0;
	}

	g_print("%-5s %-20s %-8s %-7s %-5s %-24s %s\n", "ID", "NAME", "ACTIVE",
	        "SIGNED", "FAILS", "EVENTS", "URL");

	for (i = 0; i < json_array_get_length(rows); i++)
	{
		JsonObject *row;

		row = json_array_get_object_element(rows, i);
		g_print("%-5" G_GINT64_FORMAT " %-20.20s %-8s %-7s %-5" G_GINT64_FORMAT
		        " %-24.24s %s\n",
		        venture_json_object_get_int(row, "id", 0),
		        venture_json_object_get_string(row, "name", ""),
		        venture_json_object_get_bool(row, "active", FALSE) ? "yes"
		                                                           : "",
		        venture_json_object_get_bool(row, "signed", FALSE) ? "yes"
		                                                           : "no",
		        venture_json_object_get_int(row, "failure_count", 0),
		        venture_json_object_get_string(row, "events", "*"),
		        venture_json_object_get_string(row, "url", ""));
	}

	return 0;
}

/*
 * venturectl link SOURCE_TYPE ID TARGET_TYPE ID [kind=...] [note=...]
 *
 * Goes through POST /api/v1/links, so the server's checks -- both ends
 * exist, no self-link, no duplicate -- apply, and --stage works the way it
 * does for create.
 */
static gint
venture_cli_command_link(
	VentureCli	 *cli,
	gchar		**args,
	GError		**error
){
	g_autoptr(JsonBuilder) builder = NULL;
	g_autoptr(JsonNode) body = NULL;
	g_autoptr(JsonNode) node = NULL;
	g_autofree gchar *path = NULL;
	const gchar *kind = "related";
	const gchar *note = "";
	gsize i;

	if ((NULL == args[1]) || (NULL == args[2]) || (NULL == args[3]) ||
	    (NULL == args[4]))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		                    "usage: venturectl link SOURCE_TYPE ID "
		                    "TARGET_TYPE ID [kind=KIND] [note=TEXT]");
		return -1;
	}

	for (i = 5; NULL != args[i]; i++)
	{
		if (g_str_has_prefix(args[i], "kind="))
			kind = args[i] + strlen("kind=");
		else if (g_str_has_prefix(args[i], "note="))
			note = args[i] + strlen("note=");
		else
		{
			g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
			            "\"%s\" is not kind=... or note=...", args[i]);
			return -1;
		}
	}

	builder = json_builder_new();
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "source_type");
	json_builder_add_string_value(builder, args[1]);
	json_builder_set_member_name(builder, "source_id");
	json_builder_add_int_value(builder, g_ascii_strtoll(args[2], NULL, 10));
	json_builder_set_member_name(builder, "kind");
	json_builder_add_string_value(builder, kind);
	json_builder_set_member_name(builder, "target_type");
	json_builder_add_string_value(builder, args[3]);
	json_builder_set_member_name(builder, "target_id");
	json_builder_add_int_value(builder, g_ascii_strtoll(args[4], NULL, 10));
	json_builder_set_member_name(builder, "note");
	json_builder_add_string_value(builder, note);
	json_builder_end_object(builder);
	body = json_builder_get_root(builder);

	path = venture_cli_write_path(cli, "/api/v1/links");
	node = venture_cli_request(cli, "POST", path, body, error);

	if (NULL == node)
		return -1;

	if (venture_cli_report_staged(cli, node))
		return 0;

	venture_cli_output(cli, node);

	return 0;
}

/*
 * venturectl modules
 *
 * Which modules the server runs, in dependency order. Asked of the server
 * rather than computed here: a plugin's module exists only there, and the
 * resolved state depends on the server's configuration, not this
 * machine's.
 */
static gint
venture_cli_command_modules(
	VentureCli	 *cli,
	gchar		**args,
	GError		**error
){
	g_autoptr(JsonNode) node = NULL;
	JsonArray *modules;
	guint i;

	node = venture_cli_request(cli, "GET", "/api/v1/modules", NULL, error);

	if (NULL == node)
		return -1;

	if (VENTURE_OUTPUT_FORMAT_TABLE != cli->format)
	{
		venture_cli_output(cli, node);
		return 0;
	}

	if (!JSON_NODE_HOLDS_ARRAY(node))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_SERIALIZATION,
		                    "The server did not return a list of modules");
		return -1;
	}

	modules = json_node_get_array(node);

	g_print("%-12s %-9s %-24s %s\n", "MODULE", "STATE", "REQUIRES", "NOTE");

	for (i = 0; i < json_array_get_length(modules); i++)
	{
		g_autoptr(GString) requires = NULL;
		JsonObject *module;
		JsonArray *names;
		const gchar *reason;
		const gchar *state;
		guint j;

		module = json_array_get_object_element(modules, i);
		names = json_object_has_member(module, "requires")
			? json_object_get_array_member(module, "requires") : NULL;
		requires = g_string_new(NULL);

		for (j = 0; (NULL != names) && (j < json_array_get_length(names)); j++)
		{
			if (j > 0)
				g_string_append(requires, ", ");

			g_string_append(requires,
			                json_array_get_string_element(names, j));
		}

		if (venture_json_object_get_bool(module, "locked", FALSE))
			state = "locked";
		else if (venture_json_object_get_bool(module, "enabled", FALSE))
			state = "enabled";
		else
			state = "disabled";

		reason = venture_json_object_get_string(module, "disabled_reason",
		                                        NULL);

		g_print("%-12s %-9s %-24s %s\n",
		        venture_json_object_get_string(module, "name", "?"), state,
		        requires->str, (NULL != reason) ? reason : "");
	}

	return 0;
}

/*
 * venturectl mcp
 *
 * A stdio MCP server, so an AI coding agent can drive VENTURE the way it
 * drives any other tool server: through an .mcp.json entry naming this
 * command. The tool surface is built at startup from GET /api/v1/schema, so
 * a record type registered by a plugin is offered without a line changing
 * here.
 *
 * Two things about this subcommand are deliberately unlike the others.
 *
 * It takes its credential from the environment -- VENTURE_TOKEN -- and
 * refuses --token outright. An MCP server is spawned by an agent from a
 * config file, and a credential written into that file's argv is visible in
 * `ps` to every account on the host; a process's environment is readable
 * only by its owner. --server is honoured, because a hostname is not a
 * secret; with none given the server reads VENTURE_URL, then VENTURE_SERVER.
 *
 * And it must not write anything to standard output except protocol
 * messages: stdout is the transport. Every diagnostic goes to stderr,
 * including GLib's, which by default does not.
 */
static gint
venture_cli_command_mcp(
	VentureCli	 *cli,
	gchar		**args,
	GError		**error
){
	g_autoptr(VentureMcpServer) server = NULL;

	/*
	 * Refused rather than ignored.
	 *
	 * `mcp` reads its token from the environment and would otherwise
	 * quietly disregard one passed as an argument -- and somebody who
	 * passed it would believe it had been used, having already exposed it
	 * in `ps` and in the shell history for nothing.
	 */
	if (cli->token_from_argv)
	{
		g_set_error_literal(error, VENTURE_ERROR,
		                    VENTURE_ERROR_INVALID_ARGUMENT,
		                    "`venturectl mcp` does not take --token. An argv "
		                    "is world-readable through /proc and lands in "
		                    "the shell's history, and an MCP server is "
		                    "spawned from a config file that would then hold "
		                    "the credential. Set VENTURE_TOKEN in the "
		                    "environment instead.\n"
		                    "Rotate that token: it has already been exposed.");
		return -1;
	}

	/* --server is not a secret, so it is honoured. With none given the
	 * server reads VENTURE_URL, then VENTURE_SERVER. */
	server = venture_mcp_server_new(
		cli->server_from_argv ? cli->base_url : NULL, NULL, error);

	if (NULL == server)
		return -1;

	venture_mcp_server_set_stage_writes(server, !cli->apply_writes);
	venture_mcp_server_set_apply_low_risk(server, cli->apply_low_risk);

	{
		g_autofree gchar *cache = NULL;

		/* $XDG_CACHE_HOME/venture: losing it costs one download. */
		cache = g_build_filename(g_get_user_cache_dir(), "venture", NULL);
		venture_mcp_server_set_schema_cache_dir(server, cache);
	}

	if (!venture_mcp_server_load_catalog(server, error))
		return -1;

	if (!cli->quiet)
	{
		g_auto(GStrv) types = NULL;

		types = venture_mcp_catalog_list_types(
			venture_mcp_server_get_catalog(server));

		/* stderr, not stdout: stdout carries the protocol. */
		g_printerr("venturectl mcp: %u record types, writes %s\n",
		           g_strv_length(types),
		           cli->apply_writes ? "applied"
		           : cli->apply_low_risk ? "applied when low risk, else staged"
		           : "staged");
	}

	if (!venture_mcp_server_run(server, error))
		return -1;

	return 0;
}

#include "reconciliation/venture-reconciliation-cli.inc"
#include "billing/venture-billing-cli.inc"
#include "sequences/venture-sequence-cli.inc"
#include "recurring/venture-recurring-cli.inc"
#include "dunning/venture-dunning-cli.inc"
#include "backup/venture-backup-cli.inc"
#include "tax/venture-sales-tax-cli.inc"
#include "report/venture-customer-health-cli.inc"
#include "money-calendar/venture-money-calendar-cli.inc"
#include "crm-import/venture-crm-import-cli.inc"
#include "books-import/venture-books-import-cli.inc"
#include "dedupe/venture-dedupe-cli.inc"
#include "report/venture-support-rollup-cli.inc"

/* --- Entry point --------------------------------------------------------- */

#include "quotes/venture-quote-cli.inc"
#include "documents/venture-document-cli.inc"
static gint
venture_cli_command_act(VentureCli *cli, gchar **args, GError **error)
{
	g_autofree gchar *type = NULL;
	g_autofree gchar *id = NULL;
	g_autofree gchar *action_name = NULL;
	g_autofree gchar *path = NULL;
	g_autoptr(JsonNode) schema = NULL;
	g_autoptr(JsonNode) body = json_node_new(JSON_NODE_OBJECT);
	g_autoptr(JsonNode) response = NULL;
	JsonObject *values = json_object_new();
	JsonObject *action = NULL;
	JsonObject *properties;
	JsonArray *actions;
	guint i;
	json_node_take_object(body, values);
	if (g_strv_length(args) < 4)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT, "Usage: venturectl act TYPE ID ACTION [key=value ...]");
		return -1;
	}
	type = g_uri_escape_string(args[1], NULL, FALSE);
	id = g_uri_escape_string(args[2], NULL, FALSE);
	action_name = g_uri_escape_string(args[3], NULL, FALSE);
	path = g_strdup_printf("/api/v1/schema/%s", type);
	schema = venture_cli_request(cli, "GET", path, NULL, error);
	if (!schema) return -1;
	actions = json_object_has_member(json_node_get_object(schema), "actions") ?
		json_object_get_array_member(json_node_get_object(schema), "actions") : NULL;
	for (i = 0; actions && i < json_array_get_length(actions); i++)
	{
		JsonObject *candidate = json_array_get_object_element(actions, i);
		if (0 == g_strcmp0(args[3], venture_json_object_get_string(candidate, "name", NULL))) { action = candidate; break; }
	}
	if (!action)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND, "The schema does not offer that action");
		return -1;
	}
	if (cli->stage && !json_object_get_boolean_member(action, "stageable"))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_UNSUPPORTED, "This action cannot be staged");
		return -1;
	}
	properties = json_object_get_object_member(json_object_get_object_member(action, "input_schema"), "properties");
	for (i = 4; args[i]; i++)
	{
		g_auto(GStrv) pair = g_strsplit(args[i], "=", 2);
		JsonObject *property;
		const gchar *kind;
		if (!pair[1] || !json_object_has_member(properties, pair[0]))
		{
			g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT, "Unknown action parameter: %s", pair[0]);
			return -1;
		}
		property = json_object_get_object_member(properties, pair[0]);
		kind = venture_json_object_get_string(property, "type", "string");
		if (0 == g_strcmp0(kind, "string")) json_object_set_string_member(values, pair[0], pair[1]);
		else
		{
			JsonNode *value = venture_json_parse(pair[1], error);
			if (!value) return -1;
			json_object_set_member(values, pair[0], value);
		}
	}
	g_clear_pointer(&path, g_free);
	path = g_strdup_printf("/api/v1/%s/%s/actions/%s%s", type, id, action_name, cli->stage ? "?stage=1" : "");
	response = venture_cli_request(cli, "POST", path, body, error);
	if (!response) return -1;
	if (!venture_cli_report_staged(cli, response)) venture_cli_print_records(cli, response);
	return 0;
}

/* After act and the market helpers: the arbitrage verbs hand their
 * actions to act, and both draw their answers with the market tables. */
#include "arbitrage/venture-arbitrage-cli.inc"
#include "plugin/venture-plugin-cli.inc"
#include "autojournal/venture-autojournal-cli.inc"
#include "docs/venture-docs-cli.inc"
#include "report/venture-report-pack-cli.inc"
#include "orgaccess/venture-mfa-cli.inc"

/*
 * --apply-writes=low-risk, spelled the way people write it, is turned
 * into the hidden --apply-writes-low-risk before GOption sees it.
 *
 * Not an optional-argument callback: GOption gives an optional argument
 * the *next word* when it does not start with a dash, so
 * `venturectl --apply-writes mcp` would read `mcp` as the level and
 * refuse it -- breaking every command line written before the level
 * existed.
 */
static gboolean
spell_apply_writes_low_risk(
	gint	  argc,
	gchar	**argv,
	GError	**error
){
	gint i;

	for (i = 1; i < argc; i++)
	{
		if (0 == g_strcmp0(argv[i], "--"))
			return TRUE;

		if (0 == g_strcmp0(argv[i], "--apply-writes=low-risk"))
			argv[i] = (gchar *)"--apply-writes-low-risk";
		else if (g_str_has_prefix(argv[i], "--apply-writes="))
		{
			/*
			 * Refused: GOption would ignore a value on a plain flag
			 * and read `--apply-writes=lowrisk` as --apply-writes --
			 * a typo of the careful setting applying every write.
			 */
			g_set_error(error, G_OPTION_ERROR, G_OPTION_ERROR_BAD_VALUE,
			            "--apply-writes takes no value, or =low-risk; "
			            "not \"%s\"", argv[i] + strlen("--apply-writes="));
			return FALSE;
		}
	}

	return TRUE;
}

int
main(
	int	  argc,
	char	**argv
){
	g_autoptr(GOptionContext) options = NULL;
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) args = NULL;
	VentureCli cli = { NULL, NULL, NULL, NULL, VENTURE_OUTPUT_FORMAT_TABLE, FALSE, FALSE,
	                   FALSE, FALSE, FALSE, FALSE, FALSE };
	g_autofree gchar *server = NULL;
	g_autofree gchar *token = NULL;
	g_autofree gchar *session_file = NULL, *session_cookie = NULL;
	g_autofree gchar *format = NULL;
	g_autofree gchar *mail_html = NULL;
	g_autofree gchar *limit = NULL;
	g_autofree gchar *kb = NULL;
	g_autofree gchar *run_state = NULL;
	gboolean kb_force = FALSE;
	gboolean inbox_all = FALSE;
	gboolean triage_apply = FALSE;
	gboolean bulk_delete = FALSE;
	const VentureCliShape *shape;
	guint i;
	g_autofree gchar *sequence_as_of = NULL;
	g_autofree gchar *span_from = NULL;
	g_autofree gchar *span_to = NULL;
	g_autofree gchar *calendar_kind = NULL;
	g_autofree gchar *support_sort = NULL;
	gboolean show_version = FALSE;
	gboolean show_license = FALSE;
	gboolean quiet = FALSE;
	gboolean apply_writes = FALSE;
	gboolean apply_low_risk = FALSE;
	gboolean stage = FALSE;
	gboolean comment_internal = FALSE;
	g_autofree gchar *reconciliation_matcher = NULL;
	gint reconciliation_threshold = G_MININT;	/* not given */
	gboolean dry_run = FALSE;
	gboolean release_replace = FALSE;
	gboolean release_prerelease = FALSE;
	gboolean feeds_wait = FALSE;
	g_autofree gchar *arbitrage_stake = NULL;
	g_autofree gchar *export_output = NULL;
	gint result;

	const GOptionEntry entries[] = {
		{ "server", 's', 0, G_OPTION_ARG_STRING, &server,
		  "Server base URL (default http://127.0.0.1:8747)", "URL" },
		{ "session-file", 0, 0, G_OPTION_ARG_STRING, &session_file,
		  "Private origin-bound interactive session JSON file (not for mcp)", "FILE" },
		{ "token", 't', 0, G_OPTION_ARG_STRING, &token,
		  "API token; also read from VENTURE_TOKEN", "TOKEN" },
		{ "format", 'f', 0, G_OPTION_ARG_STRING, &format,
		  "Output as table, json, yaml or csv (kb export: zip or tar.gz)", "FORMAT" },
		{ "quiet", 'q', 0, G_OPTION_ARG_NONE, &quiet,
		  "Print only the data", NULL },
		{ "apply-writes", 0, 0, G_OPTION_ARG_NONE, &apply_writes,
		  "mcp only: let write tools apply instead of staging; "
		  "--apply-writes=low-risk applies only what the server classes "
		  "as low risk", NULL },
		{ "apply-writes-low-risk", 0, G_OPTION_FLAG_HIDDEN, G_OPTION_ARG_NONE,
		  &apply_low_risk, "mcp only: --apply-writes=low-risk", NULL },
		{ "internal", 0, 0, G_OPTION_ARG_NONE, &comment_internal,
		  "comments add ticket: an internal note, not shown to the requester", NULL },
		{ "stage", 0, 0, G_OPTION_ARG_NONE, &stage,
		  "create/update/delete/act/dunning sweep/dedupe/journal post/sequence enroll/"
		  "lead convert/billing/arbitrage record|close|reopen|abandon|execute/"
		  "accounts post|record-flips/comments add ticket: propose the "
		  "change for approval instead of making it", NULL },
		{ "version", 'V', 0, G_OPTION_ARG_NONE, &show_version,
		  "Print the version and exit", NULL },
		{ "license", 0, 0, G_OPTION_ARG_NONE, &show_license,
		  "Print licensing information and exit", NULL },
		{ "matcher", 0, 0, G_OPTION_ARG_STRING, &reconciliation_matcher, "reconcile: matcher name", "NAME" },
		{ "threshold", 0, 0, G_OPTION_ARG_INT, &reconciliation_threshold, "reconcile: staging threshold", "N" },
		{ "html", 0, 0, G_OPTION_ARG_FILENAME, &mail_html, "mail send: HTML body file", "FILE" },
		{ "limit", 0, 0, G_OPTION_ARG_STRING, &limit,
		  "mail deliver: maximum attempts; kb search: most answers", "N" },
		{ "kb", 0, 0, G_OPTION_ARG_STRING, &kb,
		  "kb search: one base only, by slug; kb article: the base to file it in, by id", "KB" },
		{ "force", 0, 0, G_OPTION_ARG_NONE, &kb_force,
		  "kb reindex: re-embed every article, changed or not", NULL },
		{ "all", 0, 0, G_OPTION_ARG_NONE, &inbox_all,
		  "inbox: what has been read as well", NULL },
		{ "state", 0, 0, G_OPTION_ARG_STRING, &run_state,
		  "runs: only the coding runs in this state", "STATE" },
		{ "apply", 0, 0, G_OPTION_ARG_NONE, &triage_apply,
		  "ticket ID triage: keep what the assistant proposes", NULL },
		{ "delete", 0, 0, G_OPTION_ARG_NONE, &bulk_delete,
		  "bulk TYPE IDS: remove the records instead of changing them", NULL },
		{ "as-of", 0, 0, G_OPTION_ARG_STRING, &sequence_as_of,
		  "sequence run or billing: effective cutoff", "TIMESTAMP" },
		{ G_OPTION_REMAINING, 0, 0, G_OPTION_ARG_STRING_ARRAY, &args,
		  NULL, NULL },
		{ "replace", 0, 0, G_OPTION_ARG_NONE, &release_replace,
		  "release changelog: replace a changelog that is already there", NULL },
		{ "prerelease", 0, 0, G_OPTION_ARG_NONE, &release_prerelease,
		  "release publish: publish as a pre-release", NULL },
		{ "wait", 0, 0, G_OPTION_ARG_NONE, &feeds_wait,
		  "feeds sync, feeds push: wait for the run and print it; feeds upkeep: for its result", NULL },
		{ "dry-run", 0, 0, G_OPTION_ARG_NONE, &dry_run,
		  "post backfill, billing, recurring, batch, assets run-period or market alerts evaluate: validate without retaining writes", NULL },
		{ "stake", 0, 0, G_OPTION_ARG_STRING, &arbitrage_stake,
		  "arbitrage calc: the total or back stake, e.g. \"100.00 USD\"", "AMOUNT" },
		{ "output", 'o', 0, G_OPTION_ARG_FILENAME, &export_output,
		  "arbitrage export: write the file here instead of stdout", "FILE" },
		/* One --from/--to pair serves every span-taking verb. Registering
		 * it twice made GOption keep the first and leave the second
		 * variable NULL, so support rollup refused a span the user had
		 * given. */
		{ "from", 0, 0, G_OPTION_ARG_STRING, &span_from,
		  "money calendar, support rollup: first day", "DATE" },
		{ "to", 0, 0, G_OPTION_ARG_STRING, &span_to,
		  "money calendar, support rollup: last day (inclusive)", "DATE" },
		{ "kind", 0, 0, G_OPTION_ARG_STRING, &calendar_kind, "money calendar: one kind only", "KIND" },
		{ "sort", 0, 0, G_OPTION_ARG_STRING, &support_sort,
		  "support rollup: column to order by, - for descending", "COLUMN" },
		{ NULL }
	};

	/* GOption converts argv from the locale charset (LC_CTYPE), which is
	 * ASCII until this is set. Only LC_CTYPE: LC_NUMERIC must stay "C" so
	 * printf("%.2f") and strtod() keep a decimal point in every locale. */
	setlocale(LC_CTYPE, "");

	options = g_option_context_new("<command> [arguments] - talk to a VENTURE server");
	g_option_context_add_main_entries(options, entries, NULL);
	g_option_context_set_description(options,
		"Commands:\n"
		"  reconcile suggest TYPE ID   ranked matches; --matcher NAME, --threshold N\n"
		"  types [TYPE]                 list record types, or describe one\n"
		"  describe TYPE                same as `types TYPE`: fields, references,\n"
		"                               enum choices and what each one means\n"
		"  list TYPE [key=value ...]    list records, filtered\n"
		"  get TYPE ID                  fetch one record\n"
		"  create TYPE field=value ...  create a record\n"
		"  update TYPE ID field=value   change a record\n"
		"  delete TYPE ID               delete a record (recoverable)\n"
		"  restore TYPE ID              bring a deleted record back\n"
		"  forge settings ID            encrypted settings operation (JSON stdin)\n"
		"  forge set-token|set-secret    retired; use encrypted settings\n"
		"  forge verify ID              record which account the token is\n"
		"  query LQL [explain=true] [organization_id=N]\n"
		"                               run an LQL query (docs/lql.org) through\n"
		"                               POST /api/v1/query; -f json|csv|yaml|table\n"
		"  report [NAME] [PERIOD]       run (PERIOD may be left out before options: this_month); options: as_of, organization_id, customer_id, currency, venture_id, group_by, vendor_id, pipeline_id, owner, days, by, weeks, band, sort, bucket;\n"
		"                               aggregate takes type, measure, aggregate, date_field, filter, per, category_depth\n"
		"                               price_history takes product_id, source, bucket;\n"
		"                               listing_performance takes group_by, category_depth;\n"
		"                               recipe_margin takes price_source, currency, category_id, venture_id;\n"
		"                               session_performance takes group_by, category_depth, price_source, currency, venture_id;\n"
		"                               goal_progress takes status, category_id, venture_id;\n"
		"                               goal_materials takes goal_id, price_source, currency, include_on_hand, venture_id;\n"
		"                               epic_progress takes milestone_id, goal_id, venture_id;\n"
		"                               market_deals takes data_source_id, venue, group_key, category_path, min_value, max_pct, top;\n"
		"                               venue_index takes data_source_id, group_key;\n"
		"                               watchlist takes watchlist_id;\n"
		"                               arbitrage_performance takes group_by, strategy, venture_id;\n"
		"                               arbitrage_scan takes strategy, preset_id, data_source_id,\n"
		"                               buy_venues, sell_venues, group_key, category_path, kind,\n"
		"                               instrument, recipe_id, recipe_category_id, units,\n"
		"                               buy_sources, sell_basis,\n"
		"                               total_stake, min_profit, min_roi, min_sale_rate, max_capital,\n"
		"                               max_buy_pct, min_confidence, max_age_hours, share, sort, top;\n"
		"                               craft_arbitrage takes recipe_id, recipe_category_id, units,\n"
		"                               data_source_id,\n"
		"                               buy_venues, sell_venues, group_key, sell_basis, max_age_hours;\n"
		"                               form_summary takes form_id and optional language\n"
		"  kb search QUERY              search the knowledge bases by\n"
		"                               meaning; --kb SLUG, --limit N\n"
		"  kb sync KB_ID                bring a base into line with its\n"
		"                               source directory on the server\n"
		"  kb reindex [KB_ID] [--force] re-embed articles that need it\n"
		"  kb export KB_ID              write an archive to stdout;\n"
		"                               --format zip|tar.gz\n"
		"  kb crossref TYPE ID          link the knowledge that bears\n"
		"                               on one record\n"
		"  kb article TYPE ID --kb N    write a KB article from a record\n"
		"  links TYPE ID                every link touching a record\n"
		"  link TYPE ID TYPE ID         link two records; kind=blocks etc.,\n"
		"                               note=...; unlink with delete\n"
		"                               record_link ID\n"
		"  modules                      list the server's modules and which\n"
		"                               are on; -f json for the detail\n"
		"  federation JSON              identity, remote, pull, edit and sync\n"
		"  sequence enroll ID          enroll with contact_id=ID and options\n"
		"  sequence run                execute due steps; --as-of TIMESTAMP\n"
		"  sequence status ID          enrollment and delivery history\n"
		"  post backfill                post missing journals; --dry-run\n"
		"  bill approve|pay|void ID [field=value ...]  supplier bill actions\n"
		"  bill pay-bulk 1,2,3 [adapter=transfer]     pay selected approved bills\n"
		"  purchase approve|send|receive|match|cancel ID  purchase orders and receiving\n"
		"  sales-order allocate|ship|invoice|cancel ID   sales order fulfillment\n"
		"  supplier invite|revoke     tokenized vendor bill portal\n"
		"  fields define|layout|value  custom fields without writing C\n"
		"  close open|run|sign|complete|reopen|pack   accountant close workspace\n"
		"  tax-filing prepare|review|submit|acknowledge|amend  jurisdiction tax return\n"
		"  contractor-tax prepare|review|approve|export     1099-NEC packs\n"
		"  capture ingest|convert|reject              receipt and supplier-invoice inbox\n"
		"  cutover template SECTION | csv source=S cutoff=D SECTION=@FILE  opening-balance CSVs to a previewed batch\n"
		"  claim submit|approve|pay ID               employee expense claims\n"
		"  payroll import|disburse|reverse           imported pay runs\n"
		"  accounting                               daily books next actions\n"
		"  printers [list|test NAME|status NAME]  configured receipt printers\n"
		"  print TYPE ID [PRINTER]       print a payment or invoice receipt\n"
		"  factory                      the software factory at a glance\n"
		"  factory actions              what in it needs somebody, most pressing first\n"
		"  factory briefing             the same and where things stand, as prose (AI)\n"
		"  release readiness ID         can it go out: checks that pass, warn or fail\n"
		"  release deploy ID ENV [NOTES] record the release going live in environment ENV\n"
		"  release notes ID [AUDIENCE]  release notes for the people who use it (AI)\n"
		"  environment ID rollback [REASON]  go back to the release that ran before\n"
		"  milestone ID forecast        when it lands at the pace it is going\n"
		"  build ID triage              what a failed build's log is complaining about (AI)\n"
		"  build ID ticket              open the bug for a failed build\n"
		"  incident ID postmortem       draft a blameless postmortem from the records (AI)\n"
		"  lead convert ID              qualify first; deal=yes|no, company_id=ID\n"
		"  lead reassign ID             owner=NAME or run assignment rules\n"
		"  leads reroute|rescore ID     run routing rules / the scoring formula again\n"
		"  release changelog ID         draft a release's changelog from\n"
		"                               its tickets; --replace overwrites\n"
		"  invoice checkout ID          create a hosted Stripe payment URL\n"
		"  asset place|dispose|write-off ID  manage an asset; proceeds=.. for disposal\n"
		"  assets run-period YYYY-MM      post due schedules; --dry-run previews\n"
		"  journal post ID              post a draft, or propose for approval\n"
		"  mail list|send|test|deliver|retry  transactional mail\n"
		"  mail sync|contact|dismiss          inbound mail sync and unmatched senders\n"
		"  calendar sync [organization_id=N]  two-way CalDAV sweep\n"
		"  calendar show [view=month|week|agenda] [date=D] [from=D to=D] [kind=K,..]\n"
		"                [venture_id=N] [assignee=me] [done=1]  the unified calendar\n"
		"  calendar org [same options]  the calendar as an org-agenda file\n"
		"  calendar remind              send event reminders that are due\n"
		"  roadmap [goal_id=N] [venture_id=N] [from=D to=D] [done=1]  goals, milestones, epics\n"
		"  quote send|accept|decline|revise|remind|start-subscription ID [by=NAME] [reason=TEXT]\n"
		"  compose invoice|quote JSON   lines, tax and optional send\n"
		"  bank ACTION ID [JSON|@FILE] banking action; import map inbox bulk transfer\n"
		"                               preview enable reverse; bank match AUTO ID\n"
		"  bankfeed sync ID [JSON]      sync a linked bank feed connection\n"
		"  feeds sync ID [--wait]       queue a market data source's sync;\n"
		"                               --wait prints the run it records\n"
		"  feeds push ID FILE|- [--wait] send JSON lines to a push source;\n"
		"                               - reads standard input\n"
		"  feeds runs ID                a data source's runs, newest first\n"
		"  feeds due                    every unit and when it is checked next\n"
		"  feeds upkeep ID [rebuild=1] [--wait]\n"
		"                               run a source's store upkeep now (retention,\n"
		"                               vacuum, statistics, log); rebuild=1 rewrites\n"
		"                               the file and pauses every feed while it does\n"
		"  feeds upkeep-status ID       the store's sizes and its last upkeep\n"
		"  market quote ID [basis=B] [venue=KEY|GROUP] [at=DATE] [currency=C]\n"
		"                               the price oracle for an instrument (or\n"
		"                               product=ID); fallback=true reads observations\n"
		"  market promote SOURCE_ID instrument|venue|account KEY\n"
		"                               make a record of what a source's store saw\n"
		"  market browse|deals|venues [name=value ...]\n"
		"                               the Trading pages' answers: every row now,\n"
		"                               deals under their group's price, venue index\n"
		"  market instrument SOURCE_ID KEY [venue=KEY] [units=N]\n"
		"                               one instrument everywhere; units= prices a bulk buy\n"
		"  market watchlist [ID]        the lists, or one priced against its targets\n"
		"  market alerts [evaluate RULE_ID [--dry-run]]\n"
		"                               rules and recent hits; test a rule now\n"
		"  market help                  every market verb, its options and examples\n"
		"  accounts [list|attention]    the operator's characters and banks: money,\n"
		"                               listings, mail, where to log in next\n"
		"  accounts show SOURCE_ID KEY  one account: listings, mail, holdings, ledger\n"
		"  accounts inventory [name=value ...]\n"
		"                               everything held, valued; dead=true for dead stock\n"
		"  accounts pnl [period=P] [group_by=G]\n"
		"                               the source's own ledger summed, and the flips\n"
		"  accounts post SOURCE_ID [from= until= account= dry_run=true]\n"
		"                               the source's ledger into the books, a day at a time\n"
		"  accounts record-flips SOURCE_ID [min_profit= limit= dry_run=true]\n"
		"                               its matched sales as closed arbitrage trades\n"
		"  accounts help                every accounts verb, its options and examples\n"
		"  arbitrage scan [STRATEGY] [option=value ...]\n"
		"                               opportunities now: spread, deal, transform,\n"
		"                               cover, back_lay or a plugin's\n"
		"  arbitrage record ROW|KEY [STRATEGY] [option=value ...]\n"
		"                               record a scan row as a planned trade; --stage\n"
		"  arbitrage record name=N legs=JSON|@FILE  a trade from explicit legs; --stage\n"
		"  arbitrage calc surebet|back-lay|flip ...  the calculators; --stake AMOUNT\n"
		"  arbitrage export FORMAT [option=value ...] [-o FILE]\n"
		"  arbitrage crafting [option=value ...]  every recipe at the picked realms\n"
		"  arbitrage plan [reprice=1]   the flip planner; plan export csv|tsm [-o FILE],\n"
		"                               plan remove TRADE_ID\n"
		"  arbitrage close|reopen|abandon TRADE_ID, arbitrage execute LEG_ID; --stage\n"
		"  arbitrage registries         strategies, fee models, export formats\n"
		"  arbitrage help               every arbitrage verb, its options and examples\n"
		"                               feeds and market verbs, and arbitrage scan,\n"
		"                               record and export, take organization_id=N\n"
		"                               (default: the active one)\n"
		"  plugins [list]               loaded plugins, their runtime and what they provide\n"
		"  commerce import [JSON]       import orders; JSON organization_id selects the account\n"
		"  deal move ID STAGE [NOTE]     move a deal through its pipeline\n"
		"  deal quote ID                create or revise a quote from the deal's lines\n"
		"  release publish ID           cut it on the forge; --prerelease\n"
		"  dashboards                   list the dashboards\n"
		"  dashboard SLUG               a dashboard, every widget evaluated\n"
		"  dashboard export SLUG        its definition, as JSON\n"
		"  dashboard import FILE        a definition from a file, or -\n"
		"  dashboard create TEMPLATE    factory, reporting, work, operations, overview\n"
		"                               (both take organization_id=N to file it there)\n"
		"  dashboard templates|kinds    what create and widgets accept\n"
		"  comments list TYPE ID        a record's discussion, threaded\n"
		"  comments add TYPE ID BODY    say something on any record; -\n"
		"                               reads the body from stdin\n"
		"                               (on a ticket: --internal for a note)\n"
		"  comments reply|edit ID BODY  answer a comment, change yours\n"
		"  comments get|delete ID       one comment; delete yours\n"
		"  inbox [--all]                what you have been told; unread\n"
		"                               by default\n"
		"  inbox read ID|all            mark it read\n"
		"  settings list|get|set|reset  workflow settings: settings set KEY VALUE\n"
		"  watch TYPE ID                be told when a record changes;\n"
		"                               unwatch to stop\n"
		"  activity complete ID outcome=...  complete planned work and record history\n"
		"  activity list mine|overdue|today   the daily worklist\n"
		"  activity TYPE ID             a record's timeline: changes,\n"
		"                               comments, worklogs\n"
		"  ticket ID sla                its service-level clocks\n"
		"  ticket ID macro NAME         apply a macro to it\n"
		"  ticket ID worklog H [NOTE]   log hours against it\n"
		"  ticket ID triage [--apply]   have the assistant propose a\n"
		"                               priority, a type and tags\n"
		"  ticket ID summary            what the thread amounts to\n"
		"  ticket ID draft [AIM]        draft the next reply; never sent\n"
		"  sprints | sprint ID          the sprints and their burn\n"
		"  bulk TYPE IDS field=value    change many records at once;\n"
		"                               --delete removes them\n"
		"  incident ID ticket           open the bug for an incident\n"
		"  runs [--state S]             mission control: every coding\n"
		"                               run, with cost\n"
		"  budgets                      the agent budgets and their spend\n"
		"  webhooks                     outbound webhooks and their health\n"
		"  webhook test ID              send a ping and wait for the answer\n"
		"  webhook secret ID            generate a new signing secret\n"
		"  webhook token ID             seal a gotify/ntfy token read from stdin\n"
		"  token mint [name=N] [user=U|user_id=N] [expires_in_days=N]\n"
		"                               mint an API token; an admin may\n"
		"                               name another user to mint theirs\n"
		"  act TYPE ID ACTION [key=value ...]  perform a discovered action; --stage\n"
		"  health                       check the server is up\n"
		"  billing start|change|cancel   manage customer subscription terms\n"
		"  billing renew|dunning        sweep; --as-of DATE, --dry-run\n"
		"  billing usage SUB quantity=N [key=K] [at=DATE]  report metered use\n"
		"  recurring run [organization_id=N]  generate due documents; --as-of DATE, --dry-run\n"
		"  collections run [organization_id=N]  queue overdue reminders; --as-of DATE\n"
		"  batch invoice|expense format=csv|json payload=... [post=false] [organization_id=N] [--dry-run]\n"
		"  dunning sweep [as_of=DATE] [organization_id=N] [limit=N] [scan=N] [cursor=TEXT] [dry_run=true]\n"
		"                               send due overdue reminders once; scan pages a large book; dry_run previews\n"
		"  backup run SCHEDULE_ID       write a scheduled backup now\n"
		"  backup verify RUN_ID         restore a backup into an empty database and tie it out\n"
		"  backup restore-drill [run_id=N] [organization_id=N] [name=...]  the same, kept as a named drill\n"
		"  sales-tax export period=PERIOD [jurisdiction=CODE]  sales tax return CSV per jurisdiction\n"
		"  customers health-sweep [as_of=DATE] [organization_id=N] [limit=N]  one check-in per at-risk customer\n"
		"  money calendar --from DATE --to DATE [--kind K] [--as-of DATE]  the agenda of dated money events\n"
		"  dedupe scan [kind=company|contact] [organization_id=N]  propose duplicate pairs\n"
		"  dedupe merge ID survivor=N   fold the other record of a candidate into the survivor; --stage\n"
		"  dedupe dismiss ID            close a candidate as not a duplicate\n"
		"  user mfa reset USER      break glass: turn off a user's second factor (owner only, audited)\n"
		"  mcp [--apply-writes[=low-risk]] serve the API to an AI agent over\n"
		"                               stdio as an MCP server\n"
		"  support rollup --from DATE --to DATE [--sort [-]COLUMN] [min_tickets=N] [company=ID] [product=NAME] [group_by=product]\n"
		"                               support cost and ticket volume per customer\n"
		"  docs build [source=DIR] [output=DIR] [renderer=auto|emacs|builtin]\n"
		"                               render docs/*.org to a static site;\n"
		"                               needs no server\n"
		"  report packs deliver ID     re-send a pack's last retained output by email\n"
		"\n"
		"Examples:\n"
		"  venturectl types sale\n"
		"  venturectl list sale period=this_month limit=10\n"
		"  venturectl list expense deductibility__eq=review\n"
		"  venturectl create expense description='Cover art' amount=250.00 \\\n"
		"                     venture_id=3 occurred_at=2026-03-14\n"
		"  venturectl update venture 3 status=paused\n"
		"  venturectl report pnl this_quarter\n"
		"  venturectl query 'fetch ticket | summarize n = count(), by: {status}'\n"
		"  venturectl -f csv query 'fetch invoice | filter status == \"sent\" | fields number, due_at' > sent.csv\n"
		"  venturectl query 'fetch ticket | filter assignee == me() | limit 5' explain=true\n"
		"  venturectl report aggregate 2026 type=sale measure=gross group_by=product_id.category_id date_field=occurred_at bucket=month\n"		"  venturectl report listing_performance this_quarter group_by=category category_depth=0\n"
		"  venturectl report price_history last_30_days product_id=12 source=\"market value\" bucket=week\n"
		"  venturectl report recipe_margin all price_source=\"market value\" category_id=4\n"
		"  venturectl report recipe_margin all currency=TICKET\n"
		"  venturectl act recipe 3 craft times=5 location_id=2\n"
		"  venturectl report session_performance last_30_days group_by=activity price_source=\"market value\"\n"
		"  venturectl act session 8 post\n"
		"  venturectl report goal_progress all status=active category_id=4\n"
		"  venturectl report goal_materials all goal_id=2 price_source=\"market value\"\n"
		"  venturectl report epic_progress all milestone_id=3\n"
		"  venturectl report market_deals group_key=eu min_value=\"10.00 GOLD\" max_pct=80 top=20\n"
		"  venturectl report venue_index data_source_id=1\n"
		"  venturectl report arbitrage_performance this_month group_by=venue_pair strategy=spread\n"
		"  venturectl report arbitrage_scan strategy=spread group_key=eu min_profit=\"10.00 GOLD\" min_roi=15 top=20\n"
		"  venturectl report craft_arbitrage recipe_id=4 units=10\n"
		"  venturectl report watchlist watchlist_id=3\n"
		"  venturectl feeds sync 1 --wait\n"
		"  tsmctl export --format venture | venturectl feeds push 4 - --wait\n"
		"  venturectl market deals group=eu min_value=\"10.00 GOLD\" max_pct=80 top=20\n"
		"  venturectl market instrument 1 2589 units=200\n"
		"  venturectl market alerts evaluate 7 --dry-run\n"
		"  venturectl arbitrage scan spread group_key=eu min_profit=\"10.00 GOLD\" top=20\n"
		"  venturectl arbitrage record 1 spread group_key=eu min_profit=\"10.00 GOLD\" top=20\n"
		"  venturectl arbitrage calc surebet 2.10 2.05 --stake \"100.00 USD\"\n"
		"  venturectl arbitrage export csv spread -o opportunities.csv\n"
		"  venturectl --stage arbitrage close 4\n"
		"  venturectl plugins list\n"
		"  venturectl report form_summary all form_id=3\n"
		"  venturectl -f csv report receivables > aging.csv\n"
		"  venturectl forge settings 1 < protected-settings.json\n"
		"  venturectl -f json list sale | jq '.records[].gross.formatted'\n"
		"  venturectl token mint name=books-agent user=books-bot expires_in_days=365\n"
		"  VENTURE_TOKEN=... venturectl mcp        # stdio MCP server\n"
		"\n"
		"Filters use field__operator=value. Operators: eq ne lt lte gt gte\n"
		"like ilike in not_in is_null not_null between.\n"
		"\n"
		"Periods: today, yesterday, this_week, last_week, this_month,\n"
		"last_month, this_quarter, last_quarter, this_year, last_year,\n"
		"ytd, qtd, mtd, fy, fy_2026, last_30_days, 2026, 2026-03, 2026-Q2,\n"
		"2026-03-14, 2026-01-01..2026-03-31, all.\n"
		"\n"
		"Output defaults to a table on a terminal and JSON when piped.\n"
		"\n"
		"Exit codes: 2 usage, 3 not found, 4 conflict, 5 auth, 6 unsupported,\n"
		"7 network, 8 validation, 1 anything else.\n");

	if (!spell_apply_writes_low_risk(argc, argv, &error) ||
	    !g_option_context_parse(options, &argc, &argv, &error))
	{
		g_printerr("%s\n", error->message);
		return venture_error_to_exit_code(VENTURE_ERROR_INVALID_ARGUMENT);
	}

	if (show_version)
	{
		g_print("venturectl %s\n", venture_get_version_string());
		return 0;
	}

	if (show_license)
	{
		g_print("VENTURE %s\n"
		        "Copyright (C) 2026 Zach Podbielniak\n\n"
		        "Licensed under the GNU Affero General Public License, "
		        "version 3 or later.\n"
		        "This is free software: you are free to change and "
		        "redistribute it.\n"
		        "There is NO WARRANTY, to the extent permitted by law.\n",
		        venture_get_version_string());
		return 0;
	}

	if ((NULL == args) || (NULL == args[0]))
	{
		g_autofree gchar *help = NULL;

		help = g_option_context_get_help(options, TRUE, NULL);
		g_print("%s", help);

		return venture_error_to_exit_code(VENTURE_ERROR_INVALID_ARGUMENT);
	}

	shape = venture_cli_shape_of(args);

	/*
	 * What the command does not read is refused here, before anything is
	 * sent: its arguments, and the flags that belong to one command. The
	 * flags older than the table with rules of their own -- --stage,
	 * --wait, --dry-run, --as-of -- are held to them below.
	 */
	if (NULL != shape)
	{
		const struct { const gchar *flag; gboolean given; } owned[] = {
			{ "kb", NULL != kb }, { "limit", NULL != limit }, { "force", kb_force },
			{ "all", inbox_all }, { "state", NULL != run_state },
			{ "apply", triage_apply }, { "delete", bulk_delete },
			{ "html", NULL != mail_html }, { "matcher", NULL != reconciliation_matcher },
			{ "threshold", G_MININT != reconciliation_threshold },
			{ "from", NULL != span_from }, { "to", NULL != span_to },
			{ "kind", NULL != calendar_kind }, { "sort", NULL != support_sort }
		};

		for (i = 0; i < G_N_ELEMENTS(owned); i++)
		{
			if (owned[i].given && !venture_cli_check_flag(shape, owned[i].flag, &error))
				break;
		}

		if ((NULL != error) || !venture_cli_check_args(shape, args, &error))
		{
			venture_cli_print_error(error);
			return venture_error_to_exit_code(VENTURE_ERROR_INVALID_ARGUMENT);
		}
	}

	if (G_MININT == reconciliation_threshold)
		reconciliation_threshold = 80;

	/* mail takes its own two as parameters; the rest read them here. */
	if (0 == g_strcmp0(args[0], "kb"))
	{
		if (NULL != kb)
			venture_cli_append_flag(&args, "kb", kb);

		if (NULL != limit)
			venture_cli_append_flag(&args, "limit", limit);

		if (kb_force)
			venture_cli_append_flag(&args, "force", NULL);

		/* Here --format names the archive, not how to print rows. */
		if ((NULL != format) && venture_cli_shape_has_flag(shape, "format", NULL))
		{
			venture_cli_append_flag(&args, "format", format);
			g_clear_pointer(&format, g_free);
		}
	}

	if (inbox_all)
		venture_cli_append_flag(&args, "all", NULL);

	if (NULL != run_state)
		venture_cli_append_flag(&args, "state", run_state);

	if (triage_apply)
		venture_cli_append_flag(&args, "apply", NULL);

	if (bulk_delete)
		venture_cli_append_flag(&args, "delete", NULL);

	if (feeds_wait && (0 != g_strcmp0(args[0], "feeds")))
	{
		g_printerr("venturectl: --wait belongs to feeds sync, feeds push and feeds upkeep\n");
		return venture_error_to_exit_code(VENTURE_ERROR_INVALID_ARGUMENT);
	}

	/* Refused rather than ignored, like --wait: each belongs to one verb. */
	if (((NULL != arbitrage_stake) || (NULL != export_output)) && (0 != g_strcmp0(args[0], "arbitrage")))
	{
		g_printerr("venturectl: --stake belongs to arbitrage calc and -o to arbitrage export or plan export\n");
		return venture_error_to_exit_code(VENTURE_ERROR_INVALID_ARGUMENT);
	}

	if ((release_replace || release_prerelease) &&
	    (0 != g_strcmp0(args[0], "release")))
	{
		g_printerr("venturectl: --replace and --prerelease belong to the release command\n");
		return 2;
	}

	if (dry_run && g_strcmp0(args[0], "billing") != 0 && g_strcmp0(args[0], "recurring") != 0 && g_strcmp0(args[0], "batch") != 0 && g_strcmp0(args[0], "market") != 0 && !(g_strcmp0(args[0], "assets") == 0 && g_strv_length(args) > 1 && g_str_has_prefix(args[1], "run-")) && (g_strcmp0(args[0], "post") != 0 || g_strcmp0(args[1], "backfill") != 0))
	{
		g_printerr("venturectl: --dry-run requires post backfill, billing, recurring, batch, assets run-period or market alerts evaluate\n");
		return venture_error_to_exit_code(VENTURE_ERROR_INVALID_ARGUMENT);
	}

	cli.base_url = (NULL != server)
		? g_strdup(server)
		: g_strdup((NULL != g_getenv("VENTURE_SERVER"))
			? g_getenv("VENTURE_SERVER") : "http://127.0.0.1:8747");

	/* Trailing slashes would produce double-slashed paths. */
	if (g_str_has_suffix(cli.base_url, "/"))
		cli.base_url[strlen(cli.base_url) - 1] = '\0';

	/* A token on the command line is visible in the process list, so the
	 * environment is the documented way and takes no flag. */
	cli.token = (NULL != token) ? g_strdup(token)
	                            : g_strdup(g_getenv("VENTURE_TOKEN"));
	cli.server_from_argv = (NULL != server);
	cli.token_from_argv = (NULL != token);
	if (session_file) {
		if (cli.token || g_strcmp0(args[0], "mcp") == 0) {
			g_printerr("venturectl: --session-file cannot be combined with a token or mcp\n");
			g_free(cli.base_url); g_free(cli.token);
			return venture_error_to_exit_code(VENTURE_ERROR_INVALID_ARGUMENT);
		}
		session_cookie = venture_cli_read_session(session_file, cli.base_url, &error);
		if (!session_cookie) {
			g_printerr("venturectl: %s\n", error->message);
			g_free(cli.base_url);
			return venture_error_to_exit_code(VENTURE_ERROR_INVALID_ARGUMENT);
		}
		cli.session_cookie = session_cookie;
	}
	/* Both given: the wider wins, as two flags each meaning "at least
	 * this much" would. */
	cli.apply_writes = apply_writes;
	cli.apply_low_risk = apply_low_risk && !apply_writes;
	cli.stage = stage;

	/*
	 * Refused rather than ignored, for the same reason `mcp` refuses
	 * --token: a flag that quietly does nothing on nine of ten commands
	 * teaches that it did something.
	 */
	if ((apply_writes || apply_low_risk) &&
	    (0 != g_strcmp0(args[0], "mcp")))
	{
		g_printerr("venturectl: --apply-writes only means something to "
		           "`venturectl mcp`, which holds its writes by default. "
		           "\"%s\" applies them either way.\n", args[0]);
		g_free(cli.base_url);
		g_free(cli.token);
		return venture_error_to_exit_code(VENTURE_ERROR_INVALID_ARGUMENT);
	}

	/* A note exists only on a ticket: anywhere else the flag would post
	 * for everybody what was meant to be private. */
	if (comment_internal && !venture_cli_comments_ticket_add(args))
	{
		g_printerr("venturectl: --internal belongs to comments add ticket ID BODY; "
		           "no other record or command has internal notes\n");
		g_free(cli.base_url);
		g_free(cli.token);
		return venture_error_to_exit_code(VENTURE_ERROR_INVALID_ARGUMENT);
	}

	/*
	 * Only commands whose routes implement staging accept this flag. They go
	 * through a route that reads `stage`; on anything else the parameter
	 * would be an unknown one, which a write route *ignores* -- so a
	 * quietly accepted --stage would apply the change it was asked to
	 * hold back.
	 */
	if (stage && (0 != g_strcmp0(args[0], "create")) &&
	    (0 != g_strcmp0(args[0], "update")) &&
	    (0 != g_strcmp0(args[0], "delete")) &&
	    (0 != g_strcmp0(args[0], "journal")) &&
	    (0 != g_strcmp0(args[0], "billing")) &&
	    !(0 == g_strcmp0(args[0], "lead") && 0 == g_strcmp0(args[1], "convert")) &&
	    (0 != g_strcmp0(args[0], "act")) &&
	    (0 != g_strcmp0(args[0], "dunning")) &&
	    (0 != g_strcmp0(args[0], "dedupe")) &&
	    !venture_cli_comments_ticket_add(args) &&
	    !((0 == g_strcmp0(args[0], "arbitrage")) && venture_cli_arbitrage_stages(args[1])) &&
	    !((0 == g_strcmp0(args[0], "accounts")) && venture_cli_accounts_stages(args[1])) &&
	    !((0 == g_strcmp0(args[0], "sequence")) && (0 == g_strcmp0(args[1], "enroll"))))
	{
		g_printerr("venturectl: --stage only means something to create, "
		           "update, delete, act, dunning sweep, dedupe, journal post, sequence enroll, lead convert, billing "
		           "arbitrage record|close|reopen|abandon|execute, accounts post|record-flips and comments add ticket. "
		           "\"%s\" would ignore it.\n", args[0]);
		g_free(cli.base_url);
		g_free(cli.token);
		return venture_error_to_exit_code(VENTURE_ERROR_INVALID_ARGUMENT);
	}

	cli.quiet = quiet;
	cli.format = venture_cli_default_format();

	if (NULL != format)
	{
		gint value;

		if (!venture_enum_from_nick(VENTURE_TYPE_OUTPUT_FORMAT, format,
		                            &value))
		{
			g_printerr("venturectl: \"%s\" is not an output format. "
			           "Use table, json, yaml or csv.\n", format);
			return venture_error_to_exit_code(VENTURE_ERROR_INVALID_ARGUMENT);
		}

		cli.format = (VentureOutputFormat)value;
		cli.format_from_argv = TRUE;
	}

	if (sequence_as_of != NULL && g_strcmp0(args[0], "billing") != 0 && g_strcmp0(args[0], "recurring") != 0 && g_strcmp0(args[0], "collections") != 0 && g_strcmp0(args[0], "money") != 0 && (g_strcmp0(args[0], "sequence") != 0 || g_strcmp0(args[1], "run") != 0))
	{
		g_printerr("venturectl: --as-of is only valid for sequence run, billing, recurring, collections or money calendar\n");
		g_free(cli.base_url);
		g_free(cli.token);
		return venture_error_to_exit_code(VENTURE_ERROR_INVALID_ARGUMENT);
	}

	cli.session = soup_session_new();

	if (NULL == shape)
	{
		/* No row in venture_cli_shapes: not a command. */
		result = -1;
		g_set_error(&error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		            "\"%s\" is not a command. Try --help.", args[0]);
	}
	else if (0 == g_strcmp0(args[0], "list"))
		result = venture_cli_command_list(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "get"))
		result = venture_cli_command_get(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "create"))
		result = venture_cli_command_create(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "update"))
		result = venture_cli_command_update(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "delete"))
		result = venture_cli_command_delete(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "forge"))
		result = venture_cli_command_forge(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "restore"))
		result = venture_cli_command_restore(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "report"))
		result = venture_cli_command_report(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "query"))
		result = venture_cli_command_query(&cli, args, &error);
	else if ((0 == g_strcmp0(args[0], "types")) ||
	         (0 == g_strcmp0(args[0], "schema")) ||
	         (0 == g_strcmp0(args[0], "describe")))
		result = venture_cli_command_types(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "kb"))
		result = venture_cli_command_kb(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "health"))
		result = venture_cli_command_health(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "modules"))
		result = venture_cli_command_modules(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "links"))
		result = venture_cli_command_links(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "federation"))
		result = venture_cli_command_federation(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "reconcile"))
		result = venture_cli_command_reconcile(&cli, args, reconciliation_matcher, reconciliation_threshold, &error);
	else if (!g_strcmp0(args[0], "printers") || !g_strcmp0(args[0], "print"))
	{
		result = venture_cli_command_printing(&cli, args, &error);
	}
	else if (0 == g_strcmp0(args[0], "factory"))
		result = venture_cli_command_factory(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "invoice"))
		result = venture_cli_command_invoice(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "asset") || 0 == g_strcmp0(args[0], "assets"))
		result = venture_cli_command_assets(&cli, args, dry_run, &error);
	else if (0 == g_strcmp0(args[0], "journal"))
		result = venture_cli_command_journal(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "mail"))
		result = venture_cli_command_mail(&cli, args, mail_html, limit, &error);
	else if (0 == g_strcmp0(args[0], "calendar"))
		result = venture_cli_command_calendar(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "roadmap"))
		result = venture_cli_command_roadmap(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "quote"))
		result = venture_cli_command_quote(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "compose"))
		result = venture_cli_command_compose(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "lead"))
		result = venture_cli_command_lead(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "supplier"))
		result = venture_cli_command_supplier(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "fields"))
		result = venture_cli_command_fields(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "bill"))
		result = venture_cli_command_bill(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "purchase"))
		result = venture_cli_command_purchase(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "sales-order"))
		result = venture_cli_command_sales_order(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "close"))
		result = venture_cli_command_close(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "tax-filing"))
		result = venture_cli_command_tax_filing(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "contractor-tax"))
		result = venture_cli_command_contractor_tax(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "capture"))
		result = venture_cli_command_capture(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "cutover"))
		result = venture_cli_command_cutover(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "claim"))
		result = venture_cli_command_claim(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "payroll"))
		result = venture_cli_command_payroll(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "accounting"))
		result = venture_cli_command_accounting(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "budget"))
		result = venture_cli_command_budget(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "equity"))
		result = venture_cli_command_equity(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "group"))
		result = venture_cli_command_group(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "bank"))
		result = venture_cli_command_bank(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "bankfeed"))
		result = venture_cli_command_bankfeed(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "feeds"))
		result = venture_cli_command_feeds(&cli, args, feeds_wait, &error);
	else if (0 == g_strcmp0(args[0], "market"))
		result = venture_cli_command_market(&cli, args, dry_run, &error);
	else if (0 == g_strcmp0(args[0], "accounts"))
		result = venture_cli_command_accounts(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "arbitrage"))
		result = venture_cli_command_arbitrage(&cli, args, arbitrage_stake, export_output, &error);
	else if (0 == g_strcmp0(args[0], "plugins"))
		result = venture_cli_command_plugins(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "commerce"))
		result = venture_cli_command_commerce(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "deal"))
		result = venture_cli_command_deal(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "release"))
		result = venture_cli_command_release(&cli, args, release_replace,
		                                     release_prerelease, &error);
	else if (0 == g_strcmp0(args[0], "dashboards"))
		result = venture_cli_command_dashboards(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "dashboard"))
		result = venture_cli_command_dashboard(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "link"))
		result = venture_cli_command_link(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "inbox"))
		result = venture_cli_command_inbox(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "settings"))
		result = venture_cli_command_settings(&cli, args, &error);
	else if ((0 == g_strcmp0(args[0], "comments")) ||
	         (0 == g_strcmp0(args[0], "comment")))
		result = venture_cli_command_comments(&cli, args, comment_internal, &error);
	else if (0 == g_strcmp0(args[0], "runs"))
		result = venture_cli_command_runs(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "budgets"))
		result = venture_cli_command_budgets(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "ticket"))
		result = venture_cli_command_ticket(&cli, args, &error);
	else if ((0 == g_strcmp0(args[0], "sprints")) ||
	         (0 == g_strcmp0(args[0], "sprint")))
		result = venture_cli_command_sprints(&cli, args, &error);
	else if (g_strcmp0(args[0], "activity") == 0 &&
	         (g_strcmp0(args[1], "complete") == 0 || g_strcmp0(args[1], "list") == 0))
		result = venture_cli_command_activity(&cli, args, &error);
	else if ((0 == g_strcmp0(args[0], "watch")) ||
	         (0 == g_strcmp0(args[0], "unwatch")) ||
	         (0 == g_strcmp0(args[0], "activity")))
		result = venture_cli_command_watch(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "bulk"))
		result = venture_cli_command_bulk(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "incident"))
		result = venture_cli_command_incident(&cli, args, &error);
	else if ((0 == g_strcmp0(args[0], "environment")) ||
	         (0 == g_strcmp0(args[0], "milestone")) ||
	         (0 == g_strcmp0(args[0], "build")))
		result = venture_cli_command_factory_record(&cli, args, &error);
	else if ((0 == g_strcmp0(args[0], "webhooks")) ||
	         (0 == g_strcmp0(args[0], "webhook")))
		result = venture_cli_command_webhooks(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "token"))
		result = venture_cli_command_token(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "sequence"))
		result = venture_cli_command_sequence(&cli, args, sequence_as_of, &error);
	else if (0 == g_strcmp0(args[0], "post"))
		result = venture_cli_command_post(&cli, args, dry_run, &error);
	else if (0 == g_strcmp0(args[0], "mcp"))
		result = venture_cli_command_mcp(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "billing"))
		result = venture_cli_command_billing(&cli, args, sequence_as_of, dry_run, &error);
	else if (0 == g_strcmp0(args[0], "recurring") || 0 == g_strcmp0(args[0], "collections") || 0 == g_strcmp0(args[0], "batch"))
		result = venture_cli_command_recurring(&cli, args, sequence_as_of, dry_run, &error);
	else if (0 == g_strcmp0(args[0], "act"))
		result = venture_cli_command_act(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "dunning"))
		result = venture_cli_command_dunning(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "backup"))
		result = venture_cli_command_backup(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "leads"))
		result = venture_cli_command_lead(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "sales-tax"))
		result = venture_cli_command_sales_tax(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "customers"))
		result = venture_cli_command_customers(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "money"))
		result = venture_cli_command_money(&cli, args, span_from, span_to, calendar_kind, sequence_as_of, &error);
	else if (0 == g_strcmp0(args[0], "crm"))
		result = venture_cli_command_crm(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "books"))
		result = venture_cli_command_books(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "dedupe"))
		result = venture_cli_command_dedupe(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "support"))
		result = venture_cli_command_support(&cli, args, span_from,
		                                     span_to, support_sort, &error);
	else if (0 == g_strcmp0(args[0], "docs"))
		result = venture_cli_command_docs(&cli, args, &error);
	else if (0 == g_strcmp0(args[0], "user"))
		result = venture_cli_command_user(&cli, args, &error);
	else
	{
		g_printerr("venturectl: \"%s\" is not a command. Try --help.\n",
		           args[0]);
		result = -1;
		g_set_error_literal(&error, VENTURE_ERROR,
		                    VENTURE_ERROR_INVALID_ARGUMENT, "unknown command");
	}

	g_clear_object(&cli.session);
	g_free(cli.base_url);
	g_free(cli.token);

	if (0 != result)
	{
		if ((NULL != error) &&
		    (VENTURE_ERROR_INVALID_ARGUMENT != (VentureError)error->code))
			venture_cli_print_error(error);
		else if (NULL != error)
			venture_cli_print_error(error);

		return venture_error_to_exit_code(
			(NULL != error) ? (VentureError)error->code
			                : VENTURE_ERROR_FAILED);
	}

	return 0;
}
