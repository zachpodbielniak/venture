/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* A Stripe call that does not answer must hold up its own request and no
 * other. These send real HTTP requests, each from a thread of its own,
 * while the main thread runs the server. The fake provider holds a call
 * until the test releases it, so what is asserted is what was answered
 * while a call was held -- never how long anything took, which a loaded
 * build machine would make flaky. */

/* Runs the main loop until @done says so. A ticker keeps the loop waking
 * so a condition another thread changes is seen; the give-up is a hang
 * guard for a regression, not a measurement. */
static gboolean
keep_ticking(gpointer data)
{
	(void)data;
	return G_SOURCE_CONTINUE;
}

static void
run_until(gboolean (*done)(gpointer), gpointer data)
{
	gint64 give_up = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;
	guint ticker = g_timeout_add(20, keep_ticking, NULL);
	while (!done(data)) {
		g_assert_cmpint(g_get_monotonic_time(), <, give_up);
		g_main_context_iteration(NULL, TRUE);
	}
	g_source_remove(ticker);
}

/* --- The provider that waits for the test ---------------------------------- */

/* Holds the next @calls Stripe calls until each is released. */
static void
fake_hold(FakeTransport *transport, gint calls)
{
	g_mutex_lock(&transport->hold_lock);
	transport->holding = TRUE;
	transport->hold_limit = calls;
	transport->held = 0;
	transport->released = 0;
	g_mutex_unlock(&transport->hold_lock);
}

/* Lets the call that took @ticket answer. */
static void
fake_release(FakeTransport *transport, gint ticket)
{
	g_mutex_lock(&transport->hold_lock);
	transport->released |= 1u << ticket;
	g_cond_broadcast(&transport->hold_cond);
	g_mutex_unlock(&transport->hold_lock);
}

/* Lets every held call answer, and every later one pass. */
static void
fake_release_all(FakeTransport *transport)
{
	g_mutex_lock(&transport->hold_lock);
	transport->holding = FALSE;
	transport->hold_times_out = FALSE;
	g_cond_broadcast(&transport->hold_cond);
	g_mutex_unlock(&transport->hold_lock);
}

static gint
fake_held(FakeTransport *transport)
{
	gint held;
	g_mutex_lock(&transport->hold_lock);
	held = transport->held;
	g_mutex_unlock(&transport->hold_lock);
	return held;
}

typedef struct { FakeTransport *transport; gint calls; } HeldWait;

static gboolean
held_reached(gpointer data)
{
	HeldWait *wait = data;
	return fake_held(wait->transport) >= wait->calls;
}

/* Serves until @calls calls are being held. */
static void
fake_wait_held(FakeTransport *transport, gint calls)
{
	HeldWait wait = { transport, calls };
	run_until(held_reached, &wait);
}

/* --- Clients on threads of their own --------------------------------------- */

typedef struct {
	const gchar *method, *content_type, *body, *host, *origin, *auth;
	gchar *url;
	GCancellable *cancel;	/* set: the client may give up; a failure is expected */
	guint status;
	gchar *reply;
	gchar *location;	/* the answer's Location header, if any */
	gint done;
	GThread *thread;
} SlowCall;

static gpointer
slow_call_run(gpointer data)
{
	SlowCall *call = data;
	g_autoptr(SoupSession) session = soup_session_new_with_options("timeout", 60, NULL);
	g_autoptr(SoupMessage) message = soup_message_new(call->method, call->url);
	g_autoptr(GBytes) reply = NULL;
	g_autoptr(GError) error = NULL;
	SoupMessageHeaders *headers = soup_message_get_request_headers(message);
	soup_message_set_flags(message, SOUP_MESSAGE_NO_REDIRECT);
	if (call->host) soup_message_headers_replace(headers, "Host", call->host);
	if (call->origin) soup_message_headers_replace(headers, "Origin", call->origin);
	if (call->auth) soup_message_headers_replace(headers, "Authorization", call->auth);
	if (call->body) {
		g_autoptr(GBytes) payload = g_bytes_new(call->body, strlen(call->body));
		soup_message_set_request_body_from_bytes(message, call->content_type, payload);
	}
	reply = soup_session_send_and_read(session, message, call->cancel, &error);
	if (!call->cancel)
		g_assert_no_error(error);
	call->status = soup_message_get_status(message);
	call->location = g_strdup(soup_message_headers_get_one(soup_message_get_response_headers(message), "Location"));
	if (reply)
		call->reply = g_strndup(g_bytes_get_data(reply, NULL), g_bytes_get_size(reply));
	g_atomic_int_set(&call->done, 1);
	g_main_context_wakeup(NULL);
	return NULL;
}

static void
slow_call_start(SlowCall *call, VentureWebServer *server, const gchar *path)
{
	call->url = g_strconcat(venture_web_server_get_base_url(server), path, NULL);
	if (!call->method) call->method = call->body ? "POST" : "GET";
	call->thread = g_thread_new("slow-call", slow_call_run, call);
}

static gboolean
slow_call_answered(gpointer data)
{
	return g_atomic_int_get(&((SlowCall *)data)->done);
}

/* Serves until @call has its answer, then joins its thread. */
static void
slow_call_finish(SlowCall *call)
{
	run_until(slow_call_answered, call);
	g_thread_join(call->thread);
	call->thread = NULL;
	g_clear_pointer(&call->url, g_free);
}

static void
slow_call_clear(SlowCall *call)
{
	g_clear_pointer(&call->reply, g_free);
	g_clear_pointer(&call->location, g_free);
	g_clear_object(&call->cancel);
}

/* --- Two requests for one paying party ------------------------------------ */

/* The key the Stripe service holds for @invoice_id's paying party, in the
 * form stripe_party_hold() (src/stripe/venture-stripe-customers.inc)
 * makes it. A test that got it wrong waits until run_until() gives up. */
static gchar *
party_key(Fixture *f, gint64 invoice_id)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) invoice = venture_database_get(f->database, VENTURE_TYPE_INVOICE, invoice_id, &error);
	gint64 company_id = 0, contact_id = 0;
	g_assert_no_error(error);
	g_assert_nonnull(invoice);
	g_object_get(invoice, "company-id", &company_id, "contact-id", &contact_id, NULL);
	return g_strdup_printf("venture-stripe-party:%" G_GINT64_FORMAT ":%s:%" G_GINT64_FORMAT, f->organization_id,
		company_id ? "company" : "contact", company_id ? company_id : contact_id);
}

/* The second of two requests for one party has either answered -- it took
 * no hold, which is the bug -- or is queued behind the first one's. Either
 * is decided by what happened, not by how long anything took, so the test
 * that waits on this fails the same way every run when the fix is gone. */
typedef struct { SlowCall *second; const gchar *key; } HoldRace;

static gboolean
hold_race_settled(gpointer data)
{
	HoldRace *race = data;
	return g_atomic_int_get(&race->second->done) || venture_fiber_hold_waiting(race->key) >= 1;
}

/* Starts @second while the first request for its party is held on Stripe,
 * and serves until it is decided as above. */
static void
hold_race_start(SlowCall *second, VentureWebServer *server, const gchar *path, const gchar *key)
{
	HoldRace race;
	slow_call_start(second, server, path);
	race.second = second; race.key = key;
	run_until(hold_race_settled, &race);
}

/*
 * @method @path on @server waits on @transport's next call; a GET of
 * @probe sent while that call is held is answered 200 before the route is,
 * and the route, once the call is released, answers @expected.
 */
static void
assert_route_unblocked_by(VentureWebServer *server, FakeTransport *transport, const gchar *method,
	const gchar *path, const gchar *content_type, const gchar *body, const gchar *host,
	const gchar *origin, const gchar *auth, guint expected, const gchar *probe)
{
	SlowCall route = { 0 }, health = { 0 };
	route.method = method; route.content_type = content_type; route.body = body;
	route.host = host; route.origin = origin; route.auth = auth;
	health.host = host;
	fake_hold(transport, 1);
	slow_call_start(&route, server, path);
	/* A route that never reaches the provider fails here, not by hanging. */
	fake_wait_held(transport, 1);
	slow_call_start(&health, server, probe);
	slow_call_finish(&health);
	g_test_message("%s %s held on Stripe; GET %s answered %u meanwhile", method, path, probe, health.status);
	g_assert_cmpuint(health.status, ==, 200);
	g_assert_false(g_atomic_int_get(&route.done));
	fake_release_all(transport);
	slow_call_finish(&route);
	g_assert_cmpuint(route.status, ==, expected);
	slow_call_clear(&route);
	slow_call_clear(&health);
}

/* The same, probed with a health check. */
static void
assert_route_unblocked(VentureWebServer *server, FakeTransport *transport, const gchar *method,
	const gchar *path, const gchar *content_type, const gchar *body, const gchar *host,
	const gchar *origin, const gchar *auth, guint expected)
{
	assert_route_unblocked_by(server, transport, method, path, content_type, body, host, origin, auth,
		expected, "/api/v1/health");
}

/* A route whose answer the pipeline refuses: the route below suspends the
 * workspace before answering, so the hosted lifecycle check after it
 * refuses the request. Every request runs on its own fiber (VENTURE #98
 * step 4a), so venture_web_answer_later() runs the work inline, inside
 * the route, while the workspace is still active -- there is no work left
 * to start after the refusal. */
static guint later_refused_runs;
static gboolean later_refused_active;

static HtmxResponse *
later_refused_work(HtmxRequest *request, GHashTable *params, gpointer data)
{
	VentureWebServer *server = data;
	VentureTenantService *tenant = venture_tenant_service_get(
		venture_context_get_database(venture_web_server_get_context(server)));

	(void)request; (void)params;
	later_refused_runs++;
	later_refused_active = venture_tenant_service_check_operation(tenant, FALSE, NULL);
	return htmx_response_new_with_content("done");
}

static HtmxResponse *
later_refused_route(HtmxRequest *request, GHashTable *params, gpointer data)
{
	VentureWebServer *server = data;
	VentureTenantService *tenant = venture_tenant_service_get(
		venture_context_get_database(venture_web_server_get_context(server)));
	g_autoptr(GError) error = NULL;
	HtmxResponse *placeholder = venture_web_answer_later(server, request, params, later_refused_work);
	gboolean ok = venture_tenant_service_set_state_operator(tenant, "suspended", "Refused after the route", &error);
	g_assert_no_error(error); g_assert_true(ok);
	return placeholder;
}

static gboolean
no_fibers_beyond(gpointer data)
{
	return venture_fiber_count() <= GPOINTER_TO_UINT(data);
}

/* The client has its refusal, and the work ran once, inside the route,
 * before the workspace was suspended -- never after the refusal. */
static void
test_later_refused(Fixture *f, gconstpointer data)
{
	VentureTenantService *tenant = venture_tenant_service_get(f->database);
	g_autoptr(VentureWebServer) server = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *state_dir = NULL;
	SlowCall call = { 0 };
	guint fibers = venture_fiber_count();
	(void)data;
	g_object_set(f->config, "hosted-enabled", TRUE,
		"hosted-workspace-id", "8f062b79-1d2b-4d7f-99e5-bd3bf588e05a",
		"hosted-origin", "https://venture.example", NULL);
	g_assert_true(venture_tenant_service_configure(tenant, f->config, &error));
	g_assert_no_error(error);
	g_assert_true(venture_tenant_service_initialize(tenant, &error));
	g_assert_no_error(error);
	server = start_server(f, &state_dir);
	/* It suspends the workspace: a GET that writes, declared so (#140). */
	venture_web_later_declare_writing_get("/test/later-refused");
	venture_web_server_add_classified_route(server, HTMX_METHOD_GET, "/test/later-refused",
		VENTURE_DATA_CLASS_TENANT, VENTURE_HOSTED_ROUTE_NONE, later_refused_route, server);
	later_refused_runs = 0;
	later_refused_active = FALSE;
	call.host = "venture.example";
	slow_call_start(&call, server, "/test/later-refused");
	slow_call_finish(&call);
	/* The fiber is made with the placeholder; once it has ended, the work
	 * either ran or never will. */
	run_until(no_fibers_beyond, GUINT_TO_POINTER(fibers));
	g_test_message("refused after the route: %u; the route's work ran %u times", call.status, later_refused_runs);
	g_assert_cmpuint(call.status, ==, 403);
	g_assert_cmpuint(later_refused_runs, ==, 1);
	g_assert_true(later_refused_active);
	slow_call_clear(&call);
	venture_web_server_stop(server);
	venture_test_remove_tree(state_dir);
}
