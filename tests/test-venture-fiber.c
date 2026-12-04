/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <venture.h>
#include "core/venture-fiber-private.h"
#include "db/venture-database-context-private.h"
#include "db/venture-database-test-private.h"

typedef struct
{
	GString		*log;
	VentureFiber	*seen;		/* venture_fiber_current() inside the nested dispatch */
	gboolean	 nested_ran;
	gboolean	 done;
} Trace;

static void
trace_two_turns(gpointer data)
{
	Trace *trace = data;

	g_string_append(trace->log, "a");
	venture_fiber_yield();
	g_string_append(trace->log, "c");
}

static void
trace_done(gpointer data)
{
	((Trace *)data)->done = TRUE;
}

/* A fiber runs until it yields, the waker goes on, and the next wake
 * resumes it where it left off; its done function runs once it returns. */
static void
test_yield_and_wake(void)
{
	Trace trace = { g_string_new(NULL), NULL, FALSE, FALSE };
	VentureFiber *fiber = venture_fiber_new(trace_two_turns, trace_done, NULL, &trace);

	venture_fiber_wake(fiber);
	g_string_append(trace.log, "b");
	g_assert_false(trace.done);
	g_assert_null(venture_fiber_current());
	venture_fiber_wake(fiber);
	g_assert_true(trace.done);
	g_assert_cmpstr(trace.log->str, ==, "abc");
	g_string_free(trace.log, TRUE);
}

static gboolean
nested_source(gpointer data)
{
	Trace *trace = data;

	trace->seen = venture_fiber_current();
	trace->nested_ran = TRUE;
	return G_SOURCE_REMOVE;
}

static void
run_nested_loop(gpointer data)
{
	Trace *trace = data;

	g_idle_add(nested_source, trace);
	while (!trace->nested_ran)
		g_main_context_iteration(NULL, TRUE);
}

static gboolean
start_fiber(gpointer data)
{
	venture_fiber_wake(venture_fiber_new(run_nested_loop, trace_done, NULL, data));
	return G_SOURCE_REMOVE;
}

/*
 * Work a fiber's own nested main loop dispatches is not that fiber: it
 * did not start it, and yielding from it would leave the loop's dispatch
 * suspended on the fiber's stack while the outer loop dispatches on.
 */
static void
test_nested_dispatch_is_not_the_fiber(void)
{
	Trace trace = { NULL, NULL, FALSE, FALSE };

	g_idle_add(start_fiber, &trace);
	while (!trace.done)
		g_main_context_iteration(NULL, TRUE);
	g_assert_true(trace.nested_ran);
	g_assert_null(trace.seen);
}

/* A fiber is counted from its making to its end, which is what a stop
 * waits on; one never started is still counted. */
static void
test_count(void)
{
	Trace trace = { g_string_new(NULL), NULL, FALSE, FALSE };
	guint before = venture_fiber_count();
	VentureFiber *fiber = venture_fiber_new(trace_two_turns, trace_done, NULL, &trace);

	g_assert_nonnull(fiber);
	g_assert_cmpuint(venture_fiber_count(), ==, before + 1);
	venture_fiber_wake(fiber);
	g_assert_cmpuint(venture_fiber_count(), ==, before + 1);
	venture_fiber_wake(fiber);
	g_assert_cmpuint(venture_fiber_count(), ==, before);
	g_string_free(trace.log, TRUE);
}

/* Not the thread fibers belong to: no fiber is current there, whatever
 * runs on the main thread. */
static gpointer
current_elsewhere(gpointer data)
{
	(void)data;
	return venture_fiber_current();
}

static void
ask_elsewhere(gpointer data)
{
	Trace *trace = data;
	GThread *thread = g_thread_new("elsewhere", current_elsewhere, NULL);

	trace->seen = g_thread_join(thread);
	g_assert_nonnull(venture_fiber_current());
}

static void
test_current_on_another_thread(void)
{
	Trace trace = { NULL, (VentureFiber *)&trace, FALSE, FALSE };

	venture_fiber_wake(venture_fiber_new(ask_elsewhere, trace_done, NULL, &trace));
	g_assert_true(trace.done);
	g_assert_null(trace.seen);
}

/* A deep frame on the fiber's stack: well within its eight megabytes, and
 * past what a one-page guard would have caught as overflow. */
static void
use_deep_stack(gpointer data)
{
	volatile guchar frame[256 * 1024];
	gsize i;

	for (i = 0; i < sizeof frame; i += 4096)
		frame[i] = 0xa5;
	*(gboolean *)data = (0xa5 == frame[sizeof frame - 4096]);
}

static void
test_deep_stack(void)
{
	gboolean ok = FALSE;

	venture_fiber_wake(venture_fiber_new(use_deep_stack, NULL, NULL, &ok));
	g_assert_true(ok);
}

/* Holds: a log of who held "key" when, and a yield to stand in for a
 * wait on Stripe while holding it. */
typedef struct
{
	GString		*log;
	VentureFiber	*parked;	/* the holder, yielded */
	gchar		 name;
	gint		 done;
} Holder;

static void
holder_run(gpointer data)
{
	Holder *holder = data;
	g_autoptr(VentureFiberHold) hold = venture_fiber_hold("key", NULL);
	g_autoptr(VentureFiberHold) again = venture_fiber_hold("key", NULL);

	g_assert_nonnull(hold);
	g_assert_true(again == hold);	/* the holder may take it again */
	g_string_append_c(holder->log, holder->name);
	holder->parked = venture_fiber_current();
	venture_fiber_yield();
	holder->parked = NULL;
	g_string_append_c(holder->log, g_ascii_toupper(holder->name));
}

static void
holder_done(gpointer data)
{
	((Holder *)data)->done++;
}

/* Wakes whichever holder is parked, from the main loop, until all are done. */
static void
holders_finish(Holder *holders, guint n)
{
	guint i, done;

	for (;;)
	{
		for (done = 0, i = 0; i < n; i++)
		{
			done += holders[i].done;
			if (NULL != holders[i].parked)
				venture_fiber_wake(holders[i].parked);
		}
		if (done == n)
			break;
		g_main_context_iteration(NULL, FALSE);
	}
}

/*
 * Fibers that ask for a key another holds wait for it, and hold it in
 * the order they asked: each one's turn starts after the last one's has
 * ended, though each yields part-way. Without the hold this is "abcABC".
 */
static void
test_hold_one_at_a_time(void)
{
	Holder holders[3];
	guint i;
	g_autoptr(GString) log = g_string_new(NULL);

	for (i = 0; i < G_N_ELEMENTS(holders); i++)
	{
		holders[i].log = log;
		holders[i].parked = NULL;
		holders[i].name = (gchar)('a' + i);
		holders[i].done = 0;
	}
	for (i = 0; i < G_N_ELEMENTS(holders); i++)
		venture_fiber_wake(venture_fiber_new(holder_run, holder_done, NULL, &holders[i]));
	holders_finish(holders, G_N_ELEMENTS(holders));
	g_assert_cmpstr(log->str, ==, "aAbBcC");
}

typedef struct
{
	VentureDatabase	*database;
	gboolean	 held;
} TransactionHolder;

static void
transaction_holder_run(gpointer data)
{
	TransactionHolder *holder = data;
	g_autoptr(VentureFiberHold) hold = venture_fiber_hold("key", holder->database);

	g_assert_nonnull(hold);
	g_assert_false(venture_database_has_transaction(holder->database));
	holder->held = TRUE;
}

static void
count_done(gpointer data)
{
	(void)data;
}

/* Whether a timer is attached to the default context: what a waiter
 * that polls for the transaction's end would leave behind. */
static gboolean
default_context_has_timer(void)
{
	GMainContext *context = g_main_context_default();
	GPollFD fds[32];
	gint priority = 0, timeout = -1;

	g_assert_true(g_main_context_acquire(context));
	g_main_context_prepare(context, &priority);
	g_main_context_query(context, priority, &timeout, fds, G_N_ELEMENTS(fds));
	g_main_context_check(context, priority, fds, 0);
	g_main_context_release(context);
	return timeout >= 0;
}

/* A fiber handed the key while a transaction is open resumes once the
 * transaction ends, woken by its end: nothing polls meanwhile. */
static void
test_hold_waits_for_transaction_end(void)
{
	g_autoptr(VentureDatabase) database = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(GError) error = NULL;
	TransactionHolder holder = { NULL, FALSE };
	VentureFiberHold *hold;
	guint before = venture_fiber_count();
	guint refs;

	g_assert_nonnull(database);
	holder.database = database;
	/* Held by this plain stack, at depth 0, so the fiber queues. */
	hold = venture_fiber_hold("key", NULL);
	g_assert_nonnull(hold);
	g_assert_cmpuint(venture_fiber_hold_waiting("key"), ==, 0);
	refs = (guint)g_atomic_int_get(&G_OBJECT(database)->ref_count);
	venture_fiber_wake(venture_fiber_new(transaction_holder_run, count_done, NULL, &holder));
	/* Queued, and keeping the database it is to be resumed outside of
	 * until it has been: a stop that dropped the last other reference
	 * meanwhile would otherwise leave the wake reading a freed object. */
	g_assert_cmpuint(venture_fiber_hold_waiting("key"), ==, 1);
	g_assert_cmpuint((guint)g_atomic_int_get(&G_OBJECT(database)->ref_count), ==, refs + 1);
	g_assert_true(venture_database_begin(database, &error));
	g_assert_no_error(error);
	venture_fiber_release(hold);
	while (g_main_context_iteration(NULL, FALSE))
		;
	g_assert_false(holder.held);
	g_assert_false(default_context_has_timer());

	g_assert_true(venture_database_commit(database, &error));
	g_assert_no_error(error);
	while (g_main_context_iteration(NULL, FALSE))
		;
	g_assert_true(holder.held);
	g_assert_cmpuint(venture_fiber_count(), ==, before);
	g_assert_false(default_context_has_timer());
	g_assert_cmpuint(venture_fiber_hold_waiting("key"), ==, 0);
	g_assert_cmpuint((guint)g_atomic_int_get(&G_OBJECT(database)->ref_count), ==, refs);
}

/* An inner rollback ends nothing: the outer transaction is still open,
 * and the fiber waits on until that ends too, then resumes at once. */
static void
test_hold_waits_for_outermost_end(void)
{
	g_autoptr(VentureDatabase) database = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(GError) error = NULL;
	TransactionHolder holder = { NULL, FALSE };
	VentureFiberHold *hold;
	guint before = venture_fiber_count();

	g_assert_nonnull(database);
	holder.database = database;
	hold = venture_fiber_hold("key", NULL);
	g_assert_nonnull(hold);
	venture_fiber_wake(venture_fiber_new(transaction_holder_run, count_done, NULL, &holder));
	g_assert_true(venture_database_begin(database, &error));
	g_assert_true(venture_database_begin(database, &error));
	g_assert_no_error(error);
	venture_fiber_release(hold);
	while (g_main_context_iteration(NULL, FALSE))
		;
	g_assert_false(holder.held);

	venture_database_rollback(database);	/* the inner level */
	while (g_main_context_iteration(NULL, FALSE))
		;
	g_assert_false(holder.held);
	g_assert_false(default_context_has_timer());

	venture_database_rollback(database);	/* the outermost */
	while (g_main_context_iteration(NULL, FALSE))
		;
	g_assert_true(holder.held);
	g_assert_cmpuint(venture_fiber_count(), ==, before);
	g_assert_false(default_context_has_timer());
}

typedef struct
{
	VentureDatabase	*database;
	gboolean	 saw_depth;
	gboolean	 saw_permit;
	gboolean	 yielded;
	gboolean	 resumed;
} StackSplit;

/* Begins, sets the permit, and yields while that state is still its own. */
static void
stack_split_a(gpointer data)
{
	StackSplit *split = data;
	g_autoptr(GError) error = NULL;

	g_assert_true(venture_database_begin(split->database, &error));
	g_assert_no_error(error);
	venture_database_permit_set(split->database,
		VENTURE_DB_PERMIT_HOUSEHOLD_REMINDER, GINT_TO_POINTER(1));
	split->yielded = TRUE;
	venture_fiber_yield();
	g_assert_true(venture_database_has_transaction(split->database));
	g_assert_cmpint(GPOINTER_TO_INT(venture_database_permit_get(
		split->database, VENTURE_DB_PERMIT_HOUSEHOLD_REMINDER)), ==, 1);
	venture_database_rollback(split->database);
	split->resumed = TRUE;
}

/* Reads only. Must not take the turn: A still holds it across the yield. */
static void
stack_split_b(gpointer data)
{
	StackSplit *split = data;

	split->saw_depth = venture_database_has_transaction(split->database);
	split->saw_permit = NULL != venture_database_permit_get(split->database,
		VENTURE_DB_PERMIT_HOUSEHOLD_REMINDER);
}

/*
 * A permit and a transaction belong to the stack that set them. Fiber B,
 * running while A is yielded, sees neither. A finds both still there.
 */
static void
test_stack_context_is_not_shared(void)
{
	g_autoptr(VentureDatabase) database = venture_database_new("sqlite://:memory:", NULL);
	StackSplit split = { NULL, TRUE, TRUE, FALSE, FALSE };
	VentureFiber *fiber;

	g_assert_nonnull(database);
	split.database = database;
	fiber = venture_fiber_new(stack_split_a, NULL, NULL, &split);
	venture_fiber_wake(fiber);
	/* Its BEGIN is a statement it yields on (VENTURE #98 step 5): run
	 * the loop until A has reached its own yield. */
	while (!split.yielded)
		g_main_context_iteration(NULL, TRUE);
	/* The main stack does not touch the database. A holds the turn. */
	venture_fiber_wake(venture_fiber_new(stack_split_b, NULL, NULL, &split));
	g_assert_false(split.saw_depth);
	g_assert_false(split.saw_permit);
	venture_fiber_wake(fiber);
	/* Its ROLLBACK yields too. */
	while (!split.resumed)
		g_main_context_iteration(NULL, TRUE);
	g_assert_false(venture_database_has_transaction(database));
}

/* A plain stack never waits for a key a yielded fiber holds: it gets no
 * hold and goes on, as it would have without holds. */
static void
test_hold_plain_does_not_wait(void)
{
	g_autoptr(GString) log = g_string_new(NULL);
	Holder holder = { NULL, NULL, 'a', 0 };

	holder.log = log;
	venture_fiber_wake(venture_fiber_new(holder_run, holder_done, NULL, &holder));
	g_assert_nonnull(holder.parked);
	g_assert_null(venture_fiber_hold("key", NULL));
	holders_finish(&holder, 1);
	g_assert_cmpstr(log->str, ==, "aA");
	/* Let go: free again for anybody. */
	{
		VentureFiberHold *hold = venture_fiber_hold("key", NULL);
		g_assert_nonnull(hold);
		venture_fiber_release(hold);
	}
}

/* --- Background work (VENTURE #98 step 4b/4c) ------------------------------ */

/* Spins the default context until @done says so or five seconds pass. */
static void
spin_until(gboolean (*done)(gpointer), gpointer data)
{
	gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;

	while (!done(data) && g_get_monotonic_time() < deadline)
	{
		g_main_context_iteration(NULL, FALSE);
		if (!done(data))
			g_usleep(500);
	}
}

typedef struct
{
	VentureDatabase		*database;
	VentureFiberTick	*tick;
	guint			 runs;
	guint			 on_fiber;
	guint64			 statements;
} TickProbe;

/* A tick's work: one slowed statement, then a wait for the "tick-probe"
 * key, which keeps it alive for as long as the test holds the key. */
static void
tick_probe_run(gpointer data)
{
	TickProbe *probe = data;
	g_autoptr(OrmResult) rows = NULL;
	g_autoptr(VentureFiberHold) hold = NULL;
	guint64 before = venture_database_get_statement_count(probe->database);

	probe->runs++;
	if (NULL != venture_fiber_current())
		probe->on_fiber++;
	rows = venture_database_query_raw(probe->database, "SELECT 1", NULL, NULL);
	g_assert_nonnull(rows);
	probe->statements += venture_database_get_statement_count(probe->database) - before;
	hold = venture_fiber_hold("tick-probe", NULL);
	g_assert_nonnull(hold);
}

static gboolean
tick_probe_source(gpointer data)
{
	TickProbe *probe = data;

	venture_fiber_tick_fire(probe->tick, probe->database, probe, NULL);
	return G_SOURCE_CONTINUE;
}

static gboolean
tick_probe_parked(gpointer data)
{
	(void)data;
	return venture_fiber_hold_waiting("tick-probe") == 1;
}

static gboolean
tick_probe_idle(gpointer data)
{
	return !venture_fiber_tick_is_running(((TickProbe *)data)->tick);
}

static gboolean
tick_probe_skipped_thrice(gpointer data)
{
	return venture_fiber_tick_get_skipped(((TickProbe *)data)->tick) >= 3;
}

/*
 * A timer's tick runs on a fiber, and a tick that comes while that run is
 * alive -- before it has started, and while it waits -- is skipped, not
 * queued behind it. Its statement is slowed (the statement delay), so it
 * is plainly still going when the next ticks come.
 */
static void
test_tick_runs_on_a_fiber_and_skips(void)
{
	g_autoptr(VentureDatabase) database = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(VentureFiberTick) tick = venture_fiber_tick_new("probe", tick_probe_run);
	TickProbe probe = { NULL, NULL, 0, 0, 0 };
	VentureFiberHold *gate;
	guint before = venture_fiber_count();
	guint timer;

	g_assert_nonnull(database);
	probe.database = database;
	probe.tick = tick;
	venture_database_set_statement_delay(database, 20);

	/* Held by this plain stack, at depth 0, so the run waits for it. */
	gate = venture_fiber_hold("tick-probe", NULL);
	g_assert_nonnull(gate);

	g_assert_true(venture_fiber_tick_fire(tick, database, &probe, NULL));
	g_assert_true(venture_fiber_tick_is_running(tick));
	/* Not started yet, and already alive: skipped. */
	g_assert_false(venture_fiber_tick_fire(tick, database, &probe, NULL));
	g_assert_cmpuint(venture_fiber_tick_get_skipped(tick), ==, 1);
	g_assert_cmpuint(probe.runs, ==, 0);

	spin_until(tick_probe_parked, NULL);
	g_assert_cmpuint(probe.runs, ==, 1);
	g_assert_cmpuint(probe.on_fiber, ==, 1);
	g_assert_cmpuint(probe.statements, >=, 1);

	/* A real timer, while the run waits: every tick skipped. */
	timer = g_timeout_add(2, tick_probe_source, &probe);
	spin_until(tick_probe_skipped_thrice, &probe);
	g_source_remove(timer);
	g_assert_cmpuint(venture_fiber_tick_get_skipped(tick), >=, 3);
	g_assert_cmpuint(venture_fiber_tick_get_started(tick), ==, 1);
	g_assert_cmpuint(probe.runs, ==, 1);

	venture_fiber_release(gate);
	spin_until(tick_probe_idle, &probe);
	g_assert_false(venture_fiber_tick_is_running(tick));

	/* Finished: the next tick runs again, on a fiber of its own. */
	g_assert_true(venture_fiber_tick_fire(tick, database, &probe, NULL));
	spin_until(tick_probe_idle, &probe);
	g_assert_cmpuint(probe.runs, ==, 2);
	g_assert_cmpuint(probe.on_fiber, ==, 2);
	g_assert_cmpuint(venture_fiber_tick_get_started(tick), ==, 2);
	g_assert_cmpuint(venture_fiber_count(), ==, before);
	venture_database_set_statement_delay(database, 0);
}

typedef struct
{
	GString		*log;
	guint		 on_fiber;
	VentureFiber	*fiber;		/* the drain's, the same for every item */
	gboolean	 same_fiber;
} SerialLog;

typedef struct
{
	SerialLog	*log;
	gchar		 name;
	gboolean	 wait;		/* wait for the "serial-gate" key first */
} SerialItemProbe;

static void
serial_probe_run(gpointer data)
{
	SerialItemProbe *item = data;
	SerialLog *log = item->log;

	if (item->wait)
	{
		g_autoptr(VentureFiberHold) hold = venture_fiber_hold("serial-gate", NULL);

		g_assert_nonnull(hold);
	}
	if (NULL != venture_fiber_current())
		log->on_fiber++;
	if (NULL == log->fiber)
		log->fiber = venture_fiber_current();
	else if (log->fiber != venture_fiber_current())
		log->same_fiber = FALSE;
	g_string_append_c(log->log, item->name);
}

static gboolean
serial_parked(gpointer data)
{
	(void)data;
	return venture_fiber_hold_waiting("serial-gate") == 1;
}

static gboolean
serial_four(gpointer data)
{
	return ((SerialLog *)data)->log->len == 4;
}

/*
 * Completions pushed to a serial queue are applied in the order they were
 * pushed, by one fiber: one pushed while the drain waits part-way joins
 * the end of its queue instead of starting beside it.
 */
static void
test_serial_applies_in_order(void)
{
	g_autoptr(VentureDatabase) database = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(VentureFiberSerial) serial = venture_fiber_serial_new("probe");
	SerialLog log = { g_string_new(NULL), 0, NULL, TRUE };
	SerialItemProbe items[4] = {
		{ &log, 'a', TRUE }, { &log, 'b', FALSE }, { &log, 'c', FALSE }, { &log, 'd', FALSE }
	};
	VentureFiberHold *gate;
	guint before = venture_fiber_count();

	gate = venture_fiber_hold("serial-gate", NULL);
	g_assert_nonnull(gate);
	venture_fiber_serial_push(serial, database, serial_probe_run, &items[0], NULL);
	venture_fiber_serial_push(serial, database, serial_probe_run, &items[1], NULL);
	spin_until(serial_parked, NULL);
	g_assert_cmpstr(log.log->str, ==, "");
	g_assert_cmpuint(venture_fiber_count(), ==, before + 1);

	venture_fiber_serial_push(serial, database, serial_probe_run, &items[2], NULL);
	venture_fiber_serial_push(serial, database, serial_probe_run, &items[3], NULL);
	/* Still the one drain. */
	g_assert_cmpuint(venture_fiber_count(), ==, before + 1);

	venture_fiber_release(gate);
	spin_until(serial_four, &log);
	g_assert_cmpstr(log.log->str, ==, "abcd");
	g_assert_cmpuint(log.on_fiber, ==, 4);
	g_assert_true(log.same_fiber);
	g_assert_cmpuint(venture_fiber_count(), ==, before);
	g_string_free(log.log, TRUE);
}

typedef struct
{
	gboolean	 called;
	gboolean	 on_fiber;
	gint		 value;
} ReadyProbe;

static void
ready_probe_done(GObject *source, GAsyncResult *result, gpointer data)
{
	ReadyProbe *probe = data;

	(void)source;
	probe->called = TRUE;
	probe->on_fiber = (NULL != venture_fiber_current());
	probe->value = (gint)g_task_propagate_int(G_TASK(result), NULL);
}

static gboolean
ready_probe_called(gpointer data)
{
	return ((ReadyProbe *)data)->called;
}

/* Completes @task from the main loop, as an asynchronous call does. */
static gboolean
ready_probe_return(gpointer data)
{
	g_task_return_int(G_TASK(data), 42);
	return G_SOURCE_REMOVE;
}

/*
 * venture_fiber_ready() runs a call's callback on a fiber of its own when
 * the default context dispatches it; inside a plain stack's private wait
 * context it runs in place, since the fiber could not start until that
 * wait ended, and the wait would never end.
 */
static void
test_ready_callback_on_a_fiber(void)
{
	g_autoptr(VentureDatabase) database = venture_database_new("sqlite://:memory:", NULL);
	ReadyProbe probe = { FALSE, FALSE, 0 };
	guint before = venture_fiber_count();

	{
		g_autoptr(GTask) task = g_task_new(NULL, NULL, venture_fiber_ready,
			venture_fiber_ready_new(database, ready_probe_done, &probe));

		g_idle_add(ready_probe_return, task);
		spin_until(ready_probe_called, &probe);
	}
	g_assert_true(probe.called);
	g_assert_true(probe.on_fiber);
	g_assert_cmpint(probe.value, ==, 42);
	g_assert_cmpuint(venture_fiber_count(), ==, before);

	/* A private context, as a plain-stack wait pushes: in place. */
	{
		g_autoptr(GMainContext) context = g_main_context_new();
		ReadyProbe inner = { FALSE, FALSE, 0 };
		GTask *task;
		GSource *source;

		g_main_context_push_thread_default(context);
		task = g_task_new(NULL, NULL, venture_fiber_ready,
			venture_fiber_ready_new(database, ready_probe_done, &inner));
		source = g_idle_source_new();
		g_source_set_callback(source, ready_probe_return, task, g_object_unref);
		g_source_attach(source, context);
		g_source_unref(source);
		while (!inner.called)
			g_main_context_iteration(context, TRUE);
		g_main_context_pop_thread_default(context);
		g_assert_false(inner.on_fiber);
		g_assert_cmpint(inner.value, ==, 42);
	}
}

typedef struct
{
	gboolean	 ran;
} SpawnProbe;

static void
spawn_probe_run(gpointer data)
{
	((SpawnProbe *)data)->ran = TRUE;
}

/*
 * A background fiber does not start while a stack holds the writer turn
 * across a return to the loop (here: this plain stack's open transaction,
 * as a nested loop inside one would): its first statement would meet a
 * turn it cannot have. It starts once the turn is given back.
 */
static void
test_spawn_waits_out_a_held_turn(void)
{
	g_autoptr(VentureDatabase) database = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(GError) error = NULL;
	SpawnProbe probe = { FALSE };
	gint64 until;

	g_assert_true(venture_database_begin(database, &error));
	g_assert_no_error(error);
	g_assert_true(venture_database_turn_is_held(database));
	g_assert_true(venture_fiber_spawn(database, spawn_probe_run, &probe, NULL));
	until = g_get_monotonic_time() + 50 * G_TIME_SPAN_MILLISECOND;
	while (g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, FALSE);
	g_assert_false(probe.ran);

	g_assert_true(venture_database_commit(database, &error));
	g_assert_no_error(error);
	g_assert_false(venture_database_turn_is_held(database));
	until = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
	while (!probe.ran && g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, TRUE);
	g_assert_true(probe.ran);
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	venture_fiber_init();
	g_test_add_func("/fiber/yield-and-wake", test_yield_and_wake);
	g_test_add_func("/fiber/nested-dispatch-is-not-the-fiber", test_nested_dispatch_is_not_the_fiber);
	g_test_add_func("/fiber/count", test_count);
	g_test_add_func("/fiber/current-on-another-thread", test_current_on_another_thread);
	g_test_add_func("/fiber/deep-stack", test_deep_stack);
	g_test_add_func("/fiber/stack-context-is-not-shared", test_stack_context_is_not_shared);
	g_test_add_func("/fiber/hold/one-at-a-time", test_hold_one_at_a_time);
	g_test_add_func("/fiber/hold/waits-for-transaction-end", test_hold_waits_for_transaction_end);
	g_test_add_func("/fiber/hold/waits-for-outermost-end", test_hold_waits_for_outermost_end);
	g_test_add_func("/fiber/hold/plain-does-not-wait", test_hold_plain_does_not_wait);
	g_test_add_func("/fiber/tick/runs-on-a-fiber-and-skips-while-alive", test_tick_runs_on_a_fiber_and_skips);
	g_test_add_func("/fiber/serial/applies-in-order", test_serial_applies_in_order);
	g_test_add_func("/fiber/ready/callback-on-a-fiber", test_ready_callback_on_a_fiber);
	g_test_add_func("/fiber/spawn/waits-out-a-held-turn", test_spawn_waits_out_a_held_turn);
	return g_test_run();
}
