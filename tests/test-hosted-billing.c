/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* A hosted signup must not create a payable invoice. A retry is the same
 * enrollment, and neither a browser nor another tenant may start collection. */
#include <venture.h>
#include <libsoup/soup.h>
#include <string.h>
#include "venture-test-accounting.h"
#include "venture-test-util.h"
#include "db/venture-migrations.h"
#include "core/venture-fiber-private.h"
#include "web/venture-web-later-private.h"

typedef struct {
	VentureDatabase *db;
	VentureConfig *config;
	VentureContext *context;
	VentureWebServer *server;
	SoupSession *session;
	gchar *directory, *token;
	gint64 billing, business, price, admin, owner;
} Fixture;
typedef struct { gboolean done; GBytes *bytes; GError *error; } Reply;
static void received(GObject *source, GAsyncResult *result, gpointer data)
{
	Reply *reply = data;
	reply->bytes = soup_session_send_and_read_finish(SOUP_SESSION(source), result, &reply->error);
	reply->done = TRUE;
}
static JsonNode *call(Fixture *f, const gchar *path, const gchar *body, guint expected)
{
	g_autofree gchar *url = g_strconcat(venture_web_server_get_base_url(f->server), path, NULL);
	g_autofree gchar *auth = g_strconcat("Bearer ", f->token, NULL);
	g_autoptr(SoupMessage) message = soup_message_new(body ? "POST" : "GET", url);
	g_autoptr(GBytes) payload = body ? g_bytes_new(body, strlen(body)) : NULL;
	Reply reply = { FALSE, NULL, NULL };
	JsonNode *answer;
	gsize length;
	const gchar *text;
	g_autofree gchar *terminated = NULL;
	soup_message_headers_replace(soup_message_get_request_headers(message), "Host", "example.test");
	soup_message_headers_replace(soup_message_get_request_headers(message), "Authorization", auth);
	if (payload) soup_message_set_request_body_from_bytes(message, "application/json", payload);
	soup_session_send_and_read_async(f->session, message, G_PRIORITY_DEFAULT, NULL, received, &reply);
	while (!reply.done) g_main_context_iteration(NULL, TRUE);
	g_assert_no_error(reply.error);
	text = g_bytes_get_data(reply.bytes, &length);
	if (soup_message_get_status(message) != expected) g_test_message("Response for %s: %.*s", path, (gint)length, text);
	g_assert_cmpuint(soup_message_get_status(message), ==, expected);
	g_assert_cmpstr(soup_message_headers_get_one(soup_message_get_response_headers(message), "Cache-Control"), ==, "no-store");
	terminated = g_strndup(text, length);
	answer = venture_json_parse(terminated, NULL);
	g_bytes_unref(reply.bytes);
	return answer;
}
static void save(Fixture *f, VentureEntity *row)
{
	g_autoptr(GError) error = NULL;
	gboolean ok = venture_database_save(f->db, row, NULL, &error);
	g_assert_no_error(error); g_assert_true(ok);
}
static void setup(Fixture *f, gconstpointer unused)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GInetAddress) address = g_inet_address_new_loopback(G_SOCKET_FAMILY_IPV4);
	g_autofree gchar *bind = g_inet_address_to_string(address);
	g_autoptr(VentureEntity) home = g_object_new(VENTURE_TYPE_ORGANIZATION, "name", "Example Co", "active", TRUE, NULL);
	g_autoptr(VentureEntity) plan = g_object_new(VENTURE_TYPE_PLAN, "name", "Example plan", "active", TRUE, NULL);
	g_autoptr(VentureEntity) price = g_object_new(VENTURE_TYPE_PLAN_PRICE, "currency", "USD", "active", TRUE, NULL);
	g_autoptr(VentureApiToken) token = venture_api_token_new();
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_USER);
	g_autoptr(GPtrArray) users = NULL;
	g_autoptr(JsonNode) business = NULL;
	VentureTenantService *tenant;
	(void)unused;
	f->db = venture_test_accounting_database(&error); g_assert_no_error(error);
	f->config = venture_config_new();
	f->directory = g_dir_make_tmp("venture-hosted-billing-XXXXXX", &error); g_assert_no_error(error);
	g_object_set(f->config, "stripe-enabled", TRUE, "hosted-enabled", TRUE, "hosted-workspace-id", "8f062b79-1d2b-4d7f-99e5-bd3bf588e05a",
		"hosted-origin", "https://example.test", "security-password-iterations", (gint64)2000,
		"state-dir", f->directory, "server-bind-address", bind, "server-port", (gint64)0, NULL);
	g_assert_true(venture_database_migrate(f->db, venture_entity_registry_get_default(), &error)); g_assert_no_error(error);
	tenant = venture_tenant_service_get(f->db);
	g_assert_true(venture_tenant_service_configure(tenant, f->config, &error)); g_assert_no_error(error);
	g_assert_true(venture_tenant_service_initialize(tenant, &error)); g_assert_no_error(error);
	save(f, home); f->billing = venture_entity_get_id(home);
	{
		static const struct { const gchar *code; VentureAccountKind kind; } accounts[] = {
			{ "1000", VENTURE_ACCOUNT_KIND_ASSET }, { "1100", VENTURE_ACCOUNT_KIND_ASSET },
			{ "2100", VENTURE_ACCOUNT_KIND_LIABILITY }, { "2200", VENTURE_ACCOUNT_KIND_LIABILITY },
			{ "4000", VENTURE_ACCOUNT_KIND_INCOME }
		};
		guint i;
		for (i = 0; i < G_N_ELEMENTS(accounts); i++) {
			g_autoptr(VentureEntity) account = g_object_new(VENTURE_TYPE_ACCOUNT, "name", "Example account",
				"code", accounts[i].code, "kind", accounts[i].kind, "active", TRUE, NULL);
			venture_entity_set_organization_id(account, f->billing); save(f, account);
		}
	}
	venture_entity_set_organization_id(plan, f->billing); save(f, plan);
	venture_entity_set_organization_id(price, f->billing);
	g_object_set(price, "plan-id", venture_entity_get_id(plan), NULL);
	g_assert_true(venture_entity_set_field_from_string(price, "interval", unused && !strcmp(unused, "annual") ? "year" : "month", &error));
	g_assert_true(venture_entity_set_field_from_string(price, "amount", "10 USD", &error));
	g_assert_no_error(error); save(f, price); f->price = venture_entity_get_id(price);
	g_object_set(f->config, "lightsite-billing-organization-id", f->billing, NULL);
	g_assert_true(venture_tenant_service_bootstrap_admin(tenant, f->config, "operator", "test-password", FALSE, "Fixture", &error));
	g_assert_no_error(error);
	users = venture_database_find(f->db, query, &error); g_assert_no_error(error);
	f->admin = venture_entity_get_id(g_ptr_array_index(users, 0));
	g_object_set(token, "name", "Example service", "user-id", venture_entity_get_id(g_ptr_array_index(users, 0)), "role", VENTURE_USER_ROLE_EDITOR, NULL);
	f->token = venture_api_token_generate(token); save(f, VENTURE_ENTITY(token));
	f->context = venture_context_new(f->config, f->db);
	f->server = venture_web_server_new(f->context, &error); g_assert_no_error(error);
	g_assert_true(venture_web_server_start(f->server, &error)); g_assert_no_error(error);
	f->session = soup_session_new();
	business = call(f, "/api/v1/lightsite/signups", "{\"idempotency_key\":\"enrollment-example\",\"email\":\"owner@example.test\",\"issuer\":\"https://id.example.test\",\"subject\":\"example-owner\",\"business_name\":\"Example business\",\"first_name\":\"Alex\",\"last_name\":\"Example\"}", 201);
	f->business = json_object_get_int_member(json_node_get_object(business), "organization_id");
	f->owner = json_object_get_int_member(json_node_get_object(business), "user_id");
}
static void teardown(Fixture *f, gconstpointer unused)
{
	(void)unused;
	venture_web_server_stop(f->server);
	g_clear_object(&f->server); g_clear_object(&f->context); g_clear_object(&f->session);
	venture_test_accounting_database_cleanup(f->db); g_clear_object(&f->db); g_clear_object(&f->config);
	venture_test_remove_tree(f->directory); g_free(f->directory); g_free(f->token);
}
/*
 * VENTURE #700: the trusted hosted platform's routes answer under a
 * generic name, by the same handler. An enrollment made at
 * /api/v1/hosted/billing/enroll replays at the old /api/v1/lightsite/
 * spelling (one idempotency, one subscription), and the generic
 * hosted.billing_organization_id switches the routes on with the old key
 * unset. Breaks if an alias is registered to a different handler, or the
 * generic key is not read.
 */
static void test_generic_names(Fixture *f, gconstpointer unused)
{
	g_autofree gchar *body = g_strdup_printf("{\"organization_id\":%" G_GINT64_FORMAT ",\"plan_price_id\":%" G_GINT64_FORMAT "}", f->business, f->price);
	g_autofree gchar *view = g_strdup_printf("/api/v1/hosted/billing/%" G_GINT64_FORMAT, f->business);
	g_autoptr(JsonNode) first = NULL, replay = NULL, generic_view = NULL, legacy_view = NULL;
	g_autofree gchar *legacy_path = NULL;
	(void)unused;
	first = call(f, "/api/v1/hosted/billing/enroll", body, 201);
	replay = call(f, "/api/v1/lightsite/billing/enroll", body, 200);
	g_assert_cmpint(json_object_get_int_member(json_node_get_object(first), "subscription_id"), ==,
		json_object_get_int_member(json_node_get_object(replay), "subscription_id"));

	/* Only the generic key set: the routes still answer. */
	g_object_set(f->config, "lightsite-billing-organization-id", (gint64)0,
		"hosted-billing-organization-id", f->billing, NULL);
	generic_view = call(f, view, NULL, 200);
	legacy_path = g_strdup_printf("/api/v1/lightsite/billing/%" G_GINT64_FORMAT, f->business);
	legacy_view = call(f, legacy_path, NULL, 200);
	{
		g_autofree gchar *a = json_to_string(generic_view, FALSE);
		g_autofree gchar *b = json_to_string(legacy_view, FALSE);
		g_assert_cmpstr(a, ==, b);
	}
	/* Neither set: off, under both spellings. */
	g_object_set(f->config, "hosted-billing-organization-id", (gint64)0, NULL);
	g_clear_pointer(&generic_view, json_node_unref);
	generic_view = call(f, view, NULL, 404);
}

static void test_enrollment(Fixture *f, gconstpointer unused)
{
	g_autofree gchar *body = g_strdup_printf("{\"organization_id\":%" G_GINT64_FORMAT ",\"plan_price_id\":%" G_GINT64_FORMAT "}", f->business, f->price);
	g_autoptr(JsonNode) first = NULL, replay = NULL;
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_INVOICE);
	g_autoptr(GPtrArray) invoices = NULL;
	g_autoptr(GError) error = NULL;
	(void)unused;
	first = call(f, "/api/v1/lightsite/billing/enroll", body, 201);
	replay = call(f, "/api/v1/lightsite/billing/enroll", body, 200);
	g_assert_cmpint(json_object_get_int_member(json_node_get_object(first), "subscription_id"), ==,
		json_object_get_int_member(json_node_get_object(replay), "subscription_id"));
	/* The receipt names the end of the 30-day setup window, never a charge
	 * date: Lightsite's daemon deactivates on expires_at, and nothing in
	 * Venture charges on it. A receipt with charge_due_at would make the
	 * daemon promise a charge that never comes. */
	{
		JsonObject *receipt = json_node_get_object(first);
		g_autoptr(GDateTime) enrolled_at = venture_time_from_string(json_object_get_string_member(receipt, "enrolled_at"), &error);
		g_autoptr(GDateTime) expected = NULL;
		g_autofree gchar *formatted = NULL, *identity = NULL;
		g_autoptr(VentureEntity) sub = NULL;
		g_assert_no_error(error); g_assert_nonnull(enrolled_at);
		g_assert_false(json_object_has_member(receipt, "charge_due_at"));
		g_assert_true(json_object_has_member(receipt, "expires_at"));
		expected = g_date_time_add_days(enrolled_at, 30);
		formatted = venture_time_to_string(expected);
		g_assert_cmpstr(json_object_get_string_member(receipt, "expires_at"), ==, formatted);
		g_assert_true(json_node_equal(first, replay));
		sub = venture_database_get(f->db, VENTURE_TYPE_CUSTOMER_SUBSCRIPTION, json_object_get_int_member(receipt, "subscription_id"), &error);
		g_assert_no_error(error);
		g_object_get(sub, "external-id", &identity, NULL);
		g_clear_pointer(&formatted, g_free);
		formatted = g_strdup_printf("hosted:%" G_GINT64_FORMAT, f->business);
		g_assert_cmpstr(identity, ==, formatted);
	}
	venture_query_set_organization(query, f->billing);
	invoices = venture_database_find(f->db, query, &error); g_assert_no_error(error);
	g_assert_cmpuint(invoices->len, ==, 0);
	{
		g_autofree gchar *collision = g_strdup_printf("{\"organization_id\":%" G_GINT64_FORMAT ",\"plan_code\":\"example\",\"idempotency_key\":\"hosted:%" G_GINT64_FORMAT ":enroll\"}", f->business, f->business);
		g_autoptr(JsonNode) refused = call(f, "/api/v1/lightsite/billing/subscriptions", collision, 422);
	}
}
static void test_activation(Fixture *f, gconstpointer unused)
{
	g_autoptr(VentureEntity) customer = g_object_new(VENTURE_TYPE_COMPANY, "name", "Example customer", NULL);
	g_autoptr(VentureEntity) price = venture_database_get(f->db, VENTURE_TYPE_PLAN_PRICE, f->price, NULL);
	g_autoptr(VentureEntity) start = g_object_new(VENTURE_TYPE_BILLING_REQUEST, "action", "start", NULL);
	g_autoptr(VentureEntity) activate = g_object_new(VENTURE_TYPE_BILLING_REQUEST, "action", "activate", NULL);
	g_autoptr(GDateTime) now = venture_time_now();
	gint64 subscription = 0;
	(void)unused;
	venture_entity_set_organization_id(customer, f->billing); save(f, customer);
	g_object_set(price, "trial-days", (gint64)14, NULL); save(f, price);
	venture_entity_set_organization_id(start, f->billing);
	g_object_set(start, "company-id", venture_entity_get_id(customer), "plan-price-id", f->price, "at", now, NULL);
	save(f, start);
	g_object_get(start, "subscription-id", &subscription, NULL);
	venture_entity_set_organization_id(activate, f->billing);
	g_object_set(activate, "subscription-id", subscription, "at", now, NULL);
	save(f, activate);
}
static void test_publish_without_card(Fixture *f, gconstpointer unused)
{
	g_autofree gchar *enroll = g_strdup_printf("{\"organization_id\":%" G_GINT64_FORMAT ",\"plan_price_id\":%" G_GINT64_FORMAT "}", f->business, f->price);
	g_autofree gchar *body = g_strdup_printf("{\"organization_id\":%" G_GINT64_FORMAT "}", f->business);
	g_autoptr(JsonNode) enrollment = call(f, "/api/v1/lightsite/billing/enroll", enroll, 201);
	g_autoptr(JsonNode) first = call(f, "/api/v1/lightsite/billing/publish", body, 200);
	g_autoptr(JsonNode) second = call(f, "/api/v1/lightsite/billing/publish", body, 200);
	JsonObject *a = json_node_get_object(first), *b = json_node_get_object(second);
	(void)unused;
	g_assert_cmpstr(json_object_get_string_member(a, "state"), ==, "awaiting_card");
	g_assert_cmpstr(json_object_get_string_member(a, "go_live_at"), ==, json_object_get_string_member(b, "go_live_at"));
	g_assert_cmpint(json_object_get_int_member(a, "invoice_id"), ==, 0);
}
static void test_guarantee(Fixture *f, gconstpointer unused)
{
	gboolean zero = unused && (!strcmp(unused, "zero") || !strcmp(unused, "ineligible"));
	g_autofree gchar *enroll = g_strdup_printf("{\"organization_id\":%" G_GINT64_FORMAT ",\"plan_price_id\":%" G_GINT64_FORMAT "}", f->business, f->price);
	g_autofree gchar *publish = g_strdup_printf("{\"organization_id\":%" G_GINT64_FORMAT "}", f->business);
	g_autofree gchar *body = g_strdup_printf("{\"organization_id\":%" G_GINT64_FORMAT ",\"shortfall\":\"%s USD\",\"eligible\":%s,\"measurement\":\"example-measurement\"}",
		f->business, unused && !strcmp(unused, "zero") ? "0" : "100", unused && !strcmp(unused, "ineligible") ? "false" : "true");
	g_autoptr(JsonNode) enrolled = call(f, "/api/v1/lightsite/billing/enroll", enroll, 201);
	g_autoptr(JsonNode) published = call(f, "/api/v1/lightsite/billing/publish", publish, 200);
	g_autoptr(JsonNode) early = call(f, "/api/v1/lightsite/billing/guarantee", body, 409);
	g_autoptr(JsonNode) first = NULL, replay = NULL;
	g_autoptr(GDateTime) now = venture_time_now(), ago = g_date_time_add_days(now, -91);
	g_autofree gchar *date = venture_time_to_string(ago);
	g_autofree gchar *sql = g_strdup_printf("UPDATE lightsite_billing_receipts SET result='{\"go_live_at\":\"%s\"}' WHERE business_id=%" G_GINT64_FORMAT " AND outcome='publish'", date, f->business);
	g_autoptr(GError) error = NULL;
	JsonObject *a, *b;
	(void)unused;
	/* Advance retained fixture time; production callers cannot edit receipts. */
	g_assert_true(venture_database_execute(f->db, sql, NULL, &error)); g_assert_no_error(error);
	first = call(f, "/api/v1/lightsite/billing/guarantee", body, 200);
	replay = call(f, "/api/v1/lightsite/billing/guarantee", body, 200);
	a = json_node_get_object(first); b = json_node_get_object(replay);
	{
		g_autofree gchar *path = g_strdup_printf("/api/v1/lightsite/billing/%" G_GINT64_FORMAT "/notifications", f->business);
		g_autoptr(JsonNode) notices = call(f, path, NULL, 200);
		JsonArray *events = json_object_get_array_member(json_node_get_object(notices), "events");
		guint n;
		gboolean found = FALSE;
		for (n = 0; n < json_array_get_length(events); n++) {
			JsonObject *notice = json_array_get_object_element(events, n);
			if (!g_strcmp0(json_object_get_string_member(notice, "kind"), "guarantee")) {
				g_assert_cmpstr(json_object_get_string_member(notice, "state"), ==, unused && !strcmp(unused, "ineligible") ? "ineligible" : zero ? "met" : "credited");
				found = TRUE;
			}
		}
		g_assert_true(found);
	}

	if (zero) g_assert_cmpint(json_object_get_int_member(a, "credit_id"), ==, 0);
	else g_assert_cmpint(json_object_get_int_member(a, "credit_id"), >, 0);
	g_assert_cmpint(json_object_get_int_member(a, "credit_id"), ==, json_object_get_int_member(b, "credit_id"));
	g_assert_cmpstr(json_object_get_string_member(json_object_get_object_member(a, "credit"), "amount"), ==,
		zero ? "0.00" : unused && !strcmp(unused, "annual") ? "2.50" : "30.00");
	{
		g_autofree gchar *changed = g_strdup_printf("{\"organization_id\":%" G_GINT64_FORMAT ",\"shortfall\":\"100 USD\",\"eligible\":true,\"measurement\":\"second-measurement\"}", f->business);
		g_autoptr(JsonNode) refused = call(f, "/api/v1/lightsite/billing/guarantee", changed, 409);
		g_autoptr(VentureQuery) credits = venture_query_new(VENTURE_TYPE_CUSTOMER_CREDIT);
		g_autoptr(GPtrArray) rows = NULL;
		venture_query_set_organization(credits, f->billing);
		rows = venture_database_find(f->db, credits, &error); g_assert_no_error(error);
		g_assert_cmpuint(rows->len, ==, zero ? 0 : 1);
		if (!zero) {
			gint64 customer = 0;
			g_object_get(g_ptr_array_index(rows, 0), "customer-id", &customer, NULL);
			g_assert_cmpint(customer, ==, json_object_get_int_member(json_node_get_object(enrolled), "company_id"));
		}
	}
}
/* What the owner actually paid for the plan in the window: settled payments
 * against the subscription's invoices, less refunds, never invoices merely
 * issued. Paid and made back share the enrolled currency. */
static const gchar *money_member(JsonNode *answer, const gchar *member)
{
	JsonObject *money = json_object_get_object_member(json_node_get_object(answer), member);
	g_assert_nonnull(money);
	g_assert_cmpstr(json_object_get_string_member(money, "currency"), ==, "USD");
	return json_object_get_string_member(money, "amount");
}
static void test_made_back_paid(Fixture *f, gconstpointer unused)
{
	g_autofree gchar *enroll = g_strdup_printf("{\"organization_id\":%" G_GINT64_FORMAT ",\"plan_price_id\":%" G_GINT64_FORMAT "}", f->business, f->price);
	g_autofree gchar *body = g_strdup_printf("{\"organization_id\":%" G_GINT64_FORMAT "}", f->business);
	g_autofree gchar *path = g_strdup_printf("/api/v1/lightsite/billing/%" G_GINT64_FORMAT "/made-back", f->business);
	g_autoptr(JsonNode) enrolled = call(f, "/api/v1/lightsite/billing/enroll", enroll, 201);
	g_autoptr(JsonNode) published = call(f, "/api/v1/lightsite/billing/publish", body, 200);
	g_autoptr(JsonNode) issued = call(f, path, NULL, 200);
	g_autoptr(GError) error = NULL;
	g_autoptr(GDateTime) now = venture_time_now();
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_PAYMENT_ALLOCATION);
	g_autoptr(GPtrArray) allocations = NULL;
	g_autoptr(VentureEntity) activate = g_object_new(VENTURE_TYPE_BILLING_REQUEST, "action", "activate", NULL);
	g_autoptr(VentureQuery) events = venture_query_new(VENTURE_TYPE_SUBSCRIPTION_EVENT);
	g_autoptr(GPtrArray) issued_events = NULL;
	gint64 invoice = 0;
	guint i;
	(void)unused; (void)published;
	/* No card was saved, so publication issued nothing; issue the first bill. */
	venture_entity_set_organization_id(activate, f->billing);
	g_object_set(activate, "subscription-id", json_object_get_int_member(json_node_get_object(enrolled), "subscription_id"), "at", now, NULL);
	save(f, activate);
	venture_query_set_organization(events, f->billing);
	issued_events = venture_database_find(f->db, events, &error); g_assert_no_error(error);
	for (i = 0; i < issued_events->len; i++) {
		gint64 candidate = 0;
		g_object_get(g_ptr_array_index(issued_events, i), "invoice-id", &candidate, NULL);
		if (candidate > 0) invoice = candidate;
	}
	/* Issued is not paid. */
	g_assert_cmpint(invoice, >, 0);
	g_clear_pointer(&issued, json_node_unref); issued = call(f, path, NULL, 200);
	g_assert_cmpstr(money_member(issued, "paid"), ==, "0.00");
	g_assert_true(venture_settlement_service_settle_invoice(venture_settlement_service_get(f->db), invoice, now, NULL, &error));
	g_assert_no_error(error);
	{
		g_autoptr(JsonNode) settled = call(f, path, NULL, 200);
		g_assert_cmpstr(money_member(settled, "paid"), ==, "10.00");
		g_assert_cmpstr(money_member(settled, "made_back"), ==, "0.00");
	}
	/* A refund of part of it comes off what was paid. */
	venture_query_set_organization(query, f->billing);
	venture_query_add_filter_int(query, "invoice-id", VENTURE_FILTER_OP_EQ, invoice, NULL);
	allocations = venture_database_find(f->db, query, &error); g_assert_no_error(error);
	g_assert_cmpuint(allocations->len, ==, 1);
	{
		g_autoptr(VentureEntity) refund = g_object_new(VENTURE_TYPE_REFUND, "organization-id", f->billing,
			"customer-id", json_object_get_int_member(json_node_get_object(enrolled), "company_id"),
			"allocation-id", venture_entity_get_id(g_ptr_array_index(allocations, 0)), "date", now, NULL);
		g_autoptr(JsonNode) refunded = NULL;
		g_assert_true(venture_entity_set_field_from_string(refund, "amount", "4 USD", &error)); g_assert_no_error(error);
		save(f, refund);
		refunded = call(f, path, NULL, 200);
		g_assert_cmpstr(money_member(refunded, "paid"), ==, "6.00");
	}
}
static void test_made_back(Fixture *f, gconstpointer unused)
{
	g_autofree gchar *enroll = g_strdup_printf("{\"organization_id\":%" G_GINT64_FORMAT ",\"plan_price_id\":%" G_GINT64_FORMAT "}", f->business, f->price);
	g_autofree gchar *body = g_strdup_printf("{\"organization_id\":%" G_GINT64_FORMAT "}", f->business);
	g_autofree gchar *path = g_strdup_printf("/api/v1/lightsite/billing/%" G_GINT64_FORMAT "/made-back", f->business);
	g_autoptr(JsonNode) enrolled = call(f, "/api/v1/lightsite/billing/enroll", enroll, 201);
	g_autoptr(JsonNode) published = call(f, "/api/v1/lightsite/billing/publish", body, 200);
	g_autoptr(JsonNode) answer = call(f, path, NULL, 200);
	(void)unused;
	g_assert_cmpstr(json_object_get_string_member(json_object_get_object_member(json_node_get_object(answer), "made_back"), "amount"), ==, "0.00");
	{
		g_autoptr(GError) error = NULL;
		g_autoptr(GDateTime) now = venture_time_now();
		g_autoptr(VentureEntity) form = g_object_new(VENTURE_TYPE_LEAD_FORM, "name", "Example enquiries", "active", TRUE, NULL);
		g_autoptr(VentureEntity) site = g_object_new(VENTURE_TYPE_ATTRIBUTION_SITE, "name", "Example site",
			"origin", "https://site.example.test", "external-site-id", "example-site", "external-tenant-id", "example-tenant", "consent-policy", "analytics-v1", "active", TRUE, NULL);
		g_autoptr(JsonNode) settings = venture_json_parse("{\"tenant_id\":\"example-tenant\",\"environment\":\"test\",\"signing_secret\":\"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\"}", &error);
		g_autoptr(GBytes) key = g_bytes_new_take(g_malloc0(32), 32);
		g_autoptr(VentureIntegrationConnection) connection = NULL;
		g_autoptr(JsonObject) payload = json_object_new(), fields = json_object_new(), options = json_object_new();
		g_autoptr(VentureAttributionSubmission) capture = NULL;
		g_autoptr(VentureEntity) lead = NULL, converted = NULL, deal = NULL, won_stage = NULL;
		g_autoptr(VentureDeal) won = NULL;
		g_autoptr(VentureQuery) stages = venture_query_new(VENTURE_TYPE_PIPELINE_STAGE);
		gint64 lead_id = 0, deal_id = 0;
		g_assert_no_error(error);
		venture_entity_set_organization_id(form, f->business); save(f, form);
		g_assert_true(venture_integration_service_set_key(venture_integration_service_get(f->db), key, &error));
		connection = venture_attribution_settings_configure(f->db, f->business, settings, 0, 0, NULL, &error); g_assert_no_error(error);
		venture_entity_set_organization_id(site, f->business);
		g_object_set(site, "lead-form-id", venture_entity_get_id(form), "connection-id", venture_entity_get_id(VENTURE_ENTITY(connection)), NULL); save(f, site);
		json_object_set_int_member(payload, "version", 1); json_object_set_string_member(payload, "submission_id", "example-enquiry");
		json_object_set_string_member(fields, "name", "Example buyer"); json_object_set_string_member(fields, "email", "buyer@example.test");
		json_object_set_string_member(fields, "message", "Please send a quote"); json_object_set_object_member(payload, "fields", json_object_ref(fields));
		if (unused) capture = venture_attribution_service_capture(venture_attribution_service_get(f->db), venture_entity_get_uuid(site), "https://site.example.test", payload, now, &error);
		if (!unused || !g_strcmp0(unused, "mixed")) {
			g_autoptr(JsonNode) envelope = json_node_new(JSON_NODE_OBJECT);
			g_autofree gchar *text = NULL, *material = NULL, *signature = NULL;
			g_autofree gchar *timestamp = g_strdup_printf("%" G_GINT64_FORMAT, g_date_time_to_unix(now));
			g_autoptr(GBytes) bytes = NULL;
			const gchar *fixture_secret = json_object_get_string_member(json_node_get_object(settings), "signing_secret");
			g_clear_object(&capture);
			json_object_set_string_member(payload, "tenant_id", "example-tenant");
			json_object_set_string_member(payload, "site_id", "example-site");
			json_object_set_string_member(payload, "origin", "https://site.example.test");
			json_node_set_object(envelope, payload); text = venture_json_to_string(envelope, FALSE);
			material = g_strdup_printf("%s\n%s", timestamp, text);
			signature = g_compute_hmac_for_string(G_CHECKSUM_SHA256, (const guchar *)fixture_secret, strlen(fixture_secret), material, -1);
			bytes = g_bytes_new(text, strlen(text));
			capture = venture_attribution_service_receive(venture_attribution_service_get(f->db), venture_entity_get_uuid(site),
				venture_entity_get_id(VENTURE_ENTITY(connection)), timestamp, signature, bytes, now, &error);
		}
		g_assert_no_error(error); g_assert_nonnull(capture); g_object_get(capture, "lead-id", &lead_id, NULL);
		lead = venture_database_get(f->db, VENTURE_TYPE_LEAD, lead_id, &error); g_assert_no_error(error);
		g_object_set(lead, "status", VENTURE_LEAD_QUALIFIED, NULL); save(f, lead);
		json_object_set_boolean_member(options, "deal", TRUE);
		converted = venture_lead_service_convert(venture_database_get_lead_service(f->db), lead, options, NULL, &error); g_assert_no_error(error);
		g_object_get(converted, "converted-deal-id", &deal_id, NULL);
		deal = venture_database_get(f->db, VENTURE_TYPE_DEAL, deal_id, &error); g_assert_no_error(error);
		g_assert_true(venture_entity_set_field_from_string(deal, "value", "20 USD", &error)); save(f, deal);
		venture_query_set_organization(stages, f->business); venture_query_add_filter_string(stages, "kind", VENTURE_FILTER_OP_EQ, "won", NULL);
		won_stage = venture_database_find_one(f->db, stages, &error); g_assert_no_error(error); g_assert_nonnull(won_stage);
		won = venture_deal_service_move_stage(venture_database_get_deal_service(f->db), VENTURE_DEAL(deal), venture_entity_get_id(won_stage), "Accepted", NULL, &error);
		g_assert_no_error(error); g_assert_nonnull(won);
		g_clear_pointer(&answer, json_node_unref); answer = call(f, path, NULL, 200);
		g_assert_cmpstr(json_object_get_string_member(json_object_get_object_member(json_node_get_object(answer), "made_back"), "amount"), ==, unused ? "0.00" : "20.00");
		g_test_message("Only a retained signed hosted acquisition contributes won value");
		if (!unused) {
			g_autoptr(VentureQuery) account_query = venture_query_new(VENTURE_TYPE_ACCOUNT);
			g_autoptr(GPtrArray) accounts = NULL;
			g_autoptr(VentureEntity) quote = g_object_new(VENTURE_TYPE_QUOTE, "number", "EXAMPLE-1", "currency", "USD", NULL);
			g_autoptr(VentureEntity) line = g_object_new(VENTURE_TYPE_QUOTE_LINE, "description", "Example work", NULL);
			gint64 company = 0;
			guint i;
			const gchar *actions[] = { "send", "accept" };
			venture_query_set_organization(account_query, f->billing);
			accounts = venture_database_find(f->db, account_query, &error); g_assert_no_error(error);
			for (i = 0; i < accounts->len; i++) {
				g_autofree gchar *code = NULL;
				gint kind = 0;
				g_autoptr(VentureEntity) account = NULL;
				g_object_get(g_ptr_array_index(accounts, i), "code", &code, "kind", &kind, NULL);
				account = g_object_new(VENTURE_TYPE_ACCOUNT, "name", "Example account", "code", code, "kind", kind, "active", TRUE, NULL);
				venture_entity_set_organization_id(account, f->business); save(f, account);
			}
			g_object_get(converted, "converted-company-id", &company, NULL);
			venture_entity_set_organization_id(quote, f->business);
			g_object_set(quote, "company-id", company, "deal-id", deal_id, NULL); save(f, quote);
			venture_entity_set_organization_id(line, f->business);
			g_object_set(line, "quote-id", venture_entity_get_id(quote), NULL);
			g_assert_true(venture_entity_set_field_from_string(line, "quantity", "1", &error));
			g_assert_true(venture_entity_set_field_from_string(line, "unit-price", "15 USD", &error)); save(f, line);
			for (i = 0; i < G_N_ELEMENTS(actions); i++) {
				g_autoptr(VentureEntity) current = venture_database_get(f->db, VENTURE_TYPE_QUOTE, venture_entity_get_id(quote), &error);
				g_autoptr(VentureEntity) action = g_object_new(VENTURE_TYPE_QUOTE_ACTION, "quote-id", venture_entity_get_id(quote),
					"action", actions[i], "expected-version", venture_entity_get_version(current), "accepted-by", "Example buyer", NULL);
				venture_entity_set_organization_id(action, f->business); save(f, action);
			}
			g_clear_pointer(&answer, json_node_unref); answer = call(f, path, NULL, 200);
			g_assert_cmpstr(json_object_get_string_member(json_object_get_object_member(json_node_get_object(answer), "invoiced"), "amount"), ==, "15.00");
			g_assert_cmpstr(json_object_get_string_member(json_object_get_object_member(json_node_get_object(answer), "overlap"), "amount"), ==, "15.00");
			g_assert_cmpstr(json_object_get_string_member(json_object_get_object_member(json_node_get_object(answer), "made_back"), "amount"), ==, "20.00");
			g_test_message("Same-day won job and accepted quote invoice count once, including a calendar-dated invoice");
		}
	}
}
static void test_boundary(Fixture *f, gconstpointer unused)
{
	g_autofree gchar *body = g_strdup_printf("{\"organization_id\":%" G_GINT64_FORMAT ",\"plan_price_id\":%" G_GINT64_FORMAT "}", f->business, f->price);
	guint i;
	(void)unused;
	for (i = 0; i < 2; i++) {
		g_autoptr(VentureApiToken) token = venture_api_token_new();
		g_autoptr(JsonNode) denied = NULL;
		g_object_set(token, "name", "Limited fixture", "user-id", i ? f->admin : f->owner,
			"role", i ? VENTURE_USER_ROLE_VIEWER : VENTURE_USER_ROLE_EDITOR, NULL);
		g_free(f->token); f->token = venture_api_token_generate(token); save(f, VENTURE_ENTITY(token));
		denied = call(f, "/api/v1/lightsite/billing/enroll", body, 403);
		{
			g_autofree gchar *path = g_strdup_printf("/api/v1/lightsite/billing/%" G_GINT64_FORMAT "/notifications", f->business);
			g_autoptr(JsonNode) no_events = call(f, path, NULL, 403);
		}
		{
			g_autofree gchar *cancel = g_strdup_printf("{\"organization_id\":%" G_GINT64_FORMAT "}", f->business);
			g_autoptr(JsonNode) no_cancel = call(f, "/api/v1/lightsite/billing/cancel", cancel, 403);
		}
		{
			g_autofree gchar *prepaid = g_strdup_printf("{\"organization_id\":%" G_GINT64_FORMAT ",\"plan_price_id\":%" G_GINT64_FORMAT ",\"payment_path\":\"single\"}", f->business, f->price);
			g_autoptr(JsonNode) no_prepay = call(f, "/api/v1/lightsite/billing/prepay", prepaid, 403);
		}
	}
}
static void test_prepaid_enrollment(Fixture *f, gconstpointer unused)
{
	g_autofree gchar *body = g_strdup_printf("{\"organization_id\":%" G_GINT64_FORMAT ",\"plan_price_id\":%" G_GINT64_FORMAT ",\"payment_path\":\"installments\"}", f->business, f->price);
	g_autoptr(JsonNode) first = call(f, "/api/v1/lightsite/billing/prepay", body, 201);
	g_autoptr(JsonNode) replay = call(f, "/api/v1/lightsite/billing/prepay", body, 200);
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_INVOICE);
	g_autoptr(GPtrArray) invoices = NULL;
	g_autoptr(GError) error = NULL;
	JsonObject *object = json_node_get_object(first);
	(void)unused;
	g_assert_cmpint(json_object_get_int_member(object, "term_months"), ==, 24);
	g_assert_false(json_object_has_member(object, "charge_due_at"));
	g_assert_cmpstr(json_object_get_string_member(json_object_get_object_member(object, "total"), "amount"), ==, "20.00");
	g_assert_cmpint(json_object_get_int_member(object, "subscription_id"), ==,
		json_object_get_int_member(json_node_get_object(replay), "subscription_id"));
	{
		g_autoptr(GDateTime) now = venture_time_now(), later = g_date_time_add_days(now, 15);
		g_autoptr(VentureEntity) renew = g_object_new(VENTURE_TYPE_BILLING_REQUEST,
			"action", "renew", "subscription-id", json_object_get_int_member(object, "subscription_id"), "at", later, NULL);
		venture_entity_set_organization_id(renew, f->billing); save(f, renew);
		g_clear_object(&renew);
		renew = g_object_new(VENTURE_TYPE_BILLING_REQUEST, "action", "renew-sweep", "at", later, NULL);
		venture_entity_set_organization_id(renew, f->billing); save(f, renew);
	}
	venture_query_set_organization(query, f->billing);
	invoices = venture_database_find(f->db, query, &error); g_assert_no_error(error);
	g_assert_cmpuint(invoices->len, ==, 0);
}
static void test_prepaid_term_end(Fixture *f, gconstpointer unused)
{
	g_autofree gchar *body = g_strdup_printf("{\"organization_id\":%" G_GINT64_FORMAT ",\"plan_price_id\":%" G_GINT64_FORMAT ",\"payment_path\":\"single\"}", f->business, f->price);
	g_autoptr(JsonNode) enrolled = call(f, "/api/v1/lightsite/billing/prepay", body, 201);
	g_autoptr(GDateTime) now = venture_time_now();
	g_autoptr(VentureEntity) issue = g_object_new(VENTURE_TYPE_BILLING_REQUEST, "action", "prepay",
		"subscription-id", json_object_get_int_member(json_node_get_object(enrolled), "subscription_id"), "at", now, NULL);
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_INVOICE);
	g_autoptr(GPtrArray) invoices = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) sub = NULL;
	gint state = 0;
	(void)unused;
	venture_entity_set_organization_id(issue, f->billing); save(f, issue);
	sub = venture_database_get(f->db, VENTURE_TYPE_CUSTOMER_SUBSCRIPTION,
		json_object_get_int_member(json_node_get_object(enrolled), "subscription_id"), &error);
	g_assert_no_error(error);
	{
		g_autoptr(GDateTime) end = NULL, later = NULL;
		g_autoptr(VentureEntity) sweep = NULL;
		gboolean scheduled = FALSE;
		g_object_get(sub, "current-period-end", &end, "cancel-at-period-end", &scheduled, NULL);
		g_assert_true(scheduled); g_assert_nonnull(end);
		later = g_date_time_add_days(end, 1);
		sweep = g_object_new(VENTURE_TYPE_BILLING_REQUEST, "action", "renew-sweep", "at", later, NULL);
		venture_entity_set_organization_id(sweep, f->billing); save(f, sweep);
	}
	g_clear_object(&sub);
	sub = venture_database_get(f->db, VENTURE_TYPE_CUSTOMER_SUBSCRIPTION,
		json_object_get_int_member(json_node_get_object(enrolled), "subscription_id"), &error);
	g_assert_no_error(error); g_object_get(sub, "status", &state, NULL); g_assert_cmpint(state, ==, 4);
	venture_query_set_organization(query, f->billing);
	invoices = venture_database_find(f->db, query, &error); g_assert_no_error(error);
	g_assert_cmpuint(invoices->len, ==, 1);
	g_test_message("Prepaid term: one invoice, then the due renewal ends the subscription");
}
static void test_prepaid_isk_shares(Fixture *f, gconstpointer unused)
{
	g_autoptr(VentureEntity) current = venture_database_get(f->db, VENTURE_TYPE_PLAN_PRICE, f->price, NULL);
	g_autoptr(VentureEntity) price = g_object_new(VENTURE_TYPE_PLAN_PRICE, "currency", "MGA", "active", TRUE, NULL);
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) refused = NULL, accepted = NULL, setup = NULL;
	g_autofree gchar *bad = NULL, *good = NULL;
	gint64 plan_id = 0;
	(void)unused;
	g_object_get(current, "plan-id", &plan_id, NULL);
	venture_entity_set_organization_id(price, f->billing);
	g_object_set(price, "plan-id", plan_id, NULL);
	g_assert_true(venture_entity_set_field_from_string(price, "interval", "year", &error));
	g_assert_true(venture_entity_set_field_from_string(price, "amount", "10.00 MGA", &error));
	g_assert_no_error(error); save(f, price);
	bad = g_strdup_printf("{\"organization_id\":%" G_GINT64_FORMAT ",\"plan_price_id\":%" G_GINT64_FORMAT ",\"payment_path\":\"split\",\"shares\":[10,1990]}", f->business, venture_entity_get_id(price));
	refused = call(f, "/api/v1/lightsite/billing/prepay", bad, 422);
	g_assert_nonnull(refused);
	g_clear_object(&price);
	price = g_object_new(VENTURE_TYPE_PLAN_PRICE, "currency", "ISK", "active", TRUE, NULL);
	venture_entity_set_organization_id(price, f->billing);
	g_object_set(price, "plan-id", plan_id, NULL);
	g_assert_true(venture_entity_set_field_from_string(price, "interval", "year", &error));
	g_assert_true(venture_entity_set_field_from_string(price, "amount", "1000 ISK", &error));
	g_assert_no_error(error); save(f, price);
	good = g_strdup_printf("{\"organization_id\":%" G_GINT64_FORMAT ",\"plan_price_id\":%" G_GINT64_FORMAT ",\"payment_path\":\"split\",\"shares\":[400,1600]}", f->business, venture_entity_get_id(price));
	accepted = call(f, "/api/v1/lightsite/billing/prepay", good, 201);
	g_assert_cmpint(json_array_get_int_element(json_object_get_array_member(json_node_get_object(accepted), "shares"), 0), ==, 400);
	g_assert_cmpint(json_array_get_int_element(json_object_get_array_member(json_node_get_object(accepted), "shares"), 1), ==, 1600);
	{
		g_autoptr(VentureMoney) total = venture_money_new(2000, "ISK", 0);
		g_autoptr(VentureMoney) shown = NULL;
		gint64 units = 0;
		g_assert_true(venture_stripe_charge_units(total, &units, &error)); g_assert_no_error(error);
		g_assert_cmpint(units, ==, 200000);
		shown = venture_stripe_money_from_charge_units(10000, "ISK");
		g_assert_nonnull(shown);
		g_assert_cmpstr(venture_money_to_string(shown), ==, "100.00 ISK");
	}
	setup = venture_lightsite_billing_setup(f->context, f->billing, f->business, &error);
	g_assert_null(setup); g_assert_nonnull(error);
	g_assert_null(strstr(error->message, "share")); g_assert_null(strstr(error->message, "Share"));
	g_test_message("ISK shares stay minor units and scale to Stripe charge units before collection");
}
static void test_prepaid_terms(Fixture *f, gconstpointer annual)
{
	g_autofree gchar *body = NULL;
	g_autoptr(JsonNode) answer = NULL;
	if (!annual) {
		body = g_strdup_printf("{\"organization_id\":%" G_GINT64_FORMAT ",\"plan_price_id\":%" G_GINT64_FORMAT ",\"payment_path\":\"single\"}", f->business, f->price);
		answer = call(f, "/api/v1/lightsite/billing/prepay", body, 422);
		return;
	}
	body = g_strdup_printf("{\"organization_id\":%" G_GINT64_FORMAT ",\"plan_price_id\":%" G_GINT64_FORMAT ",\"payment_path\":\"split\",\"shares\":[500,700,700]}", f->business, f->price);
	answer = call(f, "/api/v1/lightsite/billing/prepay", body, 422);
	g_clear_pointer(&body, g_free); g_clear_pointer(&answer, json_node_unref);
	body = g_strdup_printf("{\"organization_id\":%" G_GINT64_FORMAT ",\"plan_price_id\":%" G_GINT64_FORMAT ",\"payment_path\":\"split\",\"shares\":[500,700,800]}", f->business, f->price);
	answer = call(f, "/api/v1/lightsite/billing/prepay", body, 201);
	g_assert_cmpuint(json_array_get_length(json_object_get_array_member(json_node_get_object(answer), "shares")), ==, 3);
	g_clear_pointer(&answer, json_node_unref);
	answer = call(f, "/api/v1/lightsite/billing/prepay", body, 200);
	g_clear_pointer(&body, g_free); g_clear_pointer(&answer, json_node_unref);
	body = g_strdup_printf("{\"organization_id\":%" G_GINT64_FORMAT ",\"plan_price_id\":%" G_GINT64_FORMAT ",\"payment_path\":\"split\",\"shares\":[600,600,800]}", f->business, f->price);
	answer = call(f, "/api/v1/lightsite/billing/prepay", body, 409);
}

#include "test-hosted-window.inc"
#include "test-hosted-cancel.inc"
#include "test-hosted-notifications.inc"
#include "test-hosted-publication.inc"
#include "test-hosted-switch.inc"

/* A business signed up for the enrollment cost test, by @n. */
static gint64 signed_up(Fixture *f, guint n)
{
	g_autofree gchar *body = g_strdup_printf("{\"idempotency_key\":\"enroll-cost-%u\",\"email\":\"owner%u@example.test\","
		"\"issuer\":\"https://id.example.test\",\"subject\":\"enroll-cost-%u\",\"business_name\":\"Business %u\","
		"\"first_name\":\"Alex\",\"last_name\":\"Example\"}", n, n, n, n);
	g_autoptr(JsonNode) business = call(f, "/api/v1/lightsite/signups", body, 201);
	return json_object_get_int_member(json_node_get_object(business), "organization_id");
}

/*
 * One enrollment's own cost, as the request pipeline reports it: the
 * statements and streamed rows of the enroll request's fiber alone.
 *
 * Not venture_database_get_statement_count() around the call: that counts
 * every statement on the database, and since #98 step 5 the main loop
 * keeps running while a request is parked on a statement, so a timer's
 * fiber could land one inside the window -- 130 == 129 once under make
 * -j20 test (ticket #143). The database-wide count is still returned, so
 * a test can show that something else did run in the window.
 */
typedef struct {
	guint64 statements;
	guint64 rows;
	guint answered;
	/* Set by test_enroll_cost_ignores_background(): run one statement on
	 * another fiber while the enroll request is in flight. */
	VentureDatabase *inject;
	gboolean background_ran;
} EnrollWatch;

static EnrollWatch enroll_watch;

static void enroll_cost_seen(HtmxRequest *request, guint64 statements, guint64 rows, gpointer data)
{
	EnrollWatch *watch = data;
	if (0 != g_strcmp0(htmx_request_get_path(request), "/api/v1/lightsite/billing/enroll")) return;
	watch->statements = statements;
	watch->rows = rows;
	watch->answered++;
}

/* A timer's work, as far as the database can tell: a fiber of its own. */
static void background_statement(gpointer data)
{
	EnrollWatch *watch = data;
	g_autoptr(GError) error = NULL;
	OrmResult *result = venture_database_query_raw(watch->inject, "SELECT 1", NULL, &error);
	g_assert_no_error(error);
	g_clear_object(&result);
	watch->background_ran = TRUE;
}

/* On the enroll request's fiber, just before its route: start the
 * background work, which runs while the request is still in flight. */
static void inject_background(HtmxRequest *request, gpointer data)
{
	EnrollWatch *watch = data;
	if (NULL == watch->inject || 0 != g_strcmp0(htmx_request_get_path(request), "/api/v1/lightsite/billing/enroll")) return;
	g_assert_true(venture_fiber_spawn(watch->inject, background_statement, watch, NULL));
}

/* What one enrollment sends and builds, as statements and streamed rows;
 * @database_statements, when given, is everything the database sent from
 * before the call until the request's own work and any it injected ended. */
static void enroll_cost_counted(Fixture *f, gint64 business, guint64 *statements, guint64 *rows, guint64 *database_statements)
{
	g_autofree gchar *body = g_strdup_printf("{\"organization_id\":%" G_GINT64_FORMAT ",\"plan_price_id\":%" G_GINT64_FORMAT "}",
		business, f->price);
	g_autoptr(JsonNode) answer = NULL;
	guint64 sent = venture_database_get_statement_count(f->db);
	enroll_watch.answered = 0;
	enroll_watch.background_ran = FALSE;
	venture_web_later_set_cost_hook(enroll_cost_seen, &enroll_watch);
	answer = call(f, "/api/v1/lightsite/billing/enroll", body, 201);
	venture_web_later_set_cost_hook(NULL, NULL);
	/* Injected work must have run before the window closes, or it proves
	 * nothing: it waits for the request's writer turn, so it may still be
	 * queued when the answer arrives. */
	while (NULL != enroll_watch.inject && !enroll_watch.background_ran) g_main_context_iteration(NULL, TRUE);
	g_assert_cmpuint(enroll_watch.answered, ==, 1);
	*statements = enroll_watch.statements;
	*rows = enroll_watch.rows;
	if (NULL != database_statements) *database_statements = venture_database_get_statement_count(f->db) - sent;
}

static void enroll_cost(Fixture *f, gint64 business, guint64 *statements, guint64 *rows)
{
	enroll_cost_counted(f, business, statements, rows, NULL);
}

/* Enrollment answers the sign-up's plan step inside the daemon's and the
 * ui's 10 s timeouts, on a hosted install whose one loop serves every
 * business. Its own work must not grow with the install: the twelfth
 * business enrolls in the same statements, building the same rows, as the
 * second. (Past the timeout on staging it was queued behind other work on
 * that loop; that is not this route's to fix, but this keeps the route
 * from adding to it.) */
static void test_enroll_cost_is_local(Fixture *f, gconstpointer unused)
{
	guint64 first_statements, first_rows, later_statements, later_rows;
	guint i;
	(void)unused;
	enroll_cost(f, f->business, &first_statements, &first_rows);
	enroll_cost(f, signed_up(f, 0), &first_statements, &first_rows);
	for (i = 1; i <= 10; i++) {
		guint64 ignored_statements, ignored_rows;
		enroll_cost(f, signed_up(f, i), &ignored_statements, &ignored_rows);
	}
	enroll_cost(f, signed_up(f, 11), &later_statements, &later_rows);
	g_test_message("enroll: %" G_GUINT64_FORMAT " statements and %" G_GUINT64_FORMAT " rows second, "
		"%" G_GUINT64_FORMAT " and %" G_GUINT64_FORMAT " twelfth", first_statements, first_rows, later_statements, later_rows);
	g_assert_cmpuint(first_statements, >, 0);
	g_assert_cmpuint(later_statements, ==, first_statements);
	g_assert_cmpuint(later_rows, ==, first_rows);
}

/* The cost is the request's own: a statement another fiber sends while
 * the enrollment is in flight -- a timer's, say -- is in the database's
 * count for that window and not in the request's (ticket #143). Without
 * the per-fiber tally this test's second figure would differ by one. */
static void test_enroll_cost_ignores_background(Fixture *f, gconstpointer unused)
{
	guint64 first_statements, first_rows, quiet_database, statements, rows, database;
	(void)unused;
	enroll_cost(f, f->business, &first_statements, &first_rows);
	enroll_cost_counted(f, signed_up(f, 0), &first_statements, &first_rows, &quiet_database);
	enroll_watch.inject = f->db;
	venture_web_later_set_test_hook(inject_background, &enroll_watch);
	enroll_cost_counted(f, signed_up(f, 1), &statements, &rows, &database);
	venture_web_later_set_test_hook(NULL, NULL);
	enroll_watch.inject = NULL;
	g_test_message("enroll: %" G_GUINT64_FORMAT " statements alone (%" G_GUINT64_FORMAT " on the database), "
		"%" G_GUINT64_FORMAT " with background work (%" G_GUINT64_FORMAT " on the database)",
		first_statements, quiet_database, statements, database);
	g_assert_true(enroll_watch.background_ran);
	g_assert_cmpuint(first_statements, >, 0);
	/* The injected statement did land in the window... */
	g_assert_cmpuint(database, >, statements);
	g_assert_cmpuint(database, !=, quiet_database);
	/* ...and the request's own cost did not move. */
	g_assert_cmpuint(statements, ==, first_statements);
	g_assert_cmpuint(rows, ==, first_rows);
}

int main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_test_add("/hosted-billing/generic-names", Fixture, NULL, setup, test_generic_names, teardown);
	g_test_add("/hosted-billing/notifications", Fixture, NULL, setup, test_notifications, teardown);
	g_test_add("/hosted-billing/notification-installment", Fixture, NULL, setup, test_notification_installment, teardown);
	g_test_add("/hosted-billing/notification-isk", Fixture, NULL, setup, test_notification_isk_charge_units, teardown);
	g_test_add("/hosted-billing/notification-adjustments", Fixture, NULL, setup, test_notification_adjustments, teardown);
	g_test_add("/hosted-billing/cancel-monthly", Fixture, NULL, setup, test_cancel_early, teardown);
	g_test_add("/hosted-billing/cancel-prepaid", Fixture, "annual", setup, test_cancel_early, teardown);
	g_test_add("/hosted-billing/cancel-published", Fixture, "published", setup, test_cancel_late, teardown);
	g_test_add("/hosted-billing/cancel-unpublished-day-20", Fixture, "20", setup, test_cancel_unpublished_late, teardown);
	g_test_add("/hosted-billing/cancel-unpublished-day-31", Fixture, "31", setup, test_cancel_unpublished_late, teardown);
	g_test_add("/hosted-billing/window-sweeps", Fixture, NULL, setup, test_window_sweeps, teardown);
	g_test_add("/hosted-billing/window-expired", Fixture, NULL, setup, test_window_expired, teardown);
	g_test_add("/hosted-billing/window-legacy-enrollment", Fixture, NULL, setup, test_window_legacy, teardown);
	g_test_add("/hosted-billing/cancel-missing", Fixture, NULL, setup, test_cancel_missing, teardown);
	g_test_add("/hosted-billing/prepaid-enrollment", Fixture, "annual", setup, test_prepaid_enrollment, teardown);
	g_test_add("/hosted-billing/prepaid-term-end", Fixture, "annual", setup, test_prepaid_term_end, teardown);
	g_test_add("/hosted-billing/prepaid-isk-shares", Fixture, NULL, setup, test_prepaid_isk_shares, teardown);
	g_test_add("/hosted-billing/prepaid-shares", Fixture, "annual", setup, test_prepaid_terms, teardown);
	g_test_add("/hosted-billing/cancel-published-prepaid", Fixture, "annual", setup, test_cancel_published_prepaid, teardown);
	g_test_add("/hosted-billing/prepaid-monthly-refused", Fixture, NULL, setup, test_prepaid_terms, teardown);
	g_test_add("/hosted-billing/enrollment", Fixture, NULL, setup, test_enrollment, teardown);
	g_test_add("/hosted-billing/enroll-cost-ignores-background", Fixture, NULL, setup, test_enroll_cost_ignores_background, teardown);
	g_test_add("/hosted-billing/enroll-cost-is-local", Fixture, NULL, setup, test_enroll_cost_is_local, teardown);
	g_test_add("/hosted-billing/activation", Fixture, NULL, setup, test_activation, teardown);
	g_test_add("/hosted-billing/publish-without-card", Fixture, NULL, setup, test_publish_without_card, teardown);
	g_test_add("/hosted-billing/publication-time", Fixture, NULL, setup, test_publication_time, teardown);
	g_test_add("/hosted-billing/guarantee", Fixture, NULL, setup, test_guarantee, teardown);
	g_test_add("/hosted-billing/guarantee-annual", Fixture, "annual", setup, test_guarantee, teardown);
	g_test_add("/hosted-billing/guarantee-zero", Fixture, "zero", setup, test_guarantee, teardown);
	g_test_add("/hosted-billing/guarantee-ineligible", Fixture, "ineligible", setup, test_guarantee, teardown);
	g_test_add("/hosted-billing/made-back", Fixture, NULL, setup, test_made_back, teardown);
	g_test_add("/hosted-billing/made-back-paid", Fixture, NULL, setup, test_made_back_paid, teardown);
	g_test_add("/hosted-billing/made-back-unsigned", Fixture, "unsigned", setup, test_made_back, teardown);
	g_test_add("/hosted-billing/made-back-mixed", Fixture, "mixed", setup, test_made_back, teardown);
	g_test_add("/hosted-billing/authority", Fixture, NULL, setup, test_boundary, teardown);
	g_test_add("/hosted-billing/switch-unpublished", Fixture, NULL, setup, test_switch_unpublished, teardown);
	g_test_add("/hosted-billing/switch-published", Fixture, NULL, setup, test_switch_published, teardown);
	g_test_add("/hosted-billing/switch-refusals", Fixture, NULL, setup, test_switch_refusals, teardown);
	return g_test_run();
}
