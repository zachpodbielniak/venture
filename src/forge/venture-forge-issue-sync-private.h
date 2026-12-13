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
 * that becomes done or cancelled, or reopens from either, is marked on the
 * link in the save's own transaction, queued and sent to its issue on a
 * fiber of its own, the forge calls themselves on a worker thread. No
 * forge call runs on the saving request. Idempotent.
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
 * Starts the retry sweep: once at once, then every
 * VENTURE_FORGE_ISSUE_SYNC_SWEEP_SECONDS, a transition whose next attempt
 * is due is tried again -- among them one a stop left owing, which the
 * ticket's save marked on the link in its own transaction (VENTURE #372).
 * The web server starts it with its other timers.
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
 *   call in flight, ticket page actions included -- what a test waits on
 *   reaching zero
 */
guint
venture_forge_issue_sync_busy(VentureContext *context);

/*
 * The ticket page's two forge buttons, off the request (VENTURE #371).
 *
 * "File upstream" and "Create the branch" used to call the synchronous
 * forge client on the request's own fiber, so a slow or unreachable forge
 * held that request -- and the writer turn a POST takes -- for the whole
 * HTTP timeout. Now the route checks what it can without the forge, builds
 * the client, and hands the call here: it runs on a worker thread, a new
 * fiber records the answer on the ticket's link, and the route redirects
 * at once. The ticket page shows the action as under way, then the issue
 * or branch, or the error.
 */

/*
 * VentureForgeTicketAction:
 * @VENTURE_FORGE_TICKET_ACTION_NONE: nothing under way
 * @VENTURE_FORGE_TICKET_ACTION_FILE: filing the ticket as an issue
 * @VENTURE_FORGE_TICKET_ACTION_BRANCH: creating the ticket's branch
 *
 * A forge call a ticket's page asked for.
 */
typedef enum
{
	VENTURE_FORGE_TICKET_ACTION_NONE = 0,
	VENTURE_FORGE_TICKET_ACTION_FILE,
	VENTURE_FORGE_TICKET_ACTION_BRANCH
} VentureForgeTicketAction;

/*
 * venture_forge_issue_sync_file_issue:
 * @context: the context
 * @ticket: the ticket, read on the request
 * @repo_id: its repository
 * @client: the forge's client (a reference is taken)
 * @repo_name: the repository, owner/name
 * @actor: (nullable): who asked; the link is saved as them
 *
 * Files @ticket as an issue upstream: the call runs on a worker, and the
 * issue's number and address are written to the ticket's link (made if
 * there is none) by a fiber of its own. Returns at once.
 *
 * Returns: %FALSE when an action for @ticket is already under way, and
 *   nothing new was started -- a second press of the button
 */
gboolean
venture_forge_issue_sync_file_issue(
	VentureContext		*context,
	VentureEntity		*ticket,
	gint64			 repo_id,
	VentureForgeClient	*client,
	const gchar		*repo_name,
	const VentureActor	*actor
);

/*
 * venture_forge_issue_sync_create_branch:
 * @context: the context
 * @ticket: the ticket, read on the request
 * @repo_id: its repository
 * @client: the forge's client (a reference is taken)
 * @repo_name: the repository, owner/name
 * @branch: the branch to make
 * @base: the branch to make it from
 * @actor: (nullable): who asked; the link is saved as them
 *
 * Creates @branch on the forge unless it is there already, on a worker,
 * and writes it to the ticket's link (made if there is none) from a fiber
 * of its own. Returns at once.
 *
 * Returns: %FALSE when an action for @ticket is already under way
 */
gboolean
venture_forge_issue_sync_create_branch(
	VentureContext		*context,
	VentureEntity		*ticket,
	gint64			 repo_id,
	VentureForgeClient	*client,
	const gchar		*repo_name,
	const gchar		*branch,
	const gchar		*base,
	const VentureActor	*actor
);

/*
 * venture_forge_issue_sync_ticket_action:
 * @context: the context
 * @ticket_id: a ticket
 * @out_error: (out) (optional) (transfer full) (nullable): why the last
 *   action for @ticket_id failed, until another is asked for
 *
 * What the ticket's page shows of its forge buttons. Kept in memory: an
 * action cut off by a restart is simply not under way any more, and the
 * button is there to press again.
 *
 * Returns: the action under way for @ticket_id, if any
 */
VentureForgeTicketAction
venture_forge_issue_sync_ticket_action(
	VentureContext	 *context,
	gint64		  ticket_id,
	gchar		**out_error
);

G_END_DECLS

#endif /* VENTURE_FORGE_ISSUE_SYNC_PRIVATE_H */
