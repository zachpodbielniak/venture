/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * Every request is answered from a fiber of the main loop rather than
 * inside the dispatch that read it (VENTURE #98, step 4a).
 *
 * libsoup reads a new connection's request, and htmx-glib runs its
 * middleware and route, inside the listener's own source. GLib does not
 * dispatch a source again while it is still dispatching, so a request that
 * waits there leaves every connection not yet accepted waiting with it.
 * And a wait in a nested main loop ends only after every wait that
 * started inside it.
 *
 * So VENTURE's own pipeline -- the hosted preflight and its support scope,
 * workspace admission, the organization-access scope, the MFA gate, the
 * route, the hosted lifecycle check and the 404 -- is not run in the
 * dispatch at all. venture_web_not_found_middleware() answers there with a
 * placeholder (venture_web_later_pipeline()) and the pipeline runs from a
 * source a moment later, as a fiber (core/venture-fiber.c): still on the
 * main thread, with the database and every handler where they belong, but
 * on a stack of its own. Every database call the request makes, the
 * authentication's included, is made from that stack. When anything in
 * it waits on a provider it yields, the loop goes on serving everybody,
 * and the fiber is woken when its own answer arrives.
 *
 * Between turns the fiber's access state, tenant request scope (and with
 * it a support capability's verified scope) and maintenance depth are its
 * own (venture_web_later_swap()), and the stall watchdog names it while,
 * and only while, it runs.
 *
 * The writer turn. Every route is registered through venture_web_route_add().
 * Its trampoline runs on the fiber: a route whose method writes -- anything
 * but GET and HEAD -- takes one level of the turn eagerly, before its
 * handler, and so does a GET declared writing (venture_web_writing_gets);
 * every other GET takes it lazily, statement by statement. The level is
 * given back at the end of the fiber, after the response is built and
 * before it is written, on every path. While the fiber is suspended for
 * anything but a statement, with no transaction open, the database parks
 * its turn (db_park_turns() in venture-database.c).
 */

#include "core/venture-fiber-private.h"
#include "db/venture-database-context-private.h"
#include "web/venture-web-later-private.h"

/*
 * GET routes that write, declared so they take the turn eagerly like a
 * POST: a lazy turn would open a window between the route's reads and
 * its first write that a request on the same records could fall into
 * (docs/architecture.org, "Risks and open questions", 7). Found by
 * reading the GET handlers that save, and by a full test run that logged
 * every GET whose stack took the turn to write
 * (venture_database_stack_writes() across the route); a GET that writes
 * without being here is logged at debug level each time it does, and
 * reported by strict mode (venture_database_strict_undeclared_write():
 * fatal in a test that sets it, a failure of make strict-check).
 */
static const gchar *const venture_web_writing_gets[] = {
	"/pay/:token/checkout",		/* creates or reuses a Stripe Checkout and stores it */
	"/mail/oauth/callback",		/* stores the provider's tokens on the mail account */
	"/auth/oidc/callback",		/* links the identity, signs in */
	"/auth/hosted/callback",	/* links the hosted identity, signs in */
	"/books-import/quickbooks/callback",	/* reads QuickBooks, makes a preview batch */
	"/account/mfa/enrol",		/* stores a pending enrolment */
	"/api/v1/account-authority",
	"/api/v1/calendar",
	"/api/v1/reports/:name",	/* a report run is recorded */
	"/reports/:name",
	"/api/v1/budget_reports",
	"/budgets",
	"/books/year-end-pack.zip",
	"/api/v1/lightsite/billing/:organization_id/made-back",
	"/pub/form/:token/resume/:capability",
	"/pub/form/:token/confirm/:capability",
	"/t/o/:token",			/* sequence tracking: an open */
	"/t/c/:token/:n",		/* sequence tracking: a click */
	"/marketing/t/o/:token",
	"/marketing/t/c/:token/:n",
	"/tickets",
	"/worklist",
	"/inbox",
	"/setup",
	"/e/:type/:id",			/* a record page may refresh the record (a goal's progress) */
	NULL
};

typedef struct
{
	VentureWebServer	*server;	/* not a reference: the router dies with it */
	HtmxRouteCallback	 callback;
	gpointer		 user_data;
	gchar			*pattern;
	HtmxMethod		 method;
	gboolean		 writing;	/* takes the turn eagerly */
} VentureWebRoute;

static void
venture_web_route_free(gpointer data)
{
	VentureWebRoute *route = data;

	g_free(route->pattern);
	g_free(route);
}

typedef struct
{
	VentureWebServer		*server;
	HtmxRequest			*request;
	HtmxResponse			*deferred;
	HtmxResponse			*response;
	VentureAccessState		*access;
	VentureTenantSupportScope	*support;	/* not a reference */
	VentureFiber			*fiber;		/* until it is started */
	VentureDatabaseTurn		*turn;		/* the route's eager level */
	const VentureWebRoute		*route;		/* the route that answered */
	guint				 writes_before;	/* the stack's writes as it began */
	gchar				*stall_name;	/* "GET /path", for the stall watchdog */
	guint				 maintenance_depth;
	gboolean			 swapped_in;
} VentureWebLater;

static VentureWebLaterTestHook	 later_test_hook;
static gpointer			 later_test_hook_data;
static VentureWebLaterCostHook	 later_cost_hook;
static gpointer			 later_cost_hook_data;
/* Test fixtures' GET routes declared writing, beside the list above. */
static GPtrArray		*later_test_writing_gets;

void
venture_web_later_set_test_hook(VentureWebLaterTestHook hook, gpointer user_data)
{
	later_test_hook = hook;
	later_test_hook_data = user_data;
}

void
venture_web_later_declare_writing_get(const gchar *pattern)
{
	g_return_if_fail(NULL != pattern);

	if (NULL == later_test_writing_gets)
		later_test_writing_gets = g_ptr_array_new_with_free_func(g_free);
	g_ptr_array_add(later_test_writing_gets, g_strdup(pattern));
}

/* Whether @pattern is a GET declared writing: the list, or a fixture's. */
static gboolean
venture_web_get_declared_writing(const gchar *pattern)
{
	guint i;

	if (g_strv_contains(venture_web_writing_gets, pattern))
		return TRUE;
	for (i = 0; NULL != later_test_writing_gets && i < later_test_writing_gets->len; i++)
		if (0 == g_strcmp0(g_ptr_array_index(later_test_writing_gets, i), pattern))
			return TRUE;
	return FALSE;
}

void
venture_web_later_set_cost_hook(VentureWebLaterCostHook hook, gpointer user_data)
{
	later_cost_hook = hook;
	later_cost_hook_data = user_data;
}

static void
venture_web_later_free(VentureWebLater *later)
{
	g_clear_pointer(&later->turn, venture_database_turn_free);
	g_clear_object(&later->server);
	g_clear_object(&later->request);
	g_clear_object(&later->deferred);
	g_clear_object(&later->response);
	g_clear_pointer(&later->access, venture_access_state_free);
	g_free(later->stall_name);
	g_free(later);
}

/* Puts the fiber's state in place, or takes it out again. */
static void
venture_web_later_swap(gpointer data)
{
	VentureWebLater *later = data;
	VentureDatabase *database = venture_context_get_database(later->server->context);

	venture_access_policy_exchange(venture_database_get_access_policy(database), later->access);
	venture_tenant_service_exchange_request(venture_tenant_service_get(database),
		&later->support, &later->maintenance_depth);
	/* The request this stack runs is the one a stall is blamed on, from
	 * the moment it is switched in until it is switched out: a yield
	 * leaves no stale name behind (src/web/venture-stall.c). */
	later->swapped_in = !later->swapped_in;
	venture_stall_set_dispatch(later->swapped_in ? later->stall_name : NULL);
}

/* The request @request's fiber, while it runs it; NULL anywhere else. */
static VentureWebLater *
venture_web_later_current(HtmxRequest *request)
{
	if (NULL == venture_fiber_current())
		return NULL;
	return g_object_get_data(G_OBJECT(request), "venture-web-later");
}

/*
 * The end of the pipeline, as htmx-glib's own router_dispatch() is: the
 * route @context's request matches, or no response for the 404 to give.
 * Runs on the request's fiber.
 */
static void
venture_web_later_route(HtmxContext *context, gpointer data)
{
	VentureWebServer *self = data;
	HtmxResponse *response;
	GHashTable *params = NULL;

	response = htmx_router_match(htmx_server_get_router(self->server),
		htmx_context_get_request(context), &params);
	if (NULL != params)
		htmx_context_set_params(context, params);
	if (NULL != response)
		htmx_context_set_response(context, response);
}

/* The fiber: the whole pipeline, the route at its end. */
static void
venture_web_later_run(gpointer data)
{
	VentureWebLater *later = data;
	VentureWebServer *self = later->server;
	VentureDatabase *database = venture_context_get_database(self->context);
	g_autoptr(HtmxContext) http = htmx_context_new(later->request);
	HtmxResponse *response;

	venture_web_pipeline_run(self, http, venture_web_later_route, self);
	response = htmx_context_get_response(http);
	later->response = (NULL != response) ? g_object_ref(response) : htmx_response_not_found();
	/* A GET that wrote without being declared writing took its turn
	 * lazily, statement by statement: correct, but another writer's
	 * request could fall between its reads and its first write. Strict
	 * mode reports it so the suite finds a new one before master does
	 * (ticket #140); production only logs it at debug level. */
	if (NULL != later->route && !later->route->writing &&
	    venture_database_stack_writes(database) > later->writes_before)
	{
		g_autofree gchar *route = g_strdup_printf("%s %s",
			htmx_method_to_string(later->route->method), later->route->pattern);

		g_debug("%s wrote without being declared writing; its turn was taken lazily", route);
		venture_database_strict_undeclared_write(route);
	}
	/* What this request alone sent, for a test that measures a route's
	 * cost: the database's own counter also counts whatever else ran
	 * while this fiber was parked on a statement (ticket #143). */
	if (NULL != later_cost_hook)
	{
		VentureFiber *fiber = venture_fiber_current();

		later_cost_hook(later->request, venture_fiber_get_statement_count(fiber),
			venture_fiber_get_streamed_row_count(fiber), later_cost_hook_data);
	}
	/* Given back after the answer is built, before it is written: the
	 * done function writes it. Every path above comes through here. */
	g_clear_pointer(&later->turn, venture_database_turn_free);
}

typedef struct
{
	HtmxResponse	*deferred;
} VentureWebLaterChain;

static void
venture_web_later_chain_free(gpointer data)
{
	VentureWebLaterChain *chain = data;

	g_clear_object(&chain->deferred);
	g_free(chain);
}

/* The route's own placeholder was answered: so is the request's. */
static void
venture_web_later_chain_complete(HtmxResponse *inner, HtmxResponse *response, gpointer data)
{
	VentureWebLaterChain *chain = data;

	(void)inner;
	htmx_response_complete(chain->deferred, response);
}

/* Back on the waker's stack, the fiber finished: answer and let go. */
static void
venture_web_later_done(gpointer data)
{
	VentureWebLater *later = data;
	HtmxResponse *response = later->response;

	later->server->request_fibers--;
	(void)g_object_steal_data(G_OBJECT(later->request), "venture-web-later");
	/* The route answered with a placeholder of its own -- a read worker's,
	 * a threaded one: the request is answered when that one is. */
	if (htmx_response_is_deferred(response) && !htmx_response_is_completed(response))
	{
		VentureWebLaterChain *chain = g_new0(VentureWebLaterChain, 1);

		chain->deferred = g_object_ref(later->deferred);
		htmx_response_on_complete(response, venture_web_later_chain_complete, chain,
			venture_web_later_chain_free);
	}
	else if (htmx_response_is_deferred(response))
	{
		/* Completed inside the route: htmx-glib does not hand its answer
		 * out again. No route here does this. */
		g_autoptr(HtmxResponse) failed = venture_web_error_response(NULL);

		g_warning("A route completed its own placeholder before returning it");
		htmx_response_complete(later->deferred, failed);
	}
	else
		htmx_response_complete(later->deferred, response);
	venture_web_later_free(later);
}

static gboolean
venture_web_later_start(gpointer data)
{
	VentureWebLater *later = data;
	VentureFiber *fiber = later->fiber;

	/* The fiber may finish, and free @later, before this returns. */
	later->fiber = NULL;
	venture_fiber_wake(fiber);
	return G_SOURCE_REMOVE;
}

/* The answer past server.max_request_fibers, or when no stack can be had. */
static HtmxResponse *
venture_web_later_busy(const gchar *retry_after)
{
	HtmxResponse *busy = htmx_response_new_with_content("<p>The server is busy. Try again shortly.</p>");

	htmx_response_set_status(busy, 503);
	htmx_response_add_header(busy, "Retry-After", retry_after);
	htmx_response_add_header(busy, "Cache-Control", "no-store");
	return busy;
}

/*
 * Answers @context's request from a new fiber that runs the pipeline,
 * after this dispatch has returned: sets the placeholder as the response.
 * Past server.max_request_fibers, or when no stack can be mapped, sets a
 * 503 instead. Called from the dispatch, by the outermost VENTURE
 * middleware.
 */
static void
venture_web_later_pipeline(VentureWebServer *self, HtmxContext *context)
{
	HtmxRequest *request = htmx_context_get_request(context);
	VentureWebLater *later;
	GSource *source;

	/* Each fiber maps a stack: past the cap the server says so rather
	 * than mapping without bound. */
	if (self->request_fibers >= self->max_request_fibers)
	{
		htmx_context_set_response(context, venture_web_later_busy("1"));
		return;
	}
	later = g_new0(VentureWebLater, 1);
	/* Made now, so it is counted from the moment the request is taken
	 * (shutdown waits for it) and a stack that cannot be had is a
	 * refusal here, not an abort or a hung client later. */
	later->fiber = venture_fiber_new(venture_web_later_run, venture_web_later_done,
		venture_web_later_swap, later);
	if (NULL == later->fiber)
	{
		g_free(later);
		htmx_context_set_response(context, venture_web_later_busy("5"));
		return;
	}
	self->request_fibers++;
	later->server = g_object_ref(self);
	later->request = g_object_ref(request);
	later->deferred = htmx_response_new_deferred();
	later->access = venture_access_state_new();
	later->stall_name = g_strdup_printf("%s %s",
		htmx_method_to_string(htmx_request_get_method(request)), htmx_request_get_path(request));
	/* The disconnect hint, where the route can find it from the request
	 * (venture_web_later_get_cancellable()): a query cancels on it. */
	g_object_set_data_full(G_OBJECT(request), "venture-web-later-cancellable",
		g_object_ref(htmx_response_get_cancellable(later->deferred)), g_object_unref);
	/* For the route trampoline, on the fiber. */
	g_object_set_data(G_OBJECT(request), "venture-web-later", later);
	/* Default priority, as every other request's dispatch: an idle source
	 * would wait behind all of them and starve on a busy server. */
	source = g_idle_source_new();
	g_source_set_priority(source, G_PRIORITY_DEFAULT);
	g_source_set_callback(source, venture_web_later_start, later, NULL);
	g_source_set_static_name(source, "venture-web-later");
	g_source_attach(source, NULL);
	g_source_unref(source);
	htmx_context_set_response(context, g_object_ref(later->deferred));
}

/*
 * Every request runs on its own fiber already, so this runs @callback at
 * once, on the caller's stack, and returns its answer. Kept for the routes
 * that wait on a provider, which say so by calling it.
 */
HtmxResponse *
venture_web_answer_later(VentureWebServer *self, HtmxRequest *request,
	GHashTable *params, HtmxRouteCallback callback)
{
	return callback(request, params, self);
}

/* The router's callback for every route: the route, on the request's fiber. */
static HtmxResponse *
venture_web_route_dispatch(HtmxRequest *request, GHashTable *params, gpointer data)
{
	VentureWebRoute *route = data;
	VentureWebLater *later = venture_web_later_current(request);

	if (NULL != later)
	{
		later->route = route;
		later->writes_before = venture_database_stack_writes(
			venture_context_get_database(route->server->context));
		/* A route that writes holds the turn from here until its answer
		 * is built: nothing else writes between its reads and its
		 * writes. */
		if (route->writing && NULL == later->turn)
			later->turn = venture_database_lock_scope(venture_context_get_database(route->server->context));
	}
	if (NULL != later_test_hook)
		later_test_hook(request, later_test_hook_data);
	return route->callback(request, params, route->user_data);
}

/*
 * The hosted platform's generic spelling of a Lightsite route (VENTURE
 * #700), or NULL for any other pattern. VENTURE serves one trusted hosted
 * platform; Lightsite is the first, and its routes were named after it.
 * Every such route is also served under a name that says what it is --
 * /api/v1/hosted/..., /hooks/hosted/..., .../hosted-areas -- by the same
 * handler, classification and guard, so a second platform (or Lightsite's
 * next client) uses those. The old spellings stay until Lightsite's client
 * has moved, then go in a later minor.
 */
static gchar *
venture_web_hosted_alias(const gchar *pattern)
{
	static const struct { const gchar *from; const gchar *to; } prefixes[] = {
		{ "/api/v1/lightsite/", "/api/v1/hosted/" },
		{ "/hooks/lightsite/", "/hooks/hosted/" },
	};
	static const gchar areas[] = "/api/v1/organizations/:organization_id/lightsite-areas";
	guint i;

	if (NULL == pattern)
		return NULL;
	for (i = 0; i < G_N_ELEMENTS(prefixes); i++)
		if (g_str_has_prefix(pattern, prefixes[i].from))
			return g_strconcat(prefixes[i].to, pattern + strlen(prefixes[i].from), NULL);
	if (0 == g_strcmp0(pattern, areas))
		return g_strdup("/api/v1/organizations/:organization_id/hosted-areas");
	return NULL;
}

/* One route on the router, @declared naming the spelling the writing-GET
 * list knows it by. */
static void
venture_web_route_add_one(VentureWebServer *self, HtmxMethod method, const gchar *pattern,
	const gchar *declared, HtmxRouteCallback callback, gpointer user_data)
{
	VentureWebRoute *route = g_new0(VentureWebRoute, 1);

	route->server = self;
	route->callback = callback;
	route->user_data = user_data;
	route->pattern = g_strdup(pattern);
	route->method = method;
	route->writing = HTMX_METHOD_GET != method && HTMX_METHOD_HEAD != method;
	if (!route->writing && venture_web_get_declared_writing(declared))
		route->writing = TRUE;
	g_ptr_array_add(self->routes, route);
	htmx_router_add_route(htmx_server_get_router(self->server), method, pattern,
		venture_web_route_dispatch, route);
}

/*
 * Registers @callback for @method and @pattern on the server's router.
 * Every route goes through here: classified routes
 * (venture_web_server_add_classified_route()) and the few added to the
 * router directly.
 */
static void
venture_web_route_add(VentureWebServer *self, HtmxMethod method, const gchar *pattern,
	HtmxRouteCallback callback, gpointer user_data)
{
	g_autofree gchar *alias = venture_web_hosted_alias(pattern);

	venture_web_route_add_one(self, method, pattern, pattern, callback, user_data);
	if (NULL != alias)
		venture_web_route_add_one(self, method, alias, pattern, callback, user_data);
}

/*
 * The disconnect hint of the request: cancelled when libsoup reports the
 * client gone (htmx_response_get_cancellable(), whose caveats apply).
 */
static GCancellable *
venture_web_later_get_cancellable(HtmxRequest *request)
{
	return g_object_get_data(G_OBJECT(request), "venture-web-later-cancellable");
}

/* A route that may wait on a provider. Every request answers from a fiber
 * now; the name is kept so the routes that wait still say so. */
#define VENTURE_WEB_LATER_ROUTE(name, handler) \
	static HtmxResponse * \
	name(HtmxRequest *request, GHashTable *params, gpointer data) \
	{ \
		return venture_web_answer_later(data, request, params, handler); \
	}

/*
 * Whether a route that waits on a far end answers through
 * venture_web_answer_later() (TRUE) or calls its work directly (FALSE,
 * under a support capability). Since VENTURE #98 step 4a the two are the
 * same thing: every request runs its whole pipeline, support scope
 * included, on a fiber of its own, and venture_web_answer_later() called
 * from a route runs its callback at once on that fiber. Either way the
 * work runs on the request's fiber, under its scopes, and its wait
 * yields. The check survives only in the routes that still ask it, and
 * venture_web_api_action_waits() makes the same choice for actions.
 */
static gboolean
venture_web_waits_later(VentureWebServer *self)
{
	VentureDatabase *db = venture_context_get_database(self->context);

	return venture_tenant_service_get_support_organization(venture_tenant_service_get(db)) <= 0;
}
