/*
 * venture-test-fiber.h - Running a test's call on a fiber of the main loop
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A call that waits on a far end yields when it runs on a fiber, and on a
 * plain stack blocks on a private main context that dispatches only that
 * call (venture_fiber_wait_begin(), ticket #98). A test whose far end is
 * served by this same process -- a second VENTURE server, a fake printer,
 * a SoupServer on the default context -- must therefore make the call on
 * a fiber: on the test's plain stack the far end would never be served.
 *
 * Include <venture.h> first.
 */

#ifndef VENTURE_TEST_FIBER_H
#define VENTURE_TEST_FIBER_H

#include <glib.h>
#include "core/venture-fiber-private.h"

typedef void (*VentureTestFiberFunc)(gpointer data);

typedef struct
{
	VentureTestFiberFunc	 func;
	gpointer		 data;
	gboolean		 done;
} VentureTestFiberRun;

static inline void
venture_test_fiber_run(gpointer data)
{
	VentureTestFiberRun *run = data;

	run->func(run->data);
}

static inline void
venture_test_fiber_done(gpointer data)
{
	((VentureTestFiberRun *)data)->done = TRUE;
}

/*
 * venture_test_on_fiber:
 * @func: the call, made on the fiber
 * @data: for @func
 *
 * Runs @func on a fiber and drives the default main context until it has
 * returned, so that whatever @func waits for -- including a far end this
 * process serves -- is dispatched meanwhile. Makes this thread the fibers'
 * one if no server has yet.
 */
static inline void
venture_test_on_fiber(VentureTestFiberFunc func, gpointer data)
{
	VentureTestFiberRun run;
	VentureFiber *fiber;

	venture_fiber_init();
	run.func = func;
	run.data = data;
	run.done = FALSE;
	fiber = venture_fiber_new(venture_test_fiber_run, venture_test_fiber_done, NULL, &run);
	g_assert_nonnull(fiber);
	venture_fiber_wake(fiber);
	while (!run.done)
		g_main_context_iteration(NULL, TRUE);
}

#endif /* VENTURE_TEST_FIBER_H */
