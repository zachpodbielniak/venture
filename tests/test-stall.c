/*
 * test-stall.c - The main-loop stall watchdog logs once and shows up
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A route that sleeps on the main thread is one stall: one warning while
 * the handler is still asleep, one when the loop runs again, both naming
 * the route. /metrics and /api/v1/health then carry the count and the max.
 * A run that only answers health logs nothing. The route is installed by
 * the test; production never registers it.
 */

#include <venture.h>
#include <libsoup/soup.h>
#include <string.h>

#include "venture-test-util.h"

#define STALL_WARN_MS (500)
#define STALL_BLOCK_MS (1800)

typedef struct
{
	gchar			*state_dir;
	VentureConfig		*config;
	VentureDatabase		*database;
	VentureContext		*context;
	VentureWebServer	*server;
	SoupSession		*session;
	guint16			 port;
} Fixture;

typedef struct
{
	guint16		 port;
	const gchar	*path;
	gint		 done;
	guint		 status;
	gchar		*body;
	GError		*error;
} StallClient;

static void
pump_ms(gint64 ms)
{
	gint64 until;

	until = g_get_monotonic_time() + ms * G_TIME_SPAN_MILLISECOND;

	while (g_get_monotonic_time() < until)
	{
		g_main_context_iteration(NULL, FALSE);
		g_usleep(5 * 1000);
	}
}

static gpointer
stall_client_thread(gpointer data)
{
	StallClient *client = data;
	GMainContext *context;
	SoupSession *session;
	SoupMessage *message;
	g_autofree gchar *url = NULL;
	GBytes *bytes = NULL;
	gsize size = 0;
	const gchar *text;

	context = g_main_context_new();
	g_main_context_push_thread_default(context);

	session = soup_session_new();
	g_object_set(session, "timeout", 15, NULL);
	url = g_strdup_printf("http://127.0.0.1:%u%s", client->port, client->path);
	message = soup_message_new(SOUP_METHOD_GET, url);
	bytes = soup_session_send_and_read(session, message, NULL, &client->error);
	client->status = soup_message_get_status(message);

	if (NULL != bytes)
	{
		text = g_bytes_get_data(bytes, &size);
		client->body = g_strndup((NULL != text) ? text : "", size);
		g_bytes_unref(bytes);
	}

	g_object_unref(message);
	g_object_unref(session);
	g_main_context_pop_thread_default(context);
	g_main_context_unref(context);
	g_atomic_int_set(&client->done, 1);

	return NULL;
}

/* The client blocks in its own context. This thread keeps the server's
 * context moving, except while the probe handler itself is asleep. */
static void
stall_client_wait(StallClient *client)
{
	gint64 deadline;

	deadline = g_get_monotonic_time() + 15 * G_TIME_SPAN_SECOND;

	while (!g_atomic_int_get(&client->done))
	{
		if (g_get_monotonic_time() > deadline)
			g_error("stall client did not finish GET %s", client->path);

		g_main_context_iteration(NULL, FALSE);
		g_usleep(10 * 1000);
	}
}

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

static guint
request_main(
	Fixture		 *fixture,
	const gchar	 *path,
	gchar		**out_body
){
	g_autoptr(SoupMessage) message = NULL;
	g_autofree gchar *url = NULL;
	Outcome outcome = { FALSE, NULL, NULL };
	guint status;

	url = g_strdup_printf("http://127.0.0.1:%u%s", fixture->port, path);
	message = soup_message_new(SOUP_METHOD_GET, url);
	soup_message_headers_append(soup_message_get_request_headers(message),
	                            "Accept", "text/plain");
	soup_session_send_and_read_async(fixture->session, message,
	                                 G_PRIORITY_DEFAULT, NULL, request_done, &outcome);

	while (!outcome.done)
		g_main_context_iteration(NULL, TRUE);

	if (NULL != outcome.error)
		g_error("GET %s: %s", path, outcome.error->message);

	if (NULL != out_body)
	{
		gsize size = 0;
		const gchar *text = g_bytes_get_data(outcome.body, &size);

		*out_body = g_strndup((NULL != text) ? text : "", size);
	}

	g_clear_pointer(&outcome.body, g_bytes_unref);
	g_clear_error(&outcome.error);
	status = soup_message_get_status(message);

	return status;
}

static gint64
json_int_field(
	const gchar	*body,
	const gchar	*key
){
	g_autofree gchar *needle = NULL;
	const gchar *found;

	needle = g_strdup_printf("\"%s\"", key);
	found = strstr(body, needle);

	if (NULL == found)
		return -1;

	found = strchr(found, ':');

	if (NULL == found)
		return -1;

	found++;

	while (' ' == *found || '\t' == *found || '\n' == *found)
		found++;

	return g_ascii_strtoll(found, NULL, 10);
}

static gint64
metric_value(
	const gchar	*body,
	const gchar	*name
){
	g_autofree gchar *needle = NULL;
	const gchar *found;

	needle = g_strdup_printf("\n%s ", name);
	found = strstr(body, needle);

	if (NULL == found && g_str_has_prefix(body, name) && ' ' == body[strlen(name)])
		found = body + strlen(name);

	if (NULL == found)
		return -1;

	if ('\n' == *found)
		found += strlen(needle) - 1;
	else
		found += strlen(name);

	while (' ' == *found)
		found++;

	return g_ascii_strtoll(found, NULL, 10);
}

static void
fixture_set_up(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(GError) error = NULL;

	fixture->state_dir = g_dir_make_tmp("venture-stall-XXXXXX", &error);
	g_assert_no_error(error);

	fixture->config = venture_config_new();
	g_object_set(fixture->config,
	             "state-dir", fixture->state_dir,
	             "server-bind-address", "127.0.0.1",
	             "server-port", (gint64)0,
	             "server-stall-warn-ms", (gint64)STALL_WARN_MS,
	             "security-require-auth", FALSE,
	             "metrics-access", "loopback",
	             NULL);

	fixture->database = venture_database_new("sqlite://:memory:", &error);
	g_assert_no_error(error);
	g_assert_true(venture_database_migrate(fixture->database,
	                                       venture_entity_registry_get_default(),
	                                       &error));
	g_assert_no_error(error);

	fixture->context = venture_context_new(fixture->config, fixture->database);
	fixture->server = venture_web_server_new(fixture->context, &error);
	g_assert_no_error(error);

	if (NULL != user_data)
		venture_web_server_install_stall_probe(fixture->server, STALL_BLOCK_MS);

	g_assert_true(venture_web_server_start(fixture->server, &error));
	g_assert_no_error(error);
	fixture->port = venture_web_server_get_port(fixture->server);
	g_assert_cmpuint(fixture->port, >, 0);
	fixture->session = soup_session_new();
}

static void
fixture_tear_down(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	(void)user_data;

	venture_stall_set_test_logging(FALSE);

	if (NULL != fixture->server)
		venture_web_server_stop(fixture->server);

	g_clear_object(&fixture->session);
	g_clear_object(&fixture->server);
	g_clear_object(&fixture->context);
	g_clear_object(&fixture->database);
	g_clear_object(&fixture->config);

	if (NULL != fixture->state_dir)
	{
		venture_test_remove_tree(fixture->state_dir);
		g_clear_pointer(&fixture->state_dir, g_free);
	}
}

static void
test_stall_quiet(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	guint64 count = 99;
	gint64 max_ms = 99;
	guint status;
	g_autofree gchar *body = NULL;

	(void)user_data;

	venture_stall_set_test_logging(TRUE);
	pump_ms(400);

	status = request_main(fixture, "/api/v1/health", &body);
	g_assert_cmpuint(status, ==, 200);
	g_assert_cmpint(json_int_field(body, "main_loop_stalls"), ==, 0);

	pump_ms(800);
	venture_stall_stats(&count, &max_ms);
	g_assert_cmpuint(count, ==, 0);
	g_assert_cmpint(max_ms, ==, 0);
}

static void
test_stall_one_warning(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	StallClient client;
	GThread *thread;
	guint64 count;
	gint64 max_ms;
	guint status;
	g_autofree gchar *health = NULL;
	g_autofree gchar *metrics = NULL;

	(void)user_data;

	venture_stall_set_test_logging(TRUE);
	pump_ms(400);

	g_test_expect_message("Venture", G_LOG_LEVEL_WARNING,
	                      "*main loop stalled for more than * ms during GET /__test__/stall*");
	g_test_expect_message("Venture", G_LOG_LEVEL_WARNING,
	                      "*main loop stall during GET /__test__/stall* ended after * ms*");

	memset(&client, 0, sizeof(client));
	client.port = fixture->port;
	client.path = "/__test__/stall";
	thread = g_thread_new("stall-client", stall_client_thread, &client);
	stall_client_wait(&client);
	g_thread_join(thread);

	g_assert_no_error(client.error);
	g_assert_cmpuint(client.status, ==, 200);
	g_free(client.body);
	client.body = NULL;

	/* The end line follows the heartbeat after the handler returns. */
	pump_ms(1000);
	g_test_assert_expected_messages();
	venture_stall_stats(&count, &max_ms);
	g_assert_cmpuint(count, >=, 1);
	g_assert_cmpint(max_ms, >=, STALL_WARN_MS);

	status = request_main(fixture, "/api/v1/health", &health);
	g_assert_cmpuint(status, ==, 200);
	g_assert_cmpint(json_int_field(health, "main_loop_stalls"), >=, 1);
	g_assert_cmpint(json_int_field(health, "main_loop_stall_max_ms"), >=, STALL_WARN_MS);

	status = request_main(fixture, "/metrics", &metrics);
	g_assert_cmpuint(status, ==, 200);
	g_assert_cmpint(metric_value(metrics, "venture_main_loop_stalls_total"), >=, 1);
	g_assert_cmpint(metric_value(metrics, "venture_main_loop_stall_max_milliseconds"), >=, STALL_WARN_MS);
}

typedef struct
{
	gint saw;
	gint missed;
} DuringWatch;

/* Runs beside the blocked main thread. The detection warning is sequenced
 * before the release that publishes the count, so a count observed while
 * the probe is still asleep means that warning has already been issued.
 * 82f71d88 keeps the count at 0 until the handler has returned. */
static gpointer
during_watch(gpointer data)
{
	DuringWatch *watch = data;
	gint64 deadline;
	gboolean entered = FALSE;

	deadline = g_get_monotonic_time() + 8 * G_TIME_SPAN_SECOND;

	while (g_get_monotonic_time() < deadline)
	{
		guint64 count = 0;
		gboolean busy;

		venture_stall_stats(&count, NULL);
		busy = venture_web_server_stall_probe_busy();

		if (busy)
			entered = TRUE;

		if (entered && (count >= 1) && busy)
		{
			g_atomic_int_set(&watch->saw, 1);
			return NULL;
		}

		/* The handler came back before the count was visible.
		 * That is the bug this test exists to catch. */
		if (entered && !busy)
		{
			g_atomic_int_set(&watch->missed, 1);
			return NULL;
		}

		g_usleep(5 * 1000);
	}

	return NULL;
}

static void
test_stall_while_blocked(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	StallClient client;
	GThread *client_thread;
	GThread *watch_thread;
	DuringWatch watch;

	(void)user_data;

	venture_stall_set_test_logging(TRUE);
	pump_ms(400);

	g_test_expect_message("Venture", G_LOG_LEVEL_WARNING,
	                      "*main loop stalled for more than * ms during GET /__test__/stall*");
	g_test_expect_message("Venture", G_LOG_LEVEL_WARNING,
	                      "*main loop stall during GET /__test__/stall* ended after * ms*");

	memset(&watch, 0, sizeof(watch));
	watch_thread = g_thread_new("stall-during", during_watch, &watch);

	memset(&client, 0, sizeof(client));
	client.port = fixture->port;
	client.path = "/__test__/stall";
	client_thread = g_thread_new("stall-client", stall_client_thread, &client);
	stall_client_wait(&client);

	g_thread_join(watch_thread);
	g_thread_join(client_thread);

	g_assert_no_error(client.error);
	g_free(client.body);
	g_assert_cmpint(g_atomic_int_get(&watch.saw), ==, 1);
	g_assert_cmpint(g_atomic_int_get(&watch.missed), ==, 0);

	pump_ms(1000);
	g_test_assert_expected_messages();
}

gint
main(
	gint	 argc,
	gchar	**argv
){
	g_test_init(&argc, &argv, NULL);

	g_test_add("/stall/quiet", Fixture, NULL, fixture_set_up,
	           test_stall_quiet, fixture_tear_down);
	g_test_add("/stall/one-warning", Fixture, "probe", fixture_set_up,
	           test_stall_one_warning, fixture_tear_down);
	g_test_add("/stall/while-blocked", Fixture, "probe", fixture_set_up,
	           test_stall_while_blocked, fixture_tear_down);

	return g_test_run();
}
