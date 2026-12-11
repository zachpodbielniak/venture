/*
 * venture-forge-issue-sync-private.h - A ticket's state, sent to its issue
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The VENTURE -> forge half of issue sync (VENTURE #271); the webhook route
 * is the other half. See docs/forge.org, "Issue state, both ways".
 *
 * Private: the daemon, the webhook route and the tests use it, and nothing
 * here is a binding's business.
 */

#ifndef VENTURE_FORGE_ISSUE_SYNC_PRIVATE_H
#define VENTURE_FORGE_ISSUE_SYNC_PRIVATE_H

#include <venture.h>

G_BEGIN_DECLS

/*
 * The mark the webhook route puts on a ticket it is about to save because
 * the forge closed or reopened the issue. A save carrying it queues no
 * sync: the issue is already in the state the ticket is taking.
 */
#define VENTURE_FORGE_ISSUE_SYNC_FROM_FORGE "venture-forge-issue-sync-from-forge"

/* How often the daemon retries a waiting transition, and the most times. */
#define VENTURE_FORGE_ISSUE_SYNC_SWEEP_SECONDS (30)
#define VENTURE_FORGE_ISSUE_SYNC_MAX_ATTEMPTS (8)

/*
 * venture_forge_issue_sync_install:
 * @context: the context
 *
 * Watches every ticket save, from any writer: a ticket with a forge link
 * that becomes done or cancelled, or reopens from either, is queued and
 * sent to its issue on a fiber of its own, the forge calls themselves on
 * a worker thread. Nothing of it runs on the saving request. Idempotent.
 */
void
venture_forge_issue_sync_install(VentureContext *context);

/*
 * venture_forge_issue_sync_shutdown:
 * @context: the context
 *
 * Stops the sync: nothing new is queued or started, a forge call in
 * flight is left to finish on its worker and its answer is dropped. Does
 * not wait. Called from the context's dispose.
 */
void
venture_forge_issue_sync_shutdown(VentureContext *context);

/*
 * venture_forge_issue_sync_start:
 * @context: the context
 *
 * Starts the retry sweep: every VENTURE_FORGE_ISSUE_SYNC_SWEEP_SECONDS, a
 * transition whose next attempt is due is tried again. The web server
 * starts it with its other timers.
 */
void
venture_forge_issue_sync_start(VentureContext *context);

/*
 * venture_forge_issue_sync_stop:
 * @context: the context
 *
 * Stops the retry sweep.
 */
void
venture_forge_issue_sync_stop(VentureContext *context);

/*
 * venture_forge_issue_sync_run_due:
 * @context: the context
 * @now: (nullable): the time to judge "due" against; %NULL for now
 *
 * One pass of the retry sweep, here and now: every link with a waiting
 * transition whose next attempt is at or before @now is tried again.
 *
 * Returns: how many were started
 */
guint
venture_forge_issue_sync_run_due(
	VentureContext	*context,
	GDateTime	*now
);

/*
 * venture_forge_issue_sync_kick_link:
 * @context: the context
 * @link_id: a ticket link
 *
 * Tries @link_id's sync now, whether or not anything is waiting: what a
 * retried job does. Sends nothing when the issue already matches.
 */
void
venture_forge_issue_sync_kick_link(
	VentureContext	*context,
	gint64		 link_id
);

/*
 * venture_forge_issue_sync_busy:
 * @context: the context
 *
 * Returns: how many syncs are queued, waiting for a fiber, or have a forge
 *   call in flight -- what a test waits on reaching zero
 */
guint
venture_forge_issue_sync_busy(VentureContext *context);

G_END_DECLS

#endif /* VENTURE_FORGE_ISSUE_SYNC_PRIVATE_H */
