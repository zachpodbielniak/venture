/*
 * venture-work-service.h - Running a coding agent against a ticket
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A run takes minutes. Everything else in VENTURE takes milliseconds and
 * runs on one main loop, so a run cannot live there: htmx-glib's handlers
 * return a response directly and cannot yield, and podomation's dispatch
 * blocks its caller. This service therefore owns the only background thread
 * in the program.
 *
 * Three rules keep that thread from becoming a source of races, and the
 * third is the one worth stating loudly:
 *
 * 1. The agent thread runs its own #GMainContext. Every subprocess, timer
 *    and provider callback belonging to a run attaches there, so the
 *    server's loop never waits on any of them.
 *
 * 2. The agent thread never touches #VentureDatabase, #VentureAutomation or
 *    any #VentureEntity. Writing a record emits `entity-saved`, whose
 *    automation handler enters podomation, which runs a nested main loop on
 *    the *default* context -- driving that from a second thread is a
 *    context-ownership failure, not merely a data race, and the database's
 *    mutex would not help.
 *
 * 3. State crosses as plain data. A job goes out as a struct of strings and
 *    scalars; progress comes back the same way and is applied to the run
 *    record on the main thread, which is the only place a record is ever
 *    written.
 */

#ifndef VENTURE_WORK_SERVICE_H
#define VENTURE_WORK_SERVICE_H

#if !defined(VENTURE_INSIDE) && !defined(VENTURE_COMPILATION)
#error "Only <venture.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

#define VENTURE_TYPE_WORK_SERVICE (venture_work_service_get_type())

G_DECLARE_FINAL_TYPE(VentureWorkService, venture_work_service,
                     VENTURE, WORK_SERVICE, GObject)

/**
 * venture_work_service_new:
 * @context: the wiring
 * @error: (out) (optional): return location for a #GError
 *
 * Creates the service and starts its thread.
 *
 * Returns %NULL with %VENTURE_ERROR_CONFIG when runs are disabled, which is
 * the default and a normal state rather than a failure -- the rest of the
 * forge integration works without this.
 *
 * Any run left in flight by a previous process is reconciled here, before
 * the thread starts and whether or not runs are enabled. Nothing is
 * resumed: nobody observed how those runs ended, so nothing may be
 * concluded from them. A run done outside VENTURE and one waiting for a
 * person to start it are not in flight here and are left as they are.
 *
 * Returns: (transfer full) (nullable): the service, or %NULL
 */
VentureWorkService *
venture_work_service_new(
	VentureContext	 *context,
	GError		**error
);

/**
 * venture_work_service_start_for_ticket:
 * @self: a #VentureWorkService
 * @ticket_id: the ticket to work on
 * @requested_by: (nullable): who asked, for the record
 * @error: (out) (optional): return location for a #GError
 *
 * Queues a run against @ticket_id, if a rule allows one.
 *
 * Returns the id of the #VentureForgeRun that was created. The run has not
 * started when this returns and will not have started when the request that
 * called it has been answered -- that is the point.
 *
 * When the rule asks before running, the run is only written down: queued,
 * with no start time, until venture_work_service_start_waiting().
 *
 * Refuses with %VENTURE_ERROR_CONFLICT when a run for that ticket is already
 * live or waiting, when as many runs as `forge.run_concurrency` allows are,
 * and when the rule has started its runs for the day; with
 * %VENTURE_ERROR_NOT_FOUND when no rule governs it.
 *
 * Returns: the run's id, or 0 on error
 */
gint64
venture_work_service_start_for_ticket(
	VentureWorkService	 *self,
	gint64			  ticket_id,
	const gchar		 *requested_by,
	GError			**error
);

/**
 * venture_work_service_start_waiting:
 * @self: a #VentureWorkService
 * @run_id: a run its rule queued for a person to start
 * @actor: (nullable): who is starting it, for the record
 * @error: (out) (optional): return location for a #GError
 *
 * Starts a run that was waiting because its rule has `require_approval`.
 *
 * The budget, the rule, its daily limit and the concurrency are asked
 * again, as they are now. That the caller is a person is for the caller to
 * have established; the `start` action on a run does.
 *
 * Returns: %TRUE if the run was handed to the agent thread
 */
gboolean
venture_work_service_start_waiting(
	VentureWorkService	 *self,
	gint64			  run_id,
	const VentureActor	 *actor,
	GError			**error
);

/**
 * venture_work_actions_register:
 * @database: the database whose actions to add to
 *
 * Registers the `start` action on `forge_run`: the button on the run's page
 * that starts a run waiting for a person.
 */
void
venture_work_actions_register(VentureDatabase *database);

/**
 * venture_work_service_cancel:
 * @self: a #VentureWorkService
 * @run_id: the run to stop
 *
 * Stops a run, waiting, queued or in flight. Always allowed and always idempotent: a
 * caller who wants a run stopped should not have to know how far it got.
 *
 * Returns: %TRUE if a run was found to stop
 */
gboolean
venture_work_service_cancel(
	VentureWorkService	*self,
	gint64			 run_id
);

/**
 * venture_work_service_count_live:
 * @self: a #VentureWorkService
 *
 * Returns: how many runs are queued or in flight
 */
guint
venture_work_service_count_live(VentureWorkService *self);

/**
 * VentureAgentSessionSpec:
 * @name: what the session is for
 * @provider: legacy request label, retained until the first turn; use "organization"
 * @model: (nullable): legacy display hint; execution uses the organization's coding model
 * @effort: (nullable): legacy display hint; executable providers are never inferred
 * @workspace: (nullable): an absolute path on this machine to work in,
 *   which must lie under one of `forge.workspace_roots`
 * @repo_id: a forge_repo to clone instead, or 0
 * @ticket_id: a ticket the session is about, or 0
 * @organization_id: explicit data, workspace and coding-provider owner
 * @user_id: who opened it
 *
 * How a session is to be opened. Exactly one of @workspace and @repo_id
 * carries the working directory; a session with neither talks to the
 * provider with no directory at all, which is useful for planning and
 * useless for editing code.
 */
typedef struct
{
	const gchar	*name;
	const gchar	*provider;
	const gchar	*model;
	const gchar	*effort;
	const gchar	*workspace;
	gint64		 repo_id;
	gint64		 ticket_id;
	gint64		 organization_id;
	gint64		 user_id;
} VentureAgentSessionSpec;

/**
 * venture_work_service_session_open:
 * @self: a #VentureWorkService
 * @spec: what to open
 * @error: (out) (optional): return location for a #GError
 *
 * Opens a harness session and records it.
 *
 * The workspace is settled here, on the main thread, because deciding it
 * means reading configuration and a repository record. A path outside
 * `forge.workspace_roots` is refused rather than clamped: a session that
 * quietly worked somewhere other than where it was told to is worse than
 * one that did not start.
 *
 * A session on a repository gets a directory of its own under the state
 * directory. Nothing is cloned yet: its first turn does that, with the
 * repository's credentials and on a new branch, as a run's does.
 *
 * Returns: the session's id, or 0 on error
 */
gint64
venture_work_service_session_open(
	VentureWorkService		 *self,
	const VentureAgentSessionSpec	 *spec,
	GError				**error
);

/**
 * venture_work_service_session_send:
 * @self: a #VentureWorkService
 * @session_id: an open session
 * @prompt: what to ask the agent to do
 * @error: (out) (optional): return location for a #GError
 *
 * Sends one turn, asynchronously.
 *
 * The turn is stored before the agent sees it and the reply is stored
 * when it arrives; in between, whatever the provider emits is reported
 * through #VentureWorkService::session-output. A session whose agent
 * state was lost to a restart rebuilds it from the stored turns, so a
 * conversation survives the server that was having it.
 *
 * Returns: %TRUE if the turn was accepted
 */
gboolean
venture_work_service_session_send(
	VentureWorkService	 *self,
	gint64			  session_id,
	const gchar		 *prompt,
	GError			**error
);

/**
 * venture_work_service_session_close:
 * @self: a #VentureWorkService
 * @session_id: a session
 *
 * Ends a session, cancelling a turn in flight and dropping the agent
 * state. A closed session stays closed, however the cancelled turn ends. A
 * cloned workspace is left where it is: the branch in it is
 * often the point of the session.
 */
void
venture_work_service_session_close(
	VentureWorkService	*self,
	gint64			 session_id
);

G_END_DECLS

#endif /* VENTURE_WORK_SERVICE_H */
