/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <venture.h>
#include <string.h>
#include "venture-test-util.h"
#include "venture-test-ready-database.h"

typedef struct {
	gboolean done;
	GError *error;
	GBytes *bytes;
	gchar *out, *err;
} Result;
typedef struct {
	VentureConfig *config;
	VentureDatabase *db;
	VentureContext *context;
	VentureWebServer *server;
	gchar *directory;
	gint64 org;
} Fixture;
static void setup(Fixture *f, gconstpointer unused)
{
	g_autoptr(GError) error = NULL;
	guint16 port = 0;
	(void)unused;
	g_assert_no_error(error);
	f->directory = g_dir_make_tmp("venture-calendar-surfaces-XXXXXX", &error);
	g_assert_no_error(error);
	f->config = venture_config_new();
	g_object_set(f->config, "state-dir", f->directory, "server-bind-address", "127.0.0.1", "server-port", (gint64)port, "security-require-auth", FALSE, NULL);
	f->db = venture_database_new("sqlite://:memory:", &error);
	g_assert_no_error(error);
	f->context = venture_context_new(f->config, f->db);
	g_assert_true(venture_test_database_make_ready(f->db, &error));
	g_assert_no_error(error);
	f->org = venture_context_get_default_organization_id(f->context);
	f->server = venture_web_server_new(f->context, &error);
	g_assert_no_error(error);
	g_assert_true(venture_web_server_start(f->server, &error));
	g_assert_no_error(error);
	port = venture_web_server_get_port(f->server);
}
static void teardown(Fixture *f, gconstpointer unused)
{
	(void)unused;
	venture_web_server_stop(f->server);
	g_clear_object(&f->server); g_clear_object(&f->context); g_clear_object(&f->db);
	g_clear_object(&f->config);
	venture_test_remove_tree(f->directory); g_free(f->directory);
}
static void http_done(GObject *source, GAsyncResult *result, gpointer data)
{
	Result *r = data;
	r->bytes = soup_session_send_and_read_finish(SOUP_SESSION(source), result, &r->error);
	r->done = TRUE;
}
static guint request_as(Fixture *f, const gchar *method, const gchar *path, const gchar *content_type, const gchar *body, gchar **out)
{
	g_autoptr(SoupSession) session = soup_session_new_with_options("timeout", 15, NULL);
	g_autofree gchar *url = g_strconcat(venture_web_server_get_base_url(f->server), path, NULL);
	g_autoptr(SoupMessage) message = soup_message_new(method, url);
	Result result;
	memset(&result, 0, sizeof(result));
	soup_message_set_flags(message, SOUP_MESSAGE_NO_REDIRECT);
	if (body) {
		g_autoptr(GBytes) bytes = g_bytes_new(body, strlen(body));
		soup_message_set_request_body_from_bytes(message, content_type, bytes);
	}
	soup_session_send_and_read_async(session, message, G_PRIORITY_DEFAULT, NULL, http_done, &result);
	while (!result.done) g_main_context_iteration(NULL, TRUE);
	g_assert_no_error(result.error);
	if (out) *out = g_strndup(g_bytes_get_data(result.bytes, NULL), g_bytes_get_size(result.bytes));
	g_bytes_unref(result.bytes);
	return soup_message_get_status(message);
}
static guint request(Fixture *f, const gchar *method, const gchar *path, const gchar *body, gchar **out)
{
	return request_as(f, method, path, "application/json", body, out);
}
/* xff NULL sends no X-Forwarded-For. The peer of this fixture is 127.0.0.1. body NULL sends no entity. */
static guint request_xff(Fixture *f, const gchar *method, const gchar *path, const gchar *xff, const gchar *body, gchar **out)
{
	g_autoptr(SoupSession) session = soup_session_new_with_options("timeout", 15, NULL);
	g_autofree gchar *url = g_strconcat(venture_web_server_get_base_url(f->server), path, NULL);
	g_autoptr(SoupMessage) message = soup_message_new(method, url);
	Result result;
	memset(&result, 0, sizeof(result));
	soup_message_set_flags(message, SOUP_MESSAGE_NO_REDIRECT);
	if (xff != NULL)
		soup_message_headers_replace(soup_message_get_request_headers(message), "X-Forwarded-For", xff);
	if (body != NULL)
	{
		g_autoptr(GBytes) bytes = g_bytes_new(body, strlen(body));
		soup_message_set_request_body_from_bytes(message, "application/json", bytes);
	}
	soup_session_send_and_read_async(session, message, G_PRIORITY_DEFAULT, NULL, http_done, &result);
	while (!result.done) g_main_context_iteration(NULL, TRUE);
	g_assert_no_error(result.error);
	if (out) *out = g_strndup(g_bytes_get_data(result.bytes, NULL), g_bytes_get_size(result.bytes));
	g_bytes_unref(result.bytes);
	return soup_message_get_status(message);
}
static void cli_done(GObject *source, GAsyncResult *result, gpointer data)
{
	Result *r = data;
	g_subprocess_communicate_utf8_finish(G_SUBPROCESS(source), result, &r->out, &r->err, &r->error);
	r->done = TRUE;
}
static gboolean cli_timeout(gpointer process) { g_subprocess_force_exit(process); return G_SOURCE_CONTINUE; }
static gchar *cli(Fixture *f, const gchar *const *args, gboolean expect_success)
{
	g_autoptr(GSubprocessLauncher) launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE);
	g_autoptr(GSubprocess) process = NULL;
	g_autoptr(GPtrArray) argv = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GError) error = NULL;
	Result result;
	guint i, timeout;
	memset(&result, 0, sizeof(result));
	g_ptr_array_add(argv, g_canonicalize_filename(VENTURE_TEST_BIN_DIR "/venturectl", NULL));
	g_ptr_array_add(argv, g_strdup("--server")); g_ptr_array_add(argv, g_strdup(venture_web_server_get_base_url(f->server)));
	g_ptr_array_add(argv, g_strdup("-f")); g_ptr_array_add(argv, g_strdup("json"));
	for (i = 0; args[i]; i++) g_ptr_array_add(argv, g_strdup(args[i]));
	g_ptr_array_add(argv, NULL);
	g_subprocess_launcher_setenv(launcher, "VENTURE_TOKEN", "calendar-fixture", TRUE);
	process = g_subprocess_launcher_spawnv(launcher, (const gchar *const *)argv->pdata, &error);
	g_assert_no_error(error);
	timeout = g_timeout_add_seconds(30, cli_timeout, process);
	g_subprocess_communicate_utf8_async(process, NULL, NULL, cli_done, &result);
	while (!result.done) g_main_context_iteration(NULL, TRUE);
	g_source_remove(timeout);
	g_assert_no_error(result.error);
	if (g_subprocess_get_successful(process) != expect_success) g_test_message("CLI: %s / %s", result.out, result.err);
	g_assert_true(g_subprocess_get_successful(process) == expect_success);
	if (!expect_success) { g_free(result.out); return g_steal_pointer(&result.err); }
	g_free(result.err);
	return result.out;
}
static void save(Fixture *f, VentureEntity *e)
{
	g_autoptr(GError) error = NULL;
	g_assert_true(venture_database_save(f->db, e, NULL, &error));
	g_assert_no_error(error);
}

/* Rule 5: the CLI verb reaches the sweep; a broken account is reported, never contacted. */
static void test_cli_sync(Fixture *f, gconstpointer unused)
{
	const gchar *sync[] = { "calendar", "sync", NULL };
	const gchar *staged[] = { "--stage", "calendar", "sync", NULL };
	const gchar *bare[] = { "calendar", NULL };
	g_autofree gchar *empty = cli(f, sync, TRUE), *broken = NULL, *refused = NULL, *usage = NULL;
	g_autoptr(JsonNode) node = json_from_string(empty, NULL);
	g_autoptr(VentureEntity) account = NULL;
	(void)unused;
	g_assert_nonnull(node);
	g_assert_cmpint(venture_json_object_get_int(json_node_get_object(node), "accounts", -1), ==, 0);
	account = g_object_new(VENTURE_TYPE_CALENDAR_ACCOUNT, "organization-id", f->org, "url", "https://dav.venture.test/", "owner", "ben",
		"username", "ben", "secret-env", "VENTURE_CALDAV_SURFACE_MISSING", "calendar-path", "/calendars/ben/", "active", TRUE, NULL);
	save(f, account);
	broken = cli(f, sync, TRUE);
	g_assert_nonnull(strstr(broken, "operator allowlist"));
	g_assert_null(strstr(broken, "VENTURE_CALDAV_SURFACE_MISSING"));
	g_assert_nonnull(strstr(broken, "\"accounts\""));
	refused = cli(f, staged, FALSE);
	g_assert_nonnull(strstr(refused, "--stage"));
	usage = cli(f, bare, FALSE);
	g_assert_nonnull(strstr(usage, "calendar sync"));
}
static void test_api_guards(Fixture *f, gconstpointer unused)
{
	(void)unused;
	g_assert_cmpuint(request(f, "POST", "/api/v1/calendar/sync", "{\"limit\":0}", NULL), ==, 422);
	g_assert_cmpuint(request(f, "POST", "/api/v1/calendar/sync?stage=1", "{}", NULL), ==, 422);
	g_assert_cmpuint(request(f, "POST", "/api/v1/calendar/sync", "{}", NULL), ==, 200);
	venture_config_set_module_enabled(f->config, "calendar", FALSE);
	g_assert_cmpuint(request(f, "POST", "/api/v1/calendar/sync", "{}", NULL), ==, 404);
	g_assert_cmpuint(request(f, "GET", "/api/v1/calendar_account", NULL, NULL), ==, 404);
	g_assert_cmpuint(request(f, "GET", "/book/anything", NULL, NULL), ==, 404);
	venture_config_set_module_enabled(f->config, "calendar", TRUE);
}

/* Rule 4 over HTTP: the public page lists slots and books one; the second booking is refused. */
static void test_booking_page(Fixture *f, gconstpointer unused)
{
	g_autoptr(VentureEntity) page = NULL;
	g_autofree gchar *html = NULL, *json = NULL, *created = NULL, *taken = NULL, *formed = NULL;
	g_autoptr(JsonNode) slots = NULL;
	g_autofree gchar *first = NULL, *second = NULL, *body = NULL, *form = NULL;
	JsonArray *array;
	(void)unused;
	g_assert_cmpuint(request(f, "GET", "/book/nobody", NULL, NULL), ==, 404);
	page = g_object_new(VENTURE_TYPE_BOOKING_PAGE, "organization-id", f->org, "title", "Intro call", "slug", "intro", "owner", "ben",
		"duration-minutes", (gint64)30, "buffer-minutes", (gint64)0, "timezone", "UTC",
		"availability", "{\"mon\":\"00:00-24:00\",\"tue\":\"00:00-24:00\",\"wed\":\"00:00-24:00\",\"thu\":\"00:00-24:00\",\"fri\":\"00:00-24:00\",\"sat\":\"00:00-24:00\",\"sun\":\"00:00-24:00\"}",
		"horizon-days", (gint64)3, "active", TRUE, NULL);
	save(f, page);
	g_assert_cmpuint(request(f, "GET", "/book/intro", NULL, &html), ==, 200);
	g_assert_nonnull(strstr(html, "Intro call"));
	g_assert_nonnull(strstr(html, "<select name=\"start\""));
	g_assert_nonnull(strstr(html, "action=\"/book/intro\""));
	g_assert_cmpuint(request(f, "GET", "/book/intro?format=json", NULL, &json), ==, 200);
	slots = json_from_string(json, NULL);
	array = json_node_get_array(slots);
	g_assert_cmpuint(json_array_get_length(array), >, 2);
	first = g_strdup(venture_json_object_get_string(json_array_get_object_element(array, 0), "start", ""));
	second = g_strdup(venture_json_object_get_string(json_array_get_object_element(array, 1), "start", ""));
	body = g_strdup_printf("{\"start\":\"%s\",\"name\":\"Grace\",\"email\":\"grace@hopper.test\",\"notes\":\"Billing\"}", first);
	g_assert_cmpuint(request(f, "POST", "/book/intro", body, &created), ==, 201);
	g_assert_nonnull(strstr(created, "Intro call with Grace"));
	g_assert_cmpuint(request(f, "POST", "/book/intro", body, &taken), ==, 409);
	{
		g_autoptr(VentureQuery) q = venture_query_new(VENTURE_TYPE_ACTIVITY);
		venture_query_set_organization(q, f->org);
		g_assert_cmpint(venture_database_count(f->db, q, NULL), ==, 1);
	}
	/* A browser form books the next slot. */
	{
		g_autofree gchar *escaped = g_uri_escape_string(second, NULL, FALSE);
		form = g_strdup_printf("start=%s&name=Linus&email=linus%%40example.test&notes=", escaped);
	}
	g_assert_cmpuint(request_as(f, "POST", "/book/intro", "application/x-www-form-urlencoded", form, &formed), ==, 201);
	g_assert_nonnull(strstr(formed, "Booked"));
	g_assert_cmpuint(request_as(f, "POST", "/book/intro", "application/x-www-form-urlencoded", form, NULL), ==, 409);
	g_assert_cmpuint(request(f, "POST", "/book/intro", "{\"start\":\"\",\"name\":\"\",\"email\":\"\"}", NULL), ==, 422);
	/* The owner API stages the shared action without touching the booking.
	 * Approval cancels it; the generated CLI can safely repeat that action. */
	{
		g_autoptr(JsonNode) record = json_from_string(created, NULL), proposal = NULL;
		g_autoptr(VentureEntity) current = NULL;
		g_autofree gchar *id_text = NULL, *path = NULL, *stage_path = NULL, *staged = NULL, *approve = NULL, *result = NULL, *again = NULL;
		gint64 id = venture_json_object_get_int(json_node_get_object(record), "id", 0);
		const gchar *args[] = { "act", "activity", NULL, "cancel_booking", NULL };
		JsonObject *card;
		gint status;
		g_assert_cmpint(id, >, 0);
		id_text = g_strdup_printf("%" G_GINT64_FORMAT, id); args[2] = id_text;
		path = g_strdup_printf("/api/v1/activity/%s/actions/cancel_booking", id_text);
		stage_path = g_strconcat(path, "?stage=1", NULL);
		g_assert_cmpuint(request(f, "POST", path, "{\"recipient\":\"elsewhere@example.test\"}", NULL), ==, 422);
		g_assert_cmpuint(request(f, "POST", stage_path, "{}", &staged), ==, 202);
		proposal = json_from_string(staged, NULL);
		card = json_object_get_object_member(json_node_get_object(proposal), "confirmation");
		approve = g_strdup_printf("/api/v1/confirmations/%s/approve", json_object_get_string_member(card, "id"));
		current = venture_database_get(f->db, VENTURE_TYPE_ACTIVITY, id, NULL);
		g_object_get(current, "status", &status, NULL); g_assert_cmpint(status, ==, VENTURE_ACTIVITY_STATUS_PLANNED);
		g_assert_cmpuint(request(f, "POST", approve, "{}", &result), ==, 200);
		g_clear_object(&current);
		current = venture_database_get(f->db, VENTURE_TYPE_ACTIVITY, id, NULL);
		g_object_get(current, "status", &status, NULL); g_assert_cmpint(status, ==, VENTURE_ACTIVITY_STATUS_CANCELLED);
		g_assert_null(strstr(result, "secret")); g_assert_null(strstr(result, "/manage/"));
		again = cli(f, args, TRUE);
		g_assert_nonnull(strstr(again, "cancelled"));
		g_assert_null(strstr(again, "secret"));
	}
}

static void test_booking_named_resource_page(Fixture *f, gconstpointer unused)
{
	g_autoptr(VentureEntity) page = NULL;
	g_autoptr(JsonNode) slots = NULL;
	g_autofree gchar *html = NULL, *json = NULL, *start = NULL, *body = NULL;
	JsonArray *array;
	(void)unused;
	page = g_object_new(VENTURE_TYPE_BOOKING_PAGE, "organization-id", f->org,
		"title", "Example Lanes", "slug", "example-lanes", "owner", "ben",
		"duration-minutes", (gint64)30, "timezone", "UTC", "horizon-days", (gint64)2,
		"availability", "{\"mon\":\"00:00-24:00\",\"tue\":\"00:00-24:00\",\"wed\":\"00:00-24:00\",\"thu\":\"00:00-24:00\",\"fri\":\"00:00-24:00\",\"sat\":\"00:00-24:00\",\"sun\":\"00:00-24:00\"}",
		"resources", "[{\"name\":\"Lane 1\",\"max_group_size\":4},{\"name\":\"Lane 2\",\"max_group_size\":4}]",
		"resource-selection", "pick", "active", TRUE, NULL);
	save(f, page);
	g_assert_cmpuint(request(f, "GET", "/book/example-lanes", NULL, &html), ==, 200);
	g_assert_nonnull(strstr(html, "Group size"));
	g_assert_nonnull(strstr(html, "Lane 1"));
	g_assert_cmpuint(request(f, "GET", "/book/example-lanes?format=json", NULL, &json), ==, 200);
	slots = json_from_string(json, NULL); array = json_node_get_array(slots);
	g_assert_cmpuint(json_array_get_length(array), >, 0);
	start = g_strdup(json_object_get_string_member(json_array_get_object_element(array, 0), "start"));
	body = g_strdup_printf("{\"start\":\"%s\",\"resource\":\"Lane 1\",\"group_size\":3,\"name\":\"Visitor\",\"email\":\"visitor@example.test\"}", start);
	g_assert_cmpuint(request(f, "POST", "/book/example-lanes", body, NULL), ==, 201);
	g_assert_cmpuint(request(f, "POST", "/book/example-lanes", body, NULL), ==, 409);
	g_clear_pointer(&body, g_free);
	{
		g_autofree gchar *choice = g_strdup_printf("%s|Lane 2", start);
		g_autofree gchar *encoded = g_uri_escape_string(choice, NULL, TRUE);
		body = g_strdup_printf("start=%s&group_size=5&name=Large+group&email=large%%40example.test", encoded);
	}
	g_clear_pointer(&html, g_free);
	g_assert_cmpuint(request_as(f, "POST", "/book/example-lanes", "application/x-www-form-urlencoded", body, &html), ==, 409);
	g_assert_nonnull(strstr(html, "call us"));
	g_clear_pointer(&body, g_free);
	body = g_strdup_printf("{\"start\":\"%s\",\"resource\":\"Lane 2\",\"group_size\":3,\"name\":\"Visitor 2\",\"email\":\"visitor2@example.test\"}", start);
	g_assert_cmpuint(request(f, "POST", "/book/example-lanes", body, NULL), ==, 201);
}

/* The public route must recheck an offered time after a work order is saved. */
static void test_booking_job_window(Fixture *f, gconstpointer unused)
{
	g_autoptr(VentureEntity) page = NULL, job = NULL;
	g_autoptr(VentureCompany) company = venture_company_new();
	g_autoptr(VentureInvoice) invoice = venture_invoice_new();
	g_autoptr(GDateTime) start = NULL, end = NULL;
	g_autoptr(JsonNode) slots = NULL, after = NULL;
	g_autofree gchar *json = NULL, *first = NULL, *second = NULL, *body = NULL;
	guint i;
	(void)unused;
	page = g_object_new(VENTURE_TYPE_BOOKING_PAGE, "organization-id", f->org,
		"title", "Daycare visit", "slug", "daycare-visit", "owner", "ben",
		"duration-minutes", (gint64)30, "timezone", "UTC",
		"availability", "{\"mon\":\"00:00-24:00\",\"tue\":\"00:00-24:00\",\"wed\":\"00:00-24:00\",\"thu\":\"00:00-24:00\",\"fri\":\"00:00-24:00\",\"sat\":\"00:00-24:00\",\"sun\":\"00:00-24:00\"}",
		"horizon-days", (gint64)3, "active", TRUE, NULL);
	save(f, page);
	g_assert_cmpuint(request(f, "GET", "/book/daycare-visit?format=json", NULL, &json), ==, 200);
	slots = json_from_string(json, NULL);
	g_assert_cmpuint(json_array_get_length(json_node_get_array(slots)), >, 6);
	first = g_strdup(venture_json_object_get_string(json_array_get_object_element(json_node_get_array(slots), 4), "start", ""));
	second = g_strdup(venture_json_object_get_string(json_array_get_object_element(json_node_get_array(slots), 5), "start", ""));
	start = venture_time_from_string(first, NULL);
	end = g_date_time_add_minutes(start, 60);
	g_object_set(company, "name", "Example Daycare", NULL);
	venture_entity_set_organization_id(VENTURE_ENTITY(company), f->org);
	save(f, VENTURE_ENTITY(company));
	venture_entity_set_organization_id(VENTURE_ENTITY(invoice), f->org);
	g_object_set(invoice, "number", "INV-DAYCARE", "company-id", venture_entity_get_id(VENTURE_ENTITY(company)), NULL);
	save(f, VENTURE_ENTITY(invoice));
	job = g_object_new(VENTURE_TYPE_JOB, "organization-id", f->org, "title", "Miso daycare",
		"company-id", venture_entity_get_id(VENTURE_ENTITY(company)), "window-start", start,
		"window-end", end, "status", VENTURE_JOB_INVOICED,
		"invoice-id", venture_entity_get_id(VENTURE_ENTITY(invoice)), NULL);
	save(f, job);
	g_clear_pointer(&json, g_free);
	g_assert_cmpuint(request(f, "GET", "/book/daycare-visit?format=json", NULL, &json), ==, 200);
	after = json_from_string(json, NULL);
	for (i = 0; i < json_array_get_length(json_node_get_array(after)); i++)
	{
		const gchar *offered = venture_json_object_get_string(json_array_get_object_element(json_node_get_array(after), i), "start", "");
		g_assert_cmpstr(offered, !=, first);
		g_assert_cmpstr(offered, !=, second);
	}
	body = g_strdup_printf("{\"start\":\"%s\",\"name\":\"Visitor\",\"email\":\"visitor@example.test\"}", first);
	g_assert_cmpuint(request(f, "POST", "/book/daycare-visit", body, NULL), ==, 409);
	g_clear_pointer(&body, g_free);
	body = g_strdup_printf("{\"start\":\"%s\",\"name\":\"Visitor\",\"email\":\"visitor@example.test\"}", second);
	g_assert_cmpuint(request(f, "POST", "/book/daycare-visit", body, NULL), ==, 409);
	{
		g_autoptr(VentureQuery) contacts = venture_query_new(VENTURE_TYPE_CONTACT);
		venture_query_set_organization(contacts, f->org);
		g_assert_cmpint(venture_database_count(f->db, contacts, NULL), ==, 0);
	}
}

/* A stranger's X-Forwarded-For does not mint a new bucket. /book and manage share that rule. */
static void test_booking_untrusted_ignores_forwarded(Fixture *f, gconstpointer unused)
{
	(void)unused;
	g_object_set(f->config, "security-login-rate-limit", (gint64)2, NULL);
	g_assert_cmpuint(request_xff(f, "GET", "/book/nobody", "203.0.113.10", NULL, NULL), ==, 404);
	g_assert_cmpuint(request_xff(f, "GET", "/book/nobody", "203.0.113.11", NULL, NULL), ==, 404);
	g_assert_cmpuint(request_xff(f, "GET", "/book/nobody", "203.0.113.12", NULL, NULL), ==, 429);
	/* Manage shares the spent peer bucket; a spoofed hop does not open a new one. */
	g_assert_cmpuint(request_xff(f, "GET", "/book/nobody/manage/nope", "203.0.113.20", NULL, NULL), ==, 429);
	g_assert_cmpuint(request_xff(f, "GET", "/book/nobody/manage/nope", "203.0.113.21", NULL, NULL), ==, 429);
}

/* A configured relay's last X-Forwarded-For hop is the limiter key and the audit address. */
static void test_booking_relay_limits_by_visitor(Fixture *f, gconstpointer unused)
{
	const gchar *relays[] = { "127.0.0.1", NULL };
	g_autoptr(VentureEntity) page = NULL;
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GPtrArray) entries = NULL;
	g_autofree gchar *json = NULL, *created = NULL, *body = NULL, *first = NULL, *address = NULL;
	g_autoptr(JsonNode) slots = NULL;
	(void)unused;
	g_object_set(f->config, "security-login-rate-limit", (gint64)2,
		"security-booking-trusted-relays", relays, NULL);
	g_assert_cmpuint(request_xff(f, "GET", "/book/nobody", "203.0.113.10", NULL, NULL), ==, 404);
	g_assert_cmpuint(request_xff(f, "GET", "/book/nobody", "203.0.113.10", NULL, NULL), ==, 404);
	g_assert_cmpuint(request_xff(f, "GET", "/book/nobody", "203.0.113.10", NULL, NULL), ==, 429);
	g_assert_cmpuint(request_xff(f, "GET", "/book/nobody", "203.0.113.11", NULL, NULL), ==, 404);
	g_assert_cmpuint(request_xff(f, "GET", "/book/nobody", "198.51.100.1, 203.0.113.11", NULL, NULL), ==, 404);
	g_assert_cmpuint(request_xff(f, "GET", "/book/nobody", "198.51.100.1, 203.0.113.11", NULL, NULL), ==, 429);
	g_assert_cmpuint(request_xff(f, "GET", "/book/nobody", "203.0.113.12", NULL, NULL), ==, 404);
	g_assert_cmpuint(request_xff(f, "GET", "/book/nobody", "203.0.113.12, not-an-address", NULL, NULL), ==, 404);
	g_assert_cmpuint(request_xff(f, "GET", "/book/nobody", "not-an-address", NULL, NULL), ==, 404);
	g_assert_cmpuint(request_xff(f, "GET", "/book/nobody", NULL, NULL, NULL), ==, 429);
	g_assert_cmpuint(request_xff(f, "GET", "/book/nobody", "203.0.113.10", NULL, NULL), ==, 429);
	g_assert_cmpuint(request_xff(f, "GET", "/book/relay/manage/nope", "203.0.113.40", NULL, NULL), ==, 404);
	g_assert_cmpuint(request_xff(f, "GET", "/book/relay/manage/nope", "203.0.113.40", NULL, NULL), ==, 404);
	g_assert_cmpuint(request_xff(f, "GET", "/book/relay/manage/nope", "203.0.113.40", NULL, NULL), ==, 429);
	g_assert_cmpuint(request_xff(f, "GET", "/book/relay/manage/nope", "203.0.113.41", NULL, NULL), ==, 404);
	page = g_object_new(VENTURE_TYPE_BOOKING_PAGE, "organization-id", f->org, "title", "Relay call", "slug", "relay", "owner", "ben",
		"duration-minutes", (gint64)30, "buffer-minutes", (gint64)0, "timezone", "UTC",
		"availability", "{\"mon\":\"00:00-24:00\",\"tue\":\"00:00-24:00\",\"wed\":\"00:00-24:00\",\"thu\":\"00:00-24:00\",\"fri\":\"00:00-24:00\",\"sat\":\"00:00-24:00\",\"sun\":\"00:00-24:00\"}",
		"horizon-days", (gint64)3, "active", TRUE, NULL);
	save(f, page);
	g_assert_cmpuint(request_xff(f, "GET", "/book/relay?format=json", "203.0.113.50", NULL, &json), ==, 200);
	slots = json_from_string(json, NULL);
	first = g_strdup(venture_json_object_get_string(json_array_get_object_element(json_node_get_array(slots), 0), "start", ""));
	body = g_strdup_printf("{\"start\":\"%s\",\"name\":\"Pat Example\",\"email\":\"pat@example.com\"}", first);
	g_assert_cmpuint(request_xff(f, "POST", "/book/relay", "198.51.100.1, 203.0.113.50", body, &created), ==, 201);
	query = venture_query_new(VENTURE_TYPE_AUDIT_ENTRY);
	venture_query_add_filter_string(query, "target-type", VENTURE_FILTER_OP_EQ, "activity", NULL);
	entries = venture_database_find(f->db, query, NULL);
	g_assert_nonnull(entries);
	g_assert_cmpuint(entries->len, >=, 1);
	g_object_get(g_ptr_array_index(entries, 0), "ip-address", &address, NULL);
	g_assert_cmpstr(address, ==, "203.0.113.50");
}

/* A priced service: the public read names its price and unit, and a nightly
 * booking returns the stay estimate Venture worked out. */
static gchar *booking_first_slot(Fixture *f, const gchar *slug)
{
	g_autofree gchar *path = g_strdup_printf("/book/%s?format=json", slug), *json = NULL;
	g_autoptr(JsonNode) slots = NULL;
	g_assert_cmpuint(request(f, "GET", path, NULL, &json), ==, 200);
	slots = json_from_string(json, NULL);
	return g_strdup(venture_json_object_get_string(json_array_get_object_element(json_node_get_array(slots), 0), "start", ""));
}
static VentureEntity *booking_priced_page(Fixture *f, const gchar *title, const gchar *slug, VentureMoney *price, const gchar *unit)
{
	VentureEntity *page = g_object_new(VENTURE_TYPE_BOOKING_PAGE, "organization-id", f->org, "title", title, "slug", slug, "owner", "ben",
		"duration-minutes", (gint64)30, "buffer-minutes", (gint64)0, "timezone", "UTC",
		"availability", "{\"mon\":\"00:00-24:00\",\"tue\":\"00:00-24:00\",\"wed\":\"00:00-24:00\",\"thu\":\"00:00-24:00\",\"fri\":\"00:00-24:00\",\"sat\":\"00:00-24:00\",\"sun\":\"00:00-24:00\"}",
		"horizon-days", (gint64)3, "price", price, "price-unit", unit, "active", TRUE, NULL);
	return page;
}
static void test_booking_price(Fixture *f, gconstpointer unused)
{
	g_autoptr(VentureMoney) nightly = venture_money_new(4500, "USD", 2);
	g_autoptr(VentureMoney) negative = venture_money_new(-100, "USD", 2);
	g_autoptr(VentureEntity) stay = booking_priced_page(f, "Boarding", "boarding", nightly, "night");
	g_autoptr(VentureEntity) visit = booking_priced_page(f, "Walk", "walk", NULL, NULL);
	g_autoptr(VentureEntity) bad_unit = booking_priced_page(f, "Week", "week", nightly, "week");
	g_autoptr(VentureEntity) bad_price = booking_priced_page(f, "Free", "free", negative, "visit");
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) read = NULL, other = NULL, made = NULL;
	g_autofree gchar *json = NULL, *walk = NULL, *html = NULL, *created = NULL, *start = NULL, *body = NULL;
	g_autofree gchar *undated = NULL, *backwards = NULL, *dated_walk = NULL, *walk_start = NULL;
	JsonObject *service, *price, *estimate;
	(void)unused;
	save(f, stay); save(f, visit);
	g_assert_false(venture_database_save(f->db, bad_unit, NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION); g_clear_error(&error);
	g_assert_false(venture_database_save(f->db, bad_price, NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION); g_clear_error(&error);
	/* The service read: a price object, never a figure inside the name. */
	g_assert_cmpuint(request(f, "GET", "/book/boarding?format=service", NULL, &json), ==, 200);
	read = json_from_string(json, NULL);
	service = json_node_get_object(read);
	g_assert_cmpstr(venture_json_object_get_string(service, "slug", ""), ==, "boarding");
	g_assert_cmpstr(venture_json_object_get_string(service, "name", ""), ==, "Boarding");
	g_assert_cmpstr(venture_json_object_get_string(service, "unit", ""), ==, "night");
	price = json_object_get_object_member(service, "price");
	g_assert_cmpint(json_object_get_int_member(price, "amount"), ==, 4500);
	g_assert_cmpstr(json_object_get_string_member(price, "currency"), ==, "USD");
	g_assert_cmpint(json_object_get_int_member(price, "exponent"), ==, 2);
	g_assert_cmpuint(request(f, "GET", "/book/walk?format=service", NULL, &walk), ==, 200);
	other = json_from_string(walk, NULL);
	g_assert_cmpstr(venture_json_object_get_string(json_node_get_object(other), "unit", ""), ==, "visit");
	g_assert_false(json_object_has_member(json_node_get_object(other), "price"));
	g_assert_cmpuint(request(f, "GET", "/book/boarding", NULL, &html), ==, 200);
	g_assert_nonnull(strstr(html, "45.00"));
	g_assert_nonnull(strstr(html, "per night"));
	/* A nightly booking needs its dates, in order, and returns the estimate. */
	start = booking_first_slot(f, "boarding");
	undated = g_strdup_printf("{\"start\":\"%s\",\"name\":\"Pat\",\"email\":\"pat@example.test\"}", start);
	g_assert_cmpuint(request(f, "POST", "/book/boarding", undated, NULL), ==, 422);
	backwards = g_strdup_printf("{\"start\":\"%s\",\"name\":\"Pat\",\"email\":\"pat@example.test\",\"arrival_date\":\"2026-11-05\",\"departure_date\":\"2026-11-02\"}", start);
	g_assert_cmpuint(request(f, "POST", "/book/boarding", backwards, NULL), ==, 422);
	body = g_strdup_printf("{\"start\":\"%s\",\"name\":\"Pat\",\"email\":\"pat@example.test\",\"arrival_date\":\"2026-11-02\",\"departure_date\":\"2026-11-05\"}", start);
	g_assert_cmpuint(request(f, "POST", "/book/boarding", body, &created), ==, 201);
	made = json_from_string(created, NULL);
	estimate = json_object_get_object_member(json_node_get_object(made), "estimate");
	g_assert_nonnull(estimate);
	g_assert_cmpint(json_object_get_int_member(estimate, "nights"), ==, 3);
	g_assert_cmpint(json_object_get_int_member(json_object_get_object_member(estimate, "nightly"), "amount"), ==, 4500);
	g_assert_cmpint(json_object_get_int_member(json_object_get_object_member(estimate, "estimate"), "amount"), ==, 13500);
	g_assert_cmpstr(json_object_get_string_member(json_object_get_object_member(estimate, "estimate"), "currency"), ==, "USD");
	g_assert_nonnull(strstr(venture_json_object_get_string(json_node_get_object(made), "body", ""), "3 nights"));
	/* Stay dates belong to a nightly price only. */
	walk_start = booking_first_slot(f, "walk");
	dated_walk = g_strdup_printf("{\"start\":\"%s\",\"name\":\"Pat\",\"email\":\"pat@example.test\",\"arrival_date\":\"2026-11-02\",\"departure_date\":\"2026-11-05\"}", walk_start);
	g_assert_cmpuint(request(f, "POST", "/book/walk", dated_walk, NULL), ==, 422);
}

int main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_test_add("/calendar-surfaces/cli-sync", Fixture, NULL, setup, test_cli_sync, teardown);
	g_test_add("/calendar-surfaces/api-guards", Fixture, NULL, setup, test_api_guards, teardown);
	g_test_add("/calendar-surfaces/booking-page", Fixture, NULL, setup, test_booking_page, teardown);
	g_test_add("/calendar-surfaces/booking-named-resource-page", Fixture, NULL, setup, test_booking_named_resource_page, teardown);
	g_test_add("/calendar-surfaces/booking-job-window", Fixture, NULL, setup, test_booking_job_window, teardown);
	g_test_add("/calendar-surfaces/booking-untrusted-forwarded", Fixture, NULL, setup, test_booking_untrusted_ignores_forwarded, teardown);
	g_test_add("/calendar-surfaces/booking-relay", Fixture, NULL, setup, test_booking_relay_limits_by_visitor, teardown);
	g_test_add("/calendar-surfaces/booking-price", Fixture, NULL, setup, test_booking_price, teardown);
	return g_test_run();
}
