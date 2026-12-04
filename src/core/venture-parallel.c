/*
 * venture-parallel.c - The render pool: pure-data work on a request's own
 * records, off the main thread
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file used to hold the read-worker gate: a reader-writer lock the
 * main thread held at all times except while its loop slept, so worker
 * threads could run VENTURE's own read path without anybody proving that
 * path thread-safe. VENTURE #98 step 5 removed it. Statements run on their
 * connections' own threads and a fiber yields while they do, and records
 * are built there too (docs/architecture.org, "Step 5 addendum"); nothing
 * VENTURE-shared is left for a gate to fence.
 *
 * What is kept is the part that never needed the gate: turning a page of
 * records a request already holds into JSON. A job here touches only its
 * own data and what never changes after start-up (frozen type metadata)
 * or carries its own lock (the currency registry), so it runs beside the
 * main thread freely. Its done callback runs on the main context.
 */

#include "venture.h"
#include "core/venture-fiber-private.h"

typedef struct
{
	VentureParallelFunc	 func;
	VentureParallelDoneFunc	 done;
	gpointer		 user_data;
} Job;

static GMutex		 pool_lock;
static GThreadPool	*pool_workers;
static GMainContext	*pool_context;
static GThread		*pool_owner;
static guint		 pool_installs;		/* servers sharing the pool */
static guint		 pool_running;		/* under pool_lock */
static guint		 pool_max_running;	/* under pool_lock */
static guint64		 pool_jobs_run;		/* atomic */

static gboolean
job_done(gpointer data)
{
	Job *job = data;

	if (NULL != job->done)
		job->done(job->user_data);
	return G_SOURCE_REMOVE;
}

static void
job_run(gpointer data, gpointer pool_data)
{
	Job *job = data;
	GSource *source;

	(void)pool_data;
	g_mutex_lock(&pool_lock);
	pool_running++;
	pool_max_running = MAX(pool_max_running, pool_running);
	g_mutex_unlock(&pool_lock);

	job->func(job->user_data);

	g_mutex_lock(&pool_lock);
	pool_running--;
	g_mutex_unlock(&pool_lock);
	__atomic_add_fetch(&pool_jobs_run, 1, __ATOMIC_RELAXED);

	/*
	 * Always a source on the main context, never
	 * g_main_context_invoke_full(): that calls the function right here,
	 * on this worker, whenever no thread owns the context at the moment,
	 * and the done callback belongs to the main thread.
	 */
	source = g_idle_source_new();
	g_source_set_priority(source, G_PRIORITY_DEFAULT);
	g_source_set_callback(source, job_done, job, g_free);
	g_source_set_static_name(source, "venture-render-done");
	g_source_attach(source, pool_context);
	g_source_unref(source);
}

void
venture_parallel_install(guint workers)
{
	g_autoptr(GError) error = NULL;

	g_return_if_fail(workers > 0);

	/* A second server in the same process shares the pool the first
	 * started. */
	if (NULL != pool_owner)
	{
		g_return_if_fail(g_thread_self() == pool_owner);
		pool_installs++;
		return;
	}
	pool_installs = 1;
	pool_owner = g_thread_self();
	pool_context = g_main_context_ref(g_main_context_default());
	pool_workers = g_thread_pool_new(job_run, NULL, (gint)workers, FALSE, &error);
	if (NULL == pool_workers)
		g_error("Cannot start %u render workers: %s", workers, error->message);
}

void
venture_parallel_uninstall(void)
{
	g_return_if_fail(g_thread_self() == pool_owner);

	if (--pool_installs > 0)
		return;

	/* Every queued job runs to the end; their done callbacks are still
	 * dispatched on the main context afterwards. */
	g_thread_pool_free(g_steal_pointer(&pool_workers), FALSE, TRUE);
	pool_owner = NULL;
	g_clear_pointer(&pool_context, g_main_context_unref);
}

gboolean
venture_parallel_is_installed(void)
{
	return NULL != pool_owner;
}

void
venture_parallel_submit(
	VentureParallelFunc	 func,
	VentureParallelDoneFunc	 done,
	gpointer		 user_data
){
	g_autoptr(GError) error = NULL;
	Job *job;

	g_return_if_fail(NULL != func);
	g_return_if_fail(NULL != pool_workers);

	job = g_new0(Job, 1);
	job->func = func;
	job->done = done;
	job->user_data = user_data;
	if (!g_thread_pool_push(pool_workers, job, &error))
		g_error("Cannot queue a render job: %s", error->message);
}

/* What venture_parallel_run() waits on, on the waiting fiber's stack. */
typedef struct
{
	VentureParallelFunc	 func;
	gpointer		 user_data;
	VentureFiber		*fiber;
	gboolean		 done;
} RunWait;

static void
run_wait_body(gpointer data)
{
	RunWait *wait = data;

	wait->func(wait->user_data);
}

static void
run_wait_done(gpointer data)
{
	RunWait *wait = data;
	VentureFiber *fiber = g_steal_pointer(&wait->fiber);

	wait->done = TRUE;
	if (NULL != fiber)
		venture_fiber_wake(fiber);
}

void
venture_parallel_run(
	VentureParallelFunc	 func,
	gpointer		 user_data
){
	RunWait wait;
	GMainContext *context;

	g_return_if_fail(NULL != func);

	/* Inline unless a fiber on the pool's owner thread can yield for it:
	 * a plain stack has no loop to give back, and the done callback is
	 * dispatched only by the default context. */
	context = g_main_context_get_thread_default();
	if (NULL == pool_workers || NULL == venture_fiber_current() ||
	    g_thread_self() != pool_owner ||
	    (NULL != context && context != g_main_context_default()))
	{
		func(user_data);
		return;
	}

	wait.func = func;
	wait.user_data = user_data;
	wait.fiber = venture_fiber_current();
	wait.done = FALSE;
	venture_parallel_submit(run_wait_body, run_wait_done, &wait);
	/* Not a statement: the fiber's writer turn is parked meanwhile, as
	 * for any other yield (docs/architecture.org, "The writer turn"). */
	while (!wait.done)
	{
		venture_fiber_yield();
		if (!wait.done)
			wait.fiber = venture_fiber_current();
	}
}

guint64
venture_parallel_get_jobs_run(void)
{
	return __atomic_load_n(&pool_jobs_run, __ATOMIC_RELAXED);
}

guint
venture_parallel_get_max_concurrent(void)
{
	guint max;

	g_mutex_lock(&pool_lock);
	max = pool_max_running;
	g_mutex_unlock(&pool_lock);
	return max;
}
