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

G_END_DECLS

#endif /* VENTURE_WEB_LATER_PRIVATE_H */
