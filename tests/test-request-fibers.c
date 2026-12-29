/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * test-request-fibers.c - Every route answers on a fiber (VENTURE #98,
 * step 4a)
 *
 * The pipeline runs every route on a fiber of its own. A route whose
 * method writes, or a GET declared writing, holds the writer turn from
 * before its handler until its answer is built; any other GET takes it
 * statement by statement. A fiber that yields for anything but a
 * statement gives its turn back while it is away. These tests hold:
 *
 *   - a route of each kind -- GET read, GET declared writing, POST, a
 *     route added to the router directly, and a hosted request carrying
 *     a support capability -- runs on a fiber, and holds the turn or not
 *     as designed (the support one under its verified scope);
 *   - a writing route that yields parks its turn, so a plain stack can
 *     write meanwhile, and has it again when it resumes;
 *   - an error answer gives the turn back;
 *   - past server.max_request_fibers the server answers 503, Retry-After 1;
 *   - a GET that writes without being declared writing is reported by
 *     strict mode (ticket #140), and a declared one is not;
 *   - the error a handler answered with, and no other, becomes the page a
 *     browser is shown;
 *   - one placeholder answers one client, also when its answer was there
 *     before the pipeline ended.
 *
 * Each case asks from venture_web_later_set_test_hook(), which runs on the
 * request's fiber just before the handler.
 */
#include <venture.h>
#include <libsoup/soup.h>
#include <string.h>

#include "core/venture-fiber-private.h"
#include "db/venture-database-context-private.h"
#include "db/venture-database-test-private.h"
#include "web/venture-web-later-private.h"
#include "venture-test-accounting.h"
#include "venture-test-util.h"

#define HOSTED_ORIGIN "https://tenant.example.test"
#define HOSTED_HOST "tenant.example.test"

/* What the hook saw for the one path it watches. */
typedef struct
{
	VentureDatabase	*database;
	const gchar	*path;
	guint		 seen;
	gboolean	 on_fiber;
	gboolean	 turn;
	gint64		 support_organization;
	gboolean	 park;		/* yield once, until the test wakes it */
	VentureFiber	*parked;
	gboolean	 turn_after;	/* held again once woken */
} Probe;

static void
probe_hook(HtmxRequest *request, gpointer data)
{
	Probe *probe = data;

	if (NULL == probe->path || 0 != g_strcmp0(htmx_request_get_path(request), probe->path))
		return;
	probe->seen++;
	probe->on_fiber = (NULL != venture_fiber_current());
	probe->turn = venture_database_turn_is_mine(probe->database);
	probe->support_organization = venture_tenant_service_get_support_organization(
		venture_tenant_service_get(probe->database));
	if (probe->park)
	{
		probe->park = FALSE;
		probe->parked = venture_fiber_current();
		venture_fiber_yield();
		probe->parked = NULL;
		probe->turn_after = venture_database_turn_is_mine(probe->database);
	}
}

/* --- HTTP ---------------------------------------------------------------- */

typedef struct
{
	SoupMessage	*message;
	GBytes		*body;
	GError		*error;
	gboolean	 done;
} Call;

static void
call_done(GObject *source, GAsyncResult *result, gpointer data)
{
	Call *call = data;

	call->body = soup_session_send_and_read_finish(SOUP_SESSION(source), result, &call->error);
	call->done = TRUE;
}

/* Starts a request; headers are NULL-terminated name/value pairs. */
static Call *
call_start(SoupSession *session, const gchar *base, const gchar *method, const gchar *path,
	const gchar *content_type, const gchar *body, ...)
{
	Call *call = g_new0(Call, 1);
	g_autofree gchar *url = g_strconcat(base, path, NULL);
	const gchar *name;
	va_list args;

	call->message = soup_message_new(method, url);
	soup_message_set_flags(call->message, SOUP_MESSAGE_NO_REDIRECT);
	va_start(args, body);
	while (NULL != (name = va_arg(args, const gchar *)))
	{
		const gchar *value = va_arg(args, const gchar *);

		if (NULL != value)
			soup_message_headers_replace(soup_message_get_request_headers(call->message), name, value);
	}
	va_end(args);
	if (NULL != body)
	{
		g_autoptr(GBytes) bytes = g_bytes_new(body, strlen(body));

		soup_message_set_request_body_from_bytes(call->message, content_type, bytes);
	}
	soup_session_send_and_read_async(session, call->message, G_PRIORITY_DEFAULT, NULL, call_done, call);
	return call;
}

static void
call_wait(Call *call)
{
	gint64 deadline = g_get_monotonic_time() + 30 * G_TIME_SPAN_SECOND;

	while (!call->done && g_get_monotonic_time() < deadline)
		g_main_context_iteration(NULL, TRUE);
	g_assert_true(call->done);
	g_assert_no_error(call->error);
}

static guint
call_status(Call *call)
{
	return soup_message_get_status(call->message);
}

static void
call_free(Call *call)
{
	g_clear_object(&call->message);
	g_clear_pointer(&call->body, g_bytes_unref);
	g_clear_error(&call->error);
	g_free(call);
}

/* Runs the loop until @flag is set, or fails after 30 s. */
static void
iterate_until(gpointer *pointer)
{
	gint64 deadline = g_get_monotonic_time() + 30 * G_TIME_SPAN_SECOND;

	while (NULL == *pointer && g_get_monotonic_time() < deadline)
		g_main_context_iteration(NULL, TRUE);
	g_assert_nonnull(*pointer);
}

/* --- A plain server ------------------------------------------------------ */

typedef struct
{
	gchar			*directory;
	VentureConfig		*config;
	VentureDatabase		*database;
	VentureContext		*context;
	VentureWebServer	*server;
	SoupSession		*session;
	gchar			*bearer;
	Probe			 probe;
	VentureFiber		*tx_parked;	/* /fixture/tx-yield, suspended */
	gint64			 tx_company;
	HtmxResponse		*shared;	/* /fixture/shared-placeholder */
	guint			 shared_calls;
} Fixture;

/*
 * POST /fixture/tx-yield: a transaction open across a yield that is not a
 * statement -- what a provider call inside a transaction does. The turn
 * must stay with it until it commits.
 */
static HtmxResponse *
fixture_tx_yield_route(HtmxRequest *request, GHashTable *params, gpointer data)
{
	Fixture *f = data;
	g_autoptr(VentureEntity) company = g_object_new(VENTURE_TYPE_COMPANY, "name", "Inside the transaction", NULL);

	(void)request;
	(void)params;
	g_assert_true(venture_database_begin(f->database, NULL));
	g_assert_true(venture_database_save(f->database, company, NULL, NULL));
	f->tx_parked = venture_fiber_current();
	venture_fiber_yield();
	f->tx_parked = NULL;
	g_assert_true(venture_database_commit(f->database, NULL));
	f->tx_company = venture_entity_get_id(company);
	return htmx_response_new_with_content("committed");
}

/* A GET that writes: as /fixture/get-writes, not declared, its turn is
 * taken lazily at the save; as /fixture/get-writes-declared, declared like
 * the server's own in venture_web_writing_gets, before the handler
 * (ticket #140). */
static HtmxResponse *
fixture_get_writes_route(HtmxRequest *request, GHashTable *params, gpointer data)
{
	Fixture *f = data;
	g_autoptr(VentureEntity) company = g_object_new(VENTURE_TYPE_COMPANY, "name", "Lazily written", NULL);

	(void)request;
	(void)params;
	g_assert_true(venture_database_save(f->database, company, NULL, NULL));
	return htmx_response_new_with_content("written");
}

static HtmxResponse *
fixture_error_route(HtmxRequest *request, GHashTable *params, gpointer data)
{
	Fixture *f = data;
	g_autoptr(VentureEntity) company = g_object_new(VENTURE_TYPE_COMPANY, "name", "Rolled back", NULL);
	HtmxResponse *response;

	(void)request;
	(void)params;
	/* A write inside a transaction, then a failure: the route rolls back
	 * and answers an error, and the turn must still be given back. */
	g_assert_true(venture_database_begin(f->database, NULL));
	g_assert_true(venture_database_save(f->database, company, NULL, NULL));
	venture_database_rollback(f->database);
	response = htmx_response_new_with_content("refused");
	htmx_response_set_status(response, 422);
	return response;
}

/* Refuses an anonymous caller, with the API's error response. */
static HtmxResponse *
fixture_refusal_route(HtmxRequest *request, GHashTable *params, gpointer data)
{
	Fixture *f = data;

	(void)params;
	return venture_web_server_require_api(f->server, request, VENTURE_USER_ROLE_VIEWER);
}

/* Makes the same error response, and answers with something else. */
static HtmxResponse *
fixture_recovered_route(HtmxRequest *request, GHashTable *params, gpointer data)
{
	Fixture *f = data;
	g_autoptr(HtmxResponse) refusal = venture_web_server_require_api(f->server, request,
		VENTURE_USER_ROLE_VIEWER);

	(void)params;
	g_assert_nonnull(refusal);
	return htmx_response_new_with_content("recovered");
}

/* Gives every caller the one placeholder: what no route may do. */
static HtmxResponse *
fixture_shared_route(HtmxRequest *request, GHashTable *params, gpointer data)
{
	Fixture *f = data;

	(void)request;
	(void)params;
	f->shared_calls++;
	return g_object_ref(f->shared);
}

/* Answers with a placeholder that already has its answer: what a worker
 * leaves that finished before the pipeline did. */
static HtmxResponse *
fixture_answered_route(HtmxRequest *request, GHashTable *params, gpointer data)
{
	HtmxResponse *placeholder = htmx_response_new_deferred();
	g_autoptr(HtmxResponse) answer = htmx_response_new_with_content("answered early");

	(void)request;
	(void)params;
	(void)data;
	htmx_response_set_status(answer, 202);
	htmx_response_complete(placeholder, answer);
	return placeholder;
}

static void
fixture_setup(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *uri = NULL;
	g_autofree gchar *secret = NULL;
	g_autoptr(VentureEntity) owner = NULL;
	g_autoptr(VentureApiToken) token = venture_api_token_new();
	gint64 max_fibers = GPOINTER_TO_INT(data);

	f->directory = g_dir_make_tmp("venture-request-fibers-XXXXXX", NULL);
	uri = g_strdup_printf("sqlite://%s/venture.db", f->directory);
	f->config = venture_config_new();
	g_object_set(f->config, "state-dir", f->directory, "server-bind-address", "127.0.0.1",
		"server-port", (gint64)0, "server-read-workers", (gint64)2, NULL);
	if (max_fibers > 0)
		g_object_set(f->config, "server-max-request-fibers", max_fibers, NULL);
	f->database = venture_database_new(uri, &error);
	g_assert_no_error(error);
	g_assert_true(venture_database_migrate(f->database, venture_entity_registry_get_default(), &error));
	g_assert_no_error(error);
	f->context = venture_context_new(f->config, f->database);

	owner = g_object_new(VENTURE_TYPE_USER, "username", "owner", "active", TRUE,
		"role", VENTURE_USER_ROLE_OWNER, NULL);
	g_assert_true(venture_database_save(f->database, owner, NULL, NULL));
	g_object_set(token, "name", "fibers", "user-id", venture_entity_get_id(owner),
		"role", VENTURE_USER_ROLE_OWNER, NULL);
	secret = venture_api_token_generate(token);
	g_assert_true(venture_database_save(f->database, VENTURE_ENTITY(token), NULL, NULL));
	f->bearer = g_strconcat("Bearer ", secret, NULL);
	{
		g_autoptr(VentureEntity) company = g_object_new(VENTURE_TYPE_COMPANY, "name", "Fibered Ltd", NULL);

		g_assert_true(venture_database_save(f->database, company, NULL, NULL));
	}

	f->server = venture_web_server_new(f->context, &error);
	g_assert_no_error(error);
	venture_web_server_add_classified_route(f->server, HTMX_METHOD_POST, "/fixture/error",
		VENTURE_DATA_CLASS_TENANT, VENTURE_HOSTED_ROUTE_NONE, fixture_error_route, f);
	venture_web_server_add_classified_route(f->server, HTMX_METHOD_POST, "/fixture/tx-yield",
		VENTURE_DATA_CLASS_TENANT, VENTURE_HOSTED_ROUTE_NONE, fixture_tx_yield_route, f);
	venture_web_server_add_classified_route(f->server, HTMX_METHOD_GET, "/fixture/get-writes",
		VENTURE_DATA_CLASS_TENANT, VENTURE_HOSTED_ROUTE_NONE, fixture_get_writes_route, f);
	venture_web_later_declare_writing_get("/fixture/get-writes-declared");
	venture_web_server_add_classified_route(f->server, HTMX_METHOD_GET, "/fixture/get-writes-declared",
		VENTURE_DATA_CLASS_TENANT, VENTURE_HOSTED_ROUTE_NONE, fixture_get_writes_route, f);
	f->shared = htmx_response_new_deferred();
	venture_web_server_add_classified_route(f->server, HTMX_METHOD_GET, "/fixture/refusal",
		VENTURE_DATA_CLASS_TENANT, VENTURE_HOSTED_ROUTE_NONE, fixture_refusal_route, f);
	venture_web_server_add_classified_route(f->server, HTMX_METHOD_GET, "/fixture/recovered",
		VENTURE_DATA_CLASS_TENANT, VENTURE_HOSTED_ROUTE_NONE, fixture_recovered_route, f);
	venture_web_server_add_classified_route(f->server, HTMX_METHOD_GET, "/fixture/shared-placeholder",
		VENTURE_DATA_CLASS_TENANT, VENTURE_HOSTED_ROUTE_NONE, fixture_shared_route, f);
	venture_web_server_add_classified_route(f->server, HTMX_METHOD_GET, "/fixture/answered-placeholder",
		VENTURE_DATA_CLASS_TENANT, VENTURE_HOSTED_ROUTE_NONE, fixture_answered_route, f);
	g_assert_true(venture_web_server_start(f->server, &error));
	g_assert_no_error(error);
	f->session = soup_session_new_with_options("timeout", 30, NULL);
	f->probe.database = f->database;
	venture_web_later_set_test_hook(probe_hook, &f->probe);
}

static void
fixture_teardown(Fixture *f, gconstpointer data)
{
	(void)data;
	venture_web_later_set_test_hook(NULL, NULL);
	g_clear_object(&f->session);
	venture_web_server_stop(f->server);
	g_clear_object(&f->shared);
	g_clear_object(&f->server);
	g_clear_object(&f->context);
	g_clear_object(&f->database);
	g_clear_object(&f->config);
	g_free(f->bearer);
	venture_test_remove_tree(f->directory);
	g_free(f->directory);
}

/* One request, waited for; the probe watches @path. Returns the status. */
static guint
fixture_call(Fixture *f, const gchar *method, const gchar *path, const gchar *json)
{
	Call *call;
	guint status;

	f->probe.path = path;
	f->probe.seen = 0;
	call = call_start(f->session, venture_web_server_get_base_url(f->server), method, path,
		"application/json", json, "Authorization", f->bearer, NULL);
	call_wait(call);
	status = call_status(call);
	call_free(call);
	return status;
}

/*
 * Breaks if a GET is answered on the dispatch's own stack, or takes the
 * turn before it writes. The record list goes to a read worker from the
 * fiber, so the answer also proves a route's own placeholder is chained.
 */
static void
test_get_read(Fixture *f, gconstpointer data)
{
	(void)data;
	g_assert_cmpuint(fixture_call(f, "GET", "/api/v1/company", NULL), ==, 200);
	g_assert_cmpuint(f->probe.seen, ==, 1);
	g_assert_true(f->probe.on_fiber);
	g_assert_false(f->probe.turn);
	g_assert_cmpint(venture_database_get_turn_depth(f->database), ==, 0);
}

/* Breaks if the GET declared writing takes its turn lazily. */
static void
test_get_declared_writing(Fixture *f, gconstpointer data)
{
	(void)data;
	(void)fixture_call(f, "GET", "/pay/no-such-token/checkout", NULL);
	g_assert_cmpuint(f->probe.seen, ==, 1);
	g_assert_true(f->probe.on_fiber);
	g_assert_true(f->probe.turn);
	g_assert_cmpint(venture_database_get_turn_depth(f->database), ==, 0);
}

/*
 * Ticket #140. A GET that writes without being declared writing takes its
 * turn lazily: correct, but another writer's request can fall between its
 * reads and its first write. Strict mode reports it -- an UNDECLARED line
 * naming the route in the strict log (what make strict-check counts and
 * tools/db-strict-report.sh fails on), a g_critical() in critical mode --
 * and production does not. A GET declared writing that writes, and a GET
 * that only reads, are never reported. Breaks if the lazy path goes back
 * to a debug line only, or if a declared route is reported.
 */
static void
test_undeclared_writing_get(Fixture *f, gconstpointer data)
{
	g_autofree gchar *log = g_build_filename(f->directory, "strict.log", NULL);
	g_autofree gchar *text = NULL;
	guint reports;

	(void)data;
	g_assert_true(g_setenv("VENTURE_DB_STRICT_LOG", log, TRUE));

	/* Log mode: the undeclared GET is one line, naming its pattern. */
	venture_database_set_strict(VENTURE_DATABASE_STRICT_LOG);
	reports = venture_database_get_strict_reports();
	g_assert_cmpuint(fixture_call(f, "GET", "/fixture/get-writes", NULL), ==, 200);
	g_assert_cmpuint(venture_database_get_strict_reports(), ==, reports + 1);
	g_assert_true(g_file_get_contents(log, &text, NULL, NULL));
	g_assert_cmpstr(text, ==, "UNDECLARED\tGET /fixture/get-writes\n");

	/* The same write in a GET declared writing, which holds the turn
	 * from before its handler, and a GET that only reads. */
	g_assert_cmpuint(fixture_call(f, "GET", "/fixture/get-writes-declared", NULL), ==, 200);
	g_assert_cmpuint(f->probe.seen, ==, 1);
	g_assert_true(f->probe.turn);
	g_assert_cmpuint(fixture_call(f, "GET", "/api/v1/company", NULL), ==, 200);
	g_assert_cmpuint(venture_database_get_strict_reports(), ==, reports + 1);
	g_clear_pointer(&text, g_free);
	g_assert_true(g_file_get_contents(log, &text, NULL, NULL));
	g_assert_cmpstr(text, ==, "UNDECLARED\tGET /fixture/get-writes\n");

	/* Critical mode: fatal in a test, so expected here. */
	venture_database_set_strict(VENTURE_DATABASE_STRICT_CRITICAL);
	g_test_expect_message("Venture", G_LOG_LEVEL_CRITICAL,
		"GET /fixture/get-writes wrote without being declared writing*");
	g_assert_cmpuint(fixture_call(f, "GET", "/fixture/get-writes", NULL), ==, 200);
	g_test_assert_expected_messages();
	g_assert_cmpuint(venture_database_get_strict_reports(), ==, reports + 2);

	/* Production: the write still succeeds, and nothing is reported. */
	venture_database_set_strict(VENTURE_DATABASE_STRICT_OFF);
	g_assert_cmpuint(fixture_call(f, "GET", "/fixture/get-writes", NULL), ==, 200);
	g_assert_cmpuint(venture_database_get_strict_reports(), ==, reports + 2);
	g_unsetenv("VENTURE_DB_STRICT_LOG");
}

/* Breaks if a POST runs without the turn, or keeps it after answering. */
static void
test_post(Fixture *f, gconstpointer data)
{
	(void)data;
	g_assert_cmpuint(fixture_call(f, "POST", "/api/v1/company", "{\"name\":\"Posted Ltd\"}"), ==, 201);
	g_assert_cmpuint(f->probe.seen, ==, 1);
	g_assert_true(f->probe.on_fiber);
	g_assert_true(f->probe.turn);
	g_assert_cmpint(venture_database_get_turn_depth(f->database), ==, 0);
}

/*
 * Breaks if a route added to the router directly, rather than as a
 * classified route, escapes the fiber: POST /api/v1/deals/:id/move and
 * GET /deals are two of those.
 */
static void
test_table_route(Fixture *f, gconstpointer data)
{
	(void)data;
	(void)fixture_call(f, "POST", "/api/v1/deals/0/move", "{\"stage\":\"won\"}");
	g_assert_cmpuint(f->probe.seen, ==, 1);
	g_assert_true(f->probe.on_fiber);
	g_assert_true(f->probe.turn);
	(void)fixture_call(f, "GET", "/deals", NULL);
	g_assert_cmpuint(f->probe.seen, ==, 1);
	g_assert_true(f->probe.on_fiber);
	g_assert_false(f->probe.turn);
	g_assert_cmpint(venture_database_get_turn_depth(f->database), ==, 0);
}

/*
 * Breaks if the turn is not given back on an error path: a route that
 * wrote inside a transaction and answers an error, and a request the
 * record layer refuses. A plain-stack write after each must go through.
 */
static void
test_error_releases_turn(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) after = g_object_new(VENTURE_TYPE_COMPANY, "name", "After the error", NULL);

	(void)data;
	(void)fixture_call(f, "POST", "/fixture/error", "{}");
	g_assert_cmpuint(f->probe.seen, ==, 1);
	g_assert_true(f->probe.turn);
	g_assert_cmpint(venture_database_get_turn_depth(f->database), ==, 0);
	g_assert_cmpuint(fixture_call(f, "POST", "/api/v1/company", "{not json"), >=, 400);
	g_assert_cmpuint(f->probe.seen, ==, 1);
	g_assert_cmpint(venture_database_get_turn_depth(f->database), ==, 0);
	g_assert_false(venture_database_has_transaction(f->database));
	g_assert_true(venture_database_save(f->database, after, NULL, NULL));
}

/*
 * Breaks if a writing route keeps the turn while it is suspended: the
 * test's own stack (a plain stack, as a timer is) writes while the POST
 * is parked, which a held turn would refuse, and the POST has its turn
 * again when woken.
 */
static void
test_yield_parks_turn(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) meanwhile = g_object_new(VENTURE_TYPE_COMPANY, "name", "Written meanwhile", NULL);
	Call *call;

	(void)data;
	f->probe.path = "/api/v1/company";
	f->probe.park = TRUE;
	call = call_start(f->session, venture_web_server_get_base_url(f->server), "POST", "/api/v1/company",
		"application/json", "{\"name\":\"Parked Ltd\"}", "Authorization", f->bearer, NULL);
	iterate_until((gpointer *)&f->probe.parked);
	g_assert_true(f->probe.turn);
	g_assert_cmpint(venture_database_get_turn_depth(f->database), ==, 0);
	g_assert_true(venture_database_save(f->database, meanwhile, NULL, NULL));
	venture_fiber_wake(f->probe.parked);
	call_wait(call);
	g_assert_cmpuint(call_status(call), ==, 201);
	g_assert_true(f->probe.turn_after);
	g_assert_cmpint(venture_database_get_turn_depth(f->database), ==, 0);
	call_free(call);
}

/*
 * Breaks if a yield inside a transaction gives the turn back, or if a
 * second writer is refused rather than made to wait: fiber A begins,
 * writes and yields on something that is not a statement; fiber B's POST
 * queues for the turn and writes only once A has committed.
 */
static void
test_transaction_keeps_turn(Fixture *f, gconstpointer data)
{
	g_autoptr(JsonNode) created = NULL;
	Call *first;
	Call *second;
	gint64 deadline;
	gint64 second_id;
	gsize size = 0;
	const gchar *body;

	(void)data;
	first = call_start(f->session, venture_web_server_get_base_url(f->server), "POST", "/fixture/tx-yield",
		"application/json", "{}", "Authorization", f->bearer, NULL);
	iterate_until((gpointer *)&f->tx_parked);
	g_assert_cmpint(venture_database_get_turn_depth(f->database), >, 0);
	g_assert_false(venture_database_turn_is_mine(f->database));

	second = call_start(f->session, venture_web_server_get_base_url(f->server), "POST", "/api/v1/company",
		"application/json", "{\"name\":\"After the transaction\"}", "Authorization", f->bearer, NULL);
	deadline = g_get_monotonic_time() + 30 * G_TIME_SPAN_SECOND;
	while (0 == venture_database_get_turn_waiters(f->database) && g_get_monotonic_time() < deadline)
		g_main_context_iteration(NULL, TRUE);
	g_assert_cmpuint(venture_database_get_turn_waiters(f->database), ==, 1);
	/* It stays queued while A is away. */
	deadline = g_get_monotonic_time() + 200 * G_TIME_SPAN_MILLISECOND;
	while (g_get_monotonic_time() < deadline)
		g_main_context_iteration(NULL, FALSE);
	g_assert_false(second->done);
	g_assert_cmpuint(venture_database_get_turn_waiters(f->database), ==, 1);

	venture_fiber_wake(f->tx_parked);
	call_wait(first);
	call_wait(second);
	g_assert_cmpuint(call_status(first), ==, 200);
	g_assert_cmpuint(call_status(second), ==, 201);
	body = g_bytes_get_data(second->body, &size);
	{
		g_autofree gchar *text = g_strndup(body, size);

		created = venture_json_parse(text, NULL);
	}
	g_assert_nonnull(created);
	second_id = json_object_get_int_member(json_node_get_object(created), "id");
	/* B's row was written after A's commit, not inside A's transaction. */
	g_assert_cmpint(f->tx_company, >, 0);
	g_assert_cmpint(second_id, >, f->tx_company);
	g_assert_cmpint(venture_database_get_turn_depth(f->database), ==, 0);
	g_assert_cmpuint(venture_database_get_turn_waiters(f->database), ==, 0);
	call_free(first);
	call_free(second);
}

/*
 * Breaks if a request past server.max_request_fibers maps another stack
 * instead of answering 503 with Retry-After: 1. The cap is one; the first
 * request is held on its fiber while the second arrives.
 */
static void
test_fiber_cap(Fixture *f, gconstpointer data)
{
	Call *held;
	Call *refused;

	(void)data;
	f->probe.path = "/api/v1/company";
	f->probe.park = TRUE;
	held = call_start(f->session, venture_web_server_get_base_url(f->server), "POST", "/api/v1/company",
		"application/json", "{\"name\":\"Held Ltd\"}", "Authorization", f->bearer, NULL);
	iterate_until((gpointer *)&f->probe.parked);
	refused = call_start(f->session, venture_web_server_get_base_url(f->server), "GET", "/api/v1/health",
		NULL, NULL, NULL);
	call_wait(refused);
	g_assert_cmpuint(call_status(refused), ==, 503);
	g_assert_cmpstr(soup_message_headers_get_one(soup_message_get_response_headers(refused->message),
		"Retry-After"), ==, "1");
	venture_fiber_wake(f->probe.parked);
	call_wait(held);
	g_assert_cmpuint(call_status(held), ==, 201);
	call_free(refused);
	call_free(held);
	/* The slot is free again. */
	g_assert_cmpuint(fixture_call(f, "GET", "/api/v1/health", NULL), ==, 200);
}

/* An anonymous GET that accepts @accept; the body, and its status. */
static gchar *
fixture_get(Fixture *f, const gchar *path, const gchar *accept, guint *status)
{
	Call *call = call_start(f->session, venture_web_server_get_base_url(f->server), "GET", path,
		NULL, NULL, "Accept", accept, NULL);
	const gchar *bytes;
	gchar *text;
	gsize length;

	call_wait(call);
	*status = call_status(call);
	bytes = g_bytes_get_data(call->body, &length);
	text = g_strndup(NULL != bytes ? bytes : "", length);
	call_free(call);
	return text;
}

/*
 * The error a handler answered with reaches the end of the pipeline, where
 * a browser is given a page for it. Breaks if it is left on the handler's
 * response, which htmx-glib copies without it (a page of JSON), or if it is
 * taken when an error response is made instead of when it is the answer
 * (a page that worked is replaced by an error nobody met).
 */
static void
test_error_page(Fixture *f, gconstpointer data)
{
	g_autofree gchar *page = NULL, *json = NULL, *recovered = NULL, *again = NULL;
	guint status;

	(void)data;
	page = fixture_get(f, "/fixture/refusal", "text/html", &status);
	g_assert_cmpuint(status, ==, 401);
	g_assert_nonnull(strstr(page, "class=\"empty error-page\""));
	g_assert_null(strstr(page, "\"error\":"));
	json = fixture_get(f, "/fixture/refusal", "application/json", &status);
	g_assert_cmpuint(status, ==, 401);
	g_assert_nonnull(strstr(json, "\"message\""));
	g_assert_null(strstr(json, "error-page"));
	recovered = fixture_get(f, "/fixture/recovered", "text/html", &status);
	g_assert_cmpuint(status, ==, 200);
	g_assert_cmpstr(recovered, ==, "recovered");
	again = fixture_get(f, "/fixture/refusal", "text/html", &status);
	g_assert_cmpstr(again, ==, page);
}

/*
 * A placeholder a route returns belongs to the first client that gets it.
 * The second is told 500 at once; the first still gets the answer, and it
 * alone. Breaks if a request can be hung on another client's placeholder
 * and so be sent that client's answer.
 */
static void
test_shared_placeholder(Fixture *f, gconstpointer data)
{
	g_autoptr(HtmxResponse) answer = htmx_response_new_with_content("for the first client");
	Call *first, *second;
	gint64 deadline = g_get_monotonic_time() + 30 * G_TIME_SPAN_SECOND;

	(void)data;
	first = call_start(f->session, venture_web_server_get_base_url(f->server), "GET",
		"/fixture/shared-placeholder", NULL, NULL, NULL);
	while (0 == f->shared_calls && g_get_monotonic_time() < deadline)
		g_main_context_iteration(NULL, TRUE);
	g_assert_cmpuint(f->shared_calls, ==, 1);
	g_test_expect_message(NULL, G_LOG_LEVEL_CRITICAL, "a deferred response was used for a second request*");
	second = call_start(f->session, venture_web_server_get_base_url(f->server), "GET",
		"/fixture/shared-placeholder", NULL, NULL, NULL);
	call_wait(second);
	g_test_assert_expected_messages();
	g_assert_cmpuint(call_status(second), ==, 500);
	g_assert_false(first->done);
	htmx_response_complete(f->shared, answer);
	call_wait(first);
	g_assert_cmpuint(call_status(first), ==, 200);
	g_assert_cmpmem(g_bytes_get_data(first->body, NULL), g_bytes_get_size(first->body),
		"for the first client", strlen("for the first client"));
	call_free(second);
	call_free(first);
}

/*
 * A placeholder that was answered before the pipeline ended still gives
 * its client that answer. Breaks if the request is hung only on one that
 * is still open: a worker faster than the steps after the route would make
 * a 500 of its own success.
 */
static void
test_answered_placeholder(Fixture *f, gconstpointer data)
{
	g_autofree gchar *text = NULL;
	guint status;

	(void)data;
	text = fixture_get(f, "/fixture/answered-placeholder", "text/html", &status);
	g_assert_cmpuint(status, ==, 202);
	g_assert_cmpstr(text, ==, "answered early");
}

/* --- Hosted, with a support capability ----------------------------------- */

/*
 * Breaks if a request carrying a support capability is answered off a
 * fiber, or its fiber runs without the authority the preflight verified:
 * the hook sees the grant's organization as the support organization.
 */
static void
test_hosted_support(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureDatabase) database = venture_test_accounting_database(&error);
	g_autoptr(VentureConfig) config = venture_config_new();
	g_autoptr(VentureContext) context = NULL;
	g_autoptr(VentureWebServer) server = NULL;
	g_autoptr(VentureAuth) auth = NULL;
	g_autoptr(SoupSession) session = soup_session_new_with_options("timeout", 30, NULL);
	g_autoptr(VentureEntity) organization = g_object_new(VENTURE_TYPE_ORGANIZATION, "name", "Supported business", NULL);
	g_autoptr(VentureUser) operator_user = NULL;
	g_autoptr(VentureTenantSupportGrant) grant = NULL;
	g_autofree gchar *state_dir = g_dir_make_tmp("venture-request-fibers-hosted-XXXXXX", NULL);
	g_autofree gchar *capability = NULL;
	g_autofree gchar *session_cookie = NULL;
	g_autofree gchar *cookies = NULL;
	VentureTenantService *tenant;
	Probe probe = { NULL };
	Call *call;

	g_assert_no_error(error);
	g_assert_true(venture_database_migrate(database, venture_entity_registry_get_default(), &error));
	g_assert_no_error(error);
	g_object_set(config, "hosted-enabled", TRUE, "hosted-workspace-id", "5b1f2c7e-3a7d-4f6e-9c1a-2d4e8f0a6b13",
		"hosted-origin", HOSTED_ORIGIN, "security-password-iterations", (gint64)2000,
		"security-mfa-key-env", "VENTURE_TEST_TENANT_MFA_KEY",
		"state-dir", state_dir, "server-bind-address", "127.0.0.1", "server-port", (gint64)0, NULL);
	tenant = venture_tenant_service_get(database);
	g_assert_true(venture_tenant_service_configure(tenant, config, &error));
	g_assert_no_error(error);
	g_assert_true(venture_tenant_service_initialize(tenant, &error));
	g_assert_no_error(error);
	g_assert_true(venture_database_save(database, organization, NULL, &error));
	g_assert_no_error(error);
	g_assert_true(venture_tenant_service_bootstrap_admin(tenant, config, "administrator",
		"private-initial-password", FALSE, "Fixture bootstrap", &error));
	g_assert_no_error(error);
	context = venture_context_new(config, database);
	auth = venture_auth_new(context);

	/* The named operator: a person with a password, not a tenant member. */
	operator_user = VENTURE_USER(g_object_new(VENTURE_TYPE_USER, "username", "support-operator",
		"role", VENTURE_USER_ROLE_VIEWER, "active", TRUE, NULL));
	g_assert_true(venture_auth_set_password(auth, operator_user, "private-operator-password", &error));
	g_assert_no_error(error);
	{
		g_autoptr(VentureTenantMaintenance) maintenance = venture_tenant_service_enter_maintenance(tenant,
			"Provision named support identity", &error);

		g_assert_no_error(error);
		g_assert_true(venture_database_save(database, VENTURE_ENTITY(operator_user), NULL, &error));
		g_assert_no_error(error);
		g_assert_true(venture_tenant_maintenance_finish(maintenance, &error));
		g_assert_no_error(error);
	}
	grant = venture_tenant_service_create_support_grant(tenant, venture_entity_get_id(VENTURE_ENTITY(operator_user)),
		venture_entity_get_id(organization), FALSE, FALSE, FALSE, 3600, "Investigate on a fiber", &error);
	g_assert_no_error(error);
	g_assert_nonnull(grant);
	g_object_get(grant, "capability", &capability, NULL);

	server = venture_web_server_new(context, &error);
	g_assert_no_error(error);
	g_assert_true(venture_web_server_start(server, &error));
	g_assert_no_error(error);
	probe.database = database;
	venture_web_later_set_test_hook(probe_hook, &probe);

	/* Sign the operator in. */
	call = call_start(session, venture_web_server_get_base_url(server), "POST", "/login",
		"application/x-www-form-urlencoded", "username=support-operator&password=private-operator-password",
		"Host", HOSTED_HOST, NULL);
	call_wait(call);
	g_assert_cmpuint(call_status(call), ==, 302);
	{
		const gchar *set = soup_message_headers_get_one(soup_message_get_response_headers(call->message), "Set-Cookie");
		const gchar *end;

		g_assert_nonnull(set);
		end = strchr(set, ';');
		session_cookie = (NULL != end) ? g_strndup(set, (gsize)(end - set)) : g_strdup(set);
	}
	call_free(call);
	cookies = g_strdup_printf("%s; venture_support=%s", session_cookie, capability);

	/* A real support route: the record list, read under the grant. */
	probe.path = "/e/invoice";
	call = call_start(session, venture_web_server_get_base_url(server), "GET", "/e/invoice", NULL, NULL,
		"Host", HOSTED_HOST, "Cookie", cookies, "Accept", "text/html", NULL);
	call_wait(call);
	g_assert_cmpuint(call_status(call), ==, 200);
	g_assert_cmpuint(probe.seen, ==, 1);
	g_assert_true(probe.on_fiber);
	g_assert_false(probe.turn);
	g_assert_cmpint(probe.support_organization, ==, venture_entity_get_id(organization));
	call_free(call);
	/* Outside the request the support authority is gone again. */
	g_assert_cmpint(venture_tenant_service_get_support_organization(tenant), ==, 0);
	g_assert_cmpint(venture_database_get_turn_depth(database), ==, 0);

	venture_web_later_set_test_hook(NULL, NULL);
	venture_web_server_stop(server);
	g_clear_object(&server);
	g_clear_object(&auth);
	g_clear_object(&context);
	venture_test_accounting_database_cleanup(database);
	venture_test_remove_tree(state_dir);
}

int
main(int argc, char **argv)
{
	g_setenv("VENTURE_TEST_TENANT_MFA_KEY", "synthetic-tenant-factor-encryption-fixture", TRUE);
	g_test_init(&argc, &argv, NULL);
	g_test_add("/request-fibers/get-read", Fixture, NULL, fixture_setup, test_get_read, fixture_teardown);
	g_test_add("/request-fibers/get-declared-writing", Fixture, NULL, fixture_setup,
		test_get_declared_writing, fixture_teardown);
	g_test_add("/request-fibers/post", Fixture, NULL, fixture_setup, test_post, fixture_teardown);
	g_test_add("/request-fibers/undeclared-writing-get", Fixture, NULL, fixture_setup,
		test_undeclared_writing_get, fixture_teardown);
	g_test_add("/request-fibers/table-route", Fixture, NULL, fixture_setup, test_table_route, fixture_teardown);
	g_test_add("/request-fibers/error-releases-turn", Fixture, NULL, fixture_setup,
		test_error_releases_turn, fixture_teardown);
	g_test_add("/request-fibers/yield-parks-turn", Fixture, NULL, fixture_setup,
		test_yield_parks_turn, fixture_teardown);
	g_test_add("/request-fibers/transaction-keeps-turn", Fixture, NULL, fixture_setup,
		test_transaction_keeps_turn, fixture_teardown);
	g_test_add("/request-fibers/cap-answers-503", Fixture, GINT_TO_POINTER(1), fixture_setup,
		test_fiber_cap, fixture_teardown);
	g_test_add("/request-fibers/error-page", Fixture, NULL, fixture_setup, test_error_page, fixture_teardown);
	g_test_add("/request-fibers/shared-placeholder", Fixture, NULL, fixture_setup,
		test_shared_placeholder, fixture_teardown);
	g_test_add("/request-fibers/answered-placeholder", Fixture, NULL, fixture_setup,
		test_answered_placeholder, fixture_teardown);
	g_test_add_func("/request-fibers/hosted-support-capability", test_hosted_support);
	return g_test_run();
}
