/*
 * test-invoice-update.c - Saving a changed invoice sends the customer the update
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * VENTURE #661. Editing an invoice the customer already has offers "Send
 * the updated version to the customer", ticked by default: saving with it
 * ticked queues the update letter; unticked, nothing is sent.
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
	f->state_dir = g_dir_make_tmp("venture-invoice-update-XXXXXX", &error);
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

static gint64
count_mail(Fixture *f)
{
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_MAIL_MESSAGE);
	g_autoptr(GError) error = NULL;
	gint64 n;

	venture_query_set_organization(query, f->org);
	n = venture_database_count(f->database, query, &error);
	g_assert_no_error(error);
	return n;
}

static void
test_save_sends_update(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureUser) owner = venture_user_new();
	g_autoptr(VentureCompany) customer = venture_company_new();
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(VentureEntity) line = NULL;
	g_autoptr(VentureMailMessage) first = NULL;
	g_autoptr(VentureWebServer) server = NULL;
	g_autoptr(SoupSession) session = soup_session_new();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *cookie = NULL, *body = NULL, *form_path = NULL, *save_path = NULL;
	guint16 port;
	gint64 before;

	(void)data;
	g_object_set(owner, "username", "owner", "role", VENTURE_USER_ROLE_OWNER, "active", TRUE, NULL);
	g_assert_true(venture_user_set_password(owner, "owner-password-1", 100000, NULL));
	g_assert_true(venture_database_save(f->database, VENTURE_ENTITY(owner), NULL, &error));
	g_assert_no_error(error);
	g_object_set(customer, "name", "Customer", "email", "customer@example.test", NULL);
	venture_entity_set_organization_id(VENTURE_ENTITY(customer), f->org);
	g_assert_true(venture_database_save(f->database, VENTURE_ENTITY(customer), NULL, &error));
	g_assert_no_error(error);
	invoice = VENTURE_ENTITY(venture_invoice_new());
	venture_entity_set_organization_id(invoice, f->org);
	g_object_set(invoice, "number", "INV-UPD", "company-id", venture_entity_get_id(VENTURE_ENTITY(customer)), NULL);
	g_assert_true(venture_entity_set_field_from_string(invoice, "issued-at", "today", &error));
	g_assert_true(venture_entity_set_field_from_string(invoice, "due-at", "today", &error));
	g_assert_true(venture_database_save(f->database, invoice, NULL, &error));
	g_assert_no_error(error);
	line = VENTURE_ENTITY(venture_invoice_line_new());
	venture_entity_set_organization_id(line, f->org);
	g_object_set(line, "invoice-id", venture_entity_get_id(invoice), "description", "Work", "quantity", 1.0, NULL);
	g_assert_true(venture_entity_set_field_from_string(line, "unit-price", "100 USD", &error));
	g_assert_true(venture_database_save(f->database, line, NULL, &error));
	g_assert_no_error(error);
	first = venture_mail_send_invoice(f->context, f->org, venture_entity_get_id(invoice), NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(first);

	server = venture_web_server_new(f->context, &error);
	g_assert_no_error(error);
	g_assert_true(venture_web_server_start(server, &error));
	g_assert_no_error(error);
	port = venture_web_server_get_port(server);
	g_assert_cmpuint(http(session, port, "POST", "/login", NULL, "username=owner&password=owner-password-1",
		NULL, &cookie), ==, 302);

	/* The edit form offers the choice, ticked. */
	form_path = g_strdup_printf("/e/invoice/%" G_GINT64_FORMAT "/edit", venture_entity_get_id(invoice));
	g_assert_cmpuint(http(session, port, "GET", form_path, cookie, NULL, &body, NULL), ==, 200);
	g_assert_nonnull(strstr(body, "name=\"_send_update\" value=\"1\" checked"));
	g_assert_nonnull(strstr(body, "Send the updated version to the customer"));

	/* Unticked: saved, nothing sent. */
	save_path = g_strdup_printf("/e/invoice/%" G_GINT64_FORMAT, venture_entity_get_id(invoice));
	before = count_mail(f);
	g_assert_cmpuint(http(session, port, "POST", save_path, cookie, "number=INV-UPD&notes=First+change", NULL, NULL), ==, 302);
	g_assert_cmpint(count_mail(f), ==, before);
	{
		g_autoptr(VentureEntity) saved = venture_database_get(f->database, VENTURE_TYPE_INVOICE,
			venture_entity_get_id(invoice), &error);
		g_autofree gchar *notes = NULL;
		g_assert_no_error(error);
		g_object_get(saved, "notes", &notes, NULL);
		g_assert_cmpstr(notes, ==, "First change");
		g_assert_true(venture_mail_invoice_resend_due(f->context, saved, NULL));
	}

	/* Ticked: saved and the update letter is queued. */
	g_assert_cmpuint(http(session, port, "POST", save_path, cookie,
		"number=INV-UPD&notes=Second+change&_send_update=1", NULL, NULL), ==, 302);
	g_assert_cmpint(count_mail(f), ==, before + 1);
	/* The invoice page lists both letters, the update last. */
	{
		g_autofree gchar *page = g_strdup_printf("/e/invoice/%" G_GINT64_FORMAT, venture_entity_get_id(invoice));
		g_autofree gchar *shown = NULL;
		g_assert_cmpuint(http(session, port, "GET", page, cookie, NULL, &shown, NULL), ==, 200);
		g_assert_nonnull(strstr(shown, "Sent to the customer"));
		g_assert_nonnull(strstr(shown, "Your invoice INV-UPD was updated"));
	}
	venture_web_server_stop(server);
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_test_add("/invoice-update/save-sends-update", Fixture, NULL, fixture_set_up, test_save_sends_update, fixture_tear_down);
	return g_test_run();
}
