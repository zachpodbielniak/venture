/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Covers src/bankfeed: pluggable feeds, Teller transport, idempotent sync. */
#include <venture.h>
#include <string.h>
#include <libsoup/soup.h>
#include <gio/gio.h>
#include "venture-test-util.h"
#include "venture-test-accounting.h"
#include "venture-test-fiber.h"
#include "venture-test-held.h"
#include "venture-test-ready-database.h"

typedef struct
{
	VentureDatabase *db;
	VentureConfig *config;
	VentureContext *context;
	gint64 org;
	gint64 bank_id;
	gchar *file_dir;	/* a file database's directory, when setup_file() made one */
} Fixture;

/* Set around setup() by setup_file(): a file database read on workers, as
 * a served install's is, so a main loop run in place (whose gate holds the
 * workers shut) shows in a record GET's time. */
static gboolean setup_file_database;

typedef struct { GObject parent; GPtrArray *items; gchar *name; } FakeFeed;
typedef struct { GObjectClass parent; } FakeFeedClass;
GType fake_feed_get_type(void);
static void fake_feed_iface(VentureBankFeedInterface *iface);
G_DEFINE_TYPE_WITH_CODE(FakeFeed, fake_feed, G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(VENTURE_TYPE_BANK_FEED, fake_feed_iface))
static const gchar *fake_feed_name(VentureBankFeed *self)
{
	return ((FakeFeed *)self)->name ? ((FakeFeed *)self)->name : "fake";
}
static GPtrArray *
fake_feed_fetch(VentureBankFeed *feed, const gchar *account_id, GDateTime *from,
	GDateTime *to, const gchar *currency, GError **error)
{
	FakeFeed *self = (FakeFeed *)feed;
	GPtrArray *copy = g_ptr_array_new_with_free_func((GDestroyNotify)json_object_unref);
	guint i;
	(void)account_id; (void)from; (void)to; (void)currency;
	(void)error;
	for (i = 0; i < self->items->len; i++)
		g_ptr_array_add(copy, json_object_ref(g_ptr_array_index(self->items, i)));
	return copy;
}
static void
fake_feed_fetch_async(VentureBankFeed *feed, const gchar *account_id, GDateTime *from,
	GDateTime *to, const gchar *currency, GCancellable *cancellable,
	GAsyncReadyCallback callback, gpointer user_data)
{
	g_autoptr(GTask) task = g_task_new(feed, cancellable, callback, user_data);
	g_autoptr(GError) error = NULL;
	GPtrArray *items = fake_feed_fetch(feed, account_id, from, to, currency, &error);
	if (items == NULL)
		g_task_return_error(task, g_steal_pointer(&error));
	else
		g_task_return_pointer(task, items, (GDestroyNotify)g_ptr_array_unref);
}

static void fake_feed_iface(VentureBankFeedInterface *iface)
{
	iface->get_name = fake_feed_name;
	iface->fetch = fake_feed_fetch;
	iface->fetch_async = fake_feed_fetch_async;
}
static void fake_feed_finalize(GObject *object)
{
	FakeFeed *self = (FakeFeed *)object;
	g_clear_pointer(&self->items, g_ptr_array_unref);
	g_free(self->name);
	G_OBJECT_CLASS(fake_feed_parent_class)->finalize(object);
}
static void fake_feed_class_init(FakeFeedClass *klass) { G_OBJECT_CLASS(klass)->finalize = fake_feed_finalize; }
static void fake_feed_init(FakeFeed *self)
{
	self->items = g_ptr_array_new_with_free_func((GDestroyNotify)json_object_unref);
}

typedef struct { GObject parent; guint calls; gchar *url; gchar *authorization; gchar *body; } FakeTransport;
typedef struct { GObjectClass parent; } FakeTransportClass;
GType fake_transport_get_type(void);
static void fake_transport_iface(VentureBankFeedTransportInterface *iface);
G_DEFINE_TYPE_WITH_CODE(FakeTransport, fake_transport, G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(VENTURE_TYPE_BANK_FEED_TRANSPORT, fake_transport_iface))
static gchar *
fake_transport_get(VentureBankFeedTransport *transport, const gchar *url,
	const gchar *authorization, GError **error)
{
	FakeTransport *self = (FakeTransport *)transport;
	(void)error;
	self->calls++;
	g_free(self->url);
	g_free(self->authorization);
	self->url = g_strdup(url);
	self->authorization = g_strdup(authorization);
	return g_strdup(self->body ? self->body : "[]");
}
static void fake_transport_iface(VentureBankFeedTransportInterface *iface) { iface->get = fake_transport_get; }
static void fake_transport_finalize(GObject *object)
{
	FakeTransport *self = (FakeTransport *)object;
	g_free(self->url);
	g_free(self->authorization);
	g_free(self->body);
	G_OBJECT_CLASS(fake_transport_parent_class)->finalize(object);
}
static void fake_transport_class_init(FakeTransportClass *klass) { G_OBJECT_CLASS(klass)->finalize = fake_transport_finalize; }
static void fake_transport_init(FakeTransport *self) { (void)self; }

static JsonObject *
txn(const gchar *id, const gchar *date, const gchar *amount, const gchar *description)
{
	JsonObject *object = json_object_new();
	json_object_set_string_member(object, "id", id);
	json_object_set_string_member(object, "date", date);
	json_object_set_string_member(object, "amount", amount);
	json_object_set_string_member(object, "description", description);
	return object;
}

static void
save(Fixture *f, VentureEntity *record)
{
	g_autoptr(GError) error = NULL;
	gboolean saved = venture_database_save(f->db, record, NULL, &error);
	g_assert_no_error(error);
	g_assert_true(saved);
}

static void
setup(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GPtrArray) accounts = NULL;
	g_autoptr(VentureBankAccount) bank = NULL;
	(void)data;
	f->config = venture_config_new();
	g_object_set(f->config, "bankfeed-enabled", TRUE, NULL);
	if (setup_file_database)
	{
		g_autofree gchar *uri = NULL;
		f->file_dir = g_dir_make_tmp("venture-bankfeed-file-XXXXXX", &error);
		g_assert_no_error(error);
		uri = g_strdup_printf("sqlite://%s/bank.db", f->file_dir);
		f->db = venture_database_new(uri, &error);
		g_object_set(f->config, "server-read-workers", (gint64)2, NULL);
	}
	else
		f->db = venture_test_accounting_database(&error);
	g_assert_no_error(error);
	g_assert_true(venture_test_database_make_ready(f->db, &error));
	g_assert_no_error(error);
	f->context = venture_context_new(f->config, f->db);
	f->org = venture_context_get_default_organization_id(f->context);
	query = venture_query_new(VENTURE_TYPE_ACCOUNT);
	venture_query_set_organization(query, f->org);
	g_assert_true(venture_query_add_filter_string(query, "code", VENTURE_FILTER_OP_EQ, "1000", &error));
	accounts = venture_database_find(f->db, query, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(accounts->len, ==, 1);
	bank = venture_bank_account_new();
	g_object_set(bank, "name", "Checking", "account-id",
		venture_entity_get_id(g_ptr_array_index(accounts, 0)), "currency", "USD",
		"date-column", "Date", "amount-column", "Amount", "description-column", "Memo",
		"reference-column", "Ref", "external-id-column", "ID", "date-format", "%Y-%m-%d",
		"sign-convention", "normal", NULL);
	venture_entity_set_organization_id(VENTURE_ENTITY(bank), f->org);
	save(f, VENTURE_ENTITY(bank));
	f->bank_id = venture_entity_get_id(VENTURE_ENTITY(bank));
}

static void
teardown(Fixture *f, gconstpointer data)
{
	(void)data;
	g_clear_object(&f->context);
	venture_test_accounting_database_cleanup(f->db);
	g_clear_object(&f->db);
	g_clear_object(&f->config);
	if (f->file_dir != NULL)
	{
		venture_test_remove_tree(f->file_dir);
		g_clear_pointer(&f->file_dir, g_free);
	}
}

static void
setup_file(Fixture *f, gconstpointer data)
{
	setup_file_database = TRUE;
	setup(f, data);
	setup_file_database = FALSE;
}

static guint
count_txns(Fixture *f)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_BANK_TRANSACTION);
	g_autoptr(GPtrArray) rows = NULL;
	venture_query_set_organization(query, f->org);
	rows = venture_database_find(f->db, query, &error);
	g_assert_no_error(error);
	return rows->len;
}

static void
test_records(void)
{
	g_assert_cmpuint(venture_entity_registry_lookup(venture_entity_registry_get_default(),
		"bank_connection"), !=, G_TYPE_INVALID);
}

static void
test_missing_key(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureDatabase) db = NULL;
	g_autoptr(VentureBankFeedService) service = NULL;

	db = venture_database_new("sqlite://:memory:", &error);
	g_assert_no_error(error);
	service = venture_bankfeed_service_new(db, 1, NULL, &error);
	g_assert_nonnull(service);
	g_assert_no_error(error);
	g_assert_nonnull(venture_bank_feed_registry_lookup(venture_bankfeed_service_get_registry(service), "teller"));
}

static void
test_start_without_key(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	(void)data;
	g_assert_true(venture_context_start_bankfeed(f->context, &error));
	g_assert_no_error(error);
	g_assert_nonnull(venture_context_get_bankfeed_service(f->context));
}

static VentureBankConnection *
link_account(Fixture *f, const gchar *provider, const gchar *provider_account)
{
	g_autoptr(VentureBankConnection) connection = venture_bank_connection_new();
	g_object_set(connection, "name", "Teller checking", "provider", provider,
		"provider-account-id", provider_account, "bank-account-id", f->bank_id, NULL);
	venture_entity_set_organization_id(VENTURE_ENTITY(connection), f->org);
	save(f, VENTURE_ENTITY(connection));
	return g_steal_pointer(&connection);
}

static void
configure_teller(Fixture *f, VentureBankFeedService *service, VentureBankConnection *connection)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) key = g_bytes_new_static("01234567890123456789012345678901", 32);
	g_autoptr(JsonObject) values = json_object_new();
	g_autoptr(VentureIntegrationConnection) binding = NULL;
	g_assert_true(venture_integration_service_set_key(venture_integration_service_get(f->db), key, &error));
	json_object_set_string_member(values, "access_token", "test-token");
	json_object_set_string_member(values, "environment", "sandbox");
	binding = venture_bankfeed_service_configure(service, venture_entity_get_id(VENTURE_ENTITY(connection)), values, 0, 0, NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(binding);
}

static void
test_fake_feed_idempotent_sync(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureBankFeedService) service = NULL;
	g_autoptr(VentureBankConnection) connection = NULL;
	g_autoptr(GDateTime) from = g_date_time_new_from_iso8601("2026-01-01T00:00:00Z", NULL);
	g_autoptr(GDateTime) to = g_date_time_new_from_iso8601("2026-01-31T00:00:00Z", NULL);
	FakeFeed *feed;
	gint imported;
	(void)data;
	service = venture_bankfeed_service_new(f->db, f->org, NULL, &error);
	g_assert_no_error(error);
	feed = g_object_new(fake_feed_get_type(), NULL);
	g_ptr_array_add(feed->items, txn("txn_1", "2026-01-10", "-10.00", "Fee"));
	g_ptr_array_add(feed->items, txn("txn_2", "2026-01-11", "25.00", "Deposit"));
	venture_bank_feed_registry_add(venture_bankfeed_service_get_registry(service), VENTURE_BANK_FEED(feed));
	connection = link_account(f, "fake", "acc_1");
	imported = venture_bankfeed_service_sync(service, venture_entity_get_id(VENTURE_ENTITY(connection)),
		from, to, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpint(imported, ==, 2);
	g_assert_cmpuint(count_txns(f), ==, 2);
	imported = venture_bankfeed_service_sync(service, venture_entity_get_id(VENTURE_ENTITY(connection)),
		from, to, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpint(imported, ==, 0);
	g_assert_cmpuint(count_txns(f), ==, 2);
}

static void
test_failure_rolls_back(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureBankFeedService) service = NULL;
	g_autoptr(VentureBankConnection) connection = NULL;
	g_autoptr(GDateTime) from = g_date_time_new_from_iso8601("2026-01-01T00:00:00Z", NULL);
	g_autoptr(GDateTime) to = g_date_time_new_from_iso8601("2026-01-31T00:00:00Z", NULL);
	FakeFeed *feed;
	gint imported;
	(void)data;
	service = venture_bankfeed_service_new(f->db, f->org, NULL, &error);
	g_assert_no_error(error);
	feed = g_object_new(fake_feed_get_type(), NULL);
	g_ptr_array_add(feed->items, txn("txn_1", "2026-01-10", "-10.00", "Fee"));
	g_ptr_array_add(feed->items, txn("txn_bad", "not-a-date", "-1.00", "Bad"));
	venture_bank_feed_registry_add(venture_bankfeed_service_get_registry(service), VENTURE_BANK_FEED(feed));
	connection = link_account(f, "fake", "acc_1");
	imported = venture_bankfeed_service_sync(service, venture_entity_get_id(VENTURE_ENTITY(connection)),
		from, to, NULL, &error);
	g_assert_cmpint(imported, <, 0);
	g_assert_nonnull(error);
	g_assert_cmpuint(count_txns(f), ==, 0);
}

static void
test_teller_uses_transport(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureBankFeedService) service = NULL;
	g_autoptr(VentureBankConnection) connection = NULL;
	g_autoptr(GDateTime) from = g_date_time_new_from_iso8601("2026-01-01T00:00:00Z", NULL);
	g_autoptr(GDateTime) to = g_date_time_new_from_iso8601("2026-01-31T00:00:00Z", NULL);
	FakeTransport *transport;
	gint imported;
	(void)data;
	transport = g_object_new(fake_transport_get_type(), NULL);
	transport->body = g_strdup("[{\"id\":\"txn_t1\",\"date\":\"2026-01-12\",\"amount\":\"-4.00\",\"description\":\"Card\"}]");
	service = venture_bankfeed_service_new(f->db, f->org, VENTURE_BANK_FEED_TRANSPORT(transport), &error);
	g_assert_no_error(error);
	connection = link_account(f, "teller", "acc_teller");
	configure_teller(f, service, connection);
	imported = venture_bankfeed_service_sync(service, venture_entity_get_id(VENTURE_ENTITY(connection)),
		from, to, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpint(imported, ==, 1);
	g_assert_cmpuint(transport->calls, ==, 1);
	g_assert_nonnull(strstr(transport->url, "api.teller.io"));
	g_assert_nonnull(strstr(transport->url, "acc_teller"));
	/* Teller ignores unknown from/to filters; its actual names bound the import. */
	g_assert_nonnull(strstr(transport->url, "start_date="));
	g_assert_nonnull(strstr(transport->url, "end_date="));
	g_assert_nonnull(transport->authorization);
	g_assert_cmpuint(count_txns(f), ==, 1);
	imported = venture_bankfeed_service_sync(service, venture_entity_get_id(VENTURE_ENTITY(connection)),
		from, to, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpint(imported, ==, 0);
	g_assert_cmpuint(count_txns(f), ==, 1);
}

static void
test_scheduled_sync(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureBankFeedService) service = NULL;
	g_autoptr(VentureBankConnection) connection = NULL;
	FakeFeed *feed;
	gint imported;
	(void)data;
	service = venture_bankfeed_service_new(f->db, f->org, NULL, &error);
	g_assert_no_error(error);
	feed = g_object_new(fake_feed_get_type(), NULL);
	{
		g_autoptr(GDateTime) now = venture_time_now();
		g_autofree gchar *day = g_date_time_format(now, "%Y-%m-%d");
		g_ptr_array_add(feed->items, txn("txn_s", day, "1.00", "Sweep"));
	}
	venture_bank_feed_registry_add(venture_bankfeed_service_get_registry(service), VENTURE_BANK_FEED(feed));
	connection = link_account(f, "fake", "acc_s");
	(void)connection;
	imported = venture_bankfeed_service_sync_due(service, f->org, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpint(imported, ==, 1);
}

/* What a rule bound to bankfeed_synced was handed. */
typedef struct { guint calls; gchar *imported; gchar *status; } SyncedWitness;
static gboolean
synced_witness(VentureContext *context, const gchar *name, GVariant *params, GVariant **result,
	gpointer user_data, GError **error)
{
	SyncedWitness *witness = user_data;
	(void)context; (void)name; (void)error;
	witness->calls++;
	g_free(witness->imported);
	g_free(witness->status);
	witness->imported = g_strdup(venture_automation_argument(params, 0));
	witness->status = g_strdup(venture_automation_argument(params, 1));
	if (result) *result = venture_automation_result_new(1, NULL, NULL);
	return TRUE;
}

/*
 * venture->bankfeed_sync answers {'queued'} at once now (ticket #98), so
 * what it once answered must reach a rule another way: the bankfeed_synced
 * event, raised when the import ends, carrying the count. Breaks if the
 * event is not registered, not raised, or raised without the count.
 */
static void
test_scheduled_sync_event(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureBankFeedService) service = NULL;
	g_autoptr(VentureBankConnection) connection = NULL;
	g_autoptr(VentureAutomation) automation = NULL;
	g_autoptr(GVariant) answer = NULL;
	g_autofree gchar *dir = g_dir_make_tmp("venture-bankfeed-event-XXXXXX", NULL);
	g_autofree gchar *pods = g_build_filename(dir, "automations.pod", NULL);
	g_autofree gchar *org = g_strdup_printf("%" G_GINT64_FORMAT, f->org);
	const gchar *arguments[] = { org, NULL };
	SyncedWitness witness = { 0, NULL, NULL };
	FakeFeed *feed;
	gboolean queued = FALSE;
	gint64 deadline;
	(void)data;
	g_object_set(f->config, "state-dir", dir, "automation-enabled", TRUE, NULL);
	service = venture_bankfeed_service_new(f->db, f->org, NULL, &error);
	g_assert_no_error(error);
	feed = g_object_new(fake_feed_get_type(), NULL);
	{
		g_autoptr(GDateTime) now = venture_time_now();
		g_autofree gchar *day = g_date_time_format(now, "%Y-%m-%d");
		g_ptr_array_add(feed->items, txn("txn_e", day, "2.00", "Event"));
	}
	venture_bank_feed_registry_add(venture_bankfeed_service_get_registry(service), VENTURE_BANK_FEED(feed));
	venture_context_set_bankfeed_service(f->context, service);
	connection = link_account(f, "fake", "acc_e");
	g_assert_true(venture_automation_handler_registry_has_event(
		venture_context_get_automation_handlers(f->context), "bankfeed_synced"));
	g_assert_true(venture_automation_handler_registry_add(venture_context_get_automation_handlers(f->context),
		"seen", NULL, synced_witness, &witness, NULL, &error));
	g_assert_no_error(error);
	g_assert_true(g_file_set_contents(pods,
		"pod bank = venture->new();\n"
		"bank->bankfeed_synced => venture->seen(\"{event->imported}\", \"{event->status}\");\n", -1, &error));
	g_assert_no_error(error);
	automation = venture_automation_new(f->context, &error);
	g_assert_no_error(error);
	venture_context_set_automation(f->context, automation);
	g_assert_true(venture_automation_start(automation, &error));
	g_assert_no_error(error);

	g_assert_true(venture_automation_invoke(automation, "bankfeed_sync", arguments, &answer, &error));
	g_assert_no_error(error);
	g_assert_true(g_variant_lookup(answer, "queued", "b", &queued));
	g_assert_true(queued);
	deadline = g_get_monotonic_time() + 10 * G_TIME_SPAN_SECOND;
	while (witness.calls == 0 && g_get_monotonic_time() < deadline)
		g_main_context_iteration(NULL, TRUE);
	g_assert_cmpuint(witness.calls, ==, 1);
	g_assert_cmpstr(witness.imported, ==, "1");
	g_assert_cmpstr(witness.status, ==, "ok");

	venture_automation_stop(automation);
	venture_context_set_automation(f->context, NULL);
	g_free(witness.imported);
	g_free(witness.status);
	venture_test_remove_tree(dir);
}

typedef struct { GObject parent; guint delay_ms; gboolean cancelled; } SlowTransport;
typedef struct { GObjectClass parent; } SlowTransportClass;
GType slow_transport_get_type(void);
static void slow_transport_iface(VentureBankFeedTransportInterface *iface);
G_DEFINE_TYPE_WITH_CODE(SlowTransport, slow_transport, G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(VENTURE_TYPE_BANK_FEED_TRANSPORT, slow_transport_iface))
static gchar *
slow_transport_get(VentureBankFeedTransport *transport, const gchar *url,
	const gchar *authorization, GError **error)
{
	(void)transport; (void)url; (void)authorization; (void)error;
	g_usleep(800 * 1000);
	return g_strdup("[]");
}
typedef struct { GTask *task; } SlowIdle;
static gboolean
slow_fire(gpointer data)
{
	SlowIdle *idle = data;
	if (!g_task_return_error_if_cancelled(idle->task))
		g_task_return_pointer(idle->task, g_strdup("[]"), g_free);
	g_object_unref(idle->task);
	g_free(idle);
	return G_SOURCE_REMOVE;
}
static void
slow_transport_get_async(VentureBankFeedTransport *transport, const gchar *url,
	const gchar *authorization, GCancellable *cancellable,
	GAsyncReadyCallback callback, gpointer user_data)
{
	GTask *task;
	SlowIdle *idle;
	(void)url; (void)authorization;
	task = g_task_new(transport, cancellable, callback, user_data);
	idle = g_new0(SlowIdle, 1);
	idle->task = g_object_ref(task);
	g_timeout_add(((SlowTransport *)transport)->delay_ms, slow_fire, idle);
	g_object_unref(task);
}
static void
slow_transport_iface(VentureBankFeedTransportInterface *iface)
{
	iface->get = slow_transport_get;
	iface->get_async = slow_transport_get_async;
}
static void slow_transport_class_init(SlowTransportClass *klass) { (void)klass; }
static void slow_transport_init(SlowTransport *self) { self->delay_ms = 800; }

typedef struct { gboolean done; gint imported; GError *error; } SyncDone;
typedef struct { gboolean done; guint status; GError *error; gint64 elapsed; gint64 started; } HealthDone;

static void
sync_finished(GObject *source, GAsyncResult *result, gpointer data)
{
	SyncDone *done = data;
	done->imported = venture_bankfeed_service_sync_finish(VENTURE_BANKFEED_SERVICE(source), result, &done->error);
	done->done = TRUE;
}

static void
health_finished(GObject *source, GAsyncResult *result, gpointer data)
{
	HealthDone *done = data;
	g_autoptr(GBytes) bytes = soup_session_send_and_read_finish(SOUP_SESSION(source), result, &done->error);
	(void)bytes;
	done->elapsed = g_get_monotonic_time() - done->started;
	done->done = TRUE;
}

static void
test_async_health_stays_responsive(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureWebServer) server = NULL;
	g_autoptr(VentureBankFeedService) service = NULL;
	g_autoptr(VentureBankConnection) connection = NULL;
	g_autoptr(GDateTime) from = g_date_time_new_from_iso8601("2026-01-01T00:00:00Z", NULL);
	g_autoptr(GDateTime) to = g_date_time_new_from_iso8601("2026-01-31T00:00:00Z", NULL);
	g_autoptr(SoupSession) session = soup_session_new_with_options("timeout", 5, NULL);
	g_autoptr(SoupMessage) message = NULL;
	g_autoptr(GCancellable) cancel = g_cancellable_new();
	g_autofree gchar *dir = NULL;
	g_autofree gchar *url = NULL;
	SlowTransport *transport;
	SyncDone sync = { FALSE, -1, NULL };
	HealthDone health = { FALSE, 0, NULL, 0, 0 };
	gint64 started;
	guint16 port;
	(void)data;
	dir = g_dir_make_tmp("venture-bankfeed-XXXXXX", &error);
	g_assert_no_error(error);
	port = 0;
	g_object_set(f->config, "state-dir", dir, "server-bind-address", "127.0.0.1",
		"server-port", (gint64)port, "security-require-auth", FALSE, NULL);
	server = venture_web_server_new(f->context, &error);
	g_assert_true(venture_web_server_start(server, &error));
	port = venture_web_server_get_port(server);
	transport = g_object_new(slow_transport_get_type(), NULL);
	service = venture_bankfeed_service_new(f->db, f->org, VENTURE_BANK_FEED_TRANSPORT(transport), &error);
	g_assert_no_error(error);
	connection = link_account(f, "teller", "acc_slow");
	configure_teller(f, service, connection);
	started = g_get_monotonic_time();
	health.started = started;
	venture_bankfeed_service_sync_async(service, venture_entity_get_id(VENTURE_ENTITY(connection)),
		from, to, NULL, cancel, sync_finished, &sync);
	url = g_strdup_printf("%s/api/v1/health", venture_web_server_get_base_url(server));
	message = soup_message_new("GET", url);
	soup_session_send_and_read_async(session, message, G_PRIORITY_DEFAULT, NULL, health_finished, &health);
	while (!health.done || !sync.done)
		g_main_context_iteration(NULL, TRUE);
	g_assert_true(health.done);
	g_assert_no_error(health.error);
	g_assert_cmpuint(soup_message_get_status(message), ==, 200);
	g_assert_cmpint(health.elapsed, <, 400 * 1000);
	g_assert_true(sync.done);
	g_assert_no_error(sync.error);
	g_clear_error(&sync.error);
	g_clear_error(&health.error);
	venture_test_remove_tree(dir);
}

static void
test_async_cancel(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureBankFeedService) service = NULL;
	g_autoptr(VentureBankConnection) connection = NULL;
	g_autoptr(GDateTime) from = g_date_time_new_from_iso8601("2026-01-01T00:00:00Z", NULL);
	g_autoptr(GDateTime) to = g_date_time_new_from_iso8601("2026-01-31T00:00:00Z", NULL);
	g_autoptr(GCancellable) cancel = g_cancellable_new();
	SlowTransport *transport;
	SyncDone sync = { FALSE, -1, NULL };
	(void)data;
	transport = g_object_new(slow_transport_get_type(), NULL);
	transport->delay_ms = 1200;
	service = venture_bankfeed_service_new(f->db, f->org, VENTURE_BANK_FEED_TRANSPORT(transport), &error);
	g_assert_no_error(error);
	connection = link_account(f, "teller", "acc_cancel");
	configure_teller(f, service, connection);
	venture_bankfeed_service_sync_async(service, venture_entity_get_id(VENTURE_ENTITY(connection)),
		from, to, NULL, cancel, sync_finished, &sync);
	g_cancellable_cancel(cancel);
	while (!sync.done)
		g_main_context_iteration(NULL, TRUE);
	g_assert_cmpint(sync.imported, ==, -1);
	g_assert_error(sync.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	g_clear_error(&sync.error);
}

static void
test_actor_lifetime(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureBankFeedService) service = NULL;
	g_autoptr(VentureBankConnection) connection = NULL;
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_AUDIT_ENTRY);
	g_autoptr(GPtrArray) rows = NULL;
	g_autofree gchar *prompt = g_strdup("owned-prompt");
	g_autoptr(GObject) transport = g_object_new(slow_transport_get_type(), NULL);
	SyncDone sync = { FALSE, -1, NULL };
	VentureActor actor;
	gboolean found = FALSE;
	guint i;
	(void)data;
	service = venture_bankfeed_service_new(f->db, f->org, VENTURE_BANK_FEED_TRANSPORT(transport), &error);
	connection = link_account(f, "teller", "async-lifetime");
	configure_teller(f, service, connection);
	actor.kind = VENTURE_ACTOR_KIND_USER;
	actor.name = "lifetime";
	actor.prompt = prompt;
	actor.request_id = "lifetime-request";
	actor.approved_by = "lifetime-approver";
	venture_bankfeed_service_sync_async(service, venture_entity_get_id(VENTURE_ENTITY(connection)),
		NULL, NULL, &actor, NULL, sync_finished, &sync);
	memset(prompt, 'x', strlen(prompt));
	while (!sync.done)
		g_main_context_iteration(NULL, TRUE);
	g_assert_no_error(sync.error);
	venture_query_set_limit(query, 0);
	rows = venture_database_find(f->db, query, &error);
	g_assert_no_error(error);
	for (i = 0; i < rows->len; i++)
	{
		g_autofree gchar *stored = NULL;
		g_object_get(g_ptr_array_index(rows, i), "prompt", &stored, NULL);
		g_assert_cmpstr(stored, !=, prompt);
		if (g_strcmp0(stored, "owned-prompt") == 0)
			found = TRUE;
	}
	g_assert_true(found);
}

/* An old installation token must not authorize any organization's feed.
 * A configured account is selected anew on each run so rotation and
 * disconnect cannot leave a service holding stale credentials. */
static void
test_organization_credentials(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) key = g_bytes_new_static("01234567890123456789012345678901", 32);
	g_autoptr(VentureBankFeedService) service = NULL;
	g_autoptr(VentureBankConnection) connection = link_account(f, "teller", "acc_scoped");
	g_autoptr(VentureIntegrationConnection) binding = NULL, rotated = NULL;
	g_autoptr(JsonObject) values = json_object_new();
	FakeTransport *transport = g_object_new(fake_transport_get_type(), NULL);
	gint64 id = venture_entity_get_id(VENTURE_ENTITY(connection));
	g_assert_true(venture_integration_service_set_key(venture_integration_service_get(f->db), key, &error));
	service = venture_bankfeed_service_new(f->db, f->org, VENTURE_BANK_FEED_TRANSPORT(transport), &error);
	g_assert_cmpint(venture_bankfeed_service_sync(service, id, NULL, NULL, NULL, &error), ==, -1);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_NOT_CONFIGURED);
	g_assert_cmpuint(transport->calls, ==, 0);
	g_clear_error(&error);
	json_object_set_string_member(values, "access_token", "organization-token");
	json_object_set_string_member(values, "environment", "sandbox");
	binding = venture_bankfeed_service_configure(service, id, values, 0, 0, NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(binding);
	g_assert_cmpint(venture_bankfeed_service_sync(service, id, NULL, NULL, NULL, &error), ==, 0);
	g_assert_no_error(error);
	g_assert_cmpstr(transport->authorization, ==, "Basic b3JnYW5pemF0aW9uLXRva2VuOg==");
	json_object_set_string_member(values, "access_token", "rotated-token");
	rotated = venture_bankfeed_service_configure(service, id, values,
		venture_entity_get_id(VENTURE_ENTITY(binding)), venture_entity_get_version(VENTURE_ENTITY(binding)), NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(rotated);
	g_assert_cmpint(venture_bankfeed_service_sync(service, id, NULL, NULL, NULL, &error), ==, 0);
	g_assert_no_error(error);
	g_assert_cmpstr(transport->authorization, ==, "Basic cm90YXRlZC10b2tlbjo=");
	g_assert_true(venture_integration_service_disable(venture_integration_service_get(f->db), f->org,
		venture_entity_get_id(VENTURE_ENTITY(rotated)), venture_entity_get_version(VENTURE_ENTITY(rotated)), NULL, &error));
	g_assert_cmpint(venture_bankfeed_service_sync(service, id, NULL, NULL, NULL, &error), ==, -1);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_NOT_CONFIGURED);
	g_assert_cmpuint(transport->calls, ==, 2);
	g_object_unref(transport);
}

/* A historical connection may remain editable after its bank is deleted,
 * but syncing it must refuse before contacting the provider. */
static void test_deleted_bank(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureBankFeedService) service = NULL;
	g_autoptr(VentureBankConnection) connection = link_account(f, "teller", "acc_deleted");
	FakeTransport *transport = g_object_new(fake_transport_get_type(), NULL);
	(void)data;
	g_assert_no_error(error);
	service = venture_bankfeed_service_new(f->db, f->org, VENTURE_BANK_FEED_TRANSPORT(transport), &error);
	configure_teller(f, service, connection);
	/* Simulate a historical row: current removal guards refuse an active bank. */
	g_assert_true(venture_database_execute(f->db, "UPDATE bank_accounts SET deleted_at = '2026-01-01T00:00:00Z'", NULL, &error));
	g_assert_no_error(error);
	g_assert_cmpint(venture_bankfeed_service_sync(service, venture_entity_get_id(VENTURE_ENTITY(connection)), NULL, NULL, NULL, &error), ==, -1);
	g_assert_nonnull(error);
	g_assert_cmpuint(transport->calls, ==, 0);
	g_object_unref(transport);
}

/* Equal provider identities in independent businesses are independent rows,
 * and an existing row cannot be reassigned to rewrite its import history. */
static void test_account_isolation(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureBankConnection) a = link_account(f, "teller", "acc_collision"), b = NULL;
	g_autoptr(VentureBankConnection) forged = venture_bank_connection_new();
	g_autoptr(VentureOrganization) organization = venture_organization_new();
	g_autoptr(VentureBankAccount) bank = venture_bank_account_new();
	g_autoptr(VentureAccount) ledger = venture_account_new();
	g_autoptr(VentureBankFeedService) service = NULL;
	g_autoptr(VentureIntegrationConnection) binding = NULL;
	g_autoptr(GBytes) key = g_bytes_new_static("01234567890123456789012345678901", 32);
	g_autoptr(JsonObject) values = json_object_new();
	FakeTransport *transport = g_object_new(fake_transport_get_type(), NULL);
	gint64 first_org = f->org, first_bank = f->bank_id;
	gint64 a_id = venture_entity_get_id(VENTURE_ENTITY(a));
	g_object_set(organization, "name", "Independent feed owner", NULL);
	save(f, VENTURE_ENTITY(organization));
	f->org = venture_entity_get_id(VENTURE_ENTITY(organization));
	g_object_set(ledger, "organization-id", f->org, "code", "B-CASH", "name", "Independent cash",
		"kind", VENTURE_ACCOUNT_KIND_ASSET, "active", TRUE, NULL);
	save(f, VENTURE_ENTITY(ledger));
	g_object_set(bank, "organization-id", f->org, "name", "Independent checking", "currency", "USD",
		"account-id", venture_entity_get_id(VENTURE_ENTITY(ledger)), NULL);
	save(f, VENTURE_ENTITY(bank));
	f->bank_id = venture_entity_get_id(VENTURE_ENTITY(bank));
	b = link_account(f, "teller", "acc_collision");
	g_assert_cmpint(venture_entity_get_id(VENTURE_ENTITY(a)), !=, venture_entity_get_id(VENTURE_ENTITY(b)));
	g_object_set(forged, "organization-id", f->org, "name", "Forged", "provider", "teller",
		"provider-account-id", "acc_forged", "bank-account-id", first_bank, NULL);
	g_assert_false(venture_database_save(f->db, VENTURE_ENTITY(forged), NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
	g_clear_error(&error);
	service = venture_bankfeed_service_new(f->db, first_org, VENTURE_BANK_FEED_TRANSPORT(transport), &error);
	g_assert_true(venture_integration_service_set_key(venture_integration_service_get(f->db), key, &error));
	json_object_set_string_member(values, "environment", "sandbox");
	json_object_set_string_member(values, "access_token", "organization-A");
	binding = venture_bankfeed_service_configure(service, venture_entity_get_id(VENTURE_ENTITY(a)), values, 0, 0, NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(binding);
	g_clear_object(&binding);
	json_object_set_string_member(values, "access_token", "organization-B");
	binding = venture_bankfeed_service_configure(service, venture_entity_get_id(VENTURE_ENTITY(b)), values, 0, 0, NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(binding);
	g_assert_cmpint(venture_bankfeed_service_sync(service, venture_entity_get_id(VENTURE_ENTITY(a)), NULL, NULL, NULL, &error), ==, 0);
	g_assert_no_error(error);
	g_assert_cmpstr(transport->authorization, ==, "Basic b3JnYW5pemF0aW9uLUE6");
	g_assert_cmpint(venture_bankfeed_service_sync(service, venture_entity_get_id(VENTURE_ENTITY(b)), NULL, NULL, NULL, &error), ==, 0);
	g_assert_no_error(error);
	g_assert_cmpstr(transport->authorization, ==, "Basic b3JnYW5pemF0aW9uLUI6");
	g_clear_object(&a);
	a = VENTURE_BANK_CONNECTION(venture_database_get(f->db, VENTURE_TYPE_BANK_CONNECTION, a_id, &error));
	g_assert_no_error(error);
	g_object_set(a, "provider-account-id", "acc_reassigned", NULL);
	g_assert_false(venture_database_save(f->db, VENTURE_ENTITY(a), NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT);
	g_object_unref(transport);
	f->org = first_org;
	f->bank_id = first_bank;
}

/* Access revoked while HTTP is in flight cannot authorize a later import. */
static void test_inflight_revocation(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureBankFeedService) service = NULL;
	g_autoptr(VentureBankConnection) connection = link_account(f, "teller", "acc_revoked");
	g_autoptr(VentureIntegrationConnection) binding = NULL;
	g_autofree gchar *provider = g_strconcat("bankfeed-", venture_entity_get_uuid(VENTURE_ENTITY(connection)), NULL);
	SlowTransport *transport = g_object_new(slow_transport_get_type(), NULL);
	SyncDone done = { FALSE, -1, NULL };
	service = venture_bankfeed_service_new(f->db, f->org, VENTURE_BANK_FEED_TRANSPORT(transport), &error);
	configure_teller(f, service, connection);
	binding = venture_integration_service_find(venture_integration_service_get(f->db), f->org, provider, &error);
	g_assert_no_error(error);
	venture_bankfeed_service_sync_async(service, venture_entity_get_id(VENTURE_ENTITY(connection)), NULL, NULL, NULL, NULL, sync_finished, &done);
	g_assert_true(venture_integration_service_disable(venture_integration_service_get(f->db), f->org,
		venture_entity_get_id(VENTURE_ENTITY(binding)), venture_entity_get_version(VENTURE_ENTITY(binding)), NULL, &error));
	g_assert_no_error(error);
	while (!done.done) g_main_context_iteration(NULL, TRUE);
	g_assert_cmpint(done.imported, ==, -1);
	g_assert_nonnull(done.error);
	g_clear_error(&done.error);
	g_assert_cmpuint(count_txns(f), ==, 0);
	g_object_unref(transport);
}

/* Upgrades preserve IDs and scope legacy keys without activating an optional
 * module whose table was absent in a deliberately minimal installation. */
static void test_identity_upgrade(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureBankConnection) connection = link_account(f, "teller", "acc_upgrade");
	g_autoptr(VentureEntity) restored = NULL;
	g_autofree gchar *key = NULL, *expected = g_strdup_printf("%" G_GINT64_FORMAT ":teller:acc_upgrade", f->org);
	gint64 id = venture_entity_get_id(VENTURE_ENTITY(connection));
	g_assert_true(venture_database_execute(f->db, "UPDATE bank_connections SET connection_key = 'teller:acc_upgrade'", NULL, &error));
	g_assert_true(venture_database_execute(f->db, "DELETE FROM schema_migrations WHERE version >= 550", NULL, &error));
	g_assert_true(venture_database_migrate(f->db, venture_entity_registry_get_default(), &error));
	g_assert_no_error(error);
	restored = venture_database_get(f->db, VENTURE_TYPE_BANK_CONNECTION, id, &error);
	g_assert_no_error(error);
	g_object_get(restored, "connection-key", &key, NULL);
	g_assert_cmpstr(key, ==, expected);
	g_assert_cmpstr(venture_entity_get_uuid(restored), ==, venture_entity_get_uuid(VENTURE_ENTITY(connection)));
	g_object_set(f->config, "bankfeed-enabled", FALSE, NULL);
	g_assert_true(venture_database_execute(f->db, "DROP TABLE bank_connections", NULL, &error));
	g_assert_true(venture_database_execute(f->db, "DELETE FROM schema_migrations WHERE version >= 550", NULL, &error));
	g_assert_true(venture_database_migrate(f->db, venture_entity_registry_get_default(), &error));
	g_assert_no_error(error);
	{
		g_autoptr(OrmResult) result = venture_database_query_raw(f->db, "SELECT COUNT(*) FROM bank_connections", NULL, &error);
		g_assert_null(result);
		g_assert_nonnull(error);
	}
	g_object_set(f->config, "bankfeed-enabled", TRUE, NULL);
}

/* Credential parsing refuses ambient file capabilities and never sends a
 * production token without a client certificate. Errors contain no secrets. */
static void test_provider_settings_validation(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureBankFeedService) service = venture_bankfeed_service_new(f->db, f->org, NULL, &error);
	g_autoptr(VentureBankConnection) connection = link_account(f, "teller", "acc_validation");
	g_autoptr(JsonObject) values = json_object_new();
	gint64 id = venture_entity_get_id(VENTURE_ENTITY(connection));
	json_object_set_string_member(values, "access_token", "never-echo-this-secret");
	g_assert_null(venture_bankfeed_service_configure(service, id, values, 0, 0, NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG);
	g_assert_null(strstr(error->message, "never-echo-this-secret"));
	g_clear_error(&error);
	json_object_set_string_member(values, "environment", "sandbox");
	json_object_set_string_member(values, "certificate_file", "/etc/never-read-this-file");
	g_assert_null(venture_bankfeed_service_configure(service, id, values, 0, 0, NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG);
	g_assert_null(strstr(error->message, "never-read-this-file"));
	g_clear_error(&error);
	json_object_remove_member(values, "certificate_file");
	json_object_set_int_member(values, "access_token", 42);
	g_assert_null(venture_bankfeed_service_configure(service, id, values, 0, 0, NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG);
	g_clear_error(&error);
	json_object_set_string_member(values, "access_token", "never-echo-this-secret");
	json_object_set_string_member(values, "certificate", "not-a-certificate");
	json_object_set_string_member(values, "private_key", "not-a-private-key");
	g_assert_null(venture_bankfeed_service_configure(service, id, values, 0, 0, NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG);
	g_assert_null(strstr(error->message, "not-a-private-key"));
}

typedef struct { gchar *redirect; guint leaked; } RedirectFixture;

static void
redirect_handler(SoupServer *server, SoupServerMessage *message, const gchar *path,
	GHashTable *query, gpointer data)
{
	RedirectFixture *fixture = data;
	(void)server;
	(void)query;
	if (g_str_equal(path, "/redirect"))
		soup_server_message_set_redirect(message, 302, fixture->redirect);
	else
	{
		fixture->leaked++;
		soup_server_message_set_status(message, 200, NULL);
	}
}

typedef struct
{
	VentureBankFeedTransport	*transport;
	const gchar			*url;
	gchar				*body;
	GError				*error;
} RedirectGet;

static void
redirect_get(gpointer data)
{
	RedirectGet *get = data;

	get->body = venture_bank_feed_transport_get(get->transport, get->url,
		"X-Shopify-Access-Token: synthetic-test-token", &get->error);
}

/* Custom authorization headers must never reach a redirect-selected host.
 * The server is this process's own, on the default context, so the GET is
 * made on a fiber: a plain stack's wait would never serve it. */
static void
test_transport_redirect(void)
{
	g_autoptr(SoupServer) server = soup_server_new(NULL, NULL);
	g_autoptr(VentureBankFeedTransport) transport = venture_bank_feed_transport_new_http();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *url = NULL;
	g_autofree gchar *body = NULL;
	GSList *uris;
	RedirectFixture fixture;
	fixture.leaked = 0;
	g_assert_true(soup_server_listen_local(server, 0, SOUP_SERVER_LISTEN_IPV4_ONLY, &error));
	uris = soup_server_get_uris(server);
	url = g_strdup_printf("http://127.0.0.1:%d/redirect", g_uri_get_port(uris->data));
	fixture.redirect = g_strdup_printf("http://localhost:%d/leak", g_uri_get_port(uris->data));
	g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);
	soup_server_add_handler(server, NULL, redirect_handler, &fixture, NULL);
	{
		RedirectGet get = { transport, url, NULL, NULL };

		venture_test_on_fiber(redirect_get, &get);
		body = get.body;
		error = get.error;
	}
	g_assert_null(body);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_NETWORK);
	g_assert_cmpuint(fixture.leaked, ==, 0);
	g_free(fixture.redirect);
}

/* --- A sync waiting on the bank holds nobody else (ticket #98) ---------- */

/* A transport that answers only when the test lets it: the bank, held. */
typedef struct { GObject parent; GTask *task; VentureTestHeld *held; } HeldTransport;
typedef struct { GObjectClass parent; } HeldTransportClass;
GType held_transport_get_type(void);
static void held_transport_iface(VentureBankFeedTransportInterface *iface);
G_DEFINE_TYPE_WITH_CODE(HeldTransport, held_transport, G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(VENTURE_TYPE_BANK_FEED_TRANSPORT, held_transport_iface))
static void
held_transport_get_async(VentureBankFeedTransport *transport, const gchar *url,
	const gchar *authorization, GCancellable *cancellable,
	GAsyncReadyCallback callback, gpointer user_data)
{
	HeldTransport *self = (HeldTransport *)transport;
	(void)url; (void)authorization;
	g_assert_null(self->task);
	self->task = g_task_new(transport, cancellable, callback, user_data);
	if (self->held != NULL)
		venture_test_held_reached(self->held);
}
static void
held_transport_release(gpointer data)
{
	HeldTransport *self = data;
	GTask *task = g_steal_pointer(&self->task);
	g_autoptr(GDateTime) now = venture_time_now();
	g_autofree gchar *day = g_date_time_format(now, "%Y-%m-%d");
	if (task == NULL) return;
	/* Dated today: inside the default window (the last 30 days) both the
	 * route and the settings test sync. */
	g_task_return_pointer(task, g_strdup_printf("[{\"id\":\"txn_held\",\"date\":\"%s\",\"amount\":\"-4.00\",\"description\":\"Held\"}]", day), g_free);
	g_object_unref(task);
}
static void held_transport_iface(VentureBankFeedTransportInterface *iface) { iface->get_async = held_transport_get_async; }
static void held_transport_class_init(HeldTransportClass *klass) { (void)klass; }
static void held_transport_init(HeldTransport *self) { (void)self; }

typedef struct
{
	gchar *dir;
	VentureWebServer *server;
	HeldTransport *transport;
	VentureBankConnection *connection;
	gchar *read_path;
} HeldBank;

/* A server whose bank feed service reads Teller through a held transport. */
static void
held_bank_start(Fixture *f, HeldBank *bank, VentureTestHeld *held)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureBankFeedService) service = NULL;
	memset(bank, 0, sizeof *bank);
	bank->dir = g_dir_make_tmp("venture-bankfeed-held-XXXXXX", &error);
	g_assert_no_error(error);
	g_object_set(f->config, "state-dir", bank->dir, "server-bind-address", "127.0.0.1",
		"server-port", (gint64)0, "security-require-auth", FALSE, NULL);
	bank->transport = g_object_new(held_transport_get_type(), NULL);
	bank->transport->held = held;
	service = venture_bankfeed_service_new(f->db, f->org, VENTURE_BANK_FEED_TRANSPORT(bank->transport), &error);
	g_assert_no_error(error);
	venture_context_set_bankfeed_service(f->context, service);
	bank->connection = link_account(f, "teller", "acc_held");
	configure_teller(f, service, bank->connection);
	bank->server = venture_web_server_new(f->context, &error);
	g_assert_no_error(error);
	g_assert_true(venture_web_server_start(bank->server, &error));
	g_assert_no_error(error);
	bank->read_path = g_strdup_printf("/api/v1/bank_account/%" G_GINT64_FORMAT, f->bank_id);
	memset(held, 0, sizeof *held);
	held->base_url = venture_web_server_get_base_url(bank->server);
	held->read_path = bank->read_path;
	held->release = held_transport_release;
	held->release_data = bank->transport;
}

static void
held_bank_stop(HeldBank *bank)
{
	venture_web_server_stop(bank->server);
	g_clear_object(&bank->server);
	g_clear_object(&bank->connection);
	g_clear_object(&bank->transport);
	venture_test_remove_tree(bank->dir);
	g_free(bank->dir);
	g_free(bank->read_path);
}

/*
 * Breaks if POST /api/v1/bankfeed/:id/sync waits for the bank in place:
 * while the provider's answer is held, a record GET by another client must
 * be answered within a second, and the sync must still import what the
 * bank sends. It once waited in a nested run of the default main context.
 */
static void
test_sync_route_leaves_reads_free(Fixture *f, gconstpointer data)
{
	HeldBank bank;
	VentureTestHeld held;
	g_autofree gchar *path = NULL;
	g_autofree gchar *answer = NULL;
	SoupMessage *sync;
	(void)data;
	held_bank_start(f, &bank, &held);
	path = g_strdup_printf("/api/v1/bankfeed/%" G_GINT64_FORMAT "/sync",
		venture_entity_get_id(VENTURE_ENTITY(bank.connection)));
	sync = venture_test_held_run(&held, "POST", path, "application/json",
		"{}", "bank sync");
	answer = venture_test_held_text(&held);
	g_assert_cmpuint(soup_message_get_status(sync), ==, 200);
	g_assert_nonnull(strstr(answer, "\"imported\" : 1"));
	g_assert_cmpuint(count_txns(f), ==, 1);
	venture_test_held_clear(&held);
	held_bank_stop(&bank);
}

/*
 * Breaks if the settings page's "Sync and test" waits for the bank in
 * place: the same proof, through the page's form post.
 */
static void
test_settings_test_leaves_reads_free(Fixture *f, gconstpointer data)
{
	HeldBank bank;
	VentureTestHeld held;
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureIntegrationConnection) binding = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *form = NULL;
	g_autofree gchar *key = NULL;
	g_autofree gchar *answer = NULL;
	SoupMessage *test;
	(void)data;
	held_bank_start(f, &bank, &held);
	key = g_strconcat("bankfeed-", venture_entity_get_uuid(VENTURE_ENTITY(bank.connection)), NULL);
	binding = venture_integration_service_find(venture_integration_service_get(f->db), f->org, key, &error);
	g_assert_no_error(error);
	g_assert_nonnull(binding);
	path = g_strdup_printf("/bankfeed/%" G_GINT64_FORMAT "/settings",
		venture_entity_get_id(VENTURE_ENTITY(bank.connection)));
	form = g_strdup_printf("operation=test&binding_id=%" G_GINT64_FORMAT "&version=%" G_GINT64_FORMAT,
		venture_entity_get_id(VENTURE_ENTITY(binding)), venture_entity_get_version(VENTURE_ENTITY(binding)));
	test = venture_test_held_run(&held, "POST", path, "application/x-www-form-urlencoded", form,
		"bank settings test");
	answer = venture_test_held_text(&held);
	g_test_message("answer: %s", answer);
	g_assert_cmpuint(soup_message_get_status(test), ==, 200);
	g_assert_nonnull(strstr(answer, "Provider access verified. Imported 1 new statement rows"));
	venture_test_held_clear(&held);
	held_bank_stop(&bank);
}

/*
 * The scheduled import waits for nobody: started, it returns at once, and
 * its sync goes on asynchronously while the main loop runs.
 */
static void
test_scheduled_sync_async(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureBankFeedService) service = NULL;
	g_autoptr(VentureBankConnection) connection = NULL;
	g_autoptr(GAsyncResult) result = NULL;
	HeldTransport *transport;
	(void)data;
	transport = g_object_new(held_transport_get_type(), NULL);
	service = venture_bankfeed_service_new(f->db, f->org, VENTURE_BANK_FEED_TRANSPORT(transport), &error);
	g_assert_no_error(error);
	connection = link_account(f, "teller", "acc_due");
	configure_teller(f, service, connection);
	venture_bankfeed_service_sync_due_async(service, f->org, NULL, NULL, venture_test_held_store_result, &result);
	/* Returned with the bank's answer outstanding: nothing waited. */
	g_assert_nonnull(transport->task);
	g_assert_null(result);
	held_transport_release(transport);
	while (result == NULL)
		g_main_context_iteration(NULL, TRUE);
	g_assert_cmpint(venture_bankfeed_service_sync_due_finish(service, result, &error), ==, 1);
	g_assert_no_error(error);
	g_object_unref(transport);
}

/* A connection's status, read back. */
static gchar *
status_of(Fixture *f, VentureBankConnection *connection)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) stored = venture_database_get(f->db, VENTURE_TYPE_BANK_CONNECTION,
		venture_entity_get_id(VENTURE_ENTITY(connection)), &error);
	gchar *status = NULL;
	g_assert_no_error(error);
	g_object_get(stored, "status", &status, NULL);
	return status;
}

/*
 * The bank reports a transaction dated in a period already reconciled. That
 * line alone is held back, said so on the connection and in the log, and the
 * lines beside it are imported; reopening the period lets it in.
 */
static void
test_late_line(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureBankFeedService) service = NULL;
	g_autoptr(VentureBankConnection) connection = NULL;
	g_autoptr(GDateTime) from = g_date_time_new_from_iso8601("2026-01-01T00:00:00Z", NULL);
	g_autoptr(GDateTime) to = g_date_time_new_from_iso8601("2026-02-28T00:00:00Z", NULL);
	g_autoptr(JsonNode) args = NULL;
	g_autoptr(VentureEntity) statement = NULL, result = NULL;
	g_autofree gchar *late = NULL, *clean = NULL;
	VentureBankMatchService *banking = venture_database_get_bank_match_service(f->db);
	FakeFeed *feed;
	guint i;
	(void)data;
	args = venture_json_parse("{\"format\":\"ofx\",\"period_start\":\"2026-01-01\",\"period_end\":\"2026-01-31\","
		"\"opening_balance\":\"0 USD\",\"closing_balance\":\"0 USD\",\"reason\":\"bank error\",\"data\":\"<OFX>"
		"<STMTTRN><DTPOSTED>20260105<TRNAMT>-6<FITID>j1</STMTTRN>"
		"<STMTTRN><DTPOSTED>20260105<TRNAMT>6<FITID>j2</STMTTRN></OFX>\"}", &error);
	g_assert_no_error(error);
	statement = venture_bank_match_service_execute(banking, "import", f->bank_id, json_node_get_object(args), NULL, &error);
	g_assert_no_error(error);
	for (i = 1; i <= 2; i++)
	{
		g_autoptr(VentureEntity) excluded = venture_bank_match_service_execute(banking, "exclude", i,
			json_node_get_object(args), NULL, &error);
		g_assert_no_error(error);
	}
	result = venture_bank_match_service_execute(banking, "reconcile", venture_entity_get_id(statement), NULL, NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(result);
	g_clear_object(&result);

	service = venture_bankfeed_service_new(f->db, f->org, NULL, &error);
	g_assert_no_error(error);
	feed = g_object_new(fake_feed_get_type(), NULL);
	g_ptr_array_add(feed->items, txn("late", "2026-01-30", "-3.00", "Late"));
	g_ptr_array_add(feed->items, txn("on_time", "2026-02-03", "-4.00", "On time"));
	venture_bank_feed_registry_add(venture_bankfeed_service_get_registry(service), VENTURE_BANK_FEED(feed));
	connection = link_account(f, "fake", "acc_late");
	g_test_expect_message("Venture", G_LOG_LEVEL_WARNING, "*2026-01-30*reconciled period*not imported*");
	g_assert_cmpint(venture_bankfeed_service_sync(service, venture_entity_get_id(VENTURE_ENTITY(connection)),
		from, to, NULL, &error), ==, 1);
	g_test_assert_expected_messages();
	g_assert_no_error(error);
	g_assert_cmpuint(count_txns(f), ==, 3);
	late = status_of(f, connection);
	g_assert_true(g_str_has_prefix(late, "error: 1 transaction"));

	result = venture_bank_match_service_execute(banking, "reopen", venture_entity_get_id(statement),
		json_node_get_object(args), NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpint(venture_bankfeed_service_sync(service, venture_entity_get_id(VENTURE_ENTITY(connection)),
		from, to, NULL, &error), ==, 1);
	g_assert_no_error(error);
	g_assert_cmpuint(count_txns(f), ==, 4);
	clean = status_of(f, connection);
	g_assert_cmpstr(clean, ==, "linked");
}

/* The first bank is unreachable: the scheduled import still brings in the
 * second's rows, and says which one failed and why. */
static void
test_scheduled_sync_continues(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureBankFeedService) service = NULL;
	g_autoptr(VentureBankConnection) broken = NULL, working = NULL;
	g_autoptr(GDateTime) now = venture_time_now();
	g_autofree gchar *day = g_date_time_format(now, "%Y-%m-%d");
	g_autofree gchar *first = NULL, *second = NULL;
	FakeFeed *feed;
	gint imported;
	(void)data;
	service = venture_bankfeed_service_new(f->db, f->org, NULL, &error);
	g_assert_no_error(error);
	feed = g_object_new(fake_feed_get_type(), NULL);
	g_ptr_array_add(feed->items, txn("txn_c", day, "1.00", "Sweep"));
	venture_bank_feed_registry_add(venture_bankfeed_service_get_registry(service), VENTURE_BANK_FEED(feed));
	broken = link_account(f, "nowhere", "acc_1");
	working = link_account(f, "fake", "acc_2");
	g_test_expect_message("Venture", G_LOG_LEVEL_WARNING, "*did not sync*nowhere*");
	imported = venture_bankfeed_service_sync_due(service, f->org, NULL, &error);
	g_test_assert_expected_messages();
	g_assert_cmpint(imported, ==, -1);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND);
	g_assert_nonnull(strstr(error->message, "1 of 2"));
	g_assert_nonnull(strstr(error->message, "nowhere"));
	g_assert_cmpuint(count_txns(f), ==, 1);
	first = status_of(f, broken);
	second = status_of(f, working);
	g_assert_true(g_str_has_prefix(first, "error: "));
	g_assert_cmpstr(second, ==, "linked");
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/bankfeed/records", test_records);
	g_test_add_func("/bankfeed/missing-key", test_missing_key);
	g_test_add("/bankfeed/start-without-key", Fixture, NULL, setup, test_start_without_key, teardown);
	g_test_add("/bankfeed/fake-idempotent", Fixture, NULL, setup, test_fake_feed_idempotent_sync, teardown);
	g_test_add("/bankfeed/failure-rollback", Fixture, NULL, setup, test_failure_rolls_back, teardown);
	g_test_add("/bankfeed/teller-transport", Fixture, NULL, setup, test_teller_uses_transport, teardown);
	g_test_add("/bankfeed/scheduled-sync", Fixture, NULL, setup, test_scheduled_sync, teardown);
	g_test_add("/bankfeed/late-line", Fixture, NULL, setup, test_late_line, teardown);
	g_test_add("/bankfeed/scheduled-sync-continues", Fixture, NULL, setup, test_scheduled_sync_continues, teardown);
	g_test_add("/bankfeed/scheduled-sync-event", Fixture, NULL, setup, test_scheduled_sync_event, teardown);
	g_test_add("/bankfeed/async-health", Fixture, NULL, setup, test_async_health_stays_responsive, teardown);
	g_test_add("/bankfeed/held/sync-route", Fixture, NULL, setup_file, test_sync_route_leaves_reads_free, teardown);
	g_test_add("/bankfeed/held/settings-test", Fixture, NULL, setup_file, test_settings_test_leaves_reads_free, teardown);
	g_test_add("/bankfeed/held/scheduled-sync", Fixture, NULL, setup, test_scheduled_sync_async, teardown);
	g_test_add("/bankfeed/async-cancel", Fixture, NULL, setup, test_async_cancel, teardown);
	g_test_add("/bankfeed/actor-lifetime", Fixture, NULL, setup, test_actor_lifetime, teardown);
	g_test_add_func("/bankfeed/redirect", test_transport_redirect);
	g_test_add("/bankfeed/organization-credentials", Fixture, NULL, setup, test_organization_credentials, teardown);
	g_test_add("/bankfeed/account-isolation", Fixture, NULL, setup, test_account_isolation, teardown);
	g_test_add("/bankfeed/inflight-revocation", Fixture, NULL, setup, test_inflight_revocation, teardown);
	g_test_add("/bankfeed/identity-upgrade", Fixture, NULL, setup, test_identity_upgrade, teardown);
	g_test_add("/bankfeed/provider-settings-validation", Fixture, NULL, setup, test_provider_settings_validation, teardown);
	g_test_add("/bankfeed/deleted-bank", Fixture, NULL, setup, test_deleted_bank, teardown);
	return g_test_run();
}
