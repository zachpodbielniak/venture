/*
 * venture-work-service.c - The one background thread
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "venture.h"
#include "core/venture-fiber-private.h"
#include "db/venture-database-context-private.h"
#include "forge/venture-forge-git-private.h"
#include "forge/venture-work-service-private.h"

#include <ai-glib.h>
#include <glib/gstdio.h>

#include <string.h>
#include <stdlib.h>
#include <signal.h>
#include <unistd.h>

/*
 * One unit of work, handed to the agent thread.
 *
 * Inputs are copies, plus an immutable revocable credential snapshot.
 * Nothing in this struct is a #VentureEntity or a
 * pointer into one, because the agent thread must not touch the object graph
 * the main thread owns -- see the header for why that is stronger than a
 * data race.
 */
typedef struct
{
	gint64	 run_id;
	gint64	 ticket_id;

	gchar	*workspace;
	/* The repository's storage, beside the checkout and not in it: what
	 * the agent can write is only ever the files. */
	gchar	*gitdir;
	gchar	*clone_url;
	gchar	*base_branch;
	gchar	*branch;

	AiProvider *configured_provider;
	gchar *provider_failure;
	gchar	*provider;
	gchar	*model;
	gchar	*system_prompt;
	gchar	*prompt;

	/* Used only to answer git's credential prompt over HTTPS, and only
	 * through the environment -- never argv, which is world-readable
	 * through /proc, and never the URL, which git writes into
	 * .git/config where it outlives the run. */
	gchar	*token;
	VentureForgeCredentials *credentials;

	gchar	*git_path;
	gchar	*git_author_name;
	gchar	*git_author_email;
	gchar	*runner_command;
	gchar	*askpass;

	VentureForgeRunner	runner;
	VentureForgeRunOutcome	outcome;

	gint	 max_turns;
	gint	 timeout_seconds;
	gint	 git_timeout;
} VentureWorkJob;

/* Progress coming back the other way. Every field is optional; NULL and -1
 * mean "unchanged", so one shape carries every transition. */
typedef struct
{
	gint64			 run_id;
	VentureForgeRunState	 state;
	gboolean		 has_state;

	gchar			*branch;
	gchar			*summary;
	gchar			*failure_reason;
	gchar			*log;

	gint64			 input_tokens;
	gint64			 output_tokens;
	gint64			 turns;
	gboolean		 finished;
	VentureForgeCredentials *credentials;
} VentureWorkUpdate;

enum
{
	VENTURE_WORK_SIGNAL_SESSION_OUTPUT,
	VENTURE_WORK_SIGNAL_SESSION_FINISHED,
	VENTURE_WORK_N_SIGNALS
};

static guint venture_work_signals[VENTURE_WORK_N_SIGNALS];

struct _VentureWorkService
{
	GObject parent_instance;

	VentureContext	*context;

	GThread		*thread;
	GMainContext	*agent_context;
	GMainLoop	*agent_loop;
	GAsyncQueue	*started;

	/* Live runs, by run id, holding a GCancellable each. Touched from
	 * both threads, so it has its own lock rather than relying on the
	 * agent context's serialisation. */
	GMutex		 lock;
	GHashTable	*live;

	/*
	 * Tickets with a run starting or live, by ticket id. Taken before the
	 * first read of a start and given back when the run's cleanup is
	 * done, so it is what the concurrency limit counts: reads and saves
	 * may let another request in, and two starts that had both looked at
	 * @live would both pass.
	 */
	GHashTable	*tickets;

	guint		 max_concurrent;
	gboolean	 stopping;

	/*
	 * Sessions with a turn in flight, by session id, holding a
	 * #GCancellable each. Separate from @live because a session is
	 * interactive and must not be kept waiting behind the unattended
	 * runs, and shares the same lock because both cross threads.
	 */
	GHashTable	*session_live;

	/*
	 * Run and session updates, written in the order the agent thread
	 * posted them, from one fiber at a time (VENTURE #98 step 4c). Main
	 * thread only.
	 */
	VentureFiberSerial	*apply_serial;
};

G_DEFINE_FINAL_TYPE(VentureWorkService, venture_work_service, G_TYPE_OBJECT)

static void
venture_work_job_free(VentureWorkJob *job)
{
	if (NULL == job)
		return;

	g_clear_object(&job->credentials);
	g_free(job->workspace);
	g_free(job->gitdir);
	g_free(job->clone_url);

	if (NULL != job->token)
	{
		memset(job->token, 0, strlen(job->token));
		g_free(job->token);
	}

	g_free(job->base_branch);
	g_free(job->branch);
	g_clear_object(&job->configured_provider); g_free(job->provider_failure);
	g_free(job->provider);
	g_free(job->model);
	g_free(job->system_prompt);
	g_free(job->prompt);
	g_free(job->git_path);
	g_free(job->git_author_name);
	g_free(job->git_author_email);
	g_free(job->runner_command);
	if (job->askpass) g_unlink(job->askpass);
	g_free(job->askpass);
	g_free(job);
}

static void
venture_work_update_free(VentureWorkUpdate *update)
{
	if (NULL == update)
		return;

	g_clear_object(&update->credentials);
	g_free(update->branch);
	g_free(update->summary);
	g_free(update->failure_reason);
	g_free(update->log);
	g_free(update);
}

/* --- Applying progress, on the main thread ------------------------------- */

typedef struct
{
	VentureWorkService	*self;
	VentureWorkUpdate	*update;
} ApplyData;

/*
 * Writes an update onto its run record.
 *
 * Runs on the main thread, always. This is the only function in this file
 * that touches the database, and it is reached exclusively through
 * g_main_context_invoke_full() on the default context.
 */
static gboolean
venture_work_service_apply(gpointer user_data)
{
	ApplyData *data = user_data;
	VentureWorkService *self = data->self;
	VentureWorkUpdate *update = data->update;
	/* Background progress carries service authority, never an incidental request. */
	g_autoptr(VentureAccessScope) internal = venture_access_policy_enter(
		venture_database_get_access_policy(venture_context_get_database(self->context)), NULL);
	g_autoptr(VentureEntity) run = NULL;
	g_autoptr(GDateTime) now = NULL;
	g_autoptr(GError) error = NULL;
	VentureActor actor;

	run = venture_database_get(venture_context_get_database(self->context),
	                           VENTURE_TYPE_FORGE_RUN, update->run_id, NULL);

	if (NULL == run)
		return G_SOURCE_REMOVE;

	if (update->finished && update->credentials && !venture_forge_credentials_revalidate(update->credentials,
		venture_context_get_database(self->context), &error))
	{
		update->has_state = TRUE; update->state = VENTURE_FORGE_RUN_STATE_CANCELLED;
		g_free(update->failure_reason); update->failure_reason = g_strdup(error->message);
		g_clear_error(&error);
	}

	if (update->has_state)
		g_object_set(run, "state", update->state, NULL);

	if (NULL != update->branch)
		g_object_set(run, "branch", update->branch, NULL);

	if (NULL != update->summary)
		g_object_set(run, "summary", update->summary, NULL);

	if (NULL != update->failure_reason)
	{
		/*
		 * Git echoes the remote URL on an authentication failure, and
		 * that URL can carry a credential. Redacted before it reaches
		 * a record anybody can read.
		 */
		g_autofree gchar *safe = NULL;

		safe = venture_string_redact_uri(update->failure_reason);
		g_object_set(run, "failure-reason", safe, NULL);
	}

	if (NULL != update->log)
	{
		g_autofree gchar *safe = NULL;

		safe = venture_string_redact_uri(update->log);
		g_object_set(run, "log", safe, NULL);
	}

	if (update->input_tokens > 0)
		g_object_set(run, "input-tokens", update->input_tokens, NULL);

	if (update->output_tokens > 0)
		g_object_set(run, "output-tokens", update->output_tokens, NULL);

	if (update->turns > 0)
		g_object_set(run, "turns", update->turns, NULL);

	if (update->finished)
	{
		now = g_date_time_new_now_utc();
		g_object_set(run, "finished-at", now, NULL);

	}

	actor.kind = VENTURE_ACTOR_KIND_AUTOMATION;
	actor.name = "forge-run";
	actor.prompt = NULL;
	actor.request_id = NULL;
	actor.approved_by = NULL;

	if (!venture_database_save(venture_context_get_database(self->context),
	                           run, &actor, &error))
	{
		g_warning("venture_work_service: cannot record run #%"
		          G_GINT64_FORMAT ": %s", update->run_id, error->message);
	}

	return G_SOURCE_REMOVE;
}

static void
venture_work_service_apply_free(gpointer user_data)
{
	ApplyData *data = user_data;

	g_clear_object(&data->self);
	venture_work_update_free(data->update);
	g_free(data);
}

static void
venture_work_service_apply_run(gpointer user_data)
{
	(void)venture_work_service_apply(user_data);
}

/*
 * On the main thread: queues the update behind every earlier one, to be
 * written from a fiber (VENTURE #98 step 4c). The source's own copy is
 * emptied, so its destroy function frees nothing the queue now owns.
 */
static gboolean
venture_work_service_apply_queue(gpointer user_data)
{
	ApplyData *data = user_data;
	ApplyData *moved = g_new0(ApplyData, 1);

	moved->self = g_steal_pointer(&data->self);
	moved->update = g_steal_pointer(&data->update);
	venture_fiber_serial_push(moved->self->apply_serial,
	                          venture_context_get_database(moved->self->context),
	                          venture_work_service_apply_run, moved,
	                          venture_work_service_apply_free);
	return G_SOURCE_REMOVE;
}

/*
 * Posts an update to the main thread.
 *
 * Called from the agent thread. Ownership of @update transfers.
 */
static void
venture_work_service_post(
	VentureWorkService	*self,
	VentureWorkUpdate	*update
){
	ApplyData *data;

	data = g_new0(ApplyData, 1);
	data->self = g_object_ref(self);
	data->update = update;

	g_main_context_invoke_full(NULL, G_PRIORITY_DEFAULT,
	                           venture_work_service_apply_queue, data,
	                           venture_work_service_apply_free);
}

static VentureWorkUpdate *
venture_work_update_new(
	gint64			 run_id,
	VentureForgeRunState	 state
){
	VentureWorkUpdate *update;

	update = g_new0(VentureWorkUpdate, 1);
	update->run_id = run_id;
	update->state = state;
	update->has_state = TRUE;

	return update;
}

/* --- Limits --------------------------------------------------------------- */

/* The documented defaults, for a setting that is zero or less: a limit
 * that was cleared is not the same as no limit at all, and nothing here
 * may run forever. */
#define VENTURE_WORK_RUN_TIMEOUT (1800)
#define VENTURE_WORK_GIT_TIMEOUT (600)
#define VENTURE_WORK_MAX_TURNS (40)

/*
 * One limit: the rule's own if it set one, never above the setting. A
 * rule can lower a limit; the setting is the operator's ceiling.
 */
static gint
venture_work_limit(
	gint64	rule,
	gint64	setting,
	gint	fallback
){
	gint64 ceiling = (setting > 0) ? setting : fallback;

	return (gint)MIN((rule > 0) ? MIN(rule, ceiling) : ceiling, G_MAXINT);
}

/*
 * How long a run has. The timer is on the main context and not the agent
 * thread's, because the agent thread is what a run occupies: a timer there
 * would wait for the very thing it is meant to stop. Held by both, so it
 * outlives whichever finishes first.
 */
typedef struct
{
	GCancellable	*cancellable;
	GSource		*source;	/* agent thread only */
	gint		 expired;
} RunClock;

static void
run_clock_clear(gpointer data)
{
	RunClock *clock = data;

	g_clear_object(&clock->cancellable);
}

static void
run_clock_unref(gpointer data)
{
	g_atomic_rc_box_release_full(data, run_clock_clear);
}

static gboolean
run_clock_expire(gpointer data)
{
	RunClock *clock = data;

	/* A run somebody has already stopped was stopped, not timed out. */
	if (!g_cancellable_is_cancelled(clock->cancellable))
	{
		g_atomic_int_set(&clock->expired, 1);
		g_cancellable_cancel(clock->cancellable);
	}
	return G_SOURCE_REMOVE;
}

static RunClock *
run_clock_start(
	GCancellable	*cancellable,
	gint		 seconds
){
	RunClock *clock = g_atomic_rc_box_new0(RunClock);

	clock->cancellable = g_object_ref(cancellable);
	clock->source = g_timeout_source_new_seconds((guint)seconds);
	g_source_set_callback(clock->source, run_clock_expire,
	                      g_atomic_rc_box_acquire(clock), run_clock_unref);
	g_source_attach(clock->source, NULL);
	return clock;
}

/* Stops the timer. Returns whether it had already gone off. */
static gboolean
run_clock_stop(RunClock *clock)
{
	if (NULL != clock->source)
	{
		g_source_destroy(clock->source);
		g_clear_pointer(&clock->source, g_source_unref);
	}
	return 0 != g_atomic_int_get(&clock->expired);
}

/* --- git, on the agent thread -------------------------------------------- */

/* One wait for a git process, on a context of its own. */
typedef struct
{
	GMainLoop	*loop;
	GCancellable	*cancellable;	/* stops this wait only */
	gchar		*output;
	GError		*error;
	gboolean	 ok;
	gboolean	 timed_out;
} GitWait;

static void
git_wait_done(
	GObject		*source,
	GAsyncResult	*result,
	gpointer	 data
){
	GitWait *wait = data;

	wait->ok = g_subprocess_communicate_utf8_finish(G_SUBPROCESS(source),
	                                                result, &wait->output,
	                                                NULL, &wait->error);
	g_main_loop_quit(wait->loop);
}

static gboolean
git_wait_expire(gpointer data)
{
	GitWait *wait = data;

	wait->timed_out = TRUE;
	g_cancellable_cancel(wait->cancellable);
	return G_SOURCE_REMOVE;
}

/* The outer cancellable went: from whichever thread cancelled it. */
static void
git_wait_cancelled(
	GCancellable	*outer,
	gpointer	 data
){
	(void)outer;
	g_cancellable_cancel(data);
}

/*
 * Waits for @process and its output, for at most @seconds and until
 * @cancellable. On a context of its own, so nothing else the agent thread
 * has queued runs inside the wait.
 */
static gboolean
venture_work_git_wait(
	GSubprocess	 *process,
	GCancellable	 *cancellable,
	const gchar	 *command,
	gint		  seconds,
	gchar		**out_output,
	GError		**error
){
	g_autoptr(GMainContext) context = g_main_context_new();
	g_autoptr(GSource) timer = NULL;
	GitWait wait = { NULL, NULL, NULL, NULL, FALSE, FALSE };
	gulong handler;

	g_main_context_push_thread_default(context);
	wait.loop = g_main_loop_new(context, FALSE);
	wait.cancellable = g_cancellable_new();
	timer = g_timeout_source_new_seconds((guint)seconds);
	g_source_set_callback(timer, git_wait_expire, &wait, NULL);
	g_source_attach(timer, context);

	g_subprocess_communicate_utf8_async(process, NULL, wait.cancellable,
	                                    git_wait_done, &wait);
	handler = g_cancellable_connect(cancellable, G_CALLBACK(git_wait_cancelled),
	                                g_object_ref(wait.cancellable),
	                                g_object_unref);
	g_main_loop_run(wait.loop);
	g_cancellable_disconnect(cancellable, handler);

	g_source_destroy(timer);
	g_main_context_pop_thread_default(context);
	g_main_loop_unref(wait.loop);
	g_object_unref(wait.cancellable);

	if (wait.ok)
	{
		*out_output = wait.output;
		return TRUE;
	}

	g_free(wait.output);
	if (wait.timed_out)
	{
		g_clear_error(&wait.error);
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_FAILED,
		            "git %s took longer than %d seconds (forge.git_timeout) "
		            "and was stopped", command, seconds);
	}
	else
		g_propagate_error(error, wait.error);
	return FALSE;
}

/*
 * Runs one git invocation and waits for it, on the agent context.
 *
 * argv, never a command line. Branch names and repository names on this path
 * can originate in a webhook payload, and a command line would be
 * word-split -- which turns a branch called `--upload-pack=…` into an option
 * git obeys. An argv array has no such reading.
 */
static void venture_work_git_child_setup(gpointer data)
{ (void)data; if (setpgid(0, 0) != 0) _exit(126); }

static gboolean
venture_work_git(
	const VentureWorkJob	 *job,
	const gchar		 *cwd,
	const gchar *const	 *args,
	gchar			**out_output,
	GError			**error
){
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	g_autoptr(GSubprocess) process = NULL;
	g_autoptr(GPtrArray) argv = NULL;
	g_autofree gchar *output = NULL;
	g_autofree gchar *git_dir = NULL;
	g_autofree gchar *work_tree = NULL;
	g_auto(GStrv) env = NULL;
	gsize i;
	gboolean network = !g_strcmp0(args[0], "clone") || !g_strcmp0(args[0], "push");
	if (!venture_forge_credentials_check(job->credentials, error)) return FALSE;

	argv = g_ptr_array_new();
	g_ptr_array_add(argv, job->git_path);
	venture_forge_git_append_config(argv);

	/*
	 * In the checkout, the repository is named rather than found. The
	 * agent writes in that directory, so what git would discover there is
	 * the agent's word; the storage beside it is the one git cloned, with
	 * the configuration git wrote, and no file tool reaches it. That is
	 * also what makes a .gitattributes harmless: it can name a filter,
	 * and only a configuration can say what the filter runs.
	 */
	if (NULL != cwd)
	{
		git_dir = g_strconcat("--git-dir=", job->gitdir, NULL);
		work_tree = g_strconcat("--work-tree=", cwd, NULL);
		g_ptr_array_add(argv, git_dir);
		g_ptr_array_add(argv, work_tree);
	}

	for (i = 0; NULL != args[i]; i++)
		g_ptr_array_add(argv, (gpointer)args[i]);

	g_ptr_array_add(argv, NULL);

	launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE |
	                                     G_SUBPROCESS_FLAGS_STDERR_MERGE);

	g_subprocess_launcher_set_child_setup(launcher, venture_work_git_child_setup, NULL, NULL);
	env = venture_forge_git_environ();
	g_subprocess_launcher_set_environ(launcher, env);
	g_subprocess_launcher_setenv(launcher, "GIT_TRACE", "0", TRUE);
	g_subprocess_launcher_setenv(launcher, "GIT_TRACE_CURL", "0", TRUE);
	g_subprocess_launcher_setenv(launcher, "GIT_CURL_VERBOSE", "0", TRUE);
	g_subprocess_launcher_setenv(launcher, "GIT_TRACE_PACKET", "0", TRUE);
	g_subprocess_launcher_setenv(launcher, "GIT_TRACE2", "0", TRUE);
	g_subprocess_launcher_setenv(launcher, "GIT_TRACE2_EVENT", "0", TRUE);
	g_subprocess_launcher_setenv(launcher, "GIT_TRACE2_PERF", "0", TRUE);
	if (NULL != cwd)
		g_subprocess_launcher_set_cwd(launcher, cwd);

	/* The server's own ~/.gitconfig must not leak into a run, nor its
	 * desktop's ssh prompt. */
	g_subprocess_launcher_setenv(launcher, "SSH_ASKPASS", "/bin/true", TRUE);

	/*
	 * Over HTTPS git needs the access token, and there are only bad
	 * places to put it: argv is readable by every process on the host
	 * through /proc, and a token embedded in the remote URL is written
	 * into .git/config, where it outlives the run and lands in any copy
	 * of the tree. An askpass helper reads it from this process's
	 * environment instead, which is 0400 to the same uid.
	 *
	 * Over SSH none of this applies -- the key agent answers -- and the
	 * helper is simply never called.
	 */
	if (network && !venture_string_is_empty(job->askpass) &&
	    !venture_string_is_empty(job->token))
	{
		g_autoptr(GUri) approved = g_uri_parse(venture_forge_credentials_get_base_url(job->credentials), G_URI_FLAGS_NONE, NULL);
		g_autofree gchar *host = strchr(g_uri_get_host(approved), ':') ? g_strdup_printf("[%s]", g_uri_get_host(approved)) : g_strdup(g_uri_get_host(approved));
		g_autofree gchar *authority = g_uri_get_port(approved) == -1 ? g_strdup(host) : g_strdup_printf("%s:%d", host, g_uri_get_port(approved));
		g_subprocess_launcher_setenv(launcher, "VENTURE_FORGE_AUTHORITY", authority, TRUE);
		g_subprocess_launcher_setenv(launcher, "GIT_ASKPASS", job->askpass,
		                             TRUE);
		g_subprocess_launcher_setenv(launcher, "VENTURE_FORGE_TOKEN",
		                             job->token, TRUE);
	}
	else
	{
		g_subprocess_launcher_setenv(launcher, "GIT_ASKPASS", "/bin/true",
		                             TRUE);
	}
	g_subprocess_launcher_setenv(launcher, "GIT_CONFIG_NOSYSTEM", "1", TRUE);
	g_subprocess_launcher_setenv(launcher, "GIT_CONFIG_GLOBAL", "/dev/null",
	                             TRUE);
	g_subprocess_launcher_setenv(launcher, "LC_ALL", "C", TRUE);
	g_subprocess_launcher_setenv(launcher, "GIT_AUTHOR_NAME",
	                             job->git_author_name, TRUE);
	g_subprocess_launcher_setenv(launcher, "GIT_AUTHOR_EMAIL",
	                             job->git_author_email, TRUE);
	g_subprocess_launcher_setenv(launcher, "GIT_COMMITTER_NAME",
	                             job->git_author_name, TRUE);
	g_subprocess_launcher_setenv(launcher, "GIT_COMMITTER_EMAIL",
	                             job->git_author_email, TRUE);

	process = g_subprocess_launcher_spawnv(launcher,
	                                       (const gchar *const *)argv->pdata,
	                                       error);

	if (NULL == process)
		return FALSE;

	if (!venture_work_git_wait(process, venture_forge_credentials_get_cancellable(job->credentials), args[0], job->git_timeout, &output, error))
	{
		const gchar *pid = g_subprocess_get_identifier(process);
		if (pid) (void)kill(-(pid_t)g_ascii_strtoll(pid, NULL, 10), SIGKILL);
		g_subprocess_force_exit(process); g_subprocess_wait(process, NULL, NULL);
		return FALSE;
	}
	if (!venture_forge_credentials_check(job->credentials, error)) return FALSE;

	if (NULL != out_output)
		*out_output = g_strdup((NULL != output) ? output : "");

	if (!g_subprocess_get_successful(process))
	{
		g_autofree gchar *safe = NULL;

		safe = network ? g_strdup("credential-bound transport failed") : venture_string_redact_uri((NULL != output) ? output : "");

		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_FAILED,
		            "git %s failed: %s", args[0], safe);
		return FALSE;
	}

	return TRUE;
}

/*
 * Removes a workspace.
 *
 * A hand-written recursive delete rather than `rm -rf` through a subprocess:
 * this runs on unwind paths where spawning may itself be what failed, and a
 * path-construction bug that reached `rm -rf` would be unrecoverable. The
 * guard refuses any path that is not under the configured workspace root.
 */
static void
venture_work_remove_tree(
	const gchar	*path,
	const gchar	*root
){
	g_autoptr(GFile) file = NULL;
	g_autoptr(GFileEnumerator) children = NULL;
	g_autofree gchar *bounded = NULL;

	if (venture_string_is_empty(path) || venture_string_is_empty(root))
		return;

	bounded = g_strconcat(root, G_DIR_SEPARATOR_S, NULL);

	if (!g_str_has_prefix(path, bounded))
	{
		g_warning("venture_work_service: refusing to remove \"%s\", which is "
		          "outside the workspace root", path);
		return;
	}

	file = g_file_new_for_path(path);
	children = g_file_enumerate_children(file,
		G_FILE_ATTRIBUTE_STANDARD_NAME "," G_FILE_ATTRIBUTE_STANDARD_TYPE,
		G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, NULL, NULL);

	if (NULL != children)
	{
		while (TRUE)
		{
			g_autoptr(GFileInfo) info = NULL;
			g_autofree gchar *child = NULL;

			info = g_file_enumerator_next_file(children, NULL, NULL);

			if (NULL == info)
				break;

			child = g_build_filename(path, g_file_info_get_name(info), NULL);

			if (G_FILE_TYPE_DIRECTORY == g_file_info_get_file_type(info))
				venture_work_remove_tree(child, root);
			else
				g_unlink(child);
		}

		g_file_enumerator_close(children, NULL, NULL);
	}

	g_rmdir(path);
}

/* A checkout and its repository, which are one thing in two directories. */
static void
venture_work_remove_checkout(const VentureWorkJob *job)
{
	g_autofree gchar *root = g_path_get_dirname(job->workspace);

	venture_work_remove_tree(job->workspace, root);
	venture_work_remove_tree(job->gitdir, root);
}

/*
 * Prepares the checkout a run works in.
 *
 * A plain clone of the one branch, not a mirror: a run touches one branch
 * and a shallow single-branch clone is the cheapest thing that can still
 * produce a mergeable commit.
 *
 * What an earlier run on the same branch left is cleared first. A failed
 * run's tree is kept to be looked at until the next one wants the place,
 * and git will not clone into a directory with anything in it.
 */
static gboolean
venture_work_prepare(
	VentureWorkJob	 *job,
	GError		**error
){
	const gchar *clone_args[10];
	const gchar *branch_args[4];
	g_autofree gchar *separate = NULL;
	gsize n = 0;

	venture_work_remove_checkout(job);

	if (0 != g_mkdir_with_parents(job->workspace, 0700))
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_FAILED,
		            "Cannot create the workspace at %s", job->workspace);
		return FALSE;
	}

	/*
	 * The askpass helper, written beside the checkout at 0700.
	 *
	 * A file rather than an inline -c option because every alternative
	 * puts the token somewhere durable: argv, .git/config, or a
	 * credential store. This one is readable only by this uid and is
	 * removed with the workspace.
	 */
	if (!venture_string_is_empty(job->token))
	{
		g_autoptr(GError) local_error = NULL;
		static const gchar *const helper =
			"#!/bin/sh\n"
			"case \"$1\" in\n"
			"  \"Username for 'https://${VENTURE_FORGE_AUTHORITY}'\"*) printf '%s\\n' oauth2 ;;\n"
			"  \"Password for 'https://oauth2@${VENTURE_FORGE_AUTHORITY}'\"*) printf '%s\\n' \"$VENTURE_FORGE_TOKEN\" ;;\n"
			"  *) exit 1 ;;\n"
			"esac\n";

		g_clear_pointer(&job->askpass, g_free);
		job->askpass = g_strconcat(job->workspace, ".askpass", NULL);

		if (!g_file_set_contents_full(job->askpass, helper, -1, G_FILE_SET_CONTENTS_CONSISTENT, 0700, &local_error))
		{
			g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_FAILED,
			            "Cannot write the credential helper: %s",
			            local_error->message);
			return FALSE;
		}

	}

	separate = g_strconcat("--separate-git-dir=", job->gitdir, NULL);
	clone_args[n++] = "clone";
	clone_args[n++] = "--single-branch";
	/* No template: hooks and settings the host installs for people. */
	clone_args[n++] = "--template=";
	clone_args[n++] = separate;

	if (!venture_string_is_empty(job->base_branch))
	{
		clone_args[n++] = "--branch";
		clone_args[n++] = job->base_branch;
	}

	clone_args[n++] = "--";
	clone_args[n++] = job->clone_url;
	clone_args[n++] = job->workspace;
	clone_args[n] = NULL;

	if (!venture_work_git(job, NULL, clone_args, NULL, error))
		return FALSE;

	branch_args[0] = "checkout";
	branch_args[1] = "-b";
	branch_args[2] = job->branch;
	branch_args[3] = NULL;

	return venture_work_git(job, job->workspace, branch_args, NULL, error);
}

/* --- The run, on the agent thread ---------------------------------------- */

typedef struct
{
	VentureWorkService	*self;
	VentureWorkJob		*job;
	GCancellable		*cancellable;
} RunData;

/* Provider construction and credential resolution belong to the main
 * thread. Workers receive the explicit bound adapter and plain input only. */
static AiProvider *
venture_work_provider(const VentureWorkJob *job, GError **error)
{
	if (job->configured_provider) return g_object_ref(job->configured_provider);
	g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG,
		job->provider_failure ? job->provider_failure : "Configure this organization's coding provider");
	return NULL;
}

/* What a model conversation came to. */
typedef struct
{
	GMainLoop	*loop;
	gchar		*reply;
	GError		*error;
} ExecuteWait;

static void
venture_work_execute_done(
	GObject		*source,
	GAsyncResult	*result,
	gpointer	 data
){
	ExecuteWait *wait = data;

	wait->reply = ai_tool_executor_run_finish(AI_TOOL_EXECUTOR(source), result,
	                                          &wait->error);
	g_main_loop_quit(wait->loop);
}

/*
 * Runs the conversation to its end, or to @max_turns.
 *
 * ai_tool_executor_run() would do, but it takes no limit and applies its
 * own. The loop is on the agent thread's context, as that call's is, so an
 * interactive session is still answered while a run is thinking.
 */
static gchar *
venture_work_execute(
	AiToolExecutor	 *executor,
	AiProvider	 *provider,
	const gchar	 *prompt,
	const gchar	 *system_prompt,
	gint		  max_turns,
	GCancellable	 *cancellable,
	GError		**error
){
	ExecuteWait wait = { NULL, NULL, NULL };
	GList *messages = NULL;

	messages = g_list_append(messages, ai_message_new_user(prompt));
	wait.loop = g_main_loop_new(g_main_context_get_thread_default(), FALSE);
	ai_tool_executor_run_async(executor, provider, messages, system_prompt,
	                           4096, max_turns, cancellable,
	                           venture_work_execute_done, &wait);
	g_main_loop_run(wait.loop);
	g_main_loop_unref(wait.loop);
	g_list_free_full(messages, g_object_unref);

	if (NULL != wait.error)
		g_propagate_error(error, wait.error);
	return wait.reply;
}

/*
 * Posts a run's last word.
 *
 * The clock is asked here, once, for every way a run can end: whatever step
 * the time ran out in reported only that it was cancelled. Such an update
 * carries no credentials, because the time limit cancelled the lease itself
 * and checking it again would call the run cancelled by somebody.
 */
static void
venture_work_finish(
	RunData			*data,
	RunClock		*clock,
	VentureForgeRunState	 state,
	const gchar		*summary,
	const gchar		*failure
){
	VentureWorkJob *job = data->job;
	VentureWorkUpdate *update;

	if (run_clock_stop(clock))
	{
		update = venture_work_update_new(job->run_id,
		                                 VENTURE_FORGE_RUN_STATE_FAILED);
		update->failure_reason = g_strdup_printf(
			"The run took longer than %d seconds and was abandoned",
			job->timeout_seconds);
	}
	else
	{
		update = venture_work_update_new(job->run_id, state);
		update->summary = g_strdup(summary);
		update->failure_reason = g_strdup(failure);
		update->credentials = g_object_ref(job->credentials);
	}
	update->finished = TRUE;
	venture_work_service_post(data->self, update);
}

/*
 * Commits what the agent changed, and pushes it if the rule says so.
 *
 * Nothing changing is a result, not a failure: a model that read the code
 * and concluded there was nothing to do has answered the question.
 */
static gboolean
venture_work_deliver(
	VentureWorkJob	 *job,
	const gchar	 *reply,
	GError		**error
){
	static const gchar *const status_args[] = {
		"status", "--porcelain", "--ignore-submodules=all", NULL
	};
	static const gchar *const add_args[] = { "add", "-A", NULL };
	const gchar *commit_args[5];
	const gchar *push_args[5];
	g_autofree gchar *nested = NULL;
	g_autofree gchar *status = NULL;
	g_autofree gchar *subject = NULL;

	/*
	 * A repository inside the checkout was not cloned -- git checks none
	 * out -- so it was made during the run, and `git add` would enter it
	 * and use its configuration. The file tools refuse to make one; this
	 * does not rely on that.
	 */
	nested = venture_forge_git_find_nested(job->workspace);
	if (NULL != nested)
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED,
		            "The run left a git repository inside the checkout (%s), "
		            "so nothing was committed", nested + strlen(job->workspace));
		return FALSE;
	}

	if (!venture_work_git(job, job->workspace, status_args, &status, error))
		return FALSE;
	if (venture_string_is_empty(status))
		return TRUE;

	subject = g_strdup_printf("%.72s", reply);
	g_strdelimit(subject, "\n\r", ' ');

	if (!venture_work_git(job, job->workspace, add_args, NULL, error))
		return FALSE;

	commit_args[0] = "commit";
	commit_args[1] = "--quiet";
	commit_args[2] = "-m";
	commit_args[3] = subject;
	commit_args[4] = NULL;

	if (!venture_work_git(job, job->workspace, commit_args, NULL, error))
		return FALSE;

	if (VENTURE_FORGE_RUN_OUTCOME_PUSH_BRANCH != job->outcome &&
	    VENTURE_FORGE_RUN_OUTCOME_DRAFT_PR != job->outcome)
		return TRUE;

	push_args[0] = "push";
	push_args[1] = "-u";
	push_args[2] = "origin";
	push_args[3] = job->branch;
	push_args[4] = NULL;

	return venture_work_git(job, job->workspace, push_args, NULL, error);
}

/*
 * Does the work, on the agent thread.
 *
 * Written as one straight-line function because that is what it is: prepare,
 * run, record. Each step posts its state before it starts, so a run that
 * hangs is visible as the step it hung in rather than as silence.
 */
static gboolean
venture_work_run(gpointer user_data)
{
	RunData *data = user_data;
	VentureWorkService *self = data->self;
	VentureWorkJob *job = data->job;
	g_autoptr(AiProvider) provider = NULL;
	g_autoptr(AiToolExecutor) executor = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *reply = NULL;
	RunClock *clock;
	VentureWorkUpdate *branch_update;

	/* From here, not from when it was queued: waiting for another run to
	 * finish is not time this one took. */
	clock = run_clock_start(data->cancellable, job->timeout_seconds);

	venture_work_service_post(self,
		venture_work_update_new(job->run_id, VENTURE_FORGE_RUN_STATE_RUNNING));

	/* Prepare. */
	if (!venture_work_prepare(job, &error))
	{
		venture_work_finish(data, clock, VENTURE_FORGE_RUN_STATE_FAILED, NULL,
		                    error->message);
		venture_work_remove_checkout(job);
		goto out;
	}

	branch_update = g_new0(VentureWorkUpdate, 1);
	branch_update->run_id = job->run_id;
	branch_update->branch = g_strdup(job->branch);
	venture_work_service_post(self, branch_update);

	provider = venture_work_provider(job, &error);

	if (NULL == provider)
	{
		venture_work_finish(data, clock, VENTURE_FORGE_RUN_STATE_FAILED, NULL,
		                    error->message);
		venture_work_remove_checkout(job);
		goto out;
	}

	/*
	 * Empty, then VENTURE's own confined tools -- and only for the
	 * in-process runner. ai_tool_executor_new() would bring ai-glib's
	 * built-ins, whose file tools accept absolute paths unchanged and
	 * whose bash tool is a shell in the server's process. The CLI runner
	 * gets an empty executor and nothing else: its subprocess carries its
	 * own tools, and anything registered here would be a grant nobody
	 * decided to make.
	 */
	executor = ai_tool_executor_new_empty();

	if (VENTURE_FORGE_RUNNER_AGENT == job->runner)
		venture_work_tools_register(executor, job->workspace);

	reply = venture_work_execute(executor, provider, job->prompt,
	                             job->system_prompt, job->max_turns,
	                             data->cancellable, &error);

	if (g_cancellable_is_cancelled(data->cancellable))
	{
		/* Out of time keeps its tree, as any other failure does. */
		gboolean expired = 0 != g_atomic_int_get(&clock->expired);

		venture_work_finish(data, clock, VENTURE_FORGE_RUN_STATE_CANCELLED,
		                    NULL, NULL);
		if (!expired)
			venture_work_remove_checkout(job);
		goto out;
	}

	/* The tree is kept when the run failed and removed when it did not:
	 * the usual reason to look at a checkout is that something went
	 * wrong with it. */
	if (NULL == reply)
	{
		venture_work_finish(data, clock, VENTURE_FORGE_RUN_STATE_FAILED, NULL,
		                    (NULL != error) ? error->message
		                                    : "the run failed");
		goto out;
	}

	if (!venture_work_deliver(job, reply, &error))
	{
		venture_work_finish(data, clock, VENTURE_FORGE_RUN_STATE_FAILED, NULL,
		                    (NULL != error) ? error->message
		                                    : "git operation failed");
		goto out;
	}

	venture_work_finish(data, clock, VENTURE_FORGE_RUN_STATE_SUCCEEDED, reply,
	                    NULL);
	venture_work_remove_checkout(job);

out:
	run_clock_unref(clock);
	return G_SOURCE_REMOVE;
}

typedef struct
{
	VentureWorkService *self;
	gint64 run_id;
	gint64 ticket_id;
} RunCompletion;

static void venture_work_run_completion_free(gpointer user_data)
{
	RunCompletion *completion = user_data;
	g_clear_object(&completion->self);
	g_free(completion);
}

/* From the run queue's fiber: the run stops counting as live. */
static void venture_work_run_completed_run(gpointer user_data)
{
	RunCompletion *completion = user_data;
	g_mutex_lock(&completion->self->lock);
	g_hash_table_remove(completion->self->live, GINT_TO_POINTER(completion->run_id));
	g_hash_table_remove(completion->self->tickets, GINT_TO_POINTER(completion->ticket_id));
	g_mutex_unlock(&completion->self->lock);
}

/*
 * On the main thread, after worker cleanup. The run's updates are written
 * from a fiber (VENTURE #98 step 4c), so the run stays live until the queue
 * has written every update posted before this point, its terminal state
 * included: whoever waits for count_live() to reach zero then reads the
 * final row. The source's copy is emptied, as for an update.
 */
static gboolean venture_work_run_completed(gpointer user_data)
{
	RunCompletion *completion = user_data;
	RunCompletion *moved = g_new0(RunCompletion, 1);

	moved->self = g_steal_pointer(&completion->self);
	moved->run_id = completion->run_id;
	moved->ticket_id = completion->ticket_id;
	venture_fiber_serial_push(moved->self->apply_serial,
	                          venture_context_get_database(moved->self->context),
	                          venture_work_run_completed_run, moved,
	                          venture_work_run_completion_free);
	return G_SOURCE_REMOVE;
}
static void
venture_work_run_free(gpointer user_data)
{
	RunData *data = user_data;
	RunCompletion *completion = g_new0(RunCompletion, 1);
	g_autoptr(GSource) source = g_idle_source_new();
	completion->self = data->self;
	completion->run_id = data->job->run_id;
	completion->ticket_id = data->job->ticket_id;
	g_clear_object(&data->cancellable);
	venture_work_job_free(data->job);
	g_free(data);
	/* A terminal update can reach the main thread before worker cleanup.
	 * Keep the run live until cleanup has finished, and release the worker's
	 * service reference only on the main context: finalization joins it. */
	g_source_set_priority(source, G_PRIORITY_DEFAULT);
	g_source_set_callback(source, venture_work_run_completed, completion, venture_work_run_completion_free);
	g_source_attach(source, NULL);
}

/* --- The thread ---------------------------------------------------------- */

static VentureWorkServiceTestHook	 service_hook;
static gpointer				 service_hook_data;

void
venture_work_service_set_test_hook(
	VentureWorkServiceTestHook	 hook,
	gpointer			 user_data
){
	service_hook = hook;
	service_hook_data = user_data;
}

static gpointer
venture_work_service_thread(gpointer user_data)
{
	VentureWorkService *self = user_data;

	g_main_context_push_thread_default(self->agent_context);
	g_async_queue_push(self->started, GINT_TO_POINTER(1));
	if (NULL != service_hook)
		service_hook(VENTURE_WORK_TEST_BEFORE_LOOP, service_hook_data);
	g_main_loop_run(self->agent_loop);
	g_main_context_pop_thread_default(self->agent_context);

	return NULL;
}

/* --- Lifecycle ----------------------------------------------------------- */

/*
 * Whether @run is queued and waiting for a person to start it: a rule that
 * asks before running recorded it, and nothing has. The start time is what
 * tells it from a run that was on its way to the agent thread.
 */
static gboolean
venture_work_run_waits(VentureEntity *run)
{
	g_autoptr(GDateTime) started = NULL;
	VentureForgeRunState state = VENTURE_FORGE_RUN_STATE_QUEUED;
	VentureForgeRunner runner = VENTURE_FORGE_RUNNER_AGENT;
	gint64 rule_id = 0;

	g_object_get(run, "state", &state, "runner", &runner, "rule-id", &rule_id,
	             "started-at", &started, NULL);

	return (VENTURE_FORGE_RUN_STATE_QUEUED == state) &&
	       (VENTURE_FORGE_RUNNER_EXTERNAL != runner) && (0 != rule_id) &&
	       (NULL == started);
}

/*
 * Reconciles what a previous process left in flight.
 *
 * Nothing is resumed. A run whose outcome nobody observed may have pushed a
 * branch, opened a pull request, or done nothing at all, and re-running it
 * could repeat whichever of those it managed. Interrupted is its own state
 * for exactly that reason -- it is not a failure, it is an absence of
 * knowledge, and the operator decides what to do about it.
 *
 * Two kinds are left alone. A run done outside VENTURE is going on
 * somewhere this process stopping did not touch, and its own agent says
 * when it ends. A run waiting for a person to start it was never in flight.
 *
 * Another server sharing the database cannot lose its runs to this: a
 * server holds the database's process lease (venture_process_lease) before
 * it gets here, and a second one is refused at startup.
 */
static void
venture_work_service_reconcile(VentureContext *context)
{
	VentureDatabase *database = venture_context_get_database(context);
	g_autoptr(VentureAccessScope) internal = venture_access_policy_enter(
		venture_database_get_access_policy(database), NULL);
	g_autoptr(VentureQuery) runs_query = venture_query_new(VENTURE_TYPE_FORGE_RUN);
	g_autoptr(VentureQuery) sessions_query = venture_query_new(VENTURE_TYPE_AGENT_SESSION);
	g_autoptr(GPtrArray) live = g_ptr_array_new();
	g_autoptr(GPtrArray) runs = NULL;
	g_autoptr(GPtrArray) sessions = NULL;
	g_autoptr(GDateTime) now = venture_time_now();
	VentureActor actor;
	guint i;

	actor.kind = VENTURE_ACTOR_KIND_SYSTEM;
	actor.name = "startup";
	actor.prompt = NULL;
	actor.request_id = NULL;
	actor.approved_by = NULL;

	g_ptr_array_add(live, (gpointer)"queued");
	g_ptr_array_add(live, (gpointer)"running");
	if (venture_query_add_filter(runs_query, "state", VENTURE_FILTER_OP_IN,
	                             live, NULL))
	{
		venture_query_set_limit(runs_query, 0);
		runs = venture_database_find(database, runs_query, NULL);
	}

	for (i = 0; (NULL != runs) && (i < runs->len); i++)
	{
		VentureEntity *run = g_ptr_array_index(runs, i);
		g_autoptr(GError) error = NULL;
		VentureForgeRunner runner = VENTURE_FORGE_RUNNER_AGENT;

		g_object_get(run, "runner", &runner, NULL);
		if ((VENTURE_FORGE_RUNNER_EXTERNAL == runner) ||
		    venture_work_run_waits(run))
			continue;

		g_object_set(run, "state", VENTURE_FORGE_RUN_STATE_INTERRUPTED,
		             "finished-at", now, "failure-reason",
		             "The server stopped while this run was in progress",
		             NULL);
		if (!venture_database_save(database, run, &actor, &error))
			g_warning("venture_work_service: cannot reconcile run #%"
			          G_GINT64_FORMAT ": %s", venture_entity_get_id(run),
			          error->message);
	}

	/* And a session whose turn died with the server: it would say
	 * "working" for ever. Failed takes another turn, as after any other
	 * turn that did not come back. */
	if (venture_query_add_filter_string(sessions_query, "state",
	                                    VENTURE_FILTER_OP_EQ, "working", NULL))
	{
		venture_query_set_limit(sessions_query, 0);
		sessions = venture_database_find(database, sessions_query, NULL);
	}

	for (i = 0; (NULL != sessions) && (i < sessions->len); i++)
	{
		VentureEntity *session = g_ptr_array_index(sessions, i);
		g_autoptr(GError) error = NULL;

		g_object_set(session, "state", VENTURE_AGENT_SESSION_STATE_FAILED,
		             "failure-reason",
		             "The server stopped while this turn was in progress",
		             NULL);
		if (!venture_database_save(database, session, &actor, &error))
			g_warning("venture_work_service: cannot reconcile session #%"
			          G_GINT64_FORMAT ": %s", venture_entity_get_id(session),
			          error->message);
	}
}

/* Quits the agent thread's loop, from inside it. */
static gboolean
venture_work_service_quit(gpointer user_data)
{
	g_main_loop_quit(user_data);

	return G_SOURCE_REMOVE;
}

static void
venture_work_service_finalize(GObject *object)
{
	VentureWorkService *self = VENTURE_WORK_SERVICE(object);

	self->stopping = TRUE;

	if (NULL != self->thread)
	{
		g_autoptr(GSource) source = g_idle_source_new();

		/*
		 * The quit has to be delivered inside the loop. The thread
		 * reports itself started before it calls g_main_loop_run(), and
		 * that call sets the loop running again, so a quit made from
		 * here in between was lost and the join never returned. An
		 * explicit source, not g_main_context_invoke_full(), which may
		 * run the callback on the calling thread. At default priority
		 * it is dispatched after, and in the same iteration as, what
		 * was already waiting on the context.
		 */
		g_source_set_priority(source, G_PRIORITY_DEFAULT);
		g_source_set_callback(source, venture_work_service_quit,
		                      self->agent_loop, NULL);
		g_source_attach(source, self->agent_context);
		if (NULL != service_hook)
			service_hook(VENTURE_WORK_TEST_QUIT_SENT, service_hook_data);

		g_thread_join(self->thread);
		self->thread = NULL;
	}

	g_clear_pointer(&self->agent_loop, g_main_loop_unref);
	g_clear_pointer(&self->agent_context, g_main_context_unref);
	g_clear_pointer(&self->started, g_async_queue_unref);
	g_clear_pointer(&self->live, g_hash_table_unref);
	g_clear_pointer(&self->tickets, g_hash_table_unref);
	g_clear_pointer(&self->session_live, g_hash_table_unref);
	g_clear_pointer(&self->apply_serial, venture_fiber_serial_unref);
	g_mutex_clear(&self->lock);
	g_clear_object(&self->context);

	G_OBJECT_CLASS(venture_work_service_parent_class)->finalize(object);
}

static void
venture_work_service_class_init(VentureWorkServiceClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = venture_work_service_finalize;

	/**
	 * VentureWorkService::session-output:
	 * @self: the service
	 * @session_id: which session
	 * @text: a fragment of what the agent is saying
	 *
	 * Emitted on the main thread as a session's turn produces output.
	 *
	 * A turn takes minutes and a CLI agent narrates the whole way; a
	 * harness that showed nothing until it finished would be
	 * indistinguishable from one that had hung. The fragments are not
	 * stored -- the finished turn is, once -- so a subscriber that
	 * misses some has lost nothing but the watching.
	 */
	venture_work_signals[VENTURE_WORK_SIGNAL_SESSION_OUTPUT] =
		g_signal_new("session-output", G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		             G_TYPE_NONE, 2, G_TYPE_INT64, G_TYPE_STRING);

	/**
	 * VentureWorkService::session-finished:
	 * @self: the service
	 * @session_id: which session
	 * @failure: (nullable): why it failed, or %NULL if it did not
	 *
	 * Emitted on the main thread when a turn is over and its record is
	 * written.
	 */
	venture_work_signals[VENTURE_WORK_SIGNAL_SESSION_FINISHED] =
		g_signal_new("session-finished", G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		             G_TYPE_NONE, 2, G_TYPE_INT64, G_TYPE_STRING);
}

static void
venture_work_service_init(VentureWorkService *self)
{
	g_mutex_init(&self->lock);
	self->live = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL,
	                                   g_object_unref);
	self->tickets = g_hash_table_new(g_direct_hash, g_direct_equal);
	self->session_live = g_hash_table_new_full(g_direct_hash, g_direct_equal,
	                                           NULL, g_object_unref);
	self->max_concurrent = 1;
	self->apply_serial = venture_fiber_serial_new("forge run updates");
}

static void venture_work_modules_changed(VentureModuleRegistry *modules, gpointer data)
{
	VentureWorkService *self = data;
	GHashTableIter iter;
	gpointer value;
	if (venture_module_registry_is_enabled(modules, "forge") && venture_module_registry_is_enabled(modules, "integrations")) return;
	g_mutex_lock(&self->lock);
	g_hash_table_iter_init(&iter, self->live);
	while (g_hash_table_iter_next(&iter, NULL, &value)) g_cancellable_cancel(value);
	g_mutex_unlock(&self->lock);
}

/* Where the database's own actions find the service. Weak: the context
 * owns it, and an action outlives a service that was turned off. */
#define VENTURE_WORK_SERVICE_KEY "venture-work-service"

static void
work_service_ref_free(gpointer data)
{
	g_weak_ref_clear(data);
	g_free(data);
}

VentureWorkService *
venture_work_service_new(
	VentureContext	 *context,
	GError		**error
){
	g_autoptr(VentureWorkService) self = NULL;
	gboolean runs_enabled = FALSE;
	gint64 concurrency = 1;

	g_return_val_if_fail(VENTURE_IS_CONTEXT(context), NULL);

	g_object_get(venture_context_get_config(context),
	             "forge-runs-enabled", &runs_enabled,
	             "forge-run-concurrency", &concurrency, NULL);

	if (!venture_context_module_enabled(context, "forge"))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG,
		                    "The forge module is disabled in configuration");
		return NULL;
	}

	/* Before the thread exists, so nothing races with it; and before the
	 * switch is asked, because turning runs off and restarting is how a
	 * run that will not stop gets stopped. */
	venture_work_service_reconcile(context);

	if (!runs_enabled)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG,
		                    "Coding runs are turned off");
		return NULL;
	}

	self = g_object_new(VENTURE_TYPE_WORK_SERVICE, NULL);
	self->context = g_object_ref(context);
	g_signal_connect_object(venture_context_get_modules(context), "changed", G_CALLBACK(venture_work_modules_changed), self, 0);
	self->max_concurrent = (concurrency > 0) ? (guint)concurrency : 1;
	{
		GWeakRef *ref = g_new0(GWeakRef, 1);

		g_weak_ref_init(ref, self);
		g_object_set_data_full(G_OBJECT(venture_context_get_database(context)),
		                       VENTURE_WORK_SERVICE_KEY, ref,
		                       work_service_ref_free);
	}

	self->agent_context = g_main_context_new();
	self->agent_loop = g_main_loop_new(self->agent_context, FALSE);
	self->started = g_async_queue_new();
	self->thread = g_thread_new("venture-work", venture_work_service_thread,
	                            self);

	/* Wait for the loop to be running before accepting work, so an early
	 * job cannot be attached to a context nobody is iterating. */
	g_async_queue_pop(self->started);

	return g_steal_pointer(&self);
}

guint
venture_work_service_count_live(VentureWorkService *self)
{
	guint count;

	g_return_val_if_fail(VENTURE_IS_WORK_SERVICE(self), 0);

	g_mutex_lock(&self->lock);
	count = g_hash_table_size(self->live);
	g_mutex_unlock(&self->lock);

	return count;
}

gboolean
venture_work_service_cancel(
	VentureWorkService	*self,
	gint64			 run_id
){
	VentureDatabase *database;
	g_autoptr(VentureEntity) run = NULL;
	g_autoptr(GDateTime) now = NULL;
	g_autoptr(GError) error = NULL;
	GCancellable *cancellable;
	VentureActor actor;

	g_return_val_if_fail(VENTURE_IS_WORK_SERVICE(self), FALSE);

	g_mutex_lock(&self->lock);
	cancellable = g_hash_table_lookup(self->live, GINT_TO_POINTER(run_id));

	if (NULL != cancellable)
		g_cancellable_cancel(cancellable);

	g_mutex_unlock(&self->lock);

	if (NULL != cancellable)
		return TRUE;

	/* One that waits for somebody to start it has no thread to stop: the
	 * record is all there is, and it is told here. */
	database = venture_context_get_database(self->context);
	run = venture_database_get(database, VENTURE_TYPE_FORGE_RUN, run_id, NULL);
	if (NULL == run || !venture_work_run_waits(run))
		return FALSE;

	actor.kind = VENTURE_ACTOR_KIND_SYSTEM;
	actor.name = "forge-run";
	actor.prompt = NULL;
	actor.request_id = NULL;
	actor.approved_by = NULL;
	now = venture_time_now();
	g_object_set(run, "state", VENTURE_FORGE_RUN_STATE_CANCELLED,
	             "finished-at", now, NULL);
	if (!venture_database_save(database, run, &actor, &error))
	{
		g_warning("venture_work_service: cannot cancel run #%"
		          G_GINT64_FORMAT ": %s", run_id, error->message);
		return FALSE;
	}
	return TRUE;
}

/*
 * Takes @ticket_id's place among the runs, if there is one to take.
 * venture_work_release() gives it back; a run that started gives it back
 * itself, when it is over.
 */
static gboolean
venture_work_reserve(
	VentureWorkService	 *self,
	gint64			  ticket_id,
	GError			**error
){
	const gchar *refusal = NULL;

	g_mutex_lock(&self->lock);
	/* Two runs on one ticket would work on one branch, in one place. */
	if (g_hash_table_contains(self->tickets, GINT_TO_POINTER(ticket_id)))
		refusal = "A run for that ticket is already going";
	else if (g_hash_table_size(self->tickets) >= self->max_concurrent)
		refusal = "Too many runs are already going";
	else
		g_hash_table_add(self->tickets, GINT_TO_POINTER(ticket_id));
	g_mutex_unlock(&self->lock);

	if (NULL == refusal)
		return TRUE;
	g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT, refusal);
	return FALSE;
}

static void
venture_work_release(
	VentureWorkService	*self,
	gint64			 ticket_id
){
	g_mutex_lock(&self->lock);
	g_hash_table_remove(self->tickets, GINT_TO_POINTER(ticket_id));
	g_mutex_unlock(&self->lock);
}

/*
 * Whether @rule may start another run today.
 *
 * Counted from the records, so a restart forgets nothing, and since
 * midnight UTC, which is where a daily budget's window starts too. Every
 * start counts, however it ended: what the limit guards against is a loop,
 * and a loop of failures is one. A run still waiting for a person has not
 * started and does not count.
 */
static gboolean
venture_work_rule_allows_today(
	VentureWorkService	 *self,
	VentureEntity		 *rule,
	GError			**error
){
	VentureDatabase *database = venture_context_get_database(self->context);
	/* Every run of the rule, whoever may read them. */
	g_autoptr(VentureAccessScope) internal = venture_access_policy_enter(
		venture_database_get_access_policy(database), NULL);
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GDateTime) now = NULL;
	g_autoptr(GDateTime) utc = NULL;
	g_autoptr(GDateTime) midnight = NULL;
	g_autoptr(GError) local = NULL;
	g_autofree gchar *since = NULL;
	gint64 limit = 0;
	gint64 count;

	g_object_get(rule, "max-runs-per-day", &limit, NULL);
	if (limit <= 0)
		return TRUE;

	now = venture_time_now();
	utc = g_date_time_to_utc(now);
	midnight = g_date_time_new_utc(g_date_time_get_year(utc),
	                               g_date_time_get_month(utc),
	                               g_date_time_get_day_of_month(utc),
	                               0, 0, 0);
	since = venture_time_to_string(midnight);

	query = venture_query_new(VENTURE_TYPE_FORGE_RUN);
	if (!venture_query_add_filter_int(query, "rule-id", VENTURE_FILTER_OP_EQ,
	                                  venture_entity_get_id(rule), error) ||
	    !venture_query_add_filter_string(query, "started-at",
	                                     VENTURE_FILTER_OP_GTE, since, error))
		return FALSE;
	venture_query_set_include_deleted(query, TRUE);

	count = venture_database_count(database, query, &local);
	if (NULL != local)
	{
		g_propagate_error(error, g_steal_pointer(&local));
		return FALSE;
	}
	if (count < limit)
		return TRUE;

	g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT,
	            "That rule has started %" G_GINT64_FORMAT " of the %"
	            G_GINT64_FORMAT " runs it may start in a day (UTC)", count,
	            limit);
	return FALSE;
}

/* Refuses a second run waiting on one ticket: starting both would do the
 * work twice, and a caller that asks in a loop would fill the page. */
static gboolean
venture_work_none_waiting(
	VentureWorkService	 *self,
	gint64			  ticket_id,
	GError			**error
){
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_FORGE_RUN);
	g_autoptr(GPtrArray) runs = NULL;
	guint i;

	if (!venture_query_add_filter_int(query, "ticket-id", VENTURE_FILTER_OP_EQ,
	                                  ticket_id, error) ||
	    !venture_query_add_filter_string(query, "state", VENTURE_FILTER_OP_EQ,
	                                     "queued", error))
		return FALSE;
	venture_query_set_limit(query, 0);
	runs = venture_database_find(venture_context_get_database(self->context),
	                             query, error);
	if (NULL == runs)
		return FALSE;

	for (i = 0; i < runs->len; i++)
	{
		if (!venture_work_run_waits(g_ptr_array_index(runs, i)))
			continue;
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT,
		            "Run #%" G_GINT64_FORMAT " on that ticket is already "
		            "waiting for somebody to start it",
		            venture_entity_get_id(g_ptr_array_index(runs, i)));
		return FALSE;
	}
	return TRUE;
}

/*
 * Everything git needs to check out @repo, for work belonging to
 * @organization_id: where from, as whom, and with which credential. Reads
 * records and settings, so it happens on the main thread; the caller says
 * where the checkout goes and which branch it is on.
 */
static VentureWorkJob *
venture_work_checkout_new(
	VentureWorkService	 *self,
	VentureEntity		 *repo,
	gint64			  organization_id,
	GError			**error
){
	VentureDatabase *database = venture_context_get_database(self->context);
	g_autoptr(VentureEntity) forge = NULL;
	g_autoptr(VentureForgeCredentials) credentials = NULL;
	g_autofree gchar *repo_name = NULL;
	g_autofree gchar *default_branch = NULL;
	g_autofree gchar *repo_clone_url = NULL;
	g_autofree gchar *forge_clone_base = NULL;
	g_autofree gchar *forge_base_url = NULL;
	g_autofree gchar *clone_url = NULL;
	VentureWorkJob *job;
	gint64 forge_id = 0;
	gint64 git_timeout = 0;

	g_object_get(repo, "name", &repo_name, "default-branch", &default_branch,
	             "clone-url", &repo_clone_url, "forge-id", &forge_id, NULL);

	forge = venture_database_get(database, VENTURE_TYPE_FORGE, forge_id, error);
	if (NULL == forge)
	{
		if (NULL != error && NULL == *error)
			g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND,
			            "The forge of \"%s\" is not there", repo_name);
		return NULL;
	}

	g_object_get(forge, "clone-base-url", &forge_clone_base,
	             "base-url", &forge_base_url, NULL);
	credentials = venture_forge_credentials_acquire(database, forge_id, error);
	if (NULL == credentials)
		return NULL;
	if (organization_id != venture_entity_get_organization_id(repo) ||
	    organization_id != venture_entity_get_organization_id(forge))
	{
		g_set_error_literal(error, VENTURE_ERROR,
		                    VENTURE_ERROR_PERMISSION_DENIED,
		                    "Run sources must belong to one organization");
		return NULL;
	}

	/*
	 * Where git clones from, which is routinely not where the API lives:
	 * a Forgejo behind a reverse proxy answers HTTPS on one host and SSH
	 * on another. Composed from the repository's own URL if it has one,
	 * then the forge's clone base, then the API base.
	 */
	clone_url = venture_forge_clone_url(repo_clone_url, forge_clone_base,
	                                    forge_base_url, repo_name);
	if (NULL == clone_url)
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG,
		            "Cannot work out where to clone \"%s\" from; set a "
		            "clone base on the forge or a clone URL on the "
		            "repository", repo_name);
		return NULL;
	}
	if (!venture_forge_credentials_check_clone(credentials, clone_url, error))
		return NULL;

	job = g_new0(VentureWorkJob, 1);
	job->credentials = g_steal_pointer(&credentials);
	job->clone_url = g_steal_pointer(&clone_url);
	job->base_branch = g_steal_pointer(&default_branch);
	/* Only for an HTTPS clone: over SSH the key agent answers and the
	 * helper is never called. */
	if (!g_ascii_strncasecmp(job->clone_url, "https://", 8))
		job->token = g_strdup(venture_forge_credentials_get_token(job->credentials));

	g_object_get(venture_context_get_config(self->context),
	             "forge-git-path", &job->git_path,
	             "forge-git-author-name", &job->git_author_name,
	             "forge-git-author-email", &job->git_author_email,
	             "forge-git-timeout", &git_timeout, NULL);
	job->git_timeout = venture_work_limit(0, git_timeout,
	                                      VENTURE_WORK_GIT_TIMEOUT);
	return job;
}

/* The provider's own settings, resolved for whoever is asking. */
static void
venture_work_job_set_provider(
	VentureWorkService	*self,
	VentureWorkJob		*job,
	gint64			 organization_id
){
	VentureDatabase *database = venture_context_get_database(self->context);
	g_autoptr(GError) error = NULL;

	job->configured_provider = venture_ai_provider_service_create_provider(
		venture_ai_provider_service_get(database), organization_id, "coding",
		venture_access_policy_get_actor(venture_database_get_access_policy(database)),
		&error);
	if (NULL == job->configured_provider)
		job->provider_failure = g_strdup(error->message);
	job->provider = g_strdup((NULL != job->configured_provider)
		? ai_provider_get_name(job->configured_provider) : "unconfigured");
}

/*
 * Writes the run down and, unless it is to wait, hands it to the agent
 * thread. @run is a waiting run being started, or NULL for a new one.
 *
 * Every refusal is asked again when a waiting run starts: it may have
 * waited a week, and the budget, the daily limit and the rule are today's.
 *
 * Returns: the run's id, or 0 on error
 */
static gint64
venture_work_begin(
	VentureWorkService	 *self,
	gint64			  ticket_id,
	VentureEntity		 *waiting,
	const VentureActor	 *actor,
	GError			**error
){
	VentureDatabase *database = venture_context_get_database(self->context);
	g_autoptr(VentureEntity) ticket = NULL;
	g_autoptr(VentureEntity) repo = NULL;
	g_autoptr(VentureEntity) rule = NULL;
	g_autoptr(VentureEntity) run = NULL;
	g_autoptr(GDateTime) now = NULL;
	g_autofree gchar *title = NULL;
	g_autofree gchar *description = NULL;
	g_autofree gchar *prefix = NULL;
	g_autofree gchar *rule_prompt = NULL;
	VentureWorkJob *job = NULL;
	RunData *data;
	VentureIssueType issue_type = VENTURE_ISSUE_TYPE_TASK;
	gboolean require_approval = FALSE;
	gboolean saved;
	gint64 repo_id = 0;
	gint64 rule_id = 0;
	gint64 rule_turns = 0;
	gint64 rule_timeout = 0;
	gint64 max_turns = 0;
	gint64 timeout = 0;
	gint64 run_id;

	ticket = venture_database_get(database, VENTURE_TYPE_TICKET, ticket_id,
	                              error);

	if (NULL == ticket)
		return 0;

	g_object_get(ticket, "repo-id", &repo_id, "issue-type", &issue_type,
	             "title", &title, "description", &description, NULL);

	if (0 == repo_id)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND,
		                    "That ticket names no repository");
		return 0;
	}

	/* The budget is asked before the rule: a run refused for money is
	 * refused whatever the rule says, and the refusal names the budget. */
	if (!venture_factory_budget_allows_run(self->context, repo_id, error))
		return 0;

	if (NULL == waiting)
	{
		rule = (VentureEntity *)venture_forge_rule_resolve(database, repo_id,
		                                                   issue_type, NULL);

		if (NULL == rule)
		{
			g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND,
			                    "No rule covers that ticket, so nothing runs");
			return 0;
		}
	}
	else
	{
		gboolean enabled = FALSE;

		/* The rule that asked, not whichever would answer now: it is
		 * the one the person is agreeing to. */
		g_object_get(waiting, "rule-id", &rule_id, NULL);
		rule = venture_database_get(database, VENTURE_TYPE_FORGE_RULE,
		                            rule_id, NULL);
		if (NULL != rule)
			g_object_get(rule, "enabled", &enabled, NULL);
		if (NULL == rule || venture_entity_is_deleted(rule) || !enabled)
		{
			g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT,
			                    "The rule that queued this run is gone or "
			                    "switched off; cancel the run");
			return 0;
		}
	}

	g_object_get(rule, "max-turns", &rule_turns, "timeout-seconds",
	             &rule_timeout, "require-approval", &require_approval,
	             "prompt", &rule_prompt, NULL);

	repo = venture_database_get(database, VENTURE_TYPE_FORGE_REPO, repo_id,
	                            error);

	if (NULL == repo)
		return 0;

	g_object_get(repo, "branch-prefix", &prefix, NULL);
	job = venture_work_checkout_new(self, repo,
	                                venture_entity_get_organization_id(ticket),
	                                error);
	if (NULL == job)
		return 0;
	job->ticket_id = ticket_id;

	if (NULL == waiting)
	{
		run = VENTURE_ENTITY(venture_forge_run_new());
		venture_entity_set_organization_id(run,
			venture_entity_get_organization_id(ticket));
		g_object_get(rule, "runner", &job->runner, "outcome", &job->outcome,
		             NULL);
		g_object_set(run,
		             "connection-id", venture_forge_credentials_get_connection_id(job->credentials),
		             "credential-version", venture_forge_credentials_get_connection_version(job->credentials),
		             "ticket-id", ticket_id,
		             "rule-id", venture_entity_get_id(rule),
		             "state", VENTURE_FORGE_RUN_STATE_QUEUED,
		             "runner", job->runner,
		             "outcome", job->outcome,
		             NULL);
	}
	else
	{
		gint64 connection_id = 0;
		gint64 credential_version = 0;

		run = g_object_ref(waiting);
		g_object_get(run, "runner", &job->runner, "outcome", &job->outcome,
		             "connection-id", &connection_id,
		             "credential-version", &credential_version, NULL);
		/* The record says which credential it was queued for, and is
		 * evidence: it cannot be made to say another. */
		if (connection_id != venture_forge_credentials_get_connection_id(job->credentials) ||
		    credential_version != venture_forge_credentials_get_connection_version(job->credentials))
		{
			g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT,
			                    "The forge's credentials changed since this "
			                    "run was queued; cancel it and run the agent "
			                    "again");
			venture_work_job_free(job);
			return 0;
		}
	}

	/* The gate: written down, with no start time, and left there. It takes
	 * no place among the runs and no share of the day until it starts. */
	if (NULL == waiting && require_approval)
	{
		venture_work_job_free(job);
		venture_database_turn_take(database);
		saved = venture_work_none_waiting(self, ticket_id, error) &&
		        venture_database_save(database, run, actor, error);
		venture_database_turn_give(database);
		return saved ? venture_entity_get_id(run) : 0;
	}

	if (!venture_work_reserve(self, ticket_id, error))
	{
		venture_work_job_free(job);
		return 0;
	}

	/* Counted and recorded in one turn, so that two starts at once cannot
	 * both be the last one of the day. */
	now = venture_time_now();
	g_object_set(run, "started-at", now, NULL);
	venture_database_turn_take(database);
	saved = venture_work_rule_allows_today(self, rule, error) &&
	        venture_database_save(database, run, actor, error);
	venture_database_turn_give(database);
	if (!saved)
	{
		venture_work_release(self, ticket_id);
		venture_work_job_free(job);
		return 0;
	}

	run_id = venture_entity_get_id(run);
	job->run_id = run_id;

	g_object_get(venture_context_get_config(self->context),
	             "forge-run-timeout", &timeout,
	             "forge-run-max-turns", &max_turns, NULL);
	job->timeout_seconds = venture_work_limit(rule_timeout, timeout,
	                                          VENTURE_WORK_RUN_TIMEOUT);
	job->max_turns = venture_work_limit(rule_turns, max_turns,
	                                    VENTURE_WORK_MAX_TURNS);

	job->branch = venture_forge_branch_name(NULL, prefix, issue_type,
	                                        ticket_id, 0, title);
	job->workspace = g_build_filename(
		venture_config_get_state_dir(venture_context_get_config(self->context)),
		"forge", "work", job->branch, NULL);
	job->gitdir = g_strconcat(job->workspace, ".gitdir", NULL);

	venture_work_job_set_provider(self, job,
	                              venture_entity_get_organization_id(ticket));
	job->model = NULL;
	job->system_prompt = g_strdup(
		"You are working in a git checkout. Make the smallest change that "
		"fixes the problem described, and explain what you changed in one "
		"line first.");
	job->prompt = g_strdup_printf("%s%s%s\n\n%s",
	                              (NULL != rule_prompt) ? rule_prompt : "",
	                              (NULL != rule_prompt) ? "\n\n" : "",
	                              (NULL != title) ? title : "",
	                              (NULL != description) ? description : "");

	data = g_new0(RunData, 1);
	data->self = g_object_ref(self);
	data->job = job;
	data->cancellable = g_object_ref(venture_forge_credentials_get_cancellable(job->credentials));

	g_mutex_lock(&self->lock);
	g_hash_table_insert(self->live, GINT_TO_POINTER(run_id),
	                    g_object_ref(data->cancellable));
	g_mutex_unlock(&self->lock);

	/* Onto the agent thread. Everything after this point happens there. */
	g_main_context_invoke_full(self->agent_context, G_PRIORITY_DEFAULT,
	                           venture_work_run, data, venture_work_run_free);

	return run_id;
}

gint64
venture_work_service_start_for_ticket(
	VentureWorkService	 *self,
	gint64			  ticket_id,
	const gchar		 *requested_by,
	GError			**error
){
	VentureActor actor;

	g_return_val_if_fail(VENTURE_IS_WORK_SERVICE(self), 0);

	actor.kind = VENTURE_ACTOR_KIND_USER;
	actor.name = requested_by;
	actor.prompt = NULL;
	actor.request_id = NULL;
	actor.approved_by = NULL;

	return venture_work_begin(self, ticket_id, NULL, &actor, error);
}

gboolean
venture_work_service_start_waiting(
	VentureWorkService	 *self,
	gint64			  run_id,
	const VentureActor	 *actor,
	GError			**error
){
	g_autoptr(VentureEntity) run = NULL;
	gint64 ticket_id = 0;

	g_return_val_if_fail(VENTURE_IS_WORK_SERVICE(self), FALSE);

	run = venture_database_get(venture_context_get_database(self->context),
	                           VENTURE_TYPE_FORGE_RUN, run_id, error);
	if (NULL == run)
	{
		if (NULL != error && NULL == *error)
			g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND,
			            "No run #%" G_GINT64_FORMAT, run_id);
		return FALSE;
	}
	if (!venture_work_run_waits(run))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT,
		                    "That run is not waiting to be started");
		return FALSE;
	}

	g_object_get(run, "ticket-id", &ticket_id, NULL);
	return 0 != venture_work_begin(self, ticket_id, run, actor, error);
}

/* --- "Start this run", on the run's page --------------------------------- */

/* The service working for @database, if coding runs are on. */
static VentureWorkService *
work_service_of(VentureDatabase *database)
{
	GWeakRef *ref = g_object_get_data(G_OBJECT(database),
	                                  VENTURE_WORK_SERVICE_KEY);

	return (NULL != ref) ? g_weak_ref_get(ref) : NULL;
}

/*
 * Who may press it, and when. The rule asked for a person, so a person it
 * is: a token is a program's, whoever made it, and an agent holding one
 * could otherwise start what it had queued. Whether that person may touch
 * the run at all is asked by the registry, as for every action.
 */
static gboolean
work_start_allowed(
	VentureAction		 *action,
	VentureEntity		 *entity,
	const VentureActor	 *actor,
	GError			**error
){
	VentureDatabase *database = venture_action_get_data(action);
	const VentureAuthPrincipal *principal = venture_access_policy_get_actor(
		venture_database_get_access_policy(database));
	g_autoptr(VentureWorkService) service = NULL;

	if (!venture_work_run_waits(entity))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT,
		                    "That run is not waiting to be started");
		return FALSE;
	}
	if (NULL == actor || VENTURE_ACTOR_KIND_USER != actor->kind ||
	    (NULL != principal && (0 != principal->token_id ||
	                           VENTURE_USER_ROLE_SERVICE == principal->role)))
	{
		g_set_error_literal(error, VENTURE_ERROR,
		                    VENTURE_ERROR_PERMISSION_DENIED,
		                    "This rule asks before running: a person has to "
		                    "start the run, signed in to VENTURE");
		return FALSE;
	}
	service = work_service_of(database);
	if (NULL == service)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG,
		                    "Coding runs are turned off in settings");
		return FALSE;
	}
	return TRUE;
}

static VentureEntity *
work_start_invoke(
	VentureAction		 *action,
	VentureEntity		 *entity,
	GHashTable		 *params,
	const VentureActor	 *actor,
	GError			**error
){
	VentureDatabase *database = venture_action_get_data(action);
	g_autoptr(VentureWorkService) service = work_service_of(database);

	(void)params;

	if (NULL == service)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG,
		                    "Coding runs are turned off in settings");
		return NULL;
	}
	if (!venture_work_service_start_waiting(service,
	                                        venture_entity_get_id(entity),
	                                        actor, error))
		return NULL;
	return venture_database_get(database, VENTURE_TYPE_FORGE_RUN,
	                            venture_entity_get_id(entity), error);
}

void
venture_work_actions_register(VentureDatabase *database)
{
	g_autoptr(GPtrArray) parameters = g_ptr_array_new_with_free_func(
		(GDestroyNotify)venture_field_spec_free);
	g_autoptr(VentureAction) action = NULL;
	g_autoptr(GError) error = NULL;

	/*
	 * Not stageable: that would put a second approval in front of this
	 * one, and offer the assistant a tool for it. Its own transaction,
	 * because the run must be committed before the thread is told.
	 */
	action = g_object_new(VENTURE_TYPE_ACTION,
		"data-class", VENTURE_DATA_CLASS_PLATFORM,
		"type-name", "forge_run", "name", "start",
		"label", "Start this run",
		"description", "Start a run its rule queued for a person to approve; "
		               "refused to API tokens",
		"parameters", parameters, "stageable", FALSE,
		"service-transaction", TRUE, "roles", VENTURE_USER_ROLE_EDITOR, NULL);
	if (!venture_action_registry_register(
		venture_database_get_action_registry(database), action,
		work_start_allowed, work_start_invoke, database, NULL, &error))
		g_error("Coding run action registration: %s", error->message);
}

/* ==========================================================================
 * Harness sessions
 *
 * The other half of the same machinery. A run is one shot and unattended;
 * a session is the same providers, on the same thread, driven a turn at a
 * time by somebody reading the output.
 *
 * Every turn rebuilds everything -- the provider, the executor and the
 * message list, from the turns stored on the record. Nothing about a
 * session lives in memory between turns except a #GCancellable, which is
 * what makes a session survive a restart: there is no state to lose. It
 * also means the two threads exchange nothing but plain data, which is
 * rule three at the top of this file and the one that keeps the agent
 * thread away from the database.
 * ========================================================================== */

/* One stored turn, crossing to the agent thread as plain data. */
typedef struct
{
	gboolean	 from_user;
	gchar		*body;
} SessionMessage;

static void
session_message_free(gpointer data)
{
	SessionMessage *message = data;

	if (NULL == message)
		return;

	g_free(message->body);
	g_free(message);
}

/* Everything one turn needs, assembled on the main thread. */
typedef struct
{
	VentureWorkService	*self;
	AiProvider *configured_provider;
	gchar *provider_failure;
	gint64			 session_id;
	gchar			*provider;
	gchar			*model;
	gchar			*effort;
	gchar			*workspace;
	gchar			*system_prompt;
	GPtrArray		*history;
	GCancellable		*cancellable;
	/* The clone this turn has to make first, or NULL when there is none
	 * to make; and why it cannot, when it cannot. */
	VentureWorkJob		*checkout;
	gchar			*checkout_failure;
} SessionTurn;

static void
session_turn_free(gpointer data)
{
	SessionTurn *turn = data;

	if (NULL == turn)
		return;

	g_clear_object(&turn->self);
	g_clear_object(&turn->cancellable);
	g_clear_object(&turn->configured_provider); g_free(turn->provider_failure);
	g_free(turn->provider);
	g_free(turn->model);
	g_free(turn->effort);
	g_free(turn->workspace);
	g_free(turn->system_prompt);
	g_clear_pointer(&turn->history, g_ptr_array_unref);
	venture_work_job_free(turn->checkout);
	g_free(turn->checkout_failure);
	g_free(turn);
}

/* What comes back: a fragment while it runs, or the finished turn. */
typedef struct
{
	VentureWorkService	*self;
	gint64			 session_id;
	gchar			*text;
	gchar			*failure;
	gint64			 input_tokens;
	gint64			 output_tokens;
	gboolean		 finished;
} SessionUpdate;

static void
session_update_free(gpointer data)
{
	SessionUpdate *update = data;

	if (NULL == update)
		return;

	g_clear_object(&update->self);
	g_free(update->text);
	g_free(update->failure);
	g_free(update);
}

/*
 * Applies a session update. On the main thread, always -- this and
 * venture_work_service_apply() are the only functions here that touch a
 * record.
 */
static gboolean
venture_work_session_apply(gpointer user_data)
{
	SessionUpdate *update = user_data;
	VentureWorkService *self = update->self;
	g_autoptr(VentureAccessScope) internal = venture_access_policy_enter(
		venture_database_get_access_policy(venture_context_get_database(self->context)), NULL);
	g_autoptr(VentureEntity) session = NULL;
	g_autoptr(GDateTime) now = NULL;
	VentureActor actor;

	/* A fragment is only ever watched, never stored. */
	if (!update->finished)
	{
		g_signal_emit(self,
		              venture_work_signals[VENTURE_WORK_SIGNAL_SESSION_OUTPUT],
		              0, update->session_id, update->text);
		return G_SOURCE_REMOVE;
	}

	session = venture_database_get(venture_context_get_database(self->context),
	                               VENTURE_TYPE_AGENT_SESSION,
	                               update->session_id, NULL);

	if (NULL == session)
		return G_SOURCE_REMOVE;

	now = venture_time_now();
	actor.kind = VENTURE_ACTOR_KIND_SYSTEM;
	actor.name = "harness";
	actor.prompt = NULL;
	actor.request_id = NULL;
	actor.approved_by = NULL;

	/* The reply, stored as the turn it is. A turn that failed leaves no
	 * assistant turn: there is nothing it said. */
	if (venture_string_is_empty(update->failure) &&
	    !venture_string_is_empty(update->text))
	{
		g_autoptr(VentureAgentTurn) reply = NULL;

		reply = venture_agent_turn_new();
		g_object_set(reply, "session-id", update->session_id,
		             "role", VENTURE_CHAT_ROLE_ASSISTANT,
		             "body", update->text, NULL);
		venture_entity_set_organization_id(VENTURE_ENTITY(reply),
			venture_entity_get_organization_id(session));
		venture_database_save(venture_context_get_database(self->context),
		                      VENTURE_ENTITY(reply), &actor, NULL);
	}

	/*
	 * The turn, onto the session as it is now. Closing one that is working
	 * cancels the turn, and the turn's end arrives afterwards: a session
	 * somebody closed stays closed, whatever became of what it was doing.
	 * Read again on a conflict, which is a close saved in between.
	 */
	{
		guint tries;

		for (tries = 0; tries < 4; tries++)
		{
			g_autoptr(GError) error = NULL;
			VentureAgentSessionState state = VENTURE_AGENT_SESSION_STATE_IDLE;
			gint64 turns = 0;
			gint64 input = 0;
			gint64 output = 0;

			if (tries > 0)
			{
				g_clear_object(&session);
				session = venture_database_get(
					venture_context_get_database(self->context),
					VENTURE_TYPE_AGENT_SESSION, update->session_id, NULL);
				if (NULL == session)
					break;
			}

			g_object_get(session, "state", &state, "turns", &turns,
			             "input-tokens", &input, "output-tokens", &output,
			             NULL);

			g_object_set(session,
				"turns", turns + 1,
				"input-tokens", input + update->input_tokens,
				"output-tokens", output + update->output_tokens,
				"last-activity-at", now, NULL);

			if (VENTURE_AGENT_SESSION_STATE_CLOSED != state)
			{
				gboolean failed = !venture_string_is_empty(update->failure);

				g_object_set(session, "state", failed
					? VENTURE_AGENT_SESSION_STATE_FAILED
					: VENTURE_AGENT_SESSION_STATE_IDLE, NULL);
				if (failed)
					g_object_set(session, "failure-reason",
					             update->failure, NULL);
			}

			if (venture_database_save(
				venture_context_get_database(self->context),
				VENTURE_ENTITY(session), &actor, &error))
				break;
			if (!g_error_matches(error, VENTURE_ERROR,
			                     VENTURE_ERROR_CONFLICT) || tries == 3)
			{
				g_warning("venture_work_service: cannot record session #%"
				          G_GINT64_FORMAT ": %s", update->session_id,
				          error->message);
				break;
			}
		}
	}

	g_mutex_lock(&self->lock);
	g_hash_table_remove(self->session_live,
	                    GINT_TO_POINTER(update->session_id));
	g_mutex_unlock(&self->lock);

	g_signal_emit(self,
	              venture_work_signals[VENTURE_WORK_SIGNAL_SESSION_FINISHED],
	              0, update->session_id, update->failure);

	return G_SOURCE_REMOVE;
}

static void
venture_work_session_apply_run(gpointer user_data)
{
	(void)venture_work_session_apply(user_data);
}

/* On the main thread: queued behind every earlier update, as a run's. */
static gboolean
venture_work_session_apply_queue(gpointer user_data)
{
	SessionUpdate *update = user_data;
	SessionUpdate *moved = g_new0(SessionUpdate, 1);

	*moved = *update;
	memset(update, 0, sizeof(*update));
	venture_fiber_serial_push(moved->self->apply_serial,
	                          venture_context_get_database(moved->self->context),
	                          venture_work_session_apply_run, moved,
	                          session_update_free);
	return G_SOURCE_REMOVE;
}

static void
venture_work_session_post(
	VentureWorkService	*self,
	SessionUpdate		*update
){
	update->self = g_object_ref(self);
	g_main_context_invoke_full(NULL, G_PRIORITY_DEFAULT,
	                           venture_work_session_apply_queue, update,
	                           session_update_free);
}

/* Each fragment the provider emits, on its way to the browser. */
static void
venture_work_session_on_event(
	AiEventSource	*source,
	AiEvent		*event,
	gpointer	 user_data
){
	SessionTurn *turn = user_data;
	SessionUpdate *update;
	const gchar *text;

	(void)source;

	switch (ai_event_get_kind(event))
	{
	case AI_EVENT_TEXT_DELTA:
		text = ai_event_get_text(event);
		break;

	case AI_EVENT_TOOL_STARTED:
	{
		AiToolUse *use;

		use = ai_event_get_tool_use(event);
		text = (NULL != use) ? ai_tool_use_get_name(use) : NULL;

		if (venture_string_is_empty(text))
			return;

		update = g_new0(SessionUpdate, 1);
		update->session_id = turn->session_id;
		update->text = g_strdup_printf("\n[%s]\n", text);
		venture_work_session_post(turn->self, update);
		return;
	}

	default:
		return;
	}

	if (venture_string_is_empty(text))
		return;

	update = g_new0(SessionUpdate, 1);
	update->session_id = turn->session_id;
	update->text = g_strdup(text);
	venture_work_session_post(turn->self, update);
}

/* Written into a session's repository once its checkout is complete. A
 * server that stopped half-way through a clone leaves one without it. */
#define VENTURE_WORK_SESSION_READY "venture-ready"

/*
 * Whether @workspace is a finished checkout, or something else that is not
 * this file's to replace: a directory with files in it and no repository
 * beside it was put there by somebody -- by hand, before sessions cloned
 * anything -- and is worked in as it is.
 */
static gboolean
venture_work_session_checked_out(const gchar *workspace)
{
	g_autofree gchar *gitdir = g_strconcat(workspace, ".gitdir", NULL);
	g_autofree gchar *ready = g_build_filename(gitdir,
	                                           VENTURE_WORK_SESSION_READY, NULL);
	g_autoptr(GDir) dir = NULL;

	if (g_file_test(ready, G_FILE_TEST_EXISTS) &&
	    g_file_test(workspace, G_FILE_TEST_IS_DIR))
		return TRUE;
	if (g_file_test(gitdir, G_FILE_TEST_EXISTS))
		return FALSE;
	dir = g_dir_open(workspace, 0, NULL);
	return (NULL != dir) && (NULL != g_dir_read_name(dir));
}

/* Clones a session's repository, on the agent thread. What it made is
 * removed again if it did not finish, so the next turn starts clean. */
static gboolean
venture_work_session_clone(
	SessionTurn	 *turn,
	GError		**error
){
	VentureWorkJob *job = turn->checkout;
	SessionUpdate *update;
	g_autofree gchar *ready = NULL;
	gulong handler;
	gboolean ok;

	update = g_new0(SessionUpdate, 1);
	update->session_id = turn->session_id;
	update->text = g_strdup("[cloning the repository]\n");
	venture_work_session_post(turn->self, update);

	/* Git waits on the credential's own cancellable; closing the session
	 * has to reach it too. */
	handler = g_cancellable_connect(turn->cancellable,
		G_CALLBACK(git_wait_cancelled),
		g_object_ref(venture_forge_credentials_get_cancellable(job->credentials)),
		g_object_unref);
	ready = g_build_filename(job->gitdir, VENTURE_WORK_SESSION_READY, NULL);
	ok = venture_work_prepare(job, error) &&
	     g_file_set_contents(ready, "", 0, error);
	g_cancellable_disconnect(turn->cancellable, handler);

	if (!ok)
		venture_work_remove_checkout(job);
	return ok;
}

/*
 * One turn, on the agent thread.
 *
 * The provider is built here and thrown away here. A CLI provider is a
 * subprocess either way, and an API provider costs a struct; keeping
 * either between turns would be state on this thread that a restart
 * silently loses, and the stored turns are the truth about a session.
 */
static gboolean
venture_work_session_run(gpointer user_data)
{
	SessionTurn *turn = user_data;
	g_autoptr(AiProvider) provider = NULL;
	g_autoptr(AiToolExecutor) executor = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *reply = NULL;
	SessionUpdate *update;
	GList *messages = NULL;
	GObject *object;
	gulong handler = 0;
	guint i;

	object = turn->configured_provider ? G_OBJECT(g_object_ref(turn->configured_provider)) : NULL;

	if (NULL == object)
	{
		update = g_new0(SessionUpdate, 1);
		update->session_id = turn->session_id;
		update->finished = TRUE;
		update->failure = g_strdup(turn->provider_failure ? turn->provider_failure : "Configure this organization's coding provider");
		venture_work_session_post(turn->self, update);
		return G_SOURCE_REMOVE;
	}

	provider = AI_PROVIDER(object);

	/* The checkout, on the first turn that needs it. Here and not when
	 * the session was opened: a clone takes as long as it takes. */
	if (NULL != turn->checkout_failure || NULL != turn->checkout)
	{
		gboolean ready = (NULL != turn->checkout) &&
		                 venture_work_session_clone(turn, &error);

		if (!ready)
		{
			update = g_new0(SessionUpdate, 1);
			update->session_id = turn->session_id;
			update->finished = TRUE;
			if (g_cancellable_is_cancelled(turn->cancellable))
				update->failure = g_strdup("Stopped");
			else
				update->failure = g_strdup_printf(
					"The repository could not be cloned: %s",
					(NULL != turn->checkout_failure)
						? turn->checkout_failure : error->message);
			venture_work_session_post(turn->self, update);
			return G_SOURCE_REMOVE;
		}
	}

	if (!venture_string_is_empty(turn->model) && AI_IS_CLIENT(object))
		ai_client_set_model(AI_CLIENT(object), turn->model);

	/*
	 * A CLI provider is started in the workspace and brings its own
	 * tools; an API provider gets VENTURE's confined ones, rooted there.
	 * Neither gets ai-glib's built-ins, whose file tools take absolute
	 * paths and whose bash tool is a shell in this process.
	 */
	executor = ai_tool_executor_new_empty();

	if (AI_IS_CLI_CLIENT(object))
	{
		if (!venture_string_is_empty(turn->workspace))
			ai_cli_client_set_working_directory(AI_CLI_CLIENT(object),
			                                    turn->workspace);

		/* Only when it was chosen: the client's own default is
		 * "medium", and setting that explicitly is indistinguishable
		 * from a person having asked for it. */
		if (!venture_string_is_empty(turn->effort))
			ai_cli_client_set_effort_level(AI_CLI_CLIENT(object),
			                               turn->effort);
	}
	else if (!venture_string_is_empty(turn->workspace))
	{
		venture_work_tools_register(executor, turn->workspace);
	}

	/* Streamed, so the browser sees the agent working rather than a
	 * blank panel for the length of a turn. */
	ai_tool_executor_set_stream(executor, TRUE);
	handler = g_signal_connect(executor, "event",
	                           G_CALLBACK(venture_work_session_on_event),
	                           turn);

	for (i = 0; i < turn->history->len; i++)
	{
		SessionMessage *message;

		message = g_ptr_array_index(turn->history, i);

		if (venture_string_is_empty(message->body))
			continue;

		messages = g_list_append(messages, message->from_user
			? ai_message_new_user(message->body)
			: ai_message_new_assistant(message->body));
	}

	reply = ai_tool_executor_run(executor, provider, messages,
	                             turn->system_prompt, 8192,
	                             turn->cancellable, &error);

	g_list_free_full(messages, g_object_unref);
	g_signal_handler_disconnect(executor, handler);

	update = g_new0(SessionUpdate, 1);
	update->session_id = turn->session_id;
	update->finished = TRUE;

	if (g_cancellable_is_cancelled(turn->cancellable))
		update->failure = g_strdup("Stopped");
	else if (NULL == reply)
		update->failure = g_strdup((NULL != error) ? error->message
		                                           : "the provider failed");
	else
		update->text = g_steal_pointer(&reply);

	venture_work_session_post(turn->self, update);

	return G_SOURCE_REMOVE;
}

/*
 * Whether @path is somewhere a session may work.
 *
 * Under one of the configured roots, compared as resolved paths so that
 * a symlink or a `..` cannot walk out of one. An empty list means no
 * host path is allowed at all, which is the default: running a coding
 * agent with write access to a tree on this machine is a grant an
 * operator makes deliberately.
 */
static gboolean
venture_work_session_path_allowed(
	VentureWorkService	 *self,
	const gchar		 *path,
	gchar			**out_resolved,
	GError			**error
){
	g_auto(GStrv) roots = NULL;
	g_autofree gchar *resolved = NULL;
	gsize i;

	g_object_get(venture_context_get_config(self->context),
	             "forge-workspace-roots", &roots, NULL);

	if ((NULL == roots) || (NULL == roots[0]))
	{
		g_set_error_literal(error, VENTURE_ERROR,
		                    VENTURE_ERROR_PERMISSION_DENIED,
		                    "No workspace roots are configured, so a session "
		                    "may only work in a checkout it clones. Set "
		                    "forge.workspace_roots to allow a directory on "
		                    "this machine.");
		return FALSE;
	}

	if (!g_path_is_absolute(path))
	{
		g_set_error_literal(error, VENTURE_ERROR,
		                    VENTURE_ERROR_INVALID_ARGUMENT,
		                    "A workspace must be an absolute path");
		return FALSE;
	}

	resolved = realpath(path, NULL);

	if (NULL == resolved)
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND,
		            "There is no directory at \"%s\"", path);
		return FALSE;
	}

	for (i = 0; NULL != roots[i]; i++)
	{
		g_autofree gchar *root = NULL;

		root = realpath(roots[i], NULL);

		if (NULL == root)
			continue;

		/*
		 * The separator matters: without it "/srv/venture-secrets"
		 * counts as being under "/srv/venture".
		 */
		if ((0 == g_strcmp0(resolved, root)) ||
		    (g_str_has_prefix(resolved, root) &&
		     (G_DIR_SEPARATOR == resolved[strlen(root)])))
		{
			if (NULL != out_resolved)
				*out_resolved = g_steal_pointer(&resolved);

			return TRUE;
		}
	}

	g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED,
	            "\"%s\" is not under any configured workspace root", path);

	return FALSE;
}

gint64
venture_work_service_session_open(
	VentureWorkService		 *self,
	const VentureAgentSessionSpec	 *spec,
	GError				**error
){
	g_autoptr(VentureAgentSession) session = NULL;
	g_autoptr(VentureEntity) organization = NULL;
	g_autoptr(VentureAccessScope) organization_scope = NULL;
	g_autofree gchar *workspace = NULL;
	g_autoptr(GDateTime) now = NULL;
	VentureActor actor;
	gboolean cloned;

	g_return_val_if_fail(VENTURE_IS_WORK_SERVICE(self), 0);
	g_return_val_if_fail(NULL != spec, 0);

	if (venture_string_is_empty(spec->provider))
	{
		g_set_error_literal(error, VENTURE_ERROR,
		                    VENTURE_ERROR_INVALID_ARGUMENT,
		                    "A session needs a provider");
		return 0;
	}

	organization = venture_database_get(venture_context_get_database(self->context), VENTURE_TYPE_ORGANIZATION, spec->organization_id, error);
	if (!organization || venture_entity_is_deleted(organization)) return 0;
	organization_scope = venture_access_policy_enter_organization(venture_database_get_access_policy(venture_context_get_database(self->context)),
		venture_access_policy_get_actor(venture_database_get_access_policy(venture_context_get_database(self->context))), spec->organization_id);
	cloned = FALSE;

	/*
	 * Where it works, settled here rather than on the agent thread:
	 * deciding it reads configuration and a repository record, and
	 * neither is that thread's to touch.
	 */
	if (!venture_string_is_empty(spec->workspace))
	{
		if (!venture_work_session_path_allowed(self, spec->workspace,
		                                       &workspace, error))
			return 0;
	}
	else if (0 != spec->repo_id)
	{
		g_autoptr(VentureEntity) repo = NULL;
		g_autofree gchar *repo_name = NULL;
		g_autofree gchar *slug = NULL;
		g_autofree gchar *unique = NULL;
		g_autofree gchar *directory = NULL;

		repo = venture_database_get(venture_context_get_database(self->context),
		                            VENTURE_TYPE_FORGE_REPO, spec->repo_id,
		                            error);

		if (NULL == repo)
		{
			if (NULL != error && NULL == *error)
				g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND,
				            "No repository #%" G_GINT64_FORMAT,
				            spec->repo_id);
			return 0;
		}

		g_object_get(repo, "name", &repo_name, NULL);
		slug = venture_slugify(!venture_string_is_empty(repo_name)
			? repo_name : "repo");
		/* One checkout to a session: two on one repository would edit
		 * the same files under each other. */
		unique = g_uuid_string_random();
		unique[8] = '\0';
		directory = g_strdup_printf("%s-%s", slug, unique);
		workspace = g_build_filename(
			venture_config_get_state_dir(
				venture_context_get_config(self->context)),
			"forge", "sessions", directory, NULL);
		cloned = TRUE;
	}

	now = venture_time_now();
	session = venture_agent_session_new();
	g_object_set(session,
	             "name", !venture_string_is_empty(spec->name)
	                     ? spec->name : "Session",
	             "state", VENTURE_AGENT_SESSION_STATE_IDLE,
	             "provider", spec->provider,
	             "model", spec->model,
	             "effort", spec->effort,
	             "workspace", workspace,
	             "cloned", cloned,
	             "repo-id", spec->repo_id,
	             "ticket-id", spec->ticket_id,
	             "user-id", spec->user_id,
	             "started-at", now,
	             "last-activity-at", now,
	             NULL);
	venture_entity_set_organization_id(VENTURE_ENTITY(session),
		spec->organization_id);

	actor.kind = VENTURE_ACTOR_KIND_SYSTEM;
	actor.name = "harness";
	actor.prompt = NULL;
	actor.request_id = NULL;
	actor.approved_by = NULL;

	if (!venture_database_save(venture_context_get_database(self->context),
	                           VENTURE_ENTITY(session), &actor, error))
		return 0;

	return venture_entity_get_id(VENTURE_ENTITY(session));
}

/*
 * What a session's next turn has to clone, assembled on the main thread;
 * NULL when nothing, or -- with @error set -- when it cannot be.
 */
static VentureWorkJob *
venture_work_session_checkout(
	VentureWorkService	 *self,
	VentureEntity		 *session,
	GError			**error
){
	g_autoptr(VentureEntity) repo = NULL;
	g_autofree gchar *workspace = NULL;
	g_autofree gchar *name = NULL;
	g_autofree gchar *prefix = NULL;
	VentureWorkJob *job;
	gboolean cloned = FALSE;
	gint64 repo_id = 0;

	g_object_get(session, "workspace", &workspace, "cloned", &cloned,
	             "repo-id", &repo_id, "name", &name, NULL);
	if (!cloned || venture_string_is_empty(workspace) ||
	    venture_work_session_checked_out(workspace))
		return NULL;

	repo = venture_database_get(venture_context_get_database(self->context),
	                            VENTURE_TYPE_FORGE_REPO, repo_id, error);
	if (NULL == repo)
	{
		if (NULL != error && NULL == *error)
			g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND,
			            "No repository #%" G_GINT64_FORMAT, repo_id);
		return NULL;
	}

	job = venture_work_checkout_new(self, repo,
		venture_entity_get_organization_id(session), error);
	if (NULL == job)
		return NULL;

	/* A branch of its own, as a run has: what the session does is never
	 * on the branch everybody else builds from. */
	g_object_get(repo, "branch-prefix", &prefix, NULL);
	job->branch = venture_forge_branch_name("session/{id}-{slug}", prefix,
		VENTURE_ISSUE_TYPE_TASK, venture_entity_get_id(session), 0, name);
	job->workspace = g_strdup(workspace);
	job->gitdir = g_strconcat(workspace, ".gitdir", NULL);
	return job;
}

/* The session is no longer working on anything. */
static void
venture_work_session_release(
	VentureWorkService	*self,
	gint64			 session_id
){
	g_mutex_lock(&self->lock);
	g_hash_table_remove(self->session_live, GINT_TO_POINTER(session_id));
	g_mutex_unlock(&self->lock);
}

gboolean
venture_work_service_session_send(
	VentureWorkService	 *self,
	gint64			  session_id,
	const gchar		 *prompt,
	GError			**error
){
	g_autoptr(GCancellable) cancellable = NULL;
	g_autoptr(VentureEntity) session = NULL;
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GPtrArray) stored = NULL;
	g_autoptr(GDateTime) now = NULL;
	VentureAgentSessionState state;
	SessionTurn *turn;
	VentureActor actor;
	gboolean saved;
	guint i;

	g_return_val_if_fail(VENTURE_IS_WORK_SERVICE(self), FALSE);

	if (venture_string_is_empty(prompt))
	{
		g_set_error_literal(error, VENTURE_ERROR,
		                    VENTURE_ERROR_INVALID_ARGUMENT,
		                    "Say what the agent should do");
		return FALSE;
	}

	session = venture_database_get(venture_context_get_database(self->context),
	                               VENTURE_TYPE_AGENT_SESSION, session_id,
	                               error);

	if (NULL == session)
		return FALSE;

	g_object_get(session, "state", &state, NULL);

	if (VENTURE_AGENT_SESSION_STATE_CLOSED == state)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT,
		                    "That session is closed");
		return FALSE;
	}

	g_mutex_lock(&self->lock);

	if (g_hash_table_contains(self->session_live, GINT_TO_POINTER(session_id)))
	{
		g_mutex_unlock(&self->lock);
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT,
		                    "That session is still working on the last one");
		return FALSE;
	}

	/* Taken before the first write, so that a close from here on finds
	 * something to cancel, and a second prompt is refused. */
	cancellable = g_cancellable_new();
	g_hash_table_insert(self->session_live, GINT_TO_POINTER(session_id),
	                    g_object_ref(cancellable));

	g_mutex_unlock(&self->lock);

	actor.kind = VENTURE_ACTOR_KIND_SYSTEM;
	actor.name = "harness";
	actor.prompt = NULL;
	actor.request_id = NULL;
	actor.approved_by = NULL;

	/* Stored before the agent sees it, so a turn that never comes back
	 * still says what was asked. */
	{
		g_autoptr(VentureAgentTurn) asked = NULL;

		asked = venture_agent_turn_new();
		g_object_set(asked, "session-id", session_id,
		             "role", VENTURE_CHAT_ROLE_USER,
		             "body", prompt, NULL);
		venture_entity_set_organization_id(VENTURE_ENTITY(asked),
			venture_entity_get_organization_id(session));

		if (!venture_database_save(venture_context_get_database(self->context),
		                           VENTURE_ENTITY(asked), &actor, error))
		{
			venture_work_session_release(self, session_id);
			return FALSE;
		}
	}

	turn = g_new0(SessionTurn, 1);
	turn->self = g_object_ref(self);
	{
		g_autoptr(GError) provider_error = NULL;
		VentureDatabase *database = venture_context_get_database(self->context);
		turn->configured_provider = venture_ai_provider_service_create_provider(venture_ai_provider_service_get(database),
			venture_entity_get_organization_id(session), "coding",
			venture_access_policy_get_actor(venture_database_get_access_policy(database)), &provider_error);
		if (!turn->configured_provider) turn->provider_failure = g_strdup(provider_error->message);
	}
	turn->session_id = session_id;
	turn->cancellable = g_object_ref(cancellable);
	turn->history = g_ptr_array_new_with_free_func(session_message_free);
	turn->system_prompt = g_strdup(
		"You are an agent working for an operator who is reading your "
		"output as it arrives. Say what you are about to do in one line, "
		"do it, then say what changed. Make the smallest change that "
		"achieves what was asked.");

	g_object_get(session, "provider", &turn->provider, "model", &turn->model,
	             "effort", &turn->effort, "workspace", &turn->workspace, NULL);

	{
		g_autoptr(GError) checkout_error = NULL;

		turn->checkout = venture_work_session_checkout(self, session,
		                                               &checkout_error);
		if (NULL != checkout_error)
			turn->checkout_failure = g_strdup(checkout_error->message);
	}

	/* The whole conversation, oldest first, as plain data. */
	query = venture_query_new(VENTURE_TYPE_AGENT_TURN);
	venture_query_add_filter_int(query, "session-id", VENTURE_FILTER_OP_EQ,
	                             session_id, NULL);
	venture_query_add_order(query, "id", VENTURE_SORT_ASCENDING, NULL);
	stored = venture_database_find(venture_context_get_database(self->context),
	                               query, NULL);

	for (i = 0; (NULL != stored) && (i < stored->len); i++)
	{
		SessionMessage *message;
		VentureChatRole role;

		message = g_new0(SessionMessage, 1);
		g_object_get(g_ptr_array_index(stored, i), "role", &role,
		             "body", &message->body, NULL);
		message->from_user = (VENTURE_CHAT_ROLE_USER == role);
		g_ptr_array_add(turn->history, message);
	}

	if (turn->configured_provider) g_object_set(session, "provider", ai_provider_get_name(turn->configured_provider),
		"model", ai_provider_get_default_model(turn->configured_provider), NULL);
	now = venture_time_now();
	g_object_set(session, "state", VENTURE_AGENT_SESSION_STATE_WORKING,
	             "last-activity-at", now, NULL);
	saved = venture_database_save(venture_context_get_database(self->context),
	                              VENTURE_ENTITY(session), &actor, error);
	if (!saved)
	{
		/* Closed, most likely, while the turn was being put together. */
		venture_work_session_release(self, session_id);
		session_turn_free(turn);
		return FALSE;
	}

	/* Onto the agent thread. Everything after this happens there. */
	g_main_context_invoke_full(self->agent_context, G_PRIORITY_DEFAULT,
	                           venture_work_session_run, turn,
	                           session_turn_free);

	return TRUE;
}

void
venture_work_service_session_close(
	VentureWorkService	*self,
	gint64			 session_id
){
	GCancellable *cancellable;
	VentureActor actor;
	guint tries;

	g_return_if_fail(VENTURE_IS_WORK_SERVICE(self));

	g_mutex_lock(&self->lock);
	cancellable = g_hash_table_lookup(self->session_live,
	                                  GINT_TO_POINTER(session_id));

	if (NULL != cancellable)
		g_cancellable_cancel(cancellable);

	g_mutex_unlock(&self->lock);

	actor.kind = VENTURE_ACTOR_KIND_SYSTEM;
	actor.name = "harness";
	actor.prompt = NULL;
	actor.request_id = NULL;
	actor.approved_by = NULL;

	/* The turn just cancelled ends with a write of its own, which may land
	 * between this read and this save. Closing is the answer either way. */
	for (tries = 0; tries < 4; tries++)
	{
		g_autoptr(VentureEntity) session = NULL;
		g_autoptr(GError) error = NULL;

		session = venture_database_get(
			venture_context_get_database(self->context),
			VENTURE_TYPE_AGENT_SESSION, session_id, NULL);

		if (NULL == session)
			return;

		g_object_set(session, "state", VENTURE_AGENT_SESSION_STATE_CLOSED,
		             NULL);
		if (venture_database_save(venture_context_get_database(self->context),
		                          VENTURE_ENTITY(session), &actor, &error))
			return;
		if (!g_error_matches(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT) ||
		    tries == 3)
		{
			g_warning("venture_work_service: cannot close session #%"
			          G_GINT64_FORMAT ": %s", session_id, error->message);
			return;
		}
	}
}
