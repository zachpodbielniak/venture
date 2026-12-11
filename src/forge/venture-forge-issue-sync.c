/*
 * venture-forge-issue-sync.c - A ticket's state, sent to its issue
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The VENTURE -> forge half of issue sync (VENTURE #271). The webhook
 * route already moves a linked ticket when its issue is closed or
 * reopened upstream; this moves the issue when the ticket is done,
 * cancelled or reopened here:
 *
 *   done       one comment (the ticket, its resolution, its branch and
 *              pull request, the commits naming it) and state: closed
 *   cancelled  "closed as cancelled in VENTURE #N" and state: closed --
 *              or the comment alone, on a repository that leaves its
 *              issues open on cancel
 *   reopened   a comment and state: open, from done or cancelled to any
 *              open status
 *
 * The shape, and why:
 *
 * - The ticket's own save is never held up and never undone. A save
 *   validator notes the status the row had; the entity-saved handler,
 *   when the ticket crossed between open and done or cancelled, only
 *   queues its id. An idle hands the queue to a fiber of its own
 *   (venture_fiber_defer()), which reads the link, repository and ticket
 *   -- yielding, never on the main loop's own stack -- and hands the forge
 *   calls to a worker thread (g_task_run_in_thread()). The forge client is
 *   synchronous by design (venture-forge-client.h), which is exactly why
 *   it must never run on the main loop.
 *
 * - No fiber waits on the forge. The worker's answer comes back through
 *   venture_fiber_ready(), which runs the bookkeeping on a new fiber. A
 *   forge that stalls therefore holds nothing of VENTURE's: not the
 *   request, not a fiber shutdown would have to wait for. Shutdown sets a
 *   flag and cancels; a call still in flight finishes on its worker and
 *   its answer is dropped.
 *
 * - Every transition has a key, kind@version of the ticket when it was
 *   first queued, written to the link as sync-pending before any call is
 *   made. A retry is the same key. The comment is recorded against the key
 *   (sync-comment-key) as soon as it is posted, so a retry after the
 *   comment and before the state call does not comment twice, and a
 *   transition already sent in full (sync-transition) sends nothing.
 *
 * - The link remembers the issue's state as last sent or received
 *   (sync-state). The webhook route reads it: a close or reopen that
 *   matches is the echo of a change already applied and does not move the
 *   ticket. A ticket closed because the forge said so is saved with
 *   VENTURE_FORGE_ISSUE_SYNC_FROM_FORGE and queues nothing.
 *
 * - A failure (forge down, token revoked, issue gone) is logged, kept on
 *   the link as sync-error -- shown in the ticket's Code panel -- and
 *   retried with backoff by the daemon's sweep: 30 s doubling to an hour,
 *   eight attempts. A 404 is not retried: the issue is gone.
 *
 * - One link is synced by one call at a time. A transition that arrives
 *   while one is in flight is run again when that one finishes, so done
 *   then reopened quickly can never be applied out of order.
 */

#include "venture.h"
#include "core/venture-fiber-private.h"
#include "forge/venture-forge-issue-sync-private.h"

#include <string.h>

#define ISSUE_SYNC_KEY "venture-forge-issue-sync"
#define ISSUE_SYNC_WAS "venture-forge-issue-sync-was"
#define ISSUE_SYNC_BACKOFF_FIRST (30)
#define ISSUE_SYNC_BACKOFF_MAX (3600)
#define ISSUE_SYNC_COMMITS_MAX (20)

/* ── State ───────────────────────────────────────────────────────────── */

/*
 * One per context, reference-counted: the context holds one, and every
 * idle, fiber and forge call in flight holds its own, so whichever ends
 * last frees it. After the context is gone it is only ever asked whether
 * it is stopping.
 */
typedef struct
{
	gint		 refs;
	VentureContext	*context;	/* (unowned) NULL once shut down */
	VentureDatabase	*database;	/* (owned) */
	GCancellable	*cancellable;	/* (owned) */
	gboolean	 stopping;
	GHashTable	*queued;	/* ticket ids waiting for the idle */
	guint		 idle;		/* the idle that drains @queued */
	guint		 fibers;	/* fibers started and not finished */
	GHashTable	*in_flight;	/* link ids with a run under way */
	GHashTable	*again;		/* link ids to run once more after */
	guint		 sweep;		/* the retry timer */
	VentureFiberTick *tick;		/* the retry sweep's fiber */
} IssueSync;

static IssueSync *
issue_sync_ref(IssueSync *self)
{
	self->refs++;
	return self;
}

static void
issue_sync_unref(gpointer data)
{
	IssueSync *self = data;

	if (--self->refs > 0)
		return;
	g_clear_object(&self->database);
	g_clear_object(&self->cancellable);
	g_clear_pointer(&self->queued, g_hash_table_unref);
	g_clear_pointer(&self->in_flight, g_hash_table_unref);
	g_clear_pointer(&self->again, g_hash_table_unref);
	g_clear_pointer(&self->tick, venture_fiber_tick_unref);
	g_free(self);
}

static IssueSync *
issue_sync_of(VentureContext *context)
{
	return g_object_get_data(G_OBJECT(context), ISSUE_SYNC_KEY);
}

/* The actor a link's sync record is written as, for the audit trail. */
static const VentureActor *
issue_sync_actor(void)
{
	static VentureActor actor = {
		VENTURE_ACTOR_KIND_AUTOMATION, "forge-issue-sync", NULL, NULL, NULL
	};

	return &actor;
}

/* ── Transitions ─────────────────────────────────────────────────────── */

/* Which side of the line a status is on: 0 open, 1 done, 2 cancelled. */
static gint
status_side(VentureTicketStatus status)
{
	if (VENTURE_TICKET_STATUS_DONE == status)
		return 1;
	if (VENTURE_TICKET_STATUS_CANCELLED == status)
		return 2;
	return 0;
}

/* "done@7" -> "done"; NULL or a key with no @ gives the whole of it. */
static gchar *
key_kind(const gchar *key)
{
	const gchar *at;

	if (NULL == key)
		return NULL;
	at = strchr(key, '@');
	return (NULL != at) ? g_strndup(key, (gsize)(at - key)) : g_strdup(key);
}

/* Seconds before attempt @attempts + 1: 30, 60, 120 ... capped at an hour. */
static gint64
backoff_seconds(gint64 attempts)
{
	gint64 seconds = ISSUE_SYNC_BACKOFF_FIRST;

	while (attempts-- > 1 && seconds < ISSUE_SYNC_BACKOFF_MAX)
		seconds *= 2;
	return MIN(seconds, ISSUE_SYNC_BACKOFF_MAX);
}

/* ── The forge calls, on a worker ────────────────────────────────────── */

/*
 * Everything the worker needs, copied on the fiber: the worker touches no
 * record, no database and no context, only the client and these strings.
 * Its outcome is written back here and read once the task has returned.
 */
typedef struct
{
	IssueSync		*sync;		/* (owned) */
	gint64			 link_id;
	gchar			*key;
	VentureForgeClient	*client;	/* (owned) */
	gchar			*repo_name;
	gint64			 number;
	gchar			*comment;	/* NULL: already posted */
	gchar			*state;		/* NULL: no state call */
	gchar			*workspace;	/* commits are read here */
	gint64			 ticket_id;
	/* outcome */
	gboolean		 commented;
	gboolean		 state_done;
	GError			*error;
} SyncCall;

static void
sync_call_free(gpointer data)
{
	SyncCall *call = data;

	issue_sync_unref(call->sync);
	g_free(call->key);
	g_clear_object(&call->client);
	g_free(call->repo_name);
	g_free(call->comment);
	g_free(call->state);
	g_free(call->workspace);
	g_clear_error(&call->error);
	g_free(call);
}

/*
 * The commits naming #@ticket_id in the repository's checkout, one line
 * each, or NULL. On the worker: a git process is I/O. Best effort -- a
 * checkout that is missing or not a repository just has no commits to
 * list, and the comment goes without them.
 */
static gchar *
commits_naming(
	const gchar	*workspace,
	gint64		 ticket_id
){
	g_autofree gchar *grep = NULL;
	g_autofree gchar *limit = NULL;
	g_autofree gchar *out = NULL;
	g_autoptr(GError) error = NULL;
	gint status = 0;
	const gchar *argv[11];

	if (venture_string_is_empty(workspace) ||
	    !g_file_test(workspace, G_FILE_TEST_IS_DIR))
		return NULL;

	/* "#12" and not "#123": the number ends at a non-digit or the end. */
	grep = g_strdup_printf("--grep=#%" G_GINT64_FORMAT "([^0-9]|$)", ticket_id);
	limit = g_strdup_printf("-n%d", ISSUE_SYNC_COMMITS_MAX);
	argv[0] = "git";
	argv[1] = "-C";
	argv[2] = workspace;
	argv[3] = "log";
	argv[4] = "--all";
	argv[5] = "-E";
	argv[6] = grep;
	argv[7] = limit;
	argv[8] = "--format=- %h %s";
	argv[9] = "--no-color";
	argv[10] = NULL;

	if (!g_spawn_sync(NULL, (gchar **)argv, NULL,
	                  G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL,
	                  NULL, NULL, &out, NULL, &status, &error) ||
	    !g_spawn_check_wait_status(status, NULL) ||
	    venture_string_is_empty(out))
		return NULL;

	g_strchomp(out);
	return g_steal_pointer(&out);
}

static void
sync_call_thread(
	GTask		*task,
	gpointer	 source,
	gpointer	 data,
	GCancellable	*cancellable
){
	SyncCall *call = data;

	(void)source;

	/* The comment first: once the issue is closed, a comment on it
	 * still lands, but saying why it closed before it closes reads right
	 * on the forge's timeline. */
	if (NULL != call->comment)
	{
		g_autofree gchar *commits = commits_naming(call->workspace,
		                                           call->ticket_id);
		g_autofree gchar *body = NULL;

		body = (NULL != commits)
			? g_strdup_printf("%s\n\nCommits naming #%" G_GINT64_FORMAT
			                  ":\n%s", call->comment, call->ticket_id,
			                  commits)
			: g_strdup(call->comment);

		if (g_cancellable_set_error_if_cancelled(cancellable, &call->error))
			goto done;
		if (!venture_forge_client_comment_issue(call->client,
		                                        call->repo_name, call->number,
		                                        body, &call->error))
			goto done;
		call->commented = TRUE;
	}

	if (NULL != call->state)
	{
		if (g_cancellable_set_error_if_cancelled(cancellable, &call->error))
			goto done;
		if (!venture_forge_client_update_issue(call->client,
		                                       call->repo_name, call->number,
		                                       NULL, NULL, call->state,
		                                       &call->error))
			goto done;
		call->state_done = TRUE;
	}

done:
	g_task_return_boolean(task, TRUE);
}

/* ── One link ────────────────────────────────────────────────────────── */

static void link_sync(IssueSync *self, gint64 link_id);

/*
 * A run of @link_id has ended, with or without a forge call: it is no
 * longer in flight, and if another transition arrived meanwhile it runs
 * now, against whatever the ticket is by then.
 */
static void
link_sync_finished(
	IssueSync	*self,
	gint64		 link_id
){
	gint64 *key = &link_id;

	g_hash_table_remove(self->in_flight, key);
	if (g_hash_table_remove(self->again, key) && !self->stopping)
		link_sync(self, link_id);
}

/* Drops a waiting transition that has nothing left to send. */
static void
link_clear_pending(
	IssueSync		*self,
	VentureTicketLink	*link
){
	g_autofree gchar *pending = NULL;

	g_object_get(link, "sync-pending", &pending, NULL);
	if (NULL == pending)
		return;
	g_object_set(link, "sync-pending", NULL, "sync-retry-at", NULL, NULL);
	(void)venture_database_save(self->database, VENTURE_ENTITY(link),
	                            issue_sync_actor(), NULL);
}

/* The comment a transition posts, without the commits (the worker adds
 * those). */
static gchar *
comment_for(
	const gchar		*kind,
	gboolean		 leave_open,
	gint64			 ticket_id,
	const gchar		*title,
	const gchar		*resolution,
	VentureTicketStatus	 status,
	const gchar		*branch,
	gint64			 pull_number,
	const gchar		*pull_url
){
	GString *out = g_string_new(NULL);

	if (0 == g_strcmp0(kind, "done"))
	{
		g_string_append_printf(out, "Closed from VENTURE: ticket #%"
		                       G_GINT64_FORMAT " \"%s\" is done.", ticket_id,
		                       (NULL != title) ? title : "");
		g_string_append_printf(out, "\n\nResolution: %s",
		                       venture_string_is_empty(resolution)
		                           ? "none recorded" : resolution);
		if (!venture_string_is_empty(branch))
			g_string_append_printf(out, "\nBranch: %s", branch);
		if (0 != pull_number)
			g_string_append_printf(out, "\nPull request: #%" G_GINT64_FORMAT
			                       "%s%s", pull_number,
			                       venture_string_is_empty(pull_url) ? "" : " ",
			                       venture_string_is_empty(pull_url) ? "" : pull_url);
	}
	else if (0 == g_strcmp0(kind, "cancelled"))
	{
		g_string_append_printf(out, leave_open
			? "Cancelled in VENTURE #%" G_GINT64_FORMAT ". This repository "
			  "leaves cancelled issues open."
			: "Closed as cancelled in VENTURE #%" G_GINT64_FORMAT ".",
			ticket_id);
	}
	else
	{
		GEnumClass *klass = g_type_class_ref(VENTURE_TYPE_TICKET_STATUS);
		GEnumValue *value = g_enum_get_value(klass, (gint)status);

		g_string_append_printf(out, "Reopened from VENTURE: ticket #%"
		                       G_GINT64_FORMAT " is %s again.", ticket_id,
		                       (NULL != value) ? value->value_nick : "open");
		g_type_class_unref(klass);
	}

	return g_string_free(out, FALSE);
}

static void sync_call_done(GObject *source, GAsyncResult *result, gpointer data);

/*
 * Works out what @link_id's issue needs and, if anything, starts the forge
 * calls for it. On a fiber: every read here may yield, and after each
 * one the sync may have been shut down.
 *
 * Returns: %TRUE when a call was started (its answer finishes the run)
 */
static gboolean
link_sync_start(
	IssueSync	*self,
	gint64		 link_id
){
	g_autoptr(VentureEntity) link_record = NULL;
	g_autoptr(VentureEntity) repo = NULL;
	g_autoptr(VentureEntity) ticket = NULL;
	g_autoptr(VentureForgeClient) client = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *sync_state = NULL;
	g_autofree gchar *transition = NULL;
	g_autofree gchar *pending = NULL;
	g_autofree gchar *comment_key = NULL;
	g_autofree gchar *branch = NULL;
	g_autofree gchar *pull_url = NULL;
	g_autofree gchar *repo_name = NULL;
	g_autofree gchar *workspace = NULL;
	g_autofree gchar *title = NULL;
	g_autofree gchar *resolution = NULL;
	g_autofree gchar *last_kind = NULL;
	g_autofree gchar *pending_kind = NULL;
	g_autofree gchar *key = NULL;
	const gchar *kind;
	const gchar *want = NULL;
	VentureTicketLink *link;
	VentureForgeIssueSync mode = VENTURE_FORGE_ISSUE_SYNC_FOLLOW;
	VentureTicketStatus status = VENTURE_TICKET_STATUS_TRIAGE;
	gboolean accept_issues = FALSE;
	gboolean leave_open = FALSE;
	gint64 ticket_id = 0;
	gint64 repo_id = 0;
	gint64 forge_id = 0;
	gint64 number = 0;
	gint64 pull_number = 0;
	gint64 timeout = 30;
	SyncCall *call;
	GTask *task;

	link_record = venture_database_get(self->database, VENTURE_TYPE_TICKET_LINK,
	                                   link_id, NULL);
	if (self->stopping || NULL == link_record)
		return FALSE;
	link = VENTURE_TICKET_LINK(link_record);

	g_object_get(link, "ticket-id", &ticket_id, "repo-id", &repo_id,
	             "issue-number", &number, "sync-state", &sync_state,
	             "sync-transition", &transition, "sync-pending", &pending,
	             "sync-comment-key", &comment_key, "branch", &branch,
	             "pull-request-number", &pull_number,
	             "pull-request-url", &pull_url, NULL);

	/* Linked but not filed: there is no issue to tell. */
	if (0 == number)
		return FALSE;

	repo = venture_database_get(self->database, VENTURE_TYPE_FORGE_REPO,
	                            repo_id, NULL);
	if (self->stopping || NULL == repo)
		return FALSE;
	g_object_get(repo, "name", &repo_name, "forge-id", &forge_id,
	             "accept-issues", &accept_issues, "sync-issue-state", &mode,
	             "leave-open-on-cancel", &leave_open,
	             "workspace-path", &workspace, NULL);

	/* Off -- explicitly, or by following a repository that takes no
	 * issues -- makes no call at all. */
	if ((VENTURE_FORGE_ISSUE_SYNC_OFF == mode) ||
	    ((VENTURE_FORGE_ISSUE_SYNC_FOLLOW == mode) && !accept_issues))
	{
		link_clear_pending(self, link);
		return FALSE;
	}

	ticket = venture_database_get(self->database, VENTURE_TYPE_TICKET,
	                              ticket_id, NULL);
	if (self->stopping || NULL == ticket)
		return FALSE;
	g_object_get(ticket, "status", &status, "title", &title,
	             "resolution", &resolution, NULL);

	/*
	 * What the ticket asks of the issue now. Done closes; cancelled
	 * closes unless the repository leaves cancelled issues open, when it
	 * only comments; open reopens an issue VENTURE (or the forge) last
	 * left closed, and asks nothing of one that is open already.
	 */
	switch (status_side(status))
	{
	case 1:
		kind = "done";
		want = "closed";
		break;
	case 2:
		kind = "cancelled";
		want = leave_open ? NULL : "closed";
		break;
	default:
		kind = "reopened";
		want = "open";
		break;
	}

	last_kind = key_kind(transition);
	pending_kind = key_kind(pending);

	if (0 == g_strcmp0(kind, "reopened"))
	{
		/* Nothing closed it, so there is nothing to reopen. */
		if (0 != g_strcmp0(sync_state, "closed"))
		{
			link_clear_pending(self, link);
			return FALSE;
		}
	}
	else
	{
		/* This transition is the one sent last, and the issue is as it
		 * left it: a retried job, or a save that changed nothing here. */
		if ((0 == g_strcmp0(last_kind, kind)) &&
		    ((NULL == want) || (0 == g_strcmp0(sync_state, want))))
		{
			link_clear_pending(self, link);
			return FALSE;
		}
		/* Already closed -- upstream, or by the other closing kind: a
		 * comment says why, and no state call repeats the close. */
		if (0 == g_strcmp0(sync_state, "closed"))
			want = NULL;
	}

	/* The key: the waiting one, when it is this kind (a retry), else a
	 * new one from the ticket's version now. */
	if ((NULL != pending) && (0 == g_strcmp0(pending_kind, kind)))
		key = g_strdup(pending);
	else
		key = g_strdup_printf("%s@%" G_GINT64_FORMAT, kind,
		                      venture_entity_get_version(ticket));

	/* Written before any call: from here the transition survives a
	 * restart, and the sweep retries it. */
	if (0 != g_strcmp0(pending, key))
	{
		g_object_set(link, "sync-pending", key, "sync-attempts", (gint64)0,
		             "sync-error", NULL, "sync-retry-at", NULL, NULL);
		if (!venture_database_save(self->database, VENTURE_ENTITY(link),
		                           issue_sync_actor(), &error))
		{
			/* Somebody wrote the link between the read and this
			 * write -- a webhook, typically. Run again on the row as
			 * it is now, rather than losing the transition. */
			if (g_error_matches(error, VENTURE_ERROR,
			                    VENTURE_ERROR_CONFLICT))
			{
				gint64 *again = g_new(gint64, 1);

				*again = link_id;
				g_hash_table_add(self->again, again);
				return FALSE;
			}
			g_message("venture_forge: issue sync for link #%" G_GINT64_FORMAT
			          " could not be queued: %s", link_id, error->message);
			return FALSE;
		}
		if (self->stopping)
			return FALSE;
	}

	g_object_get(venture_context_get_config(self->context),
	             "forge-request-timeout", &timeout, NULL);
	client = venture_forge_client_for_database(self->database, forge_id,
	                                           (gint)timeout, &error);
	if (self->stopping)
		return FALSE;

	call = g_new0(SyncCall, 1);
	call->sync = issue_sync_ref(self);
	call->link_id = link_id;
	call->key = g_steal_pointer(&key);
	call->client = g_steal_pointer(&client);
	call->repo_name = g_steal_pointer(&repo_name);
	call->number = number;
	call->state = g_strdup(want);
	call->workspace = g_steal_pointer(&workspace);
	call->ticket_id = ticket_id;
	if (0 != g_strcmp0(comment_key, call->key))
		call->comment = comment_for(kind, leave_open, ticket_id, title,
		                            resolution, status, branch, pull_number,
		                            pull_url);

	/* No usable credential: a failure like any other, kept on the link. */
	if (NULL == call->client)
	{
		call->error = (NULL != error) ? g_steal_pointer(&error)
			: g_error_new_literal(VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND,
			                      "the forge has no usable credential");
		task = g_task_new(NULL, NULL, venture_fiber_ready,
			venture_fiber_ready_new(self->database, sync_call_done, call));
		g_task_set_source_tag(task, link_sync_start);
		g_task_return_boolean(task, TRUE);
		g_object_unref(task);
		return TRUE;
	}

	task = g_task_new(NULL, self->cancellable, venture_fiber_ready,
		venture_fiber_ready_new(self->database, sync_call_done, call));
	g_task_set_source_tag(task, link_sync_start);
	g_task_set_task_data(task, call, NULL);
	g_task_run_in_thread(task, sync_call_thread);
	g_object_unref(task);
	return TRUE;
}

/*
 * Writes one call's outcome onto its link, re-read first -- anything may
 * have happened while the call was out, the context's shutdown included.
 *
 * Returns: %FALSE with @error set when the write failed; a
 *   %VENTURE_ERROR_CONFLICT means somebody wrote the link meanwhile, and
 *   the caller reads it again and reapplies
 */
static gboolean
record_outcome(
	IssueSync	 *self,
	SyncCall	 *call,
	GError		**error
){
	g_autoptr(VentureEntity) record = NULL;
	g_autoptr(GDateTime) now = NULL;
	g_autofree gchar *pending = NULL;
	gint64 attempts = 0;

	record = venture_database_get(self->database, VENTURE_TYPE_TICKET_LINK,
	                              call->link_id, NULL);
	if (self->stopping || NULL == record)
		return TRUE;

	g_object_get(record, "sync-pending", &pending, "sync-attempts", &attempts,
	             NULL);

	/* What did get done is recorded whatever else happened: a comment
	 * posted is never posted again for this transition. */
	if (call->commented)
		g_object_set(record, "sync-comment-key", call->key, NULL);

	/* Superseded: another transition was queued meanwhile and runs next. */
	if (0 != g_strcmp0(pending, call->key))
		return venture_database_save(self->database, record,
		                             issue_sync_actor(), error);

	now = venture_time_now();

	if (NULL == call->error)
	{
		/* A comment alone (an issue already closed, or left open on
		 * cancel) leaves sync-state as it was. */
		if (call->state_done)
			g_object_set(record, "sync-state", call->state, NULL);
		g_object_set(record,
		             "sync-transition", call->key,
		             "sync-pending", NULL,
		             "sync-error", NULL,
		             "sync-attempts", (gint64)0,
		             "sync-retry-at", NULL,
		             "synced-at", now,
		             NULL);
	}
	else
	{
		g_autofree gchar *message = NULL;
		gboolean gone;

		attempts++;
		/* An issue that is gone stays gone: retrying a 404 is noise. */
		gone = g_error_matches(call->error, VENTURE_ERROR,
		                       VENTURE_ERROR_NOT_FOUND) &&
		       (NULL != call->client);
		message = g_strdup_printf("%s (attempt %" G_GINT64_FORMAT "%s)",
		                          call->error->message, attempts,
		                          gone ? ", not retried: the issue is gone"
		                          : (attempts >= VENTURE_FORGE_ISSUE_SYNC_MAX_ATTEMPTS
		                             ? ", giving up" : ""));
		g_object_set(record, "sync-error", message,
		             "sync-attempts", attempts, NULL);

		if (gone || attempts >= VENTURE_FORGE_ISSUE_SYNC_MAX_ATTEMPTS)
		{
			g_object_set(record, "sync-retry-at", NULL, NULL);
		}
		else
		{
			g_autoptr(GDateTime) retry_at = g_date_time_add_seconds(
				now, (gdouble)backoff_seconds(attempts));

			g_object_set(record, "sync-retry-at", retry_at, NULL);
		}
	}

	return venture_database_save(self->database, record, issue_sync_actor(),
	                             error);
}

/*
 * The forge's answer, on a fiber of its own (venture_fiber_ready()). Logs
 * a failure, records the outcome -- again, on a conflict, a few times --
 * and lets the next transition of the link run.
 */
static void
sync_call_done(
	GObject		*source,
	GAsyncResult	*result,
	gpointer	 data
){
	SyncCall *call = data;
	IssueSync *self = call->sync;
	guint tries;

	(void)source;
	(void)result;

	if (NULL != call->error)
		g_message("venture_forge: issue sync for link #%" G_GINT64_FORMAT
		          " (%s #%" G_GINT64_FORMAT ", %s) failed: %s", call->link_id,
		          (NULL != call->repo_name) ? call->repo_name : "?",
		          call->number, call->key, call->error->message);

	for (tries = 0; tries < 4 && !self->stopping; tries++)
	{
		g_autoptr(GError) error = NULL;

		if (record_outcome(self, call, &error))
			break;
		if (!g_error_matches(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT) ||
		    tries == 3)
		{
			g_message("venture_forge: issue sync for link #%" G_GINT64_FORMAT
			          " could not record its outcome: %s", call->link_id,
			          error->message);
			break;
		}
	}

	self->fibers--;
	link_sync_finished(self, call->link_id);
	sync_call_free(call);
}

/*
 * Runs @link_id's sync unless one is under way, in which case it runs
 * again when that one ends. On a fiber, or a plain stack in a test.
 */
static void
link_sync(
	IssueSync	*self,
	gint64		 link_id
){
	gint64 *key;

	if (self->stopping)
		return;

	if (g_hash_table_contains(self->in_flight, &link_id))
	{
		key = g_new(gint64, 1);
		*key = link_id;
		g_hash_table_add(self->again, key);
		return;
	}

	key = g_new(gint64, 1);
	*key = link_id;
	g_hash_table_add(self->in_flight, key);

	/* Counted as busy from here until its answer is recorded. */
	self->fibers++;
	if (!link_sync_start(self, link_id))
	{
		self->fibers--;
		link_sync_finished(self, link_id);
	}
}

/* ── Queued tickets ──────────────────────────────────────────────────── */

typedef struct
{
	IssueSync	*sync;		/* (owned) */
	gint64		 ticket_id;
} TicketJob;

static void
ticket_job_free(gpointer data)
{
	TicketJob *job = data;

	job->sync->fibers--;
	issue_sync_unref(job->sync);
	g_free(job);
}

/* Every filed link of one ticket, on a fiber of its own. */
static void
ticket_job_run(gpointer data)
{
	TicketJob *job = data;
	IssueSync *self = job->sync;
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GPtrArray) links = NULL;
	g_autoptr(GArray) ids = NULL;
	guint i;

	if (self->stopping)
		return;

	query = venture_query_new(VENTURE_TYPE_TICKET_LINK);
	if (!venture_query_add_filter_int(query, "ticket-id", VENTURE_FILTER_OP_EQ,
	                                  job->ticket_id, NULL) ||
	    !venture_query_add_filter_int(query, "issue-number",
	                                  VENTURE_FILTER_OP_NE, 0, NULL))
		return;
	links = venture_database_find(self->database, query, NULL);
	if (self->stopping || NULL == links)
		return;

	/* The ids first: each sync may yield, and the rows are only reread. */
	ids = g_array_new(FALSE, FALSE, sizeof(gint64));
	for (i = 0; i < links->len; i++)
	{
		gint64 id = venture_entity_get_id(g_ptr_array_index(links, i));

		g_array_append_val(ids, id);
	}
	for (i = 0; i < ids->len && !self->stopping; i++)
		link_sync(self, g_array_index(ids, gint64, i));
}

/* The queue, handed to fibers from the default context's own dispatch. */
static gboolean
queue_drain(gpointer data)
{
	IssueSync *self = data;
	g_autoptr(GHashTable) queued = NULL;
	GHashTableIter iter;
	gpointer key;

	self->idle = 0;
	if (self->stopping)
		return G_SOURCE_REMOVE;

	queued = g_steal_pointer(&self->queued);
	self->queued = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free,
	                                     NULL);

	g_hash_table_iter_init(&iter, queued);
	while (g_hash_table_iter_next(&iter, &key, NULL))
	{
		TicketJob *job = g_new0(TicketJob, 1);

		job->sync = issue_sync_ref(self);
		job->ticket_id = *(gint64 *)key;
		self->fibers++;
		venture_fiber_defer(self->database, ticket_job_run, job,
		                    ticket_job_free);
	}
	return G_SOURCE_REMOVE;
}

/* ── Watching ticket saves ───────────────────────────────────────────── */

/*
 * Before every ticket save: what the row was, for the handler after it.
 * Inside the save and the database lock, so this only notes it on the
 * object and never reads or writes anything.
 */
static gboolean
ticket_validate(
	VentureDatabase	 *database,
	VentureEntity	 *entity,
	VentureEntity	 *previous,
	gpointer	  user_data,
	GError		**error
){
	VentureTicketStatus was = VENTURE_TICKET_STATUS_TRIAGE;

	(void)database;
	(void)user_data;
	(void)error;

	if (NULL == previous)
	{
		g_object_set_data(G_OBJECT(entity), ISSUE_SYNC_WAS, NULL);
		return TRUE;
	}
	g_object_get(previous, "status", &was, NULL);
	/* +1, so that "no note" (NULL) is not the triage status. */
	g_object_set_data(G_OBJECT(entity), ISSUE_SYNC_WAS,
	                  GINT_TO_POINTER((gint)was + 1));
	return TRUE;
}

/*
 * After every save: a ticket that crossed between open, done and
 * cancelled is queued. Nothing else happens on the saving stack -- no
 * read, no write, no call.
 */
static void
ticket_saved(
	VentureDatabase	*database,
	VentureEntity	*entity,
	gboolean	 created,
	gpointer	 user_data
){
	IssueSync *self = user_data;
	VentureTicketStatus now = VENTURE_TICKET_STATUS_TRIAGE;
	gint was;
	gboolean from_forge;
	gint64 *key;

	(void)database;

	if (!VENTURE_IS_TICKET(entity))
		return;

	was = GPOINTER_TO_INT(g_object_steal_data(G_OBJECT(entity), ISSUE_SYNC_WAS));
	from_forge = NULL != g_object_steal_data(G_OBJECT(entity),
	                                         VENTURE_FORGE_ISSUE_SYNC_FROM_FORGE);

	if (created || from_forge || 0 == was || self->stopping)
		return;

	g_object_get(entity, "status", &now, NULL);
	if (status_side((VentureTicketStatus)(was - 1)) == status_side(now))
		return;

	key = g_new(gint64, 1);
	*key = venture_entity_get_id(entity);
	g_hash_table_add(self->queued, key);

	if (0 == self->idle)
	{
		GSource *source = g_idle_source_new();

		g_source_set_priority(source, G_PRIORITY_DEFAULT);
		g_source_set_callback(source, queue_drain, issue_sync_ref(self),
		                      issue_sync_unref);
		g_source_set_static_name(source, "venture-forge-issue-sync");
		self->idle = g_source_attach(source, g_main_context_default());
		g_source_unref(source);
	}
}

void
venture_forge_issue_sync_install(VentureContext *context)
{
	IssueSync *self;

	g_return_if_fail(VENTURE_IS_CONTEXT(context));

	if (NULL != issue_sync_of(context))
		return;

	self = g_new0(IssueSync, 1);
	self->refs = 1;
	self->context = context;
	self->database = g_object_ref(venture_context_get_database(context));
	self->cancellable = g_cancellable_new();
	self->queued = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free,
	                                     NULL);
	self->in_flight = g_hash_table_new_full(g_int64_hash, g_int64_equal,
	                                        g_free, NULL);
	self->again = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free,
	                                    NULL);
	g_object_set_data_full(G_OBJECT(context), ISSUE_SYNC_KEY, self,
	                       issue_sync_unref);

	venture_database_add_save_validator(self->database, VENTURE_TYPE_TICKET,
	                                    ticket_validate, NULL, NULL);
	/* Disconnected at shutdown, which the context's dispose calls. */
	g_signal_connect(self->database, "entity-saved",
	                 G_CALLBACK(ticket_saved), self);
}

void
venture_forge_issue_sync_shutdown(VentureContext *context)
{
	IssueSync *self;

	g_return_if_fail(VENTURE_IS_CONTEXT(context));

	self = issue_sync_of(context);
	if (NULL == self || self->stopping)
		return;

	self->stopping = TRUE;
	self->context = NULL;
	g_cancellable_cancel(self->cancellable);
	g_signal_handlers_disconnect_by_func(self->database,
	                                     G_CALLBACK(ticket_saved), self);
	if (0 != self->idle)
	{
		g_source_remove(self->idle);
		self->idle = 0;
	}
	if (0 != self->sweep)
	{
		g_source_remove(self->sweep);
		self->sweep = 0;
	}
}

/* ── The retry sweep ─────────────────────────────────────────────────── */

guint
venture_forge_issue_sync_run_due(
	VentureContext	*context,
	GDateTime	*now
){
	IssueSync *self;
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GPtrArray) links = NULL;
	g_autoptr(GDateTime) local_now = NULL;
	g_autoptr(GArray) due = NULL;
	guint i;

	g_return_val_if_fail(VENTURE_IS_CONTEXT(context), 0);

	self = issue_sync_of(context);
	if (NULL == self || self->stopping)
		return 0;
	issue_sync_ref(self);

	if (NULL == now)
		now = local_now = venture_time_now();

	query = venture_query_new(VENTURE_TYPE_TICKET_LINK);
	(void)venture_query_add_filter_string(query, "sync-pending",
	                                      VENTURE_FILTER_OP_NOT_NULL, NULL,
	                                      NULL);
	links = venture_database_find(self->database, query, NULL);
	due = g_array_new(FALSE, FALSE, sizeof(gint64));

	for (i = 0; !self->stopping && NULL != links && i < links->len; i++)
	{
		VentureEntity *link = g_ptr_array_index(links, i);
		g_autoptr(GDateTime) retry_at = NULL;
		gint64 id;

		g_object_get(link, "sync-retry-at", &retry_at, NULL);

		/* No next attempt: given up, or queued and not yet failed --
		 * which its own run is seeing to. */
		if (NULL == retry_at || g_date_time_compare(retry_at, now) > 0)
			continue;
		id = venture_entity_get_id(link);
		g_array_append_val(due, id);
	}

	for (i = 0; i < due->len && !self->stopping; i++)
		link_sync(self, g_array_index(due, gint64, i));

	i = due->len;
	issue_sync_unref(self);
	return i;
}

void
venture_forge_issue_sync_kick_link(
	VentureContext	*context,
	gint64		 link_id
){
	IssueSync *self;

	g_return_if_fail(VENTURE_IS_CONTEXT(context));

	self = issue_sync_of(context);
	if (NULL != self && !self->stopping)
		link_sync(self, link_id);
}

guint
venture_forge_issue_sync_busy(VentureContext *context)
{
	IssueSync *self;

	g_return_val_if_fail(VENTURE_IS_CONTEXT(context), 0);

	self = issue_sync_of(context);
	if (NULL == self)
		return 0;
	return g_hash_table_size(self->queued) + self->fibers;
}

/* The sweep's fiber. */
static void
sweep_run(gpointer data)
{
	IssueSync *self = data;

	if (!self->stopping && NULL != self->context)
		(void)venture_forge_issue_sync_run_due(self->context, NULL);
}

static gboolean
sweep_tick(gpointer data)
{
	IssueSync *self = data;

	if (self->stopping)
		return G_SOURCE_REMOVE;
	venture_fiber_tick_fire(self->tick, self->database, issue_sync_ref(self),
	                        issue_sync_unref);
	return G_SOURCE_CONTINUE;
}

void
venture_forge_issue_sync_start(VentureContext *context)
{
	IssueSync *self;

	g_return_if_fail(VENTURE_IS_CONTEXT(context));

	self = issue_sync_of(context);
	if (NULL == self || self->stopping || 0 != self->sweep)
		return;
	if (NULL == self->tick)
		self->tick = venture_fiber_tick_new("forge issue sync", sweep_run);
	self->sweep = g_timeout_add_seconds_full(G_PRIORITY_DEFAULT,
		VENTURE_FORGE_ISSUE_SYNC_SWEEP_SECONDS, sweep_tick,
		issue_sync_ref(self), issue_sync_unref);
	g_source_set_name_by_id(self->sweep, "venture-forge-issue-sync-sweep");
}

void
venture_forge_issue_sync_stop(VentureContext *context)
{
	IssueSync *self;

	g_return_if_fail(VENTURE_IS_CONTEXT(context));

	self = issue_sync_of(context);
	if (NULL == self || 0 == self->sweep)
		return;
	g_source_remove(self->sweep);
	self->sweep = 0;
}
