/*
 * venture-parallel.h - The render pool: pure-data work on a request's own
 * records, off the main thread
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef VENTURE_PARALLEL_H
#define VENTURE_PARALLEL_H

#if !defined(VENTURE_INSIDE) && !defined(VENTURE_COMPILATION)
#error "Only <venture.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * VentureParallelFunc:
 * @user_data: (closure): the job's data
 *
 * A render job's body, run on a pool thread. It may touch only its own
 * data and what never changes after start-up or carries its own lock.
 */
typedef void (*VentureParallelFunc)(gpointer user_data);

/**
 * VentureParallelDoneFunc:
 * @user_data: (closure): the job's data
 *
 * Runs on the main context of the thread that installed the pool, after
 * the job's body.
 */
typedef void (*VentureParallelDoneFunc)(gpointer user_data);

/**
 * venture_parallel_install:
 * @workers: pool threads, at least 1
 *
 * Starts the render pool, owned by the calling thread. There is no gate
 * any more (VENTURE #98 step 5): a job runs beside the main thread, so it
 * may touch only its own data -- records a request already holds -- and
 * data that never changes after start-up (frozen type metadata) or
 * carries its own lock (the currency registry).
 *
 * Installs are counted: a second server in the same process shares the
 * first install's pool, and each install is matched by one
 * venture_parallel_uninstall().
 */
void
venture_parallel_install(guint workers);

/**
 * venture_parallel_uninstall:
 *
 * Drops one install. The last waits for every queued job's body to
 * finish and stops the pool. Call it on the owner's thread. Done
 * callbacks of jobs that finished are still dispatched on the owner's
 * main context afterwards.
 */
void
venture_parallel_uninstall(void);

/**
 * venture_parallel_is_installed:
 *
 * Returns: %TRUE between venture_parallel_install() and
 *   venture_parallel_uninstall()
 */
gboolean
venture_parallel_is_installed(void);

/**
 * venture_parallel_submit:
 * @func: (scope async) (closure user_data): the job's body, run on a pool thread
 * @done: (scope async) (nullable) (closure user_data): run afterwards on the owner's main context
 * @user_data: data for both
 *
 * Queues a render job.
 */
void
venture_parallel_submit(
	VentureParallelFunc	 func,
	VentureParallelDoneFunc	 done,
	gpointer		 user_data
);

/**
 * venture_parallel_run:
 * @func: (scope call) (closure user_data): the work
 * @user_data: its data
 *
 * Runs @func on the render pool and returns once it has: a fiber on the
 * pool's owner thread yields meanwhile, so the main loop runs other
 * requests. A plain stack, a thread that is not the owner, or a process
 * with no pool runs @func in place.
 */
void
venture_parallel_run(
	VentureParallelFunc	 func,
	gpointer		 user_data
);

/**
 * venture_parallel_get_jobs_run:
 *
 * Returns: how many job bodies have finished since startup
 */
guint64
venture_parallel_get_jobs_run(void);

/**
 * venture_parallel_get_max_concurrent:
 *
 * Returns: the most job bodies that have run at once
 */
guint
venture_parallel_get_max_concurrent(void);

G_END_DECLS

#endif /* VENTURE_PARALLEL_H */
