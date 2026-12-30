/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * What the access policy costs an owner's pages on a hosted install shared
 * by many businesses.
 *
 * Every business on a hosted install is somebody's own: its owner signs in
 * with a browser and reads their own lists. A page must cost what that
 * business's records cost, not what the whole install holds. When every list
 * read every business's rows and checked them one at a time, a tiny business
 * waited over a second per click on an install of a hundred others.
 *
 * The measure is the number of SQL statements a signed-in GET's own request
 * sends, which is exact and does not depend on how busy the machine is.
 */
#include <venture.h>
#include <libsoup/soup.h>
#include <string.h>
#include "venture-test-accounting.h"
#include "venture-test-util.h"
#include "venture-test-ready-database.h"
#include "core/venture-fiber-private.h"
#include "web/venture-web-later-private.h"

#define WORKSPACE "5d0c3c8e-6f8e-4d59-9a59-1f3c7c1b2a10"
#define ORIGIN "https://example.test:8443"
#define AUTHORITY "example.test:8443"
#define PASSWORD "owner-test-password"

typedef struct {
	VentureDatabase *db;
	VentureConfig *config;
	VentureContext *context;
	VentureWebServer *server;
	VentureTenantService *service;
	SoupSession *session;
	gchar *directory;
	gchar *cookie;
	gint64 own;
} Fixture;

typedef struct { gboolean done; GBytes *body; GError *error; } Reply;

static void
received(GObject *source, GAsyncResult *result, gpointer data)
{
	Reply *reply = data;
	reply->body = soup_session_send_and_read_finish(SOUP_SESSION(source), result, &reply->error);
	reply->done = TRUE;
}

/* One exchange; the status is returned and the session cookie it set kept. */
static guint
exchange(Fixture *f, const gchar *method, const gchar *path, const gchar *payload, gchar **out_cookie)
{
	g_autofree gchar *url = g_strconcat(venture_web_server_get_base_url(f->server), path, NULL);
	g_autoptr(SoupMessage) message = soup_message_new(method, url);
	SoupMessageHeaders *headers = soup_message_get_request_headers(message);
	Reply reply = { FALSE, NULL, NULL };
	soup_message_set_flags(message, SOUP_MESSAGE_NO_REDIRECT);
	soup_message_headers_replace(headers, "Host", AUTHORITY);
	if (f->cookie) {
		soup_message_headers_replace(headers, "Cookie", f->cookie);
		soup_message_headers_replace(headers, "Origin", ORIGIN);
	}
	if (payload) {
		g_autoptr(GBytes) body = g_bytes_new(payload, strlen(payload));
		soup_message_set_request_body_from_bytes(message, "application/x-www-form-urlencoded", body);
	}
	soup_session_send_and_read_async(f->session, message, G_PRIORITY_DEFAULT, NULL, received, &reply);
	while (!reply.done) g_main_context_iteration(NULL, TRUE);
	g_assert_no_error(reply.error);
	if (out_cookie) {
		GSList *list = soup_cookies_from_response(message), *iter;
		*out_cookie = NULL;
		for (iter = list; iter; iter = iter->next)
			if (!strcmp(soup_cookie_get_name(iter->data), "venture_session") && *soup_cookie_get_value(iter->data)) {
				g_free(*out_cookie);
				*out_cookie = soup_cookie_to_cookie_header(iter->data);
			}
		soup_cookies_free(list);
	}
	g_bytes_unref(reply.body);
	return soup_message_get_status(message);
}

/* A business with its own owner, the way a hosted sign-up leaves it. */
static gint64
business(Fixture *f, const gchar *name, const gchar *username, guint companies)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureTenantMaintenance) maintenance = venture_tenant_service_enter_maintenance(f->service, "Provision a business", &error);
	g_autoptr(VentureEntity) organization = g_object_new(VENTURE_TYPE_ORGANIZATION, "name", name, "slug", username, "active", TRUE, NULL);
	g_autoptr(VentureEntity) user = NULL;
	g_autoptr(VentureEntity) tenant_member = NULL;
	g_autoptr(VentureEntity) org_member = NULL;
	gint64 id;
	guint i;
	g_assert_no_error(error); g_assert_nonnull(maintenance);
	g_assert_true(venture_database_save(f->db, organization, NULL, &error)); g_assert_no_error(error);
	id = venture_entity_get_id(organization);
	user = g_object_new(VENTURE_TYPE_USER, "username", username, "display-name", name, "organization-id", id,
		"role", VENTURE_USER_ROLE_EDITOR, "active", TRUE, NULL);
	g_assert_true(venture_user_set_password(VENTURE_USER(user), PASSWORD, 2000, &error));
	g_assert_true(venture_database_save(f->db, user, NULL, &error)); g_assert_no_error(error);
	tenant_member = g_object_new(VENTURE_TYPE_TENANT_MEMBERSHIP, "name", username,
		"user-id", venture_entity_get_id(user), "role", VENTURE_TENANT_ROLE_MEMBER, "active", TRUE, NULL);
	g_assert_true(venture_database_save(f->db, tenant_member, NULL, &error)); g_assert_no_error(error);
	org_member = g_object_new(VENTURE_TYPE_ORGANIZATION_MEMBERSHIP, "organization-id", id,
		"user-id", venture_entity_get_id(user), "role", VENTURE_ORGANIZATION_ROLE_OWNER, "active", TRUE, NULL);
	g_assert_true(venture_database_save(f->db, org_member, NULL, &error)); g_assert_no_error(error);
	for (i = 0; i < companies; i++) {
		g_autofree gchar *label = g_strdup_printf("Customer %u", i);
		g_autoptr(VentureEntity) company = g_object_new(VENTURE_TYPE_COMPANY, "name", label, "organization-id", id, NULL);
		g_autoptr(VentureEntity) contact = g_object_new(VENTURE_TYPE_CONTACT, "name", label, "organization-id", id, NULL);
		g_assert_true(venture_database_save(f->db, company, NULL, &error)); g_assert_no_error(error);
		g_object_set(contact, "company-id", venture_entity_get_id(company), NULL);
		g_assert_true(venture_database_save(f->db, contact, NULL, &error)); g_assert_no_error(error);
	}
	g_assert_true(venture_tenant_maintenance_finish(maintenance, &error)); g_assert_no_error(error);
	return id;
}

static void
setup(Fixture *f, gconstpointer data)
{
	g_autoptr(GInetAddress) loopback_address = g_inet_address_new_loopback(G_SOCKET_FAMILY_IPV4);
	g_autofree gchar *loopback = g_inet_address_to_string(loopback_address);
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) home = g_object_new(VENTURE_TYPE_ORGANIZATION, "name", "Provider", "active", TRUE,
		"is-default", TRUE, NULL);
	g_autofree gchar *form = g_strdup_printf("username=owner&password=%s", PASSWORD);
	(void)data;
	f->db = venture_test_accounting_database(&error); g_assert_no_error(error);
	f->config = venture_config_new();
	f->directory = g_dir_make_tmp("venture-access-cost-XXXXXX", &error); g_assert_no_error(error);
	f->session = soup_session_new_with_options("timeout", 30, NULL);
	g_object_set(f->config, "hosted-enabled", TRUE, "hosted-workspace-id", WORKSPACE, "hosted-origin", ORIGIN,
		"security-password-iterations", (gint64)2000, "state-dir", f->directory,
		"server-bind-address", loopback, "server-port", (gint64)0, NULL);
	g_assert_true(venture_test_database_make_ready(f->db, &error)); g_assert_no_error(error);
	f->service = venture_tenant_service_get(f->db);
	g_assert_true(venture_tenant_service_configure(f->service, f->config, &error)); g_assert_no_error(error);
	g_assert_true(venture_tenant_service_initialize(f->service, &error)); g_assert_no_error(error);
	g_assert_true(venture_database_save(f->db, home, NULL, &error)); g_assert_no_error(error);
	g_assert_true(venture_tenant_service_bootstrap_admin(f->service, f->config, "provisioner", "private-test-password",
		FALSE, "Page cost fixture", &error)); g_assert_no_error(error);
	f->own = business(f, "Own business", "owner", 2);
	f->context = venture_context_new(f->config, f->db);
	f->server = venture_web_server_new(f->context, &error); g_assert_no_error(error);
	g_assert_true(venture_web_server_start(f->server, &error)); g_assert_no_error(error);
	g_assert_cmpuint(exchange(f, "POST", "/login", form, &f->cookie), ==, 302);
	g_assert_nonnull(f->cookie);
}

static void
teardown(Fixture *f, gconstpointer data)
{
	(void)data;
	venture_web_server_stop(f->server);
	g_clear_object(&f->server);
	g_clear_object(&f->context);
	g_clear_object(&f->session);
	venture_test_accounting_database_cleanup(f->db);
	g_clear_object(&f->db);
	g_clear_object(&f->config);
	venture_test_remove_tree(f->directory);
	g_free(f->directory);
	g_free(f->cookie);
}

/*
 * One GET's own cost, as the request pipeline reports it: the statements and
 * streamed rows of that request's fiber alone.
 *
 * Not venture_database_get_statement_count() (or _streamed_row_count())
 * around the call: that counts everything on the database, and since #98 step 5 the main loop keeps
 * running while a request is parked on a statement, so a timer's fiber
 * could land one inside the window -- 111 == 109 under make -j20 test
 * (ticket #170, as #143 before it).
 */
typedef struct {
	const gchar *path;
	guint64 statements;
	guint64 rows;
	guint answered;
	/* Everything the database streamed over the same window. */
	guint64 database_rows;
	/* Set by the *_ignores_background() tests: run one statement on another
	 * fiber while the request is in flight, and with @stream, walk the
	 * organizations there too. */
	VentureDatabase *inject;
	gboolean stream;
	guint64 background_statements;
	guint64 background_rows;
	gboolean background_ran;
} CostWatch;

/* A request's path carries no query string; the measured one may. */
static gboolean
is_measured(HtmxRequest *request, const CostWatch *watch)
{
	const gchar *path = htmx_request_get_path(request);
	gsize length = strcspn(watch->path, "?");
	return strlen(path) == length && 0 == strncmp(path, watch->path, length);
}

static void
cost_seen(HtmxRequest *request, guint64 statements, guint64 rows, gpointer data)
{
	CostWatch *watch = data;
	if (!is_measured(request, watch)) return;
	watch->statements = statements;
	watch->rows = rows;
	watch->answered++;
}

static gboolean
walk_row(VentureEntity *entity, gpointer data)
{
	(void)entity;
	(void)data;
	return TRUE;
}

/* A timer's work, as far as the database can tell: a fiber of its own. */
static void
background_statement(gpointer data)
{
	CostWatch *watch = data;
	g_autoptr(GError) error = NULL;
	OrmResult *result = venture_database_query_raw(watch->inject, "SELECT 1", NULL, &error);
	g_assert_no_error(error);
	g_clear_object(&result);
	watch->background_statements = venture_fiber_get_statement_count(venture_fiber_current());
	if (watch->stream) {
		g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_ORGANIZATION);
		g_assert_true(venture_database_find_each(watch->inject, query, walk_row, NULL, &error));
		g_assert_no_error(error);
		watch->background_rows = venture_fiber_get_streamed_row_count(venture_fiber_current());
	}
	watch->background_ran = TRUE;
}

/* On the measured request's fiber, just before its route: start the
 * background work, which runs while the request is still in flight. */
static void
inject_background(HtmxRequest *request, gpointer data)
{
	CostWatch *watch = data;
	if (!is_measured(request, watch)) return;
	g_assert_true(venture_fiber_spawn(watch->inject, background_statement, watch, NULL));
}

/* The statements one signed-in GET of @path sends, after a warm-up;
 * @database_statements, when given, is everything the database sent from
 * before the call until the request's own work and any it injected ended. */
static guint64
cost_counted(Fixture *f, const gchar *path, CostWatch *watch, guint64 *database_statements)
{
	guint64 before, rows_before;
	g_assert_cmpuint(exchange(f, "GET", path, NULL, NULL), ==, 200);
	watch->path = path;
	before = venture_database_get_statement_count(f->db);
	rows_before = venture_database_get_streamed_row_count(f->db);
	venture_web_later_set_cost_hook(cost_seen, watch);
	if (NULL != watch->inject) venture_web_later_set_test_hook(inject_background, watch);
	g_assert_cmpuint(exchange(f, "GET", path, NULL, NULL), ==, 200);
	venture_web_later_set_cost_hook(NULL, NULL);
	venture_web_later_set_test_hook(NULL, NULL);
	/* Injected work must have run before the window closes, or it proves
	 * nothing: it may still be queued when the answer arrives. */
	while (NULL != watch->inject && !watch->background_ran) g_main_context_iteration(NULL, TRUE);
	g_assert_cmpuint(watch->answered, ==, 1);
	g_assert_cmpuint(watch->statements, >, 0);
	watch->database_rows = venture_database_get_streamed_row_count(f->db) - rows_before;
	if (NULL != database_statements) *database_statements = venture_database_get_statement_count(f->db) - before;
	return watch->statements;
}

static guint64
cost(Fixture *f, const gchar *path)
{
	CostWatch watch = { 0 };
	return cost_counted(f, path, &watch, NULL);
}

static const gchar *const pages[] = {
	"/", "/e/company", "/e/contact", "/e/invoice", "/e/company/new", "/invoices/compose",
};

/* Twenty other businesses, each with an owner, customers and contacts, add
 * nothing to what this owner's pages cost. */
static void
test_cost_is_local(Fixture *f, gconstpointer data)
{
	guint64 alone[G_N_ELEMENTS(pages)];
	guint64 shared[G_N_ELEMENTS(pages)];
	guint i;
	(void)data;
	for (i = 0; i < G_N_ELEMENTS(pages); i++)
		alone[i] = cost(f, pages[i]);
	for (i = 0; i < 20; i++) {
		g_autofree gchar *name = g_strdup_printf("Other business %u", i);
		g_autofree gchar *username = g_strdup_printf("other%u", i);
		business(f, name, username, 5);
	}
	for (i = 0; i < G_N_ELEMENTS(pages); i++) {
		shared[i] = cost(f, pages[i]);
		g_test_message("%s: %" G_GUINT64_FORMAT " statements alone, %" G_GUINT64_FORMAT " beside 20 businesses",
			pages[i], alone[i], shared[i]);
	}
	for (i = 0; i < G_N_ELEMENTS(pages); i++)
		g_assert_cmpuint(shared[i], ==, alone[i]);
}

/* Nor does a business's own size: twenty more customers, each with a
 * contact, are read in the same statements as two. */
static void
test_cost_is_flat(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	static const gchar *const lists[] = { "/e/company", "/e/contact", "/" };
	guint64 small[G_N_ELEMENTS(lists)];
	guint64 large[G_N_ELEMENTS(lists)];
	guint i;
	(void)data;
	for (i = 0; i < G_N_ELEMENTS(lists); i++)
		small[i] = cost(f, lists[i]);
	for (i = 0; i < 20; i++) {
		g_autoptr(VentureTenantMaintenance) maintenance = venture_tenant_service_enter_maintenance(f->service, "Add a customer", &error);
		g_autofree gchar *label = g_strdup_printf("Later customer %u", i);
		g_autoptr(VentureEntity) company = g_object_new(VENTURE_TYPE_COMPANY, "name", label, "organization-id", f->own, NULL);
		g_autoptr(VentureEntity) contact = g_object_new(VENTURE_TYPE_CONTACT, "name", label, "organization-id", f->own, NULL);
		g_assert_no_error(error);
		g_assert_true(venture_database_save(f->db, company, NULL, &error)); g_assert_no_error(error);
		g_object_set(contact, "company-id", venture_entity_get_id(company), NULL);
		g_assert_true(venture_database_save(f->db, contact, NULL, &error)); g_assert_no_error(error);
		g_assert_true(venture_tenant_maintenance_finish(maintenance, &error)); g_assert_no_error(error);
	}
	for (i = 0; i < G_N_ELEMENTS(lists); i++) {
		large[i] = cost(f, lists[i]);
		g_test_message("%s: %" G_GUINT64_FORMAT " statements with 2 customers, %" G_GUINT64_FORMAT " with 22",
			lists[i], small[i], large[i]);
	}
	for (i = 0; i < G_N_ELEMENTS(lists); i++)
		g_assert_cmpuint(large[i], ==, small[i]);
}

/* The cost is the request's own: a statement another fiber sends while the
 * page is in flight -- a timer's, say -- is in the database's count for that
 * window and not in the request's (ticket #170). */
static void
test_cost_ignores_background(Fixture *f, gconstpointer data)
{
	CostWatch quiet = { 0 };
	CostWatch busy = { 0 };
	guint64 alone, statements, database;
	(void)data;
	alone = cost_counted(f, "/e/company", &quiet, NULL);
	busy.inject = f->db;
	statements = cost_counted(f, "/e/company", &busy, &database);
	g_test_message("/e/company: %" G_GUINT64_FORMAT " statements alone, %" G_GUINT64_FORMAT
		" with background work (%" G_GUINT64_FORMAT " on the database)", alone, statements, database);
	/* The injected statement did run... */
	g_assert_true(busy.background_ran);
	g_assert_cmpuint(busy.background_statements, ==, 1);
	/* ...the request's own cost did not move... */
	g_assert_cmpuint(statements, ==, alone);
	/* ...and the database's count for the window did take it in. */
	g_assert_cmpuint(database, >=, statements + busy.background_statements);
}

/* The rows one signed-in GET of @path reads from the database, after a
 * warm-up: the request fiber's own tally. A list read streams one cursor, so
 * its statement count stays the same however many rows that cursor walks;
 * this counts the rows. */
static guint64
rows_read(Fixture *f, const gchar *path, CostWatch *watch)
{
	cost_counted(f, path, watch, NULL);
	return watch->rows;
}

static const gchar *const lists[] = {
	"/api/v1/organization?order=id&limit=1", "/api/v1/organization",
};

/* The hosted platform's Home reads the owner's business with
 * GET /api/v1/organization?order=id&limit=1. A hosted install judges a
 * list row by row, and every other business's rows were read and built only
 * to be passed over: with 1,278 businesses on staging that one-row read
 * built every business twice (the page, then its total) and took 430 ms.
 * Twenty other businesses must add no row to what this owner's lists read. */
static void
test_rows_are_local(Fixture *f, gconstpointer data)
{
	guint64 alone[G_N_ELEMENTS(lists)];
	guint64 shared[G_N_ELEMENTS(lists)];
	guint i;
	(void)data;
	for (i = 0; i < G_N_ELEMENTS(lists); i++) {
		CostWatch watch = { 0 };
		alone[i] = rows_read(f, lists[i], &watch);
	}
	for (i = 0; i < 20; i++) {
		g_autofree gchar *name = g_strdup_printf("Other business %u", i);
		g_autofree gchar *username = g_strdup_printf("other%u", i);
		business(f, name, username, 5);
	}
	for (i = 0; i < G_N_ELEMENTS(lists); i++) {
		CostWatch watch = { 0 };
		shared[i] = rows_read(f, lists[i], &watch);
		g_test_message("%s: %" G_GUINT64_FORMAT " rows alone, %" G_GUINT64_FORMAT " beside 20 businesses",
			lists[i], alone[i], shared[i]);
	}
	for (i = 0; i < G_N_ELEMENTS(lists); i++)
		g_assert_cmpuint(shared[i], ==, alone[i]);
}

/* Nor do the rows another fiber streams while the list is in flight count
 * against it: they are in the database's count for that window only. */
static void
test_rows_ignore_background(Fixture *f, gconstpointer data)
{
	guint i;
	(void)data;
	for (i = 0; i < G_N_ELEMENTS(lists); i++) {
		CostWatch quiet = { 0 };
		CostWatch busy = { 0 };
		guint64 alone, rows;
		alone = rows_read(f, lists[i], &quiet);
		busy.inject = f->db;
		busy.stream = TRUE;
		rows = rows_read(f, lists[i], &busy);
		g_test_message("%s: %" G_GUINT64_FORMAT " rows alone, %" G_GUINT64_FORMAT
			" with background work (%" G_GUINT64_FORMAT " on the database)",
			lists[i], alone, rows, busy.database_rows);
		/* The request streams rows, and so did the background fiber... */
		g_assert_cmpuint(alone, >, 0);
		g_assert_true(busy.background_ran);
		g_assert_cmpuint(busy.background_rows, >, 0);
		/* ...the request's own rows did not move... */
		g_assert_cmpuint(rows, ==, alone);
		/* ...and the database's count for the window did take them in. */
		g_assert_cmpuint(busy.database_rows, >=, rows + busy.background_rows);
	}
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_test_add("/access-policy/list-rows-are-local", Fixture, NULL, setup, test_rows_are_local, teardown);
	g_test_add("/access-policy/list-rows-ignore-background", Fixture, NULL, setup, test_rows_ignore_background, teardown);
	g_test_add("/access-policy/page-cost-ignores-background", Fixture, NULL, setup, test_cost_ignores_background, teardown);
	g_test_add("/access-policy/page-cost-is-local", Fixture, NULL, setup, test_cost_is_local, teardown);
	g_test_add("/access-policy/page-cost-is-flat", Fixture, NULL, setup, test_cost_is_flat, teardown);
	return g_test_run();
}
