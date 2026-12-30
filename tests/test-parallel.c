/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * test-parallel.c - Reads on read connections, pages on the render pool
 *
 * VENTURE #98 step 5 removed the read workers' gate. A read by a stack
 * that does not hold the writer turn is sent on a read-only connection,
 * on that connection's own thread, and a fiber yields while it runs; a
 * page of records is turned into JSON on the render pool
 * (venture-parallel.c) while the request's fiber yields again. These
 * tests hold what makes that safe and what makes it worth having:
 *
 *   - the render pool runs beside a busy main thread (there is no gate
 *     left to wait for) and its jobs run side by side;
 *   - an answer built on the read connections is byte for byte the
 *     answer built on the writer alone;
 *   - readers on different requests never see each other's records;
 *   - a read connection is read-only at the database, and the turn's
 *     holder reads through the writer, not a read connection.
 */
#include <venture.h>
#include <libsoup/soup.h>
#include <string.h>

#include "venture-test-util.h"
#include "venture-test-ready-database.h"

#define RENDEZVOUS (3)

/* --- The render pool ------------------------------------------------------ */

typedef struct
{
	GMutex	 lock;
	GCond	 cond;
	gint	 started;
	gint	 inside;
	gint	 max_inside;
	gint	 done;
	GThread	*done_thread;
	gboolean main_busy;	/* the main thread is running code */
	gboolean overlapped;	/* a job ran while it was */
	gboolean wait_for_company;
} PoolProbe;

static void
probe_job(gpointer data)
{
	PoolProbe *probe = data;
	gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;

	g_mutex_lock(&probe->lock);
	probe->started++;
	probe->inside++;
	probe->max_inside = MAX(probe->max_inside, probe->inside);
	if (probe->main_busy)
		probe->overlapped = TRUE;
	g_cond_broadcast(&probe->cond);
	/* Wait for company: run one at a time and this times out alone. */
	while (probe->wait_for_company && probe->max_inside < RENDEZVOUS)
		if (!g_cond_wait_until(&probe->cond, &probe->lock, deadline))
			break;
	probe->inside--;
	g_mutex_unlock(&probe->lock);
}

static void
probe_done(gpointer data)
{
	PoolProbe *probe = data;

	g_mutex_lock(&probe->lock);
	probe->done++;
	probe->done_thread = g_thread_self();
	g_mutex_unlock(&probe->lock);
}

static gint
probe_get(PoolProbe *probe, gint *field)
{
	gint value;

	g_mutex_lock(&probe->lock);
	value = *field;
	g_mutex_unlock(&probe->lock);
	return value;
}

static void
probe_iterate_until_done(PoolProbe *probe, gint jobs)
{
	gint64 deadline = g_get_monotonic_time() + 10 * G_TIME_SPAN_SECOND;

	while (probe_get(probe, &probe->done) < jobs && g_get_monotonic_time() < deadline)
		g_main_context_iteration(NULL, TRUE);
	g_assert_cmpint(probe_get(probe, &probe->done), ==, jobs);
}

/*
 * Breaks if the gate is back: the main thread works for a while without
 * iterating its loop, and the jobs queued meanwhile must start anyway.
 * Under the old gate none could until the main thread went idle. Their
 * done callbacks still wait for the main loop, and run on its thread.
 */
static void
test_pool_runs_beside_busy_main(void)
{
	PoolProbe probe;
	gint64 until;

	memset(&probe, 0, sizeof probe);
	g_mutex_init(&probe.lock);
	g_cond_init(&probe.cond);
	venture_parallel_install(2);

	g_mutex_lock(&probe.lock);
	probe.main_busy = TRUE;
	g_mutex_unlock(&probe.lock);
	venture_parallel_submit(probe_job, probe_done, &probe);
	venture_parallel_submit(probe_job, probe_done, &probe);
	until = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
	while (probe_get(&probe, &probe.started) < 2 && g_get_monotonic_time() < until)
		g_thread_yield();
	g_assert_cmpint(probe_get(&probe, &probe.started), ==, 2);
	/* Nothing dispatched them back yet: the loop has not run. */
	g_assert_cmpint(probe_get(&probe, &probe.done), ==, 0);
	g_mutex_lock(&probe.lock);
	probe.main_busy = FALSE;
	g_mutex_unlock(&probe.lock);

	probe_iterate_until_done(&probe, 2);
	g_assert_true(probe.overlapped);
	g_assert_true(probe.done_thread == g_thread_self());

	venture_parallel_uninstall();
	g_mutex_clear(&probe.lock);
	g_cond_clear(&probe.cond);
}

/* Breaks if jobs are serialised: none would ever see RENDEZVOUS of them
 * running at once. */
static void
test_pool_runs_jobs_together(void)
{
	PoolProbe probe;
	guint i;

	memset(&probe, 0, sizeof probe);
	g_mutex_init(&probe.lock);
	g_cond_init(&probe.cond);
	probe.wait_for_company = TRUE;
	venture_parallel_install(RENDEZVOUS);

	for (i = 0; i < RENDEZVOUS; i++)
		venture_parallel_submit(probe_job, probe_done, &probe);
	probe_iterate_until_done(&probe, RENDEZVOUS);
	g_assert_cmpint(probe.max_inside, ==, RENDEZVOUS);
	g_assert_cmpuint(venture_parallel_get_max_concurrent(), >=, RENDEZVOUS);

	venture_parallel_uninstall();
	g_mutex_clear(&probe.lock);
	g_cond_clear(&probe.cond);
}

/* Breaks if venture_parallel_run() on a plain stack does not run the work
 * in place: there is no loop to yield to, so it must not queue it. */
static void
run_marks(gpointer data)
{
	GThread **thread = data;

	*thread = g_thread_self();
}

static void
test_pool_run_in_place_on_plain_stack(void)
{
	GThread *ran = NULL;

	venture_parallel_install(2);
	venture_parallel_run(run_marks, &ran);
	g_assert_true(ran == g_thread_self());
	venture_parallel_uninstall();
}

/* --- Reads through a real server ----------------------------------------- */

typedef struct
{
	gchar			*directory;
	VentureConfig		*config;
	VentureDatabase		*database;
	VentureContext		*context;
	VentureWebServer	*server;
	gint64			 organizations[2];
	gchar			*owner_secret;
	gchar			*member_secret[2];	/* editor of one business each */
	gchar			*viewer_secret;		/* viewer: judged row by row */
	gint64			 viewer_user;
	gint64			 some_company;
} Fixture;

static gchar *
mint_token(VentureDatabase *db, gint64 user_id, VentureUserRole role)
{
	g_autoptr(VentureApiToken) token = venture_api_token_new();
	gchar *secret;

	g_object_set(token, "name", "parallel", "user-id", user_id, "role", role, NULL);
	secret = venture_api_token_generate(token);
	g_assert_true(venture_database_save(db, VENTURE_ENTITY(token), NULL, NULL));
	return secret;
}

static gint64
make_user(VentureDatabase *db, const gchar *name, VentureUserRole role)
{
	g_autoptr(VentureEntity) user = g_object_new(VENTURE_TYPE_USER, "username", name, "active", TRUE,
		"role", role, NULL);
	g_assert_true(venture_database_save(db, user, NULL, NULL));
	return venture_entity_get_id(user);
}

static void
make_member(VentureDatabase *db, gint64 user, gint64 organization, gint role)
{
	g_autoptr(VentureEntity) member = g_object_new(VENTURE_TYPE_ORGANIZATION_MEMBERSHIP, "user-id", user,
		"organization-id", organization, "active", TRUE, "role", role, NULL);
	g_assert_true(venture_database_save(db, member, NULL, NULL));
}

static void
fixture_build(Fixture *f, gint64 workers)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *uri = NULL;
	gint64 owner, editors[2];
	guint i, j;

	f->directory = g_dir_make_tmp("venture-parallel-XXXXXX", NULL);
	uri = g_strdup_printf("sqlite://%s/venture.db", f->directory);
	f->config = venture_config_new();
	g_object_set(f->config, "state-dir", f->directory, "server-bind-address", "127.0.0.1",
		"server-port", (gint64)0, "server-read-workers", workers, NULL);
	f->database = venture_database_new(uri, &error);
	g_assert_no_error(error);
	g_assert_true(venture_test_database_make_ready(f->database, &error));
	g_assert_no_error(error);
	f->context = venture_context_new(f->config, f->database);

	f->organizations[0] = venture_context_get_default_organization_id(f->context);
	{
		g_autoptr(VentureEntity) other = g_object_new(VENTURE_TYPE_ORGANIZATION, "name", "Second business",
			"slug", "second", NULL);
		g_assert_true(venture_database_save(f->database, other, NULL, NULL));
		f->organizations[1] = venture_entity_get_id(other);
	}

	owner = make_user(f->database, "owner", VENTURE_USER_ROLE_OWNER);
	f->owner_secret = mint_token(f->database, owner, VENTURE_USER_ROLE_OWNER);
	for (i = 0; i < 2; i++)
	{
		g_autofree gchar *name = g_strdup_printf("editor-%u", i);
		editors[i] = make_user(f->database, name, VENTURE_USER_ROLE_EDITOR);
		make_member(f->database, editors[i], f->organizations[i], VENTURE_ORGANIZATION_ROLE_EDITOR);
		f->member_secret[i] = mint_token(f->database, editors[i], VENTURE_USER_ROLE_EDITOR);
	}
	f->viewer_user = make_user(f->database, "viewer", VENTURE_USER_ROLE_VIEWER);
	make_member(f->database, f->viewer_user, f->organizations[0], VENTURE_ORGANIZATION_ROLE_VIEWER);
	f->viewer_secret = mint_token(f->database, f->viewer_user, VENTURE_USER_ROLE_VIEWER);

	/* Each business's customers are named after it, so a response can be
	 * checked for a row from the wrong one by its text alone. */
	for (i = 0; i < 2; i++)
		for (j = 0; j < 30; j++)
		{
			g_autofree gchar *name = g_strdup_printf("Customer of business %u number %u", i, j);
			g_autoptr(VentureEntity) company = g_object_new(VENTURE_TYPE_COMPANY, "name", name,
				"organization-id", f->organizations[i],
				"owner-user-id", (0 == i && 0 == j % 3) ? f->viewer_user : (gint64)0, NULL);
			g_assert_true(venture_database_save(f->database, company, NULL, NULL));
			f->some_company = venture_entity_get_id(company);
		}

	f->server = venture_web_server_new(f->context, &error);
	g_assert_no_error(error);
	g_assert_true(venture_web_server_start(f->server, &error));
	g_assert_no_error(error);
}

static void
fixture_free(Fixture *f)
{
	guint i;

	venture_web_server_stop(f->server);
	g_clear_object(&f->server);
	g_clear_object(&f->context);
	g_clear_object(&f->database);
	g_clear_object(&f->config);
	g_free(f->owner_secret);
	for (i = 0; i < 2; i++)
		g_free(f->member_secret[i]);
	g_free(f->viewer_secret);
	venture_test_remove_tree(f->directory);
	g_free(f->directory);
}

typedef struct
{
	SoupMessage	*message;
	GBytes		*body;
	GError		*error;
	gboolean	 done;
	guint		*outstanding;
} Call;

static void
call_done(GObject *source, GAsyncResult *result, gpointer data)
{
	Call *call = data;

	call->body = soup_session_send_and_read_finish(SOUP_SESSION(source), result, &call->error);
	call->done = TRUE;
	if (NULL != call->outstanding)
		(*call->outstanding)--;
}

static Call *
call_start(SoupSession *session, Fixture *f, const gchar *method, const gchar *path,
	const gchar *secret, const gchar *json, guint *outstanding)
{
	Call *call = g_new0(Call, 1);
	g_autofree gchar *url = g_strconcat(venture_web_server_get_base_url(f->server), path, NULL);
	g_autofree gchar *bearer = g_strconcat("Bearer ", secret, NULL);

	call->message = soup_message_new(method, url);
	call->outstanding = outstanding;
	soup_message_headers_replace(soup_message_get_request_headers(call->message), "Authorization", bearer);
	if (NULL != json)
	{
		g_autoptr(GBytes) bytes = g_bytes_new(json, strlen(json));
		soup_message_set_request_body_from_bytes(call->message, "application/json", bytes);
	}
	if (NULL != outstanding)
		(*outstanding)++;
	soup_session_send_and_read_async(session, call->message, G_PRIORITY_DEFAULT, NULL, call_done, call);
	return call;
}

static void
call_free(Call *call)
{
	g_clear_object(&call->message);
	g_clear_pointer(&call->body, g_bytes_unref);
	g_clear_error(&call->error);
	g_free(call);
}

static void
drain(guint *outstanding)
{
	gint64 deadline = g_get_monotonic_time() + 60 * G_TIME_SPAN_SECOND;

	while (*outstanding > 0 && g_get_monotonic_time() < deadline)
		g_main_context_iteration(NULL, TRUE);
	g_assert_cmpuint(*outstanding, ==, 0);
}

/* One GET, waited for; returns "STATUS BODY". */
static gchar *
fetch(Fixture *f, const gchar *path, const gchar *secret)
{
	g_autoptr(SoupSession) session = soup_session_new_with_options("timeout", 30, NULL);
	guint outstanding = 0;
	Call *call = call_start(session, f, "GET", path, secret, NULL, &outstanding);
	gchar *answer;
	gsize size = 0;
	const gchar *data;

	drain(&outstanding);
	g_assert_no_error(call->error);
	data = g_bytes_get_data(call->body, &size);
	answer = g_strdup_printf("%u %.*s", soup_message_get_status(call->message), (gint)size, data);
	call_free(call);
	return answer;
}

/*
 * Breaks if the read connections answer differently from the writer: the
 * same requests, by the same readers, against the same data, once with
 * read connections and the render pool and once without, must be the
 * same bytes. The viewer is judged
 * row by row (its role reads only what it owns), the owner by the SQL
 * shortcut; a single record, a missing one and a page past the end too.
 */
static void
test_reader_answers_match_writer(void)
{
	Fixture with;
	Fixture without;
	g_autofree gchar *record = NULL;
	const gchar *paths[] = {
		"/api/v1/company?limit=7&offset=3",
		"/api/v1/company?limit=50",
		"/api/v1/company?limit=5&offset=1000",
		"/api/v1/company/999999",
		NULL, /* the record, filled below */
	};
	guint p, r;

	memset(&with, 0, sizeof with);
	memset(&without, 0, sizeof without);
	fixture_build(&with, 4);
	g_assert_true(venture_database_has_parallel_reads(with.database));
	record = g_strdup_printf("/api/v1/company/%" G_GINT64_FORMAT, with.some_company);
	paths[4] = record;
	{
		guint64 before = venture_parallel_get_jobs_run();
		g_autofree gchar *probe = fetch(&with, paths[0], with.owner_secret);
		g_assert_cmpuint(venture_parallel_get_jobs_run(), >, before);
	}

	fixture_build(&without, 0);
	g_assert_false(venture_database_has_parallel_reads(without.database));

	for (p = 0; p < G_N_ELEMENTS(paths); p++)
	{
		const gchar *secrets_with[] = { with.owner_secret, with.viewer_secret, with.member_secret[1] };
		const gchar *secrets_without[] = { without.owner_secret, without.viewer_secret, without.member_secret[1] };

		for (r = 0; r < G_N_ELEMENTS(secrets_with); r++)
		{
			g_autofree gchar *a = fetch(&with, paths[p], secrets_with[r]);
			g_autofree gchar *b = fetch(&without, paths[p], secrets_without[r]);
			g_autofree gchar *a_masked = NULL;
			g_autofree gchar *b_masked = NULL;
			g_autoptr(GRegex) stamps = g_regex_new("\"(uuid|created_at|updated_at)\" : \"[^\"]*\"", 0, 0, NULL);

			/* Two databases: the identities and stamps differ, nothing else. */
			a_masked = g_regex_replace_literal(stamps, a, -1, 0, "\"-\" : \"-\"", 0, NULL);
			b_masked = g_regex_replace_literal(stamps, b, -1, 0, "\"-\" : \"-\"", 0, NULL);
			g_assert_cmpstr(a_masked, ==, b_masked);
		}
	}

	fixture_free(&without);
	fixture_free(&with);
}

/*
 * Breaks if one worker's reader leaks into another's. Two editors of two
 * businesses list customers concurrently, many times over, each asking
 * both for their own business and for the other's. Their own must hold
 * exactly their thirty rows; the other's must be empty -- the access
 * policy refuses every row -- unless a thread judged as somebody else,
 * which is what a shared actor or list cache between threads would do.
 */
static void
test_readers_never_cross(void)
{
	Fixture f;
	g_autoptr(SoupSession) session = soup_session_new_with_options("timeout", 60, "max-conns-per-host", 32, NULL);
	g_autoptr(GPtrArray) calls = g_ptr_array_new_with_free_func((GDestroyNotify)call_free);
	guint outstanding = 0;
	guint i;

	memset(&f, 0, sizeof f);
	fixture_build(&f, 4);
	for (i = 0; i < 200; i++)
	{
		guint reader = i % 2;
		guint asked = (0 == (i / 2) % 2) ? reader : 1 - reader;
		g_autofree gchar *path = g_strdup_printf("/api/v1/company?limit=40&organization_id=%" G_GINT64_FORMAT,
			f.organizations[asked]);

		g_ptr_array_add(calls, call_start(session, &f, "GET", path, f.member_secret[reader], NULL, &outstanding));
	}
	drain(&outstanding);

	for (i = 0; i < calls->len; i++)
	{
		Call *call = g_ptr_array_index(calls, i);
		guint reader = i % 2;
		gboolean own = (0 == (i / 2) % 2);
		gsize size = 0;
		const gchar *data;
		g_autofree gchar *text = NULL;
		g_autofree gchar *foreign = g_strdup_printf("business %u ", 1 - reader);

		g_assert_no_error(call->error);
		data = g_bytes_get_data(call->body, &size);
		text = g_strndup(data, size);
		if (200 != soup_message_get_status(call->message) ||
		    NULL != strstr(text, foreign) ||
		    NULL == strstr(text, own ? "\"total\" : 30" : "\"total\" : 0"))
			g_error("request %u (editor of business %u, %s): %u %.300s", i, reader,
			        own ? "own business" : "the other business",
			        soup_message_get_status(call->message), text);
	}
	fixture_free(&f);
}

/*
 * Breaks if reads and writes interfere: writes (on the main thread) and
 * list reads (on workers) are sent together, every one must succeed, and
 * afterwards the total must count every write.
 */
static void
test_reads_beside_writes(void)
{
	Fixture f;
	g_autoptr(SoupSession) session = soup_session_new_with_options("timeout", 60, "max-conns-per-host", 32, NULL);
	g_autoptr(GPtrArray) calls = g_ptr_array_new_with_free_func((GDestroyNotify)call_free);
	g_autofree gchar *after = NULL;
	guint outstanding = 0;
	guint i;

	memset(&f, 0, sizeof f);
	fixture_build(&f, 4);
	for (i = 0; i < 120; i++)
	{
		if (0 == i % 3)
			g_ptr_array_add(calls, call_start(session, &f, "POST", "/api/v1/company", f.owner_secret,
				"{\"name\":\"Written during reads\"}", &outstanding));
		else
			g_ptr_array_add(calls, call_start(session, &f, "GET", "/api/v1/company?limit=25",
				f.owner_secret, NULL, &outstanding));
	}
	drain(&outstanding);
	for (i = 0; i < calls->len; i++)
	{
		Call *call = g_ptr_array_index(calls, i);
		g_assert_no_error(call->error);
		g_assert_cmpuint(soup_message_get_status(call->message), ==, (0 == i % 3) ? 201 : 200);
	}

	after = fetch(&f, "/api/v1/company?limit=1&search=Written", f.owner_secret);
	g_assert_nonnull(strstr(after, "\"total\" : 40"));
	fixture_free(&f);
}

/* What `PRAGMA query_only` says on whichever connection a read reaches:
 * 1 on a read connection, 0 on the writer. */
static gint64
query_only_here(VentureDatabase *db)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(OrmResult) result = NULL;

	result = venture_database_query_raw(db, "SELECT query_only FROM pragma_query_only", NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(result);
	g_assert_true(orm_result_next(result));
	return orm_row_get_integer(orm_result_get_row(result), 0);
}

/*
 * Breaks if a read without the turn reaches the writer, if a read
 * connection can write, or if the turn's holder reads anywhere but the
 * writer (it would not see its own uncommitted rows). A plain stack with
 * no turn reads on a read connection, which the database itself keeps
 * read-only; under a held turn the same read is the writer's.
 */
static void
test_read_connection_is_read_only(void)
{
	Fixture f;
	g_autofree gchar *after = NULL;

	memset(&f, 0, sizeof f);
	fixture_build(&f, 2);
	g_assert_cmpint(query_only_here(f.database), ==, 1);
	{
		g_autoptr(VentureDatabaseTurn) turn = venture_database_lock_scope(f.database);

		g_assert_nonnull(turn);
		g_assert_cmpint(query_only_here(f.database), ==, 0);
	}
	g_assert_cmpint(query_only_here(f.database), ==, 1);

	/* A write never routes to a read connection: it keeps the writer. */
	{
		g_autoptr(GError) error = NULL;

		g_assert_true(venture_database_execute(f.database,
			"UPDATE companies SET name = name WHERE 1 = 0", NULL, &error));
		g_assert_no_error(error);
	}
	after = fetch(&f, "/api/v1/company?limit=1", f.owner_secret);
	/* The default business's thirty, all still there. */
	g_assert_nonnull(strstr(after, "\"total\" : 30"));
	fixture_free(&f);
}

/* --- A request waiting in place holds nobody else (ticket #98) ----------- */

/*
 * A push's run held open on the feeds worker: its commit hook waits for
 * the test to let it go, so a ?wait=1 request is waiting for as long as
 * the test likes. The hook tells the main loop when the run has reached
 * it -- by a source, as anything off the main thread must.
 */
typedef struct
{
	GMutex		 lock;
	GCond		 cond;
	gboolean	 entered;
	gboolean	 released;
	Fixture		*fixture;
	SoupSession	*session;
	SoupMessage	*get;
	gint64		 get_started;
	guint		 get_deadline;	/* the source, until it fires */
	gint64		 get_took;	/* -1 until it answers */
	guint		 get_status;
	SoupMessage	*push;
	GBytes		*push_body;
	gboolean	 push_done;
} HeldPush;

static void
held_push_release(HeldPush *held)
{
	g_mutex_lock(&held->lock);
	held->released = TRUE;
	g_cond_broadcast(&held->cond);
	g_mutex_unlock(&held->lock);
}

static void
held_push_get_done(GObject *source, GAsyncResult *result, gpointer data)
{
	HeldPush *held = data;
	g_autoptr(GBytes) body = soup_session_send_and_read_finish(SOUP_SESSION(source), result, NULL);

	held->get_took = g_get_monotonic_time() - held->get_started;
	held->get_status = soup_message_get_status(held->get);
	/* Answered: the run may finish now. */
	held_push_release(held);
}

/* The record GET's second is up: let the run go, so a base that holds the
 * GET behind the push still ends, and the GET's time says what happened. */
static gboolean
held_push_get_deadline(gpointer data)
{
	HeldPush *held = data;

	held->get_deadline = 0;
	held_push_release(held);
	return G_SOURCE_REMOVE;
}

/* On the main loop, once the run is held: a record GET, timed. */
static gboolean
held_push_start_get(gpointer data)
{
	HeldPush *held = data;
	g_autofree gchar *path = g_strdup_printf("/api/v1/company/%" G_GINT64_FORMAT, held->fixture->some_company);
	g_autofree gchar *url = g_strconcat(venture_web_server_get_base_url(held->fixture->server), path, NULL);
	g_autofree gchar *bearer = g_strconcat("Bearer ", held->fixture->owner_secret, NULL);

	held->get = soup_message_new("GET", url);
	soup_message_headers_replace(soup_message_get_request_headers(held->get), "Authorization", bearer);
	held->get_started = g_get_monotonic_time();
	soup_session_send_and_read_async(held->session, held->get, G_PRIORITY_DEFAULT, NULL,
		held_push_get_done, held);
	held->get_deadline = g_timeout_add(1000, held_push_get_deadline, held);
	return G_SOURCE_REMOVE;
}

/* The feeds worker, after a unit of the push is committed: hold here. */
static void
held_push_commit(VentureSeriesStore *store, VentureFeedSource *source, gconstpointer frozen,
	VentureFeedRun *run, gpointer data)
{
	HeldPush *held = data;
	gint64 end = g_get_monotonic_time() + 30 * G_TIME_SPAN_SECOND;
	GSource *later;

	(void)store;
	(void)source;
	(void)frozen;
	(void)run;

	g_mutex_lock(&held->lock);
	if (held->entered)
	{
		g_mutex_unlock(&held->lock);
		return;
	}
	held->entered = TRUE;
	g_mutex_unlock(&held->lock);

	later = g_idle_source_new();
	g_source_set_callback(later, held_push_start_get, held, NULL);
	g_source_attach(later, g_main_context_default());
	g_source_unref(later);

	g_mutex_lock(&held->lock);
	while (!held->released)
		if (!g_cond_wait_until(&held->cond, &held->lock, end))
			break;
	g_mutex_unlock(&held->lock);
}

static void
held_push_done(GObject *source, GAsyncResult *result, gpointer data)
{
	HeldPush *held = data;

	held->push_body = soup_session_send_and_read_finish(SOUP_SESSION(source), result, NULL);
	held->push_done = TRUE;
}

/*
 * Breaks if a request waiting for something -- a push's run, with ?wait=1
 * -- holds the server: while the run is held open on the feeds worker, a
 * record GET by another client must still be answered within a second.
 * Once the wait was a nested main loop inside the push's handler; the
 * read workers' gate opens only from the outermost loop, so every record
 * read waited for the whole push (ticket #98: tsmctl pushing every half
 * hour, nginx answering 504 for a minute at a time). The push itself must
 * still be answered with its run, as tsmctl expects.
 */
static void
test_push_wait_leaves_reads_free(void)
{
	Fixture f;
	HeldPush held;
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) source = NULL;
	g_autoptr(GBytes) lines = NULL;
	g_autofree gchar *url = NULL;
	g_autofree gchar *bearer = NULL;
	g_autofree gchar *answer = NULL;
	gint64 deadline;
	static const gchar body[] = "{\"type\":\"account\",\"key\":\"held\",\"kind\":\"character\"}\n";

	memset(&f, 0, sizeof f);
	memset(&held, 0, sizeof held);
	fixture_build(&f, 2);
	g_assert_true(venture_database_has_parallel_reads(f.database));
	g_object_set(f.config, "feeds-enabled", TRUE, NULL);
	g_assert_true(venture_database_migrate(f.database, venture_entity_registry_get_default(), &error));
	g_assert_no_error(error);

	g_mutex_init(&held.lock);
	g_cond_init(&held.cond);
	held.fixture = &f;
	held.get_took = -1;
	held.session = soup_session_new_with_options("timeout", 60, NULL);
	g_assert_true(venture_feeds_add_hook(f.context, "held-open", NULL, held_push_commit, NULL,
		&held, NULL));

	source = VENTURE_ENTITY(venture_data_source_new());
	venture_entity_set_organization_id(source, f.organizations[0]);
	g_object_set(source, "name", "Held", "provider", "push", "currency", "USD", NULL);
	g_assert_true(venture_database_save(f.database, source, NULL, &error));
	g_assert_no_error(error);

	/* The push, waited on; it answers only after the GET has its chance. */
	url = g_strdup_printf("%s/api/v1/feeds/%" G_GINT64_FORMAT "/push?wait=1",
		venture_web_server_get_base_url(f.server), venture_entity_get_id(source));
	bearer = g_strconcat("Bearer ", f.owner_secret, NULL);
	held.push = soup_message_new("POST", url);
	soup_message_headers_replace(soup_message_get_request_headers(held.push), "Authorization", bearer);
	lines = g_bytes_new_static(body, strlen(body));
	soup_message_set_request_body_from_bytes(held.push, "application/x-ndjson", lines);
	soup_session_send_and_read_async(held.session, held.push, G_PRIORITY_DEFAULT, NULL, held_push_done, &held);

	deadline = g_get_monotonic_time() + 60 * G_TIME_SPAN_SECOND;
	while ((!held.push_done || held.get_took < 0) && g_get_monotonic_time() < deadline)
		g_main_context_iteration(NULL, TRUE);

	g_assert_true(held.entered);
	g_assert_true(held.push_done);
	g_assert_cmpint(held.get_took, >=, 0);
	g_assert_cmpuint(held.get_status, ==, 200);
	g_test_message("record GET answered in %" G_GINT64_FORMAT " ms with the push held",
		held.get_took / 1000);
	if (held.get_took >= G_USEC_PER_SEC)
		g_error("a record GET took %" G_GINT64_FORMAT " ms while a push waited (?wait=1): "
		        "the wait is holding the server", held.get_took / 1000);

	/* And the push is answered with its run, as tsmctl expects. */
	g_assert_cmpuint(soup_message_get_status(held.push), ==, 200);
	answer = g_strndup(g_bytes_get_data(held.push_body, NULL), g_bytes_get_size(held.push_body));
	g_assert_nonnull(strstr(answer, "\"finished\""));
	g_assert_nonnull(strstr(answer, "\"trigger\" : \"push\""));

	g_clear_handle_id(&held.get_deadline, g_source_remove);
	g_clear_object(&held.get);
	g_clear_object(&held.push);
	g_clear_pointer(&held.push_body, g_bytes_unref);
	g_clear_object(&held.session);
	fixture_free(&f);
	g_mutex_clear(&held.lock);
	g_cond_clear(&held.cond);
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/parallel/pool-runs-beside-busy-main", test_pool_runs_beside_busy_main);
	g_test_add_func("/parallel/pool-runs-jobs-together", test_pool_runs_jobs_together);
	g_test_add_func("/parallel/pool-run-in-place-on-plain-stack", test_pool_run_in_place_on_plain_stack);
	g_test_add_func("/parallel/reader-answers-match-writer", test_reader_answers_match_writer);
	g_test_add_func("/parallel/readers-never-cross", test_readers_never_cross);
	g_test_add_func("/parallel/reads-beside-writes", test_reads_beside_writes);
	g_test_add_func("/parallel/read-connection-is-read-only", test_read_connection_is_read_only);
	g_test_add_func("/parallel/push-wait-leaves-reads-free", test_push_wait_leaves_reads_free);

	return g_test_run();
}
