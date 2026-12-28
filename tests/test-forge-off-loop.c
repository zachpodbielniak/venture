/*
 * test-forge-off-loop.c - The forge calls a request waits for, off the loop
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The forge's Test button (whoami) and the factory's release publish both
 * need the forge's answer before they can answer their own request. They
 * used to call the synchronous forge client on the request's fiber, on the
 * main thread, so a slow forge held the whole server for up to
 * forge.request_timeout. Now the call runs on a worker and the request
 * yields (venture-forge-call-private.h); the answer is the same.
 *
 * Each case runs the real web server and a mock Forgejo on a thread of its
 * own that stalls every request, and asks two things of the stall: did a
 * 50 ms timer on the main loop keep firing, and did another page answer
 * before the forge did. With the old routes neither: the loop was stopped
 * until the forge answered.
 *
 *   publish-keeps-loop-serving     the API publish: the loop serves, the
 *                                  answer is the release with its page
 *   second-publish-refused         a second publish while the first is
 *                                  out: 409 at once, one release cut
 *   lost-response-not-retried      the client gives up before the forge
 *                                  answers: recorded anyway, never sent
 *                                  again, a retry refused
 *   verify-keeps-loop-serving      POST /api/v1/forge/:id/verify
 *   settings-test-keeps-loop-serving  the settings "test" operation
 */

#include <venture.h>
#include "venture-test-forge.h"
#include "venture-test-util.h"
#include "venture-test-ready-database.h"

#include <glib.h>
#include <libsoup/soup.h>
#include <string.h>

#define OFF_LOOP_SECRET "forge-off-loop-hook-secret-0123456789"
#define STALL_MS (2000u)

/* ── The mock Forgejo ────────────────────────────────────────────────── */

/*
 * The forge client is synchronous and now runs on a worker, so the mock
 * answers from a thread and context of its own. It records when each
 * request arrived and when the last one was answered.
 */
typedef struct
{
	GThread		*thread;
	GMainContext	*context;
	GMainLoop	*loop;
	SoupServer	*server;
	guint16		 port;
	GAsyncQueue	*ready;

	GMutex		 lock;
	GPtrArray	*requests;	/* "METHOD PATH" */
	guint		 stall_ms;	/* every request waits this long */
	guint		 started;	/* requests that have arrived */
	guint		 finished;	/* requests answered */
	gint64		 finished_at;	/* monotonic, the last answer */
} MockForge;

static void
mock_handler(
	SoupServer		*server,
	SoupServerMessage	*message,
	const char		*path,
	GHashTable		*query,
	gpointer		 user_data
){
	MockForge *forge = user_data;
	const gchar *method = soup_server_message_get_method(message);
	gboolean release = 0 == g_strcmp0(method, "POST") &&
	                   g_str_has_suffix(path, "/releases");
	gboolean user = 0 == g_strcmp0(method, "GET") &&
	                g_str_has_suffix(path, "/api/v1/user");
	guint stall;
	const gchar *reply;
	guint status;

	(void)server;
	(void)query;

	g_mutex_lock(&forge->lock);
	g_ptr_array_add(forge->requests, g_strdup_printf("%s %s", method, path));
	forge->started++;
	stall = forge->stall_ms;
	g_mutex_unlock(&forge->lock);

	/* A forge that is slow, on the forge's own thread. */
	if (stall > 0)
		g_usleep((gulong)stall * 1000);

	if (release)
	{
		status = SOUP_STATUS_CREATED;
		reply = "{\"id\":77,\"html_url\":"
		        "\"https://git.example.com/zach/venture/releases/tag/v1.2.0\"}";
	}
	else if (user)
	{
		status = SOUP_STATUS_OK;
		reply = "{\"id\":5,\"login\":\"venture-bot\"}";
	}
	else
	{
		status = SOUP_STATUS_NOT_FOUND;
		reply = "{\"message\":\"not found\"}";
	}
	soup_server_message_set_status(message, status, NULL);
	soup_server_message_set_response(message, "application/json",
	                                 SOUP_MEMORY_COPY, reply, strlen(reply));

	g_mutex_lock(&forge->lock);
	forge->finished++;
	forge->finished_at = g_get_monotonic_time();
	g_mutex_unlock(&forge->lock);
}

static gpointer
mock_thread(gpointer user_data)
{
	MockForge *forge = user_data;
	g_autoptr(GError) error = NULL;
	GSList *uris;

	g_main_context_push_thread_default(forge->context);
	forge->server = soup_server_new(NULL, NULL);
	soup_server_add_handler(forge->server, NULL, mock_handler, forge, NULL);
	g_assert_true(soup_server_listen_local(forge->server, 0,
	                                       SOUP_SERVER_LISTEN_IPV4_ONLY,
	                                       &error));
	g_assert_no_error(error);
	uris = soup_server_get_uris(forge->server);
	forge->port = (guint16)g_uri_get_port(uris->data);
	g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);
	g_async_queue_push(forge->ready, GINT_TO_POINTER(1));

	g_main_loop_run(forge->loop);

	soup_server_disconnect(forge->server);
	g_clear_object(&forge->server);
	g_main_context_pop_thread_default(forge->context);
	return NULL;
}

static MockForge *
mock_start(void)
{
	MockForge *forge = g_new0(MockForge, 1);

	g_mutex_init(&forge->lock);
	forge->context = g_main_context_new();
	forge->loop = g_main_loop_new(forge->context, FALSE);
	forge->ready = g_async_queue_new();
	forge->requests = g_ptr_array_new_with_free_func(g_free);
	forge->thread = g_thread_new("mock-forgejo", mock_thread, forge);
	g_assert_nonnull(g_async_queue_timeout_pop(forge->ready,
	                                           10 * G_USEC_PER_SEC));
	return forge;
}

static void
mock_stop(MockForge *forge)
{
	g_main_loop_quit(forge->loop);
	g_thread_join(forge->thread);
	g_main_loop_unref(forge->loop);
	g_main_context_unref(forge->context);
	g_async_queue_unref(forge->ready);
	g_ptr_array_unref(forge->requests);
	g_mutex_clear(&forge->lock);
	g_free(forge);
}

/* How many requests were "METHOD PATH-suffix". */
static guint
mock_count(
	MockForge	*forge,
	const gchar	*method,
	const gchar	*suffix
){
	guint n = 0;
	guint i;

	g_mutex_lock(&forge->lock);
	for (i = 0; i < forge->requests->len; i++)
	{
		const gchar *line = g_ptr_array_index(forge->requests, i);

		if (g_str_has_prefix(line, method) && g_str_has_suffix(line, suffix))
			n++;
	}
	g_mutex_unlock(&forge->lock);
	return n;
}

static void
mock_stall(
	MockForge	*forge,
	guint		 stall_ms
){
	g_mutex_lock(&forge->lock);
	forge->stall_ms = stall_ms;
	g_mutex_unlock(&forge->lock);
}

static guint
mock_started(MockForge *forge)
{
	guint n;

	g_mutex_lock(&forge->lock);
	n = forge->started;
	g_mutex_unlock(&forge->lock);
	return n;
}

/* When the last request was answered; 0 while none has been. */
static gint64
mock_finished_at(MockForge *forge)
{
	gint64 at;

	g_mutex_lock(&forge->lock);
	at = (forge->finished > 0) ? forge->finished_at : 0;
	g_mutex_unlock(&forge->lock);
	return at;
}

/* ── The VENTURE side ────────────────────────────────────────────────── */

typedef struct
{
	VentureConfig		*config;
	VentureDatabase		*database;
	VentureContext		*context;
	VentureWebServer	*server;
	SoupSession		*session;
	MockForge		*forge;
	gchar			*state_dir;
	gchar			*cookie;
	guint16			 port;
	gint64			 org;
	gint64			 forge_id;
	gint64			 repo_id;
	gint64			 release_id;
} Fixture;

/* A request to VENTURE that may still be out. */
typedef struct
{
	SoupMessage	*message;
	gboolean	 done;
	GBytes		*body;
	GError		*error;
	gint64		 done_at;	/* monotonic */
} Pending;

static void
pending_done(
	GObject		*source,
	GAsyncResult	*result,
	gpointer	 user_data
){
	Pending *pending = user_data;

	pending->body = soup_session_send_and_read_finish(SOUP_SESSION(source),
	                                                  result, &pending->error);
	pending->done_at = g_get_monotonic_time();
	pending->done = TRUE;
}

static void
pending_clear(Pending *pending)
{
	g_clear_object(&pending->message);
	g_clear_pointer(&pending->body, g_bytes_unref);
	g_clear_error(&pending->error);
}

/* Sends a request to VENTURE through @session and returns at once. */
static void
send_on(
	Fixture		*fixture,
	SoupSession	*session,
	const gchar	*method,
	const gchar	*path,
	const gchar	*content_type,
	const gchar	*body,
	Pending		*pending
){
	g_autofree gchar *url = NULL;

	memset(pending, 0, sizeof(*pending));
	url = g_strdup_printf("http://127.0.0.1:%u%s", fixture->port, path);
	pending->message = soup_message_new(method, url);
	soup_message_set_flags(pending->message, SOUP_MESSAGE_NO_REDIRECT);
	if (NULL != fixture->cookie)
		soup_message_headers_append(
			soup_message_get_request_headers(pending->message), "Cookie",
			fixture->cookie);
	if (NULL != body)
	{
		g_autoptr(GBytes) bytes = g_bytes_new(body, strlen(body));

		soup_message_set_request_body_from_bytes(pending->message,
		                                         content_type, bytes);
	}
	soup_session_send_and_read_async(session, pending->message,
	                                 G_PRIORITY_DEFAULT, NULL, pending_done,
	                                 pending);
}

/* Iterates the main loop until @pending is answered, bounded. */
static void
wait_for(Pending *pending)
{
	gint64 deadline = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;

	while (!pending->done)
	{
		if (g_get_monotonic_time() > deadline)
			g_error("a request to VENTURE never answered");
		g_main_context_iteration(NULL, TRUE);
	}
}

/* Iterates the main loop until the mock has seen @n requests, bounded. */
static void
wait_for_forge(
	Fixture	*fixture,
	guint	 n
){
	gint64 deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;

	while (mock_started(fixture->forge) < n)
	{
		if (g_get_monotonic_time() > deadline)
			g_error("the request never reached the forge");
		g_main_context_iteration(NULL, FALSE);
		g_usleep(1000);
	}
}

/* One request to VENTURE, waited for; the status, and the body. */
static guint
request(
	Fixture		 *fixture,
	const gchar	 *method,
	const gchar	 *path,
	const gchar	 *content_type,
	const gchar	 *body,
	gchar		**out_body,
	gint64		 *out_done_at
){
	Pending pending;
	guint status;

	send_on(fixture, fixture->session, method, path, content_type, body,
	        &pending);
	wait_for(&pending);
	if (NULL != pending.error)
		g_error("%s %s: %s", method, path, pending.error->message);
	if (NULL != out_body)
		*out_body = g_strndup(g_bytes_get_data(pending.body, NULL),
		                      g_bytes_get_size(pending.body));
	if (NULL != out_done_at)
		*out_done_at = pending.done_at;
	status = soup_message_get_status(pending.message);
	pending_clear(&pending);
	return status;
}

static gboolean
count_tick(gpointer data)
{
	(*(guint *)data)++;
	return G_SOURCE_CONTINUE;
}

/*
 * The release page, asked for while a forge call is out: it must answer
 * before the forge does. Returns when it answered.
 */
static gint64
page_meanwhile(Fixture *fixture)
{
	g_autofree gchar *path = g_strdup_printf("/e/release/%" G_GINT64_FORMAT,
	                                         fixture->release_id);
	gint64 done_at = 0;

	g_assert_cmpuint(request(fixture, "GET", path, NULL, NULL, NULL, &done_at),
	                 ==, SOUP_STATUS_OK);
	return done_at;
}

static VentureEntity *
load_release(Fixture *fixture)
{
	g_autoptr(GError) error = NULL;
	VentureEntity *release;

	release = venture_database_get(fixture->database, VENTURE_TYPE_RELEASE,
	                               fixture->release_id, &error);
	g_assert_no_error(error);
	g_assert_nonnull(release);
	return release;
}

static gchar *
release_url(Fixture *fixture)
{
	g_autoptr(VentureEntity) release = load_release(fixture);
	gchar *url = NULL;

	g_object_get(release, "url", &url, NULL);
	return url;
}

static void
fixture_set_up(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureUser) user = NULL;
	g_autoptr(VentureForge) forge = NULL;
	g_autoptr(VentureForgeRepo) repo = NULL;
	g_autoptr(VentureRelease) release = NULL;
	g_autofree gchar *base = NULL;
	g_autofree gchar *set_cookie = NULL;
	Pending login;
	gchar *semicolon;

	(void)user_data;

	fixture->forge = mock_start();
	g_setenv("VENTURE_TEST_SESSION_SECRET", "forge-off-loop-secret", TRUE);
	fixture->state_dir = g_dir_make_tmp("venture-forge-off-loop-XXXXXX", NULL);
	fixture->config = venture_config_new();
	g_object_set(fixture->config, "state-dir", fixture->state_dir,
	             "server-bind-address", "127.0.0.1", "server-port", (gint64)0,
	             "security-session-secret-env", "VENTURE_TEST_SESSION_SECRET",
	             "security-password-iterations", (gint64)100000,
	             "forge-request-timeout", (gint64)10, NULL);
	{
		g_autofree gchar *uri = g_strdup_printf("sqlite://%s/venture.db",
		                                         fixture->state_dir);

		fixture->database = venture_database_new(uri, &error);
	}
	g_assert_no_error(error);
	fixture->context = venture_context_new(fixture->config, fixture->database);
	g_assert_true(venture_test_database_make_ready(fixture->database, &error));
	g_assert_no_error(error);
	fixture->server = venture_web_server_new(fixture->context, &error);
	g_assert_no_error(error);
	g_assert_true(venture_web_server_start(fixture->server, &error));
	g_assert_no_error(error);
	fixture->port = venture_web_server_get_port(fixture->server);
	fixture->session = soup_session_new();
	fixture->org = venture_context_get_default_organization_id(fixture->context);

	user = venture_user_new();
	g_object_set(user, "username", "owner", "role", VENTURE_USER_ROLE_OWNER,
	             "active", TRUE, NULL);
	g_assert_true(venture_user_set_password(user, "owner-password-1", 100000,
	                                        NULL));
	g_assert_true(venture_database_save(fixture->database,
	                                    VENTURE_ENTITY(user), NULL, NULL));
	send_on(fixture, fixture->session, "POST", "/login",
	        "application/x-www-form-urlencoded",
	        "username=owner&password=owner-password-1", &login);
	wait_for(&login);
	g_assert_no_error(login.error);
	g_assert_cmpuint(soup_message_get_status(login.message), ==,
	                 SOUP_STATUS_FOUND);
	set_cookie = g_strdup(soup_message_headers_get_one(
		soup_message_get_response_headers(login.message), "Set-Cookie"));
	pending_clear(&login);
	g_assert_nonnull(set_cookie);
	semicolon = strchr(set_cookie, ';');
	if (NULL != semicolon)
		*semicolon = '\0';
	fixture->cookie = g_steal_pointer(&set_cookie);

	/* The forge is the mock, bound as venture-bot. */
	base = g_strdup_printf("http://127.0.0.1:%u", fixture->forge->port);
	forge = venture_forge_new();
	g_object_set(forge, "organization-id", fixture->org, "name", "Mock forge",
	             "kind", VENTURE_FORGE_KIND_FORGEJO, "base-url", base,
	             "bot-username", "venture-bot", "active", TRUE, NULL);
	g_assert_true(venture_database_save(fixture->database,
	                                    VENTURE_ENTITY(forge), NULL, &error));
	g_assert_no_error(error);
	fixture->forge_id = venture_entity_get_id(VENTURE_ENTITY(forge));
	venture_test_forge_bind(fixture->database, VENTURE_ENTITY(forge), "tok",
	                        OFF_LOOP_SECRET);

	repo = venture_forge_repo_new();
	g_object_set(repo, "name", "zach/venture", "organization-id", fixture->org,
	             "forge-id", fixture->forge_id, "default-branch", "main", NULL);
	g_assert_true(venture_database_save(fixture->database,
	                                    VENTURE_ENTITY(repo), NULL, &error));
	g_assert_no_error(error);
	fixture->repo_id = venture_entity_get_id(VENTURE_ENTITY(repo));

	release = venture_release_new();
	g_object_set(release, "organization-id", fixture->org, "number", "1.2.0",
	             "repo-id", fixture->repo_id, "changelog", "## 1.2.0\n", NULL);
	g_assert_true(venture_database_save(fixture->database,
	                                    VENTURE_ENTITY(release), NULL, &error));
	g_assert_no_error(error);
	fixture->release_id = venture_entity_get_id(VENTURE_ENTITY(release));

	g_assert_cmpuint(mock_started(fixture->forge), ==, 0);
}

static void
fixture_tear_down(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	(void)user_data;

	if (NULL != fixture->server)
		venture_web_server_stop(fixture->server);
	g_clear_pointer(&fixture->cookie, g_free);
	g_clear_object(&fixture->session);
	g_clear_object(&fixture->server);
	g_clear_object(&fixture->context);
	g_clear_object(&fixture->database);
	g_clear_object(&fixture->config);
	if (NULL != fixture->forge)
		mock_stop(fixture->forge);
	while (g_main_context_iteration(NULL, FALSE))
		;
	if (NULL != fixture->state_dir)
	{
		venture_test_remove_tree(fixture->state_dir);
		g_clear_pointer(&fixture->state_dir, g_free);
	}
	g_unsetenv("VENTURE_TEST_SESSION_SECRET");
}

/*
 * What every case asks of a stalled forge call: another page answered
 * before the forge did, and a 50 ms timer kept firing for the length of
 * the call. @call is the request that waits on the forge.
 */
static void
assert_loop_served(
	Fixture		*fixture,
	Pending		*call,
	guint		*ticks,
	gint64		 started
){
	gint64 page_at;
	gint64 forge_at;
	gint64 waited;

	wait_for_forge(fixture, 1);
	page_at = page_meanwhile(fixture);
	g_assert_false(call->done);

	wait_for(call);
	waited = g_get_monotonic_time() - started;
	forge_at = mock_finished_at(fixture->forge);
	g_test_message("the forge call took %" G_GINT64_FORMAT " ms; the page "
	               "answered %" G_GINT64_FORMAT " ms before the forge; the "
	               "50 ms timer fired %u times", waited / 1000,
	               (forge_at - page_at) / 1000, *ticks);
	g_assert_cmpint(forge_at, >, 0);
	g_assert_cmpint(page_at, <, forge_at);
	g_assert_cmpint(waited, >=, (gint64)(STALL_MS - 200) * 1000);
	g_assert_cmpuint(*ticks, >=, (guint)(waited / 1000 / 50 / 2));
}

/* ── The cases ───────────────────────────────────────────────────────── */

/*
 * The API publish with the forge stalling: the loop serves the release
 * page meanwhile, and the answer is the release as before -- 200, the
 * record, with the forge's page and id on it. Breaks if publish calls the
 * forge on the request again: the page then waits for the forge.
 */
static void
test_publish_keeps_loop_serving(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *path = NULL;
	g_autofree gchar *url = NULL;
	g_autoptr(JsonNode) node = NULL;
	JsonObject *answer;
	Pending publish;
	guint ticks = 0;
	guint timer;
	gint64 started;

	(void)user_data;

	mock_stall(fixture->forge, STALL_MS);
	path = g_strdup_printf("/api/v1/releases/%" G_GINT64_FORMAT "/publish",
	                       fixture->release_id);
	timer = g_timeout_add(50, count_tick, &ticks);
	started = g_get_monotonic_time();
	send_on(fixture, fixture->session, "POST", path, "application/json", "{}",
	        &publish);
	assert_loop_served(fixture, &publish, &ticks, started);
	g_source_remove(timer);

	g_assert_no_error(publish.error);
	g_assert_cmpuint(soup_message_get_status(publish.message), ==,
	                 SOUP_STATUS_OK);
	node = json_from_string(g_bytes_get_data(publish.body, NULL), NULL);
	g_assert_nonnull(node);
	answer = json_node_get_object(node);
	g_assert_cmpint(json_object_get_int_member(answer, "id"), ==,
	                fixture->release_id);
	g_assert_cmpstr(json_object_get_string_member(answer, "url"), ==,
	                "https://git.example.com/zach/venture/releases/tag/v1.2.0");
	g_assert_cmpstr(json_object_get_string_member(answer, "tag"), ==, "v1.2.0");
	pending_clear(&publish);

	g_assert_cmpuint(mock_count(fixture->forge, "POST", "/releases"), ==, 1);
	url = release_url(fixture);
	g_assert_cmpstr(url, ==,
	                "https://git.example.com/zach/venture/releases/tag/v1.2.0");
}

/*
 * A second publish while the first is out -- a double click, a client
 * sending again -- is refused at once with 409 and never reaches the
 * forge; the first goes on to cut the one release. A third, after, is
 * refused because the release is out. Breaks if the guard goes: the
 * second passes the "already on the forge" check the first has not yet
 * answered, and the forge is asked twice.
 */
static void
test_second_publish_refused(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *path = NULL;
	g_autofree gchar *refused = NULL;
	g_autofree gchar *again = NULL;
	g_autofree gchar *ui_path = NULL;
	Pending first;
	gint64 second_at = 0;

	(void)user_data;

	mock_stall(fixture->forge, STALL_MS);
	path = g_strdup_printf("/api/v1/releases/%" G_GINT64_FORMAT "/publish",
	                       fixture->release_id);
	send_on(fixture, fixture->session, "POST", path, "application/json", "{}",
	        &first);
	wait_for_forge(fixture, 1);

	g_assert_cmpuint(request(fixture, "POST", path, "application/json", "{}",
	                         &refused, &second_at), ==, SOUP_STATUS_CONFLICT);
	g_assert_nonnull(strstr(refused, "being published already"));
	g_assert_false(first.done);

	/* The page's button too: the same guard, whichever door. */
	ui_path = g_strdup_printf("/releases/%" G_GINT64_FORMAT "/publish",
	                          fixture->release_id);
	g_assert_cmpuint(request(fixture, "POST", ui_path,
	                         "application/x-www-form-urlencoded", "", NULL,
	                         NULL), ==, SOUP_STATUS_CONFLICT);
	g_assert_false(first.done);

	wait_for(&first);
	g_assert_no_error(first.error);
	g_assert_cmpuint(soup_message_get_status(first.message), ==,
	                 SOUP_STATUS_OK);
	g_assert_cmpint(second_at, <, mock_finished_at(fixture->forge));
	pending_clear(&first);

	g_assert_cmpuint(mock_count(fixture->forge, "POST", "/releases"), ==, 1);

	/* Out now: pressing again goes nowhere near the forge. */
	g_assert_cmpuint(request(fixture, "POST", path, "application/json", "{}",
	                         &again, NULL), ==, SOUP_STATUS_CONFLICT);
	g_assert_nonnull(strstr(again, "already on the forge"));
	g_assert_cmpuint(mock_count(fixture->forge, "POST", "/releases"), ==, 1);
}

/*
 * The client gives up before the forge answers -- a lost response. The
 * publish goes on and records the release; nothing sends it to the forge
 * a second time, and the client's retry is refused as already out. Breaks
 * if a lost answer is ever retried, or the record never learns it.
 */
static void
test_lost_response_not_retried(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(SoupSession) impatient = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *url = NULL;
	g_autofree gchar *again = NULL;
	Pending lost;
	gint64 deadline;

	(void)user_data;

	mock_stall(fixture->forge, STALL_MS);
	path = g_strdup_printf("/api/v1/releases/%" G_GINT64_FORMAT "/publish",
	                       fixture->release_id);
	impatient = soup_session_new();
	soup_session_set_timeout(impatient, 1);
	send_on(fixture, impatient, "POST", path, "application/json", "{}", &lost);
	wait_for(&lost);
	g_assert_nonnull(lost.error);
	g_test_message("the impatient client: %s", lost.error->message);
	pending_clear(&lost);

	/* The publish finishes without anybody waiting for it. */
	deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;
	for (;;)
	{
		g_clear_pointer(&url, g_free);
		url = release_url(fixture);
		if (!venture_string_is_empty(url))
			break;
		if (g_get_monotonic_time() > deadline)
			g_error("the abandoned publish was never recorded");
		g_main_context_iteration(NULL, FALSE);
		g_usleep(2000);
	}
	g_assert_cmpstr(url, ==,
	                "https://git.example.com/zach/venture/releases/tag/v1.2.0");

	/* Once, and a retry is refused without reaching the forge. */
	mock_stall(fixture->forge, 0);
	g_assert_cmpuint(request(fixture, "POST", path, "application/json", "{}",
	                         &again, NULL), ==, SOUP_STATUS_CONFLICT);
	g_assert_nonnull(strstr(again, "already on the forge"));
	g_assert_cmpuint(mock_count(fixture->forge, "POST", "/releases"), ==, 1);
}

/*
 * The forge's Test button over the API: POST /api/v1/forge/:id/verify
 * with the forge stalling. The loop serves meanwhile, and the answer is
 * the one it always was: 200, the forge and the account.
 */
static void
test_verify_keeps_loop_serving(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *path = NULL;
	g_autoptr(JsonNode) node = NULL;
	JsonObject *answer;
	Pending verify;
	guint ticks = 0;
	guint timer;
	gint64 started;

	(void)user_data;

	mock_stall(fixture->forge, STALL_MS);
	path = g_strdup_printf("/api/v1/forge/%" G_GINT64_FORMAT "/verify",
	                       fixture->forge_id);
	timer = g_timeout_add(50, count_tick, &ticks);
	started = g_get_monotonic_time();
	send_on(fixture, fixture->session, "POST", path, "application/json", "{}",
	        &verify);
	assert_loop_served(fixture, &verify, &ticks, started);
	g_source_remove(timer);

	g_assert_no_error(verify.error);
	g_assert_cmpuint(soup_message_get_status(verify.message), ==,
	                 SOUP_STATUS_OK);
	node = json_from_string(g_bytes_get_data(verify.body, NULL), NULL);
	g_assert_nonnull(node);
	answer = json_node_get_object(node);
	g_assert_cmpint(json_object_get_int_member(answer, "forge_id"), ==,
	                fixture->forge_id);
	g_assert_cmpstr(json_object_get_string_member(answer, "bot_username"), ==,
	                "venture-bot");
	pending_clear(&verify);
	g_assert_cmpuint(mock_count(fixture->forge, "GET", "/api/v1/user"), ==, 1);
}

/*
 * The settings page's "Test account", as its API takes it: the same
 * whoami, the same stall, the loop serving, and the same answer -- the
 * binding, connected.
 */
static void
test_settings_test_keeps_loop_serving(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureIntegrationConnection) binding = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *body = NULL;
	g_autoptr(JsonNode) node = NULL;
	JsonObject *answer;
	Pending test;
	guint ticks = 0;
	guint timer;
	gint64 started;
	gint64 connection;
	gint64 version;

	(void)user_data;

	binding = venture_forge_settings_find(fixture->database, fixture->forge_id,
	                                      &error);
	g_assert_no_error(error);
	g_assert_nonnull(binding);
	connection = venture_entity_get_id(VENTURE_ENTITY(binding));
	version = venture_entity_get_version(VENTURE_ENTITY(binding));

	mock_stall(fixture->forge, STALL_MS);
	path = g_strdup_printf("/api/v1/forge/%" G_GINT64_FORMAT "/settings",
	                       fixture->forge_id);
	body = g_strdup_printf("{\"operation\":\"test\",\"connection_id\":%"
	                       G_GINT64_FORMAT ",\"version\":%" G_GINT64_FORMAT "}",
	                       connection, version);
	timer = g_timeout_add(50, count_tick, &ticks);
	started = g_get_monotonic_time();
	send_on(fixture, fixture->session, "POST", path, "application/json", body,
	        &test);
	assert_loop_served(fixture, &test, &ticks, started);
	g_source_remove(timer);

	g_assert_no_error(test.error);
	g_assert_cmpuint(soup_message_get_status(test.message), ==,
	                 SOUP_STATUS_OK);
	node = json_from_string(g_bytes_get_data(test.body, NULL), NULL);
	g_assert_nonnull(node);
	answer = json_node_get_object(node);
	g_assert_true(json_object_get_boolean_member(answer, "connected"));
	g_assert_cmpint(json_object_get_int_member(answer, "connection_id"), ==,
	                connection);
	pending_clear(&test);
	g_assert_cmpuint(mock_count(fixture->forge, "GET", "/api/v1/user"), ==, 1);
}

int
main(
	int	 argc,
	char	*argv[]
){
	g_test_init(&argc, &argv, NULL);

#define ADD(path, func) \
	g_test_add(path, Fixture, NULL, fixture_set_up, func, fixture_tear_down)

	ADD("/forge-off-loop/publish-keeps-loop-serving",
	    test_publish_keeps_loop_serving);
	ADD("/forge-off-loop/second-publish-refused", test_second_publish_refused);
	ADD("/forge-off-loop/lost-response-not-retried",
	    test_lost_response_not_retried);
	ADD("/forge-off-loop/verify-keeps-loop-serving",
	    test_verify_keeps_loop_serving);
	ADD("/forge-off-loop/settings-test-keeps-loop-serving",
	    test_settings_test_keeps_loop_serving);
#undef ADD

	return g_test_run();
}
