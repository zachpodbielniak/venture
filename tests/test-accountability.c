/*
 * test-accountability.c - Every record says who made it and whose it is
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * VENTURE #659. Who made a record and who last changed it lived only in the
 * audit log, and nothing said whose a record was. Every record now carries
 * recorded-by and changed-by, stamped by the save from its actor, and an
 * assigned-to member; lists filter by them, "me" included.
 *
 *   stamps            the save stamps both, an update moves only changed-by
 *   approved-change   an approved change names the approver beside
 *   not-typed         a client cannot write either stamp
 *   assigned-member   assigned-to is held to the organization's members
 *   mine              ?assigned_to=me and ?recorded_by=me over HTTP
 */

#include <venture.h>
#include "venture-test-util.h"
#include "venture-test-ready-database.h"

#include <libsoup/soup.h>
#include <string.h>

typedef struct
{
	VentureConfig		*config;
	VentureDatabase		*database;
	VentureContext		*context;
	gchar			*state_dir;
	gint64			 org;
} Fixture;

static void
fixture_set_up(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *uri = NULL;

	(void)data;
	f->state_dir = g_dir_make_tmp("venture-accountability-XXXXXX", &error);
	g_assert_no_error(error);
	f->config = venture_config_new();
	g_setenv("VENTURE_TEST_SESSION_SECRET", "accountability-test-secret", TRUE);
	g_object_set(f->config, "state-dir", f->state_dir, "server-bind-address", "127.0.0.1",
	             "server-port", (gint64)0, "security-session-secret-env", "VENTURE_TEST_SESSION_SECRET",
	             "security-password-iterations", (gint64)100000, NULL);
	uri = g_strdup_printf("sqlite://%s/venture.db", f->state_dir);
	f->database = venture_database_new(uri, &error);
	g_assert_no_error(error);
	f->context = venture_context_new(f->config, f->database);
	g_assert_true(venture_test_database_make_ready(f->database, &error));
	g_assert_no_error(error);
	f->org = venture_context_get_default_organization_id(f->context);
}

static void
fixture_tear_down(Fixture *f, gconstpointer data)
{
	(void)data;
	g_clear_object(&f->context);
	g_clear_object(&f->database);
	g_clear_object(&f->config);
	venture_test_remove_tree(f->state_dir);
	g_clear_pointer(&f->state_dir, g_free);
}

static VentureActor
actor_named(const gchar *name, const gchar *approved_by)
{
	VentureActor actor;

	actor.kind = VENTURE_ACTOR_KIND_USER;
	actor.name = name;
	actor.prompt = NULL;
	actor.request_id = NULL;
	actor.approved_by = approved_by;
	return actor;
}

static gchar *
text_of(VentureEntity *row, const gchar *field)
{
	gchar *value = NULL;

	g_object_get(row, field, &value, NULL);
	return value;
}

static VentureEntity *
contact(Fixture *f, const gchar *name, const VentureActor *actor)
{
	VentureEntity *row = VENTURE_ENTITY(g_object_new(VENTURE_TYPE_CONTACT, "name", name, NULL));
	g_autoptr(GError) error = NULL;

	venture_entity_set_organization_id(row, f->org);
	g_assert_true(venture_database_save(f->database, row, actor, &error));
	g_assert_no_error(error);
	return row;
}

/* The save stamps who made the record and who changed it; an update
 * moves only changed-by, and a reload reads both back. */
static void
test_stamps(Fixture *f, gconstpointer data)
{
	VentureActor alice = actor_named("alice", NULL);
	VentureActor bob = actor_named("bob", NULL);
	g_autoptr(VentureEntity) row = NULL;
	g_autoptr(VentureEntity) stored = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *recorded = NULL, *changed = NULL;

	(void)data;
	row = contact(f, "Stamped", &alice);
	g_object_set(row, "name", "Stamped again", NULL);
	g_assert_true(venture_database_save(f->database, row, &bob, &error));
	g_assert_no_error(error);
	stored = venture_database_get(f->database, VENTURE_TYPE_CONTACT, venture_entity_get_id(row), &error);
	g_assert_no_error(error);
	recorded = text_of(stored, "recorded-by");
	changed = text_of(stored, "changed-by");
	g_assert_cmpstr(recorded, ==, "alice");
	g_assert_cmpstr(changed, ==, "bob");
}

/* An approved change names the person behind it, not only the proposer. */
static void
test_approved_change(Fixture *f, gconstpointer data)
{
	VentureActor proposal = actor_named("assistant", "carol");
	g_autoptr(VentureEntity) row = NULL;
	g_autofree gchar *recorded = NULL;

	(void)data;
	row = contact(f, "Approved", &proposal);
	recorded = text_of(row, "recorded-by");
	g_assert_cmpstr(recorded, ==, "assistant (approved by carol)");
}

/* Nobody types a stamp: what a client sends is replaced by the save. */
static void
test_not_typed(Fixture *f, gconstpointer data)
{
	VentureActor alice = actor_named("alice", NULL);
	g_autoptr(VentureEntity) row = VENTURE_ENTITY(g_object_new(VENTURE_TYPE_CONTACT, "name", "Forged",
		"recorded-by", "mallory", "changed-by", "mallory", NULL));
	g_autoptr(GError) error = NULL;
	g_autofree gchar *recorded = NULL, *changed = NULL;

	(void)data;
	venture_entity_set_organization_id(row, f->org);
	g_assert_true(venture_database_save(f->database, row, &alice, &error));
	g_assert_no_error(error);
	recorded = text_of(row, "recorded-by");
	changed = text_of(row, "changed-by");
	g_assert_cmpstr(recorded, ==, "alice");
	g_assert_cmpstr(changed, ==, "alice");
}

/* assigned-to names an active member of the record's organization. */
static void
test_assigned_member(Fixture *f, gconstpointer data)
{
	VentureActor alice = actor_named("alice", NULL);
	g_autoptr(VentureUser) user = venture_user_new();
	g_autoptr(VentureEntity) membership = NULL;
	g_autoptr(VentureEntity) row = NULL;
	g_autoptr(GError) error = NULL;

	(void)data;
	g_object_set(user, "username", "dana", "role", VENTURE_USER_ROLE_EDITOR, "active", TRUE, NULL);
	g_assert_true(venture_database_save(f->database, VENTURE_ENTITY(user), NULL, &error));
	g_assert_no_error(error);
	membership = VENTURE_ENTITY(g_object_new(VENTURE_TYPE_ORGANIZATION_MEMBERSHIP,
		"user-id", venture_entity_get_id(VENTURE_ENTITY(user)), "role", VENTURE_USER_ROLE_EDITOR,
		"active", TRUE, NULL));
	venture_entity_set_organization_id(membership, f->org);
	g_assert_true(venture_database_save(f->database, membership, NULL, &error));
	g_assert_no_error(error);

	row = contact(f, "Owned", &alice);
	g_object_set(row, "assigned-to", "nobody-here", NULL);
	g_assert_false(venture_database_save(f->database, row, &alice, &error));
	g_assert_nonnull(error);
	g_clear_error(&error);
	g_clear_object(&row);
	row = contact(f, "Owned too", &alice);
	g_object_set(row, "assigned-to", "dana", NULL);
	g_assert_true(venture_database_save(f->database, row, &alice, &error));
	g_assert_no_error(error);
}

typedef struct
{
	gboolean	 done;
	GBytes		*body;
	GError		*error;
} Reply;

static void
reply_done(GObject *source, GAsyncResult *result, gpointer data)
{
	Reply *reply = data;

	reply->body = soup_session_send_and_read_finish(SOUP_SESSION(source), result, &reply->error);
	reply->done = TRUE;
}

/* One request; @form posts a form, @cookie_out takes the session. */
static guint
http(SoupSession *session, guint16 port, const gchar *method, const gchar *path, const gchar *cookie,
	const gchar *form, gchar **body_out, gchar **cookie_out)
{
	g_autofree gchar *url = g_strdup_printf("http://127.0.0.1:%u%s", port, path);
	g_autoptr(SoupMessage) message = soup_message_new(method, url);
	Reply reply = { FALSE, NULL, NULL };

	soup_message_set_flags(message, SOUP_MESSAGE_NO_REDIRECT);
	if (NULL != cookie)
		soup_message_headers_append(soup_message_get_request_headers(message), "Cookie", cookie);
	if (NULL != form)
	{
		g_autoptr(GBytes) bytes = g_bytes_new(form, strlen(form));

		soup_message_set_request_body_from_bytes(message, "application/x-www-form-urlencoded", bytes);
	}
	soup_session_send_and_read_async(session, message, G_PRIORITY_DEFAULT, NULL, reply_done, &reply);
	while (!reply.done)
		g_main_context_iteration(NULL, TRUE);
	g_assert_no_error(reply.error);
	if (NULL != body_out)
		*body_out = g_strndup(g_bytes_get_data(reply.body, NULL), g_bytes_get_size(reply.body));
	if (NULL != cookie_out)
	{
		const gchar *set = soup_message_headers_get_one(soup_message_get_response_headers(message), "Set-Cookie");
		gchar *semicolon;

		*cookie_out = g_strdup(set);
		if (NULL != *cookie_out && NULL != (semicolon = strchr(*cookie_out, ';')))
			*semicolon = '\0';
	}
	g_clear_pointer(&reply.body, g_bytes_unref);
	return soup_message_get_status(message);
}

/*
 * Lists filter by "mine": ?assigned_to=me and ?recorded_by=me are the
 * caller, as the save names them, so a person sees their own records
 * without knowing how they are spelled.
 */
static void
test_mine(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureUser) owner = venture_user_new();
	g_autoptr(VentureWebServer) server = NULL;
	g_autoptr(SoupSession) session = soup_session_new();
	g_autoptr(VentureEntity) mine = NULL;
	g_autoptr(VentureEntity) theirs = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *cookie = NULL, *body = NULL, *recorded = NULL;
	VentureActor someone = actor_named("someone-else", NULL);
	VentureActor me = actor_named("owner", NULL);
	guint16 port;

	(void)data;
	g_object_set(owner, "username", "owner", "role", VENTURE_USER_ROLE_OWNER, "active", TRUE, NULL);
	g_assert_true(venture_user_set_password(owner, "owner-password-1", 100000, NULL));
	g_assert_true(venture_database_save(f->database, VENTURE_ENTITY(owner), NULL, &error));
	g_assert_no_error(error);
	mine = contact(f, "Mine", &me);
	g_object_set(mine, "assigned-to", "owner", NULL);
	g_assert_true(venture_database_save(f->database, mine, &me, &error));
	g_assert_no_error(error);
	theirs = contact(f, "Theirs", &someone);

	server = venture_web_server_new(f->context, &error);
	g_assert_no_error(error);
	g_assert_true(venture_web_server_start(server, &error));
	g_assert_no_error(error);
	port = venture_web_server_get_port(server);
	g_assert_cmpuint(http(session, port, "POST", "/login", NULL, "username=owner&password=owner-password-1",
		NULL, &cookie), ==, 302);

	g_assert_cmpuint(http(session, port, "GET", "/api/v1/contact?assigned_to=me", cookie, NULL, &body, NULL), ==, 200);
	g_assert_nonnull(strstr(body, "\"Mine\""));
	g_assert_null(strstr(body, "\"Theirs\""));
	g_clear_pointer(&body, g_free);
	g_assert_cmpuint(http(session, port, "GET", "/api/v1/contact?recorded_by=me", cookie, NULL, &body, NULL), ==, 200);
	g_assert_nonnull(strstr(body, "\"Mine\""));
	g_assert_null(strstr(body, "\"Theirs\""));
	/* The stamps are in every answer. */
	g_assert_nonnull(strstr(body, "\"recorded_by\""));
	g_assert_nonnull(strstr(body, "\"changed_by\""));
	/* The record's page says it too. */
	g_clear_pointer(&body, g_free);
	{
		g_autofree gchar *page = g_strdup_printf("/e/contact/%" G_GINT64_FORMAT, venture_entity_get_id(mine));

		g_assert_cmpuint(http(session, port, "GET", page, cookie, NULL, &body, NULL), ==, 200);
		g_assert_nonnull(strstr(body, "Recorded by owner"));
		g_assert_nonnull(strstr(body, "assigned to owner"));
	}
	recorded = text_of(theirs, "recorded-by");
	g_assert_cmpstr(recorded, ==, "someone-else");
	venture_web_server_stop(server);
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
#define CASE(name, fn) g_test_add("/accountability/" name, Fixture, NULL, fixture_set_up, fn, fixture_tear_down)
	CASE("stamps", test_stamps);
	CASE("approved-change", test_approved_change);
	CASE("not-typed", test_not_typed);
	CASE("assigned-member", test_assigned_member);
	CASE("mine", test_mine);
#undef CASE
	return g_test_run();
}
