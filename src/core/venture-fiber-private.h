/*
 * venture-fiber-private.h - Work on the main thread that can wait without
 * holding the main loop
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef VENTURE_FIBER_PRIVATE_H
#define VENTURE_FIBER_PRIVATE_H

#include <glib.h>
#include <gio/gio.h>

G_BEGIN_DECLS

typedef struct _VentureFiber VentureFiber;

typedef void (*VentureFiberFunc)(gpointer data);

/*
 * venture_fiber_init:
 *
 * Makes the calling thread the one fibers run on. Call it once, on the
 * main thread, before any fiber is made and before any other thread can
 * ask venture_fiber_current() (the web server does, as it starts). Later
 * calls change nothing.
 */
void
venture_fiber_init(void);

/*
 * venture_fiber_new:
 * @func: the work, run on the fiber's own stack
 * @done: (nullable): run on the waker's stack once @func has returned
 * @swap: (nullable): exchanges main-thread state with the fiber's own copy,
 *   called on the way in and again on the way out of every turn
 * @data: for all three
 *
 * Returns: (nullable): a fiber not yet started, or %NULL when its stack
 *   cannot be mapped (the caller answers "busy" instead of aborting)
 */
VentureFiber *
venture_fiber_new(
	VentureFiberFunc	 func,
	VentureFiberFunc	 done,
	VentureFiberFunc	 swap,
	gpointer		 data
);

void
venture_fiber_wake(VentureFiber *self);

VentureFiber *
venture_fiber_current(void);

/*
 * venture_fiber_stack:
 *
 * The fiber whose stack is in use on this thread, including while that
 * fiber runs a nested main loop. %NULL on a plain stack and on every
 * other thread. venture_fiber_current() is %NULL for the nested loop;
 * this is not, because the loop is still that fiber's stack.
 */
VentureFiber *
venture_fiber_stack(void);

/*
 * venture_fiber_set_stack_hook:
 * @hook: (nullable): called with the fiber being left and the one being
 *   entered, on every switch, including a fiber whose own swap is %NULL
 * @data: for @hook
 *
 * One hook for the process. The database uses it to point the calling
 * thread at the stack that is now running. Passing %NULL removes it.
 */
typedef void (*VentureFiberStackHook)(
	VentureFiber	*leaving,
	VentureFiber	*entering,
	gpointer	 data
);

void
venture_fiber_set_stack_hook(
	VentureFiberStackHook	 hook,
	gpointer		 data
);

void
venture_fiber_yield(void);

/*
 * venture_fiber_count_statement:
 *
 * Adds one statement to the running fiber's tally; nothing on a plain
 * stack, in a nested main loop on a fiber's stack, or on another thread.
 * The database calls it beside its own counter.
 */
void
venture_fiber_count_statement(void);

/*
 * venture_fiber_count_streamed_row:
 *
 * As venture_fiber_count_statement(), for a row
 * venture_database_find_each() built and handed on.
 */
void
venture_fiber_count_streamed_row(void);

/*
 * venture_fiber_get_statement_count:
 * @self: a fiber
 *
 * Returns: the statements sent while @self ran, on any database; unlike
 *   venture_database_get_statement_count(), never another stack's
 */
guint64
venture_fiber_get_statement_count(VentureFiber *self);

/*
 * venture_fiber_get_streamed_row_count:
 * @self: a fiber
 *
 * Returns: the rows venture_database_find_each() built while @self ran
 */
guint64
venture_fiber_get_streamed_row_count(VentureFiber *self);

/*
 * venture_fiber_count:
 *
 * Returns: how many fibers have been made and not yet finished, started
 *   or not; shutdown waits for this to reach zero
 */
guint
venture_fiber_count(void);

/*
 * One stack at a time for whatever a key names: see venture_fiber_hold()
 * in venture-fiber.c. %NULL is "not held": go on unguarded.
 */
typedef struct _VentureFiberHold VentureFiberHold;

/* Needs VentureDatabase: include <venture.h> first. */
VentureFiberHold *
venture_fiber_hold(const gchar *key, VentureDatabase *database);

void
venture_fiber_release(VentureFiberHold *hold);

/*
 * venture_fiber_hold_waiting:
 * @key: a key venture_fiber_hold() was given
 *
 * Returns: how many fibers are queued for @key behind its holder; 0 when
 *   nobody holds it. For tests, which wait on this rather than on
 *   venture_fiber_count() so a race is set up by what it proves.
 */
guint
venture_fiber_hold_waiting(const gchar *key);

/*
 * venture_fiber_hold_busy:
 * @key: a key venture_fiber_hold() was given
 *
 * Returns: %TRUE when a stack other than the caller's holds @key; for a
 *   plain stack venture_fiber_hold() answered %NULL, which then leaves its
 *   work for later instead of running beside the holder
 */
gboolean
venture_fiber_hold_busy(const gchar *key);

/*
 * venture_fiber_holds_prefixed:
 * @prefix: the start of a family of keys
 *
 * Returns: %TRUE when the calling stack holds a key starting with @prefix;
 *   for asserting a lock order between two families of holds
 */
gboolean
venture_fiber_holds_prefixed(const gchar *prefix);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(VentureFiberHold, venture_fiber_release)

/*
 * One asynchronous call waited for without a nested main loop: yielded on
 * a fiber, on a private context on a plain stack. See the "Waits" part of
 * venture-fiber.c.
 *
 *   wait = venture_fiber_wait_begin(database);
 *   something_async(..., venture_fiber_wait_ready, wait);
 *   result = venture_fiber_wait_end(wait);
 *   answer = something_finish(..., result, &error);
 *   g_object_unref(result);
 *
 * Needs VentureDatabase and GAsyncResult: include <venture.h> first.
 */
typedef struct _VentureFiberWait VentureFiberWait;

VentureFiberWait *
venture_fiber_wait_begin(VentureDatabase *database);

gboolean
venture_fiber_wait_yields(const VentureFiberWait *wait);

void
venture_fiber_wait_ready(
	GObject		*source,
	GAsyncResult	*result,
	gpointer	 data
);

GAsyncResult *
venture_fiber_wait_end(VentureFiberWait *wait);

void
venture_fiber_wait_abandon(VentureFiberWait *wait);

/*
 * Work the main thread does by itself (a timer, an automation handler)
 * that may wait: run as a fiber of its own, so that its waits yield. See
 * venture_fiber_spawn() in venture-fiber.c. Needs VentureDatabase.
 */
gboolean
venture_fiber_spawn(
	VentureDatabase		*database,
	VentureFiberFunc	 func,
	gpointer		 data,
	GDestroyNotify		 destroy
);

/*
 * Background work that reaches the database (VENTURE #98 step 4b/4c): see
 * the "Background work" part of venture-fiber.c. Needs VentureDatabase and
 * GAsyncResult: include <venture.h> first.
 */
gboolean
venture_fiber_defer(
	VentureDatabase		*database,
	VentureFiberFunc	 func,
	gpointer		 data,
	GDestroyNotify		 destroy
);

/* A timer's work: one fiber at a time, a tick skipped while it is alive. */
typedef struct _VentureFiberTick VentureFiberTick;

VentureFiberTick *
venture_fiber_tick_new(
	const gchar		*name,
	VentureFiberFunc	 func
);

VentureFiberTick *
venture_fiber_tick_ref(VentureFiberTick *tick);

void
venture_fiber_tick_unref(VentureFiberTick *tick);

gboolean
venture_fiber_tick_fire(
	VentureFiberTick	*tick,
	VentureDatabase		*database,
	gpointer		 data,
	GDestroyNotify		 destroy
);

gboolean
venture_fiber_tick_is_running(VentureFiberTick *tick);

guint
venture_fiber_tick_get_started(VentureFiberTick *tick);

guint
venture_fiber_tick_get_skipped(VentureFiberTick *tick);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(VentureFiberTick, venture_fiber_tick_unref)

/* Completions applied in the order they arrive, by one fiber at a time. */
typedef struct _VentureFiberSerial VentureFiberSerial;

VentureFiberSerial *
venture_fiber_serial_new(const gchar *name);

VentureFiberSerial *
venture_fiber_serial_ref(VentureFiberSerial *serial);

void
venture_fiber_serial_unref(VentureFiberSerial *serial);

void
venture_fiber_serial_push(
	VentureFiberSerial	*serial,
	VentureDatabase		*database,
	VentureFiberFunc	 func,
	gpointer		 data,
	GDestroyNotify		 destroy
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(VentureFiberSerial, venture_fiber_serial_unref)

/*
 * An asynchronous call whose callback writes: pass venture_fiber_ready as
 * the callback and venture_fiber_ready_new(database, callback, data) as
 * its data, and @callback runs on a fiber of its own.
 */
gpointer
venture_fiber_ready_new(
	VentureDatabase		*database,
	GAsyncReadyCallback	 callback,
	gpointer		 data
);

void
venture_fiber_ready(
	GObject		*source,
	GAsyncResult	*result,
	gpointer	 ready
);

G_END_DECLS

#endif /* VENTURE_FIBER_PRIVATE_H */
