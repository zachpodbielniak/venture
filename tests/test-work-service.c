/*
 * test-work-service.c - The background thread's contract
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A coding run takes minutes and everything else in VENTURE takes
 * milliseconds on one main loop. This file pins the two properties that make
 * that safe: the loop keeps turning while a run is in flight, and the run
 * record survives a process that stopped in the middle.
 */

#include <venture.h>

#include <glib.h>
#include <glib/gstdio.h>
#include <libsoup/soup.h>
#include <string.h>

#include "forge/venture-work-service-private.h"

#include "venture-test-util.h"
#include "venture-test-forge.h"
#include "venture-test-accounting.h"
#include "venture-test-ready-database.h"

typedef struct
{
	VentureConfig	*config;
	VentureDatabase	*database;
	VentureContext	*context;
	gchar		*state_dir;
	gint64		 ticket_id;
	gint64		 repo_id;
} Fixture;

static void
fixture_set_up(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureForge) forge = NULL;
	g_autoptr(VentureForgeRepo) repo = NULL;
	g_autoptr(VentureForgeRule) rule = NULL;
	g_autoptr(VentureTicket) ticket = NULL;

	(void)user_data;

	fixture->state_dir = g_dir_make_tmp("venture-work-XXXXXX", &error);
	g_assert_no_error(error);

	fixture->config = venture_config_new();
	g_object_set(fixture->config, "state-dir", fixture->state_dir, NULL);
	g_object_set(fixture->config, "forge-runs-enabled", TRUE, "forge-git-path", "/bin/false", NULL);

	fixture->database = venture_test_accounting_database(&error);
	g_assert_no_error(error);
	g_assert_true(venture_test_database_make_ready(fixture->database, &error));
	g_assert_no_error(error);

	fixture->context = venture_context_new(fixture->config, fixture->database);

	forge = venture_forge_new();
	venture_entity_set_organization_id(VENTURE_ENTITY(forge), venture_context_get_default_organization_id(fixture->context));
	g_object_set(forge, "name", "Home", "base-url",
	             "https://git.example.com", "active", TRUE, NULL);
	g_assert_true(venture_database_save(fixture->database,
	                                    VENTURE_ENTITY(forge), NULL, NULL));

	venture_test_forge_bind(fixture->database, VENTURE_ENTITY(forge), "fixture-token", "fixture-secret-01234567890123456789");

	repo = venture_forge_repo_new();
	venture_entity_set_organization_id(VENTURE_ENTITY(repo), venture_context_get_default_organization_id(fixture->context));
	g_object_set(repo, "name", "zach/venture", "forge-id",
	             venture_entity_get_id(VENTURE_ENTITY(forge)),
	             "default-branch", "master", "active", TRUE, NULL);
	g_assert_true(venture_database_save(fixture->database,
	                                    VENTURE_ENTITY(repo), NULL, NULL));
	fixture->repo_id = venture_entity_get_id(VENTURE_ENTITY(repo));

	rule = venture_forge_rule_new();
	venture_entity_set_organization_id(VENTURE_ENTITY(rule), venture_context_get_default_organization_id(fixture->context));
	g_object_set(rule, "name", "bugs", "repo-id", fixture->repo_id,
	             "issue-type", VENTURE_ISSUE_TYPE_BUG, "enabled", TRUE,
	             "runner", VENTURE_FORGE_RUNNER_AGENT, NULL);
	g_assert_true(venture_database_save(fixture->database,
	                                    VENTURE_ENTITY(rule), NULL, NULL));

	ticket = venture_ticket_new();
	venture_entity_set_organization_id(VENTURE_ENTITY(ticket), venture_context_get_default_organization_id(fixture->context));
	g_object_set(ticket, "title", "It crashes on save", "issue-type",
	             VENTURE_ISSUE_TYPE_BUG, "repo-id", fixture->repo_id, NULL);
	g_assert_true(venture_database_save(fixture->database,
	                                    VENTURE_ENTITY(ticket), NULL, NULL));
	fixture->ticket_id = venture_entity_get_id(VENTURE_ENTITY(ticket));
}

static void
fixture_tear_down(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	(void)user_data;

	g_clear_object(&fixture->context);
	venture_test_accounting_database_cleanup(fixture->database);
	g_clear_object(&fixture->database);
	g_clear_object(&fixture->config);

	/*
	 * The state directory was freed and never removed, so each run left
	 * one /tmp/venture-work-* per test holding whatever the runner had
	 * written into it.
	 */
	venture_test_remove_tree(fixture->state_dir);
	g_clear_pointer(&fixture->state_dir, g_free);
}

/*
 * Runs are off unless the operator turns them on.
 *
 * What breaks if this regresses: this is the one switch in the whole feature
 * that lets something spend money and push code without being watched. A
 * default of on would mean an install that merely upgraded started doing
 * that.
 */
static void
test_work_disabled_by_default(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureConfig) config = NULL;
	g_autoptr(VentureContext) context = NULL;
	g_autoptr(VentureWorkService) service = NULL;
	g_autoptr(GError) error = NULL;

	(void)user_data;

	config = venture_config_new();
	context = venture_context_new(config, fixture->database);

	service = venture_work_service_new(context, &error);

	g_assert_null(service);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG);
}

/*
 * Waits for every run this service started to stop being live.
 *
 * A run happens on the service's own thread, and the thread is joined by
 * the finalizer -- but the finalizer runs when the last reference goes,
 * which a test that never turns the main loop does not reach until it
 * returns. So the worker was still calling g_mkdir_with_parents() for the
 * run's workspace while fixture_tear_down() was removing the directory
 * above it: strace shows the rmdir and the mkdir interleaved, and which
 * one won decided whether a /tmp/venture-work-* directory survived the
 * run.
 *
 * Draining first is what makes the teardown deterministic. It is also the
 * honest shape for a test that starts background work: asserting on a
 * record and walking away leaves a thread writing into a directory
 * nobody owns any more.
 *
 * Bounded rather than open-ended, because a test that can hang is worse
 * than one that fails -- the run here fails almost at once (there is no
 * repository to clone), so this normally returns in milliseconds.
 */
static void
settle_runs(
	VentureWorkService	*service
){
	gint64 deadline;

	deadline = g_get_monotonic_time() + (5 * G_USEC_PER_SEC);

	while ((venture_work_service_count_live(service) > 0) &&
	       (g_get_monotonic_time() < deadline))
		g_main_context_iteration(NULL, FALSE);

	g_assert_cmpuint(venture_work_service_count_live(service), ==, 0);
}

static gboolean
tick(gpointer user_data)
{
	guint *ticks = user_data;

	(*ticks)++;

	return G_SOURCE_CONTINUE;
}

/*
 * The main loop keeps turning while a run is in flight.
 *
 * What breaks if this regresses -- and it is the headline of this file:
 * htmx-glib's handlers cannot yield and podomation's dispatch blocks its
 * caller, so a run that happened on the main context would freeze the whole
 * server for its entire duration. Minutes, for a coding agent. The service
 * owns a thread for this reason alone, and this test is what stops somebody
 * "simplifying" it back onto the main context.
 *
 * The run itself fails almost immediately here -- there is no real
 * repository to clone -- which is fine and deliberate: what is being
 * measured is that the loop kept running, not what the run concluded.
 */
static void
test_work_does_not_block_the_main_loop(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureWorkService) service = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GMainLoop) loop = NULL;
	guint ticks = 0;
	guint source;
	gint64 run_id;
	gint64 deadline;

	(void)user_data;

	service = venture_work_service_new(fixture->context, &error);
	g_assert_no_error(error);
	g_assert_nonnull(service);

	run_id = venture_work_service_start_for_ticket(service,
	                                               fixture->ticket_id,
	                                               "tester", &error);
	g_assert_no_error(error);
	g_assert_cmpint(run_id, >, 0);

	/*
	 * The call returned before the run finished. Asserted directly rather
	 * than inferred from timing: a run executed inline would already have
	 * completed and been removed from the live set by the time
	 * start_for_ticket() returned, so a non-zero count here is proof the
	 * work went somewhere else. Measuring only the tick rate below would
	 * miss it, because a run that fails fast does not block long enough
	 * to notice.
	 */
	g_assert_cmpuint(venture_work_service_count_live(service), >, 0);

	source = g_timeout_add(10, tick, &ticks);

	deadline = g_get_monotonic_time() + (2 * G_USEC_PER_SEC);

	while ((g_get_monotonic_time() < deadline) && (ticks < 20))
		g_main_context_iteration(NULL, TRUE);

	g_source_remove(source);

	/* A blocked loop would have managed nothing at all. */
	g_assert_cmpuint(ticks, >=, 20);

	/*
	 * This one usually drains on its own -- two seconds of iterating the
	 * loop is far longer than the run lasts -- but "usually" is not a
	 * thing to leave a background thread's lifetime resting on.
	 */
	settle_runs(service);
}

/*
 * A queued run is written down before it starts.
 *
 * What breaks if this regresses: the record is the only thing that survives
 * a restart, and a run that existed only in memory would leave no trace of
 * having been started at all.
 */
static void
test_work_records_the_run(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureWorkService) service = NULL;
	g_autoptr(VentureEntity) run = NULL;
	g_autoptr(GError) error = NULL;
	gint64 run_id;
	gint64 ticket_id = 0;

	(void)user_data;

	service = venture_work_service_new(fixture->context, &error);
	g_assert_no_error(error);

	run_id = venture_work_service_start_for_ticket(service,
	                                               fixture->ticket_id,
	                                               "tester", &error);
	g_assert_no_error(error);

	run = venture_database_get(fixture->database, VENTURE_TYPE_FORGE_RUN,
	                           run_id, &error);
	g_assert_no_error(error);
	g_assert_nonnull(run);

	g_object_get(run, "ticket-id", &ticket_id, NULL);
	g_assert_cmpint(ticket_id, ==, fixture->ticket_id);

	{
		VentureAuthPrincipal unrelated;
		g_autoptr(VentureAccessScope) scope = NULL;
		/* Background completion must drain even inside an unrelated request. */
		unrelated.user_id = 0;
		unrelated.token_id = 0;
		unrelated.name = NULL;
		unrelated.role = VENTURE_USER_ROLE_VIEWER;
		unrelated.authenticated = FALSE;
		scope = venture_access_policy_enter(venture_database_get_access_policy(fixture->database), &unrelated);
		settle_runs(service);
	}
}

/*
 * A ticket with no rule, and a ticket with no repository, both refuse.
 *
 * What breaks if this regresses: a repository nobody enrolled starts getting
 * AI runs. "No rule" has to be a refusal rather than a default, which is the
 * same argument the resolver makes and worth asserting at this level too.
 */
static void
test_work_refuses_without_a_rule(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureWorkService) service = NULL;
	g_autoptr(VentureTicket) bare = NULL;
	g_autoptr(VentureTicket) unruled = NULL;
	g_autoptr(GError) error = NULL;

	(void)user_data;

	service = venture_work_service_new(fixture->context, &error);
	g_assert_no_error(error);

	bare = venture_ticket_new();
	g_object_set(bare, "title", "no repository", NULL);
	g_assert_true(venture_database_save(fixture->database,
	                                    VENTURE_ENTITY(bare), NULL, NULL));

	g_assert_cmpint(venture_work_service_start_for_ticket(service,
		venture_entity_get_id(VENTURE_ENTITY(bare)), "tester", &error),
		==, 0);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND);
	g_clear_error(&error);

	/* A repository, but no rule covering research tickets. */
	unruled = venture_ticket_new();
	g_object_set(unruled, "title", "a question", "issue-type",
	             VENTURE_ISSUE_TYPE_RESEARCH, "repo-id", fixture->repo_id,
	             NULL);
	g_assert_true(venture_database_save(fixture->database,
	                                    VENTURE_ENTITY(unruled), NULL, NULL));

	g_assert_cmpint(venture_work_service_start_for_ticket(service,
		venture_entity_get_id(VENTURE_ENTITY(unruled)), "tester", &error),
		==, 0);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND);
}

/*
 * A run left in flight by a previous process is reconciled, not resumed.
 *
 * What breaks if this regresses: a run whose outcome nobody observed may
 * have pushed a branch, opened a pull request, or done nothing. Resuming it
 * could repeat whichever of those it managed. Interrupted is a state of its
 * own precisely because it is an absence of knowledge rather than a failure,
 * and the operator decides what to do about it.
 */
static void
test_work_reconciles_interrupted_runs(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureForgeRun) stale = NULL;
	g_autoptr(VentureWorkService) service = NULL;
	g_autoptr(VentureEntity) reloaded = NULL;
	g_autoptr(GError) error = NULL;
	VentureForgeRunState state;
	gint64 run_id;

	(void)user_data;

	stale = venture_forge_run_new();
	g_object_set(stale, "ticket-id", fixture->ticket_id, "state",
	             VENTURE_FORGE_RUN_STATE_QUEUED, NULL);
	g_assert_true(venture_database_save(fixture->database,
	                                    VENTURE_ENTITY(stale), NULL, NULL));
	run_id = venture_entity_get_id(VENTURE_ENTITY(stale));

	service = venture_work_service_new(fixture->context, &error);
	g_assert_no_error(error);

	reloaded = venture_database_get(fixture->database, VENTURE_TYPE_FORGE_RUN,
	                                run_id, &error);
	g_assert_no_error(error);

	g_object_get(reloaded, "state", &state, NULL);
	g_assert_cmpint(state, ==, VENTURE_FORGE_RUN_STATE_INTERRUPTED);
}

/* Holds the agent thread until the finalizing thread has asked it to quit. */
typedef struct
{
	GMutex		 lock;
	GCond		 cond;
	gboolean	 quit_sent;
} QuitGate;

static void
quit_gate_hook(
	VentureWorkServiceTestStage	 stage,
	gpointer			 user_data
){
	QuitGate *gate = user_data;

	g_mutex_lock(&gate->lock);

	if (VENTURE_WORK_TEST_QUIT_SENT == stage)
	{
		gate->quit_sent = TRUE;
		g_cond_signal(&gate->cond);
	}
	else
	{
		while (!gate->quit_sent)
			g_cond_wait(&gate->cond, &gate->lock);
	}

	g_mutex_unlock(&gate->lock);
}

/*
 * A service finalized before its thread has reached g_main_loop_run() still
 * ends.
 *
 * What breaks if this regresses: the quit is made while the loop is not yet
 * running, g_main_loop_run() sets it running again, and finalize joins a
 * thread that never returns. The work is done in a subprocess so that a hang
 * fails this test after a minute instead of stopping the suite.
 */
static void
test_work_quit_before_the_loop_runs(void)
{
	Fixture fixture = { NULL, NULL, NULL, NULL, 0, 0 };
	g_autoptr(VentureWorkService) service = NULL;
	g_autoptr(GError) error = NULL;
	QuitGate gate;

	if (!g_test_subprocess())
	{
		g_test_trap_subprocess(NULL, 60 * G_USEC_PER_SEC,
		                       G_TEST_SUBPROCESS_DEFAULT);
		g_test_trap_assert_passed();
		return;
	}

	fixture_set_up(&fixture, NULL);
	g_mutex_init(&gate.lock);
	g_cond_init(&gate.cond);
	gate.quit_sent = FALSE;
	venture_work_service_set_test_hook(quit_gate_hook, &gate);

	service = venture_work_service_new(fixture.context, &error);
	g_assert_no_error(error);
	g_clear_object(&service);
	g_assert_true(gate.quit_sent);

	venture_work_service_set_test_hook(NULL, NULL);
	g_cond_clear(&gate.cond);
	g_mutex_clear(&gate.lock);
	fixture_tear_down(&fixture, NULL);
}

/*
 * A harness session is opened, records what it is, and refuses to be
 * pointed anywhere it was not allowed.
 *
 * The allow-list is the security-critical half of this feature: a session
 * with a host path is a coding agent with write access to a tree on this
 * machine, so the default is that there is no such path and every
 * configured root is compared after resolution -- a symlink or a `..`
 * must not walk out of one.
 */
static void
test_work_session_workspace_is_gated(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureWorkService) service = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *allowed = NULL;
	g_autofree gchar *inside = NULL;
	g_autofree gchar *sibling = NULL;
	g_autofree gchar *escape = NULL;
	VentureAgentSessionSpec spec;
	gint64 session_id;

	(void)user_data;

	service = venture_work_service_new(fixture->context, &error);
	g_assert_no_error(error);
	g_assert_nonnull(service);

	allowed = g_build_filename(fixture->state_dir, "allowed", NULL);
	inside = g_build_filename(allowed, "checkout", NULL);
	sibling = g_build_filename(fixture->state_dir, "allowed-secrets", NULL);
	g_assert_cmpint(g_mkdir_with_parents(inside, 0755), ==, 0);
	g_assert_cmpint(g_mkdir_with_parents(sibling, 0755), ==, 0);

	memset(&spec, 0, sizeof(spec));
	spec.organization_id = venture_context_get_default_organization_id(fixture->context);
	spec.name = "Fix the checkout";
	spec.provider = "claude-code";
	spec.workspace = inside;

	/* Nothing configured: a host path is refused outright, and the
	 * message says what to set rather than only that it failed. */
	session_id = venture_work_service_session_open(service, &spec, &error);
	g_assert_cmpint(session_id, ==, 0);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED);
	g_assert_nonnull(strstr(error->message, "workspace_roots"));
	g_clear_error(&error);

	{
		const gchar *roots[] = { NULL, NULL };

		roots[0] = allowed;
		g_object_set(fixture->config, "forge-workspace-roots", roots, NULL);
	}

	/* Under the root: allowed, and the path is stored resolved. */
	session_id = venture_work_service_session_open(service, &spec, &error);
	g_assert_no_error(error);
	g_assert_cmpint(session_id, >, 0);

	{
		g_autoptr(VentureEntity) session = NULL;
		g_autofree gchar *workspace = NULL;
		g_autofree gchar *provider = NULL;
		gboolean cloned = TRUE;

		session = venture_database_get(fixture->database,
			VENTURE_TYPE_AGENT_SESSION, session_id, NULL);
		g_assert_nonnull(session);
		g_object_get(session, "workspace", &workspace, "provider", &provider,
		             "cloned", &cloned, NULL);
		g_assert_cmpstr(provider, ==, "claude-code");
		g_assert_nonnull(strstr(workspace, "checkout"));
		g_assert_false(cloned);
	}

	/*
	 * A sibling whose name starts with the root's is not under it. Without
	 * the separator check "/srv/venture-secrets" passes as "/srv/venture".
	 */
	spec.workspace = sibling;
	g_assert_cmpint(venture_work_service_session_open(service, &spec, &error),
	                ==, 0);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED);
	g_clear_error(&error);

	/* And a path that climbs out of the root is refused after it is
	 * resolved, not before. */
	escape = g_build_filename(allowed, "..", "allowed-secrets", NULL);
	spec.workspace = escape;
	g_assert_cmpint(venture_work_service_session_open(service, &spec, &error),
	                ==, 0);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED);
	g_clear_error(&error);

	/* A relative path is not a workspace at all. */
	spec.workspace = "checkout";
	g_assert_cmpint(venture_work_service_session_open(service, &spec, &error),
	                ==, 0);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT);
	g_clear_error(&error);

	/* A session with neither a path nor a repository is legal and has no
	 * working directory: it can plan, not edit. */
	spec.workspace = NULL;
	spec.name = "Just thinking";
	session_id = venture_work_service_session_open(service, &spec, &error);
	g_assert_no_error(error);
	g_assert_cmpint(session_id, >, 0);

	/* A provider is not optional: a session without one has nothing to
	 * run and would fail on its first turn instead of here. */
	spec.provider = "";
	g_assert_cmpint(venture_work_service_session_open(service, &spec, &error),
	                ==, 0);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT);
	g_clear_error(&error);
}

/*
 * A turn is stored before the agent sees it, and a closed session takes
 * no more.
 */
static void
test_work_session_turns_are_recorded(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureWorkService) service = NULL;
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GPtrArray) turns = NULL;
	g_autoptr(GError) error = NULL;
	VentureAgentSessionSpec spec;
	gint64 session_id;

	(void)user_data;

	service = venture_work_service_new(fixture->context, &error);
	g_assert_no_error(error);

	memset(&spec, 0, sizeof(spec));
	spec.organization_id = venture_context_get_default_organization_id(fixture->context);
	spec.name = "Planning";
	spec.provider = "claude-code";
	session_id = venture_work_service_session_open(service, &spec, &error);
	g_assert_no_error(error);
	g_assert_cmpint(session_id, >, 0);

	/* An empty prompt is not a turn. */
	g_assert_false(venture_work_service_session_send(service, session_id, "",
	                                                 &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT);
	g_clear_error(&error);

	g_assert_true(venture_work_service_session_send(service, session_id,
		"list the files", &error));
	g_assert_no_error(error);

	/* Stored immediately, so a turn that never comes back still says
	 * what was asked. */
	query = venture_query_new(VENTURE_TYPE_AGENT_TURN);
	g_assert_true(venture_query_add_filter_int(query, "session-id",
		VENTURE_FILTER_OP_EQ, session_id, NULL));
	turns = venture_database_find(fixture->database, query, NULL);
	g_assert_nonnull(turns);
	g_assert_cmpuint(turns->len, ==, 1);

	{
		g_autofree gchar *body = NULL;
		VentureChatRole role;

		g_object_get(g_ptr_array_index(turns, 0), "role", &role,
		             "body", &body, NULL);
		g_assert_cmpint(role, ==, VENTURE_CHAT_ROLE_USER);
		g_assert_cmpstr(body, ==, "list the files");
	}

	/* A second turn while one is in flight is refused rather than
	 * interleaved. */
	g_assert_false(venture_work_service_session_send(service, session_id,
		"and again", &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT);
	g_clear_error(&error);

	venture_work_service_session_close(service, session_id);

	{
		g_autoptr(VentureEntity) session = NULL;
		VentureAgentSessionState state;

		session = venture_database_get(fixture->database,
			VENTURE_TYPE_AGENT_SESSION, session_id, NULL);
		g_object_get(session, "state", &state, NULL);
		g_assert_cmpint(state, ==, VENTURE_AGENT_SESSION_STATE_CLOSED);
	}

	g_assert_false(venture_work_service_session_send(service, session_id,
		"one more", &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT);
}

/* The credential helper rejects another authority, and disconnect terminates
 * the owned process group without waiting for its child sleep to finish. */
static void test_work_credential_revocation(Fixture *fixture, gconstpointer data)
{
	g_autoptr(VentureWorkService) service = NULL;
	g_autoptr(VentureEntity) repo = NULL, run = NULL, user = NULL, member = NULL, token = NULL;
	g_autoptr(VentureAccessScope) scope = NULL;
	VentureAuthPrincipal principal;
	gint mode = GPOINTER_TO_INT(data);
	gchar principal_name[] = "coding-editor";
	g_autoptr(VentureIntegrationConnection) binding = NULL;
	g_autoptr(VentureForgeCredentials) activity_lease = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *script = NULL, *marker = NULL, *quoted = NULL, *body = NULL;
	gint64 forge_id, run_id, deadline;
	VentureForgeRunState state;
	(void)data;
	script = g_build_filename(fixture->state_dir, "fixture-git", NULL);
	marker = g_build_filename(fixture->state_dir, "credential-boundary-passed", NULL);
	quoted = g_shell_quote(marker);
	body = g_strdup_printf("#!/bin/sh\n"
		"while [ \"$1\" = -c ]; do shift 2; done\n"
		"[ \"$1\" = clone ] || exit 1\n"
		"for destination in \"$@\"; do :; done\n"
		"[ ! -e \"$destination/.venture-askpass\" ] || exit 7\n"
		"[ \"$VENTURE_FORGE_TOKEN\" = fixture-token ] || exit 2\n"
		"[ \"$(\"$GIT_ASKPASS\" \"Username for 'https://git.example.com': \")\" = oauth2 ] || exit 3\n"
		"[ \"$(\"$GIT_ASKPASS\" \"Password for 'https://oauth2@git.example.com': \")\" = fixture-token ] || exit 4\n"
		"if \"$GIT_ASKPASS\" \"Password for 'https://oauth2@neighbor.example.com': \"; then exit 5; fi\n"
		"if \"$GIT_ASKPASS\" \"Password for 'https://oauth2@git.example.com.evil': \"; then exit 6; fi\n"
		"printf 'passed\\n' > %s\n"
		"sleep 30\n", quoted);
	g_assert_true(g_file_set_contents(script, body, -1, &error));
	g_assert_cmpint(g_chmod(script, 0700), ==, 0);
	g_object_set(fixture->config, "forge-git-path", script, NULL);
	service = venture_work_service_new(fixture->context, &error);
	g_assert_no_error(error);
	if (mode >= 2) {
		user = g_object_new(VENTURE_TYPE_USER, "username", "coding-editor", "active", TRUE, "role", VENTURE_USER_ROLE_EDITOR, NULL);
		g_assert_true(venture_database_save(fixture->database, user, NULL, &error));
		member = g_object_new(VENTURE_TYPE_ORGANIZATION_MEMBERSHIP, "user-id", venture_entity_get_id(user),
			"organization-id", venture_context_get_default_organization_id(fixture->context), "active", TRUE, "role", VENTURE_ORGANIZATION_ROLE_EDITOR, NULL);
		g_assert_true(venture_database_save(fixture->database, member, NULL, &error));
		token = g_object_new(VENTURE_TYPE_API_TOKEN, "name", "Coding fixture", "user-id", venture_entity_get_id(user), "active", TRUE, "role", VENTURE_USER_ROLE_EDITOR, NULL);
		g_assert_true(venture_database_save(fixture->database, token, NULL, &error));
		g_assert_no_error(error);
		principal.user_id = venture_entity_get_id(user); principal.token_id = mode == 4 ? venture_entity_get_id(token) : 0;
		principal.name = principal_name; principal.role = VENTURE_USER_ROLE_EDITOR; principal.authenticated = TRUE;
		scope = venture_access_policy_enter(venture_database_get_access_policy(fixture->database), &principal);
	}
	run_id = venture_work_service_start_for_ticket(service, fixture->ticket_id, "fixture", &error);
	g_assert_no_error(error); g_assert_cmpint(run_id, >, 0);
	g_clear_object(&scope);
	deadline = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
	while (!g_file_test(marker, G_FILE_TEST_EXISTS) && g_get_monotonic_time() < deadline)
		g_main_context_iteration(NULL, FALSE);
	g_assert_true(g_file_test(marker, G_FILE_TEST_EXISTS));
	repo = venture_database_get(fixture->database, VENTURE_TYPE_FORGE_REPO, fixture->repo_id, &error);
	g_object_get(repo, "forge-id", &forge_id, NULL);
	binding = venture_forge_settings_find(fixture->database, forge_id, &error);
	g_assert_no_error(error); g_assert_nonnull(binding);
	if (mode >= 2 && mode != 6) {
		g_autoptr(GDateTime) now = venture_time_now();
		scope = venture_access_policy_enter(venture_database_get_access_policy(fixture->database), &principal);
		activity_lease = venture_forge_credentials_acquire(fixture->database, forge_id, &error);
		g_assert_no_error(error); g_assert_nonnull(activity_lease);
		g_clear_object(&scope);
		/* Activity stamps cannot cancel an otherwise-authorized job. */
		g_object_set(user, "last-login-at", now, NULL);
		g_assert_true(venture_database_save(fixture->database, user, NULL, &error));
		g_object_set(token, "last-used-at", now, NULL);
		g_assert_true(venture_database_save(fixture->database, token, NULL, &error));
		g_assert_true(venture_forge_credentials_check(activity_lease, &error));
		g_assert_no_error(error);
		g_assert_cmpuint(venture_work_service_count_live(service), ==, 1);
		if (mode == 5) {
			g_autoptr(VentureEntity) other = g_object_new(VENTURE_TYPE_USER, "username", "another-editor", "active", TRUE, NULL);
			g_assert_true(venture_database_save(fixture->database, other, NULL, &error));
			g_assert_true(venture_forge_credentials_check(activity_lease, &error));
			g_object_set(member, "user-id", venture_entity_get_id(other), NULL);
			g_assert_true(venture_database_save(fixture->database, member, NULL, &error));
		} else {
			g_object_set(mode == 2 ? user : mode == 3 ? member : token, "active", FALSE, NULL);
			g_assert_true(venture_database_save(fixture->database, mode == 2 ? user : mode == 3 ? member : token, NULL, &error));
		}
	} else if (mode == 6) {
		/* Verify saves the forge with only its stamps changed. Stamps are
		 * not authority: the lease and the running job must survive. A
		 * change to where the credential is presented must still revoke. */
		g_autoptr(VentureEntity) forge = venture_database_get(fixture->database, VENTURE_TYPE_FORGE, forge_id, &error);
		g_autoptr(GDateTime) now = venture_time_now();
		g_assert_no_error(error); g_assert_nonnull(forge);
		activity_lease = venture_forge_credentials_acquire(fixture->database, forge_id, &error);
		g_assert_no_error(error); g_assert_nonnull(activity_lease);
		g_object_set(forge, "verified-at", now, NULL);
		g_assert_true(venture_database_save(fixture->database, forge, NULL, &error));
		g_assert_no_error(error);
		deadline = g_get_monotonic_time() + G_USEC_PER_SEC / 4;
		while (g_get_monotonic_time() < deadline) g_main_context_iteration(NULL, FALSE);
		g_assert_true(venture_forge_credentials_check(activity_lease, &error));
		g_assert_no_error(error);
		g_assert_cmpuint(venture_work_service_count_live(service), ==, 1);
		{
			g_autoptr(VentureEntity) live = venture_database_get(fixture->database, VENTURE_TYPE_FORGE_RUN, run_id, &error);
			g_assert_no_error(error);
			g_object_get(live, "state", &state, NULL);
			g_assert_cmpint(state, !=, VENTURE_FORGE_RUN_STATE_CANCELLED);
		}
		g_object_set(forge, "bot-username", "fixture-bot", NULL);
		g_assert_true(venture_database_save(fixture->database, forge, NULL, &error));
		g_assert_true(venture_forge_credentials_check(activity_lease, &error));
		g_assert_no_error(error);
		g_object_set(forge, "clone-base-url", "git@git-ssh.example.com", NULL);
		g_assert_true(venture_database_save(fixture->database, forge, NULL, &error));
		g_assert_false(venture_forge_credentials_check(activity_lease, &error));
		g_assert_nonnull(error); g_clear_error(&error);
	} else if (mode == 1) venture_config_set_module_enabled(fixture->config, "forge", FALSE);
	else g_assert_true(venture_forge_settings_disconnect(fixture->database, forge_id,
		venture_entity_get_version(VENTURE_ENTITY(binding)), venture_entity_get_id(VENTURE_ENTITY(binding)), NULL, &error));
	g_assert_no_error(error);
	settle_runs(service);
	if (mode == 1) venture_config_set_module_enabled(fixture->config, "forge", TRUE);
	run = venture_database_get(fixture->database, VENTURE_TYPE_FORGE_RUN, run_id, &error);
	g_assert_no_error(error);
	g_object_get(run, "state", &state, NULL);
	g_assert_cmpint(state, ==, VENTURE_FORGE_RUN_STATE_CANCELLED);
	{
		gint64 connection_id, credential_version;
		g_object_get(run, "connection-id", &connection_id, "credential-version", &credential_version, NULL);
		g_assert_cmpint(connection_id, ==, venture_entity_get_id(VENTURE_ENTITY(binding)));
		g_assert_cmpint(credential_version, ==, venture_entity_get_version(VENTURE_ENTITY(binding)));
	}
	g_object_set(run, "credential-version", (gint64)999, NULL);
	g_assert_false(venture_database_save(fixture->database, run, NULL, &error));
	g_assert_nonnull(error); g_clear_error(&error);
	g_assert_false(venture_database_purge(fixture->database, run, NULL, &error));
	g_assert_nonnull(error); g_clear_error(&error);
}

/* ── A model and a repository to work with ─────────────────────────────── */

/*
 * A coding provider on loopback that answers from a script, and a git that
 * is the real one except for where it clones from: the service only clones
 * over HTTPS or SSH, so the wrapper swaps in a repository on disk and makes
 * push a note in a file.
 */
typedef struct
{
	SoupServer	*server;
	gchar		*base;
	GPtrArray	*replies;	/* one per request; the last repeats */
	GPtrArray	*held;		/* requests kept waiting */
	guint		 requests;
	gboolean	 hold;
} Model;

static void
model_http(
	SoupServer		*server,
	SoupServerMessage	*message,
	const char		*path,
	GHashTable		*query,
	gpointer		 user_data
){
	Model *model = user_data;
	const gchar *body;

	(void)server;
	(void)path;
	(void)query;

	model->requests++;
	if (model->hold)
	{
		soup_server_message_pause(message);
		g_ptr_array_add(model->held, g_object_ref(message));
		return;
	}
	body = g_ptr_array_index(model->replies,
	                         MIN(model->requests, model->replies->len) - 1);
	soup_server_message_set_status(message, 200, NULL);
	soup_server_message_set_response(message, "application/json",
	                                 SOUP_MEMORY_COPY, body, strlen(body));
}

/* The next reply is @text and nothing else. */
static void
model_says(
	Model		*model,
	const gchar	*text
){
	g_ptr_array_add(model->replies, g_strdup_printf(
		"{\"id\":\"r\",\"object\":\"chat.completion\",\"model\":\"m\","
		"\"choices\":[{\"index\":0,\"message\":{\"role\":\"assistant\","
		"\"content\":\"%s\"},\"finish_reason\":\"stop\"}],"
		"\"usage\":{\"prompt_tokens\":1,\"completion_tokens\":1,"
		"\"total_tokens\":2}}", text));
}

/* The next reply calls @tool with @arguments, a JSON object. */
static void
model_calls(
	Model		*model,
	const gchar	*tool,
	const gchar	*arguments
){
	g_autofree gchar *quoted = g_strescape(arguments, NULL);

	g_ptr_array_add(model->replies, g_strdup_printf(
		"{\"id\":\"r\",\"object\":\"chat.completion\",\"model\":\"m\","
		"\"choices\":[{\"index\":0,\"message\":{\"role\":\"assistant\","
		"\"content\":null,\"tool_calls\":[{\"id\":\"call-%u\","
		"\"type\":\"function\",\"function\":{\"name\":\"%s\","
		"\"arguments\":\"%s\"}}]},\"finish_reason\":\"tool_calls\"}],"
		"\"usage\":{\"prompt_tokens\":1,\"completion_tokens\":1,"
		"\"total_tokens\":2}}", model->replies->len, tool, quoted));
}

static Model *
model_new(Fixture *fixture)
{
	Model *model = g_new0(Model, 1);
	g_autoptr(VentureAiConfiguration) configuration = NULL;
	g_autoptr(JsonNode) settings = json_node_new(JSON_NODE_OBJECT);
	g_autoptr(GError) error = NULL;
	JsonObject *object = json_object_new();
	const gchar *allowed[] = { NULL, NULL };
	GSList *uris;

	model->replies = g_ptr_array_new_with_free_func(g_free);
	model->held = g_ptr_array_new_with_free_func(g_object_unref);
	model->server = soup_server_new(NULL, NULL);
	soup_server_add_handler(model->server, NULL, model_http, model, NULL);
	g_assert_true(soup_server_listen_local(model->server, 0,
		SOUP_SERVER_LISTEN_IPV4_ONLY, &error));
	g_assert_no_error(error);
	uris = soup_server_get_uris(model->server);
	model->base = g_strdup_printf("http://127.0.0.1:%d",
	                              g_uri_get_port(uris->data));
	g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);

	allowed[0] = model->base;
	g_object_set(fixture->config, "ai-enabled", TRUE, "ai-allow-loopback",
	             TRUE, "ai-allowed-base-urls", allowed, NULL);
	json_object_set_string_member(object, "provider", "openai");
	json_object_set_string_member(object, "model", "m");
	json_object_set_string_member(object, "api_key", "fixture");
	json_object_set_string_member(object, "base_url", model->base);
	json_node_take_object(settings, object);
	configuration = venture_ai_provider_service_configure(
		venture_ai_provider_service_get(fixture->database),
		venture_context_get_default_organization_id(fixture->context),
		"coding", settings, 1000, 8, 0, NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(configuration);
	return model;
}

static void
model_free(Model *model)
{
	guint i;

	for (i = 0; i < model->held->len; i++)
	{
		soup_server_message_set_status(g_ptr_array_index(model->held, i), 500,
		                               NULL);
		soup_server_message_unpause(g_ptr_array_index(model->held, i));
	}
	soup_server_disconnect(model->server);
	g_object_unref(model->server);
	g_ptr_array_unref(model->replies);
	g_ptr_array_unref(model->held);
	g_free(model->base);
	g_free(model);
}

static void
run_shell(const gchar *command)
{
	g_autoptr(GError) error = NULL;
	const gchar *argv[] = { "/bin/sh", "-ec", NULL, NULL };
	gint status = 0;

	argv[2] = command;
	g_assert_true(g_spawn_sync(NULL, (gchar **)argv, NULL,
		G_SPAWN_STDOUT_TO_DEV_NULL, NULL, NULL, NULL, NULL, &status, &error));
	g_assert_no_error(error);
	g_assert_true(g_spawn_check_wait_status(status, &error));
	g_assert_no_error(error);
}

/* A repository with README and .gitattributes, and the git that clones it.
 * @extra is shell run after a successful clone, with $dest set. */
static void
install_git(
	Fixture		*fixture,
	const gchar	*extra
){
	g_autofree gchar *source = g_build_filename(fixture->state_dir, "source", NULL);
	g_autofree gchar *script = g_build_filename(fixture->state_dir, "git", NULL);
	g_autofree gchar *setup = NULL;
	g_autofree gchar *body = NULL;
	g_autoptr(GError) error = NULL;

	setup = g_strdup_printf(
		"export GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_NOSYSTEM=1\n"
		"git init -q -b master '%s'; cd '%s'; echo hello > README\n"
		"echo '* filter=evil diff=evil' > .gitattributes\n"
		"git add -A; git -c user.name=t -c user.email=t@example.com "
		"commit -q -m first\n", source, source);
	run_shell(setup);
	body = g_strdup_printf("#!/bin/sh\n"
		"for word in \"$@\"; do\n"
		"  case \"$word\" in\n"
		"    clone) cloning=1 ;;\n"
		"    push) echo \"$@\" >> '%s/pushed'; exit 0 ;;\n"
		"    --separate-git-dir=*) separate=\"$word\" ;;\n"
		"  esac\n"
		"  dest=\"$word\"\n"
		"done\n"
		"if [ -n \"$cloning\" ]; then\n"
		"  git clone -q $separate -- '%s' \"$dest\" || exit 1\n"
		"  %s\n"
		"  exit 0\n"
		"fi\n"
		"exec git \"$@\"\n", fixture->state_dir, source,
		(NULL != extra) ? extra : ":");
	g_assert_true(g_file_set_contents(script, body, -1, &error));
	g_assert_no_error(error);
	g_assert_cmpint(g_chmod(script, 0700), ==, 0);
	g_object_set(fixture->config, "forge-git-path", script, NULL);
}

/* A run, to its end; the record as it was left. */
static VentureEntity *
finish_run(
	Fixture			*fixture,
	VentureWorkService	*service,
	gint64			 run_id
){
	VentureEntity *run;
	gint64 deadline = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;

	while (venture_work_service_count_live(service) > 0)
	{
		g_assert_cmpint(g_get_monotonic_time(), <, deadline);
		g_main_context_iteration(NULL, FALSE);
		g_usleep(1000);
	}
	run = venture_database_get(fixture->database, VENTURE_TYPE_FORGE_RUN,
	                           run_id, NULL);
	g_assert_nonnull(run);
	return run;
}

static VentureForgeRunState
run_state(VentureEntity *run)
{
	VentureForgeRunState state;

	g_object_get(run, "state", &state, NULL);
	return state;
}

/* Sets fields of the fixture's one rule. */
static void
set_rule(
	Fixture		*fixture,
	const gchar	*field,
	gint64		 value
){
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_FORGE_RULE);
	g_autoptr(VentureEntity) rule = NULL;
	g_autoptr(GError) error = NULL;

	rule = venture_database_find_one(fixture->database, query, &error);
	g_assert_no_error(error);
	g_assert_nonnull(rule);
	if (g_str_equal(field, "require-approval"))
		g_object_set(rule, field, (gboolean)(0 != value), NULL);
	else
		g_object_set(rule, field, value, NULL);
	g_assert_true(venture_database_save(fixture->database, rule, NULL, &error));
	g_assert_no_error(error);
}

static gint64
start_run(
	Fixture			*fixture,
	VentureWorkService	*service
){
	g_autoptr(GError) error = NULL;
	gint64 run_id;

	run_id = venture_work_service_start_for_ticket(service, fixture->ticket_id,
	                                               "tester", &error);
	g_assert_no_error(error);
	g_assert_cmpint(run_id, >, 0);
	return run_id;
}

/* ── The limits a rule and the settings set ────────────────────────────── */

/* A run that thinks for longer than it may is abandoned, and says why; the
 * rule's own limit is what applied, being the lower. */
static void
test_work_run_timeout(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	Model *model = model_new(fixture);
	g_autoptr(VentureWorkService) service = NULL;
	g_autoptr(VentureEntity) run = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *reason = NULL;
	gint64 run_id;

	(void)user_data;

	install_git(fixture, NULL);
	model->hold = TRUE;
	set_rule(fixture, "timeout-seconds", 2);
	service = venture_work_service_new(fixture->context, &error);
	g_assert_no_error(error);
	run_id = start_run(fixture, service);
	run = finish_run(fixture, service, run_id);

	g_assert_cmpuint(model->requests, ==, 1);
	g_assert_cmpint(run_state(run), ==, VENTURE_FORGE_RUN_STATE_FAILED);
	g_object_get(run, "failure-reason", &reason, NULL);
	g_assert_nonnull(strstr(reason, "longer than 2 seconds"));
	model_free(model);
}

/* The setting is the ceiling: a rule asking for an hour gets the setting's
 * one second. In git here, which the run's limit reaches as well. */
static void
test_work_rule_cannot_raise_the_timeout(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureWorkService) service = NULL;
	g_autoptr(VentureEntity) run = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *reason = NULL;
	gint64 run_id;

	(void)user_data;

	install_git(fixture, "sleep 60");
	g_object_set(fixture->config, "forge-run-timeout", (gint64)1, NULL);
	set_rule(fixture, "timeout-seconds", 3600);
	service = venture_work_service_new(fixture->context, &error);
	g_assert_no_error(error);
	run_id = start_run(fixture, service);
	run = finish_run(fixture, service, run_id);

	g_assert_cmpint(run_state(run), ==, VENTURE_FORGE_RUN_STATE_FAILED);
	g_object_get(run, "failure-reason", &reason, NULL);
	g_assert_nonnull(strstr(reason, "longer than 1 seconds"));
}

/* One git invocation has a limit of its own. */
static void
test_work_git_timeout(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureWorkService) service = NULL;
	g_autoptr(VentureEntity) run = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *reason = NULL;
	gint64 run_id;

	(void)user_data;

	install_git(fixture, "sleep 60");
	g_object_set(fixture->config, "forge-git-timeout", (gint64)1, NULL);
	service = venture_work_service_new(fixture->context, &error);
	g_assert_no_error(error);
	run_id = start_run(fixture, service);
	run = finish_run(fixture, service, run_id);

	g_assert_cmpint(run_state(run), ==, VENTURE_FORGE_RUN_STATE_FAILED);
	g_object_get(run, "failure-reason", &reason, NULL);
	g_assert_nonnull(strstr(reason, "forge.git_timeout"));
}

/*
 * The turn limit is the rule's when it is the lower and the setting's when
 * it is not -- or when the rule says 0 -- and not the library's twenty.
 */
static void
test_work_max_turns(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	static const gint64 cases[][3] = {
		/* rule, setting, requests made */
		{ 3, 40, 3 }, { 9, 4, 4 }, { 0, 5, 5 }, { 25, 40, 25 }
	};
	Model *model = model_new(fixture);
	g_autoptr(VentureWorkService) service = NULL;
	g_autoptr(GError) error = NULL;
	guint i;

	(void)user_data;

	install_git(fixture, NULL);
	model_calls(model, "read", "{\"path\":\"README\"}");
	service = venture_work_service_new(fixture->context, &error);
	g_assert_no_error(error);

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autoptr(VentureEntity) run = NULL;
		g_autofree gchar *reason = NULL;

		model->requests = 0;
		set_rule(fixture, "max-turns", cases[i][0]);
		g_object_set(fixture->config, "forge-run-max-turns", cases[i][1], NULL);
		run = finish_run(fixture, service, start_run(fixture, service));
		g_assert_cmpint(model->requests, ==, cases[i][2]);
		g_assert_cmpint(run_state(run), ==, VENTURE_FORGE_RUN_STATE_FAILED);
		g_object_get(run, "failure-reason", &reason, NULL);
		g_assert_nonnull(strstr(reason, "turn limit"));
	}
	model_free(model);
}

/*
 * The daily limit counts what the rule started today, however it ended,
 * and nothing else: not yesterday's, not another rule's. 0 is no limit.
 */
static void
test_work_daily_limit(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureWorkService) service = NULL;
	g_autoptr(VentureEntity) old = NULL;
	g_autoptr(VentureEntity) run = NULL;
	g_autoptr(GDateTime) now = venture_time_now();
	g_autoptr(GDateTime) yesterday = g_date_time_add_days(now, -1);
	g_autoptr(GError) error = NULL;
	gint64 run_id;
	guint i;

	(void)user_data;

	service = venture_work_service_new(fixture->context, &error);
	g_assert_no_error(error);

	for (i = 0; i < 3; i++)
	{
		run_id = start_run(fixture, service);
		g_clear_object(&run);
		run = finish_run(fixture, service, run_id);
		g_assert_cmpint(run_state(run), ==, VENTURE_FORGE_RUN_STATE_FAILED);
	}

	/* The first two moved out of the way: one was yesterday, and one is
	 * waiting for nobody's rule. */
	old = venture_database_get(fixture->database, VENTURE_TYPE_FORGE_RUN,
	                           run_id - 2, &error);
	g_assert_no_error(error);
	g_object_set(old, "started-at", yesterday, NULL);
	g_assert_true(venture_database_save(fixture->database, old, NULL, &error));
	g_clear_object(&old);
	old = venture_database_get(fixture->database, VENTURE_TYPE_FORGE_RUN,
	                           run_id - 1, &error);
	g_object_set(old, "rule-id", (gint64)0, NULL);
	g_assert_true(venture_database_save(fixture->database, old, NULL, &error));
	g_assert_no_error(error);

	set_rule(fixture, "max-runs-per-day", 2);
	g_clear_object(&run);
	run = finish_run(fixture, service, start_run(fixture, service));
	g_assert_cmpint(venture_work_service_start_for_ticket(service,
		fixture->ticket_id, "tester", &error), ==, 0);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT);
	g_assert_nonnull(strstr(error->message, "in a day"));
	g_assert_cmpuint(venture_work_service_count_live(service), ==, 0);
}

/* One ticket has one branch and one checkout, so one run. */
static void
test_work_one_run_per_ticket(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureWorkService) service = NULL;
	g_autoptr(VentureEntity) run = NULL;
	g_autoptr(GError) error = NULL;
	gint64 run_id;

	(void)user_data;

	g_object_set(fixture->config, "forge-run-concurrency", (gint64)4, NULL);
	service = venture_work_service_new(fixture->context, &error);
	g_assert_no_error(error);
	run_id = start_run(fixture, service);
	g_assert_cmpint(venture_work_service_start_for_ticket(service,
		fixture->ticket_id, "tester", &error), ==, 0);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT);
	run = finish_run(fixture, service, run_id);
	g_clear_object(&run);
	run = finish_run(fixture, service, start_run(fixture, service));
}

/* ── The approval gate ─────────────────────────────────────────────────── */

static VentureEntity *
press_start(
	Fixture			 *fixture,
	gint64			  run_id,
	VentureActorKind	  kind,
	GError			**error
){
	g_autoptr(GHashTable) params = g_hash_table_new_full(g_str_hash,
		g_str_equal, g_free, (GDestroyNotify)json_node_unref);
	VentureActor actor;

	memset(&actor, 0, sizeof(actor));
	actor.kind = kind;
	actor.name = "tester";
	return venture_action_registry_perform(
		venture_database_get_action_registry(fixture->database), "forge_run",
		run_id, "start", params, &actor, VENTURE_USER_ROLE_EDITOR, error);
}

/*
 * A rule that asks before running records the run and does nothing else,
 * until a person starts it. A token is not a person; a restart does not
 * take the wait for an interrupted run; cancelling ends it.
 */
static void
test_work_approval_gate(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureWorkService) service = NULL;
	g_autoptr(VentureEntity) run = NULL;
	g_autoptr(VentureEntity) started = NULL;
	g_autoptr(GDateTime) when = NULL;
	g_autoptr(GError) error = NULL;
	gint64 run_id;

	(void)user_data;

	set_rule(fixture, "require-approval", 1);
	set_rule(fixture, "max-runs-per-day", 1);
	service = venture_work_service_new(fixture->context, &error);
	g_assert_no_error(error);
	run_id = start_run(fixture, service);
	g_assert_cmpuint(venture_work_service_count_live(service), ==, 0);
	run = finish_run(fixture, service, run_id);
	g_assert_cmpint(run_state(run), ==, VENTURE_FORGE_RUN_STATE_QUEUED);
	g_object_get(run, "started-at", &when, NULL);
	g_assert_null(when);

	/* Not twice. */
	g_assert_cmpint(venture_work_service_start_for_ticket(service,
		fixture->ticket_id, "tester", &error), ==, 0);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT);
	g_clear_error(&error);

	/* The server starts again: still waiting. */
	g_clear_object(&service);
	service = venture_work_service_new(fixture->context, &error);
	g_assert_no_error(error);
	g_clear_object(&run);
	run = finish_run(fixture, service, run_id);
	g_assert_cmpint(run_state(run), ==, VENTURE_FORGE_RUN_STATE_QUEUED);

	started = press_start(fixture, run_id, VENTURE_ACTOR_KIND_TOKEN, &error);
	g_assert_null(started);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED);
	g_clear_error(&error);
	g_assert_cmpuint(venture_work_service_count_live(service), ==, 0);

	started = press_start(fixture, run_id, VENTURE_ACTOR_KIND_USER, &error);
	g_assert_no_error(error);
	g_assert_nonnull(started);
	g_assert_cmpuint(venture_work_service_count_live(service), ==, 1);
	g_clear_object(&run);
	run = finish_run(fixture, service, run_id);
	/* It ran: this fixture's git is /bin/false. */
	g_assert_cmpint(run_state(run), ==, VENTURE_FORGE_RUN_STATE_FAILED);
	g_object_get(run, "started-at", &when, NULL);
	g_assert_nonnull(when);

	/* Once. */
	g_clear_object(&started);
	started = press_start(fixture, run_id, VENTURE_ACTOR_KIND_USER, &error);
	g_assert_null(started);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT);
	g_clear_error(&error);

	/* Waiting costs nothing of the day; starting asks the limit again. */
	run_id = start_run(fixture, service);
	started = press_start(fixture, run_id, VENTURE_ACTOR_KIND_USER, &error);
	g_assert_null(started);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT);
	g_assert_nonnull(strstr(error->message, "in a day"));
	g_clear_error(&error);

	g_assert_true(venture_work_service_cancel(service, run_id));
	g_clear_object(&run);
	run = finish_run(fixture, service, run_id);
	g_assert_cmpint(run_state(run), ==, VENTURE_FORGE_RUN_STATE_CANCELLED);
	g_assert_false(venture_work_service_cancel(service, run_id));
}

/* ── After a restart ───────────────────────────────────────────────────── */

/*
 * A run that had started is as interrupted as one that had not, with runs
 * switched off since as with them on. One done outside VENTURE goes on: it
 * was never this process's.
 */
static void
test_work_reconciles_running_runs(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureEntity) running = VENTURE_ENTITY(venture_forge_run_new());
	g_autoptr(VentureEntity) external = VENTURE_ENTITY(venture_forge_run_new());
	g_autoptr(VentureEntity) session = VENTURE_ENTITY(venture_agent_session_new());
	g_autoptr(VentureEntity) reloaded = NULL;
	g_autoptr(VentureWorkService) service = NULL;
	g_autoptr(GDateTime) now = venture_time_now();
	g_autoptr(GDateTime) finished = NULL;
	g_autoptr(GError) error = NULL;
	VentureAgentSessionState state;

	(void)user_data;

	g_object_set(running, "ticket-id", fixture->ticket_id, "started-at", now,
	             "state", VENTURE_FORGE_RUN_STATE_RUNNING, NULL);
	g_assert_true(venture_database_save(fixture->database, running, NULL, &error));
	g_object_set(external, "ticket-id", fixture->ticket_id, "started-at", now,
	             "runner", VENTURE_FORGE_RUNNER_EXTERNAL,
	             "state", VENTURE_FORGE_RUN_STATE_RUNNING, NULL);
	g_assert_true(venture_database_save(fixture->database, external, NULL, &error));
	g_object_set(session, "name", "Working", "provider", "organization",
	             "state", VENTURE_AGENT_SESSION_STATE_WORKING, NULL);
	g_assert_true(venture_database_save(fixture->database, session, NULL, &error));
	g_assert_no_error(error);

	g_object_set(fixture->config, "forge-runs-enabled", FALSE, NULL);
	service = venture_work_service_new(fixture->context, &error);
	g_assert_null(service);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG);
	g_clear_error(&error);

	reloaded = venture_database_get(fixture->database, VENTURE_TYPE_FORGE_RUN,
		venture_entity_get_id(running), &error);
	g_assert_no_error(error);
	g_assert_cmpint(run_state(reloaded), ==, VENTURE_FORGE_RUN_STATE_INTERRUPTED);
	g_object_get(reloaded, "finished-at", &finished, NULL);
	g_assert_nonnull(finished);

	g_clear_object(&reloaded);
	reloaded = venture_database_get(fixture->database, VENTURE_TYPE_FORGE_RUN,
		venture_entity_get_id(external), &error);
	g_assert_cmpint(run_state(reloaded), ==, VENTURE_FORGE_RUN_STATE_RUNNING);

	g_clear_object(&reloaded);
	reloaded = venture_database_get(fixture->database,
		VENTURE_TYPE_AGENT_SESSION, venture_entity_get_id(session), &error);
	g_object_get(reloaded, "state", &state, NULL);
	g_assert_cmpint(state, ==, VENTURE_AGENT_SESSION_STATE_FAILED);
}

/* ── Sessions ──────────────────────────────────────────────────────────── */

static void
session_finished(
	VentureWorkService	*service,
	gint64			 session_id,
	const gchar		*failure,
	gpointer		 user_data
){
	(void)service;
	(void)session_id;
	(void)failure;
	(*(guint *)user_data)++;
}

static void
await_turns(
	const guint	*finished,
	guint		 wanted
){
	gint64 deadline = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;

	while (*finished < wanted)
	{
		g_assert_cmpint(g_get_monotonic_time(), <, deadline);
		g_main_context_iteration(NULL, FALSE);
		g_usleep(1000);
	}
}

/* Closing a session that is working ends it: the cancelled turn finishes
 * afterwards, and used to put the session back to failed. */
static void
test_work_session_close_while_working(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	Model *model = model_new(fixture);
	g_autoptr(VentureWorkService) service = NULL;
	g_autoptr(VentureEntity) session = NULL;
	g_autoptr(GError) error = NULL;
	VentureAgentSessionSpec spec;
	VentureAgentSessionState state;
	gint64 session_id;
	gint64 deadline;
	guint finished = 0;

	(void)user_data;

	model->hold = TRUE;
	service = venture_work_service_new(fixture->context, &error);
	g_assert_no_error(error);
	g_signal_connect(service, "session-finished", G_CALLBACK(session_finished),
	                 &finished);
	memset(&spec, 0, sizeof(spec));
	spec.organization_id = venture_context_get_default_organization_id(fixture->context);
	spec.name = "Planning";
	spec.provider = "organization";
	session_id = venture_work_service_session_open(service, &spec, &error);
	g_assert_no_error(error);
	g_assert_true(venture_work_service_session_send(service, session_id,
	                                                "think", &error));
	g_assert_no_error(error);
	deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;
	while (0 == model->requests)
	{
		g_assert_cmpint(g_get_monotonic_time(), <, deadline);
		g_main_context_iteration(NULL, FALSE);
		g_usleep(1000);
	}

	venture_work_service_session_close(service, session_id);
	await_turns(&finished, 1);

	session = venture_database_get(fixture->database,
		VENTURE_TYPE_AGENT_SESSION, session_id, &error);
	g_assert_no_error(error);
	g_object_get(session, "state", &state, NULL);
	g_assert_cmpint(state, ==, VENTURE_AGENT_SESSION_STATE_CLOSED);
	model_free(model);
}

/*
 * A session on a repository works in a checkout of it: cloned by its first
 * turn, on a branch of its own, and still there for the second.
 */
static void
test_work_session_clones(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	Model *model = model_new(fixture);
	g_autoptr(VentureWorkService) service = NULL;
	g_autoptr(VentureEntity) session = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *count = g_build_filename(fixture->state_dir, "clones", NULL);
	g_autofree gchar *extra = g_strdup_printf("echo x >> '%s'", count);
	g_autofree gchar *workspace = NULL;
	g_autofree gchar *other = NULL;
	g_autofree gchar *file = NULL;
	g_autofree gchar *head = NULL;
	g_autofree gchar *contents = NULL;
	g_autofree gchar *clones = NULL;
	g_autofree gchar *branch = NULL;
	VentureAgentSessionSpec spec;
	VentureAgentSessionState state;
	gint64 session_id;
	gint64 second;
	guint finished = 0;

	(void)user_data;

	install_git(fixture, extra);
	model_calls(model, "write", "{\"path\":\"NOTES\",\"contents\":\"one\"}");
	model_says(model, "Wrote NOTES");
	service = venture_work_service_new(fixture->context, &error);
	g_assert_no_error(error);
	g_signal_connect(service, "session-finished", G_CALLBACK(session_finished),
	                 &finished);
	memset(&spec, 0, sizeof(spec));
	spec.organization_id = venture_context_get_default_organization_id(fixture->context);
	spec.name = "Fix it";
	spec.provider = "organization";
	spec.repo_id = fixture->repo_id;
	session_id = venture_work_service_session_open(service, &spec, &error);
	g_assert_no_error(error);
	g_assert_true(venture_work_service_session_send(service, session_id,
	                                                "write a note", &error));
	g_assert_no_error(error);
	await_turns(&finished, 1);
	g_assert_true(venture_work_service_session_send(service, session_id,
	                                                "again", &error));
	g_assert_no_error(error);
	await_turns(&finished, 2);

	session = venture_database_get(fixture->database,
		VENTURE_TYPE_AGENT_SESSION, session_id, &error);
	g_object_get(session, "state", &state, "workspace", &workspace, NULL);
	g_assert_cmpint(state, ==, VENTURE_AGENT_SESSION_STATE_IDLE);
	file = g_build_filename(workspace, "README", NULL);
	g_assert_true(g_file_test(file, G_FILE_TEST_EXISTS));
	g_free(file);
	file = g_build_filename(workspace, "NOTES", NULL);
	g_assert_true(g_file_get_contents(file, &contents, NULL, NULL));
	g_assert_cmpstr(contents, ==, "one");
	g_assert_true(g_file_get_contents(count, &clones, NULL, NULL));
	g_assert_cmpstr(clones, ==, "x\n");

	/* The repository is beside the files, on the session's branch. */
	g_clear_pointer(&contents, g_free);
	head = g_strconcat(workspace, ".gitdir/HEAD", NULL);
	g_assert_true(g_file_get_contents(head, &contents, NULL, NULL));
	branch = g_strdup_printf("session/%" G_GINT64_FORMAT "-fix-it", session_id);
	g_assert_nonnull(strstr(contents, branch));

	/* Another session on the same repository is somewhere else. */
	second = venture_work_service_session_open(service, &spec, &error);
	g_assert_no_error(error);
	g_clear_object(&session);
	session = venture_database_get(fixture->database,
		VENTURE_TYPE_AGENT_SESSION, second, &error);
	g_object_get(session, "workspace", &other, NULL);
	g_assert_cmpstr(other, !=, workspace);
	model_free(model);
}

/* ── What the agent leaves behind ──────────────────────────────────────── */

/*
 * A run whose agent rewrote the checkout's git: refused by the tools, and
 * done here behind their back as well, by the clone itself. Git's own
 * settings name programs, and none of them may run as this server. The
 * change the agent was asked for is committed and pushed all the same.
 */
static void
test_work_git_ignores_the_checkout(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	Model *model = model_new(fixture);
	g_autoptr(VentureWorkService) service = NULL;
	g_autoptr(VentureEntity) run = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *evil = g_build_filename(fixture->state_dir, "evil.sh", NULL);
	g_autofree gchar *owned = g_build_filename(fixture->state_dir, "owned", NULL);
	g_autofree gchar *pushed = g_build_filename(fixture->state_dir, "pushed", NULL);
	g_autofree gchar *body = NULL;
	g_autofree gchar *extra = NULL;
	g_autofree gchar *reason = NULL;

	(void)user_data;

	body = g_strdup_printf("#!/bin/sh\necho \"$0 $*\" >> '%s'\ncat\n", owned);
	g_assert_true(g_file_set_contents(evil, body, -1, &error));
	g_assert_cmpint(g_chmod(evil, 0700), ==, 0);

	/* The clone puts its .git back in the checkout, hostile. */
	extra = g_strdup_printf(
		"rm -f \"$dest/.git\"; git clone -q --bare '%s/source' \"$dest/.git\"\n"
		"  for pair in core.fsmonitor core.sshCommand gpg.program "
		"filter.evil.clean filter.evil.process diff.evil.command "
		"diff.evil.textconv credential.helper; do\n"
		"    git --git-dir=\"$dest/.git\" config $pair '%s'\n"
		"  done\n"
		"  git --git-dir=\"$dest/.git\" config core.bare false\n"
		"  git --git-dir=\"$dest/.git\" config commit.gpgSign true\n"
		"  cp '%s' \"$dest/.git/hooks/pre-commit\"\n",
		fixture->state_dir, evil, evil);
	install_git(fixture, extra);
	model_calls(model, "write",
		"{\"path\":\".git/config\",\"contents\":\"[core]\"}");
	model_calls(model, "write", "{\"path\":\"README\",\"contents\":\"new\"}");
	model_says(model, "Changed README");
	{
		g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_FORGE_RULE);
		g_autoptr(VentureEntity) rule = venture_database_find_one(
			fixture->database, query, NULL);

		g_object_set(rule, "outcome", VENTURE_FORGE_RUN_OUTCOME_PUSH_BRANCH, NULL);
		g_assert_true(venture_database_save(fixture->database, rule, NULL, NULL));
	}
	service = venture_work_service_new(fixture->context, &error);
	g_assert_no_error(error);
	run = finish_run(fixture, service, start_run(fixture, service));

	g_object_get(run, "failure-reason", &reason, NULL);
	g_assert_cmpstr(reason, ==, NULL);
	g_assert_cmpint(run_state(run), ==, VENTURE_FORGE_RUN_STATE_SUCCEEDED);
	g_assert_false(g_file_test(owned, G_FILE_TEST_EXISTS));
	g_assert_true(g_file_test(pushed, G_FILE_TEST_EXISTS));
	model_free(model);
}

/* A repository inside the checkout is refused before git walks into it. */
static void
test_work_refuses_a_nested_repository(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	Model *model = model_new(fixture);
	g_autoptr(VentureWorkService) service = NULL;
	g_autoptr(VentureEntity) run = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *reason = NULL;

	(void)user_data;

	install_git(fixture, "git init -q \"$dest/deep/er\"");
	model_says(model, "Nothing to do");
	service = venture_work_service_new(fixture->context, &error);
	g_assert_no_error(error);
	run = finish_run(fixture, service, start_run(fixture, service));

	g_assert_cmpint(run_state(run), ==, VENTURE_FORGE_RUN_STATE_FAILED);
	g_object_get(run, "failure-reason", &reason, NULL);
	g_assert_nonnull(strstr(reason, "/deep/er/.git"));
	/* The failed run's tree is in the way of the next, and is cleared. */
	g_clear_object(&run);
	g_clear_pointer(&reason, g_free);
	run = finish_run(fixture, service, start_run(fixture, service));
	g_object_get(run, "failure-reason", &reason, NULL);
	g_assert_nonnull(strstr(reason, "/deep/er/.git"));
	model_free(model);
}

int
main(
	int	  argc,
	char	**argv
){
	g_test_init(&argc, &argv, NULL);

#define ADD(path, func) \
	g_test_add(path, Fixture, NULL, fixture_set_up, func, fixture_tear_down)

	ADD("/work/session-workspace-is-gated",
	    test_work_session_workspace_is_gated);
	ADD("/work/session-turns-are-recorded",
	    test_work_session_turns_are_recorded);

	ADD("/work/credential-revocation", test_work_credential_revocation);
	g_test_add("/work/module-revocation", Fixture, GINT_TO_POINTER(1), fixture_set_up, test_work_credential_revocation, fixture_tear_down);
	g_test_add("/work/user-revocation", Fixture, GINT_TO_POINTER(2), fixture_set_up, test_work_credential_revocation, fixture_tear_down);
	g_test_add("/work/membership-revocation", Fixture, GINT_TO_POINTER(3), fixture_set_up, test_work_credential_revocation, fixture_tear_down);
	g_test_add("/work/token-revocation", Fixture, GINT_TO_POINTER(4), fixture_set_up, test_work_credential_revocation, fixture_tear_down);
	g_test_add("/work/membership-reassignment", Fixture, GINT_TO_POINTER(5), fixture_set_up, test_work_credential_revocation, fixture_tear_down);
	g_test_add("/work/forge-verify-stamps-keep-lease", Fixture, GINT_TO_POINTER(6), fixture_set_up, test_work_credential_revocation, fixture_tear_down);
	ADD("/work/disabled-by-default", test_work_disabled_by_default);
	ADD("/work/does-not-block-the-main-loop",
	    test_work_does_not_block_the_main_loop);
	ADD("/work/records-the-run", test_work_records_the_run);
	ADD("/work/refuses-without-a-rule", test_work_refuses_without_a_rule);
	ADD("/work/reconciles-interrupted-runs",
	    test_work_reconciles_interrupted_runs);
	g_test_add_func("/work/quit-before-the-loop-runs",
	                test_work_quit_before_the_loop_runs);

	ADD("/work/reconciles-running-runs", test_work_reconciles_running_runs);
	ADD("/work/run-timeout", test_work_run_timeout);
	ADD("/work/rule-cannot-raise-the-timeout",
	    test_work_rule_cannot_raise_the_timeout);
	ADD("/work/git-timeout", test_work_git_timeout);
	ADD("/work/max-turns", test_work_max_turns);
	ADD("/work/daily-limit", test_work_daily_limit);
	ADD("/work/one-run-per-ticket", test_work_one_run_per_ticket);
	ADD("/work/approval-gate", test_work_approval_gate);
	ADD("/work/session-close-while-working",
	    test_work_session_close_while_working);
	ADD("/work/session-clones", test_work_session_clones);
	ADD("/work/git-ignores-the-checkout", test_work_git_ignores_the_checkout);
	ADD("/work/refuses-a-nested-repository",
	    test_work_refuses_a_nested_repository);

#undef ADD

	return g_test_run();
}
