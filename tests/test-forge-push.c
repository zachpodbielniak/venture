/*
 * test-forge-push.c - A pushed commit that names a ticket closes it
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * VENTURE #649. Before it, the forge webhook acknowledged and dropped every
 * push, so a team that tracks its work in VENTURE tickets closed each one
 * by hand. These cases post signed push deliveries to a real server, the
 * way Forgejo does, and read what they did to the tickets.
 *
 *   references                 what a message names (no server)
 *   closes-on-default-branch   acceptance 1, and the redelivery
 *   reference-only-links       acceptance 2
 *   feature-branch-links       acceptance 3
 *   other-organization         acceptance 4
 *   not-opted-in               acceptance 5
 *   own-account-ignored        acceptance 6
 *   prefix-and-branches        the organization's prefix, the repo's branches
 */

#include <venture.h>
#include "venture-test-forge.h"
#include "venture-test-util.h"
#include "venture-test-ready-database.h"

#include <libsoup/soup.h>
#include <string.h>

#define PUSH_SECRET "push-hook-secret"

/* --- What a message names ------------------------------------------------- */

static void
expect(
	GArray		*found,
	guint		 index,
	gint64		 ticket_id,
	gboolean	 closes
){
	const VentureForgePushReference *reference;

	g_assert_cmpuint(index, <, found->len);
	reference = &g_array_index(found, VentureForgePushReference, index);
	g_assert_cmpint(reference->ticket_id, ==, ticket_id);
	g_assert_cmpint(reference->closes, ==, closes);
}

/*
 * The parser is the whole contract for what a commit message means: a
 * reference that is missed leaves a ticket open, and one invented closes a
 * ticket nobody finished.
 */
static void
test_references(void)
{
	g_autoptr(GArray) found = NULL;

	found = venture_forge_push_references("Closes T-12: the crash", NULL, NULL);
	g_assert_cmpuint(found->len, ==, 1);
	expect(found, 0, 12, TRUE);
	g_clear_pointer(&found, g_array_unref);

	/* Case does not matter; a colon may stand between keyword and number. */
	found = venture_forge_push_references("fix: t-3 and refs T-4", NULL, NULL);
	g_assert_cmpuint(found->len, ==, 2);
	expect(found, 0, 3, TRUE);
	expect(found, 1, 4, FALSE);
	g_clear_pointer(&found, g_array_unref);

	/* "#12" is the forge's issue number; "XT-12" and "T-12a" are words. */
	found = venture_forge_push_references("resolves #12, XT-13 and T-14a", NULL, NULL);
	g_assert_cmpuint(found->len, ==, 0);
	g_clear_pointer(&found, g_array_unref);

	/* Named twice, one reference: closing if either closes. */
	found = venture_forge_push_references("refs T-5\n\nFixes T-5", NULL, NULL);
	g_assert_cmpuint(found->len, ==, 1);
	expect(found, 0, 5, TRUE);
	g_clear_pointer(&found, g_array_unref);

	/* A word that only contains a keyword is not one. */
	found = venture_forge_push_references("prefixed T-6", NULL, NULL);
	g_assert_cmpuint(found->len, ==, 1);
	expect(found, 0, 6, FALSE);
	g_clear_pointer(&found, g_array_unref);

	/* The organization's own prefix and keywords replace the defaults. */
	found = venture_forge_push_references("Done VEN-7, closes T-8", "VEN-", "done");
	g_assert_cmpuint(found->len, ==, 1);
	expect(found, 0, 7, TRUE);
}

/* --- A server, a forge and a repository ----------------------------------- */

typedef struct
{
	VentureConfig		*config;
	VentureDatabase		*database;
	VentureContext		*context;
	VentureWebServer	*server;
	SoupSession		*session;
	gchar			*state_dir;
	guint16			 port;
	gint64			 org;
	gint64			 forge_id;
	gint64			 repo_id;
	gint64			 ticket_id;
	guint			 delivery;
} Fixture;

typedef struct
{
	gboolean	 done;
	GBytes		*body;
	GError		*error;
} RequestResult;

static void
request_done(GObject *source, GAsyncResult *result, gpointer user_data)
{
	RequestResult *outcome = user_data;

	outcome->body = soup_session_send_and_read_finish(SOUP_SESSION(source),
	                                                  result, &outcome->error);
	outcome->done = TRUE;
}

/*
 * A signed push delivery, as Forgejo sends it: @ref, one commit with
 * @message, from @sender. @delivery names it, so a redelivery repeats one.
 */
static guint
deliver_push(
	Fixture		*fixture,
	const gchar	*delivery,
	const gchar	*ref,
	const gchar	*sha,
	const gchar	*message,
	const gchar	*sender
){
	g_autoptr(SoupMessage) request = NULL;
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autoptr(JsonNode) root = NULL;
	g_autoptr(GBytes) bytes = NULL;
	g_autofree gchar *payload = NULL;
	g_autofree gchar *signature = NULL;
	g_autofree gchar *url = NULL;
	RequestResult outcome = { FALSE, NULL, NULL };

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "ref");
	json_builder_add_string_value(builder, ref);
	json_builder_set_member_name(builder, "repository");
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "full_name");
	json_builder_add_string_value(builder, "zach/venture");
	json_builder_set_member_name(builder, "default_branch");
	json_builder_add_string_value(builder, "main");
	json_builder_end_object(builder);
	json_builder_set_member_name(builder, "sender");
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "login");
	json_builder_add_string_value(builder, sender);
	json_builder_end_object(builder);
	json_builder_set_member_name(builder, "commits");
	json_builder_begin_array(builder);
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "id");
	json_builder_add_string_value(builder, sha);
	json_builder_set_member_name(builder, "message");
	json_builder_add_string_value(builder, message);
	json_builder_set_member_name(builder, "url");
	json_builder_add_string_value(builder, "https://git.example.test/zach/venture/commit/x");
	json_builder_set_member_name(builder, "author");
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "name");
	json_builder_add_string_value(builder, "Synthetic Author");
	json_builder_end_object(builder);
	json_builder_end_object(builder);
	json_builder_end_array(builder);
	json_builder_end_object(builder);
	root = json_builder_get_root(builder);
	payload = venture_json_to_string(root, FALSE);

	signature = g_compute_hmac_for_data(G_CHECKSUM_SHA256,
		(const guchar *)PUSH_SECRET, strlen(PUSH_SECRET),
		(const guchar *)payload, strlen(payload));
	url = g_strdup_printf("http://127.0.0.1:%u/hooks/forge/%" G_GINT64_FORMAT,
	                      fixture->port, fixture->forge_id);
	request = soup_message_new("POST", url);
	soup_message_headers_replace(soup_message_get_request_headers(request), "X-Forgejo-Event", "push");
	soup_message_headers_replace(soup_message_get_request_headers(request), "X-Forgejo-Signature", signature);
	soup_message_headers_replace(soup_message_get_request_headers(request), "X-Forgejo-Delivery", delivery);
	bytes = g_bytes_new(payload, strlen(payload));
	soup_message_set_request_body_from_bytes(request, "application/json", bytes);
	soup_session_send_and_read_async(fixture->session, request, G_PRIORITY_DEFAULT,
	                                 NULL, request_done, &outcome);
	while (!outcome.done)
		g_main_context_iteration(NULL, TRUE);
	g_assert_no_error(outcome.error);
	g_clear_pointer(&outcome.body, g_bytes_unref);
	return soup_message_get_status(request);
}

static gint64
make_ticket(Fixture *fixture, gint64 organization)
{
	g_autoptr(VentureEntity) ticket = VENTURE_ENTITY(venture_ticket_new());
	g_autoptr(GError) error = NULL;

	venture_entity_set_organization_id(ticket, organization);
	g_object_set(ticket, "title", "Push closes me", "status",
	             VENTURE_TICKET_STATUS_IN_PROGRESS, NULL);
	g_assert_true(venture_database_save(fixture->database, ticket, NULL, &error));
	g_assert_no_error(error);
	return venture_entity_get_id(ticket);
}

static VentureTicketStatus
ticket_status(Fixture *fixture, gint64 ticket_id)
{
	g_autoptr(VentureEntity) ticket = venture_database_get(fixture->database,
		VENTURE_TYPE_TICKET, ticket_id, NULL);
	VentureTicketStatus status;

	g_assert_nonnull(ticket);
	g_object_get(ticket, "status", &status, NULL);
	return status;
}

static void
set_status(Fixture *fixture, gint64 ticket_id, VentureTicketStatus status)
{
	g_autoptr(VentureEntity) ticket = venture_database_get(fixture->database,
		VENTURE_TYPE_TICKET, ticket_id, NULL);
	g_autoptr(GError) error = NULL;

	g_object_set(ticket, "status", status, NULL);
	g_assert_true(venture_database_save(fixture->database, ticket, NULL, &error));
	g_assert_no_error(error);
}

/* The commits recorded on @ticket_id. */
static GPtrArray *
commits_on(Fixture *fixture, gint64 ticket_id)
{
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_TICKET_COMMIT);
	g_autoptr(GError) error = NULL;
	GPtrArray *rows;

	venture_query_add_filter_int(query, "ticket-id", VENTURE_FILTER_OP_EQ, ticket_id, NULL);
	venture_query_set_limit(query, 0);
	rows = venture_database_find(fixture->database, query, &error);
	g_assert_no_error(error);
	return rows;
}

static gchar *
message_for(Fixture *fixture, const gchar *words, gint64 ticket_id)
{
	(void)fixture;
	return g_strdup_printf("%s T-%" G_GINT64_FORMAT ": the crash\n\nLonger body.", words, ticket_id);
}

static void
set_repo(Fixture *fixture, gboolean opted_in, const gchar *branches)
{
	g_autoptr(VentureEntity) repo = venture_database_get(fixture->database,
		VENTURE_TYPE_FORGE_REPO, fixture->repo_id, NULL);
	g_autoptr(GError) error = NULL;

	g_object_set(repo, "close-tickets-on-push", opted_in,
	             "closing-branches", branches, NULL);
	g_assert_true(venture_database_save(fixture->database, repo, NULL, &error));
	g_assert_no_error(error);
}

static void
fixture_set_up(Fixture *fixture, gconstpointer user_data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureForge) forge = NULL;
	g_autoptr(VentureForgeRepo) repo = NULL;
	g_autofree gchar *uri = NULL;

	(void)user_data;
	fixture->state_dir = g_dir_make_tmp("venture-forge-push-XXXXXX", &error);
	g_assert_no_error(error);
	fixture->config = venture_config_new();
	g_object_set(fixture->config, "state-dir", fixture->state_dir,
	             "server-bind-address", "127.0.0.1", "server-port", (gint64)0, NULL);
	uri = g_strdup_printf("sqlite://%s/venture.db", fixture->state_dir);
	fixture->database = venture_database_new(uri, &error);
	g_assert_no_error(error);
	fixture->context = venture_context_new(fixture->config, fixture->database);
	g_assert_true(venture_test_database_make_ready(fixture->database, &error));
	g_assert_no_error(error);
	fixture->server = venture_web_server_new(fixture->context, &error);
	g_assert_no_error(error);
	g_assert_true(venture_web_server_start(fixture->server, &error));
	g_assert_no_error(error);
	fixture->port = venture_web_server_get_port(fixture->server);
	fixture->session = soup_session_new();
	fixture->org = venture_context_get_default_organization_id(fixture->context);

	/* No call ever reaches the forge here: a push is only received. */
	forge = venture_forge_new();
	g_object_set(forge, "organization-id", fixture->org, "name", "Test forge",
	             "kind", VENTURE_FORGE_KIND_FORGEJO, "base-url", "https://git.example.test",
	             "bot-username", "venture-bot", "active", TRUE, NULL);
	g_assert_true(venture_database_save(fixture->database, VENTURE_ENTITY(forge), NULL, &error));
	g_assert_no_error(error);
	fixture->forge_id = venture_entity_get_id(VENTURE_ENTITY(forge));
	venture_test_forge_bind(fixture->database, VENTURE_ENTITY(forge), "tok", PUSH_SECRET);

	repo = venture_forge_repo_new();
	g_object_set(repo, "name", "zach/venture", "organization-id", fixture->org,
	             "forge-id", fixture->forge_id, "default-branch", "main",
	             "close-tickets-on-push", TRUE, NULL);
	g_assert_true(venture_database_save(fixture->database, VENTURE_ENTITY(repo), NULL, &error));
	g_assert_no_error(error);
	fixture->repo_id = venture_entity_get_id(VENTURE_ENTITY(repo));
	fixture->ticket_id = make_ticket(fixture, fixture->org);
}

static void
fixture_tear_down(Fixture *fixture, gconstpointer user_data)
{
	(void)user_data;
	if (NULL != fixture->server)
		venture_web_server_stop(fixture->server);
	g_clear_object(&fixture->session);
	g_clear_object(&fixture->server);
	g_clear_object(&fixture->context);
	g_clear_object(&fixture->database);
	g_clear_object(&fixture->config);
	venture_test_remove_tree(fixture->state_dir);
	g_clear_pointer(&fixture->state_dir, g_free);
}

/* --- The cases ------------------------------------------------------------ */

/*
 * Acceptance 1: closes T-n on the default branch closes the ticket and
 * records the commit; the same delivery again changes nothing -- not even
 * after somebody reopened the ticket by hand, which a re-applied push would
 * shut again.
 */
static void
test_closes_on_default_branch(Fixture *fixture, gconstpointer data)
{
	g_autofree gchar *message = message_for(fixture, "Closes", fixture->ticket_id);
	g_autoptr(GPtrArray) rows = NULL;
	g_autofree gchar *sha = NULL, *summary = NULL, *branch = NULL, *url = NULL;
	gboolean closes = FALSE;

	(void)data;
	g_assert_cmpuint(deliver_push(fixture, "d-1", "refs/heads/main", "aaa111", message, "zach"), ==, 204);
	g_assert_cmpint(ticket_status(fixture, fixture->ticket_id), ==, VENTURE_TICKET_STATUS_DONE);
	rows = commits_on(fixture, fixture->ticket_id);
	g_assert_cmpuint(rows->len, ==, 1);
	g_object_get(g_ptr_array_index(rows, 0), "sha", &sha, "summary", &summary,
	             "branch", &branch, "url", &url, "closes", &closes, NULL);
	g_assert_cmpstr(sha, ==, "aaa111");
	/* The first line only. */
	g_assert_true(g_str_has_suffix(summary, ": the crash"));
	g_assert_true(g_str_has_prefix(summary, "Closes T-"));
	g_assert_null(strchr(summary, '\n'));
	g_assert_cmpstr(branch, ==, "main");
	g_assert_cmpstr(url, ==, "https://git.example.test/zach/venture/commit/x");
	g_assert_true(closes);

	/* Reopened by hand; the redelivery leaves it open and adds no row. */
	set_status(fixture, fixture->ticket_id, VENTURE_TICKET_STATUS_IN_PROGRESS);
	g_assert_cmpuint(deliver_push(fixture, "d-1", "refs/heads/main", "aaa111", message, "zach"), ==, 204);
	g_assert_cmpint(ticket_status(fixture, fixture->ticket_id), ==, VENTURE_TICKET_STATUS_IN_PROGRESS);
	g_clear_pointer(&rows, g_ptr_array_unref);
	rows = commits_on(fixture, fixture->ticket_id);
	g_assert_cmpuint(rows->len, ==, 1);
}

/* Acceptance 2: a reference without a closing keyword only links. */
static void
test_reference_only_links(Fixture *fixture, gconstpointer data)
{
	g_autofree gchar *message = message_for(fixture, "refs", fixture->ticket_id);
	g_autoptr(GPtrArray) rows = NULL;
	gboolean closes = TRUE;

	(void)data;
	g_assert_cmpuint(deliver_push(fixture, "d-2", "refs/heads/main", "bbb222", message, "zach"), ==, 204);
	g_assert_cmpint(ticket_status(fixture, fixture->ticket_id), ==, VENTURE_TICKET_STATUS_IN_PROGRESS);
	rows = commits_on(fixture, fixture->ticket_id);
	g_assert_cmpuint(rows->len, ==, 1);
	g_object_get(g_ptr_array_index(rows, 0), "closes", &closes, NULL);
	g_assert_false(closes);
}

/* Acceptance 3: closes on a feature branch links and does not close. */
static void
test_feature_branch_links(Fixture *fixture, gconstpointer data)
{
	g_autofree gchar *message = message_for(fixture, "closes", fixture->ticket_id);
	g_autoptr(GPtrArray) rows = NULL;

	(void)data;
	g_assert_cmpuint(deliver_push(fixture, "d-3", "refs/heads/feat/push", "ccc333", message, "zach"), ==, 204);
	g_assert_cmpint(ticket_status(fixture, fixture->ticket_id), ==, VENTURE_TICKET_STATUS_IN_PROGRESS);
	rows = commits_on(fixture, fixture->ticket_id);
	g_assert_cmpuint(rows->len, ==, 1);

	/* A tag names no branch and touches nothing. */
	g_assert_cmpuint(deliver_push(fixture, "d-3t", "refs/tags/v1", "ccc334", message, "zach"), ==, 204);
	g_clear_pointer(&rows, g_ptr_array_unref);
	rows = commits_on(fixture, fixture->ticket_id);
	g_assert_cmpuint(rows->len, ==, 1);
}

/*
 * The ordinary way work lands: the commit is pushed to a feature branch,
 * which links it, and the same commit reaches the default branch later,
 * which closes the ticket. Once only: after a reopen, pushing it again --
 * redelivered, or to the feature branch -- leaves the ticket open.
 */
static void
test_feature_branch_then_default(Fixture *fixture, gconstpointer data)
{
	g_autofree gchar *message = message_for(fixture, "closes", fixture->ticket_id);
	g_autofree gchar *branch = NULL;
	g_autoptr(GPtrArray) rows = NULL;
	gboolean closes = FALSE;

	(void)data;
	g_assert_cmpuint(deliver_push(fixture, "d-m1", "refs/heads/feat/push", "cab333", message, "zach"), ==, 204);
	g_assert_cmpint(ticket_status(fixture, fixture->ticket_id), ==, VENTURE_TICKET_STATUS_IN_PROGRESS);

	g_assert_cmpuint(deliver_push(fixture, "d-m2", "refs/heads/main", "cab333", message, "zach"), ==, 204);
	g_assert_cmpint(ticket_status(fixture, fixture->ticket_id), ==, VENTURE_TICKET_STATUS_DONE);
	rows = commits_on(fixture, fixture->ticket_id);
	g_assert_cmpuint(rows->len, ==, 1);
	g_object_get(g_ptr_array_index(rows, 0), "closes", &closes, "branch", &branch, NULL);
	g_assert_true(closes);
	g_assert_cmpstr(branch, ==, "main");

	set_status(fixture, fixture->ticket_id, VENTURE_TICKET_STATUS_IN_PROGRESS);
	g_assert_cmpuint(deliver_push(fixture, "d-m2", "refs/heads/main", "cab333", message, "zach"), ==, 204);
	g_assert_cmpuint(deliver_push(fixture, "d-m3", "refs/heads/main", "cab333", message, "zach"), ==, 204);
	g_assert_cmpuint(deliver_push(fixture, "d-m4", "refs/heads/feat/push", "cab333", message, "zach"), ==, 204);
	g_assert_cmpint(ticket_status(fixture, fixture->ticket_id), ==, VENTURE_TICKET_STATUS_IN_PROGRESS);
	g_clear_pointer(&rows, g_ptr_array_unref);
	rows = commits_on(fixture, fixture->ticket_id);
	g_assert_cmpuint(rows->len, ==, 1);
}

/*
 * Acceptance 4: ticket ids are global, so a number that is another
 * organization's ticket must do nothing at all -- neither close it nor say
 * on it that a stranger's commit named it.
 */
static void
test_other_organization(Fixture *fixture, gconstpointer data)
{
	g_autoptr(VentureOrganization) theirs = venture_organization_new();
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) rows = NULL;
	g_autofree gchar *message = NULL;
	gint64 their_ticket;

	(void)data;
	g_object_set(theirs, "name", "Theirs", "slug", "theirs",
	             "kind", VENTURE_ORGANIZATION_KIND_SOLE_PROPRIETOR, "active", TRUE, NULL);
	g_assert_true(venture_database_save(fixture->database, VENTURE_ENTITY(theirs), NULL, &error));
	g_assert_no_error(error);
	their_ticket = make_ticket(fixture, venture_entity_get_id(VENTURE_ENTITY(theirs)));
	message = message_for(fixture, "closes", their_ticket);
	g_assert_cmpuint(deliver_push(fixture, "d-4", "refs/heads/main", "ddd444", message, "zach"), ==, 204);
	g_assert_cmpint(ticket_status(fixture, their_ticket), ==, VENTURE_TICKET_STATUS_IN_PROGRESS);
	rows = commits_on(fixture, their_ticket);
	g_assert_cmpuint(rows->len, ==, 0);
}

/* Acceptance 5: a repository that has not opted in ignores pushes. */
static void
test_not_opted_in(Fixture *fixture, gconstpointer data)
{
	g_autofree gchar *message = message_for(fixture, "closes", fixture->ticket_id);
	g_autoptr(GPtrArray) rows = NULL;

	(void)data;
	set_repo(fixture, FALSE, "");
	g_assert_cmpuint(deliver_push(fixture, "d-5", "refs/heads/main", "eee555", message, "zach"), ==, 204);
	g_assert_cmpint(ticket_status(fixture, fixture->ticket_id), ==, VENTURE_TICKET_STATUS_IN_PROGRESS);
	rows = commits_on(fixture, fixture->ticket_id);
	g_assert_cmpuint(rows->len, ==, 0);
}

/* Acceptance 6: VENTURE's own forge account is the loop guard, as for
 * issue events. */
static void
test_own_account_ignored(Fixture *fixture, gconstpointer data)
{
	g_autofree gchar *message = message_for(fixture, "closes", fixture->ticket_id);
	g_autoptr(GPtrArray) rows = NULL;

	(void)data;
	g_assert_cmpuint(deliver_push(fixture, "d-6", "refs/heads/main", "fff666", message, "venture-bot"), ==, 204);
	g_assert_cmpint(ticket_status(fixture, fixture->ticket_id), ==, VENTURE_TICKET_STATUS_IN_PROGRESS);
	rows = commits_on(fixture, fixture->ticket_id);
	g_assert_cmpuint(rows->len, ==, 0);
}

/*
 * The organization's prefix replaces T-, and a repository's own list of
 * closing branches replaces its default branch.
 */
static void
test_prefix_and_branches(Fixture *fixture, gconstpointer data)
{
	g_autoptr(VentureEntity) organization = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *message = NULL;

	(void)data;
	organization = venture_database_get(fixture->database, VENTURE_TYPE_ORGANIZATION, fixture->org, &error);
	g_assert_no_error(error);
	g_object_set(organization, "forge-ticket-prefix", "VEN-", NULL);
	g_assert_true(venture_database_save(fixture->database, organization, NULL, &error));
	g_assert_no_error(error);
	set_repo(fixture, TRUE, "release, main");

	/* T- is no longer a reference here. */
	message = message_for(fixture, "closes", fixture->ticket_id);
	g_assert_cmpuint(deliver_push(fixture, "d-7", "refs/heads/release", "abc777", message, "zach"), ==, 204);
	g_assert_cmpint(ticket_status(fixture, fixture->ticket_id), ==, VENTURE_TICKET_STATUS_IN_PROGRESS);
	g_free(message);
	message = g_strdup_printf("Fixes VEN-%" G_GINT64_FORMAT, fixture->ticket_id);
	g_assert_cmpuint(deliver_push(fixture, "d-8", "refs/heads/release", "abc888", message, "zach"), ==, 204);
	g_assert_cmpint(ticket_status(fixture, fixture->ticket_id), ==, VENTURE_TICKET_STATUS_DONE);
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/forge-push/references", test_references);
#define CASE(name, fn) g_test_add("/forge-push/" name, Fixture, NULL, fixture_set_up, fn, fixture_tear_down)
	CASE("closes-on-default-branch", test_closes_on_default_branch);
	CASE("reference-only-links", test_reference_only_links);
	CASE("feature-branch-links", test_feature_branch_links);
	CASE("feature-branch-then-default", test_feature_branch_then_default);
	CASE("other-organization", test_other_organization);
	CASE("not-opted-in", test_not_opted_in);
	CASE("own-account-ignored", test_own_account_ignored);
	CASE("prefix-and-branches", test_prefix_and_branches);
#undef CASE
	return g_test_run();
}
