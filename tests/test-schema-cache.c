/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * test-schema-cache.c - GET /api/v1/schema is built once, not per request
 *
 * Copyright (C) 2026 Zach Podbielniak
 *
 * What breaks if this regresses: every `venturectl mcp` that starts asks
 * for the schema, and building it for each of them stopped the server for
 * one to two seconds a time -- 23 % of one server's day (VENTURE #1059).
 *
 *   - A second request is given the same bytes and builds nothing.
 *   - A type registered, a module switched or an action added is in the
 *     next answer: a kept answer must never be a stale one.
 *   - The sign-in check stays in front of it, a matching tag included.
 *   - `venturectl mcp` keeps the schema between starts and asks with its
 *     tag, one file per server, and survives a spoilt file.
 */

#include <venture.h>
#include <glib/gstdio.h>
#include <libsoup/soup.h>
#include <string.h>
#include "mcp/venture-mcp-server.h"
#include "web/venture-web-schema-private.h"
#include "venture-test-ready-database.h"
#include "venture-test-util.h"

/* A plugin's record type, registered while the server runs. */
#define VENTURE_TYPE_SCHEMA_TEST_RECORD (venture_schema_test_record_get_type())
VENTURE_DECLARE_ENTITY(VentureSchemaTestRecord, venture_schema_test_record, SCHEMA_TEST_RECORD)
static const VentureFieldDecl test_fields[] = {
	VENTURE_FIELD_NAME("name", "Name", "A type that arrived late")
};
VENTURE_DEFINE_ENTITY(VentureSchemaTestRecord, venture_schema_test_record, test_fields)

typedef struct
{
	gchar			*state_dir;
	VentureConfig		*config;
	VentureDatabase		*database;
	VentureContext		*context;
	VentureWebServer	*server;
	SoupSession		*session;
	gchar			*url;
	gchar			*secret;
} Fixture;

typedef struct
{
	gboolean	 done;
	GBytes		*body;
	GError		*error;
} Outcome;

static void
request_done(
	GObject		*source,
	GAsyncResult	*result,
	gpointer	 user_data
){
	Outcome *outcome = user_data;

	outcome->body = soup_session_send_and_read_finish(SOUP_SESSION(source),
	                                                  result, &outcome->error);
	outcome->done = TRUE;
}

/* GET /api/v1/schema. @secret and @if_none_match may be NULL. */
static guint
get_schema(
	Fixture		 *f,
	const gchar	 *secret,
	const gchar	 *if_none_match,
	gchar		**out_body,
	gchar		**out_etag
){
	g_autoptr(SoupMessage) message = NULL;
	g_autofree gchar *url = g_strconcat(f->url, "/api/v1/schema", NULL);
	SoupMessageHeaders *headers;
	Outcome outcome = { FALSE, NULL, NULL };

	message = soup_message_new(SOUP_METHOD_GET, url);
	headers = soup_message_get_request_headers(message);
	soup_message_headers_append(headers, "Accept", "application/json");
	if (NULL != secret)
	{
		g_autofree gchar *bearer = g_strconcat("Bearer ", secret, NULL);

		soup_message_headers_append(headers, "Authorization", bearer);
	}
	if (NULL != if_none_match)
		soup_message_headers_append(headers, "If-None-Match", if_none_match);

	soup_session_send_and_read_async(f->session, message, G_PRIORITY_DEFAULT,
	                                 NULL, request_done, &outcome);
	while (!outcome.done)
		g_main_context_iteration(NULL, TRUE);
	g_assert_no_error(outcome.error);

	if (NULL != out_body)
		*out_body = (0 == g_bytes_get_size(outcome.body)) ? g_strdup("")
			: g_strndup(g_bytes_get_data(outcome.body, NULL),
			            g_bytes_get_size(outcome.body));
	if (NULL != out_etag)
		*out_etag = g_strdup(soup_message_headers_get_one(
			soup_message_get_response_headers(message), "ETag"));
	g_bytes_unref(outcome.body);

	return soup_message_get_status(message);
}

typedef enum { BUILT, SENT, NOT_MODIFIED } SchemaCount;

static guint
schema_count(
	Fixture		*f,
	SchemaCount	 which
){
	guint counts[3];

	venture_web_server_get_schema_counts(f->server, &counts[BUILT], &counts[SENT],
	                                     &counts[NOT_MODIFIED]);
	return counts[which];
}

/* The description of @name in @body, or NULL. */
static JsonObject *
find_type(
	JsonNode	*schema,
	const gchar	*name
){
	JsonArray *types = json_node_get_array(schema);
	guint i;

	for (i = 0; i < json_array_get_length(types); i++)
	{
		JsonObject *type = json_array_get_object_element(types, i);

		if (0 == g_strcmp0(json_object_get_string_member(type, "name"), name))
			return type;
	}

	return NULL;
}

static JsonNode *
schema_now(Fixture *f)
{
	g_autofree gchar *body = NULL;
	JsonNode *schema;

	g_assert_cmpuint(get_schema(f, f->secret, NULL, &body, NULL), ==, 200);
	schema = venture_json_parse(body, NULL);
	g_assert_nonnull(schema);

	return schema;
}

static void
fixture_set_up(
	Fixture		*f,
	gconstpointer	 data
){
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) admin = NULL;
	g_autoptr(VentureApiToken) token = NULL;

	(void)data;

	f->state_dir = g_dir_make_tmp("venture-schema-cache-XXXXXX", &error);
	g_assert_no_error(error);
	f->config = venture_config_new();
	g_object_set(f->config, "state-dir", f->state_dir,
	             "server-bind-address", "127.0.0.1", "server-port", (gint64)0,
	             "security-password-iterations", (gint64)2000,
	             "security-session-secret-env", "VENTURE_TEST_SESSION_SECRET", NULL);
	f->database = venture_database_new("sqlite://:memory:", &error);
	g_assert_no_error(error);
	g_assert_true(venture_test_database_make_ready(f->database, &error));
	g_assert_no_error(error);
	f->context = venture_context_new(f->config, f->database);

	admin = g_object_new(VENTURE_TYPE_USER, "username", "ada",
	                     "role", VENTURE_USER_ROLE_ADMIN, "active", TRUE, NULL);
	g_assert_true(venture_database_save(f->database, admin, NULL, &error));
	g_assert_no_error(error);
	token = venture_api_token_new();
	g_object_set(token, "name", "schema", "user-id", venture_entity_get_id(admin),
	             "role", VENTURE_USER_ROLE_ADMIN, NULL);
	f->secret = venture_api_token_generate(token);
	g_assert_true(venture_database_save(f->database, VENTURE_ENTITY(token), NULL, &error));
	g_assert_no_error(error);

	f->server = venture_web_server_new(f->context, &error);
	g_assert_no_error(error);
	g_assert_true(venture_web_server_start(f->server, &error));
	g_assert_no_error(error);
	f->url = g_strdup_printf("http://127.0.0.1:%u", venture_web_server_get_port(f->server));
	f->session = soup_session_new();
}

static void
fixture_tear_down(
	Fixture		*f,
	gconstpointer	 data
){
	(void)data;

	venture_web_server_stop(f->server);
	g_clear_object(&f->session);
	g_clear_object(&f->server);
	g_clear_object(&f->context);
	g_clear_object(&f->database);
	g_clear_object(&f->config);
	venture_test_remove_tree(f->state_dir);
	g_clear_pointer(&f->state_dir, g_free);
	g_clear_pointer(&f->url, g_free);
	g_clear_pointer(&f->secret, g_free);
}

static void
test_second_request_builds_nothing(
	Fixture		*f,
	gconstpointer	 data
){
	g_autofree gchar *first = NULL;
	g_autofree gchar *second = NULL;
	g_autofree gchar *nothing = NULL;
	g_autofree gchar *weak = NULL;
	g_autofree gchar *etag = NULL;
	g_autofree gchar *again = NULL;

	(void)data;

	g_assert_cmpuint(get_schema(f, f->secret, NULL, &first, &etag), ==, 200);
	g_assert_cmpuint(schema_count(f, BUILT), ==, 1);
	g_assert_cmpuint(get_schema(f, f->secret, NULL, &second, &again), ==, 200);
	g_assert_cmpuint(schema_count(f, BUILT), ==, 1);
	g_assert_cmpstr(first, ==, second);
	g_assert_nonnull(etag);
	g_assert_cmpstr(etag, ==, again);

	/* Its tag, alone, weakened by a proxy, or in a list: nothing to send. */
	g_assert_cmpuint(get_schema(f, f->secret, etag, &nothing, NULL), ==, 304);
	g_assert_cmpstr(nothing, ==, "");
	weak = g_strconcat("\"other\", W/", etag, NULL);
	g_assert_cmpuint(get_schema(f, f->secret, weak, NULL, NULL), ==, 304);
	g_assert_cmpuint(get_schema(f, f->secret, "\"other\"", NULL, NULL), ==, 200);
	g_assert_cmpuint(schema_count(f, BUILT), ==, 1);
}

static void
test_sign_in_comes_first(
	Fixture		*f,
	gconstpointer	 data
){
	g_autofree gchar *etag = NULL;

	(void)data;

	g_assert_cmpuint(get_schema(f, f->secret, NULL, NULL, &etag), ==, 200);
	g_assert_cmpuint(get_schema(f, NULL, NULL, NULL, NULL), ==, 401);
	g_assert_cmpuint(get_schema(f, NULL, etag, NULL, NULL), ==, 401);
	g_assert_cmpuint(get_schema(f, "vk_wrong", etag, NULL, NULL), ==, 401);
}

static gboolean
action_allow(VentureAction *action, VentureEntity *entity, const VentureActor *actor, GError **error)
{
	(void)action; (void)entity; (void)actor; (void)error;
	return TRUE;
}

static VentureEntity *
action_invoke(VentureAction *action, VentureEntity *entity, GHashTable *params, const VentureActor *actor, GError **error)
{
	(void)action; (void)params; (void)actor; (void)error;
	return g_object_ref(entity);
}

static gboolean
has_action(
	JsonObject	*type,
	const gchar	*name
){
	JsonArray *actions = json_object_get_array_member(type, "actions");
	guint i;

	for (i = 0; i < json_array_get_length(actions); i++)
		if (0 == g_strcmp0(json_object_get_string_member(
		        json_array_get_object_element(actions, i), "name"), name))
			return TRUE;

	return FALSE;
}

static void
test_a_change_is_seen_at_once(
	Fixture		*f,
	gconstpointer	 data
){
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureAction) action = NULL;
	g_autofree gchar *before = NULL;
	g_autofree gchar *after = NULL;

	(void)data;

	{
		g_autoptr(JsonNode) schema = schema_now(f);

		g_assert_null(find_type(schema, "schema_test_record"));
		g_assert_nonnull(find_type(schema, "invoice"));
	}
	g_assert_cmpuint(get_schema(f, f->secret, NULL, NULL, &before), ==, 200);

	/* A type, as a plugin loaded after startup registers one. */
	g_assert_true(venture_entity_registry_register(venture_entity_registry_get_default(),
		VENTURE_TYPE_SCHEMA_TEST_RECORD, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(get_schema(f, f->secret, before, NULL, &after), ==, 200);
	g_assert_cmpstr(before, !=, after);
	{
		g_autoptr(JsonNode) schema = schema_now(f);
		JsonObject *type = find_type(schema, "schema_test_record");

		g_assert_nonnull(type);
		g_assert_false(has_action(type, "late"));
	}

	/* An action. */
	action = g_object_new(VENTURE_TYPE_ACTION, "type-name", "schema_test_record",
	                      "name", "late", "label", "Late",
	                      "description", "Added while the server ran", NULL);
	g_assert_true(venture_action_registry_register(
		venture_database_get_action_registry(f->database), action,
		action_allow, action_invoke, NULL, NULL, &error));
	g_assert_no_error(error);
	{
		g_autoptr(JsonNode) schema = schema_now(f);

		g_assert_true(has_action(find_type(schema, "schema_test_record"), "late"));
	}

	/* A module switched off, and on again. */
	venture_config_set_module_enabled(f->config, "invoicing", FALSE);
	{
		g_autoptr(JsonNode) schema = schema_now(f);

		g_assert_null(find_type(schema, "invoice"));
	}
	venture_config_set_module_enabled(f->config, "invoicing", TRUE);
	{
		g_autoptr(JsonNode) schema = schema_now(f);

		g_assert_nonnull(find_type(schema, "invoice"));
	}
}

/* --- The client ------------------------------------------------------------- */

typedef struct
{
	Fixture		*f;
	const gchar	*cache;
	guint		 n_types;
	GError		*error;
	gint		 done;	/* atomic */
} McpStart;

/* `venturectl mcp` starting: its own thread, because it waits for the
 * server this process's main loop is. */
static gpointer
mcp_start_thread(gpointer data)
{
	McpStart *start = data;
	g_autoptr(VentureMcpServer) mcp = NULL;

	mcp = venture_mcp_server_new(start->f->url, start->f->secret, &start->error);
	if (NULL != mcp)
	{
		venture_mcp_server_set_schema_cache_dir(mcp, start->cache);
		if (venture_mcp_server_load_catalog(mcp, &start->error))
		{
			g_auto(GStrv) types = venture_mcp_catalog_list_types(
				venture_mcp_server_get_catalog(mcp));

			start->n_types = g_strv_length(types);
		}
	}
	g_atomic_int_set(&start->done, 1);
	g_main_context_wakeup(NULL);

	return NULL;
}

static guint
mcp_start(
	Fixture		*f,
	const gchar	*cache
){
	McpStart start = { f, cache, 0, NULL, 0 };
	GThread *thread = g_thread_new("mcp", mcp_start_thread, &start);

	while (!g_atomic_int_get(&start.done))
		g_main_context_iteration(NULL, TRUE);
	g_thread_join(thread);
	g_assert_no_error(start.error);

	return start.n_types;
}

static void
test_mcp_asks_with_its_tag(
	Fixture		*f,
	gconstpointer	 data
){
	g_autoptr(GDir) dir = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *cache = g_build_filename(f->state_dir, "cache", "venture", NULL);
	g_autofree gchar *path = NULL;
	g_autofree gchar *kept = NULL;
	GStatBuf info;
	guint n_types;

	(void)data;

	n_types = mcp_start(f, cache);
	g_assert_cmpuint(n_types, >, 100);
	g_assert_cmpuint(schema_count(f, SENT), ==, 1);
	g_assert_cmpuint(mcp_start(f, cache), ==, n_types);
	g_assert_cmpuint(schema_count(f, SENT), ==, 1);
	g_assert_cmpuint(schema_count(f, NOT_MODIFIED), ==, 1);

	/* One file, its owner's alone, without the credential. */
	dir = g_dir_open(cache, 0, &error);
	g_assert_no_error(error);
	path = g_build_filename(cache, g_dir_read_name(dir), NULL);
	g_assert_null(g_dir_read_name(dir));
	g_assert_cmpint(g_stat(path, &info), ==, 0);
	g_assert_cmpuint(info.st_mode & 0777, ==, 0600);
	g_assert_true(g_file_get_contents(path, &kept, NULL, NULL));
	g_assert_null(strstr(kept, f->secret));

	/* A spoilt file is downloaded again, not believed. */
	g_assert_true(g_file_set_contents(path, "\"tag\"\n[{\"name\": ", -1, NULL));
	g_assert_cmpuint(mcp_start(f, cache), ==, n_types);
	g_assert_cmpuint(schema_count(f, SENT), ==, 2);
	g_assert_cmpuint(mcp_start(f, cache), ==, n_types);
	g_assert_cmpuint(schema_count(f, NOT_MODIFIED), ==, 2);

	/* Without a directory nothing is kept or asked about. */
	g_assert_cmpuint(mcp_start(f, NULL), ==, n_types);
	g_assert_cmpuint(schema_count(f, SENT), ==, 3);
}

int
main(int argc, char **argv)
{
	g_setenv("VENTURE_TEST_SESSION_SECRET", "schema-cache-test-session-secret", TRUE);
	g_test_init(&argc, &argv, NULL);

#define ADD(path, func) \
	g_test_add(path, Fixture, NULL, fixture_set_up, func, fixture_tear_down)
	ADD("/schema-cache/second-request-builds-nothing", test_second_request_builds_nothing);
	ADD("/schema-cache/sign-in-comes-first", test_sign_in_comes_first);
	ADD("/schema-cache/a-change-is-seen-at-once", test_a_change_is_seen_at_once);
	ADD("/schema-cache/mcp-asks-with-its-tag", test_mcp_asks_with_its_tag);
#undef ADD

	return g_test_run();
}
