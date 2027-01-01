/*
 * test-documents.c - One guided page to add invoice/quote lines, tax and send.
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <venture.h>
#include <string.h>
#include <libsoup/soup.h>
#include "venture-test-util.h"
#include "venture-test-ready-database.h"

typedef struct
{
	VentureDatabase *db;
	VentureConfig *config;
	VentureContext *context;
	gint64 org;
	gint64 company;
} Fixture;

static void
save(Fixture *f, VentureEntity *record)
{
	g_autoptr(GError) error = NULL;
	g_assert_true(venture_database_save(f->db, record, NULL, &error));
	g_assert_no_error(error);
}

static void
setup(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureCompany) company = NULL;
	(void)data;
	f->config = venture_config_new();
	f->db = venture_database_new("sqlite://:memory:", &error);
	g_assert_no_error(error);
	g_assert_true(venture_test_database_make_ready(f->db, &error));
	g_assert_no_error(error);
	f->context = venture_context_new(f->config, f->db);
	f->org = venture_context_get_default_organization_id(f->context);
	company = venture_company_new();
	g_object_set(company, "name", "Buyer", NULL);
	venture_entity_set_organization_id(VENTURE_ENTITY(company), f->org);
	save(f, VENTURE_ENTITY(company));
	f->company = venture_entity_get_id(VENTURE_ENTITY(company));
}

static void
teardown(Fixture *f, gconstpointer data)
{
	(void)data;
	g_clear_object(&f->context);
	g_clear_object(&f->db);
	g_clear_object(&f->config);
}

static void
actor_init(VentureActor *actor)
{
	actor->kind = VENTURE_ACTOR_KIND_USER;
	actor->name = "clerk";
	actor->prompt = NULL;
	actor->request_id = NULL;
	actor->approved_by = NULL;
}

static JsonObject *
invoice_spec(Fixture *f, gboolean send)
{
	g_autoptr(JsonBuilder) builder = json_builder_new();
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "company_id");
	json_builder_add_int_value(builder, f->company);
	json_builder_set_member_name(builder, "terms");
	json_builder_add_string_value(builder, "Net 30");
	json_builder_set_member_name(builder, "due_days");
	json_builder_add_int_value(builder, 30);
	json_builder_set_member_name(builder, "send");
	json_builder_add_boolean_value(builder, send);
	json_builder_set_member_name(builder, "lines");
	json_builder_begin_array(builder);
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "description");
	json_builder_add_string_value(builder, "Hours");
	json_builder_set_member_name(builder, "quantity");
	json_builder_add_double_value(builder, 1.5);
	json_builder_set_member_name(builder, "unit_price");
	json_builder_add_string_value(builder, "100 USD");
	json_builder_set_member_name(builder, "discount_percent");
	json_builder_add_int_value(builder, 10);
	json_builder_set_member_name(builder, "tax_percent");
	json_builder_add_int_value(builder, 5);
	json_builder_end_object(builder);
	json_builder_end_array(builder);
	json_builder_end_object(builder);
	return json_object_ref(json_node_get_object(json_builder_get_root(builder)));
}

static void
test_compose_invoice_and_send(Fixture *f, gconstpointer data)
{
	g_autoptr(JsonObject) spec = invoice_spec(f, TRUE);
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(GPtrArray) lines = NULL;
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(VentureMoney) amount = NULL;
	VentureActor actor;
	gint status;
	(void)data;
	actor_init(&actor);
	invoice = venture_document_service_compose_invoice(venture_document_service_get(f->db),
		f->org, spec, &actor, &error);
	g_assert_no_error(error);
	g_assert_nonnull(invoice);
	/* Canonical approval dates belong to a detached request, not caller JSON. */
	g_assert_false(json_object_has_member(spec, "issued_at"));
	g_assert_false(json_object_has_member(spec, "due_at"));
	g_object_get(invoice, "status", &status, NULL);
	g_assert_cmpint(status, ==, VENTURE_INVOICE_STATUS_SENT);
	query = venture_query_new(VENTURE_TYPE_INVOICE_LINE);
	venture_query_add_filter_int(query, "invoice-id", VENTURE_FILTER_OP_EQ,
		venture_entity_get_id(invoice), NULL);
	lines = venture_database_find(f->db, query, &error);
	g_assert_cmpuint(lines->len, ==, 1);
	amount = venture_invoice_line_get_amount(g_ptr_array_index(lines, 0), &error);
	g_assert_no_error(error);
	/* 1.5 * 100.00, 10% discount, 5% tax: 150 - 15 = 135 + 6.75 = 141.75 */
	g_assert_cmpint(venture_money_get_amount(amount), ==, 14175);
}

/* Configured fiscal periods must accept an ordinary draft: its invoice
 * date is a calendar date before the first save, not only after sending. */
static void
test_compose_invoice_dates(Fixture *f, gconstpointer data)
{
	g_autoptr(GDateTime) today = venture_settlement_service_today(venture_settlement_service_get(f->db));
	g_autoptr(GDateTime) start = g_date_time_new_utc(g_date_time_get_year(today), 1, 1, 0, 0, 0);
	g_autoptr(GDateTime) end = g_date_time_add_years(start, 1);
	g_autoptr(VentureEntity) year = g_object_new(VENTURE_TYPE_FISCAL_YEAR,
		"name", "Current year", "organization-id", f->org,
		"start-at", start, "end-at", end, "period-length", 1, NULL);
	g_autoptr(JsonObject) spec = invoice_spec(f, FALSE);
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(GDateTime) issued = NULL, due = NULL, expected_due = g_date_time_add_days(today, 30);
	g_autoptr(GError) error = NULL;
	/* 15 January is still ahead of the business date for the first two
	 * weeks of the year, and issuance refuses a future date. The first
	 * of that year is today or earlier. A due date may be later. */
	g_autofree gchar *issued_text = g_date_time_format(start, "%Y-%m-%d");
	g_autofree gchar *due_text = g_date_time_format(start, "%Y-02-15");
	g_autofree gchar *outside = g_strdup_printf("%d-12-31", g_date_time_get_year(today) - 1);

	(void)data;
	save(f, year);
	invoice = venture_document_service_compose_invoice(venture_document_service_get(f->db), f->org, spec, NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(invoice);
	g_object_get(invoice, "issued-at", &issued, "due-at", &due, NULL);
	g_assert_true(g_date_time_equal(issued, today));
	g_assert_true(g_date_time_equal(due, expected_due));
	g_clear_object(&invoice);
	g_clear_pointer(&issued, g_date_time_unref);
	g_clear_pointer(&due, g_date_time_unref);
	json_object_set_string_member(spec, "issued_at", issued_text);
	json_object_set_string_member(spec, "due_at", due_text);
	json_object_set_boolean_member(spec, "send", TRUE);
	invoice = venture_document_service_compose_invoice(venture_document_service_get(f->db), f->org, spec, NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(invoice);
	g_object_get(invoice, "issued-at", &issued, "due-at", &due, NULL);
	{
		g_autofree gchar *actual_issued = venture_time_to_date_string(issued, NULL);
		g_autofree gchar *actual_due = venture_time_to_date_string(due, NULL);
		g_assert_cmpstr(actual_issued, ==, issued_text);
		g_assert_cmpstr(actual_due, ==, due_text);
	}
	g_clear_object(&invoice);
	json_object_set_string_member(spec, "due_at", "not a date");
	invoice = venture_document_service_compose_invoice(venture_document_service_get(f->db), f->org, spec, NULL, &error);
	g_assert_null(invoice);
	g_assert_nonnull(error);
	g_clear_error(&error);
	json_object_set_string_member(spec, "due_at", "2026-02-30");
	invoice = venture_document_service_compose_invoice(venture_document_service_get(f->db), f->org, spec, NULL, &error);
	g_assert_null(invoice);
	g_assert_nonnull(error);
	g_clear_error(&error);
	json_object_set_int_member(spec, "due_at", 7);
	invoice = venture_document_service_compose_invoice(venture_document_service_get(f->db), f->org, spec, NULL, &error);
	g_assert_null(invoice);
	g_assert_nonnull(error);
	g_clear_error(&error);
	json_object_remove_member(spec, "due_at");
	json_object_set_int_member(spec, "due_days", G_MAXINT64);
	invoice = venture_document_service_compose_invoice(venture_document_service_get(f->db), f->org, spec, NULL, &error);
	g_assert_null(invoice);
	g_assert_nonnull(error);
	g_clear_error(&error);
	json_object_set_int_member(spec, "due_days", 0);
	invoice = venture_document_service_compose_invoice(venture_document_service_get(f->db), f->org, spec, NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(invoice);
	g_clear_pointer(&due, g_date_time_unref);
	g_object_get(invoice, "due-at", &due, NULL);
	g_assert_null(due);
	g_clear_object(&invoice);
	json_object_set_string_member(spec, "due_at", issued_text);
	json_object_set_string_member(spec, "issued_at", due_text);
	invoice = venture_document_service_compose_invoice(venture_document_service_get(f->db), f->org, spec, NULL, &error);
	g_assert_null(invoice);
	g_assert_nonnull(error);
	g_clear_error(&error);
	json_object_remove_member(spec, "due_at");
	json_object_set_string_member(spec, "issued_at", outside);
	invoice = venture_document_service_compose_invoice(venture_document_service_get(f->db), f->org, spec, NULL, &error);
	g_assert_null(invoice);
	g_assert_nonnull(error);
}

static void
test_compose_quote_and_send(Fixture *f, gconstpointer data)
{
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autoptr(JsonObject) spec = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) quote = NULL;
	g_autoptr(VentureMoney) total = NULL;
	VentureActor actor;
	gint status;
	(void)data;
	actor_init(&actor);
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "company_id");
	json_builder_add_int_value(builder, f->company);
	json_builder_set_member_name(builder, "currency");
	json_builder_add_string_value(builder, "USD");
	json_builder_set_member_name(builder, "send");
	json_builder_add_boolean_value(builder, TRUE);
	json_builder_set_member_name(builder, "lines");
	json_builder_begin_array(builder);
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "description");
	json_builder_add_string_value(builder, "Work");
	json_builder_set_member_name(builder, "quantity");
	json_builder_add_int_value(builder, 2);
	json_builder_set_member_name(builder, "unit_price");
	json_builder_add_string_value(builder, "50 USD");
	json_builder_set_member_name(builder, "tax_percent");
	json_builder_add_int_value(builder, 10);
	json_builder_end_object(builder);
	json_builder_end_array(builder);
	json_builder_end_object(builder);
	spec = json_object_ref(json_node_get_object(json_builder_get_root(builder)));
	quote = venture_document_service_compose_quote(venture_document_service_get(f->db),
		f->org, spec, &actor, &error);
	g_assert_no_error(error);
	g_assert_nonnull(quote);
	g_object_get(quote, "status", &status, "total", &total, NULL);
	g_assert_cmpint(status, ==, VENTURE_QUOTE_SENT);
	g_assert_cmpint(venture_money_get_amount(total), ==, 11000);
}

static guint
count_documents(Fixture *f, GType type)
{
	g_autoptr(VentureQuery) query = venture_query_new(type);
	return (guint)venture_database_count(f->db, query, NULL);
}

static void
test_invalid_compose(Fixture *f, gconstpointer data)
{
	static const gchar *const payloads[] = {
		"{\"lines\":[null]}",
		"{\"lines\":[7]}",
		"{\"lines\":[{\"description\":\"Work\",\"quantity\":[],\"unit_price\":\"1 USD\"}]}",
		"{\"lines\":[{\"description\":\"Work\",\"quantity\":1,\"unit_price\":\"invalid\"}]}"
	};
	guint i;
	(void)data;
	/* Invalid request bodies must return an error, not trigger a GLib critical or leave headers. */
	for (i = 0; i < G_N_ELEMENTS(payloads); i++)
	{
		g_autoptr(JsonParser) parser = json_parser_new();
		g_autoptr(GError) error = NULL;
		g_autoptr(VentureEntity) invoice = NULL;
		g_autoptr(VentureEntity) quote = NULL;
		JsonObject *spec;
		g_assert_true(json_parser_load_from_data(parser, payloads[i], -1, &error));
		spec = json_node_get_object(json_parser_get_root(parser));
		json_object_set_int_member(spec, "company_id", f->company);
		invoice = venture_document_service_compose_invoice(venture_document_service_get(f->db),
			f->org, spec, NULL, &error);
		g_assert_null(invoice);
		g_assert_nonnull(error);
		g_clear_error(&error);
		quote = venture_document_service_compose_quote(venture_document_service_get(f->db),
			f->org, spec, NULL, &error);
		g_assert_null(quote);
		g_assert_nonnull(error);
		g_assert_cmpuint(count_documents(f, VENTURE_TYPE_INVOICE), ==, 0);
		g_assert_cmpuint(count_documents(f, VENTURE_TYPE_QUOTE), ==, 0);
	}
}

static void
test_fractional_quote_refused(Fixture *f, gconstpointer data)
{
	g_autoptr(JsonObject) spec = invoice_spec(f, FALSE);
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) quote = NULL;
	(void)data;
	/* Whole-unit quote quantities must not silently truncate 1.5 hours to one. */
	quote = venture_document_service_compose_quote(venture_document_service_get(f->db),
		f->org, spec, NULL, &error);
	g_assert_null(quote);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
	g_assert_cmpuint(count_documents(f, VENTURE_TYPE_QUOTE), ==, 0);
}

typedef struct
{
	gboolean done;
	GBytes *bytes;
	GError *error;
} DocumentResponse;

static void
document_response_done(GObject *source, GAsyncResult *result, gpointer data)
{
	DocumentResponse *response = data;
	response->bytes = soup_session_send_and_read_finish(SOUP_SESSION(source), result, &response->error);
	response->done = TRUE;
}

static guint
http_request_full(VentureWebServer *server, const gchar *method, const gchar *path,
	const gchar *body, const gchar *cookie, gchar **set_cookie, gchar **out)
{
	g_autoptr(SoupSession) session = soup_session_new_with_options("timeout", 15, NULL);
	g_autoptr(SoupMessage) message = NULL;
	g_autofree gchar *url = g_strconcat(venture_web_server_get_base_url(server), path, NULL);
	DocumentResponse response;
	memset(&response, 0, sizeof(response));
	message = soup_message_new(method, url);
	soup_message_set_flags(message, SOUP_MESSAGE_NO_REDIRECT);
	if (cookie != NULL)
		soup_message_headers_replace(soup_message_get_request_headers(message), "Cookie", cookie);
	if (body != NULL)
	{
		g_autoptr(GBytes) payload = g_bytes_new(body, strlen(body));
		soup_message_set_request_body_from_bytes(message,
			(g_str_has_prefix(body, "compose-form=") || g_str_has_prefix(body, "username=")) ? "application/x-www-form-urlencoded" : "application/json", payload);
	}
	/* The server shares this context, so a blocking client would deadlock the fixture. */
	soup_session_send_and_read_async(session, message, G_PRIORITY_DEFAULT, NULL, document_response_done, &response);
	while (!response.done)
		g_main_context_iteration(NULL, TRUE);
	g_assert_no_error(response.error);
	if (out && response.bytes)
		*out = g_strndup(g_bytes_get_data(response.bytes, NULL), g_bytes_get_size(response.bytes));
	g_clear_pointer(&response.bytes, g_bytes_unref);
	if (set_cookie != NULL)
		*set_cookie = g_strdup(soup_message_headers_get_one(soup_message_get_response_headers(message), "Set-Cookie"));
	return soup_message_get_status(message);
}

static guint
http_request(VentureWebServer *server, const gchar *method, const gchar *path,
	const gchar *body, gchar **out)
{
	return http_request_full(server, method, path, body, NULL, NULL, out);
}

/* Browser issuance must propose approval before opening the document's
 * transaction, and remembered tax treatment belongs to the approved write. */
static void
test_http_compose_approval(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureWebServer) server = NULL;
	g_autoptr(VentureAccountingApprovalRule) rule = venture_accounting_approval_rule_new();
	g_autoptr(VentureEntity) company = NULL;
	g_autofree gchar *dir = g_dir_make_tmp("venture-document-approval-XXXXXX", NULL);
	g_autofree gchar *alice = NULL, *bob = NULL, *body = NULL, *reply = NULL;
	g_autofree gchar *reason = NULL, *certificate = NULL;
	guint16 port = 0;
	gboolean exempt = FALSE;
	gboolean remember = data == NULL;
	guint i;
	const gchar *names[] = { "alice", "bob" };

	(void)data;
	g_assert_no_error(error);
	for (i = 0; i < G_N_ELEMENTS(names); i++)
	{
		g_autoptr(VentureUser) user = venture_user_new();
		g_object_set(user, "username", names[i], "role", VENTURE_USER_ROLE_OWNER, "active", TRUE, NULL);
		g_assert_true(venture_user_set_password(user, "correct-horse-battery", 100000, &error));
		save(f, VENTURE_ENTITY(user));
	}
	g_object_set(rule, "organization-id", f->org, "action", "post", "require-second-actor", TRUE, NULL);
	save(f, VENTURE_ENTITY(rule));
	g_object_set(f->config, "state-dir", dir, "server-bind-address", "127.0.0.1",
		"server-port", (gint64)port, "security-require-auth", TRUE, NULL);
	server = venture_web_server_new(f->context, &error);
	g_assert_true(venture_web_server_start(server, &error));
	port = venture_web_server_get_port(server);
	g_assert_cmpuint(http_request_full(server, "POST", "/login", "username=alice&password=correct-horse-battery",
		NULL, &alice, NULL), ==, 302);
	g_assert_nonnull(alice);
	g_assert_cmpuint(http_request_full(server, "POST", "/login", "username=bob&password=correct-horse-battery",
		NULL, &bob, NULL), ==, 302);
	g_assert_nonnull(bob);
	body = g_strdup_printf("compose-form=1&company-id=%" G_GINT64_FORMAT "%s"
		"&line-0-description=Work&line-0-quantity=1&line-0-unit-price=100+USD&send=1", f->company,
		remember ? "&tax-exempt=1&exempt-kind=Government&exempt-number=CERT-42&exempt-remember=1" : "");
	g_assert_cmpuint(http_request_full(server, "POST", "/invoices/compose", body, alice, NULL, &reply), ==, 403);
	g_assert_nonnull(strstr(reply, "second account"));
	g_assert_cmpuint(count_documents(f, VENTURE_TYPE_INVOICE), ==, 0);
	company = venture_database_get(f->db, VENTURE_TYPE_COMPANY, f->company, NULL);
	g_object_get(company, "tax-exempt", &exempt, NULL);
	g_assert_false(exempt);
	g_clear_pointer(&reply, g_free);
	{
		guint status = http_request_full(server, "POST", "/invoices/compose", body, bob, NULL, &reply);
		if (status != 302)
			g_test_message("Second actor: %s", reply);
		g_assert_cmpuint(status, ==, 302);
	}
	g_assert_cmpuint(count_documents(f, VENTURE_TYPE_INVOICE), ==, 1);
	g_clear_object(&company);
	company = venture_database_get(f->db, VENTURE_TYPE_COMPANY, f->company, NULL);
	g_object_get(company, "tax-exempt", &exempt, "tax-exempt-reason", &reason,
		"tax-exemption-number", &certificate, NULL);
	g_assert_cmpint(exempt, ==, remember);
	if (remember)
	{
		g_assert_cmpstr(reason, ==, "Government");
		g_assert_cmpstr(certificate, ==, "CERT-42");
	}
	venture_web_server_stop(server);
	venture_test_remove_tree(dir);
}

static void
test_http_compose(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureWebServer) server = NULL;
	g_autofree gchar *dir = g_dir_make_tmp("venture-documents-XXXXXX", NULL);
	g_autofree gchar *body = NULL;
	guint16 port;
	g_autoptr(JsonObject) spec = invoice_spec(f, FALSE);
	g_autoptr(JsonNode) node = json_node_new(JSON_NODE_OBJECT);
	g_autofree gchar *json = NULL;
	(void)data;
	port = 0;
	g_object_set(f->config, "state-dir", dir, "server-bind-address", "127.0.0.1",
		"server-port", (gint64)port, "security-require-auth", FALSE, NULL);
	server = venture_web_server_new(f->context, &error);
	g_assert_true(venture_web_server_start(server, &error));
	port = venture_web_server_get_port(server);
	json_node_take_object(node, json_object_ref(spec));
	json = venture_json_to_string(node, FALSE);
	g_assert_cmpuint(http_request(server, "POST", "/api/v1/invoices/compose", json, NULL), ==, 200);
	g_assert_cmpuint(http_request(server, "GET", "/invoices/compose", NULL, &body), ==, 200);
	g_assert_nonnull(strstr(body, "class=\"doc-field\""));
	g_assert_nonnull(strstr(body, "line-0-description"));
	g_assert_nonnull(strstr(body, "name=\"issued-at\""));
	g_assert_nonnull(strstr(body, "name=\"due-at\""));
	g_assert_null(strstr(body, "name=\"payload\""));
	{
		g_autofree gchar *form = g_strdup_printf("compose-form=1&company-id=%" G_GINT64_FORMAT
			"&issued-at=2026-03-01&due-at=2026-03-31&line-0-description=Work&line-0-quantity=2&line-0-unit-price=50+USD", f->company);
		guint status = http_request(server, "POST", "/invoices/compose", form, NULL);
		g_assert_cmpuint(status, >=, 300);
		g_assert_cmpuint(status, <, 400);
		{
			g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_INVOICE);
			g_autoptr(VentureEntity) invoice = NULL;
			g_autoptr(GDateTime) issued = NULL, due = NULL;
			g_autofree gchar *issued_text = NULL, *due_text = NULL;
			venture_query_add_order(query, "id", VENTURE_SORT_DESCENDING, NULL);
			invoice = venture_database_find_one(f->db, query, NULL);
			g_assert_nonnull(invoice);
			g_object_get(invoice, "issued-at", &issued, "due-at", &due, NULL);
			issued_text = venture_time_to_date_string(issued, NULL);
			due_text = venture_time_to_date_string(due, NULL);
			g_assert_cmpstr(issued_text, ==, "2026-03-01");
			g_assert_cmpstr(due_text, ==, "2026-03-31");
		}
	}
	venture_web_server_stop(server);
	venture_test_remove_tree(dir);
}

static guint
count_type(Fixture *f, GType type)
{
	g_autoptr(VentureQuery) query = venture_query_new(type);
	g_autoptr(GPtrArray) rows = NULL;

	venture_query_set_limit(query, 0);
	rows = venture_database_find(f->db, query, NULL);
	g_assert_nonnull(rows);
	return rows->len;
}

/*
 * The browser's sheet is refused, not quietly trimmed. A row numbered at
 * or past the reader's limit -- which the page's ever-climbing counter
 * produces after rows are added and removed -- used to vanish from the
 * invoice; and a repeating sheet could name another organization's
 * customer, onto whom "Remember for this customer" wrote an exemption.
 * What breaks if this regresses: a customer is billed for fewer lines
 * than were typed, or one tenant edits another's tax treatment.
 */
static void
test_http_compose_guards(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureWebServer) server = NULL;
	g_autofree gchar *dir = g_dir_make_tmp("venture-documents-XXXXXX", NULL);
	g_autoptr(VentureOrganization) other = venture_organization_new();
	g_autoptr(VentureCompany) stranger = venture_company_new();
	g_autoptr(VentureEntity) reread = NULL;
	gboolean exempt = TRUE;
	guint16 port;
	(void)data;
	g_object_set(other, "name", "Another tenant", "slug", "another-tenant", NULL);
	save(f, VENTURE_ENTITY(other));
	g_object_set(stranger, "name", "Their customer", NULL);
	venture_entity_set_organization_id(VENTURE_ENTITY(stranger), venture_entity_get_id(VENTURE_ENTITY(other)));
	save(f, VENTURE_ENTITY(stranger));

	port = 0;
	g_object_set(f->config, "state-dir", dir, "server-bind-address", "127.0.0.1",
		"server-port", (gint64)port, "security-require-auth", FALSE, NULL);
	server = venture_web_server_new(f->context, &error);
	g_assert_true(venture_web_server_start(server, &error));
	port = venture_web_server_get_port(server);

	{
		g_autofree gchar *form = g_strdup_printf("compose-form=1&company-id=%" G_GINT64_FORMAT
			"&line-0-description=Work&line-0-quantity=1&line-0-unit-price=50+USD"
			"&line-200-description=Late&line-200-quantity=1&line-200-unit-price=9+USD", f->company);
		g_autofree gchar *reply = NULL;
		guint status = http_request(server, "POST", "/invoices/compose", form, &reply);
		g_assert_cmpuint(status, >=, 400);
		g_assert_cmpuint(status, <, 500);
		g_assert_nonnull(strstr(reply, "line-200-"));
		g_assert_cmpuint(count_type(f, VENTURE_TYPE_INVOICE), ==, 0);
	}
	{
		g_autofree gchar *form = g_strdup_printf("compose-form=1&repeat=1&company-id=%" G_GINT64_FORMAT
			"&repeat-frequency=monthly&repeat-start=2026-04-01"
			"&line-0-description=Work&line-0-quantity=1&line-0-unit-price=50+USD"
			"&line-205-description=Late&line-205-quantity=1", f->company);
		guint status = http_request(server, "POST", "/invoices/compose", form, NULL);
		g_assert_cmpuint(status, >=, 400);
		g_assert_cmpuint(status, <, 500);
		g_assert_cmpuint(count_type(f, VENTURE_TYPE_RECURRING_SCHEDULE), ==, 0);
	}
	{
		g_autofree gchar *form = g_strdup_printf("compose-form=1&repeat=1&company-id=%" G_GINT64_FORMAT
			"&repeat-frequency=monthly&repeat-start=2026-04-01"
			"&tax-exempt=1&exempt-kind=Government&exempt-number=CERT-9&exempt-remember=1"
			"&line-0-description=Work&line-0-quantity=1&line-0-unit-price=50+USD",
			venture_entity_get_id(VENTURE_ENTITY(stranger)));
		guint status = http_request(server, "POST", "/invoices/compose", form, NULL);
		g_assert_cmpuint(status, >=, 400);
		g_assert_cmpuint(status, <, 500);
		g_assert_cmpuint(count_type(f, VENTURE_TYPE_RECURRING_SCHEDULE), ==, 0);
		reread = venture_database_get(f->db, VENTURE_TYPE_COMPANY,
			venture_entity_get_id(VENTURE_ENTITY(stranger)), &error);
		g_assert_no_error(error);
		g_object_get(reread, "tax-exempt", &exempt, NULL);
		g_assert_false(exempt);
	}
	{
		/* The same sheet for this organization's own customer is filed. */
		g_autofree gchar *form = g_strdup_printf("compose-form=1&repeat=1&company-id=%" G_GINT64_FORMAT
			"&repeat-frequency=monthly&repeat-start=2026-04-01"
			"&line-0-description=Work&line-0-quantity=1&line-0-unit-price=50+USD", f->company);
		guint status = http_request(server, "POST", "/invoices/compose", form, NULL);
		g_assert_cmpuint(status, >=, 300);
		g_assert_cmpuint(status, <, 400);
		g_assert_cmpuint(count_type(f, VENTURE_TYPE_RECURRING_SCHEDULE), ==, 1);
	}
	venture_web_server_stop(server);
	venture_test_remove_tree(dir);
}

/* An API token has no browser organization cookie. An explicit business id
 * must own the invoice instead of the server's default organization. */
static void
test_http_compose_organization(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureWebServer) server = NULL;
	g_autoptr(VentureOrganization) other = venture_organization_new();
	g_autoptr(VentureCompany) customer = venture_company_new();
	g_autofree gchar *dir = g_dir_make_tmp("venture-documents-XXXXXX", NULL);
	g_autofree gchar *body = NULL, *reply = NULL;
	gint64 organization;
	guint16 port = 0;
	(void)data;
	g_object_set(other, "name", "Other business", "slug", "other-business", NULL);
	save(f, VENTURE_ENTITY(other));
	organization = venture_entity_get_id(VENTURE_ENTITY(other));
	g_object_set(customer, "name", "Buyer", "email", "buyer@example.test", NULL);
	venture_entity_set_organization_id(VENTURE_ENTITY(customer), organization);
	save(f, VENTURE_ENTITY(customer));
	g_object_set(f->config, "state-dir", dir, "server-bind-address", "127.0.0.1",
		"server-port", (gint64)port, "security-require-auth", FALSE, NULL);
	server = venture_web_server_new(f->context, &error);
	g_assert_true(venture_web_server_start(server, &error));
	body = g_strdup_printf("{\"organization_id\":%" G_GINT64_FORMAT ",\"company_id\":%" G_GINT64_FORMAT ",\"due_days\":14,\"send\":false,\"lines\":[{\"description\":\"Repair\",\"quantity\":1,\"unit_price\":\"125 USD\"}]}",
		organization, venture_entity_get_id(VENTURE_ENTITY(customer)));
	g_assert_cmpuint(http_request(server, "POST", "/api/v1/invoices/compose", body, &reply), ==, 200);
	{
		g_autoptr(JsonParser) parser = json_parser_new();
		g_assert_true(json_parser_load_from_data(parser, reply, -1, &error));
		g_assert_no_error(error);
		g_assert_cmpint(json_object_get_int_member(json_node_get_object(json_parser_get_root(parser)), "organization_id"), ==, organization);
	}
	venture_web_server_stop(server);
	venture_test_remove_tree(dir);
}

/* An integration composes and sends a quote over the API, then mails the
 * customer itself. Without the acceptance link in the reply, that email
 * cannot carry it and the customer cannot accept online. The token stays a
 * sensitive field: only the resolved link is returned, and only when a
 * public address is set, because a path on this server is no use on a
 * customer's phone. */
static void
test_http_compose_quote_link(Fixture *f, gconstpointer data)
{
	const gchar *base = data;
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureWebServer) server = NULL;
	g_autoptr(VentureEntity) company = NULL, quote = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *dir = g_dir_make_tmp("venture-documents-XXXXXX", NULL);
	g_autofree gchar *body = NULL, *reply = NULL, *token = NULL, *expected = NULL;
	JsonObject *object;
	gint state = 0;
	company = venture_database_get(f->db, VENTURE_TYPE_COMPANY, f->company, &error);
	g_assert_no_error(error);
	g_object_set(company, "email", "buyer@example.test", NULL);
	save(f, company);
	g_object_set(f->config, "state-dir", dir, "server-bind-address", "127.0.0.1",
		"server-port", (gint64)0, "security-require-auth", FALSE,
		"server-base-url", base != NULL ? base : "", NULL);
	server = venture_web_server_new(f->context, &error);
	g_assert_no_error(error);
	g_assert_true(venture_web_server_start(server, &error));
	body = g_strdup_printf("{\"company_id\":%" G_GINT64_FORMAT ",\"currency\":\"USD\",\"send\":true,"
		"\"lines\":[{\"description\":\"Repair\",\"quantity\":1,\"unit_price\":\"125 USD\"}]}", f->company);
	g_assert_cmpuint(http_request(server, "POST", "/api/v1/quotes/compose", body, &reply), ==, 200);
	g_assert_true(json_parser_load_from_data(parser, reply, -1, &error));
	g_assert_no_error(error);
	object = json_node_get_object(json_parser_get_root(parser));
	quote = venture_database_get(f->db, VENTURE_TYPE_QUOTE, json_object_get_int_member(object, "id"), &error);
	g_assert_no_error(error);
	g_object_get(quote, "status", &state, "acceptance-token", &token, NULL);
	g_assert_cmpint(state, ==, VENTURE_QUOTE_SENT);
	g_assert_false(venture_string_is_empty(token));
	g_assert_false(json_object_has_member(object, "acceptance_token"));
	if (base == NULL)
		g_assert_false(json_object_has_member(object, "acceptance_url"));
	else
	{
		expected = g_strconcat(base, "/q/", token, NULL);
		g_assert_cmpstr(json_object_get_string_member_with_default(object, "acceptance_url", NULL), ==, expected);
	}
	venture_web_server_stop(server);
	venture_test_remove_tree(dir);
}

/* A server that needs a login, with an owner signed in: the approver. */
static VentureWebServer *
staging_server(Fixture *f, gchar **dir, gchar **owner)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureUser) user = venture_user_new();
	VentureWebServer *server;

	*dir = g_dir_make_tmp("venture-documents-stage-XXXXXX", NULL);
	g_object_set(user, "username", "approver", "role", VENTURE_USER_ROLE_OWNER, "active", TRUE, NULL);
	g_assert_true(venture_user_set_password(user, "correct-horse-battery", 100000, &error));
	save(f, VENTURE_ENTITY(user));
	g_object_set(f->config, "state-dir", *dir, "server-bind-address", "127.0.0.1",
		"server-port", (gint64)0, "security-require-auth", TRUE, NULL);
	server = venture_web_server_new(f->context, &error);
	g_assert_no_error(error);
	g_assert_true(venture_web_server_start(server, &error));
	g_assert_cmpuint(http_request_full(server, "POST", "/login",
		"username=approver&password=correct-horse-battery", NULL, owner, NULL), ==, 302);
	g_assert_nonnull(*owner);
	return server;
}

static JsonObject *
reply_object(const gchar *reply)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(GError) error = NULL;
	g_assert_nonnull(reply);
	g_assert_true(json_parser_load_from_data(parser, reply, -1, &error));
	g_assert_no_error(error);
	return json_object_ref(json_node_get_object(json_parser_get_root(parser)));
}

/* The id of the confirmation a 202 reply carries. */
static gchar *
staged_id(const gchar *reply)
{
	g_autoptr(JsonObject) object = reply_object(reply);
	g_assert_cmpstr(json_object_get_string_member(object, "status"), ==, "awaiting_approval");
	return g_strdup(json_object_get_string_member(
		json_object_get_object_member(object, "confirmation"), "id"));
}

/* Approves @id and answers the reply's record: its type and id. */
static gint64
approve_record(VentureWebServer *server, const gchar *cookie, const gchar *id, const gchar *type)
{
	g_autofree gchar *path = g_strdup_printf("/api/v1/confirmations/%s/approve", id);
	g_autofree gchar *reply = NULL;
	g_autoptr(JsonObject) object = NULL;
	JsonObject *record;
	guint status = http_request_full(server, "POST", path, "{}", cookie, NULL, &reply);
	if (status != 200)
		g_test_message("Approval: %s", reply);
	g_assert_cmpuint(status, ==, 200);
	object = reply_object(reply);
	g_assert_cmpstr(json_object_get_string_member(object, "state"), ==, "approved");
	g_assert_true(json_object_has_member(object, "record"));
	record = json_object_get_object_member(object, "record");
	g_assert_cmpstr(json_object_get_string_member(record, "type"), ==, type);
	g_assert_cmpint(json_object_get_int_member(record, "id"), >, 0);
	return json_object_get_int_member(record, "id");
}

/*
 * A staged invoice whose body says send is sent when it is approved, as
 * the same body sent without ?stage=1 is: staging holds the write back,
 * it does not change what the write is.
 */
static void
test_http_staged_invoice_sends(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureWebServer) server = NULL;
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_INVOICE);
	g_autoptr(GPtrArray) invoices = NULL;
	g_autofree gchar *dir = NULL, *owner = NULL, *body = NULL, *reply = NULL, *id = NULL, *path = NULL;
	g_autofree gchar *direct = NULL;
	gint status;
	guint i;
	(void)data;
	server = staging_server(f, &dir, &owner);
	body = g_strdup_printf("{\"number\":\"INV-STAGED\",\"company_id\":%" G_GINT64_FORMAT ",\"shipping_amount\":\"50 USD\",\"send\":true}", f->company);
	g_assert_cmpuint(http_request_full(server, "POST", "/api/v1/invoice?stage=1", body, owner, NULL, &reply), ==, 202);
	g_assert_cmpuint(count_documents(f, VENTURE_TYPE_INVOICE), ==, 0);
	id = staged_id(reply);
	g_clear_pointer(&reply, g_free);
	path = g_strdup_printf("/api/v1/confirmations/%s/approve", id);
	{
		guint code = http_request_full(server, "POST", path, "{}", owner, NULL, &reply);
		if (code != 200)
			g_test_message("Approval: %s", reply);
		g_assert_cmpuint(code, ==, 200);
	}
	/* And the direct write it stands in for. */
	direct = g_strdup_printf("{\"number\":\"INV-DIRECT\",\"company_id\":%" G_GINT64_FORMAT ",\"shipping_amount\":\"50 USD\",\"send\":true}", f->company);
	g_assert_cmpuint(http_request_full(server, "POST", "/api/v1/invoice", direct, owner, NULL, NULL), ==, 201);
	invoices = venture_database_find(f->db, query, NULL);
	g_assert_cmpuint(invoices->len, ==, 2);
	for (i = 0; i < invoices->len; i++)
	{
		g_object_get(g_ptr_array_index(invoices, i), "status", &status, NULL);
		g_assert_cmpint(status, ==, VENTURE_INVOICE_STATUS_SENT);
	}
	/* A send that is refused leaves no draft behind it. */
	g_clear_pointer(&direct, g_free);
	direct = g_strdup_printf("{\"number\":\"INV-EMPTY\",\"company_id\":%" G_GINT64_FORMAT ",\"send\":true}", f->company);
	g_assert_cmpuint(http_request_full(server, "POST", "/api/v1/invoice", direct, owner, NULL, NULL), ==, 422);
	g_assert_cmpuint(count_documents(f, VENTURE_TYPE_INVOICE), ==, 2);
	venture_web_server_stop(server);
	venture_test_remove_tree(dir);
}

/* The approve reply names the record approval made, for any staged write. */
static void
test_http_approve_names_record(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureWebServer) server = NULL;
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_COMPANY);
	g_autoptr(VentureEntity) made = NULL;
	g_autofree gchar *dir = NULL, *owner = NULL, *reply = NULL, *id = NULL, *body = NULL;
	gint64 record;
	(void)data;
	server = staging_server(f, &dir, &owner);
	g_assert_cmpuint(http_request_full(server, "POST", "/api/v1/company?stage=1",
		"{\"name\":\"Staged customer\"}", owner, NULL, &reply), ==, 202);
	id = staged_id(reply);
	record = approve_record(server, owner, id, "company");
	venture_query_add_filter_string(query, "name", VENTURE_FILTER_OP_EQ, "Staged customer", NULL);
	made = venture_database_find_one(f->db, query, NULL);
	g_assert_nonnull(made);
	g_assert_cmpint(venture_entity_get_id(made), ==, record);
	/* An invoice made by approval is named the same way. */
	g_clear_pointer(&reply, g_free);
	g_clear_pointer(&id, g_free);
	body = g_strdup_printf("{\"number\":\"INV-NAMED\",\"company_id\":%" G_GINT64_FORMAT "}", f->company);
	g_assert_cmpuint(http_request_full(server, "POST", "/api/v1/invoice?stage=1", body, owner, NULL, &reply), ==, 202);
	id = staged_id(reply);
	g_clear_object(&made);
	record = approve_record(server, owner, id, "invoice");
	made = venture_database_get(f->db, VENTURE_TYPE_INVOICE, record, NULL);
	g_assert_nonnull(made);
	venture_web_server_stop(server);
	venture_test_remove_tree(dir);
}

/*
 * The composer is a write like any other: ?stage=1 proposes it, and a
 * caller whose writes need approval cannot compose around that. Approval
 * composes exactly what was staged, header, lines and send.
 */
static void
test_http_compose_stages(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureWebServer) server = NULL;
	g_autoptr(JsonObject) spec = invoice_spec(f, TRUE);
	g_autoptr(JsonNode) node = json_node_new(JSON_NODE_OBJECT);
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(VentureUser) viewer = venture_user_new();
	g_autoptr(VentureEntity) member = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = NULL, *owner = NULL, *reply = NULL, *id = NULL, *json = NULL;
	g_autofree gchar *proposer = NULL, *quote = NULL;
	gint64 record;
	gint status;
	(void)data;
	server = staging_server(f, &dir, &owner);
	json_node_take_object(node, json_object_ref(spec));
	json = venture_json_to_string(node, FALSE);
	g_assert_cmpuint(http_request_full(server, "POST", "/api/v1/invoices/compose?stage=1", json, owner, NULL, &reply), ==, 202);
	g_assert_cmpuint(count_documents(f, VENTURE_TYPE_INVOICE), ==, 0);
	g_assert_cmpuint(count_documents(f, VENTURE_TYPE_INVOICE_LINE), ==, 0);
	id = staged_id(reply);
	record = approve_record(server, owner, id, "invoice");
	g_assert_cmpuint(count_documents(f, VENTURE_TYPE_INVOICE), ==, 1);
	g_assert_cmpuint(count_documents(f, VENTURE_TYPE_INVOICE_LINE), ==, 1);
	invoice = venture_database_get(f->db, VENTURE_TYPE_INVOICE, record, NULL);
	g_assert_nonnull(invoice);
	g_object_get(invoice, "status", &status, NULL);
	g_assert_cmpint(status, ==, VENTURE_INVOICE_STATUS_SENT);
	/* A quote stages the same way. */
	g_clear_pointer(&reply, g_free);
	quote = g_strdup_printf("{\"company_id\":%" G_GINT64_FORMAT ",\"currency\":\"USD\","
		"\"lines\":[{\"description\":\"Repair\",\"quantity\":1,\"unit_price\":\"125 USD\"}]}", f->company);
	g_assert_cmpuint(http_request_full(server, "POST", "/api/v1/quotes/compose?stage=1", quote, owner, NULL, &reply), ==, 202);
	g_assert_cmpuint(count_documents(f, VENTURE_TYPE_QUOTE), ==, 0);
	/* A member whose writes are proposed is staged without asking. */
	g_object_set(viewer, "username", "proposer", "role", VENTURE_USER_ROLE_EDITOR, "active", TRUE, NULL);
	g_assert_true(venture_user_set_password(viewer, "correct-horse-battery", 100000, &error));
	save(f, VENTURE_ENTITY(viewer));
	member = g_object_new(VENTURE_TYPE_ORGANIZATION_MEMBERSHIP, "user-id", venture_entity_get_id(VENTURE_ENTITY(viewer)),
		"organization-id", f->org, "role", VENTURE_ORGANIZATION_ROLE_VIEWER, "active", TRUE, NULL);
	save(f, member);
	g_assert_cmpuint(http_request_full(server, "POST", "/login",
		"username=proposer&password=correct-horse-battery", NULL, &proposer, NULL), ==, 302);
	g_clear_pointer(&reply, g_free);
	g_assert_cmpuint(http_request_full(server, "POST", "/api/v1/invoices/compose", json, proposer, NULL, &reply), ==, 202);
	g_assert_cmpuint(count_documents(f, VENTURE_TYPE_INVOICE), ==, 1);
	venture_web_server_stop(server);
	venture_test_remove_tree(dir);
}

static guint
pending_count(Fixture *f)
{
	g_autoptr(GPtrArray) pending = venture_confirmation_store_list_pending(venture_context_get_confirmations(f->context));
	return pending->len;
}

/*
 * A send that cannot happen is not staged, and a send refused at approval
 * leaves its card as it was: still pending, still a create with no record
 * id, so approving it again does not update a row that was rolled back.
 */
static void
test_http_staged_send_refusals(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureWebServer) server = NULL;
	g_autoptr(VentureAccountingApprovalRule) rule = venture_accounting_approval_rule_new();
	g_autofree gchar *dir = NULL, *owner = NULL, *body = NULL, *reply = NULL, *id = NULL, *path = NULL;
	guint round;
	(void)data;
	server = staging_server(f, &dir, &owner);
	body = g_strdup_printf("{\"number\":\"INV-NOTHING\",\"company_id\":%" G_GINT64_FORMAT ",\"send\":true}", f->company);
	g_assert_cmpuint(http_request_full(server, "POST", "/api/v1/invoice?stage=1", body, owner, NULL, &reply), ==, 422);
	g_assert_nonnull(strstr(reply, "no amount"));
	g_assert_cmpuint(pending_count(f), ==, 0);
	/* Sendable when staged; refused when approved, after the save has
	 * given the invoice an id: under a second-actor rule the issue's
	 * accounting approval cannot begin inside the save's transaction. */
	g_clear_pointer(&body, g_free);
	g_clear_pointer(&reply, g_free);
	body = g_strdup_printf("{\"number\":\"INV-HELD\",\"company_id\":%" G_GINT64_FORMAT ",\"shipping_amount\":\"50 USD\",\"send\":true}", f->company);
	g_assert_cmpuint(http_request_full(server, "POST", "/api/v1/invoice?stage=1", body, owner, NULL, &reply), ==, 202);
	id = staged_id(reply);
	g_object_set(rule, "organization-id", f->org, "action", "post", "require-second-actor", TRUE, NULL);
	save(f, VENTURE_ENTITY(rule));
	path = g_strdup_printf("/api/v1/confirmations/%s/approve", id);
	for (round = 0; round < 2; round++)
	{
		VentureConfirmation *card;
		g_autoptr(JsonNode) json = NULL;
		guint status;
		g_clear_pointer(&reply, g_free);
		status = http_request_full(server, "POST", path, "{}", owner, NULL, &reply);
		g_test_message("Approval %u: %u %s", round, status, reply);
		g_assert_cmpuint(status, >=, 400);
		g_assert_cmpuint(count_documents(f, VENTURE_TYPE_INVOICE), ==, 0);
		g_assert_cmpuint(pending_count(f), ==, 1);
		card = venture_confirmation_store_find(venture_context_get_confirmations(f->context), id);
		g_assert_nonnull(card);
		json = venture_confirmation_to_json(card);
		g_assert_false(json_object_has_member(json_node_get_object(json), "record_id"));
		g_assert_cmpstr(json_object_get_string_member(json_node_get_object(json), "state"), ==, "pending");
	}
	venture_web_server_stop(server);
	venture_test_remove_tree(dir);
}

/* A staged composition is refused when the direct one would be, and
 * leaves no card that could never be approved. */
static void
test_http_compose_stage_validates(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureWebServer) server = NULL;
	g_autofree gchar *dir = NULL, *owner = NULL;
	const gchar *const lines[] = {
		"[{\"quantity\":1,\"unit_price\":\"10 USD\"}]",
		"[{\"description\":\"Work\",\"quantity\":1}]",
		"[{\"description\":\"Work\",\"quantity\":1,\"unit_price\":\"invalid\"}]",
		"[]"
	};
	const gchar *const routes[] = { "/api/v1/invoices/compose", "/api/v1/quotes/compose" };
	guint i, r;
	(void)data;
	server = staging_server(f, &dir, &owner);
	for (r = 0; r < G_N_ELEMENTS(routes); r++)
		for (i = 0; i < G_N_ELEMENTS(lines); i++)
		{
			g_autofree gchar *body = g_strdup_printf("{\"company_id\":%" G_GINT64_FORMAT ",\"send\":true,\"lines\":%s}",
				f->company, lines[i]);
			g_autofree gchar *staged = g_strconcat(routes[r], "?stage=1", NULL);
			g_autofree gchar *direct_reply = NULL, *staged_reply = NULL;
			guint direct = http_request_full(server, "POST", routes[r], body, owner, NULL, &direct_reply);
			guint held = http_request_full(server, "POST", staged, body, owner, NULL, &staged_reply);
			g_test_message("%s %s: direct %u, staged %u %s", routes[r], lines[i], direct, held, staged_reply);
			g_assert_cmpuint(direct, >=, 400);
			g_assert_cmpuint(direct, <, 500);
			g_assert_cmpuint(held, ==, direct);
			g_assert_cmpuint(pending_count(f), ==, 0);
		}
	g_assert_cmpuint(count_documents(f, VENTURE_TYPE_INVOICE), ==, 0);
	g_assert_cmpuint(count_documents(f, VENTURE_TYPE_QUOTE), ==, 0);
	venture_web_server_stop(server);
	venture_test_remove_tree(dir);
}

/*
 * A staged quote whose body says send is sent when it is approved, as an
 * invoice is: composed with "send": true, or sent by the quote's own send
 * action. Either way the approve reply names the quote, not the action
 * record that carried the send. A plain create cannot send a quote.
 */
static void
test_http_staged_quote_sends(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureWebServer) server = NULL;
	g_autoptr(VentureEntity) quote = NULL;
	g_autofree gchar *dir = NULL, *owner = NULL, *reply = NULL, *id = NULL, *body = NULL, *path = NULL;
	gint64 record, draft;
	gint state = 0;
	(void)data;
	server = staging_server(f, &dir, &owner);
	/* A plain quote create carries no lines, so its send could only be
	 * refused: it is, staged or not, instead of saving a silent draft. */
	body = g_strdup_printf("{\"number\":\"Q-BARE\",\"company_id\":%" G_GINT64_FORMAT ",\"currency\":\"USD\",\"send\":true}", f->company);
	g_assert_cmpuint(http_request_full(server, "POST", "/api/v1/quote", body, owner, NULL, NULL), ==, 422);
	g_assert_cmpuint(http_request_full(server, "POST", "/api/v1/quote?stage=1", body, owner, NULL, NULL), ==, 422);
	g_assert_cmpuint(count_documents(f, VENTURE_TYPE_QUOTE), ==, 0);
	g_clear_pointer(&body, g_free);
	body = g_strdup_printf("{\"company_id\":%" G_GINT64_FORMAT ",\"currency\":\"USD\",\"send\":true,"
		"\"lines\":[{\"description\":\"Repair\",\"quantity\":1,\"unit_price\":\"125 USD\"}]}", f->company);
	g_assert_cmpuint(http_request_full(server, "POST", "/api/v1/quotes/compose?stage=1", body, owner, NULL, &reply), ==, 202);
	g_assert_cmpuint(count_documents(f, VENTURE_TYPE_QUOTE), ==, 0);
	id = staged_id(reply);
	record = approve_record(server, owner, id, "quote");
	quote = venture_database_get(f->db, VENTURE_TYPE_QUOTE, record, NULL);
	g_assert_nonnull(quote);
	g_object_get(quote, "status", &state, NULL);
	g_assert_cmpint(state, ==, VENTURE_QUOTE_SENT);
	/* A draft sent by its send action, staged. */
	g_clear_pointer(&body, g_free);
	g_clear_pointer(&reply, g_free);
	g_clear_pointer(&id, g_free);
	g_clear_object(&quote);
	body = g_strdup_printf("{\"company_id\":%" G_GINT64_FORMAT ",\"currency\":\"USD\","
		"\"lines\":[{\"description\":\"Survey\",\"quantity\":1,\"unit_price\":\"80 USD\"}]}", f->company);
	g_assert_cmpuint(http_request_full(server, "POST", "/api/v1/quotes/compose", body, owner, NULL, &reply), ==, 200);
	{
		g_autoptr(JsonObject) made = reply_object(reply);
		draft = json_object_get_int_member(made, "id");
	}
	g_clear_pointer(&reply, g_free);
	path = g_strdup_printf("/api/v1/quotes/%" G_GINT64_FORMAT "/send?stage=1", draft);
	g_assert_cmpuint(http_request_full(server, "POST", path, "{}", owner, NULL, &reply), ==, 202);
	quote = venture_database_get(f->db, VENTURE_TYPE_QUOTE, draft, NULL);
	g_object_get(quote, "status", &state, NULL);
	g_assert_cmpint(state, ==, VENTURE_QUOTE_DRAFT);
	id = staged_id(reply);
	g_assert_cmpint(approve_record(server, owner, id, "quote"), ==, draft);
	g_clear_object(&quote);
	quote = venture_database_get(f->db, VENTURE_TYPE_QUOTE, draft, NULL);
	g_object_get(quote, "status", &state, NULL);
	g_assert_cmpint(state, ==, VENTURE_QUOTE_SENT);
	venture_web_server_stop(server);
	venture_test_remove_tree(dir);
}

/*
 * A staged revise of a sent quote answers, on approval, with the revision
 * it made: a new quote whose parent is the one revised, not the original.
 */
static void
test_http_staged_quote_revise(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureWebServer) server = NULL;
	g_autoptr(VentureEntity) revision = NULL;
	g_autofree gchar *dir = NULL, *owner = NULL, *reply = NULL, *id = NULL, *body = NULL, *path = NULL;
	gint64 sent, made, parent = 0;
	(void)data;
	server = staging_server(f, &dir, &owner);
	body = g_strdup_printf("{\"company_id\":%" G_GINT64_FORMAT ",\"currency\":\"USD\",\"send\":true,"
		"\"lines\":[{\"description\":\"Repair\",\"quantity\":1,\"unit_price\":\"125 USD\"}]}", f->company);
	g_assert_cmpuint(http_request_full(server, "POST", "/api/v1/quotes/compose", body, owner, NULL, &reply), ==, 200);
	{
		g_autoptr(JsonObject) composed = reply_object(reply);
		sent = json_object_get_int_member(composed, "id");
	}
	g_assert_cmpint(sent, >, 0);
	g_clear_pointer(&reply, g_free);
	path = g_strdup_printf("/api/v1/quotes/%" G_GINT64_FORMAT "/revise?stage=1", sent);
	g_assert_cmpuint(http_request_full(server, "POST", path, "{}", owner, NULL, &reply), ==, 202);
	g_assert_cmpuint(count_documents(f, VENTURE_TYPE_QUOTE), ==, 1);
	id = staged_id(reply);
	made = approve_record(server, owner, id, "quote");
	g_assert_cmpint(made, !=, sent);
	g_assert_cmpuint(count_documents(f, VENTURE_TYPE_QUOTE), ==, 2);
	revision = venture_database_get(f->db, VENTURE_TYPE_QUOTE, made, NULL);
	g_assert_nonnull(revision);
	g_object_get(revision, "parent-id", &parent, NULL);
	g_assert_cmpint(parent, ==, sent);
	venture_web_server_stop(server);
	venture_test_remove_tree(dir);
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_test_add("/documents/invoice-dates", Fixture, NULL, setup, test_compose_invoice_dates, teardown);
	g_test_add("/documents/compose-invoice", Fixture, NULL, setup, test_compose_invoice_and_send, teardown);
	g_test_add("/documents/compose-quote", Fixture, NULL, setup, test_compose_quote_and_send, teardown);
	g_test_add("/documents/invalid-compose", Fixture, NULL, setup, test_invalid_compose, teardown);
	g_test_add("/documents/fractional-quote", Fixture, NULL, setup, test_fractional_quote_refused, teardown);
	g_test_add("/documents/http-compose-approval-plain", Fixture, "plain", setup, test_http_compose_approval, teardown);
	g_test_add("/documents/http-compose-approval", Fixture, NULL, setup, test_http_compose_approval, teardown);
	g_test_add("/documents/http-compose", Fixture, NULL, setup, test_http_compose, teardown);
	g_test_add("/documents/http-compose-guards", Fixture, NULL, setup, test_http_compose_guards, teardown);
	g_test_add("/documents/http-compose-organization", Fixture, NULL, setup, test_http_compose_organization, teardown);
	g_test_add("/documents/http-compose-quote-link", Fixture, "https://quotes.example.test", setup, test_http_compose_quote_link, teardown);
	g_test_add("/documents/http-compose-quote-link-no-base", Fixture, NULL, setup, test_http_compose_quote_link, teardown);
	g_test_add("/documents/http-staged-invoice-sends", Fixture, NULL, setup, test_http_staged_invoice_sends, teardown);
	g_test_add("/documents/http-approve-names-record", Fixture, NULL, setup, test_http_approve_names_record, teardown);
	g_test_add("/documents/http-compose-stages", Fixture, NULL, setup, test_http_compose_stages, teardown);
	g_test_add("/documents/http-staged-send-refusals", Fixture, NULL, setup, test_http_staged_send_refusals, teardown);
	g_test_add("/documents/http-compose-stage-validates", Fixture, NULL, setup, test_http_compose_stage_validates, teardown);
	g_test_add("/documents/http-staged-quote-sends", Fixture, NULL, setup, test_http_staged_quote_sends, teardown);
	g_test_add("/documents/http-staged-quote-revise", Fixture, NULL, setup, test_http_staged_quote_revise, teardown);
	return g_test_run();
}
