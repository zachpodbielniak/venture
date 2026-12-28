/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * test-query-abandoned.c - What one long POST /api/v1/query costs the
 * requests beside it, and what is left of it once nobody waits for it
 *
 * Copyright (C) 2026 Zach Podbielniak
 *
 * A server on a SQLite file with a large audit log is asked for one audit
 * entry. Three separate promises are held to:
 *
 *   - One entry asked for costs one entry, not the whole log.
 *   - The query's database work ends soon after its client leaves, and
 *     soon after its deadline (query.timeout_ms and a second of grace).
 *   - A request with an API token is answered while the query runs.
 *
 * Two more cases say where the last one breaks: the same request with a
 * token already used this minute, and beside the same read made by a GET.
 *
 * For a request, "soon" is BOUND_FACTOR times the slowest of
 * CONTROL_REQUESTS token requests timed in the same process with no query
 * running, and the whole read must take READ_FACTOR bounds or the case is
 * skipped: a slow machine moves the bound with it.
 *
 * For the query's own work it is a WORK_FACTOR-th of what the whole read
 * costs, both in processor time: letting go takes a twentieth, and a read
 * nobody stops takes a third. A query given up stops within a
 * millisecond; what is left is letting go of the rows it had read, which
 * grows with their number and has nothing to do with how long a token
 * request takes -- and by the clock it also grows with whatever else the
 * machine is doing, which failed the case now and then (VENTURE #1065).
 *
 * Every case drains the query before it ends. The
 * long read is a count of the whole log, with query.max_rows raised to let
 * it through; the one entry asked for is a query of its own.
 */

#include <venture.h>
#include <libsoup/soup.h>
#include <string.h>
#include <time.h>
#include "db/venture-database-context-private.h"
#include "db/venture-database-test-private.h"
#include "web/venture-web-query-private.h"
#include "venture-test-util.h"
#include "venture-test-ready-database.h"

#define AUDIT_ROWS "80000"
#define CONTROL_REQUESTS (5)
#define BOUND_FACTOR (40)
#define READ_FACTOR (3)
#define WORK_FACTOR (8)
#define WAIT_LIMIT_S (300)
#define LONG_TIMEOUT_MS (300000)
#define SHORT_TIMEOUT_MS (200)
#define DEADLINE_GRACE_MS (1000)

#define QUERY_BODY "{\"query\": \"fetch audit_entry | summarize n = count()\"}"
#define ONE_BODY "{\"query\": \"fetch audit_entry | limit 1\"}"
#define TOKEN_PATH "/api/v1/organization?limit=1"

static gint audit_reads;		/* atomic: SELECTs of the audit log sent */
static gint audit_reads_with_limit;	/* atomic: those with a LIMIT */

typedef struct
{
	gchar			*directory;
	VentureConfig		*config;
	VentureDatabase		*db;
	VentureContext		*context;
	VentureWebServer	*server;
	SoupSession		*session;
	gint64			 admin_id;
	gchar			*query_secret;
	gchar			*unused_secret;		/* never used: its first use is saved */
	gchar			*used_secret;		/* used this minute: nothing to save */
	gint64			 bound_us;
	gint64			 read_us;
	gint64			 read_cpu_us;
} Fixture;

typedef struct
{
	SoupMessage	*message;
	GBytes		*body;
	GError		*error;
	gint64		 started_at;
	gint64		 answered_at;
} Exchange;

static void
count_audit_reads(VentureDatabase *database, const gchar *sql, gpointer data)
{
	(void)database;
	(void)data;
	if (NULL == sql || !g_str_has_prefix(sql, "SELECT") || NULL == strstr(sql, "audit_entr"))
		return;
	if (NULL != strstr(sql, " LIMIT "))
		g_atomic_int_inc(&audit_reads_with_limit);
	g_atomic_int_inc(&audit_reads);
}

static gint64
elapsed_ms(gint64 since_us, gint64 until_us)
{
	return (until_us - since_us) / G_TIME_SPAN_MILLISECOND;
}

/* The processor time this process has used, on every thread. */
static gint64
cpu_now_us(void)
{
	struct timespec used;

	g_assert_cmpint(clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &used), ==, 0);
	return (gint64)used.tv_sec * G_TIME_SPAN_SECOND + used.tv_nsec / 1000;
}

/* --- Requests --------------------------------------------------------------- */

static void
exchange_done(GObject *source, GAsyncResult *result, gpointer data)
{
	Exchange *x = data;

	x->body = soup_session_send_and_read_finish(SOUP_SESSION(source), result, &x->error);
	x->answered_at = g_get_monotonic_time();
}

static void
exchange_start(
	Fixture		*f,
	Exchange	*x,
	const gchar	*method,
	const gchar	*path,
	const gchar	*secret,
	const gchar	*body
){
	g_autofree gchar *url = NULL;
	g_autofree gchar *bearer = g_strconcat("Bearer ", secret, NULL);
	const gchar *base = venture_web_server_get_base_url(f->server);

	memset(x, 0, sizeof *x);
	url = g_strconcat(base, g_str_has_suffix(base, "/") ? path + 1 : path, NULL);
	x->message = soup_message_new(method, url);
	g_assert_nonnull(x->message);
	soup_message_headers_replace(soup_message_get_request_headers(x->message),
	                             "Authorization", bearer);
	if (NULL != body)
	{
		g_autoptr(GBytes) bytes = g_bytes_new(body, strlen(body));

		soup_message_set_request_body_from_bytes(x->message, "application/json", bytes);
	}
	x->started_at = g_get_monotonic_time();
	soup_session_send_and_read_async(f->session, x->message, G_PRIORITY_DEFAULT, NULL,
	                                 exchange_done, x);
}

static void
exchange_wait(Exchange *x)
{
	gint64 limit = g_get_monotonic_time() + WAIT_LIMIT_S * G_TIME_SPAN_SECOND;

	while (0 == x->answered_at)
	{
		if (g_get_monotonic_time() > limit)
			g_error("%s was never answered", soup_message_get_method(x->message));
		if (!g_main_context_iteration(NULL, FALSE))
			g_usleep(500);
	}
	g_assert_no_error(x->error);
	g_assert_cmpuint(soup_message_get_status(x->message), ==, 200);
}

static void
exchange_clear(Exchange *x)
{
	g_clear_object(&x->message);
	g_clear_pointer(&x->body, g_bytes_unref);
	g_clear_error(&x->error);
}

static gint64
time_token_request(Fixture *f, const gchar *secret)
{
	Exchange x;
	gint64 took;

	exchange_start(f, &x, "GET", TOKEN_PATH, secret, NULL);
	exchange_wait(&x);
	took = x.answered_at - x.started_at;
	exchange_clear(&x);
	return took;
}

/* The query from a client of its own, so that it can hang up. */
static GSocketConnection *
query_client_start(Fixture *f)
{
	g_autoptr(GSocketClient) client = g_socket_client_new();
	g_autoptr(GUri) uri = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *request = NULL;
	GSocketConnection *connection;

	uri = g_uri_parse(venture_web_server_get_base_url(f->server), G_URI_FLAGS_NONE, &error);
	g_assert_no_error(error);
	connection = g_socket_client_connect_to_host(client, "127.0.0.1",
		(guint16)g_uri_get_port(uri), NULL, &error);
	g_assert_no_error(error);
	request = g_strdup_printf("POST /api/v1/query HTTP/1.1\r\nHost: 127.0.0.1:%d\r\n"
		"Authorization: Bearer %s\r\nContent-Type: application/json\r\n"
		"Content-Length: %" G_GSIZE_FORMAT "\r\n\r\n%s",
		g_uri_get_port(uri), f->query_secret, strlen(QUERY_BODY), QUERY_BODY);
	g_assert_true(g_output_stream_write_all(
		g_io_stream_get_output_stream(G_IO_STREAM(connection)),
		request, strlen(request), NULL, NULL, &error));
	g_assert_no_error(error);
	return connection;
}

/* --- The query's database work ----------------------------------------------- */

static void
wait_audit_read_started(void)
{
	gint64 limit = g_get_monotonic_time() + WAIT_LIMIT_S * G_TIME_SPAN_SECOND;

	while (0 == g_atomic_int_get(&audit_reads))
	{
		if (g_get_monotonic_time() > limit)
			g_error("the audit log was never read");
		if (!g_main_context_iteration(NULL, FALSE))
			g_usleep(500);
	}
}

/* Drives the loop until no request waits on a statement and no query is
 * admitted; returns when that was. */
static gint64
wait_database_quiet(void)
{
	gint64 limit = g_get_monotonic_time() + WAIT_LIMIT_S * G_TIME_SPAN_SECOND;

	for (;;)
	{
		guint admitted = 0;

		venture_web_query_get_counts(&admitted, NULL, NULL, NULL, NULL);
		if (0 == admitted && 0 == venture_database_get_live_statement_yields())
			return g_get_monotonic_time();
		if (g_get_monotonic_time() > limit)
			g_error("the query's database work never ended");
		if (!g_main_context_iteration(NULL, FALSE))
			g_usleep(500);
	}
}

/* --- The fixture ------------------------------------------------------------- */

static gchar *
fixture_token(Fixture *f, const gchar *name)
{
	g_autoptr(VentureApiToken) token = venture_api_token_new();
	g_autoptr(GError) error = NULL;
	gchar *secret;

	g_object_set(token, "name", name, "user-id", f->admin_id,
	             "role", VENTURE_USER_ROLE_ADMIN, NULL);
	secret = venture_api_token_generate(token);
	g_assert_true(venture_database_save(f->db, VENTURE_ENTITY(token), NULL, &error));
	g_assert_no_error(error);
	return secret;
}

/* Copies one real audit entry AUDIT_ROWS times into the default business, with
 * a uuid of its own each. */
static void
fixture_fill_audit_log(Fixture *f)
{
	g_autoptr(OrmResult) columns = NULL;
	g_autoptr(GString) names = g_string_new(NULL);
	g_autoptr(GString) values = g_string_new(NULL);
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) prototype = g_object_new(VENTURE_TYPE_AUDIT_ENTRY, NULL);
	const gchar *table = venture_entity_get_table_name(prototype);
	g_autofree gchar *pragma = NULL;
	g_autofree gchar *insert = NULL;

	pragma = g_strdup_printf("SELECT name FROM pragma_table_info('%s') WHERE name <> 'id'", table);
	columns = venture_database_query_raw(f->db, pragma, NULL, &error);
	g_assert_no_error(error);
	while (orm_result_next(columns))
	{
		const gchar *name = orm_row_get_string(orm_result_get_row(columns), 0);

		g_string_append_printf(names, "%s\"%s\"", names->len > 0 ? ", " : "", name);
		if (0 == g_strcmp0(name, "uuid"))
			g_string_append_printf(values, "%slower(hex(randomblob(16)))", values->len > 0 ? ", " : "");
		else if (0 == g_strcmp0(name, "organization_id"))
			g_string_append_printf(values, "%s%" G_GINT64_FORMAT, values->len > 0 ? ", " : "",
			                       venture_context_get_default_organization_id(f->context));
		else
			g_string_append_printf(values, "%s\"%s\"", values->len > 0 ? ", " : "", name);
	}
	insert = g_strdup_printf(
		"INSERT INTO \"%s\" (%s) WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n "
		"WHERE i < " AUDIT_ROWS ") SELECT %s FROM n, (SELECT * FROM \"%s\" ORDER BY id LIMIT 1)",
		table, names->str, values->str, table);
	g_assert_true(venture_database_execute(f->db, insert, NULL, &error));
	g_assert_no_error(error);
}

static void
fixture_measure_controls(Fixture *f)
{
	Exchange query;
	gint64 slowest = 0;
	gint64 cpu_from;
	guint i;

	for (i = 0; i < CONTROL_REQUESTS; i++)
	{
		g_autofree gchar *name = g_strdup_printf("control-%u", i);
		g_autofree gchar *secret = fixture_token(f, name);

		slowest = MAX(slowest, time_token_request(f, secret));
	}
	f->bound_us = BOUND_FACTOR * slowest;

	cpu_from = cpu_now_us();
	exchange_start(f, &query, "POST", "/api/v1/query", f->query_secret, QUERY_BODY);
	exchange_wait(&query);
	f->read_us = query.answered_at - query.started_at;
	exchange_clear(&query);
	(void)wait_database_quiet();
	f->read_cpu_us = cpu_now_us() - cpu_from;
	g_test_message("control: slowest token request %" G_GINT64_FORMAT " ms, so the bound is %"
	               G_GINT64_FORMAT " ms; the whole query %" G_GINT64_FORMAT " ms, %" G_GINT64_FORMAT
	               " ms of processor time", elapsed_ms(0, slowest), elapsed_ms(0, f->bound_us),
	               elapsed_ms(0, f->read_us), elapsed_ms(0, f->read_cpu_us));
}

static void
fixture_setup(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) admin = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *uri = NULL;

	(void)data;
	f->directory = g_dir_make_tmp("venture-query-abandoned-XXXXXX", NULL);
	f->config = venture_config_new();
	g_object_set(f->config, "state-dir", f->directory, "server-bind-address", "127.0.0.1",
	             "server-port", (gint64)0, "server-stall-warn-ms", (gint64)600000,
	             "security-password-iterations", (gint64)2000,
	             "query-timeout-ms", (gint64)LONG_TIMEOUT_MS,
	             "query-max-rows", (gint64)1000000, "query-max-bytes", (gint64)1073741824,
	             "security-session-secret-env", "VENTURE_TEST_SESSION_SECRET", NULL);
	uri = g_strconcat("sqlite://", f->directory, "/venture.db", NULL);
	f->db = venture_database_new(uri, &error);
	g_assert_no_error(error);
	g_assert_true(venture_test_database_make_ready(f->db, &error));
	g_assert_no_error(error);
	f->context = venture_context_new(f->config, f->db);

	admin = g_object_new(VENTURE_TYPE_USER, "username", "ada", "role", VENTURE_USER_ROLE_ADMIN,
	                     "active", TRUE, NULL);
	g_assert_true(venture_database_save(f->db, admin, NULL, &error));
	g_assert_no_error(error);
	f->admin_id = venture_entity_get_id(admin);
	fixture_fill_audit_log(f);
	f->query_secret = fixture_token(f, "query");
	f->unused_secret = fixture_token(f, "unused");
	f->used_secret = fixture_token(f, "used");

	f->server = venture_web_server_new(f->context, &error);
	g_assert_no_error(error);
	g_assert_true(venture_web_server_start(f->server, &error));
	g_assert_no_error(error);
	g_assert_true(venture_database_has_parallel_reads(f->db));
	f->session = soup_session_new_with_options("timeout", 0, NULL);

	fixture_measure_controls(f);
	venture_database_set_statement_hook(f->db, count_audit_reads, NULL);
	g_atomic_int_set(&audit_reads, 0);
}

static void
fixture_teardown(Fixture *f, gconstpointer data)
{
	(void)data;
	(void)wait_database_quiet();
	venture_database_set_statement_hook(f->db, NULL, NULL);
	soup_session_abort(f->session);
	g_clear_object(&f->session);
	venture_web_server_stop(f->server);
	g_clear_object(&f->server);
	while (g_main_context_iteration(NULL, FALSE));
	g_clear_object(&f->context);
	g_clear_object(&f->db);
	g_clear_object(&f->config);
	venture_test_remove_tree(f->directory);
	g_clear_pointer(&f->directory, g_free);
	g_clear_pointer(&f->query_secret, g_free);
	g_clear_pointer(&f->unused_secret, g_free);
	g_clear_pointer(&f->used_secret, g_free);
}

/* FALSE, and the case skipped, when the read is too short to tell. */
static gboolean
read_is_long_enough(Fixture *f, gint64 needed_us)
{
	if (f->read_us >= needed_us)
		return TRUE;
	g_test_skip_printf("the whole query takes %" G_GINT64_FORMAT " ms here and this case needs %"
	                   G_GINT64_FORMAT " ms: raise AUDIT_ROWS", elapsed_ms(0, f->read_us),
	                   elapsed_ms(0, needed_us));
	return FALSE;
}

static void
check_within(gint64 bound_us, const gchar *what, gint64 took_us)
{
	g_test_message("%s took %" G_GINT64_FORMAT " ms; the bound is %" G_GINT64_FORMAT " ms",
	               what, elapsed_ms(0, took_us), elapsed_ms(0, bound_us));
	if (took_us > bound_us)
		g_test_fail_printf("%s took %" G_GINT64_FORMAT " ms, over the bound of %"
		                   G_GINT64_FORMAT " ms", what, elapsed_ms(0, took_us),
		                   elapsed_ms(0, bound_us));
}

static void
check_within_bound(Fixture *f, const gchar *what, gint64 took_us)
{
	check_within(f->bound_us, what, took_us);
}

/* --- The query's work ends --------------------------------------------------- */

/*
 * The read can have used no more processor time than @ran_us by the time it
 * is given up (its walk keeps one core busy), so run to its end it would use
 * at least the rest. FALSE, and the case skipped, unless that rest is
 * clearly over the WORK_FACTOR-th that check_work_ended() allows.
 */
static gboolean
rest_of_read_would_show(Fixture *f, gint64 ran_us)
{
	gint64 needed_us = 2 * MAX(ran_us, G_TIME_SPAN_SECOND / 2);

	if (f->read_cpu_us >= needed_us)
		return TRUE;
	g_test_skip_printf("the whole query uses %" G_GINT64_FORMAT " ms of processor time here and this "
	                   "case needs %" G_GINT64_FORMAT " ms: raise AUDIT_ROWS",
	                   elapsed_ms(0, f->read_cpu_us), elapsed_ms(0, needed_us));
	return FALSE;
}

/* Waits for the query's work to end, and holds what it used since
 * @cpu_from to a WORK_FACTOR-th of the whole read's. */
static void
check_work_ended(Fixture *f, const gchar *what, gint64 cpu_from)
{
	(void)wait_database_quiet();
	check_within(f->read_cpu_us / WORK_FACTOR, what, cpu_now_us() - cpu_from);
}

static void
test_work_ends_when_client_leaves(Fixture *f, gconstpointer data)
{
	g_autoptr(GSocketConnection) client = NULL;

	(void)data;
	if (!rest_of_read_would_show(f, 0))
		return;
	client = query_client_start(f);
	wait_audit_read_started();
	g_assert_true(g_io_stream_close(G_IO_STREAM(client), NULL, NULL));
	check_work_ended(f, "the query's work after its client left, in processor time,", cpu_now_us());
}

static void
test_work_ends_at_deadline(Fixture *f, gconstpointer data)
{
	g_autoptr(GSocketConnection) client = NULL;
	const gint64 allowed_us = (SHORT_TIMEOUT_MS + DEADLINE_GRACE_MS) * G_TIME_SPAN_MILLISECOND;
	gint64 deadline_at;

	(void)data;
	if (!rest_of_read_would_show(f, allowed_us))
		return;
	g_object_set(f->config, "query-timeout-ms", (gint64)SHORT_TIMEOUT_MS, NULL);
	client = query_client_start(f);
	wait_audit_read_started();
	deadline_at = g_get_monotonic_time() + allowed_us;
	while (g_get_monotonic_time() < deadline_at)
		if (!g_main_context_iteration(NULL, FALSE))
			g_usleep(500);
	check_work_ended(f, "the query's work after its deadline, in processor time,", cpu_now_us());
}

/* --- Everybody else is answered ---------------------------------------------- */

static void
check_token_request_during_query(Fixture *f, const gchar *secret)
{
	g_autoptr(GSocketConnection) client = NULL;
	Exchange x;
	gint64 limit;

	client = query_client_start(f);
	wait_audit_read_started();
	exchange_start(f, &x, "GET", TOKEN_PATH, secret, NULL);

	/* Where it waits, looked at once the bound has passed. */
	limit = x.started_at + f->bound_us;
	while (0 == x.answered_at && g_get_monotonic_time() < limit)
		if (!g_main_context_iteration(NULL, FALSE))
			g_usleep(500);
	g_test_message("at the bound: answered %s, writer turn depth %d, requests waiting for the turn %u",
	               (0 != x.answered_at) ? "yes" : "no", venture_database_get_turn_depth(f->db),
	               venture_database_get_turn_waiters(f->db));
	exchange_wait(&x);
	check_within_bound(f, "a token request while the query ran", x.answered_at - x.started_at);
	exchange_clear(&x);
}

static void
test_unused_token_during_query(Fixture *f, gconstpointer data)
{
	(void)data;
	if (read_is_long_enough(f, READ_FACTOR * f->bound_us))
		check_token_request_during_query(f, f->unused_secret);
}

static void
test_used_token_during_query(Fixture *f, gconstpointer data)
{
	(void)data;
	if (!read_is_long_enough(f, READ_FACTOR * f->bound_us))
		return;
	(void)time_token_request(f, f->used_secret);
	check_token_request_during_query(f, f->used_secret);
}

/*
 * The same read of the audit log, by a route that does not hold the turn.
 * This case only says the token request does not wait for the read, so it
 * allows a READ_FACTOR-th of the read, not the tighter bound: sharing the
 * machine with the read costs it some.
 */
static void
test_unused_token_during_get(Fixture *f, gconstpointer data)
{
	Exchange list;
	Exchange x;

	(void)data;
	if (!read_is_long_enough(f, READ_FACTOR * f->bound_us))
		return;
	(void)time_token_request(f, f->query_secret);
	exchange_start(f, &list, "GET", "/api/v1/audit_entry?limit=1", f->query_secret, NULL);
	wait_audit_read_started();
	exchange_start(f, &x, "GET", TOKEN_PATH, f->unused_secret, NULL);
	exchange_wait(&x);
	g_test_message("the audit list was still being read: %s", (0 == list.answered_at) ? "yes" : "no");
	check_within(f->read_us / READ_FACTOR, "a token request while a GET read the audit log",
	             x.answered_at - x.started_at);
	exchange_wait(&list);
	exchange_clear(&list);
	exchange_clear(&x);
}

/* --- One entry asked for ---------------------------------------------------- */

static void
test_limit_reaches_the_database(Fixture *f, gconstpointer data)
{
	Exchange query;

	(void)data;
	g_atomic_int_set(&audit_reads_with_limit, 0);
	exchange_start(f, &query, "POST", "/api/v1/query", f->query_secret, ONE_BODY);
	exchange_wait(&query);
	g_assert_cmpint(g_atomic_int_get(&audit_reads), ==, g_atomic_int_get(&audit_reads_with_limit));
	g_test_message("reads of the audit log sent: %d, of them with a LIMIT: %d",
	               g_atomic_int_get(&audit_reads), g_atomic_int_get(&audit_reads_with_limit));
	check_within_bound(f, "\"fetch audit_entry | limit 1\"", query.answered_at - query.started_at);
	exchange_clear(&query);
}

int
main(int argc, char **argv)
{
	g_setenv("VENTURE_TEST_SESSION_SECRET", "query-abandoned-test-session-secret", TRUE);
	g_test_init(&argc, &argv, NULL);

#define ADD(path, func) \
	g_test_add(path, Fixture, NULL, fixture_setup, func, fixture_teardown)
	ADD("/query-abandoned/work-ends/client-leaves", test_work_ends_when_client_leaves);
	ADD("/query-abandoned/work-ends/deadline", test_work_ends_at_deadline);
	ADD("/query-abandoned/token-request/during-query", test_unused_token_during_query);
	ADD("/query-abandoned/token-request/during-query-token-used-this-minute", test_used_token_during_query);
	ADD("/query-abandoned/token-request/during-get-of-the-same-rows", test_unused_token_during_get);
	ADD("/query-abandoned/limit-reaches-the-database", test_limit_reaches_the_database);
#undef ADD

	return g_test_run();
}
