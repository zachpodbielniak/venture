/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * test-database-restart.c - PostgreSQL is restarted under a running server
 *
 * Copyright (C) 2026 Zach Podbielniak
 *
 * What breaks if this regresses: after a database restart VENTURE answers
 * 401 to every valid token, 403 in a hosted workspace, until it is
 * restarted too, while health says all is well (VENTURE #1057).
 *
 *   - While the database is away: 503, never 401, and /api/v1/ready 503.
 *   - Once it is back: 200 with nobody touching VENTURE.
 *   - A change sent meanwhile exists once or not at all, and not at all
 *     when the answer said that nothing was saved.
 *   - A transaction cut in the middle does not go on outside one.
 *   - A commit cut on its way is reported as unknown, not as refused.
 *   - The new session holds the lock that keeps a second server out.
 *
 * Needs a PostgreSQL that may be broken: VENTURE_TEST_RESTART_POSTGRES_URI,
 * a superuser's, to a server nothing else uses, and for the restart itself
 * VENTURE_TEST_RESTART_CONTAINER, the podman container it runs in. Skipped
 * without them (docs/testing.org).
 */

#include <venture.h>
#include <libsoup/soup.h>
#include <orm.h>
#include <string.h>
#include "db/venture-database-context-private.h"
#include "db/venture-database-test-private.h"
#include "venture-test-util.h"

typedef struct
{
	gchar			*state_dir;
	gchar			*base_uri;
	gchar			*name;		/* of the database made for the test */
	OrmEngine		*engine;	/* the outside view, on its own session */
	OrmConnection		*outside;
	VentureConfig		*config;
	VentureDatabase		*database;
	VentureContext		*context;
	VentureProcessLease	*lease;
	VentureWebServer	*server;
	SoupSession		*session;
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

static guint
call(
	Fixture		 *f,
	const gchar	 *method,
	const gchar	 *path,
	const gchar	 *json,
	gboolean	  signed_in,
	gchar		**out_body,
	gchar		**out_retry
){
	g_autofree gchar *url = g_strconcat(venture_web_server_get_base_url(f->server), path, NULL);
	g_autoptr(SoupMessage) message = soup_message_new(method, url);
	SoupMessageHeaders *headers = soup_message_get_request_headers(message);
	Outcome outcome = { FALSE, NULL, NULL };

	if (signed_in)
	{
		g_autofree gchar *bearer = g_strconcat("Bearer ", f->secret, NULL);

		soup_message_headers_append(headers, "Authorization", bearer);
	}
	if (NULL != json)
	{
		g_autoptr(GBytes) body = g_bytes_new(json, strlen(json));

		soup_message_set_request_body_from_bytes(message, "application/json", body);
	}
	soup_session_send_and_read_async(f->session, message, G_PRIORITY_DEFAULT,
	                                 NULL, request_done, &outcome);
	while (!outcome.done)
		g_main_context_iteration(NULL, TRUE);
	g_assert_no_error(outcome.error);
	if (NULL != out_body)
		*out_body = g_strndup(g_bytes_get_data(outcome.body, NULL), g_bytes_get_size(outcome.body));
	if (NULL != out_retry)
		*out_retry = g_strdup(soup_message_headers_get_one(
			soup_message_get_response_headers(message), "Retry-After"));
	g_bytes_unref(outcome.body);

	return soup_message_get_status(message);
}

/* Creates a company called @name; the answer's status. */
static guint
create_company(
	Fixture		 *f,
	const gchar	 *name,
	gchar		**out_body,
	gchar		**out_retry
){
	g_autofree gchar *json = g_strdup_printf("{\"name\":\"%s\"}", name);

	return call(f, "POST", "/api/v1/company", json, TRUE, out_body, out_retry);
}

static guint
companies(
	Fixture		*f,
	const gchar	*name
){
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_COMPANY);
	g_autoptr(GPtrArray) rows = NULL;

	venture_query_add_filter_string(query, "name", VENTURE_FILTER_OP_EQ, name, NULL);
	rows = venture_database_find(f->database, query, &error);
	g_assert_no_error(error);

	return rows->len;
}

static gchar *
uri_for(
	const gchar	*base,
	const gchar	*name
){
	const gchar *slash = strrchr(base, '/');

	return g_strdup_printf("%.*s/%s", (gint)(slash - base), base, name);
}

static void
outside_open(
	Fixture		*f,
	const gchar	*uri
){
	g_autoptr(GError) error = NULL;

	g_clear_object(&f->outside);
	g_clear_object(&f->engine);
	f->engine = orm_engine_new(uri, &error);
	g_assert_no_error(error);
	f->outside = orm_engine_connect(f->engine, &error);
	g_assert_no_error(error);
}

static void
outside_run(
	Fixture		*f,
	const gchar	*sql
){
	g_autoptr(GError) error = NULL;

	g_assert_true(orm_connection_execute(f->outside, sql, &error));
	g_assert_no_error(error);
}

/* Ends every session VENTURE has, as a restart does, and waits for it. */
static void
cut_all(Fixture *f)
{
	g_autofree gchar *sql = g_strdup_printf(
		"SELECT pg_terminate_backend(pid, 5000) FROM pg_stat_activity "
		"WHERE datname='%s' AND pid<>pg_backend_pid()", f->name);

	outside_run(f, sql);
}

static void
fixture_set_up(
	Fixture		*f,
	gconstpointer	 data
){
	static guint serial = 0;
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) admin = NULL;
	g_autoptr(VentureApiToken) token = NULL;
	g_autofree gchar *uri = NULL;
	g_autofree gchar *create = NULL;

	(void)data;
	f->base_uri = g_strdup(g_getenv("VENTURE_TEST_RESTART_POSTGRES_URI"));
	if (venture_string_is_empty(f->base_uri))
		return;

	f->state_dir = g_dir_make_tmp("venture-restart-XXXXXX", &error);
	g_assert_no_error(error);
	f->name = g_strdup_printf("venture_restart_%d_%u", (gint)getpid(), serial++);
	outside_open(f, f->base_uri);
	create = g_strdup_printf("CREATE DATABASE %s", f->name);
	outside_run(f, create);

	uri = uri_for(f->base_uri, f->name);
	f->config = venture_config_new();
	g_object_set(f->config, "state-dir", f->state_dir,
	             "server-bind-address", "127.0.0.1", "server-port", (gint64)0,
	             "security-password-iterations", (gint64)2000,
	             "security-session-secret-env", "VENTURE_TEST_SESSION_SECRET", NULL);
	f->database = venture_database_new(uri, &error);
	g_assert_no_error(error);
	f->lease = venture_process_lease_acquire(f->database, f->state_dir, &error);
	g_assert_no_error(error);
	g_assert_true(venture_database_migrate(f->database,
		venture_entity_registry_get_default(), &error));
	g_assert_no_error(error);
	g_assert_true(venture_database_enable_parallel_reads(f->database, 3, &error));
	g_assert_no_error(error);
	f->context = venture_context_new(f->config, f->database);

	admin = g_object_new(VENTURE_TYPE_USER, "username", "ada",
	                     "role", VENTURE_USER_ROLE_ADMIN, "active", TRUE, NULL);
	g_assert_true(venture_database_save(f->database, admin, NULL, &error));
	g_assert_no_error(error);
	token = venture_api_token_new();
	g_object_set(token, "name", "restart", "user-id", venture_entity_get_id(admin),
	             "role", VENTURE_USER_ROLE_ADMIN, NULL);
	f->secret = venture_api_token_generate(token);
	g_assert_true(venture_database_save(f->database, VENTURE_ENTITY(token), NULL, &error));
	g_assert_no_error(error);

	f->server = venture_web_server_new(f->context, &error);
	g_assert_no_error(error);
	g_assert_true(venture_web_server_start(f->server, &error));
	g_assert_no_error(error);
	f->session = soup_session_new();
}

static void
fixture_tear_down(
	Fixture		*f,
	gconstpointer	 data
){
	(void)data;
	if (NULL != f->database)
	{
		g_autofree gchar *drop = g_strdup_printf("DROP DATABASE %s WITH (FORCE)", f->name);

		venture_web_server_stop(f->server);
		g_clear_object(&f->session);
		g_clear_object(&f->server);
		g_clear_object(&f->context);
		g_clear_object(&f->lease);
		g_clear_object(&f->database);
		g_clear_object(&f->config);
		outside_run(f, drop);
		g_clear_object(&f->outside);
		g_clear_object(&f->engine);
		venture_test_remove_tree(f->state_dir);
	}
	g_clear_pointer(&f->state_dir, g_free);
	g_clear_pointer(&f->base_uri, g_free);
	g_clear_pointer(&f->name, g_free);
	g_clear_pointer(&f->secret, g_free);
}

static gboolean
skipped(Fixture *f)
{
	if (NULL != f->database)
		return FALSE;
	g_test_skip("VENTURE_TEST_RESTART_POSTGRES_URI is not set");
	return TRUE;
}

/* --- The restart ------------------------------------------------------------ */

static void
spawned(
	GObject		*source,
	GAsyncResult	*result,
	gpointer	 user_data
){
	g_autoptr(GError) error = NULL;
	gboolean *done = user_data;

	g_assert_true(g_subprocess_wait_check_finish(G_SUBPROCESS(source), result, &error));
	g_assert_no_error(error);
	*done = TRUE;
}

/* `podman VERB CONTAINER`, with the server answering meanwhile. */
static void
podman(
	const gchar	*verb,
	const gchar	*container
){
	g_autoptr(GError) error = NULL;
	g_autoptr(GSubprocess) process = NULL;
	gboolean done = FALSE;

	process = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE, &error,
	                           "podman", verb, container, NULL);
	g_assert_no_error(error);
	g_subprocess_wait_check_async(process, NULL, spawned, &done);
	while (!done)
		g_main_context_iteration(NULL, TRUE);
}

static void
test_restart(
	Fixture		*f,
	gconstpointer	 data
){
	const gchar *container = g_getenv("VENTURE_TEST_RESTART_CONTAINER");
	g_autoptr(GPtrArray) unknown = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GPtrArray) refused = g_ptr_array_new_with_free_func(g_free);
	gint64 deadline;
	guint i;

	(void)data;
	if (skipped(f))
		return;
	if (venture_string_is_empty(container))
	{
		g_test_skip("VENTURE_TEST_RESTART_CONTAINER is not set");
		return;
	}

	g_assert_cmpuint(call(f, "GET", "/api/v1/whoami", NULL, TRUE, NULL, NULL), ==, 200);
	g_assert_cmpuint(call(f, "GET", "/api/v1/ready", NULL, FALSE, NULL, NULL), ==, 200);
	g_assert_cmpuint(create_company(f, "Before", NULL, NULL), ==, 201);

	podman("stop", container);
	for (i = 0; i < 12; i++)
	{
		g_autofree gchar *name = g_strdup_printf("Gap %u", i);
		g_autofree gchar *body = NULL;
		g_autofree gchar *retry = NULL;

		g_assert_cmpuint(call(f, "GET", "/api/v1/whoami", NULL, TRUE, NULL, &retry), ==, 503);
		g_assert_nonnull(retry);
		g_clear_pointer(&retry, g_free);
		g_assert_cmpuint(call(f, "GET", "/api/v1/company", NULL, TRUE, NULL, NULL), ==, 503);
		g_assert_cmpuint(call(f, "GET", "/api/v1/ready", NULL, FALSE, NULL, NULL), ==, 503);
		g_assert_cmpuint(call(f, "GET", "/api/v1/health", NULL, FALSE, NULL, NULL), ==, 200);
		/* A person's page is not sent to the login page either. */
		g_assert_cmpuint(call(f, "GET", "/", NULL, TRUE, NULL, NULL), ==, 503);
		g_assert_cmpuint(create_company(f, name, &body, &retry), ==, 503);
		g_ptr_array_add((NULL != retry) ? refused : unknown, g_steal_pointer(&name));
		g_usleep(100 * 1000);
	}
	podman("start", container);

	/* Up to when it is ready it may say 503, and never that the token is
	 * a bad one. */
	deadline = g_get_monotonic_time() + 60 * G_TIME_SPAN_SECOND;
	for (;;)
	{
		guint status = call(f, "GET", "/api/v1/whoami", NULL, TRUE, NULL, NULL);

		if (200 == status)
			break;
		g_assert_cmpuint(status, ==, 503);
		g_assert_cmpint(g_get_monotonic_time(), <, deadline);
		g_usleep(100 * 1000);
	}
	while (200 != call(f, "GET", "/api/v1/ready", NULL, FALSE, NULL, NULL))
	{
		g_assert_cmpint(g_get_monotonic_time(), <, deadline);
		g_usleep(100 * 1000);
	}
	/* More than there are connections: each of them is back. */
	for (i = 0; i < 12; i++)
		g_assert_cmpuint(call(f, "GET", "/api/v1/company", NULL, TRUE, NULL, NULL), ==, 200);
	g_assert_cmpuint(create_company(f, "After", NULL, NULL), ==, 201);

	g_assert_cmpuint(companies(f, "Before"), ==, 1);
	g_assert_cmpuint(companies(f, "After"), ==, 1);
	g_assert_cmpuint(refused->len, >, 0);
	for (i = 0; i < refused->len; i++)
		g_assert_cmpuint(companies(f, g_ptr_array_index(refused, i)), ==, 0);
	for (i = 0; i < unknown->len; i++)
		g_assert_cmpuint(companies(f, g_ptr_array_index(unknown, i)), <=, 1);

	outside_open(f, f->base_uri);
}

/* --- Sessions cut while the server stays up --------------------------------- */

/* The database is there: nobody should notice that the sessions are not. */
static void
test_idle_sessions(
	Fixture		*f,
	gconstpointer	 data
){
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureDatabase) second = NULL;
	g_autofree gchar *uri = NULL;
	g_autofree gchar *elsewhere = NULL;
	guint i;

	(void)data;
	if (skipped(f))
		return;

	cut_all(f);
	g_assert_cmpuint(create_company(f, "First after the cut", NULL, NULL), ==, 201);
	cut_all(f);
	for (i = 0; i < 8; i++)
		g_assert_cmpuint(call(f, "GET", "/api/v1/whoami", NULL, TRUE, NULL, NULL), ==, 200);
	g_assert_cmpuint(companies(f, "First after the cut"), ==, 1);

	/* A read connection's new session can still only read. */
	g_assert_null(venture_database_query_raw(f->database,
		"SELECT nextval(pg_get_serial_sequence('users','id'))", NULL, &error));
	g_assert_nonnull(error);
	g_clear_error(&error);

	/* And the lock against a second server is held again, from the
	 * writer's next use on. */
	g_assert_cmpuint(create_company(f, "Second after the cut", NULL, NULL), ==, 201);
	uri = uri_for(f->base_uri, f->name);
	second = venture_database_new(uri, &error);
	g_assert_no_error(error);
	elsewhere = g_dir_make_tmp("venture-restart-second-XXXXXX", &error);
	g_assert_no_error(error);
	g_assert_null(venture_process_lease_acquire(second, elsewhere, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT);
	venture_test_remove_tree(elsewhere);
}

/* Another server that took the lock in the gap keeps it: this one reads,
 * says that it is not ready, and writes nothing until the lock is free. */
static void
test_lock_taken_meanwhile(
	Fixture		*f,
	gconstpointer	 data
){
	g_autofree gchar *uri = NULL;
	g_autofree gchar *kill = NULL;
	gint64 deadline;

	(void)data;
	if (skipped(f))
		return;

	uri = uri_for(f->base_uri, f->name);
	outside_open(f, uri);
	kill = g_strdup_printf("SELECT pg_terminate_backend(pid, 5000) FROM pg_stat_activity "
		"WHERE datname='%s' AND pid<>pg_backend_pid(); "
		"SELECT pg_advisory_lock(1447382612, 1)", f->name);
	outside_run(f, kill);

	g_assert_cmpuint(create_company(f, "Two writers", NULL, NULL), ==, 503);
	g_assert_cmpuint(call(f, "GET", "/api/v1/ready", NULL, FALSE, NULL, NULL), ==, 503);
	g_assert_cmpuint(companies(f, "Two writers"), ==, 0);

	outside_run(f, "SELECT pg_advisory_unlock(1447382612, 1)");
	deadline = g_get_monotonic_time() + 30 * G_TIME_SPAN_SECOND;
	while (200 != call(f, "GET", "/api/v1/ready", NULL, FALSE, NULL, NULL))
	{
		g_assert_cmpint(g_get_monotonic_time(), <, deadline);
		g_usleep(100 * 1000);
	}
	g_assert_cmpuint(create_company(f, "One writer", NULL, NULL), ==, 201);
	outside_open(f, f->base_uri);
}

static void
test_transaction_cut(
	Fixture		*f,
	gconstpointer	 data
){
	g_autoptr(GError) error = NULL;

	(void)data;
	if (skipped(f))
		return;

	g_assert_true(venture_database_execute(f->database, "CREATE TABLE cut (id INTEGER)", NULL, &error));
	g_assert_no_error(error);
	g_assert_true(venture_database_begin(f->database, &error));
	g_assert_true(venture_database_execute(f->database, "INSERT INTO cut VALUES (1)", NULL, &error));
	g_assert_no_error(error);
	cut_all(f);
	/* The second half must not be saved without the first. */
	g_assert_false(venture_database_execute(f->database, "INSERT INTO cut VALUES (2)", NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_BUSY);
	g_clear_error(&error);
	g_assert_false(venture_database_execute(f->database, "INSERT INTO cut VALUES (3)", NULL, NULL));
	g_assert_false(venture_database_commit(f->database, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_BUSY);
	g_clear_error(&error);

	g_assert_true(venture_database_begin(f->database, &error));
	g_assert_no_error(error);
	g_assert_true(venture_database_execute(f->database, "INSERT INTO cut VALUES (4)", NULL, &error));
	cut_all(f);
	venture_database_rollback(f->database);

	g_assert_true(venture_database_begin(f->database, &error));
	g_assert_no_error(error);
	g_assert_true(venture_database_execute(f->database, "INSERT INTO cut VALUES (5)", NULL, &error));
	g_assert_true(venture_database_commit(f->database, &error));
	g_assert_no_error(error);
	{
		g_autoptr(OrmResult) result = venture_database_query_raw(f->database,
			"SELECT count(*), max(id) FROM cut", NULL, &error);

		g_assert_no_error(error);
		g_assert_true(orm_result_next(result));
		g_assert_cmpint(orm_row_get_integer(orm_result_get_row(result), 0), ==, 1);
		g_assert_cmpint(orm_row_get_integer(orm_result_get_row(result), 1), ==, 5);
	}
}

typedef struct
{
	Fixture		*f;
	const gchar	*after;	/* armed by this statement; NULL: from the start */
	const gchar	*at;	/* the statement the cut comes just before */
	guint		 seen;
} CutAt;

/* On the connection's worker, once its session was found alive: what is
 * sent next is lost on its way. */
static void
cut_before(
	VentureDatabase	*database,
	const gchar	*sql,
	gpointer	 data
){
	CutAt *cut = data;

	(void)database;
	if (NULL != cut->after)
	{
		if (NULL != sql && g_str_has_prefix(sql, cut->after))
			cut->after = NULL;
		return;
	}
	if (NULL == sql || !g_str_has_prefix(sql, cut->at) || 0 != cut->seen++)
		return;
	cut_all(cut->f);
}

static void
test_commit_cut(
	Fixture		*f,
	gconstpointer	 data
){
	CutAt cut = { f, "INSERT INTO \"companies\"", "COMMIT", 0 };
	GLogLevelFlags fatal;
	g_autofree gchar *body = NULL;
	g_autofree gchar *retry = NULL;

	(void)data;
	if (skipped(f))
		return;

	/* It is worth a warning in the log, which is not what fails here. */
	fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL);
	venture_database_set_statement_hook(f->database, cut_before, &cut);
	g_assert_cmpuint(create_company(f, "On its way", &body, &retry), ==, 503);
	venture_database_set_statement_hook(f->database, NULL, NULL);
	g_log_set_always_fatal(fatal);
	g_assert_cmpuint(cut.seen, >, 0);
	/* Nobody knows, so nobody is invited to send it again. */
	g_assert_null(retry);
	g_assert_nonnull(strstr(body, "may have been saved"));
	g_assert_cmpuint(companies(f, "On its way"), <=, 1);
	g_assert_cmpuint(create_company(f, "The next one", NULL, NULL), ==, 201);
}

/* A read whose session ends under it is asked again, on a new one. */
static void
test_read_cut(
	Fixture		*f,
	gconstpointer	 data
){
	CutAt cut = { f, NULL, "SELECT count(*) FROM users", 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(OrmResult) result = NULL;

	(void)data;
	if (skipped(f))
		return;

	venture_database_set_statement_hook(f->database, cut_before, &cut);
	result = venture_database_query_raw(f->database, "SELECT count(*) FROM users", NULL, &error);
	venture_database_set_statement_hook(f->database, NULL, NULL);
	g_assert_no_error(error);
	g_assert_cmpuint(cut.seen, ==, 2);
	g_assert_true(orm_result_next(result));
	g_assert_cmpint(orm_row_get_integer(orm_result_get_row(result), 0), ==, 1);
}

/* Without PostgreSQL too: ready says so, to anybody. */
static void
test_ready_on_sqlite(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureDatabase) database = venture_database_new("sqlite://:memory:", &error);

	g_assert_no_error(error);
	g_assert_true(venture_database_check_reachable(database, &error));
	g_assert_no_error(error);
}

int
main(int argc, char **argv)
{
	g_setenv("VENTURE_TEST_SESSION_SECRET", "database-restart-test-session-secret", TRUE);
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/database-restart/sqlite-is-reachable", test_ready_on_sqlite);
#define ADD(path, func) \
	g_test_add(path, Fixture, NULL, fixture_set_up, func, fixture_tear_down)
	ADD("/database-restart/idle-sessions", test_idle_sessions);
	ADD("/database-restart/lock-taken-meanwhile", test_lock_taken_meanwhile);
	ADD("/database-restart/transaction-cut", test_transaction_cut);
	ADD("/database-restart/commit-cut", test_commit_cut);
	ADD("/database-restart/read-cut", test_read_cut);
	ADD("/database-restart/restart", test_restart);
#undef ADD

	return g_test_run();
}
