/*
 * venture-web-later-private.h - Routes answered from a fiber of the main
 * loop (venture-web-later.inc)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef VENTURE_WEB_LATER_PRIVATE_H
#define VENTURE_WEB_LATER_PRIVATE_H

#include <venture.h>

G_BEGIN_DECLS

/*
 * Answers @request with @callback from a fiber of the main loop. Every
 * route already runs on one, so called from a route this runs @callback
 * at once, on that fiber. Called from anywhere else inside the request
 * pipeline it answers after this dispatch has returned, and returns the
 * placeholder the route answers with; if the pipeline answers with
 * something else instead, @callback never runs.
 */
HtmxResponse *
venture_web_answer_later(VentureWebServer *self, HtmxRequest *request,
	GHashTable *params, HtmxRouteCallback callback);

/*
 * VentureWebLaterTestHook:
 * @request: the request about to be answered
 * @user_data: what venture_web_later_set_test_hook() was given
 *
 * Called on the request's fiber, under its scopes and with the writer
 * turn taken if the route takes it eagerly, just before the route's
 * handler. For the test suite only: it may ask venture_fiber_current(),
 * venture_database_turn_is_mine() and the tenant service, and may yield.
 */
typedef void (*VentureWebLaterTestHook)(HtmxRequest *request, gpointer user_data);

/* Sets the hook above for every server in the process; %NULL removes it. */
void
venture_web_later_set_test_hook(VentureWebLaterTestHook hook, gpointer user_data);

/*
 * venture_web_later_declare_writing_get:
 * @pattern: a GET route's pattern, as it will be registered
 *
 * Declares a test fixture's GET route writing, as venture_web_writing_gets
 * declares the server's own: it takes the writer turn before its handler,
 * and strict mode does not report its writes (ticket #140). Call it on
 * the main thread before the route is added; it lasts for the process.
 * For the test suite only.
 */
void
venture_web_later_declare_writing_get(const gchar *pattern);

/*
 * venture_web_later_add_undeclared_route:
 *
 * Registers a route with no hosted declaration, which no public function
 * does: a hosted workspace has to refuse it although the router knows it.
 * For the test suite only.
 */
void
venture_web_later_add_undeclared_route(VentureWebServer *self, HtmxMethod method,
	const gchar *pattern, HtmxRouteCallback callback, gpointer user_data);

/*
 * VentureWebLaterCostHook:
 * @request: the request just answered (its response not yet written)
 * @statements: the SQL statements its fiber sent, on any database
 * @streamed_rows: the rows venture_database_find_each() built on it
 * @user_data: what venture_web_later_set_cost_hook() was given
 *
 * Called on the request's fiber once its pipeline has answered. Counts
 * only that fiber's own work (venture_fiber_get_statement_count()), never
 * a timer's or another request's that ran while it was parked; its reads
 * sent to a read connection are counted, on the fiber that sent them, and
 * the render pool sends no statements. For the test suite
 * only: a route whose cost must stay local is measured with it (ticket
 * #143). It must not call into the database.
 */
typedef void (*VentureWebLaterCostHook)(HtmxRequest *request, guint64 statements,
	guint64 streamed_rows, gpointer user_data);

/* Sets the hook above for every server in the process; %NULL removes it. */
void
venture_web_later_set_cost_hook(VentureWebLaterCostHook hook, gpointer user_data);

G_END_DECLS

#endif /* VENTURE_WEB_LATER_PRIVATE_H */
