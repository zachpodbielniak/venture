/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * test-background-fibers.c - Timers and background completions run on
 * fibers (VENTURE #98, conversion step 4b/4c)
 *
 * Each case runs a real converted entry point with fibers set up and
 * strict mode on (venture_database_set_strict()): a statement sent from a
 * main-loop dispatch on a plain stack is then a g_critical(), which a test
 * treats as fatal. So a case that passes proves its work reached the
 * database from a fiber, and the tick and completion counts prove the
 * work ran at all.
 */
#include <venture.h>
#include <libsoup/soup.h>
#include <string.h>
#include "core/venture-fiber-private.h"
#include "db/venture-database-test-private.h"
#include "venture-test-util.h"

/* Short enough for several ticks in a test, long enough to be a timer. */
#define TEST_SYNC_MS (10u)

/* Spins the default context until @done says so or five seconds pass. */
static void
iterate_until(gboolean (*done)(gpointer), gpointer data)
{
	gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;

	while (!done(data) && g_get_monotonic_time() < deadline)
	{
		while (g_main_context_iteration(NULL, FALSE))
			;
		if (!done(data))
			g_usleep(1000);
	}
}

/* --- A timer: federation sync -------------------------------------------- */

static gboolean
ticks_started(gpointer data)
{
	VentureFiberTick *tick = g_object_get_data(G_OBJECT(data), "federation-sync-tick");

	return NULL != tick && venture_fiber_tick_get_started(tick) >= 3 &&
	       !venture_fiber_tick_is_running(tick);
}

/*
 * The federation sync timer's tick -- which reads the replicas, then syncs
 * one -- runs on a fiber: it starts several times, and strict mode, which
 * would report the read had it been sent from the timer's own dispatch,
 * reports nothing. Each run's statements are slowed (the statement delay),
 * so a timer that fired inside a run would start a second run beside it;
 * none does, because one run is alive at a time.
 */
static void
test_timer_tick_runs_on_a_fiber(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureConfig) config = venture_config_new();
	g_autoptr(VentureDatabase) database = venture_database_new("sqlite://:memory:", &error);
	g_autoptr(VentureContext) context = NULL;
	VentureFiberTick *tick;
	guint reports;

	g_assert_no_error(error);
	g_object_set(config, "federation-enabled", TRUE, "federation-sync-interval", (gint64)0, NULL);
	context = venture_context_new(config, database);
	g_assert_true(venture_database_migrate(database, venture_entity_registry_get_default(), &error));
	g_assert_no_error(error);
	g_assert_true(venture_context_module_enabled(context, "federation"));

	reports = venture_database_get_strict_reports();
	venture_database_set_strict(VENTURE_DATABASE_STRICT_CRITICAL);
	venture_database_set_statement_delay(database, 5);
	venture_federation_sync_start_every(context, TEST_SYNC_MS);
	iterate_until(ticks_started, context);
	venture_federation_sync_stop(context);
	venture_database_set_statement_delay(database, 0);
	venture_database_set_strict(VENTURE_DATABASE_STRICT_OFF);

	tick = g_object_get_data(G_OBJECT(context), "federation-sync-tick");
	g_assert_nonnull(tick);
	g_assert_cmpuint(venture_fiber_tick_get_started(tick), >=, 3);
	g_assert_cmpuint(venture_database_get_strict_reports(), ==, reports);
	/* Drain what the last tick left scheduled before the context goes. */
	while (g_main_context_iteration(NULL, FALSE))
		;
}

/* --- A completion: business-event delivery ------------------------------- */

typedef struct
{
	guint	 received;
} Receiver;

static void
receive_event(SoupServer *server, SoupServerMessage *message, const gchar *path,
	GHashTable *query, gpointer data)
{
	Receiver *receiver = data;

	(void)server; (void)path; (void)query;
	receiver->received++;
	soup_server_message_set_status(message, SOUP_STATUS_OK, NULL);
}

typedef struct
{
	VentureDatabase	*database;
	GType		 type;
	Receiver	*receiver;
} DeliveryWait;

static gboolean
delivery_recorded(gpointer data)
{
	DeliveryWait *wait = data;
	g_autoptr(VentureQuery) query = venture_query_new(wait->type);
	g_autoptr(VentureEntity) delivery = NULL;
	gboolean delivered = FALSE;

	if (0 == wait->receiver->received)
		return FALSE;
	delivery = venture_database_find_one(wait->database, query, NULL);
	if (NULL == delivery)
		return FALSE;
	g_object_get(delivery, "delivered", &delivered, NULL);
	return delivered;
}

/*
 * A business event's HTTP answer is written onto its delivery from a
 * fiber: the delivery ends delivered, and strict mode -- which reports a
 * write made by the HTTP callback's own dispatch -- reports nothing.
 */
static void
test_completion_writes_on_a_fiber(void)
{
	g_autofree gchar *directory = g_dir_make_tmp("venture-bg-fiber-XXXXXX", NULL);
	g_autofree gchar *uri = g_strdup_printf("sqlite://%s/events.db", directory);
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureConfig) config = venture_config_new();
	g_autoptr(VentureDatabase) database = venture_database_new(uri, &error);
	g_autoptr(VentureContext) context = NULL;
	g_autoptr(VentureWebhook) hook = NULL;
	g_autoptr(VentureLead) lead = NULL;
	g_autoptr(SoupServer) endpoint = soup_server_new(NULL, NULL);
	g_autoptr(GDateTime) now = venture_time_now();
	g_autoptr(GDateTime) clock = NULL;
	g_autofree gchar *url = NULL;
	Receiver receiver = { 0 };
	DeliveryWait wait;
	GSList *uris;
	gint64 organization;
	guint reports;

	g_assert_no_error(error);
	context = venture_context_new(config, database);
	g_assert_true(venture_database_migrate(database, venture_entity_registry_get_default(), &error));
	g_assert_no_error(error);
	organization = venture_context_get_default_organization_id(context);
	venture_config_set_module_enabled(config, "webhooks", TRUE);

	soup_server_add_handler(endpoint, "/", receive_event, &receiver, NULL);
	g_assert_true(soup_server_listen_local(endpoint, 0, 0, &error));
	g_assert_no_error(error);
	uris = soup_server_get_uris(endpoint);
	url = g_uri_to_string(uris->data);
	g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);

	hook = g_object_new(VENTURE_TYPE_WEBHOOK, "organization-id", organization,
		"name", "Receiver", "url", url, "active", TRUE,
		"business-events", TRUE, "events", "lead.created", NULL);
	g_assert_true(venture_database_save(database, VENTURE_ENTITY(hook), NULL, &error));
	g_assert_no_error(error);
	lead = g_object_new(VENTURE_TYPE_LEAD, "organization-id", organization, "name", "Background", NULL);
	g_assert_true(venture_database_save(database, VENTURE_ENTITY(lead), NULL, &error));
	g_assert_no_error(error);

	wait.database = database;
	wait.type = venture_entity_registry_lookup_any(venture_entity_registry_get_default(),
	                                               "business_event_delivery");
	wait.receiver = &receiver;
	g_assert_cmpuint(wait.type, !=, G_TYPE_INVALID);

	reports = venture_database_get_strict_reports();
	venture_database_set_strict(VENTURE_DATABASE_STRICT_CRITICAL);
	/* From this plain stack at depth 0, as a test body: not a dispatch.
	 * What it starts -- the POST and its answer -- is. */
	clock = g_date_time_add_hours(now, 1);
	g_assert_true(venture_business_events_dispatch(context, clock, &error));
	g_assert_no_error(error);
	iterate_until(delivery_recorded, &wait);
	venture_database_set_strict(VENTURE_DATABASE_STRICT_OFF);

	g_assert_cmpuint(receiver.received, ==, 1);
	g_assert_true(delivery_recorded(&wait));
	g_assert_cmpuint(venture_database_get_strict_reports(), ==, reports);

	soup_server_disconnect(endpoint);
	while (g_main_context_iteration(NULL, FALSE))
		;
	g_clear_object(&context);
	g_clear_object(&database);
	venture_test_remove_tree(directory);
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	/* As the server does when it starts: background work becomes fibers. */
	venture_fiber_init();
	g_test_add_func("/background-fibers/timer-tick-runs-on-a-fiber", test_timer_tick_runs_on_a_fiber);
	g_test_add_func("/background-fibers/completion-writes-on-a-fiber", test_completion_writes_on_a_fiber);
	return g_test_run();
}
