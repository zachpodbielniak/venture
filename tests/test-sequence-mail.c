/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <venture.h>
#include "venture-test-util.h"
#include "venture-test-ready-database.h"
#include <libsoup/soup.h>
#include <glib/gstdio.h>
#include <string.h>

typedef struct {
	VentureConfig *config;
	VentureDatabase *db;
	VentureContext *context;
	VentureLogMailer *mailer;
	VentureEntity *contact, *sequence, *enrollment;
	GDateTime *now;
	gchar *directory, *uri;
} Fixture;

static void save(Fixture *f, VentureEntity *row)
{
	g_autoptr(GError) error = NULL;
	g_assert_true(venture_database_save(f->db, row, NULL, &error));
	g_assert_no_error(error);
}

static void setup(Fixture *f, gconstpointer unused)
{
	g_autoptr(GError) error = NULL;
	guint i;
	(void)unused;
	f->config = venture_config_new();
	g_object_set(f->config, "server-base-url", "https://example.test", NULL);
	if (unused == GINT_TO_POINTER(2)) {
		f->directory = g_dir_make_tmp("venture-sequence-mail-XXXXXX", &error);
		g_assert_no_error(error);
		f->uri = g_strdup_printf("sqlite://%s/state.db", f->directory);
	}
	f->db = venture_database_new(f->uri != NULL ? f->uri : "sqlite://:memory:", &error);
	g_assert_no_error(error);
	f->context = venture_context_new(f->config, f->db);
	g_object_set(venture_sequence_service_get(f->db), "base-url", "https://example.test", NULL);
	g_assert_true(venture_test_database_make_ready(f->db, &error));
	g_assert_no_error(error);
	f->mailer = venture_log_mailer_new();
	venture_context_set_mailer(f->context, VENTURE_MAILER(f->mailer));
	f->now = g_date_time_new_now_utc();
	f->contact = g_object_new(VENTURE_TYPE_CONTACT, "organization-id", (gint64)1,
		"name", "Example Reader", "email", "reader+sequence@example.test", NULL);
	save(f, f->contact);
	f->sequence = g_object_new(VENTURE_TYPE_SEQUENCE, "organization-id", (gint64)1,
		"name", "Requested information", "active", TRUE, "timezone", "UTC",
		"send-window-start", (gint64)0, "send-window-end", (gint64)24,
		"weekdays", "1,2,3,4,5,6,7", "goal", 1, "exit-on-reply", TRUE, NULL);
	save(f, f->sequence);
	for (i = 1; i <= 2; i++) {
		g_autoptr(VentureEntity) step = g_object_new(VENTURE_TYPE_SEQUENCE_STEP,
			"organization-id", (gint64)1, "sequence-id", venture_entity_get_id(f->sequence),
			"position", (gint64)i, "active", TRUE, "delay-hours", (gint64)(i - 1),
			"subject", "Hello {contact.name}", "body", "Requested information", NULL);
		save(f, step);
	}
	f->enrollment = g_object_new(VENTURE_TYPE_SEQUENCE_ENROLLMENT, "organization-id", (gint64)1,
		"sequence-id", venture_entity_get_id(f->sequence), "contact-id", venture_entity_get_id(f->contact),
		"enrolled-at", f->now, "enrollment-reason", "Requested information", NULL);
	save(f, f->enrollment);
}

static void teardown(Fixture *f, gconstpointer unused)
{
	(void)unused;
	g_clear_object(&f->enrollment);
	g_clear_object(&f->sequence);
	g_clear_object(&f->contact);
	g_clear_pointer(&f->now, g_date_time_unref);
	g_clear_object(&f->mailer);
	g_clear_object(&f->context);
	g_clear_object(&f->db);
	g_clear_object(&f->config);
	if (f->directory != NULL) venture_test_remove_tree(f->directory);
	g_free(f->directory);
	g_free(f->uri);
}

static GPtrArray *messages(Fixture *f)
{
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_MAIL_MESSAGE);
	g_autoptr(GError) error = NULL;
	GPtrArray *found;
	venture_query_set_organization(query, 1);
	venture_query_add_order(query, "id", VENTURE_SORT_ASCENDING, NULL);
	found = venture_database_find(f->db, query, &error);
	g_assert_no_error(error);
	return found;
}

typedef struct { gboolean done; GBytes *body; GError *error; } WebReply;
static void web_reply(GObject *source, GAsyncResult *result, gpointer data)
{
	WebReply *reply = data;
	reply->body = soup_session_send_and_read_finish(SOUP_SESSION(source), result, &reply->error);
	reply->done = TRUE;
}
static guint web_request(SoupSession *session, const gchar *base, const gchar *method, const gchar *path,
	const gchar *payload)
{
	g_autofree gchar *url = g_strconcat(base, path, NULL);
	g_autoptr(SoupMessage) message = soup_message_new(method, url);
	WebReply reply = { FALSE, NULL, NULL };
	guint status;
	if (payload != NULL) {
		g_autoptr(GBytes) bytes = g_bytes_new(payload, strlen(payload));
		soup_message_set_request_body_from_bytes(message, "application/x-www-form-urlencoded", bytes);
	}
	soup_session_send_and_read_async(session, message, G_PRIORITY_DEFAULT, NULL, web_reply, &reply);
	while (!reply.done) g_main_context_iteration(NULL, TRUE);
	g_assert_no_error(reply.error);
	status = soup_message_get_status(message);
	g_bytes_unref(reply.body);
	return status;
}

/* A public origin saved with a trailing slash must still hit /sequences/u/. */
static void test_unsubscribe_trailing_slash(Fixture *f, gconstpointer unused)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) queued = NULL;
	g_autofree gchar *unsubscribe = NULL;
	(void)unused;
	g_object_set(venture_sequence_service_get(f->db), "base-url", "https://example.test/", NULL);
	g_assert_cmpint(venture_sequence_service_run_due(venture_sequence_service_get(f->db), 1, f->now, NULL, &error), ==, 1);
	g_assert_no_error(error);
	queued = messages(f);
	g_assert_cmpuint(queued->len, ==, 1);
	g_object_get(g_ptr_array_index(queued, 0), "private-unsubscribe-url", &unsubscribe, NULL);
	g_assert_true(g_str_has_prefix(unsubscribe, "https://example.test/sequences/u/"));
	g_assert_null(strstr(unsubscribe, "example.test//"));
}

static void test_outbox(Fixture *f, gconstpointer unused)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) queued = NULL, repeated = NULL;
	g_autofree gchar *to = NULL, *related = NULL, *state = NULL, *private_text = NULL, *private_html = NULL, *unsubscribe = NULL;
	gint64 delivery_id = 0;
	g_autoptr(VentureEntity) delivery = NULL;
	VentureSequenceService *service = venture_sequence_service_get(f->db);
	(void)unused;
	g_assert_cmpint(venture_sequence_service_run_due(service, 1, f->now, NULL, &error), ==, 1);
	g_assert_no_error(error);
	queued = messages(f);
	g_assert_cmpuint(queued->len, ==, 1);
	g_object_get(g_ptr_array_index(queued, 0), "to", &to, "related-type", &related, "related-id", &delivery_id,
		"private-text-body", &private_text, "private-html-body", &private_html,
		"private-unsubscribe-url", &unsubscribe, NULL);
	g_assert_cmpstr(to, ==, "reader+sequence@example.test");
	g_assert_nonnull(unsubscribe);
	g_assert_true(g_str_has_prefix(unsubscribe, "https://example.test/sequences/u/"));
	g_assert_nonnull(strstr(private_text, unsubscribe));
	g_assert_nonnull(strstr(private_html, unsubscribe));
	g_assert_cmpstr(related, ==, "sequence_delivery");
	g_assert_cmpint(delivery_id, >, 0);
	g_assert_cmpint(venture_sequence_service_run_due(service, 1, f->now, NULL, &error), ==, 0);
	g_assert_no_error(error);
	repeated = messages(f);
	g_assert_cmpuint(repeated->len, ==, 1);
	g_assert_cmpint(venture_entity_get_id(g_ptr_array_index(queued, 0)), ==,
		venture_entity_get_id(g_ptr_array_index(repeated, 0)));
	g_assert_cmpint(venture_mail_outbox_deliver_due(venture_context_get_mail_outbox(f->context), 1, 10, f->now, NULL, &error), ==, 1);
	g_assert_no_error(error);
	g_assert_cmpuint(venture_log_mailer_get_messages(f->mailer)->len, ==, 1);
	delivery = venture_database_get(f->db, VENTURE_TYPE_SEQUENCE_DELIVERY, delivery_id, &error);
	g_assert_no_error(error);
	{
		gint sent = 0;
		g_object_get(delivery, "state", &sent, "external-message-id", &state, NULL);
		g_assert_cmpint(sent, ==, 1);
		g_assert_nonnull(state);
		g_assert_cmpstr(state, !=, "");
	}
	{
		g_autoptr(VentureWebServer) server = NULL;
		g_autoptr(SoupSession) session = soup_session_new();
		g_autofree gchar *path = g_strdup_printf("/sequences/u/%s", strrchr(unsubscribe, '/') + 1);
		const gchar *base;
		f->directory = g_dir_make_tmp("venture-sequence-optout-XXXXXX", &error);
		g_assert_no_error(error);
		g_object_set(f->config, "state-dir", f->directory, "server-bind-address", "127.0.0.1",
			"server-port", (gint64)0, NULL);
		server = venture_web_server_new(f->context, &error);
		g_assert_no_error(error);
		g_assert_true(venture_web_server_start(server, &error));
		g_assert_no_error(error);
		base = venture_web_server_get_base_url(server);
		g_assert_cmpuint(web_request(session, base, "GET", path, NULL), ==, 200);
		g_assert_cmpuint(web_request(session, base, "POST", path, "List-Unsubscribe=One-Click"), ==, 200);
		g_assert_cmpuint(web_request(session, base, "POST", path, "List-Unsubscribe=One-Click"), ==, 200);
		g_assert_cmpuint(web_request(session, base, "POST", "/sequences/u/0000000000000000000000000000000000000000000000000000000000000000",
			"List-Unsubscribe=One-Click"), ==, 404);
		venture_web_server_stop(server);
	}
	{
		g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_SUPPRESSION);
		g_autoptr(VentureEntity) suppression = NULL;
		venture_query_set_organization(query, 1);
		venture_query_add_filter_string(query, "email", VENTURE_FILTER_OP_EQ,
			"reader+sequence@example.test", NULL);
		suppression = venture_database_find_one(f->db, query, &error);
		g_assert_no_error(error);
		g_assert_nonnull(suppression);
	}
}

static void test_missing_public_url(Fixture *f, gconstpointer unused)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) queued = NULL;
	(void)unused;
	g_object_set(venture_sequence_service_get(f->db), "base-url", "", NULL);
	g_assert_cmpint(venture_sequence_service_run_due(venture_sequence_service_get(f->db), 1,
		f->now, NULL, &error), ==, -1);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
	queued = messages(f);
	g_assert_cmpuint(queued->len, ==, 0);
}

static void reply(Fixture *f)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *directory = g_dir_make_tmp("venture-sequence-reply-XXXXXX", &error);
	g_autofree gchar *secret = g_uuid_string_random();
	g_autofree gchar *identity = g_uuid_string_random();
	g_autoptr(GBytes) key = g_bytes_new(secret, 32);
	g_autoptr(JsonObject) values = json_object_new();
	g_autoptr(VentureIntegrationConnection) binding = NULL;
	g_autoptr(VentureEntity) account = NULL;
	g_autoptr(VentureFakeImapClient) client = venture_fake_imap_client_new();
	g_autoptr(VentureMailSyncService) sync = venture_mail_sync_service_new(f->db, VENTURE_IMAP_CLIENT(client));
	g_autoptr(GPtrArray) queued = messages(f);
	g_autofree gchar *message_id = NULL, *raw = NULL;
	g_assert_no_error(error);
	g_object_get(g_ptr_array_index(queued, 0), "message-id", &message_id, NULL);
	g_object_set(f->config, "imap-allowed-endpoints", "imap.example.test:993", NULL);
	g_object_set(sync, "config", f->config, "attachment-root", directory, NULL);
	account = g_object_new(VENTURE_TYPE_MAIL_ACCOUNT, "organization-id", (gint64)1,
		"address", "sender@example.test", "imap-host", "imap.example.test", "imap-port", (gint64)993,
		"imap-tls", "tls", "username", "sender@example.test", "folders", "INBOX", "active", TRUE, NULL);
	save(f, account);
	g_assert_true(venture_integration_service_set_key(venture_integration_service_get(f->db), key, &error));
	json_object_set_string_member(values, "password", secret);
	binding = venture_connector_configure(f->db, f->config, account, values, 0, 0, NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(binding);
	raw = g_strdup_printf("From: reader+sequence@example.test\r\nTo: sender@example.test\r\n"
		"Message-ID: <%s@example.test>\r\nIn-Reply-To: <%s>\r\nSubject: Re: Requested information\r\n"
		"Content-Type: text/plain; charset=utf-8\r\n\r\nThank you, please stop the follow-up.\r\n", identity, message_id);
	venture_fake_imap_client_add_message(client, "INBOX", 1, raw);
	g_assert_cmpint(venture_mail_sync_service_sync(sync, account, NULL, &error), ==, 1);
	g_assert_no_error(error);
	venture_test_remove_tree(directory);
}

static void test_reply(Fixture *f, gconstpointer final_step)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GDateTime) later = g_date_time_add_hours(f->now, 2);
	g_autoptr(GDateTime) last = g_date_time_add_hours(f->now, 4);
	g_autoptr(VentureEntity) current = NULL;
	gint status = 0;
	VentureSequenceService *service = venture_sequence_service_get(f->db);
	VentureMailOutbox *outbox = venture_context_get_mail_outbox(f->context);
	g_assert_cmpint(venture_sequence_service_run_due(service, 1, f->now, NULL, &error), ==, 1);
	g_assert_no_error(error);
	g_assert_cmpint(venture_mail_outbox_deliver_due(outbox, 1, 10, f->now, NULL, &error), ==, 1);
	g_assert_no_error(error);
	if (final_step != NULL) {
		g_assert_cmpint(venture_sequence_service_run_due(service, 1, later, NULL, &error), ==, 1);
		g_assert_no_error(error);
	}
	reply(f);
	current = venture_database_get(f->db, VENTURE_TYPE_SEQUENCE_ENROLLMENT,
		venture_entity_get_id(f->enrollment), &error);
	g_assert_no_error(error);
	g_object_get(current, "status", &status, NULL);
	g_assert_cmpint(status, ==, 3);
	g_assert_cmpint(venture_sequence_service_run_due(service, 1, last, NULL, &error), ==, 0);
	g_assert_no_error(error);
	/* A cancelled claim may count as an attempt, but cannot reach transport. */
	g_assert_cmpint(venture_mail_outbox_deliver_due(outbox, 1, 10, last, NULL, &error), >=, 0);
	g_assert_no_error(error);
	g_assert_cmpuint(venture_log_mailer_get_messages(f->mailer)->len, ==, 1);
}

static void run(Fixture *f, gint expected)
{
	g_autoptr(GError) error = NULL;
	g_assert_cmpint(venture_sequence_service_run_due(venture_sequence_service_get(f->db), 1, f->now, NULL, &error), ==, expected);
	g_assert_no_error(error);
}

static void restart(Fixture *f)
{
	g_autoptr(GError) error = NULL;
	g_clear_object(&f->context);
	g_clear_object(&f->db);
	f->db = venture_database_new(f->uri, &error);
	g_assert_no_error(error);
	f->context = venture_context_new(f->config, f->db);
	g_assert_true(venture_database_migrate(f->db, venture_entity_registry_get_default(), &error));
	g_assert_no_error(error);
	venture_context_set_mailer(f->context, VENTURE_MAILER(f->mailer));
}

static void test_restart(Fixture *f, gconstpointer unused)
{
	g_autoptr(GPtrArray) before = NULL, after = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *first = NULL, *second = NULL;
	(void)unused;
	run(f, 1);
	before = messages(f);
	g_assert_cmpuint(before->len, ==, 1);
	g_object_get(g_ptr_array_index(before, 0), "message-id", &first, NULL);
	restart(f);
	run(f, 0);
	after = messages(f);
	g_assert_cmpuint(after->len, ==, 1);
	g_object_get(g_ptr_array_index(after, 0), "message-id", &second, NULL);
	g_assert_cmpstr(first, ==, second);
	g_assert_cmpint(venture_mail_outbox_deliver_due(venture_context_get_mail_outbox(f->context), 1, 10, f->now, NULL, &error), ==, 1);
	g_assert_no_error(error);
	restart(f);
	run(f, 0);
	g_assert_cmpint(venture_mail_outbox_deliver_due(venture_context_get_mail_outbox(f->context), 1, 10, f->now, NULL, &error), ==, 0);
	g_assert_no_error(error);
	g_assert_cmpuint(venture_log_mailer_get_messages(f->mailer)->len, ==, 1);
}

static void test_mail_disabled(Fixture *f, gconstpointer unused)
{
	g_autoptr(GPtrArray) queued = NULL;
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_SEQUENCE_DELIVERY);
	g_autoptr(VentureEntity) pending = NULL;
	g_autoptr(GError) error = NULL;
	(void)unused;
	venture_config_set_module_enabled(f->config, "marketing", FALSE);
	venture_config_set_module_enabled(f->config, "telephony", FALSE); /* requires marketing */
	venture_config_set_module_enabled(f->config, "recurring", FALSE);
	venture_config_set_module_enabled(f->config, "mail_sync", FALSE);
	venture_config_set_module_enabled(f->config, "dunning", FALSE);
	venture_config_set_module_enabled(f->config, "late_fees", FALSE);
	venture_config_set_module_enabled(f->config, "mail", FALSE);
	restart(f);
	run(f, 1);
	pending = venture_database_find_one(f->db, query, &error);
	g_assert_no_error(error);
	g_assert_nonnull(pending);
	venture_config_set_module_enabled(f->config, "mail", TRUE);
	restart(f);
	run(f, 0);
	queued = messages(f);
	g_assert_cmpuint(queued->len, ==, 1);
}

static void test_pause(Fixture *f, gconstpointer unused)
{
	g_autoptr(GError) error = NULL;
	VentureSequenceService *service = venture_sequence_service_get(f->db);
	VentureMailOutbox *outbox = venture_context_get_mail_outbox(f->context);
	(void)unused;
	run(f, 1);
	g_assert_true(venture_sequence_service_transition(service, 1, venture_entity_get_id(f->enrollment), "pause", "Pause", NULL, &error));
	g_assert_no_error(error);
	g_assert_cmpint(venture_mail_outbox_deliver_due(outbox, 1, 10, f->now, NULL, &error), ==, 0);
	g_assert_no_error(error);
	g_assert_cmpuint(venture_log_mailer_get_messages(f->mailer)->len, ==, 0);
	g_assert_true(venture_sequence_service_transition(service, 1, venture_entity_get_id(f->enrollment), "resume", "Resume", NULL, &error));
	g_assert_no_error(error);
	g_assert_cmpint(venture_mail_outbox_deliver_due(outbox, 1, 10, f->now, NULL, &error), ==, 1);
	g_assert_no_error(error);
	g_assert_cmpuint(venture_log_mailer_get_messages(f->mailer)->len, ==, 1);
}

static gboolean reply_at_transport(VentureMailOutbox *outbox, VentureMailMessage *message, GError **error, gpointer data)
{
	(void)outbox; (void)message; (void)error;
	reply(data);
	return FALSE;
}

static void test_final_gate(Fixture *f, gconstpointer unused)
{
	g_autoptr(GError) error = NULL;
	VentureMailOutbox *outbox = venture_context_get_mail_outbox(f->context);
	gulong handler;
	(void)unused;
	run(f, 1);
	handler = g_signal_connect(outbox, "before-send", G_CALLBACK(reply_at_transport), f);
	g_assert_cmpint(venture_mail_outbox_deliver_due(outbox, 1, 10, f->now, NULL, &error), ==, 1);
	g_assert_no_error(error);
	g_signal_handler_disconnect(outbox, handler);
	g_assert_cmpuint(venture_log_mailer_get_messages(f->mailer)->len, ==, 0);
}

static void test_projection_failure(Fixture *f, gconstpointer unused)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) queued = NULL;
	g_autoptr(VentureEntity) delivery = NULL;
	g_autofree gchar *status = NULL;
	gint64 id = 0;
	gint sent = 0;
	(void)unused;
	run(f, 1);
	g_assert_true(venture_database_execute(f->db,
		"CREATE TRIGGER reject_sequence_result BEFORE UPDATE ON sequence_deliveries WHEN NEW.state = 'sent' "
		"BEGIN SELECT RAISE(ABORT, 'result unavailable'); END", NULL, &error));
	g_assert_no_error(error);
	g_assert_cmpint(venture_mail_outbox_deliver_due(venture_context_get_mail_outbox(f->context), 1, 10, f->now, NULL, &error), ==, 1);
	g_assert_no_error(error);
	queued = messages(f);
	g_object_get(g_ptr_array_index(queued, 0), "state", &status, "related-id", &id, NULL);
	g_assert_cmpstr(status, ==, "sent");
	delivery = venture_database_get(f->db, VENTURE_TYPE_SEQUENCE_DELIVERY, id, &error);
	g_assert_no_error(error);
	g_object_get(delivery, "state", &sent, NULL);
	g_assert_cmpint(sent, ==, 0);
	g_clear_object(&delivery);
	g_assert_true(venture_database_execute(f->db, "DROP TRIGGER reject_sequence_result", NULL, &error));
	g_assert_no_error(error);
	restart(f);
	run(f, 0);
	delivery = venture_database_get(f->db, VENTURE_TYPE_SEQUENCE_DELIVERY, id, &error);
	g_assert_no_error(error);
	g_object_get(delivery, "state", &sent, NULL);
	g_assert_cmpint(sent, ==, 1);
	g_assert_cmpint(venture_mail_outbox_deliver_due(venture_context_get_mail_outbox(f->context), 1, 10, f->now, NULL, &error), ==, 0);
	g_assert_no_error(error);
	g_assert_cmpuint(venture_log_mailer_get_messages(f->mailer)->len, ==, 1);
}

static void test_atomic_enqueue(Fixture *f, gconstpointer unused)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_SEQUENCE_DELIVERY);
	g_autoptr(GPtrArray) deliveries = NULL;
	(void)unused;
	g_assert_true(venture_database_execute(f->db,
		"CREATE TRIGGER reject_sequence_mail BEFORE INSERT ON mail_messages "
		"BEGIN SELECT RAISE(ABORT, 'outbox unavailable'); END", NULL, &error));
	g_assert_no_error(error);
	g_assert_cmpint(venture_sequence_service_run_due(venture_sequence_service_get(f->db), 1, f->now, NULL, &error), ==, -1);
	g_assert_nonnull(error);
	g_clear_error(&error);
	deliveries = venture_database_find(f->db, query, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(deliveries->len, ==, 0);
	g_assert_true(venture_database_execute(f->db, "DROP TRIGGER reject_sequence_mail", NULL, &error));
	g_assert_no_error(error);
	run(f, 1);
}

static void test_forged_source(Fixture *f, gconstpointer unused)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureMailMessage) forged = g_object_new(VENTURE_TYPE_MAIL_MESSAGE,
		"organization-id", (gint64)1, "to", "reader@example.test", "subject", "Example",
		"text-body", "Example", "related-type", "sequence_delivery", "related-id", (gint64)1, NULL);
	g_autoptr(VentureMailMessage) queued = NULL;
	(void)unused;
	queued = venture_mail_outbox_enqueue(venture_context_get_mail_outbox(f->context), forged, NULL, &error);
	g_assert_null(queued);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
}

static void test_private_body(Fixture *f, gconstpointer unused)
{
	g_autoptr(VentureEntity) form = g_object_new(VENTURE_TYPE_FORM, "organization-id", (gint64)1,
		"name", "Survey", "state", VENTURE_FORM_LIVE, NULL);
	g_autoptr(VentureEntity) field = NULL, version = NULL, step = NULL;
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_SEQUENCE_STEP);
	g_autoptr(GPtrArray) queued = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) json = NULL;
	g_autofree gchar *private_body = NULL, *public_json = NULL;
	(void)unused;
	save(f, form);
	field = g_object_new(VENTURE_TYPE_FORM_FIELD, "organization-id", (gint64)1,
		"form-id", venture_entity_get_id(form), "key", "email", "label", "Email",
		"kind", VENTURE_FORM_FIELD_EMAIL, "contact-field", "email", NULL);
	save(f, field);
	version = venture_forms_publish(f->db, form, NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(version);
	venture_query_add_order(query, "position", VENTURE_SORT_ASCENDING, NULL);
	step = venture_database_find_one(f->db, query, &error);
	g_assert_no_error(error);
	g_object_set(step, "survey-form-id", venture_entity_get_id(form), NULL);
	save(f, step);
	g_object_set(venture_sequence_service_get(f->db), "base-url", "https://forms.example.test", NULL);
	run(f, 1);
	queued = messages(f);
	g_object_get(g_ptr_array_index(queued, 0), "private-html-body", &private_body, NULL);
	g_assert_nonnull(strstr(private_body, "personal="));
	json = venture_serializable_to_json(VENTURE_SERIALIZABLE(g_ptr_array_index(queued, 0)), FALSE);
	public_json = json_to_string(json, FALSE);
	g_assert_null(strstr(public_json, "personal="));
}

/* A document with @contents under @root, filed in @organization. */
static gint64 attachable(Fixture *f, const gchar *root, gint64 organization, const gchar *name, const gchar *contents)
{
	g_autoptr(VentureDocument) document = venture_document_new();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = g_build_filename(root, name, NULL);
	g_assert_true(g_file_set_contents(path, contents, -1, &error));
	g_assert_no_error(error);
	g_object_set(document, "organization-id", organization, "title", name, "path", path,
		"mime-type", "image/png", NULL);
	g_assert_true(venture_document_service_save_attachment(venture_document_service_get(f->db),
		VENTURE_ENTITY(document), root, NULL, &error));
	g_assert_no_error(error);
	return venture_entity_get_id(VENTURE_ENTITY(document));
}

/*
 * VENTURE #657: a first-touch email sends one image -- a before/after
 * mockup made for that prospect -- instead of a link. A step had a subject
 * and a body and nothing else, so that email went out without it or
 * outside the sequence. A step now carries documents, an enrollment carries
 * the prospect's own, and the outbox is handed both, step's first, once
 * each; the delivery keeps what went.
 */
static void test_attachments(Fixture *f, gconstpointer unused)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_SEQUENCE_STEP);
	g_autoptr(VentureEntity) step = NULL;
	g_autoptr(VentureEntity) delivery = NULL;
	g_autoptr(GPtrArray) queued = NULL;
	g_autoptr(VentureOrganization) other = venture_organization_new();
	g_autofree gchar *root = NULL, *step_refs = NULL, *own_refs = NULL, *expected = NULL;
	g_autofree gchar *sent = NULL, *kept = NULL;
	GString *many = g_string_new("[");
	gint64 brochure, mockup, theirs, delivery_id = 0;
	guint i;
	(void)unused;

	root = g_dir_make_tmp("venture-sequence-attach-XXXXXX", &error);
	g_assert_no_error(error);
	g_object_set(venture_context_get_mail_outbox(f->context), "attachment-root", root, NULL);
	brochure = attachable(f, root, 1, "brochure.png", "brochure bytes");
	mockup = attachable(f, root, 1, "mockup.png", "mockup bytes");
	g_object_set(other, "name", "Other", "slug", "other", NULL);
	save(f, VENTURE_ENTITY(other));
	theirs = attachable(f, root, venture_entity_get_id(VENTURE_ENTITY(other)), "theirs.png", "not ours");

	venture_query_add_order(query, "position", VENTURE_SORT_ASCENDING, NULL);
	step = venture_database_find_one(f->db, query, &error);
	g_assert_no_error(error);

	/* Refused when written: another organization's document, something
	 * that is not a document, and more than ten. */
	step_refs = g_strdup_printf("[{\"type\":\"document\",\"id\":%" G_GINT64_FORMAT "}]", theirs);
	g_object_set(step, "attachments", step_refs, NULL);
	g_assert_false(venture_database_save(f->db, step, NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
	g_clear_error(&error);
	g_clear_object(&step);
	step = venture_database_find_one(f->db, query, &error);
	g_object_set(step, "attachments", "[{\"type\":\"inline\",\"name\":\"x\",\"data\":\"eA==\"}]", NULL);
	g_assert_false(venture_database_save(f->db, step, NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
	g_clear_error(&error);
	for (i = 0; i < 11; i++) {
		g_autofree gchar *name = g_strdup_printf("page-%u.png", i);
		g_string_append_printf(many, "%s{\"type\":\"document\",\"id\":%" G_GINT64_FORMAT "}", i ? "," : "",
			attachable(f, root, 1, name, "page"));
	}
	g_string_append_c(many, ']');
	g_clear_object(&step);
	step = venture_database_find_one(f->db, query, &error);
	g_object_set(step, "attachments", many->str, NULL);
	g_assert_false(venture_database_save(f->db, step, NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
	g_clear_error(&error);
	g_string_free(many, TRUE);

	/* The step's brochure, and this prospect's mockup (and the brochure
	 * again, which goes once). */
	g_clear_object(&step);
	step = venture_database_find_one(f->db, query, &error);
	g_clear_pointer(&step_refs, g_free);
	step_refs = g_strdup_printf("[{\"type\":\"document\",\"id\":%" G_GINT64_FORMAT "}]", brochure);
	g_object_set(step, "attachments", step_refs, NULL);
	save(f, step);
	own_refs = g_strdup_printf("[{\"type\":\"document\",\"id\":%" G_GINT64_FORMAT "},{\"type\":\"document\",\"id\":%" G_GINT64_FORMAT "}]",
		mockup, brochure);
	/* The attachments are the one thing a person may change on an
	 * enrollment; with anything else beside them it is still refused. */
	g_object_set(f->enrollment, "attachments", own_refs, "enrollment-reason", "rewritten", NULL);
	g_assert_false(venture_database_save(f->db, f->enrollment, NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
	g_clear_error(&error);
	{
		gint64 enrollment_id = venture_entity_get_id(f->enrollment);
		g_clear_object(&f->enrollment);
		f->enrollment = venture_database_get(f->db, VENTURE_TYPE_SEQUENCE_ENROLLMENT, enrollment_id, &error);
	}
	g_assert_no_error(error);
	g_object_set(f->enrollment, "attachments", own_refs, NULL);
	save(f, f->enrollment);

	run(f, 1);
	queued = messages(f);
	g_assert_cmpuint(queued->len, ==, 1);
	g_object_get(g_ptr_array_index(queued, 0), "attachments", &sent, "related-id", &delivery_id, NULL);
	expected = g_strdup_printf("[{\"type\":\"document\",\"id\":%" G_GINT64_FORMAT "},{\"type\":\"document\",\"id\":%" G_GINT64_FORMAT "}]",
		brochure, mockup);
	g_assert_cmpstr(sent, ==, expected);
	delivery = venture_database_get(f->db, VENTURE_TYPE_SEQUENCE_DELIVERY, delivery_id, &error);
	g_assert_no_error(error);
	g_object_get(delivery, "attachments", &kept, NULL);
	g_assert_cmpstr(kept, ==, expected);

	/* It goes: the outbox read both documents when it queued them. */
	g_assert_cmpint(venture_mail_outbox_deliver_due(venture_context_get_mail_outbox(f->context), 1, 10, f->now, NULL, &error), ==, 1);
	g_assert_no_error(error);
	venture_test_remove_tree(root);
}

/* The newest delivery of @enrollment. */
static VentureEntity *delivery_of(Fixture *f, VentureEntity *enrollment)
{
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_SEQUENCE_DELIVERY);
	g_autoptr(GError) error = NULL;
	VentureEntity *found;
	venture_query_add_filter_int(query, "enrollment-id", VENTURE_FILTER_OP_EQ, venture_entity_get_id(enrollment), NULL);
	venture_query_add_order(query, "id", VENTURE_SORT_DESCENDING, NULL);
	found = venture_database_find_one(f->db, query, &error);
	g_assert_no_error(error);
	return found;
}

/* A second reader in the same sequence, after the fixture's. */
static VentureEntity *second_reader(Fixture *f)
{
	g_autoptr(VentureEntity) contact = g_object_new(VENTURE_TYPE_CONTACT, "organization-id", (gint64)1,
		"name", "Second Reader", "email", "second@example.test", NULL);
	VentureEntity *enrollment;
	save(f, contact);
	enrollment = g_object_new(VENTURE_TYPE_SEQUENCE_ENROLLMENT, "organization-id", (gint64)1,
		"sequence-id", venture_entity_get_id(f->sequence), "contact-id", venture_entity_get_id(contact),
		"enrolled-at", f->now, "enrollment-reason", "Requested information", NULL);
	save(f, enrollment);
	return enrollment;
}

/* Gives the fixture's enrollment a document whose file is then lost.
 * Returns the attachment directory. */
static gchar *lose_attachment(Fixture *f)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *refs = NULL, *path = NULL;
	gchar *root = g_dir_make_tmp("venture-sequence-lost-XXXXXX", &error);
	g_assert_no_error(error);
	g_object_set(venture_context_get_mail_outbox(f->context), "attachment-root", root, NULL);
	refs = g_strdup_printf("[{\"type\":\"document\",\"id\":%" G_GINT64_FORMAT "}]", attachable(f, root, 1, "mockup.png", "mockup"));
	g_object_set(f->enrollment, "attachments", refs, NULL);
	save(f, f->enrollment);
	path = g_build_filename(root, "mockup.png", NULL);
	g_assert_cmpint(g_remove(path), ==, 0);
	return root;
}

/* One enrollment whose document cannot be attached stopped the sweep for
 * the whole organization, at every sweep, and nothing said which one. */
static void test_unsendable_attachment(Fixture *f, gconstpointer unused)
{
	g_autoptr(VentureEntity) second = second_reader(f);
	g_autofree gchar *root = lose_attachment(f), *to = NULL, *why = NULL, *reason = NULL;
	g_autoptr(GPtrArray) queued = NULL;
	g_autoptr(VentureEntity) delivery = NULL, enrollment = NULL;
	g_autoptr(GError) error = NULL;
	gint state = 0, status = 0;
	(void)unused;
	run(f, 2);
	queued = messages(f);
	g_assert_cmpuint(queued->len, ==, 1);
	g_object_get(g_ptr_array_index(queued, 0), "to", &to, NULL);
	g_assert_cmpstr(to, ==, "second@example.test");
	delivery = delivery_of(f, f->enrollment);
	g_assert_nonnull(delivery);
	g_object_get(delivery, "state", &state, "error", &why, NULL);
	g_assert_cmpint(state, ==, 2);
	g_assert_nonnull(strstr(why, "Attachment"));
	enrollment = venture_database_get(f->db, VENTURE_TYPE_SEQUENCE_ENROLLMENT, venture_entity_get_id(f->enrollment), &error);
	g_assert_no_error(error);
	g_object_get(enrollment, "status", &status, "exit-reason", &reason, NULL);
	g_assert_cmpint(status, ==, 4);
	g_assert_cmpstr(reason, ==, "step_failed");
	/* Recorded once: the next sweep does not try it again. */
	run(f, 0);
	venture_test_remove_tree(root);
}

/* With the attachment directory itself gone, nobody's sequence ends. */
static void test_attachment_storage_missing(Fixture *f, gconstpointer unused)
{
	g_autoptr(VentureEntity) second = second_reader(f);
	g_autofree gchar *root = lose_attachment(f);
	g_autoptr(GPtrArray) queued = NULL;
	g_autoptr(VentureEntity) delivery = NULL;
	g_autoptr(GError) error = NULL;
	(void)unused;
	venture_test_remove_tree(root);
	g_assert_cmpint(venture_sequence_service_run_due(venture_sequence_service_get(f->db), 1, f->now, NULL, &error), ==, -1);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
	queued = messages(f);
	g_assert_cmpuint(queued->len, ==, 1);
	delivery = delivery_of(f, f->enrollment);
	g_assert_null(delivery);
}

/* The same for deliveries kept while the mail module was off. */
static void test_unsendable_retained(Fixture *f, gconstpointer unused)
{
	g_autoptr(VentureEntity) second = second_reader(f), delivery = NULL;
	g_autofree gchar *root = lose_attachment(f), *to = NULL, *why = NULL;
	g_autoptr(GPtrArray) queued = NULL;
	gint state = 0;
	(void)unused;
	venture_config_set_module_enabled(f->config, "marketing", FALSE);
	venture_config_set_module_enabled(f->config, "telephony", FALSE); /* requires marketing */
	venture_config_set_module_enabled(f->config, "recurring", FALSE);
	venture_config_set_module_enabled(f->config, "mail_sync", FALSE);
	venture_config_set_module_enabled(f->config, "dunning", FALSE);
	venture_config_set_module_enabled(f->config, "late_fees", FALSE);
	venture_config_set_module_enabled(f->config, "mail", FALSE);
	restart(f);
	run(f, 2);
	venture_config_set_module_enabled(f->config, "mail", TRUE);
	restart(f);
	g_object_set(venture_context_get_mail_outbox(f->context), "attachment-root", root, NULL);
	run(f, 0);
	queued = messages(f);
	g_assert_cmpuint(queued->len, ==, 1);
	g_object_get(g_ptr_array_index(queued, 0), "to", &to, NULL);
	g_assert_cmpstr(to, ==, "second@example.test");
	delivery = delivery_of(f, f->enrollment);
	g_object_get(delivery, "state", &state, "error", &why, NULL);
	g_assert_cmpint(state, ==, 2);
	g_assert_nonnull(strstr(why, "Attachment"));
	venture_test_remove_tree(root);
}

/* A plain-text step is mailed with an HTML part as well, which showed the
 * whole message as one paragraph. */
static void test_plain_line_breaks(Fixture *f, gconstpointer unused)
{
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_SEQUENCE_STEP);
	g_autoptr(VentureEntity) step = NULL;
	g_autoptr(GPtrArray) queued = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *html = NULL, *text = NULL;
	(void)unused;
	venture_query_add_order(query, "position", VENTURE_SORT_ASCENDING, NULL);
	step = venture_database_find_one(f->db, query, &error);
	g_assert_no_error(error);
	g_object_set(step, "body", "Hello,\n\nTea & cake at 5 > 4.\nAda", NULL);
	save(f, step);
	run(f, 1);
	queued = messages(f);
	g_object_get(g_ptr_array_index(queued, 0), "private-html-body", &html, "private-text-body", &text, NULL);
	g_assert_nonnull(html);
	g_assert_nonnull(strstr(html, "Hello,<br>\n<br>\nTea &amp; cake at 5 &gt; 4.<br>\nAda"));
	g_assert_nonnull(strstr(text, "Hello,\n\nTea & cake at 5 > 4.\nAda"));
}

int main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_test_add("/sequence-mail/attachments", Fixture, NULL, setup, test_attachments, teardown);
	g_test_add("/sequence-mail/unsendable-attachment", Fixture, NULL, setup, test_unsendable_attachment, teardown);
	g_test_add("/sequence-mail/attachment-storage-missing", Fixture, NULL, setup, test_attachment_storage_missing, teardown);
	g_test_add("/sequence-mail/unsendable-retained", Fixture, GINT_TO_POINTER(2), setup, test_unsendable_retained, teardown);
	g_test_add("/sequence-mail/plain-line-breaks", Fixture, NULL, setup, test_plain_line_breaks, teardown);
	g_test_add("/sequence-mail/outbox", Fixture, NULL, setup, test_outbox, teardown);
	g_test_add("/sequence-mail/unsubscribe-trailing-slash", Fixture, NULL, setup, test_unsubscribe_trailing_slash, teardown);
	g_test_add("/sequence-mail/missing-public-url", Fixture, NULL, setup, test_missing_public_url, teardown);
	g_test_add("/sequence-mail/inbound-reply", Fixture, NULL, setup, test_reply, teardown);
	g_test_add("/sequence-mail/reply-before-final-send", Fixture, GINT_TO_POINTER(1), setup, test_reply, teardown);
	g_test_add("/sequence-mail/restart", Fixture, GINT_TO_POINTER(2), setup, test_restart, teardown);
	g_test_add("/sequence-mail/enable-mail", Fixture, GINT_TO_POINTER(2), setup, test_mail_disabled, teardown);
	g_test_add("/sequence-mail/pause", Fixture, NULL, setup, test_pause, teardown);
	g_test_add("/sequence-mail/final-gate", Fixture, NULL, setup, test_final_gate, teardown);
	g_test_add("/sequence-mail/retained-acceptance", Fixture, GINT_TO_POINTER(2), setup, test_projection_failure, teardown);
	g_test_add("/sequence-mail/atomic-enqueue", Fixture, NULL, setup, test_atomic_enqueue, teardown);
	g_test_add("/sequence-mail/forged-source", Fixture, NULL, setup, test_forged_source, teardown);
	g_test_add("/sequence-mail/private-body", Fixture, NULL, setup, test_private_body, teardown);
	return g_test_run();
}
