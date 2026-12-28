/*
 * test-cli-comments.c - `venturectl comments` on a ticket, driven as a
 * person drives it: the real binary against a real server
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A ticket takes no generic comment: its conversation is ticket_comment
 * records. These protect that `comments add|list ticket` use that thread,
 * that --internal means a note and nothing else, and that the record is
 * filed in the ticket's organization, as the page's Comment button files
 * it. The server runs in this process with authentication off.
 */

#include <venture.h>
#include <string.h>

#include "venture-test-util.h"
#include "venture-test-ready-database.h"

#ifdef VENTURE_HAVE_SQLITE

typedef struct
{
	gchar			*state_dir;
	VentureConfig		*config;
	VentureDatabase		*database;
	VentureContext		*context;
	VentureWebServer	*server;
	gint64			 ticket_id;
	gint64			 ticket_org;
	gchar			*ticket;
} Fixture;

/* What one venturectl run said. */
typedef struct
{
	gboolean	 done;
	gchar		*out;
	gchar		*err;
	GError		*error;
	gint		 status;
} Run;

static void
run_clear(Run *run)
{
	g_clear_pointer(&run->out, g_free);
	g_clear_pointer(&run->err, g_free);
	g_clear_error(&run->error);
}

static void
fixture_set_up(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureOrganization) organization = NULL;
	g_autoptr(VentureTicket) ticket = NULL;

	(void)user_data;

	fixture->state_dir = g_dir_make_tmp("venture-cli-comments-XXXXXX", &error);
	g_assert_no_error(error);

	fixture->config = venture_config_new();
	g_object_set(fixture->config, "state-dir", fixture->state_dir,
	             "server-bind-address", "127.0.0.1", "server-port", (gint64)0,
	             "security-require-auth", FALSE, NULL);

	fixture->database = venture_database_new("sqlite://:memory:", &error);
	g_assert_no_error(error);
	g_assert_true(venture_test_database_make_ready(fixture->database, &error));
	g_assert_no_error(error);
	fixture->context = venture_context_new(fixture->config, fixture->database);

	/* A ticket outside the default organization, so a comment filed in
	 * the wrong one shows. */
	organization = venture_organization_new();
	g_object_set(organization, "name", "Second business", "slug", "second", NULL);
	g_assert_true(venture_database_save(fixture->database, VENTURE_ENTITY(organization), NULL, &error));
	g_assert_no_error(error);
	fixture->ticket_org = venture_entity_get_id(VENTURE_ENTITY(organization));
	g_assert_cmpint(fixture->ticket_org, !=,
	                venture_context_get_default_organization_id(fixture->context));

	ticket = venture_ticket_new();
	venture_entity_set_organization_id(VENTURE_ENTITY(ticket), fixture->ticket_org);
	g_object_set(ticket, "title", "The export is empty", NULL);
	g_assert_true(venture_database_save(fixture->database, VENTURE_ENTITY(ticket), NULL, &error));
	g_assert_no_error(error);
	fixture->ticket_id = venture_entity_get_id(VENTURE_ENTITY(ticket));
	fixture->ticket = g_strdup_printf("%" G_GINT64_FORMAT, fixture->ticket_id);

	fixture->server = venture_web_server_new(fixture->context, &error);
	g_assert_no_error(error);
	g_assert_true(venture_web_server_start(fixture->server, &error));
	g_assert_no_error(error);
}

static void
fixture_tear_down(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	(void)user_data;

	venture_web_server_stop(fixture->server);
	g_clear_object(&fixture->server);
	g_clear_object(&fixture->context);
	g_clear_object(&fixture->database);
	g_clear_object(&fixture->config);
	g_clear_pointer(&fixture->ticket, g_free);

	if (NULL != fixture->state_dir)
	{
		venture_test_remove_tree(fixture->state_dir);
		g_clear_pointer(&fixture->state_dir, g_free);
	}
}

static void
run_done(
	GObject		*source,
	GAsyncResult	*result,
	gpointer	 data
){
	Run *run = data;

	g_subprocess_communicate_utf8_finish(G_SUBPROCESS(source), result, &run->out, &run->err, &run->error);
	run->done = TRUE;
}

static gboolean
run_timeout(gpointer process)
{
	g_subprocess_force_exit(process);

	return G_SOURCE_CONTINUE;
}

/*
 * Runs venturectl with the NULL-terminated @args, feeding it @input on
 * standard input (NULL: nothing), while this process serves it.
 */
static void
cli_run(
	Fixture			*fixture,
	const gchar *const	*args,
	const gchar		*input,
	Run			*run
){
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	g_autoptr(GSubprocess) process = NULL;
	g_autoptr(GPtrArray) argv = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GError) error = NULL;
	guint timeout;
	guint i;

	memset(run, 0, sizeof(*run));
	launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDIN_PIPE |
		G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE);
	g_subprocess_launcher_unsetenv(launcher, "VENTURE_TOKEN");
	g_ptr_array_add(argv, g_canonicalize_filename(VENTURE_TEST_BIN_DIR "/venturectl", NULL));
	g_ptr_array_add(argv, g_strdup("--server"));
	g_ptr_array_add(argv, g_strdup(venture_web_server_get_base_url(fixture->server)));

	for (i = 0; NULL != args[i]; i++)
		g_ptr_array_add(argv, g_strdup(args[i]));

	g_ptr_array_add(argv, NULL);
	process = g_subprocess_launcher_spawnv(launcher, (const gchar *const *)argv->pdata, &error);
	g_assert_no_error(error);

	timeout = g_timeout_add_seconds(60, run_timeout, process);
	g_subprocess_communicate_utf8_async(process, (NULL != input) ? input : "", NULL, run_done, run);

	while (!run->done)
		g_main_context_iteration(NULL, TRUE);

	g_source_remove(timeout);
	g_assert_no_error(run->error);
	run->status = g_subprocess_get_if_exited(process) ? g_subprocess_get_exit_status(process) : -1;
}

/* Runs, asserts success, and returns stdout. */
static gchar *
cli_ok(
	Fixture			*fixture,
	const gchar *const	*args,
	const gchar		*input
){
	Run run;
	gchar *out;

	cli_run(fixture, args, input, &run);

	if (0 != run.status)
		g_error("venturectl exited %d: %s%s", run.status, run.out, run.err);

	out = g_steal_pointer(&run.out);
	run_clear(&run);

	return out;
}

/* Runs, asserts it exited @status, and that stderr says @fragment. */
static void
cli_refused(
	Fixture			*fixture,
	const gchar *const	*args,
	gint			 status,
	const gchar		*fragment
){
	Run run;

	cli_run(fixture, args, NULL, &run);

	if ((run.status != status) || (NULL == strstr(run.err, fragment)))
		g_error("expected exit %d saying \"%s\", got %d: %s%s",
		        status, fragment, run.status, run.out, run.err);

	run_clear(&run);
}

/* Every ticket comment on the books, oldest first. */
static GPtrArray *
ticket_comments(Fixture *fixture)
{
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_TICKET_COMMENT);
	g_autoptr(GError) error = NULL;
	GPtrArray *rows;

	g_assert_true(venture_query_add_order(query, "id", VENTURE_SORT_ASCENDING, &error));
	venture_query_set_limit(query, 0);
	rows = venture_database_find(fixture->database, query, &error);
	g_assert_no_error(error);

	return rows;
}

static void
assert_comment(
	Fixture		*fixture,
	VentureEntity	*comment,
	const gchar	*expected_body,
	gboolean	 expected_internal
){
	g_autofree gchar *body = NULL;
	g_autoptr(GDateTime) occurred_at = NULL;
	gint64 ticket_id = 0;
	gboolean internal = !expected_internal;

	g_object_get(comment, "ticket-id", &ticket_id, "body", &body,
	             "internal", &internal, "occurred-at", &occurred_at, NULL);
	g_assert_cmpint(ticket_id, ==, fixture->ticket_id);
	g_assert_cmpstr(body, ==, expected_body);
	g_assert_cmpint(internal, ==, expected_internal);
	g_assert_nonnull(occurred_at);
	g_assert_cmpint(venture_entity_get_organization_id(comment), ==, fixture->ticket_org);
}

static void
test_add_ticket(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	const gchar *add[] = { "comments", "add", "ticket", fixture->ticket, "We are looking.", NULL };
	const gchar *piped[] = { "comment", "add", "ticket", fixture->ticket, "-", NULL };
	g_autofree gchar *out = NULL;
	g_autofree gchar *out_piped = NULL;
	g_autoptr(GPtrArray) rows = NULL;

	(void)user_data;

	out = cli_ok(fixture, add, NULL);
	out_piped = cli_ok(fixture, piped, "From standard input.");

	rows = ticket_comments(fixture);
	g_assert_cmpuint(rows->len, ==, 2);
	assert_comment(fixture, g_ptr_array_index(rows, 0), "We are looking.", FALSE);
	assert_comment(fixture, g_ptr_array_index(rows, 1), "From standard input.", FALSE);
}

static void
test_add_internal(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	const gchar *add[] = { "comments", "add", "--internal", "ticket", fixture->ticket, "Not for them.", NULL };
	g_autofree gchar *out = NULL;
	g_autoptr(GPtrArray) rows = NULL;

	(void)user_data;

	out = cli_ok(fixture, add, NULL);
	rows = ticket_comments(fixture);
	g_assert_cmpuint(rows->len, ==, 1);
	assert_comment(fixture, g_ptr_array_index(rows, 0), "Not for them.", TRUE);
}

static void
test_refusals(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	const gchar *other_type[] = { "comments", "add", "invoice", "1", "x", "--internal", NULL };
	const gchar *other_verb[] = { "comments", "list", "ticket", fixture->ticket, "--internal", NULL };
	const gchar *other_command[] = { "list", "ticket", "--internal", NULL };
	const gchar *stage_other[] = { "--stage", "comments", "add", "invoice", "1", "x", NULL };
	const gchar *empty[] = { "comments", "add", "ticket", fixture->ticket, "", NULL };
	const gchar *no_body[] = { "comments", "add", "ticket", fixture->ticket, NULL };
	const gchar *bad_id[] = { "comments", "add", "ticket", "12abc", "x", NULL };
	const gchar *no_ticket[] = { "comments", "add", "ticket", "9999", "x", NULL };
	const gchar *list_missing[] = { "comments", "list", "ticket", "9999", NULL };
	const gchar *get[] = { "comments", "get", "9999", NULL };
	g_autoptr(GPtrArray) rows = NULL;

	(void)user_data;

	cli_refused(fixture, other_type, 2, "--internal");
	cli_refused(fixture, other_verb, 2, "--internal");
	cli_refused(fixture, other_command, 2, "--internal");
	cli_refused(fixture, stage_other, 2, "--stage");
	cli_refused(fixture, empty, 2, "needs a body");
	cli_refused(fixture, no_body, 2, "something to say");
	cli_refused(fixture, bad_id, 2, "ticket id");
	cli_refused(fixture, no_ticket, 3, "9999");
	cli_refused(fixture, list_missing, 3, "9999");
	cli_refused(fixture, get, 3, "venturectl get|update|delete ticket_comment ID");

	rows = ticket_comments(fixture);
	g_assert_cmpuint(rows->len, ==, 0);
}

static void
test_list_ticket(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	const gchar *first[] = { "comments", "add", "ticket", fixture->ticket, "Said to them.", NULL };
	const gchar *second[] = { "comments", "add", "ticket", fixture->ticket, "Said among us.", "--internal", NULL };
	const gchar *json[] = { "-f", "json", "comments", "list", "ticket", fixture->ticket, NULL };
	const gchar *table[] = { "-f", "table", "comments", "list", "ticket", fixture->ticket, NULL };
	g_autofree gchar *added = NULL;
	g_autofree gchar *added_note = NULL;
	g_autofree gchar *listed = NULL;
	g_autofree gchar *shown = NULL;
	g_autoptr(JsonNode) node = NULL;
	g_autoptr(GError) error = NULL;
	JsonArray *records;

	(void)user_data;

	added = cli_ok(fixture, first, NULL);
	added_note = cli_ok(fixture, second, NULL);

	listed = cli_ok(fixture, json, NULL);
	node = venture_json_parse(listed, &error);
	g_assert_no_error(error);
	records = json_object_get_array_member(json_node_get_object(node), "records");
	g_assert_cmpuint(json_array_get_length(records), ==, 2);
	g_assert_cmpstr(json_object_get_string_member(json_array_get_object_element(records, 0), "body"),
	                ==, "Said to them.");
	g_assert_false(json_object_get_boolean_member(json_array_get_object_element(records, 0), "internal"));
	g_assert_true(json_object_get_boolean_member(json_array_get_object_element(records, 1), "internal"));

	shown = cli_ok(fixture, table, NULL);
	g_assert_nonnull(strstr(shown, "internal=false"));
	g_assert_nonnull(strstr(shown, "internal=true"));
	g_assert_nonnull(strstr(shown, "ticket_comment #"));
	g_assert_nonnull(strstr(shown, "Said among us."));
}

/* A thread longer than one page of the list route comes back whole. */
static void
test_list_pages(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	const gchar *json[] = { "-f", "json", "comments", "list", "ticket", fixture->ticket, NULL };
	g_autofree gchar *listed = NULL;
	g_autoptr(JsonNode) node = NULL;
	g_autoptr(GError) error = NULL;
	guint i;

	(void)user_data;

	for (i = 0; i < 205; i++)
	{
		g_autoptr(VentureTicketComment) comment = venture_ticket_comment_new();

		venture_entity_set_organization_id(VENTURE_ENTITY(comment), fixture->ticket_org);
		g_object_set(comment, "ticket-id", fixture->ticket_id, "body", "line",
		             "internal", TRUE, NULL);
		g_assert_true(venture_database_save(fixture->database, VENTURE_ENTITY(comment), NULL, &error));
		g_assert_no_error(error);
	}

	listed = cli_ok(fixture, json, NULL);
	node = venture_json_parse(listed, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(json_array_get_length(
		json_object_get_array_member(json_node_get_object(node), "records")), ==, 205);
}

static void
test_stage(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	const gchar *add[] = { "--stage", "comments", "add", "ticket", fixture->ticket, "Wait for me.", NULL };
	g_autofree gchar *out = NULL;
	g_autoptr(GPtrArray) rows = NULL;
	g_autoptr(GPtrArray) pending = NULL;

	(void)user_data;

	out = cli_ok(fixture, add, NULL);
	g_assert_nonnull(strstr(out, "waiting for approval"));
	rows = ticket_comments(fixture);
	g_assert_cmpuint(rows->len, ==, 0);
	pending = venture_confirmation_store_list_pending(venture_context_get_confirmations(fixture->context));
	g_assert_cmpuint(pending->len, ==, 1);
}

#define ADD(name, fn) \
	g_test_add("/cli-comments/" name, Fixture, NULL, fixture_set_up, fn, fixture_tear_down)

gint
main(
	gint	 argc,
	gchar	**argv
){
	g_test_init(&argc, &argv, NULL);

	ADD("add-ticket", test_add_ticket);
	ADD("add-internal", test_add_internal);
	ADD("refusals", test_refusals);
	ADD("list-ticket", test_list_ticket);
	ADD("list-pages", test_list_pages);
	ADD("stage", test_stage);

	return g_test_run();
}

#else /* !VENTURE_HAVE_SQLITE */

gint
main(
	gint	 argc,
	gchar	**argv
){
	g_test_init(&argc, &argv, NULL);
	return g_test_run();
}

#endif /* VENTURE_HAVE_SQLITE */
