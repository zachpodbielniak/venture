/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <venture.h>
#include <stripe-glib.h>
#include <string.h>
#include <libsoup/soup.h>
#include "venture-test-util.h"
#include "venture-test-accounting.h"
#include "db/venture-migrations.h"
#include "core/venture-fiber-private.h"
#include "stripe/venture-stripe-transport-private.h"
#include "web/venture-web-later-private.h"

typedef struct
{
	VentureDatabase *database;
	VentureConfig *config;
	VentureContext *context;
	gint64 organization_id;
	gint64 customer_id;
	gint64 product_id;
	gchar *directory;	/* a file database's, which read workers need */
} Fixture;

static void
save(Fixture *f, VentureEntity *record)
{
	g_autoptr(GError) error = NULL;
	gboolean ok;

	ok = venture_database_save(f->database, record, NULL, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
}

static void
set_up(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureCompany) customer = NULL;

	f->config = venture_config_new();
	g_object_set(f->config, "stripe-enabled", TRUE, NULL);
	if (data && !g_strcmp0(data, "slow-reads"))
	{
		/* An in-memory database keeps every read on the main thread. */
		g_autofree gchar *uri = NULL;
		f->directory = g_dir_make_tmp("venture-stripe-db-XXXXXX", &error);
		g_assert_no_error(error);
		uri = g_strdup_printf("sqlite://%s/venture.db", f->directory);
		f->database = venture_database_new(uri, &error);
	}
	else
		f->database = venture_test_accounting_database(&error);
	g_assert_no_error(error);
	g_assert_true(venture_database_migrate(f->database,
		venture_entity_registry_get_default(), &error));
	g_assert_no_error(error);
	f->context = venture_context_new(f->config, f->database);
	f->organization_id = venture_context_get_default_organization_id(f->context);
	customer = venture_company_new();
	g_object_set(customer, "name", "Customer", NULL);
	venture_entity_set_organization_id(VENTURE_ENTITY(customer), f->organization_id);
	save(f, VENTURE_ENTITY(customer));
	f->customer_id = venture_entity_get_id(VENTURE_ENTITY(customer));
	{
		g_autoptr(VentureProduct) product = venture_product_new();
		g_object_set(product, "name", "Work", NULL);
		venture_entity_set_organization_id(VENTURE_ENTITY(product), f->organization_id);
		save(f, VENTURE_ENTITY(product));
		f->product_id = venture_entity_get_id(VENTURE_ENTITY(product));
	}
}

static void
tear_down(Fixture *f, gconstpointer data)
{
	g_clear_object(&f->context);
	venture_test_accounting_database_cleanup(f->database);
	g_clear_object(&f->database);
	g_clear_object(&f->config);
	if (f->directory)
	{
		venture_test_remove_tree(f->directory);
		g_clear_pointer(&f->directory, g_free);
	}
}

static GType
record_type(const gchar *name)
{
	GType type;

	type = venture_entity_registry_lookup(venture_entity_registry_get_default(), name);
	g_assert_cmpuint(type, !=, G_TYPE_INVALID);
	return type;
}

static VentureEntity *
record_new(Fixture *f, const gchar *name)
{
	VentureEntity *record;

	record = g_object_new(record_type(name), NULL);
	venture_entity_set_organization_id(record, f->organization_id);
	return record;
}

static GPtrArray *
rows(Fixture *f, const gchar *name)
{
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GError) error = NULL;
	GPtrArray *found;

	query = venture_query_new(record_type(name));
	venture_query_set_limit(query, 0);
	venture_query_set_include_deleted(query, TRUE);
	g_assert_true(venture_query_add_order(query, "id", VENTURE_SORT_ASCENDING, &error));
	found = venture_database_find(f->database, query, &error);
	g_assert_no_error(error);
	g_assert_nonnull(found);
	return found;
}

static void
money_field(VentureEntity *record, const gchar *field, const gchar *amount)
{
	g_autoptr(GError) error = NULL;

	g_assert_true(venture_entity_set_field_from_string(record, field, amount, &error));
	g_assert_no_error(error);
}

static VentureEntity *
invoice_new(Fixture *f, const gchar *number, const gchar *issued, const gchar *amount)
{
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(VentureEntity) line = NULL;

	invoice = record_new(f, "invoice");
	g_object_set(invoice, "number", number, "company-id", f->customer_id, NULL);
	money_field(invoice, "issued-at", issued);
	money_field(invoice, "due-at", issued);
	save(f, invoice);
	line = record_new(f, "invoice_line");
	g_object_set(line, "invoice-id", venture_entity_get_id(invoice),
		"description", "Work", "quantity", 1.0, "product-id", f->product_id, NULL);
	money_field(line, "unit-price", amount);
	save(f, line);
	g_object_set(invoice, "status", VENTURE_INVOICE_STATUS_SENT, NULL);
	save(f, invoice);
	return g_steal_pointer(&invoice);
}

typedef struct
{
	gboolean done;
	GBytes *bytes;
	GError *error;
	gchar *out;
	gchar *err;
} SurfaceResult;

static void
http_done(GObject *source, GAsyncResult *result, gpointer data)
{
	SurfaceResult *response;

	response = data;
	response->bytes = soup_session_send_and_read_finish(SOUP_SESSION(source), result, &response->error);
	response->done = TRUE;
}

static gchar *signature(const gchar *body);
static gchar *binding_signature(const gchar *body, const gchar *secret);

static guint
http_request_origin_auth(VentureWebServer *server, const gchar *method, const gchar *path,
	const gchar *content_type, const gchar *body, gchar **out, const gchar *host, const gchar *origin, const gchar *referrer_policy, const gchar *authorization)
{
	g_autoptr(SoupSession) session = NULL;
	g_autoptr(SoupMessage) message = NULL;
	g_autofree gchar *url = NULL;
	SurfaceResult response;
	guint status;

	memset(&response, 0, sizeof(response));
	session = soup_session_new_with_options("timeout", 15, NULL);
	url = g_strconcat(venture_web_server_get_base_url(server), path, NULL);
	message = soup_message_new(method, url);
	soup_message_set_flags(message, SOUP_MESSAGE_NO_REDIRECT);
	if (host) soup_message_headers_replace(soup_message_get_request_headers(message), "Host", host);
	if (origin) soup_message_headers_replace(soup_message_get_request_headers(message), "Origin", origin);
	if (authorization) soup_message_headers_replace(soup_message_get_request_headers(message), "Authorization", authorization);
	if (body && (!g_strcmp0(path, "/webhooks/stripe") || g_str_has_prefix(path, "/webhooks/stripe/")))
	{
		g_autofree gchar *sig = !g_strcmp0(body, "{}") ? g_strdup("t=0,v1=invalid") : (!g_strcmp0(path, "/webhooks/stripe") ? signature(body) : binding_signature(body, "whsec_original"));
		soup_message_headers_append(soup_message_get_request_headers(message), "Stripe-Signature", sig);
	}

	if (body != NULL)
	{
		g_autoptr(GBytes) bytes = NULL;

		bytes = g_bytes_new(body, strlen(body));
		soup_message_set_request_body_from_bytes(message, content_type, bytes);
	}
	soup_session_send_and_read_async(session, message, G_PRIORITY_DEFAULT, NULL, http_done, &response);
	while (!response.done)
		g_main_context_iteration(NULL, TRUE);
	g_assert_no_error(response.error);
	if (out != NULL)
		*out = g_strndup(g_bytes_get_data(response.bytes, NULL), g_bytes_get_size(response.bytes));
	if (referrer_policy)
		g_assert_cmpstr(soup_message_headers_get_one(soup_message_get_response_headers(message), "Referrer-Policy"), ==, referrer_policy);
	status = soup_message_get_status(message);
	g_clear_pointer(&response.bytes, g_bytes_unref);
	return status;
}

static guint
http_request(VentureWebServer *server, const gchar *method, const gchar *path,
	const gchar *content_type, const gchar *body, gchar **out)
{
	return http_request_origin_auth(server, method, path, content_type, body, out, NULL, NULL, NULL, NULL);
}

/* The includes below keep the old nine-argument call. */
#define http_request_origin(server, method, path, content_type, body, out, host, origin, policy) \
	http_request_origin_auth(server, method, path, content_type, body, out, host, origin, policy, NULL)

static guint
http_request_bearer(VentureWebServer *server, const gchar *method, const gchar *path,
	const gchar *content_type, const gchar *body, gchar **out, const gchar *bearer)
{
	g_autofree gchar *authorization = g_strdup_printf("Bearer %s", bearer);
	return http_request_origin_auth(server, method, path, content_type, body, out, NULL, NULL, NULL, authorization);
}

static void
cli_done(GObject *source, GAsyncResult *result, gpointer data)
{
	SurfaceResult *response;

	response = data;
	g_subprocess_communicate_utf8_finish(G_SUBPROCESS(source), result, &response->out, &response->err, &response->error);
	response->done = TRUE;
}

static gboolean
cli_timeout(gpointer data)
{
	g_subprocess_force_exit(G_SUBPROCESS(data));
	return G_SOURCE_CONTINUE;
}

static gchar *
run_cli(const gchar *const *argv, const gchar *input, gboolean success)
{
	g_autoptr(GSubprocess) process = NULL;
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	g_autoptr(GError) error = NULL;
	SurfaceResult response;
	guint timeout;

	memset(&response, 0, sizeof(response));
	launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDIN_PIPE | G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE);
	/* MCP insists on a token even when the private loopback fixture has
	 * authentication disabled. Never inherit a real install's credential. */
	g_subprocess_launcher_setenv(launcher, "VENTURE_TOKEN", "receivables-test-only", TRUE);
	process = g_subprocess_launcher_spawnv(launcher, argv, &error);
	g_assert_no_error(error);
	timeout = g_timeout_add_seconds(30, cli_timeout, process);
	g_subprocess_communicate_utf8_async(process, input, NULL, cli_done, &response);
	while (!response.done)
		g_main_context_iteration(NULL, TRUE);
	g_source_remove(timeout);
	g_assert_no_error(response.error);
	if (g_subprocess_get_successful(process) != success)
		g_test_message("CLI stdout: %s; stderr: %s", response.out, response.err);
	g_assert_cmpint(g_subprocess_get_successful(process), ==, success);
	g_free(response.err);
	return response.out;
}

static VentureWebServer *
start_server(Fixture *f, gchar **state_dir)
{
	g_autoptr(GError) error = NULL;
	VentureWebServer *server;
	guint16 port;
	gboolean hosted = FALSE;

	*state_dir = g_dir_make_tmp("venture-stripe-XXXXXX", &error);
	g_assert_no_error(error);
	port = 0;
	g_object_get(f->config, "hosted-enabled", &hosted, NULL);
	g_object_set(f->config, "state-dir", *state_dir, "server-bind-address", "127.0.0.1",
		"server-port", (gint64)port, "security-require-auth", hosted, NULL);
	server = venture_web_server_new(f->context, &error);
	g_assert_no_error(error);
	g_assert_true(venture_web_server_start(server, &error));
	g_assert_no_error(error);
	port = venture_web_server_get_port(server);
	return server;
}

/* Authentication on, without hosted mode, so a viewer token is a viewer. */
static VentureWebServer *
start_server_auth(Fixture *f, gchar **state_dir)
{
	g_autoptr(GError) error = NULL;
	VentureWebServer *server;
	guint16 port = 0;

	*state_dir = g_dir_make_tmp("venture-stripe-XXXXXX", &error);
	g_assert_no_error(error);
	g_object_set(f->config, "state-dir", *state_dir, "server-bind-address", "127.0.0.1",
		"server-port", (gint64)port, "security-require-auth", TRUE, NULL);
	server = venture_web_server_new(f->context, &error);
	g_assert_no_error(error);
	g_assert_true(venture_web_server_start(server, &error));
	g_assert_no_error(error);
	return server;
}

static void
test_records(void)
{
	static const gchar *const names[] = {
		"stripe_price_link", "stripe_customer_link", "stripe_checkout", "stripe_event",
		"processor_payout", "processor_payout_item", "processor_dispute", "processor_exception"
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(names); i++)
		g_assert_cmpuint(venture_entity_registry_lookup(
			venture_entity_registry_get_default(), names[i]), !=, G_TYPE_INVALID);
}

/* Provider identity must include the historical account binding, not just
 * a globally unique remote identifier. */
static void
test_account_binding_metadata(void)
{
	g_autoptr(VentureStripeCheckout) checkout = venture_stripe_checkout_new();
	g_assert_nonnull(g_object_class_find_property(G_OBJECT_GET_CLASS(checkout), "connection-id"));
}

static void
test_missing_key(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureDatabase) db = NULL;
	g_autoptr(VentureStripeService) service = NULL;

	g_unsetenv("VENTURE_STRIPE_SECRET_KEY");
	db = venture_database_new("sqlite://:memory:", &error);
	g_assert_no_error(error);
	g_assert_true(venture_database_migrate(db, venture_entity_registry_get_default(), &error));
	g_assert_no_error(error);
	service = venture_stripe_service_new(db, 1, NULL, &error);
	g_assert_null(service);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_NOT_CONFIGURED);
	g_assert_nonnull(error);
	g_setenv("VENTURE_STRIPE_SECRET_KEY", "offline", TRUE);
}

typedef struct { gchar *reference; gchar *deadline; gchar *consent; } FakeSetup;
typedef struct { GObject parent; guint calls; guint customers; guint checkouts; gchar *key; const gchar *account_id; const gchar *price_json; gint64 price_amount; gboolean checkout_drop; gboolean checkout_timeout; gboolean checkout_ach; VentureDatabase *reservation_database; VentureStripeService *early_service; gchar *deadline; gchar *setup_reference; gchar *setup_consent; gchar *checkout_suffix; gchar *invoice_suffix; const gchar *setup_customer; GHashTable *invoices, *invoice_keys, *setups_by_id;
	gboolean hide_invoice_response, hide_pay_response, setup_bank, bad_mandate, setup_live, setup_open; guint setup_delay_us, setups; gchar *last_invoice_id; guint invoice_count, payment_calls;
	gint64 refund_amount; guint refund_creates; gboolean drop_refund; gchar *refund_key, *refund_intent;
	/* Connect (test-stripe-connect.inc): what each connected-account call carried. */
	const gchar *connect_id; guint account_creates, account_reads, account_links; gboolean charges_enabled;
	gchar *create_body, *create_key, *create_version, *create_type, *create_authorization, *read_header, *read_authorization;
	gchar *link_body, *link_header, *last_account, *checkout_account, *checkout_authorization, *checkout_fee;
	/* A provider that does not answer until the test says so (fake_hold()):
	 * the next hold_limit calls each take a ticket in the order they arrive
	 * (held counts them) and wait until the test releases that ticket
	 * (fake_release()) or all of them (fake_release_all()); later calls pass.
	 * With hold_times_out a held call then fails as a provider deadline
	 * does. Nothing here measures time: tests assert what was answered
	 * while a call was held. Calls may arrive on several threads at once;
	 * the rest of a call runs alone. */
	GMutex hold_lock; GCond hold_cond; gboolean holding, hold_times_out; gint hold_limit, held; guint released;
	/* When set, only calls of this method whose address contains hold_url
	 * take a ticket; the rest pass, held or not. */
	const gchar *hold_method, *hold_url;
	/* Each customer after the first its own id, for two businesses at once. */
	gboolean distinct_customers;
	/* Requests refused because their idempotency key was still in flight,
	 * and the keys in flight: this transport's own, as Stripe's are one
	 * account's, so a test's leftovers never reach the next one's. */
	gint keys_refused; GMutex keys_lock; GHashTable *keys_in_flight;
	/* Minor units of the last Checkout this transport was asked to open. */
	gint64 checkout_unit_amount;
	/* Hosted Checkout sessions as Stripe keeps them (VENTURE #39): the
	 * first is cs_offline (slot 0), every later one cs_second (slot 1),
	 * each with the client reference and amount it was opened with, and
	 * whether it was expired. expire_mode answers an expire: 0 expires it;
	 * FAKE_EXPIRE_COMPLETE refuses because the customer has paid it, and a
	 * read of it then says complete and paid; FAKE_EXPIRE_FAIL refuses for
	 * another reason, and a read says it is still open. */
	gchar *session_reference[2]; gint64 session_amount[2]; gboolean session_expired[2];
	gint expire_mode; guint expires, session_reads; gchar *expired_session; } FakeTransport;
#define FAKE_EXPIRE_COMPLETE (1)
#define FAKE_EXPIRE_FAIL (2)
typedef struct { GObjectClass parent; } FakeTransportClass;
GType fake_transport_get_type(void);
static void fake_iface(StripeTransportInterface *iface);
G_DEFINE_TYPE_WITH_CODE(FakeTransport, fake_transport, G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(STRIPE_TYPE_TRANSPORT, fake_iface))
#include "test-stripe-provider.inc"
static void
fake_setup_free(gpointer data)
{
	FakeSetup *setup = data;
	g_free(setup->reference);
	g_free(setup->deadline);
	g_free(setup->consent);
	g_free(setup);
}
static StripeResponse *fake_connect_send(FakeTransport *self, const StripeHttpRequest *request);
static StripeResponse *fake_send_alone(FakeTransport *self, const StripeHttpRequest *request, GError **error);
static StripeResponse *fake_send_held(FakeTransport *self, const StripeHttpRequest *request, GCancellable *cancellable, GError **error);
static void assert_route_unblocked(VentureWebServer *server, FakeTransport *transport, const gchar *method,
	const gchar *path, const gchar *content_type, const gchar *body, const gchar *host,
	const gchar *origin, const gchar *auth, guint expected);
static void assert_route_unblocked_by(VentureWebServer *server, FakeTransport *transport, const gchar *method,
	const gchar *path, const gchar *content_type, const gchar *body, const gchar *host,
	const gchar *origin, const gchar *auth, guint expected, const gchar *probe);
static void test_fiber_isolation(Fixture *f, VentureStripeService *service, FakeTransport *fake, VentureEntity *invoice);
static void test_fiber_disconnect(Fixture *f, VentureStripeService *service, FakeTransport *fake, VentureEntity *invoice);
static StripeResponse *
fake_send(StripeTransport *transport, const StripeHttpRequest *request,
	GCancellable *cancellable, GError **error)
{
	/* Stripe refuses a request whose idempotency key another request
	 * still in progress carries; this fake does too. */
	FakeTransport *self = (FakeTransport *)transport;
	const gchar *key = request->idempotency_key;
	StripeResponse *response;
	if (key && *key) {
		gboolean in_use;
		g_mutex_lock(&self->keys_lock);
		in_use = g_hash_table_contains(self->keys_in_flight, key);
		if (!in_use) g_hash_table_add(self->keys_in_flight, g_strdup(key));
		g_mutex_unlock(&self->keys_lock);
		if (in_use) {
			g_atomic_int_inc(&self->keys_refused);
			return stripe_response_new(409, "{\"error\":{\"type\":\"idempotency_error\",\"message\":"
				"\"There is currently another in-progress request using this Idempotent Key\"}}", NULL, NULL);
		}
	}
	response = fake_send_held(self, request, cancellable, error);
	if (key && *key) {
		g_mutex_lock(&self->keys_lock);
		g_hash_table_remove(self->keys_in_flight, key);
		g_mutex_unlock(&self->keys_lock);
	}
	return response;
}
static StripeResponse *
fake_send_held(FakeTransport *self, const StripeHttpRequest *request,
	GCancellable *cancellable, GError **error)
{
	static GMutex alone;
	StripeResponse *response;
	gboolean was_held = FALSE;
	(void)cancellable;
	g_mutex_lock(&self->hold_lock);
	if (self->holding && self->held < self->hold_limit &&
		(!self->hold_method || !g_strcmp0(request->method, self->hold_method)) &&
		(!self->hold_url || strstr(request->url, self->hold_url))) {
		gint ticket = self->held++;
		was_held = TRUE;
		/* The test may be waiting in the main loop for this ticket. */
		g_main_context_wakeup(NULL);
		while (self->holding && !(self->released & (1u << ticket)))
			g_cond_wait(&self->hold_cond, &self->hold_lock);
	}
	g_mutex_unlock(&self->hold_lock);
	if (was_held && self->hold_times_out) {
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT, "Provider deadline exhausted");
		return NULL;
	}
	g_mutex_lock(&alone);
	response = fake_send_alone(self, request, error);
	g_mutex_unlock(&alone);
	return response;
}
static StripeResponse *
fake_send_alone(FakeTransport *self, const StripeHttpRequest *request, GError **error)
{
	self->calls++;
	g_free(self->last_account); self->last_account = g_strdup(request->stripe_account);
	if (strstr(request->url, "/v2/core/accounts") || strstr(request->url, "/v1/accounts/") || g_str_has_suffix(request->url, "/v1/account_links"))
		return fake_connect_send(self, request);
	if (g_str_has_suffix(request->url, "/account"))
	{
		g_autofree gchar *body = g_strdup_printf("{\"id\":\"%s\",\"object\":\"account\",\"settings\":{\"card_payments\":{\"statement_descriptor_prefix\":\"VENDOR\"}}}", self->account_id ? self->account_id : "acct_offline");
		g_assert_cmpstr(request->method, ==, "GET");
		return stripe_response_new(200, body, NULL, NULL);
	}
	if (g_str_has_suffix(request->url, "/prices/price_offline"))
	{
		g_autofree gchar *body = NULL;
		g_assert_cmpstr(request->method, ==, "GET");
		body = g_strdup_printf("{\"id\":\"price_offline\",\"object\":\"price\",\"active\":true,\"type\":\"one_time\",\"billing_scheme\":\"per_unit\",\"unit_amount\":%" G_GINT64_FORMAT ",\"currency\":\"usd\"}", self->price_amount ? self->price_amount : 10000);
		return stripe_response_new(200, self->price_json ? self->price_json : body, NULL, NULL);
	}
	if (g_str_has_suffix(request->url, "/expire"))
	{
		/* Answered for the session the address names. A setup or a
		 * session this transport never opened expires as before. */
		const gchar *mark = strstr(request->url, "/checkout/sessions/");
		g_autofree gchar *session = mark ? g_strndup(mark + strlen("/checkout/sessions/"),
			strlen(mark + strlen("/checkout/sessions/")) - strlen("/expire")) : g_strdup("cs_offline");
		gint slot = !g_strcmp0(session, "cs_offline") ? 0 : !g_strcmp0(session, "cs_second") ? 1 : -1;
		g_autofree gchar *body = NULL;
		g_assert_cmpstr(request->method, ==, "POST");
		self->expires++;
		g_free(self->expired_session); self->expired_session = g_strdup(session);
		if (slot >= 0 && self->expire_mode == FAKE_EXPIRE_COMPLETE)
			return stripe_response_new(400, "{\"error\":{\"type\":\"invalid_request_error\",\"message\":"
				"\"Only Checkout Sessions with a status in [\\\"open\\\"] can be expired.\"}}", NULL, NULL);
		if (slot >= 0 && self->expire_mode == FAKE_EXPIRE_FAIL)
			return stripe_response_new(400, "{\"error\":{\"type\":\"invalid_request_error\",\"message\":"
				"\"This session cannot be expired right now.\"}}", NULL, NULL);
		if (slot >= 0) self->session_expired[slot] = TRUE;
		body = g_strdup_printf("{\"id\":\"%s\",\"status\":\"expired\"}", session);
		return stripe_response_new(200, body, NULL, NULL);
	}
	/* A read of a hosted payment session, as Stripe keeps it. */
	if (!g_strcmp0(request->method, "GET") &&
		(g_str_has_suffix(request->url, "/checkout/sessions/cs_offline") ||
		 g_str_has_suffix(request->url, "/checkout/sessions/cs_second")))
	{
		gint slot = g_str_has_suffix(request->url, "/cs_offline") ? 0 : 1;
		const gchar *status = self->session_expired[slot] ? "expired" :
			self->expire_mode == FAKE_EXPIRE_COMPLETE ? "complete" : "open";
		g_autofree gchar *body = g_strdup_printf("{\"id\":\"%s\",\"object\":\"checkout.session\",\"status\":\"%s\","
			"\"payment_status\":\"%s\",\"amount_total\":%" G_GINT64_FORMAT ",\"currency\":\"usd\","
			"\"client_reference_id\":\"%s\",\"livemode\":false%s}",
			slot ? "cs_second" : "cs_offline", status, !g_strcmp0(status, "complete") ? "paid" : "unpaid",
			self->session_amount[slot], self->session_reference[slot] ? self->session_reference[slot] : "",
			!g_strcmp0(status, "complete") ? ",\"payment_intent\":\"pi_stale_paid\"" : "");
		self->session_reads++;
		return stripe_response_new(200, body, NULL, NULL);
	}
	/* One refund per payment intent, kept so a lost answer can be listed. */
	if (strstr(request->url, "/refunds"))
	{
		g_autofree gchar *refund = self->refund_intent ? g_strdup_printf("{\"id\":\"re_offline\",\"object\":\"refund\",\"payment_intent\":\"%s\",\"amount\":%" G_GINT64_FORMAT ",\"currency\":\"usd\",\"status\":\"succeeded\"}", self->refund_intent, self->refund_amount) : NULL;
		if (!g_strcmp0(request->method, "POST"))
		{
			g_autoptr(GHashTable) form = soup_form_decode(request->body);
			if (self->refund_intent) return stripe_response_new(200, refund, NULL, NULL);
			self->refund_creates++;
			g_free(self->refund_key); self->refund_key = g_strdup(request->idempotency_key);
			self->refund_intent = g_strdup(g_hash_table_lookup(form, "payment_intent"));
			g_assert_true(g_str_has_prefix(self->refund_intent, "pi_"));
			if (self->drop_refund)
			{
				self->drop_refund = FALSE;
				g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CONNECTION_CLOSED, "Refund response lost");
				return NULL;
			}
			{
				g_autofree gchar *made = g_strdup_printf("{\"id\":\"re_offline\",\"object\":\"refund\",\"payment_intent\":\"%s\",\"amount\":%" G_GINT64_FORMAT ",\"currency\":\"usd\",\"status\":\"succeeded\"}", self->refund_intent, self->refund_amount);
				return stripe_response_new(200, made, NULL, NULL);
			}
		}
		if (strstr(request->url, "payment_intent="))
		{
			g_autofree gchar *list = g_strdup_printf("{\"object\":\"list\",\"has_more\":false,\"data\":[%s]}", refund ? refund : "");
			return stripe_response_new(200, list, NULL, NULL);
		}
		return stripe_response_new(refund ? 200 : 404, refund ? refund : "{\"error\":{\"type\":\"invalid_request_error\"}}", NULL, NULL);
	}
	if (strstr(request->url, "/invoices") || g_str_has_suffix(request->url, "/invoiceitems"))
		return fake_invoice_send(self, request);
	if (g_str_has_suffix(request->url, "/customers"))
	{
		self->customers++;
		g_assert_nonnull(strstr(request->body, "venture_company_uuid"));
		if (self->distinct_customers && self->customers > 1)
		{
			g_autofree gchar *made = g_strdup_printf("{\"id\":\"cus_offline%u\",\"object\":\"customer\"}", self->customers);
			return stripe_response_new(200, made, NULL, NULL);
		}
		return stripe_response_new(200, "{\"id\":\"cus_offline\",\"object\":\"customer\"}", NULL, NULL);
	}
	/* Each new Setup (a new client reference) is a new session, method and
	 * card: the first is a Visa ending 4242, a replacement a Mastercard
	 * ending 4444. A retry of the same Setup is the same session. */
	if (strstr(request->url, "/checkout/sessions/cs_setup"))
	{
		const gchar *mark = strstr(request->url, "cs_setup");
		const gchar *end = mark;
		g_autofree gchar *session_id = NULL;
		FakeSetup *kept;
		const gchar *reference, *deadline, *consent;
		gboolean first;
		g_autofree gchar *suffix = NULL;
		g_autofree gchar *card = NULL;
		g_autofree gchar *body = NULL;
		while (*end && *end != '?' && *end != '&') end++;
		session_id = g_strndup(mark, (gsize)(end - mark));
		kept = self->setups_by_id ? g_hash_table_lookup(self->setups_by_id, session_id) : NULL;
		reference = kept ? kept->reference : self->setup_reference;
		deadline = kept ? kept->deadline : self->deadline;
		consent = kept ? kept->consent : self->setup_consent;
		first = !g_strcmp0(session_id, "cs_setup");
		suffix = first ? g_strdup("") : g_strdup(session_id + strlen("cs_setup"));
		card = first ?
			g_strdup("\"card\":{\"brand\":\"visa\",\"last4\":\"4242\",\"exp_month\":8,\"exp_year\":2028}") :
			g_strdup("\"card\":{\"brand\":\"mastercard\",\"last4\":\"4444\",\"exp_month\":12,\"exp_year\":2030}");
		if (self->setup_delay_us) g_usleep(self->setup_delay_us);
		body = g_strdup_printf("{\"id\":\"%s\",\"mode\":\"setup\",\"status\":\"%s\",\"customer\":\"%s\",\"client_reference_id\":\"%s\",\"livemode\":false,\"expires_at\":%s,\"custom_text\":{\"submit\":{\"message\":\"%s\"}},\"setup_intent\":{\"id\":\"seti_offline%s\",\"livemode\":%s,\"status\":\"succeeded\",\"usage\":\"off_session\",\"customer\":\"cus_offline\",\"payment_method\":{\"id\":\"pm_offline%s\",\"livemode\":false,\"customer\":\"cus_offline\",\"type\":\"%s\",%s},\"mandate\":%s}}", session_id, self->setup_open ? "open" : "complete", self->setup_customer ? self->setup_customer : "cus_offline", reference, deadline, consent, suffix, self->setup_live ? "true" : "false", suffix, self->setup_bank ? "us_bank_account" : "card", self->setup_bank ? "\"us_bank_account\":{\"bank_name\":\"STRIPE TEST BANK\",\"last4\":\"6789\"}" : card, self->setup_bank ? (self->bad_mandate ? "{\"id\":\"mandate_offline\",\"status\":\"inactive\",\"type\":\"multi_use\",\"payment_method\":\"pm_offline\"}" : "{\"id\":\"mandate_offline\",\"status\":\"active\",\"type\":\"multi_use\",\"payment_method\":\"pm_offline\"}") : "null");
		g_assert_cmpstr(request->method, ==, "GET");
		g_assert_nonnull(strstr(request->url, "setup_intent.payment_method"));
		return stripe_response_new(200, body, NULL, NULL);
	}
	if (strstr(request->body, "mode=setup"))
	{
		g_autoptr(GHashTable) form = soup_form_decode(request->body);
		g_autofree gchar *created = NULL;
		g_autofree gchar *session_id = NULL;
		FakeSetup *kept;
		const gchar *reference = g_hash_table_lookup(form, "client_reference_id");
		if (self->setup_reference && g_strcmp0(self->setup_reference, reference)) self->setups++;
		g_free(self->setup_reference); self->setup_reference = g_strdup(reference);
		g_free(self->setup_consent); self->setup_consent = g_strdup(g_hash_table_lookup(form, "custom_text[submit][message]"));
		g_free(self->deadline); self->deadline = g_strdup(g_hash_table_lookup(form, "expires_at"));
		g_assert_cmpstr(request->api_version, ==, "2024-06-20");
		g_assert_nonnull(strstr(request->body, "custom_text%5Bsubmit%5D%5Bmessage%5D="));
		g_assert_nonnull(strstr(request->body, "customer=cus_offline"));
		g_assert_null(strstr(request->body, "line_items"));
		session_id = self->setups ? g_strdup_printf("cs_setup%u", self->setups + 1) : g_strdup("cs_setup");
		kept = g_new0(FakeSetup, 1);
		kept->reference = g_strdup(self->setup_reference);
		kept->deadline = g_strdup(self->deadline);
		kept->consent = g_strdup(self->setup_consent);
		if (!self->setups_by_id)
			self->setups_by_id = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, fake_setup_free);
		g_hash_table_replace(self->setups_by_id, g_strdup(session_id), kept);
		if (!self->setups) return stripe_response_new(200, "{\"id\":\"cs_setup\",\"object\":\"checkout.session\",\"url\":\"https://checkout.stripe.com/setup\"}", NULL, NULL);
		created = g_strdup_printf("{\"id\":\"%s\",\"object\":\"checkout.session\",\"url\":\"https://checkout.stripe.com/setup%u\"}", session_id, self->setups + 1);
		return stripe_response_new(200, created, NULL, NULL);
	}
	g_assert_true(strstr(request->body, "price_offline") || strstr(request->body, "price_data"));
	g_assert_null(strstr(request->body, "metadata"));
	g_free(self->key);
	self->key = g_strdup(request->idempotency_key);
	self->checkouts++;
	g_free(self->checkout_account); self->checkout_account = g_strdup(request->stripe_account);
	g_free(self->checkout_authorization); self->checkout_authorization = g_strdup(request->authorization);
	g_free(self->checkout_fee); self->checkout_fee = g_strdup(strstr(request->body, "application_fee"));
	self->checkout_ach = strstr(request->body, "us_bank_account") != NULL;
	{
		g_autoptr(GHashTable) form = soup_form_decode(request->body);
		g_free(self->checkout_suffix);
		self->checkout_suffix = g_strdup(g_hash_table_lookup(form, "payment_intent_data[statement_descriptor_suffix]"));
		g_free(self->deadline);
		self->deadline = g_strdup(g_hash_table_lookup(form, "expires_at"));
		{
			const gchar *unit = g_hash_table_lookup(form, "line_items[0][price_data][unit_amount]");
			gint slot = self->checkouts > 1 ? 1 : 0;
			if (unit)
				self->checkout_unit_amount = g_ascii_strtoll(unit, NULL, 10);
			g_free(self->session_reference[slot]);
			self->session_reference[slot] = g_strdup(g_hash_table_lookup(form, "client_reference_id"));
			self->session_amount[slot] = unit ? g_ascii_strtoll(unit, NULL, 10) : 0;
			self->session_expired[slot] = FALSE;
		}
		if (self->early_service)
		{
			const gchar *reference = g_hash_table_lookup(form, "client_reference_id");
			g_autofree gchar *body = g_strdup_printf("{\"id\":\"evt_early\",\"type\":\"checkout.session.completed\",\"data\":{\"object\":{\"id\":\"cs_offline\",\"client_reference_id\":\"%s\",\"amount_total\":10000,\"currency\":\"usd\",\"payment_status\":\"paid\",\"payment_intent\":\"pi_early\"}}}", reference ? reference : "missing");
			g_autofree gchar *sig = signature(body);
			g_autoptr(GBytes) bytes = g_bytes_new(body, strlen(body));
			g_autoptr(GError) callback_error = NULL;
			g_assert_true(venture_stripe_service_handle_webhook(self->early_service, bytes, sig, &callback_error));
			g_assert_no_error(callback_error);
		}
	}
	if (self->reservation_database)
		g_assert_false(venture_database_has_transaction(self->reservation_database));
	if (self->checkout_drop || self->checkout_timeout)
	{
		g_set_error_literal(error, G_IO_ERROR, self->checkout_timeout ? G_IO_ERROR_TIMED_OUT : G_IO_ERROR_CONNECTION_CLOSED, "Checkout response lost");
		return NULL;
	}
	if (self->checkouts > 1) return stripe_response_new(200, "{\"id\":\"cs_second\",\"url\":\"https://checkout.stripe.com/second\"}", NULL, NULL);
	return stripe_response_new(200, "{\"id\":\"cs_offline\",\"object\":\"checkout.session\",\"url\":\"https://checkout.stripe.com/offline\"}", NULL, NULL);
}
static void fake_iface(StripeTransportInterface *iface) { iface->send = fake_send; }
static void fake_finalize(GObject *object)
{
	g_mutex_clear(&((FakeTransport *)object)->hold_lock);
	g_cond_clear(&((FakeTransport *)object)->hold_cond);
	g_mutex_clear(&((FakeTransport *)object)->keys_lock);
	g_clear_pointer(&((FakeTransport *)object)->keys_in_flight, g_hash_table_unref);
	g_free(((FakeTransport *)object)->key);
	g_free(((FakeTransport *)object)->deadline);
	g_free(((FakeTransport *)object)->setup_reference);
	g_free(((FakeTransport *)object)->setup_consent);
	g_free(((FakeTransport *)object)->checkout_suffix);
	g_free(((FakeTransport *)object)->invoice_suffix);
	g_free(((FakeTransport *)object)->last_invoice_id);
	g_free(((FakeTransport *)object)->refund_key);
	g_free(((FakeTransport *)object)->refund_intent);
	g_free(((FakeTransport *)object)->session_reference[0]);
	g_free(((FakeTransport *)object)->session_reference[1]);
	g_free(((FakeTransport *)object)->expired_session);
	{
		FakeTransport *connect = (FakeTransport *)object;
		g_free(connect->create_body); g_free(connect->create_key); g_free(connect->create_version);
		g_free(connect->create_type); g_free(connect->create_authorization); g_free(connect->read_header);
		g_free(connect->read_authorization); g_free(connect->link_body); g_free(connect->link_header);
		g_free(connect->last_account); g_free(connect->checkout_account); g_free(connect->checkout_authorization);
		g_free(connect->checkout_fee);
	}
	g_clear_pointer(&((FakeTransport *)object)->invoices, g_hash_table_unref);
	g_clear_pointer(&((FakeTransport *)object)->invoice_keys, g_hash_table_unref);
	g_clear_pointer(&((FakeTransport *)object)->setups_by_id, g_hash_table_unref);
	G_OBJECT_CLASS(fake_transport_parent_class)->finalize(object);
}
static void fake_transport_class_init(FakeTransportClass *klass) { G_OBJECT_CLASS(klass)->finalize = fake_finalize; }
static void fake_transport_init(FakeTransport *self)
{
	g_mutex_init(&self->hold_lock); g_cond_init(&self->hold_cond);
	g_mutex_init(&self->keys_lock);
	self->keys_in_flight = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
}

/* A hosted test shortens one session's stored expiry and still expects that
 * session, not whichever Setup was created last, to verify on its own. */
static void
fake_setup_set_deadline(FakeTransport *self, const gchar *session_id, const gchar *deadline)
{
	FakeSetup *kept = self->setups_by_id ? g_hash_table_lookup(self->setups_by_id, session_id) : NULL;
	g_assert_nonnull(kept);
	g_free(kept->deadline);
	kept->deadline = g_strdup(deadline);
}

static void
environment(void)
{
	g_setenv("VENTURE_STRIPE_SECRET_KEY", "offline", TRUE);
	g_setenv("VENTURE_STRIPE_PUBLISHABLE_KEY", "offline", TRUE);
	g_setenv("VENTURE_STRIPE_WEBHOOK_SECRET", "offline", TRUE);
	g_setenv("VENTURE_STRIPE_API_VERSION", "2025-03-31.basil", TRUE);
	g_setenv("VENTURE_STRIPE_SUCCESS_URL", "https://example.org/success", TRUE);
	g_setenv("VENTURE_STRIPE_CANCEL_URL", "https://example.org/cancel", TRUE);
}

static gchar *
signature(const gchar *body)
{
	g_autofree gchar *signed_text = NULL;
	g_autofree gchar *mac = NULL;
	gint64 timestamp = g_get_real_time() / G_USEC_PER_SEC;
	signed_text = g_strdup_printf("%" G_GINT64_FORMAT ".%s", timestamp, body);
	mac = g_compute_hmac_for_string(G_CHECKSUM_SHA256, (const guchar *)"offline", 7, signed_text, -1);
	return g_strdup_printf("t=%" G_GINT64_FORMAT ",v1=%s", timestamp, mac);
}

static GError *
fail_posting(VenturePostingService *posting, VentureJournal *journal, GPtrArray *lines, gpointer data)
{
	(void)posting; (void)journal; (void)lines; (void)data;
	return g_error_new_literal(VENTURE_ERROR, VENTURE_ERROR_VALIDATION, "Injected settlement failure");
}

/* Signature-authenticated delivery must not inherit an incidental browser's
 * local write veto. The exact HTTP capability boundary supplies its authority. */
static GError *
deny_stripe_event(VentureAccessPolicy *policy, const VentureAuthPrincipal *actor,
	const gchar *action, VentureEntity *entity, gpointer unused)
{
	if (G_OBJECT_TYPE(entity) == venture_stripe_event_get_type() && !g_strcmp0(action, "write"))
		return g_error_new_literal(VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED, "local event write denied");
	return NULL;
}

static void
test_flow(Fixture *f, gconstpointer data)
{
	const gchar *mode = data;
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureStripeService) service = NULL;
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(VentureEntity) price = NULL;
	g_autoptr(VentureStripeCheckout) checkout = NULL;
	g_autoptr(GObject) transport = g_object_new(fake_transport_get_type(), NULL);
	g_autoptr(GBytes) bytes = NULL;
	g_autoptr(GPtrArray) events = NULL;
	g_autoptr(GPtrArray) payments = NULL;
	g_autoptr(GPtrArray) audits_before = NULL;
	g_autoptr(GPtrArray) audits_after = NULL;
	g_autofree gchar *body = NULL;
	g_autofree gchar *sig = NULL;
	g_autofree gchar *key = NULL;
	g_autoptr(VentureMoney) balance = NULL;
	gulong handler = 0;
	gboolean ok;

	service = venture_stripe_service_new(f->database, f->organization_id, STRIPE_TRANSPORT(transport), &error);
	g_assert_no_error(error);
	g_assert_nonnull(service);
	if (!g_strcmp0(mode, "precision-mismatch") || !g_strcmp0(mode, "overflow-mismatch"))
		((FakeTransport *)transport)->price_amount = 100;
	/*
	 * An invoice in a currency this install defined is refused before a
	 * pay button is offered and before anything reaches Stripe. What
	 * breaks if this regresses: a GEMS balance is sent as "gems" and
	 * Stripe either refuses it mid-checkout or, for a registered code
	 * that happens to spell a real one, charges real money.
	 */
	if (!g_strcmp0(mode, "virtual-currency"))
	{
		g_assert_true(venture_currency_register("GEMS", 2, NULL, FALSE, NULL, &error));
		invoice = invoice_new(f, "stripe-gems", "2026-01-01", "100 GEMS");
		g_assert_false(venture_stripe_service_can_checkout(service, venture_entity_get_id(invoice), &error));
		g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
		g_assert_nonnull(strstr(error->message, "ISO 4217"));
		g_clear_error(&error);
		g_assert_null(venture_stripe_service_checkout(service, venture_entity_get_id(invoice), NULL, &error));
		g_assert_nonnull(error);
		g_assert_cmpuint(((FakeTransport *)transport)->calls, ==, 0);
		venture_currency_clear_registered();
		return;
	}
	invoice = invoice_new(f, "stripe-test", "2026-01-01", (!g_strcmp0(mode, "precision-mismatch") || !g_strcmp0(mode, "overflow-mismatch")) ? "1.0000 USD" : "100 USD");
	price = record_new(f, "stripe_price_link");
	g_object_set(price, "product-id", f->product_id, "stripe-price-id", "price_offline", NULL);
	save(f, price);
	if (!g_strcmp0(mode, "portal"))
	{
		g_autoptr(VentureWebServer) server = NULL;
		g_autoptr(VentureEntity) access = NULL;
		g_autofree gchar *state_dir = NULL, *token = NULL, *path = NULL, *form = NULL;
		VenturePortalService *portal = venture_portal_service_get(f->database);
		access = venture_portal_service_invite(portal, f->organization_id, f->customer_id,
			"customer@example.test", NULL, &error);
		g_assert_no_error(error);
		g_object_get(access, "token", &token, NULL);
		venture_context_set_stripe_service(f->context, service);
		server = start_server(f, &state_dir);
		g_object_set(f->config, "security-require-auth", TRUE, NULL);
		path = g_strdup_printf("/portal/%s", token);
		form = g_strdup_printf("invoice_id=%" G_GINT64_FORMAT "&amount=0.01", venture_entity_get_id(invoice));
		/* The invitation authorizes Checkout, never a submitted receipt. */
		g_assert_cmpuint(http_request(server, "POST", path, "application/x-www-form-urlencoded", form, NULL), ==, 303);
		g_assert_cmpuint(((FakeTransport *)transport)->checkouts, ==, 1);
		balance = venture_settlement_service_invoice_balance(venture_settlement_service_get(f->database),
			venture_entity_get_id(invoice), NULL, &error);
		g_assert_no_error(error);
		g_assert_cmpint(venture_money_get_amount(balance), ==, 10000);
		g_assert_true(venture_portal_service_revoke(portal, VENTURE_CUSTOMER_PORTAL_ACCESS(access), NULL, &error));
		g_assert_no_error(error);
		g_assert_cmpuint(http_request(server, "POST", path, "application/x-www-form-urlencoded", form, NULL), ==, 404);
		g_assert_cmpuint(((FakeTransport *)transport)->checkouts, ==, 1);
		venture_web_server_stop(server);
		g_clear_object(&server);
		venture_test_remove_tree(state_dir);
		return;
	}
	if (!g_strcmp0(mode, "slow-reads"))
	{
		/* Record reads answered on read workers go on while checkout waits
		 * on Stripe: the main loop is idle, so the workers' gate opens. */
		g_autoptr(VentureWebServer) server = NULL;
		g_autofree gchar *state_dir = NULL;
		g_autofree gchar *api = g_strdup_printf("/api/v1/invoices/%" G_GINT64_FORMAT "/checkout", venture_entity_get_id(invoice));
		guint64 jobs;
		g_object_set(f->config, "server-read-workers", (gint64)2, NULL);
		venture_context_set_stripe_service(f->context, service);
		server = start_server(f, &state_dir);
		g_assert_true(venture_parallel_is_installed());
		/* The first read opens the workers' connections; time a later one. */
		g_assert_cmpuint(http_request(server, "GET", "/api/v1/company", NULL, NULL, NULL), ==, 200);
		jobs = venture_parallel_get_jobs_run();
		assert_route_unblocked_by(server, (FakeTransport *)transport, "POST", api, "application/json", "{}", NULL, NULL, NULL, 200,
			"/api/v1/company");
		g_assert_cmpuint(venture_parallel_get_jobs_run(), >, jobs);
		venture_web_server_stop(server);
		g_clear_object(&server);
		venture_test_remove_tree(state_dir);
		return;
	}
	if (!g_strcmp0(mode, "isolation"))
	{
		test_fiber_isolation(f, service, (FakeTransport *)transport, invoice);
		return;
	}
	if (!g_strcmp0(mode, "disconnect"))
	{
		test_fiber_disconnect(f, service, (FakeTransport *)transport, invoice);
		return;
	}
	if (!g_strcmp0(mode, "slow"))
	{
		/* Checkout waits on Stripe without holding anybody else up. */
		g_autoptr(VentureWebServer) server = NULL;
		g_autofree gchar *state_dir = NULL;
		g_autofree gchar *api = g_strdup_printf("/api/v1/invoices/%" G_GINT64_FORMAT "/checkout", venture_entity_get_id(invoice));
		/* Another invoice: the first one's open session is answered without Stripe. */
		g_autoptr(VentureEntity) other = invoice_new(f, "stripe-test-form", "2026-01-01", "100 USD");
		g_autofree gchar *form = g_strdup_printf("/invoices/%" G_GINT64_FORMAT "/checkout", venture_entity_get_id(other));
		venture_context_set_stripe_service(f->context, service);
		server = start_server(f, &state_dir);
		assert_route_unblocked(server, (FakeTransport *)transport, "POST", api, "application/json", "{}", NULL, NULL, NULL, 200);
		assert_route_unblocked(server, (FakeTransport *)transport, "POST", form, "application/x-www-form-urlencoded", "", NULL, NULL, NULL, 303);
		venture_web_server_stop(server);
		g_clear_object(&server);
		venture_test_remove_tree(state_dir);
		return;
	}
	if (!g_strcmp0(mode, "surfaces"))
	{
		g_autoptr(VentureWebServer) server = NULL;
		g_autofree gchar *state_dir = NULL;
		g_autofree gchar *path = NULL;
		g_autofree gchar *out = NULL;
		g_autofree gchar *id = g_strdup_printf("%" G_GINT64_FORMAT, venture_entity_get_id(invoice));
		g_autofree gchar *binary = g_strdup(VENTURE_TEST_BIN_DIR "/venturectl");
		const gchar *argv[] = { binary, "--server", NULL, "invoice", "checkout", id, NULL };
		venture_context_set_stripe_service(f->context, service);
		server = start_server(f, &state_dir);
		path = g_strdup_printf("/api/v1/invoices/%s/checkout", id);
		g_assert_cmpuint(http_request(server, "POST", path, "application/json", "{}", &out), ==, 200);
		g_assert_nonnull(strstr(out, "https://checkout.stripe.com/offline"));
		g_clear_pointer(&out, g_free);
		argv[2] = venture_web_server_get_base_url(server);
		out = run_cli(argv, NULL, TRUE);
		g_assert_nonnull(strstr(out, "https://checkout.stripe.com/offline"));
		g_clear_pointer(&out, g_free);
		g_clear_pointer(&path, g_free);
		path = g_strdup_printf("/e/invoice/%s", id);
		g_assert_cmpuint(http_request(server, "GET", path, NULL, NULL, &out), ==, 200);
		g_assert_nonnull(strstr(out, "Pay with Stripe"));
		{
			/* The answer is a 303 to checkout.stripe.com. Posted by the
			 * page's script it cannot be followed, the operator is told the
			 * result is uncertain and each retry opens another session. */
			g_autofree gchar *form = g_strdup_printf("action=\"/invoices/%s/checkout\" data-no-inline>", id);
			g_assert_nonnull(strstr(out, form));
		}
		handler = g_signal_connect(venture_database_get_access_policy(f->database), "decide", G_CALLBACK(deny_stripe_event), NULL);
		g_object_set(f->config, "security-require-auth", TRUE, NULL);
		/* A refusal names the check that refused it, and nothing secret. */
		g_test_expect_message("Venture", G_LOG_LEVEL_MESSAGE,
			"Stripe webhook refused with 400 for the installation account: Webhook verification rejected*");
		g_assert_cmpuint(http_request(server, "POST", "/webhooks/stripe", "application/json", "{}", NULL), ==, 400);
		g_test_assert_expected_messages();
		g_assert_cmpuint(http_request(server, "POST", "/webhooks/stripe", "application/json",
			"{\"id\":\"evt_http\",\"type\":\"checkout.session.completed\",\"data\":{\"object\":{\"id\":\"cs_unknown\"}}}", NULL), ==, 200);
		g_assert_cmpuint(http_request(server, "POST", "/webhooks/stripe", "application/json",
			"{\"id\":\"evt_http\",\"type\":\"checkout.session.completed\",\"data\":{\"object\":{\"id\":\"cs_unknown\"}}}", NULL), ==, 200);
		g_signal_handler_disconnect(venture_database_get_access_policy(f->database), handler);
		g_object_set(f->config, "security-require-auth", FALSE, NULL);
		venture_config_set_module_enabled(f->config, "stripe", FALSE);
		g_clear_pointer(&out, g_free);
		g_assert_cmpuint(http_request(server, "GET", path, NULL, NULL, &out), ==, 200);
		g_assert_null(strstr(out, "Pay with Stripe"));
		venture_config_set_module_enabled(f->config, "stripe", TRUE);
		venture_web_server_stop(server);
		g_clear_object(&server);
		venture_test_remove_tree(state_dir);
		return;
	}
	checkout = venture_stripe_service_checkout(service, venture_entity_get_id(invoice), NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(checkout);
	key = g_strdup_printf("venture-checkout-%s", venture_entity_get_uuid(VENTURE_ENTITY(checkout)));
	g_assert_cmpstr(((FakeTransport *)transport)->key, ==, key);
	if (!g_strcmp0(mode, "customer-reuse"))
	{
		g_autoptr(VentureEntity) second = invoice_new(f, "second", "2026-01-01", "100 USD");
		g_autoptr(VentureStripeCheckout) second_checkout = venture_stripe_service_checkout(service, venture_entity_get_id(second), NULL, &error);
		g_assert_no_error(error);
		g_assert_nonnull(second_checkout);
		g_assert_cmpuint(((FakeTransport *)transport)->calls, ==, 3);
		return;
	}
	if (!g_strcmp0(mode, "module-off"))
	{
		venture_config_set_module_enabled(f->config, "stripe", FALSE);
		g_assert_false(venture_stripe_service_can_checkout(service, venture_entity_get_id(invoice), &error));
		g_assert_nonnull(error);
		venture_config_set_module_enabled(f->config, "stripe", TRUE);
		return;
	}
	if (!g_strcmp0(mode, "immutable"))
	{
		g_assert_false(venture_database_delete(f->database, VENTURE_ENTITY(checkout), NULL, &error));
		g_assert_nonnull(strstr(error->message, "VentureStripeService"));
		return;
	}
	if (!g_strcmp0(mode, "checkout"))
	{
		g_autoptr(VentureStripeCheckout) again = venture_stripe_service_checkout(service, venture_entity_get_id(invoice), NULL, &error);
		g_assert_no_error(error);
		g_assert_cmpuint(((FakeTransport *)transport)->calls, ==, 2);
		g_assert_cmpint(venture_entity_get_id(VENTURE_ENTITY(again)), ==, venture_entity_get_id(VENTURE_ENTITY(checkout)));
		return;
	}
	body = g_strdup_printf("{\"id\":\"evt_offline\",\"type\":\"checkout.session.completed\",\"data\":{\"object\":{\"id\":\"%s\",\"amount_total\":%" G_GINT64_FORMAT ",\"currency\":\"%s\",\"payment_status\":\"paid\",\"payment_intent\":\"pi_offline\"}}}",
		!g_strcmp0(mode, "unknown-session") ? "cs_unknown" : "cs_offline",
		!g_strcmp0(mode, "overflow-mismatch") ? G_MAXINT64 : (gint64)(!g_strcmp0(mode, "amount-mismatch") ? 9999 : 10000),
		!g_strcmp0(mode, "currency-mismatch") ? "eur" : "usd");
	bytes = g_bytes_new(body, strlen(body));
	sig = signature(body);
	if (!g_strcmp0(mode, "rollback"))
		handler = g_signal_connect(venture_database_get_posting_service(f->database), "posting", G_CALLBACK(fail_posting), NULL);
	audits_before = rows(f, "audit_entry");
	ok = venture_stripe_service_handle_webhook(service, bytes, !g_strcmp0(mode, "bad-signature") ? "t=0,v1=invalid" : sig, &error);
	if (handler) g_signal_handler_disconnect(venture_database_get_posting_service(f->database), handler);
	events = rows(f, "stripe_event");
	payments = rows(f, "payment");
	if (!g_strcmp0(mode, "bad-signature") || !g_strcmp0(mode, "rollback"))
	{
		g_assert_false(ok);
		g_assert_nonnull(error);
		g_assert_cmpuint(events->len, ==, !g_strcmp0(mode, "bad-signature") ? 0 : 1);
		g_assert_cmpuint(payments->len, ==, 0);
		audits_after = rows(f, "audit_entry");
		if (!g_strcmp0(mode, "bad-signature"))
			g_assert_cmpuint(audits_after->len, ==, audits_before->len + 1);
		else
		{
			g_autoptr(GPtrArray) exceptions = rows(f, "processor_exception");
			g_assert_cmpuint(exceptions->len, ==, 1);
			g_assert_cmpuint(audits_after->len, >, audits_before->len);
		}
		return;
	}
	g_assert_cmpuint(events->len, ==, 1);
	if (strstr(mode, "mismatch"))
	{
		g_assert_false(ok);
		g_assert_nonnull(strstr(error->message, "mismatch"));
		g_assert_cmpuint(payments->len, ==, 0);
		return;
	}
	g_assert_true(ok);
	g_assert_no_error(error);
	if (!g_strcmp0(mode, "unknown-session"))
	{
		g_autofree gchar *result = NULL;
		g_object_get(g_ptr_array_index(events, 0), "result", &result, NULL);
		g_assert_cmpstr(result, ==, "unknown");
		g_assert_cmpuint(payments->len, ==, 0);
		return;
	}
	g_assert_cmpuint(payments->len, ==, 1);
	{
		g_autofree gchar *method = NULL;
		g_autofree gchar *reference = NULL;
		g_object_get(g_ptr_array_index(payments, 0), "method", &method, "reference", &reference, NULL);
		g_assert_cmpstr(method, ==, "stripe");
		g_assert_cmpstr(reference, ==, "pi_offline");
	}

	balance = venture_settlement_service_invoice_balance(venture_settlement_service_get(f->database), venture_entity_get_id(invoice), NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpint(venture_money_get_amount(balance), ==, 0);
	g_clear_pointer(&audits_before, g_ptr_array_unref);
	audits_before = rows(f, "audit_entry");
	g_assert_true(venture_stripe_service_handle_webhook(service, bytes, sig, &error));
	g_assert_no_error(error);
	g_clear_pointer(&payments, g_ptr_array_unref);
	payments = rows(f, "payment");
	g_assert_cmpuint(payments->len, ==, 1);
	audits_after = rows(f, "audit_entry");
	g_assert_cmpuint(audits_after->len, ==, audits_before->len);
}

/* Provider calls cannot be rolled back when local authorization later fails. */
static GError *deny_invoice_write(VentureAccessPolicy *policy, const VentureAuthPrincipal *actor,
	const gchar *action, VentureEntity *entity, gpointer unused)
{
	if (VENTURE_IS_INVOICE(entity) && !g_strcmp0(action, "write"))
		return g_error_new_literal(VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED, "permission denied");
	return NULL;
}

static void
test_eligibility(Fixture *f, gconstpointer data)
{
	const gchar *rule = data;
	g_autoptr(VentureAccessScope) access = NULL;
	VentureAuthPrincipal principal = { 0 };
	gulong policy_handler = 0;
	g_autoptr(VentureEntity) invoice = record_new(f, "invoice");
	g_autoptr(VentureEntity) price = record_new(f, "stripe_price_link");
	g_autoptr(VentureStripeService) service = NULL;
	g_autoptr(VentureStripeCheckout) checkout = NULL;
	g_autoptr(GObject) transport = g_object_new(fake_transport_get_type(), NULL);
	g_autoptr(GError) error = NULL;
	guint i, count = !g_strcmp0(rule, "exactly one") ? 2 : 1;

	service = venture_stripe_service_new(f->database, f->organization_id, STRIPE_TRANSPORT(transport), &error);
	g_assert_no_error(error);
	g_object_set(invoice, "number", "eligibility", "company-id", f->customer_id, NULL);
	money_field(invoice, "issued-at", "2026-01-01");
	save(f, invoice);
	for (i = 0; i < count; i++)
	{
		g_autoptr(VentureEntity) line = record_new(f, "invoice_line");
		g_object_set(line, "invoice-id", venture_entity_get_id(invoice), "product-id", f->product_id,
			"description", "Work", "quantity", !g_strcmp0(rule, "integral") ? 0.5 : 1.0, NULL);
		money_field(line, "unit-price", "100 USD");
		save(f, line);
	}
	if (g_strcmp0(rule, "status sent"))
	{
		g_object_set(invoice, "status", VENTURE_INVOICE_STATUS_SENT, NULL);
		save(f, invoice);
	}
	if (g_strcmp0(rule, "stripe_price_link"))
	{
		g_object_set(price, "product-id", f->product_id, "stripe-price-id", "price_offline", NULL);
		save(f, price);
	}
	if (!g_strcmp0(rule, "organization"))
	{
		g_clear_object(&service);
		service = venture_stripe_service_new(f->database, f->organization_id + 1, STRIPE_TRANSPORT(transport), &error);
		g_assert_no_error(error);
	}
	if (!g_strcmp0(rule, "open balance"))
	{
		{
			g_autoptr(VentureDatabaseTurn) writer_turn = venture_database_lock_scope(f->database);
			g_assert_nonnull(writer_turn);
			/* Damaged imported issue evidence must not let a catalog amount
			 * replace the authoritative balance. Normal writers freeze it. */
			g_assert_true(orm_connection_execute(venture_database_get_connection(f->database),
				"UPDATE invoice_events SET amount_amount = 0", &error));
		}
		g_assert_no_error(error);
	}
	if (!g_strcmp0(rule, "deleted"))
	{
		g_autoptr(VentureEntity) customer = venture_database_get(f->database, VENTURE_TYPE_COMPANY, f->customer_id, &error);
		g_assert_no_error(error);
		g_assert_true(venture_database_delete(f->database, customer, NULL, &error));
		g_assert_no_error(error);
	}
	if (!g_strcmp0(rule, "permission"))
	{
		VentureAccessPolicy *policy = venture_database_get_access_policy(f->database);
		principal.authenticated = TRUE;
		principal.role = VENTURE_USER_ROLE_OWNER;
		access = venture_access_policy_enter(policy, &principal);
		policy_handler = g_signal_connect(policy, "decide", G_CALLBACK(deny_invoice_write), NULL);
	}
	checkout = venture_stripe_service_checkout(service, venture_entity_get_id(invoice), NULL, &error);
	g_assert_null(checkout);
	g_assert_nonnull(error);
	g_assert_nonnull(strstr(error->message, rule));
	g_assert_cmpuint(((FakeTransport *)transport)->calls, ==, 0);
	if (policy_handler) g_signal_handler_disconnect(venture_database_get_access_policy(f->database), policy_handler);
}

/* An invalid legacy catalog must preserve its rows and close its migration
 * transaction; otherwise startup replaces the useful error with a warning. */
static void
test_price_migration_rollback(Fixture *f, gconstpointer unused)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *sql = g_strdup_printf(
		"DROP INDEX uq_stripe_price_links_organization_connection_id_product_id;"
		"INSERT INTO stripe_price_links (uuid, organization_id, product_id, stripe_price_id) VALUES ('legacy-price-a', %" G_GINT64_FORMAT ", %" G_GINT64_FORMAT ", 'price_a'), ('legacy-price-b', %" G_GINT64_FORMAT ", %" G_GINT64_FORMAT ", 'price_b')",
		f->organization_id, f->product_id, f->organization_id, f->product_id);
	g_autoptr(OrmResult) rows = NULL;
	g_assert_true(venture_database_execute(f->database, sql, NULL, &error));
	g_assert_no_error(error);
	{
		g_autoptr(VentureDatabaseTurn) writer_turn = venture_database_lock_scope(f->database);
		g_assert_nonnull(writer_turn);
		g_assert_false(venture_period_constraints_migrate(venture_database_get_connection(f->database), venture_stripe_price_link_get_type(), &error));
	}
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_MIGRATION);
	g_clear_error(&error);
	{
		g_autoptr(VentureDatabaseTurn) writer_turn = venture_database_lock_scope(f->database);
		g_assert_nonnull(writer_turn);
		g_assert_false(orm_connection_in_transaction(venture_database_get_connection(f->database)));
	}
	rows = venture_database_query_raw(f->database, "SELECT CAST(COUNT(*) AS BIGINT) FROM stripe_price_links", NULL, &error);
	g_assert_no_error(error);
	g_assert_true(orm_result_next(rows));
	g_assert_cmpint(orm_row_get_integer(orm_result_get_row(rows), 0), ==, 2);
}

static void
test_no_keys(void)
{
	const gchar *argv[] = { "git", "grep", "-l", "-E", "(sk|rk)_(live|test)_[A-Za-z0-9]+", "--", "src", "data", "docs", NULL };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *out = NULL;
	gint status;
	g_assert_true(g_spawn_sync(NULL, (gchar **)argv, NULL, G_SPAWN_SEARCH_PATH,
		NULL, NULL, &out, NULL, &status, &error));
	g_assert_no_error(error);
	g_assert_cmpstr(out, ==, "");
	g_assert_false(g_spawn_check_wait_status(status, NULL));
}

static void
test_customer_link_owner(void)
{
	g_autoptr(VentureStripeCustomerLink) link = venture_stripe_customer_link_new();
	g_autoptr(GError) error = NULL;
	g_object_set(link, "stripe-customer-id", "cus_offline", NULL);
	g_assert_false(venture_entity_before_save(VENTURE_ENTITY(link), &error));
	g_assert_nonnull(error);
	g_clear_error(&error);
	g_object_set(link, "company-id", (gint64)1, "contact-id", (gint64)2, NULL);
	g_assert_false(venture_entity_before_save(VENTURE_ENTITY(link), &error));
	g_assert_nonnull(error);
	g_clear_error(&error);
	g_object_set(link, "contact-id", (gint64)0, NULL);
	g_assert_true(venture_entity_before_save(VENTURE_ENTITY(link), &error));
	g_assert_no_error(error);
}

static void
test_price_uniqueness(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) first = record_new(f, "stripe_price_link");
	g_autoptr(VentureEntity) duplicate = record_new(f, "stripe_price_link");
	g_autoptr(VentureEntity) other_product = record_new(f, "product");
	g_autoptr(VentureEntity) other_org = record_new(f, "organization");
	g_autoptr(GError) error = NULL;
	(void)data;
	g_object_set(first, "product-id", f->product_id, "stripe-price-id", "price_shared", NULL);
	save(f, first);
	g_object_set(other_product, "name", "Second", NULL);
	save(f, other_product);
	g_object_set(duplicate, "product-id", venture_entity_get_id(other_product), "stripe-price-id", "price_shared", NULL);
	g_assert_false(venture_database_save(f->database, duplicate, NULL, &error));
	g_assert_nonnull(error);
	g_clear_error(&error);
	g_object_set(other_org, "name", "Second organization", "slug", "stripe-second", NULL);
	save(f, other_org);
	venture_entity_set_organization_id(other_product, venture_entity_get_id(other_org));
	save(f, other_product);
	venture_entity_set_organization_id(duplicate, venture_entity_get_id(other_org));
	save(f, duplicate);
}

static void
test_dependency_pin(void)
{
	const gchar *argv[] = { "git", "-C", "deps/stripe-glib", "rev-parse", "--show-toplevel", NULL };
	g_autofree gchar *out = NULL;
	g_autoptr(GError) error = NULL;
	gint status;

	if (!g_file_test("deps/stripe-glib/.git", G_FILE_TEST_EXISTS))
		return;
	g_assert_true(g_spawn_sync(NULL, (gchar **)argv, NULL, G_SPAWN_SEARCH_PATH,
		NULL, NULL, &out, NULL, &status, &error));
	g_assert_no_error(error);
	g_assert_true(g_spawn_check_wait_status(status, &error));
	g_clear_pointer(&out, g_free);
	{
		const gchar *head[] = { "git", "-C", "deps/stripe-glib", "rev-parse", "HEAD", NULL };
		g_assert_true(g_spawn_sync(NULL, (gchar **)head, NULL, G_SPAWN_SEARCH_PATH,
			NULL, NULL, &out, NULL, &status, &error));
		g_assert_cmpstr(g_strstrip(out), ==, "2626b9d491bdc40c14384af638e8517a3a69dd0b");
	}
}

static void
test_module_start(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureModuleRegistry) modules = venture_module_registry_new();
	(void)data;
	g_unsetenv("VENTURE_STRIPE_SECRET_KEY");
	g_assert_true(venture_context_start_stripe(f->context, &error));
	g_assert_no_error(error);
	g_clear_error(&error);
	g_setenv("VENTURE_STRIPE_SECRET_KEY", "offline", TRUE);
	g_assert_true(venture_context_start_stripe(f->context, &error));
	g_assert_no_error(error);
	g_assert_null(venture_context_get_stripe_service(f->context));
	g_assert_cmpuint(g_type_from_name("StripeBundledYamlParser"), ==, G_TYPE_INVALID);
	venture_module_registry_register_builtins(modules);
	venture_config_set_module_enabled(f->config, "receivables", FALSE);
	g_assert_false(venture_module_registry_configure(modules, f->config, &error));
	g_assert_nonnull(error);
	venture_config_set_module_enabled(f->config, "receivables", TRUE);
}

/* A linked remote Price must charge exactly the local invoice, including
 * quantity and API currency exponents. Every refusal precedes remote writes. */
static void
test_remote_price(Fixture *f, gconstpointer data)
{
	const gchar *mode = data;
	const gchar *currency = "USD";
	const gchar *unit_text = "100.0000 USD";
	gboolean success = !g_strcmp0(mode, "exact") || !g_strcmp0(mode, "quantity") ||
		!g_strcmp0(mode, "JPY") || !g_strcmp0(mode, "ISK") || !g_strcmp0(mode, "UGX") || !g_strcmp0(mode, "MGA");
	gint64 remote_amount = 10000;
	g_autoptr(VentureEntity) invoice = record_new(f, "invoice");
	g_autoptr(VentureEntity) line = record_new(f, "invoice_line");
	g_autoptr(VentureEntity) price = record_new(f, "stripe_price_link");
	g_autoptr(GObject) transport = g_object_new(fake_transport_get_type(), NULL);
	FakeTransport *fake = (FakeTransport *)transport;
	g_autoptr(VentureStripeService) service = NULL;
	g_autoptr(VentureStripeCheckout) checkout = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *json = NULL;
	g_autofree gchar *amount_text = NULL;

	if (!g_strcmp0(mode, "JPY") || !g_strcmp0(mode, "MGA")) remote_amount = 100;
	if (!g_strcmp0(mode, "JPY") || !g_strcmp0(mode, "ISK") || !g_strcmp0(mode, "UGX") || !g_strcmp0(mode, "MGA"))
	{
		currency = mode;
		amount_text = g_strdup_printf("100 %s", currency);
		unit_text = amount_text;
	}
	if (!g_strcmp0(mode, "amount")) remote_amount = 10001;
	if (!g_strcmp0(mode, "overflow")) remote_amount = G_MAXINT64;
	g_object_set(invoice, "number", "remote-price", "company-id", f->customer_id, NULL);
	money_field(invoice, "issued-at", "2026-01-01");
	save(f, invoice);
	g_object_set(line, "invoice-id", venture_entity_get_id(invoice), "product-id", f->product_id,
		"description", "Price validation", "quantity", (!g_strcmp0(mode, "quantity") || !g_strcmp0(mode, "overflow")) ? 2.0 : 1.0, NULL);
	money_field(line, "unit-price", unit_text);
	if (!g_strcmp0(mode, "discount")) g_object_set(line, "discount-percent", (gint64)1, NULL);
	if (!g_strcmp0(mode, "tax")) g_object_set(line, "tax-percent", (gint64)1, NULL);
	save(f, line);
	g_object_set(invoice, "status", VENTURE_INVOICE_STATUS_SENT, NULL);
	save(f, invoice);
	g_object_set(price, "product-id", f->product_id, "stripe-price-id", "price_offline", NULL);
	save(f, price);
	json = g_strdup_printf("{\"id\":\"price_offline\",\"object\":\"price\",\"active\":%s,\"type\":\"%s\",\"billing_scheme\":\"%s\",\"unit_amount\":%" G_GINT64_FORMAT ",\"currency\":\"%s\",\"transform_quantity\":%s}",
		!g_strcmp0(mode, "inactive") ? "false" : "true", !g_strcmp0(mode, "recurring") ? "recurring" : "one_time",
		!g_strcmp0(mode, "tiered") ? "tiered" : "per_unit", remote_amount, !g_strcmp0(mode, "currency") ? "EUR" : currency,
		!g_strcmp0(mode, "transform") ? "{\"divide_by\":10,\"round\":\"up\"}" : "null");
	fake->price_json = !g_strcmp0(mode, "decimal") ? "{\"id\":\"price_offline\",\"object\":\"price\",\"active\":true,\"type\":\"one_time\",\"billing_scheme\":\"per_unit\",\"unit_amount\":null,\"unit_amount_decimal\":\"10000.5\",\"currency\":\"usd\"}" : json;
	service = venture_stripe_service_new(f->database, f->organization_id, STRIPE_TRANSPORT(transport), &error);
	g_assert_no_error(error);
	checkout = venture_stripe_service_checkout(service, venture_entity_get_id(invoice), NULL, &error);
	/* Ordinary invoices charge the open balance via Checkout price_data;
	 * a catalog Price is not required and cannot replace remaining. */
	g_assert_no_error(error);
	g_assert_nonnull(checkout);
	g_assert_cmpuint(fake->customers, ==, 1);
	g_assert_cmpuint(fake->checkouts, ==, 1);
	if (success)
	{
		g_autofree gchar *body = g_strdup_printf("{\"id\":\"evt_units\",\"type\":\"checkout.session.completed\",\"data\":{\"object\":{\"id\":\"cs_offline\",\"amount_total\":%" G_GINT64_FORMAT ",\"currency\":\"%s\",\"payment_status\":\"paid\",\"payment_intent\":\"pi_units\"}}}", remote_amount * (!g_strcmp0(mode, "quantity") ? 2 : 1), currency);
		g_autofree gchar *sig = signature(body);
		g_autoptr(GBytes) bytes = g_bytes_new(body, strlen(body));
		g_autoptr(VentureMoney) balance = NULL;
		g_assert_true(venture_stripe_service_handle_webhook(service, bytes, sig, &error));
		g_assert_no_error(error);
		balance = venture_settlement_service_invoice_balance(venture_settlement_service_get(f->database), venture_entity_get_id(invoice), NULL, &error);
		g_assert_no_error(error);
		g_assert_cmpint(venture_money_get_amount(balance), ==, 0);
	}
}

static gint64
account_code(Fixture *f, const gchar *code)
{
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_ACCOUNT);
	g_autoptr(VentureEntity) account = NULL;
	venture_query_set_organization(query, f->organization_id);
	g_assert_true(venture_query_add_filter_string(query, "code", VENTURE_FILTER_OP_EQ, code, NULL));
	account = venture_database_find_one(f->database, query, NULL);
	g_assert_nonnull(account);
	return venture_entity_get_id(account);
}

/* Payouts clear gross receipts net of fees; a lost dispute reverses through settlement. */
static void
test_payout_dispute_chargeback(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureStripeService) service = NULL;
	g_autoptr(GObject) fake = g_object_new(fake_transport_get_type(), NULL);
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(VentureStripeCheckout) checkout = NULL;
	g_autoptr(VentureEntity) payout = NULL;
	g_autoptr(VentureEntity) dispute = NULL;
	g_autoptr(VentureMoney) gross = venture_money_new_for_currency(10000, "USD");
	g_autoptr(VentureMoney) fee = venture_money_new_for_currency(300, "USD");
	g_autoptr(VentureMoney) net = venture_money_new_for_currency(9700, "USD");
	g_autoptr(VentureMoney) disputed = venture_money_new_for_currency(3000, "USD");
	g_autoptr(GDateTime) date = NULL;
	g_autoptr(VentureMoney) balance = NULL;
	g_autoptr(GPtrArray) payments = NULL;
	gint64 payment_id;
	(void)data;
	environment();
	service = venture_stripe_service_new(f->database, f->organization_id, STRIPE_TRANSPORT(fake), &error);
	g_assert_no_error(error);
	invoice = invoice_new(f, "PROC-1", "2026-01-10", "100 USD");
	{
		g_autoptr(VentureEntity) link = record_new(f, "stripe_price_link");
		g_object_set(link, "product-id", f->product_id, "stripe-price-id", "price_offline", NULL);
		save(f, link);
	}
	checkout = venture_stripe_service_checkout(service, venture_entity_get_id(invoice), NULL, &error);
	g_assert_no_error(error);
	{
		const gchar *body = "{\"id\":\"evt_pay\",\"type\":\"checkout.session.completed\",\"data\":{\"object\":{\"id\":\"cs_offline\",\"amount_total\":10000,\"currency\":\"usd\",\"payment_status\":\"paid\",\"payment_intent\":\"pi_payout\"}}}";
		g_autofree gchar *sig = signature(body);
		g_autoptr(GBytes) bytes = g_bytes_new(body, strlen(body));
		g_assert_true(venture_stripe_service_handle_webhook(service, bytes, sig, &error));
		g_assert_no_error(error);
	}
	payments = rows(f, "payment");
	g_assert_cmpuint(payments->len, ==, 1);
	payment_id = venture_entity_get_id(g_ptr_array_index(payments, 0));
	g_object_get(g_ptr_array_index(payments, 0), "date", &date, NULL);
	g_assert_nonnull(date);
	payout = VENTURE_ENTITY(venture_stripe_service_record_payout(service, "po_test", date, gross, fee, net,
		account_code(f, "1000"), NULL, &error));
	g_assert_no_error(error);
	g_assert_nonnull(payout);
	g_assert_true(venture_stripe_service_link_payout_item(service, venture_entity_get_id(payout), payment_id, gross, NULL, &error));
	dispute = VENTURE_ENTITY(venture_stripe_service_open_dispute(service, "dp_test", payment_id, date, disputed, NULL, &error));
	g_assert_no_error(error);
	{
		g_autoptr(VentureEntity) stored = venture_database_get(f->database, VENTURE_TYPE_INVOICE, venture_entity_get_id(invoice), &error);
		g_autofree gchar *state = NULL;
		g_object_get(stored, "workflow-state", &state, NULL);
		g_assert_cmpstr(state, ==, "disputed");
	}
	g_assert_true(venture_stripe_service_lose_chargeback(service, venture_entity_get_id(dispute), date, NULL, &error));
	g_assert_no_error(error);
	/* Replaying a partial loss must not refund another portion of the receipt. */
	g_assert_false(venture_stripe_service_lose_chargeback(service, venture_entity_get_id(dispute), date, NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
	g_clear_error(&error);
	balance = venture_settlement_service_invoice_balance(venture_settlement_service_get(f->database),
		venture_entity_get_id(invoice), NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpint(venture_money_get_amount(balance), ==, 3000);
	g_assert_cmpuint(rows(f, "refund")->len, ==, 1);
	g_assert_cmpuint(rows(f, "processor_exception")->len, ==, 0);
}

#include "test-stripe-slow.inc"
#include "test-stripe-forms.inc"
#include "test-stripe-settings.inc"
#include "test-stripe-ach.inc"
#include "test-stripe-links.inc"
#include "test-stripe-pay-now.inc"
#include "test-stripe-race.inc"
#include "test-stripe-automatic.inc"
#include "test-hosted-stripe.inc"
#include "test-stripe-connect.inc"
#include "test-stripe-fiber.inc"

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/stripe/records", test_records);
	g_test_add("/stripe/forms/expired-paid", Fixture, "expired-paid", set_up, test_paid_form, tear_down);
	g_test_add("/stripe/forms/deadline", Fixture, "deadline", set_up, test_paid_form, tear_down);
	g_test_add("/stripe/forms/uncertain", Fixture, "uncertain", set_up, test_paid_form, tear_down);
	g_test_add("/stripe/forms/paid", Fixture, "paid", set_up, test_paid_form, tear_down);
	g_test_add("/stripe/forms/erased", Fixture, "erased", set_up, test_paid_form, tear_down);
	g_test_add("/stripe/forms/limits", Fixture, "limits", set_up, test_paid_form, tear_down);
	g_test_add("/stripe/forms/delayed", Fixture, "delayed", set_up, test_paid_form, tear_down);
	g_test_add("/stripe/forms/expired", Fixture, "expired", set_up, test_paid_form, tear_down);
	g_test_add("/stripe/forms/booking-paid", Fixture, "booking-paid", set_up, test_paid_form, tear_down);
	g_test_add("/stripe/forms/booking-expired", Fixture, "booking-expired", set_up, test_paid_form, tear_down);
	g_test_add("/stripe/forms/booking-failed", Fixture, "booking-failed", set_up, test_paid_form, tear_down);
	g_test_add("/stripe/forms/booking-late", Fixture, "booking-late", set_up, test_paid_form, tear_down);
	g_test_add("/stripe/payment-link/hosted-private-origin", Fixture, "hosted", set_up, test_payment_link, tear_down);
	g_test_add("/stripe/payment-link/basic", Fixture, NULL, set_up, test_payment_link, tear_down);
	g_test_add("/stripe/payment-link/authorization", Fixture, "authorization", set_up, test_payment_link, tear_down);
	g_test_add("/stripe/payment-link/changed", Fixture, "changed", set_up, test_payment_link, tear_down);
	g_test_add("/stripe/payment-link/replacement", Fixture, "replacement", set_up, test_payment_link, tear_down);
	g_test_add("/stripe/payment-link/uncertain", Fixture, "uncertain", set_up, test_payment_link, tear_down);
	g_test_add("/stripe/payment-link/deleted", Fixture, "deleted", set_up, test_payment_link, tear_down);
	g_test_add("/stripe/payment-link/finance", Fixture, "finance", set_up, test_payment_link, tear_down);
	g_test_add("/stripe/payment-link/api", Fixture, "api", set_up, test_payment_link, tear_down);
	g_test_add("/stripe/payment-link/paid", Fixture, "paid", set_up, test_payment_link, tear_down);
	g_test_add("/stripe/pay-now/email", Fixture, NULL, set_up, test_pay_now_email, tear_down);
	g_test_add("/stripe/pay-now/without-stripe", Fixture, NULL, set_up, test_pay_now_without_stripe, tear_down);
	g_test_add("/stripe/pay-now/without-stripe-closed", Fixture, NULL, set_up, test_pay_now_without_stripe_closed, tear_down);
	g_test_add("/stripe/pay-now/plan-part", Fixture, NULL, set_up, test_pay_now_plan_part, tear_down);
	g_test_add("/stripe/pay-now/connect-later", Fixture, NULL, set_up, test_pay_now_connect_later, tear_down);
	g_test_add("/stripe/pay-now/connect-later-production", Fixture, "production", set_up, test_pay_now_connect_later, tear_down);
	g_test_add("/stripe/pay-now/click", Fixture, NULL, set_up, test_pay_now_click, tear_down);
	g_test_add("/stripe/pay-now/void", Fixture, NULL, set_up, test_pay_now_void, tear_down);
	g_test_add("/stripe/pay-now/ach", Fixture, NULL, set_up, test_pay_now_ach, tear_down);
	g_test_add("/stripe/pay-now/public-origin", Fixture, NULL, set_up, test_pay_now_public_origin, tear_down);
	g_test_add("/stripe/pay-now/production-path", Fixture, NULL, set_up, test_pay_now_production_path, tear_down);
	g_test_add("/stripe/pay-now/never-shown", Fixture, NULL, set_up, test_pay_now_never_shown, tear_down);
	g_test_add("/stripe/pay-now/edited-invoice", Fixture, NULL, set_up, test_pay_now_edited_invoice, tear_down);
	g_test_add("/stripe/pay-now/expiry", Fixture, NULL, set_up, test_pay_now_expiry, tear_down);
	g_test_add("/stripe/pay-now/ach-off", Fixture, NULL, set_up, test_pay_now_ach_off, tear_down);
	g_test_add("/stripe/pay-now/shared-then-send", Fixture, NULL, set_up, test_pay_now_shared_then_send, tear_down);
	g_test_add("/stripe/pay-now/send-then-share", Fixture, NULL, set_up, test_pay_now_send_then_share, tear_down);
	g_test_add("/stripe/pay-now/resend", Fixture, NULL, set_up, test_pay_now_resend, tear_down);
	g_test_add("/stripe/pay-now/edited-resend", Fixture, NULL, set_up, test_pay_now_edited_resend, tear_down);
	g_test_add("/stripe/pay-now/resend-viewer", Fixture, NULL, set_up, test_pay_now_resend_viewer, tear_down);
	g_test_add("/stripe/pay-now/origin-migration", Fixture, NULL, set_up, test_pay_now_origin_migration, tear_down);
	g_test_add("/stripe/pay-now/expired-session", Fixture, NULL, set_up, test_pay_now_expired_session, tear_down);
	g_test_add("/stripe/pay-now/production-click", Fixture, NULL, set_up, test_pay_now_production_click, tear_down);
	g_test_add("/stripe/pay-now/stale-session", Fixture, NULL, set_up, test_pay_now_stale_session, tear_down);
	g_test_add("/stripe/pay-now/stale-unchanged", Fixture, NULL, set_up, test_pay_now_stale_unchanged, tear_down);
	g_test_add("/stripe/pay-now/stale-paid", Fixture, NULL, set_up, test_pay_now_stale_paid, tear_down);
	g_test_add("/stripe/pay-now/stale-expire-fails", Fixture, NULL, set_up, test_pay_now_stale_expire_fails, tear_down);
	g_test_add("/stripe/pay-now/stale-concurrent", Fixture, NULL, set_up, test_pay_now_stale_concurrent, tear_down);
	g_test_add("/stripe/payment-link/slow", Fixture, "slow", set_up, test_payment_link, tear_down);
	g_test_add("/stripe/payment-link/slow-hosted", Fixture, "slow-hosted", set_up, test_payment_link, tear_down);
	g_test_add("/stripe/payment-link/slow-email", Fixture, "slow-email", set_up, test_payment_link, tear_down);
	g_test_add("/stripe/payment-link/slow-email-hosted", Fixture, "slow-email-hosted", set_up, test_payment_link, tear_down);
	g_test_add("/stripe/payment-link/race-invoice", Fixture, "race-invoice", set_up, test_payment_link, tear_down);
	g_test_add("/stripe/payment-link/race-customer", Fixture, "race-customer", set_up, test_payment_link, tear_down);
	g_test_add("/stripe/race/paynow-portal", Fixture, "paynow-portal", set_up, test_checkout_race, tear_down);
	g_test_add("/stripe/race/paynow-form", Fixture, "paynow-form", set_up, test_checkout_race, tear_down);
	g_test_add("/stripe/race/portal-form", Fixture, "portal-form", set_up, test_checkout_race, tear_down);
	g_test_add("/stripe/race/form-form", Fixture, "form-form", set_up, test_checkout_race, tear_down);
	g_test_add("/stripe/race/paynow-action", Fixture, "paynow-action", set_up, test_action_race, tear_down);
	g_test_add("/stripe/race/action-paynow", Fixture, "action-paynow", set_up, test_action_race, tear_down);
	g_test_add("/stripe/race/action-action", Fixture, "action-action", set_up, test_action_race, tear_down);
	g_test_add("/stripe/race/action-plain", Fixture, NULL, set_up, test_action_route_plain, tear_down);
	g_test_add("/stripe/payment-link/processing", Fixture, "processing", set_up, test_payment_link, tear_down);
	g_test_add("/stripe/payment-link/form", Fixture, "form", set_up, test_payment_link, tear_down);
	g_test_add("/stripe/ach/early-callback", Fixture, NULL, set_up, test_ach_early, tear_down);
	g_test_add("/stripe/ach/delayed", Fixture, NULL, set_up, test_ach_delayed, tear_down);
	g_test_add("/stripe/ach/reservation", Fixture, NULL, set_up, test_ach_reservation, tear_down);
	g_test_add("/stripe/ach/posting-retry", Fixture, NULL, set_up, test_ach_posting_retry, tear_down);
	g_test_add("/stripe/ach/balance-conflict", Fixture, NULL, set_up, test_ach_balance_conflict, tear_down);
	g_test_add("/stripe/ach/sod", Fixture, "sod", set_up, test_ach_balance_conflict, tear_down);
	g_test_add("/stripe/ach/settings", Fixture, NULL, set_up, test_ach_settings, tear_down);
	g_test_add("/stripe/ach/closed-period", Fixture, NULL, set_up, test_ach_closed_period, tear_down);
	g_test_add("/stripe/ach/failed-replacement", Fixture, NULL, set_up, test_ach_failed_replacement, tear_down);
	g_test_add("/stripe/ach/pending-mismatch", Fixture, NULL, set_up, test_ach_pending_mismatch, tear_down);
	g_test_add("/stripe/ach/return-closed-period", Fixture, "closed", set_up, test_ach_return_guard, tear_down);
	g_test_add("/stripe/ach/return-sod", Fixture, "sod", set_up, test_ach_return_guard, tear_down);
	g_test_add("/stripe/ach/return-lost", Fixture, "lost", set_up, test_ach_return, tear_down);
	g_test_add("/stripe/ach/return-won", Fixture, "won", set_up, test_ach_return, tear_down);
	g_test_add("/stripe/ach/database-backstop", Fixture, NULL, set_up, test_ach_database_backstop, tear_down);
	g_test_add_func("/stripe/no-keys", test_no_keys);
	g_test_add_func("/stripe/customer-link-owner", test_customer_link_owner);
	g_test_add_func("/stripe/dependency-pin", test_dependency_pin);
	g_test_add("/stripe/automatic-authorization", Fixture, NULL, set_up, test_automatic_authorization, tear_down);
	g_test_add("/stripe/automatic-authorization-callback", Fixture, "callback", set_up, test_automatic_authorization, tear_down);
	g_test_add("/stripe/automatic-collection", Fixture, "collection", set_up, test_automatic_authorization, tear_down);
	g_test_add("/stripe/automatic-settlement", Fixture, "settlement", set_up, test_automatic_authorization, tear_down);
	g_test_add("/stripe/automatic-new-webhook", Fixture, "new-webhook", set_up, test_automatic_authorization, tear_down);
	g_test_add("/stripe/automatic-failure-recovery", Fixture, "failure-recovery", set_up, test_automatic_authorization, tear_down);
	g_test_add("/stripe/automatic-paused-recovery", Fixture, "paused-recovery", set_up, test_automatic_authorization, tear_down);
	g_test_add("/stripe/automatic-pay-restart", Fixture, "pay-retry", set_up, test_automatic_authorization, tear_down);
	g_test_add("/stripe/automatic-catalog-retirement", Fixture, "catalog", set_up, test_automatic_authorization, tear_down);
	g_test_add("/stripe/automatic-environment", Fixture, "environment", set_up, test_automatic_authorization, tear_down);
	g_test_add("/stripe/automatic-manual-conflict", Fixture, "manual-conflict", set_up, test_automatic_authorization, tear_down);
	g_test_add("/stripe/automatic-manual-recovery", Fixture, "manual-recovery", set_up, test_automatic_authorization, tear_down);
	g_test_add("/stripe/automatic-bank-permission", Fixture, "bank", set_up, test_automatic_authorization, tear_down);
	g_test_add("/stripe/automatic-finance", Fixture, "finance", set_up, test_automatic_authorization, tear_down);
	g_test_add("/stripe/automatic-scheduler", Fixture, "scheduler", set_up, test_automatic_authorization, tear_down);
	g_test_add("/stripe/automatic-action", Fixture, "action", set_up, test_automatic_authorization, tear_down);
	g_test_add("/stripe/automatic-reconcile", Fixture, "reconcile", set_up, test_automatic_authorization, tear_down);
	g_test_add("/stripe/automatic-sweep", Fixture, "sweep", set_up, test_automatic_authorization, tear_down);
	g_test_add("/stripe/automatic-sweep-fiber-revoked", Fixture, "fiber-sweep-revoked", set_up, test_automatic_authorization, tear_down);
	g_test_add("/stripe/automatic-sweep-fiber-waits", Fixture, "fiber-sweep-waits", set_up, test_automatic_authorization, tear_down);
	g_test_add("/stripe/automatic-renewal-collection", Fixture, "renewal-collection", set_up, test_automatic_authorization, tear_down);
	g_test_add("/stripe/automatic-payment-plan", Fixture, "payment-plan", set_up, test_automatic_authorization, tear_down);
	g_test_add("/stripe/automatic-manual-collect", Fixture, "manual-collect", set_up, test_automatic_authorization, tear_down);
	g_test_add("/stripe/final-usage-collection", Fixture, "final-usage-collection", set_up, test_automatic_authorization, tear_down);
	g_test_add("/stripe/automatic-expiry-collision", Fixture, "expiry-collision", set_up, test_automatic_authorization, tear_down);
	g_test_add("/stripe/automatic-retry", Fixture, "retry", set_up, test_automatic_authorization, tear_down);
	g_test_add("/stripe/automatic-cancel", Fixture, "cancel", set_up, test_automatic_authorization, tear_down);
	g_test_add("/stripe/cancel-before-charge", Fixture, "cancel-before-charge", set_up, test_automatic_authorization, tear_down);
	g_test_add("/stripe/price-uniqueness", Fixture, NULL, set_up, test_price_uniqueness, tear_down);
	g_test_add("/stripe/module-start", Fixture, NULL, set_up, test_module_start, tear_down);

	{
		static const gchar *const rules[] = { "status sent", "organization", "open balance", "deleted", "permission" };
		guint i;
		for (i = 0; i < G_N_ELEMENTS(rules); i++)
		{
			g_autofree gchar *path = g_strdup_printf("/stripe/eligibility/%u", i);
			g_test_add(path, Fixture, rules[i], set_up, test_eligibility, tear_down);
		}
	}

	g_test_add_func("/stripe/missing-key", test_missing_key);
	{
		static const gchar *const cases[] = { "checkout", "portal", "customer-reuse", "surfaces", "module-off", "immutable", "completed-duplicate", "unknown-session", "amount-mismatch", "precision-mismatch", "overflow-mismatch", "currency-mismatch", "bad-signature", "rollback", "virtual-currency", "slow", "slow-reads", "isolation", "disconnect" };
		guint i;
		for (i = 0; i < G_N_ELEMENTS(cases); i++)
		{
			g_autofree gchar *path = g_strconcat("/stripe/", cases[i], NULL);
			g_test_add(path, Fixture, cases[i], set_up, test_flow, tear_down);
		}
	}
	{
		static const gchar *const cases[] = { "exact", "quantity", "amount", "currency", "inactive", "recurring", "tiered", "transform", "decimal", "overflow", "discount", "tax", "JPY", "ISK", "UGX", "MGA" };
		guint i;
		for (i = 0; i < G_N_ELEMENTS(cases); i++)
		{
			g_autofree gchar *path = g_strconcat("/stripe/remote-price/", cases[i], NULL);
			g_test_add(path, Fixture, cases[i], set_up, test_remote_price, tear_down);
		}
	}
	environment();
	g_test_add("/stripe/price-migration-rollback", Fixture, NULL, set_up, test_price_migration_rollback, tear_down);
	g_test_add("/stripe/payout-dispute-chargeback", Fixture, NULL, set_up, test_payout_dispute_chargeback, tear_down);
	g_test_add_func("/stripe/account-binding-metadata", test_account_binding_metadata);
	g_test_add("/stripe/binding-organizations", Fixture, NULL, set_up, test_binding_organizations, tear_down);
	g_test_add("/stripe/binding-settings-ui", Fixture, "settings-ui", set_up, test_binding, tear_down);
	g_test_add("/stripe/binding-settings-slow", Fixture, "settings-slow", set_up, test_binding, tear_down);
	g_test_add("/stripe/descriptor-suffix", Fixture, NULL, set_up, test_descriptor_suffix, tear_down);
	g_test_add("/stripe/return-urls-alone", Fixture, NULL, set_up, test_return_urls_alone, tear_down);
	g_test_add("/stripe/binding-migration", Fixture, NULL, set_up, test_binding_migration, tear_down);
	g_test_add("/stripe/binding-rotation", Fixture, "rotation", set_up, test_binding, tear_down);
	g_test_add("/stripe/binding-replacement", Fixture, "replacement", set_up, test_binding, tear_down);
	g_test_add("/stripe/binding-authorization", Fixture, "authorization", set_up, test_binding, tear_down);
	g_test_add("/stripe/automatic-tenant-lifecycle", Fixture, "tenant-lifecycle", set_up, test_automatic_authorization, tear_down);
	g_test_add("/stripe/hosted-saved-card", Fixture, NULL, set_up, test_hosted_saved_card, tear_down);
	g_test_add("/stripe/hosted-setup-intent-before-checkout", Fixture, "setup-intent-first", set_up, test_hosted_saved_card, tear_down);
	g_test_add("/stripe/hosted-card-confirmed-on-return", Fixture, "confirm-on-return", set_up, test_hosted_saved_card, tear_down);
	g_test_add("/stripe/hosted-change-card", Fixture, "change-card", set_up, test_hosted_saved_card, tear_down);
	g_test_add("/stripe/hosted-change-card-on-return", Fixture, "change-card-return", set_up, test_hosted_saved_card, tear_down);
	g_test_add("/stripe/hosted-change-card-retire", Fixture, "change-card-retire", set_up, test_hosted_saved_card, tear_down);
	g_test_add("/stripe/hosted-expired-then-published", Fixture, "expired", set_up, test_hosted_saved_card, tear_down);
	g_test_add("/stripe/hosted-money-back", Fixture, "money-back", set_up, test_hosted_saved_card, tear_down);
	g_test_add("/stripe/hosted-money-back-lost", Fixture, "money-back-lost", set_up, test_hosted_saved_card, tear_down);
	g_test_add("/stripe/hosted-slow-provider", Fixture, NULL, set_up, test_hosted_slow_provider, tear_down);
	g_test_add("/stripe/later-refused", Fixture, NULL, set_up, test_later_refused, tear_down);
	g_test_add("/stripe/hosted-slow-provider-fails", Fixture, "fails", set_up, test_hosted_slow_provider, tear_down);
	g_test_add("/stripe/hosted-slow-provider-order", Fixture, NULL, set_up, test_hosted_slow_provider_order, tear_down);
	g_test_add("/stripe/hosted-concurrent", Fixture, "concurrent", set_up, test_hosted_saved_card, tear_down);
	g_test_add("/stripe/hosted-money-back-refund-held", Fixture, "refund-held", set_up, test_hosted_saved_card, tear_down);
	g_test_add("/stripe/hosted-setup-race", Fixture, "setup", set_up, test_hosted_card_race, tear_down);
	g_test_add("/stripe/hosted-change-card-race", Fixture, "change-card", set_up, test_hosted_card_race, tear_down);
	g_test_add("/stripe/hosted-setup-action-race", Fixture, "setup-action", set_up, test_hosted_action_race, tear_down);
	g_test_add("/stripe/hosted-action-setup-race", Fixture, "action-setup", set_up, test_hosted_action_race, tear_down);
	g_test_add("/stripe/hosted-publish-collect-race", Fixture, "publish-collect", set_up, test_hosted_action_race, tear_down);
	g_test_add("/stripe/hosted-publish-sweep-race", Fixture, "publish-sweep", set_up, test_hosted_action_race, tear_down);
	g_test_add("/stripe/hosted-publish-sweep-fiber-race", Fixture, "publish-sweep-fiber", set_up, test_hosted_action_race, tear_down);
	g_test_add("/stripe/hosted-setup-verify-race", Fixture, NULL, set_up, test_hosted_verify_race, tear_down);
	g_test_add("/stripe/hosted-setup-timer-race", Fixture, NULL, set_up, test_hosted_setup_timer_race, tear_down);
	g_test_add("/stripe/fiber/retry-after", Fixture, NULL, set_up, test_fiber_retry_after, tear_down);
	g_test_add("/stripe/fiber/retry-budget", Fixture, NULL, set_up, test_fiber_retry_budget, tear_down);
	g_test_add("/stripe/fiber/deadline", Fixture, NULL, set_up, test_fiber_deadline, tear_down);
	g_test_add("/stripe/fiber/transaction-blocks", Fixture, NULL, set_up, test_fiber_transaction_blocks, tear_down);
	g_test_add("/stripe/fiber/wake-waits-for-transaction", Fixture, NULL, set_up, test_fiber_wake_waits_for_transaction, tear_down);
	g_test_add("/stripe/fiber/wake-on-transaction-end", Fixture, NULL, set_up, test_fiber_wake_on_transaction_end, tear_down);
	g_test_add("/stripe/fiber/count", Fixture, NULL, set_up, test_fiber_count, tear_down);
	g_test_add("/stripe/hosted-money-back-late", Fixture, "money-back-late", set_up, test_hosted_saved_card, tear_down);
	g_test_add("/stripe/connect/create", Fixture, NULL, set_up, test_connect_create, tear_down);
	g_test_add("/stripe/connect/prefill", Fixture, NULL, set_up, test_connect_prefill, tear_down);
	g_test_add("/stripe/connect/refuse-keys", Fixture, "keys", set_up, test_connect_refusals, tear_down);
	g_test_add("/stripe/connect/refuse-viewer", Fixture, "viewer", set_up, test_connect_refusals, tear_down);
	g_test_add("/stripe/connect/refuse-http", Fixture, "http", set_up, test_connect_refusals, tear_down);
	g_test_add("/stripe/connect/off", Fixture, "off", set_up, test_connect_refusals, tear_down);
	g_test_add("/stripe/connect/status", Fixture, NULL, set_up, test_connect_status, tear_down);
	g_test_add("/stripe/connect/off-keys", Fixture, NULL, set_up, test_connect_off_keys, tear_down);
	g_test_add("/stripe/connect/status-off", Fixture, NULL, set_up, test_connect_status_off, tear_down);
	g_test_add("/stripe/connect/status-off-http", Fixture, NULL, set_up, test_connect_status_off_http, tear_down);
	g_test_add("/stripe/connect/webhooks", Fixture, NULL, set_up, test_connect_charges_and_webhooks, tear_down);
	g_test_add("/stripe/connect/webhooks-http", Fixture, "http", set_up, test_connect_charges_and_webhooks, tear_down);
	g_test_add("/stripe/connect/slow", Fixture, "slow", set_up, test_connect_charges_and_webhooks, tear_down);
	g_test_add("/stripe/connect/live", Fixture, "live", set_up, test_connect_live, tear_down);
	g_test_add("/stripe/connect/live-restricted", Fixture, "restricted", set_up, test_connect_live, tear_down);
	g_test_add("/stripe/connect/live-mismatch", Fixture, "mismatch", set_up, test_connect_live, tear_down);
	g_test_add("/stripe/connect/live-switch", Fixture, "switch", set_up, test_connect_live, tear_down);

	return g_test_run();
}
