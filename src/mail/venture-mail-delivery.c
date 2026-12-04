/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Outbox delivery that does not need the automation engine. A hosted
 * workspace refuses the engine (it is platform machinery), so the
 * mail_deliver rule never runs there. This timer runs due sequence steps
 * first, which queues the mail, then delivers the outbox. */
#include <venture.h>
#include "core/venture-fiber-private.h"

#define MAIL_DELIVERY_SECONDS (5)
#define MAIL_DELIVERY_BATCH (100)
#define BOOKING_REPLY_SYNC_SECONDS (5)
#define BOOKING_REPLY_REFRESH_SECONDS (60)

/* Only the organization mailer can lack an account; it then refuses every
 * message permanently. Skipping keeps mail queued until sending is set up.
 * Any other transport was put there on purpose and is always ready. */
static gboolean
mail_delivery_can_send(VentureContext *context, gint64 organization)
{
	g_autoptr(VentureIntegrationConnection) connection = NULL;
	if (!VENTURE_IS_ORGANIZATION_MAILER(venture_context_get_mailer(context))) return TRUE;
	connection = venture_integration_service_find(venture_integration_service_get(
		venture_context_get_database(context)), organization, "smtp", NULL);
	return connection != NULL;
}

/* A missing sequences module is a skip. Any other failure is one business;
 * the rest of the sweep still runs. */
static void
mail_delivery_run_sequences(VentureContext *context, gint64 organization)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GDateTime) now = g_date_time_new_now_utc();
	gint ran;
	if (venture_entity_registry_lookup(venture_entity_registry_get_default(), "sequence") == G_TYPE_INVALID)
		return;
	if (!venture_context_module_enabled(context, "sequences")) return;
	ran = venture_sequence_service_run_due(venture_sequence_service_get(
		venture_context_get_database(context)), organization, now, NULL, &error);
	if (ran < 0)
		g_warning("Sequence sweep for organization %" G_GINT64_FORMAT ": %s",
			organization, error ? error->message : "failed");
}

/* One placeholder. PostgreSQL numbers them as $N; SQLite reads ?N the same way. */
static void
mail_delivery_bind(GString *sql, gboolean postgres, GList **params, OrmValue *value)
{
	*params = g_list_append(*params, value);
	g_string_append_printf(sql, "%c%u", postgres ? '$' : '?', g_list_length(*params));
}

/* A stored whole second is twenty characters and sorts after every fraction
 * of that second. venture_query_append_filter() pads a <= the same way, so
 * a step due at 12:00:00.5 is not missed because the row says 12:00:00Z. */
static void
mail_delivery_time_lte(GString *sql, gboolean postgres, GList **params, const gchar *column, GDateTime *when)
{
	g_autoptr(GDateTime) utc = g_date_time_to_utc(when);
	g_autofree gchar *bound = g_date_time_format(utc, "%Y-%m-%dT%H:%M:%S.%fZ");
	g_string_append_printf(sql,
		"(CASE WHEN LENGTH(%s) = 20 THEN REPLACE(%s, 'Z', '.000000Z') ELSE %s END) <= ",
		column, column, column);
	mail_delivery_bind(sql, postgres, params, orm_value_new_string(bound));
}

/* The sequence work venture_sequence_service_run_due() would find for one
 * business, for all businesses at once: an email step waiting for the
 * outbox (venture_sequence_mail_recover()), an enrollment whose next step
 * is due, and a feed trigger with an event of its kind past its position
 * (venture_sequence_service_run_triggers()). A quote is read once it is N
 * days old; at least one day is asked here, so a quote between one and N
 * days old lists its business early, and that sweep finds nothing. */
static void
mail_delivery_sequence_work(GString *sql, gboolean postgres, GList **params, GDateTime *now)
{
	g_autoptr(GDateTime) day_ago = g_date_time_add_days(now, -1);
	g_string_append(sql,
		" UNION SELECT \"organization_id\" FROM \"sequence_deliveries\" WHERE \"deleted_at\" IS NULL"
		" AND \"state\" = 'pending' AND \"channel\" = 'email'"
		" UNION SELECT \"organization_id\" FROM \"sequence_enrollments\" WHERE \"deleted_at\" IS NULL"
		" AND \"status\" = 'active' AND ");
	mail_delivery_time_lte(sql, postgres, params, "\"next_run_at\"", now);
	g_string_append(sql,
		" UNION SELECT t.\"organization_id\" FROM \"sequence_triggers\" t JOIN \"business_events\" e"
		" ON e.\"organization_id\" = t.\"organization_id\" AND e.\"id\" > t.\"feed_cursor\" AND e.\"deleted_at\" IS NULL"
		" WHERE t.\"deleted_at\" IS NULL AND t.\"active\" = ");
	mail_delivery_bind(sql, postgres, params, orm_value_new_boolean(TRUE));
	g_string_append(sql,
		" AND ((t.\"kind\" = 'invoice_paid' AND e.\"event\" = 'invoice.paid')"
		" OR (t.\"kind\" = 'booking_made' AND e.\"event\" = 'booking.created')"
		" OR (t.\"kind\" = 'quote_not_accepted' AND e.\"event\" = 'quote.sent' AND ");
	mail_delivery_time_lte(sql, postgres, params, "e.\"occurred_at\"", day_ago);
	g_string_append(sql, "))");
}

GArray *
venture_mail_delivery_due_organizations(VentureContext *context, GDateTime *now, GError **error)
{
	VentureDatabase *database;
	VentureEntityRegistry *registry = venture_entity_registry_get_default();
	g_autoptr(GString) sql = g_string_new(NULL);
	g_autoptr(OrmResult) result = NULL;
	GList *params = NULL;
	gboolean postgres;
	GArray *due;
	g_return_val_if_fail(VENTURE_IS_CONTEXT(context), NULL);
	g_return_val_if_fail(now != NULL, NULL);
	database = venture_context_get_database(context);
	postgres = venture_database_get_backend(database) == VENTURE_DATABASE_BACKEND_POSTGRES;
	/* The outbox's own due rule (due() and the expired-lease branch of
	 * deliver_selected()): queued or failed whose next attempt has arrived,
	 * and a sending row whose lease is missing or over. A later retry, and
	 * a send still inside its lease, are not work. */
	g_string_append(sql, "SELECT \"id\" FROM \"organizations\" WHERE \"deleted_at\" IS NULL AND \"active\" = ");
	mail_delivery_bind(sql, postgres, &params, orm_value_new_boolean(TRUE));
	g_string_append(sql, " AND \"id\" IN (SELECT \"organization_id\" FROM \"mail_messages\" WHERE \"deleted_at\" IS NULL"
		" AND ((\"state\" IN ('queued', 'failed') AND (\"next_attempt_at\" IS NULL OR ");
	mail_delivery_time_lte(sql, postgres, &params, "\"next_attempt_at\"", now);
	g_string_append(sql, ")) OR (\"state\" = 'sending' AND (\"lease_until\" IS NULL OR ");
	mail_delivery_time_lte(sql, postgres, &params, "\"lease_until\"", now);
	g_string_append(sql, ")))");
	/* Mail a business cannot send yet waits for its setup, not for us
	 * (mail_delivery_can_send()). */
	if (VENTURE_IS_ORGANIZATION_MAILER(venture_context_get_mailer(context))) {
		if (venture_entity_registry_lookup(registry, "integration_connection") == G_TYPE_INVALID)
			g_string_append(sql, " AND 0 = 1");
		else {
			g_string_append(sql, " AND \"organization_id\" IN (SELECT \"organization_id\" FROM \"integration_connections\""
				" WHERE \"deleted_at\" IS NULL AND \"provider\" = 'smtp' AND \"enabled\" = ");
			mail_delivery_bind(sql, postgres, &params, orm_value_new_boolean(TRUE));
			g_string_append_c(sql, ')');
		}
	}
	if (venture_entity_registry_lookup(registry, "sequence") != G_TYPE_INVALID &&
		venture_context_module_enabled(context, "sequences"))
		mail_delivery_sequence_work(sql, postgres, &params, now);
	g_string_append(sql, ") ORDER BY \"id\"");
	result = venture_database_query_raw(database, sql->str, params, error);
	g_list_free_full(params, (GDestroyNotify)orm_value_free);
	if (!result) return NULL;
	due = g_array_new(FALSE, FALSE, sizeof(gint64));
	while (orm_result_next(result)) {
		gint64 organization = orm_row_get_integer(orm_result_get_row(result), 0);
		g_array_append_val(due, organization);
	}
	return due;
}

gint
venture_mail_delivery_sweep(VentureContext *context, GError **error)
{
	VentureMailOutbox *outbox;
	g_autoptr(GArray) due = NULL;
	g_autoptr(GDateTime) now = NULL;
	gint total = 0;
	guint i;
	g_return_val_if_fail(VENTURE_IS_CONTEXT(context), -1);
	outbox = venture_context_get_mail_outbox(context);
	if (!outbox) return 0;
	/* The timer runs on the main loop. Visiting every active business on
	 * each tick held it for seconds with hundreds of them, so the sweep
	 * visits only the businesses with work, read in one statement. */
	now = g_date_time_new_now_utc();
	due = venture_mail_delivery_due_organizations(context, now, error);
	if (!due) return -1;
	for (i = 0; i < due->len; i++) {
		gint64 organization = g_array_index(due, gint64, i);
		g_autoptr(GError) failure = NULL;
		gint attempted;
		mail_delivery_run_sequences(context, organization);
		if (!mail_delivery_can_send(context, organization)) continue;
		attempted = venture_mail_outbox_deliver_due(outbox, organization, MAIL_DELIVERY_BATCH, NULL, NULL, &failure);
		/* One business's broken outbox must not hold up the others. */
		if (attempted < 0) {
			g_warning("Mail delivery for organization %" G_GINT64_FORMAT ": %s", organization, failure->message);
			continue;
		}
		total += attempted;
	}
	return total;
}

/* Like the other timers, it runs only outside an authenticated request or
 * transaction, so it never borrows a caller's authority. Where an engine is
 * attached, its rules own delivery and this stays out of the way. It runs
 * on a fiber of its own (VENTURE #98 step 4b): see mail_delivery_tick(). */
static void
mail_delivery_run(gpointer data)
{
	VentureContext *context = data;
	VentureDatabase *database = venture_context_get_database(context);
	VentureTenantService *tenant = venture_tenant_service_get(database);
	g_autoptr(GError) error = NULL;
	if (!venture_tenant_service_is_enabled(tenant) || venture_context_get_automation(context) ||
		venture_database_has_transaction(database) || venture_access_policy_get_actor(venture_database_get_access_policy(database)))
		return;
	if (!venture_tenant_service_check_operation(tenant, TRUE, &error))
		return;
	if (venture_mail_delivery_sweep(context, &error) < 0)
		g_warning("Mail delivery did not run: %s", error->message);
	return;
}

/* Hosted workspaces do not run automation rules. Visit one due Lightsite
 * mailbox on each short tick; its shared inbox can serve many businesses,
 * but the sync service admits only that business's delivery alias. */
static void
booking_reply_sync_run(gpointer data)
{
	VentureContext *context = data;
	VentureDatabase *database = venture_context_get_database(context);
	VentureTenantService *tenant = venture_tenant_service_get(database);
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GPtrArray) accounts = NULL;
	g_autoptr(GDateTime) now = NULL;
	g_autoptr(GError) error = NULL;
	guint i;
	if (!venture_tenant_service_is_enabled(tenant) || venture_context_get_automation(context) ||
		!venture_context_module_enabled(context, "mail_sync") || venture_database_has_transaction(database) ||
		venture_access_policy_get_actor(venture_database_get_access_policy(database))) return;
	if (!venture_tenant_service_check_operation(tenant, TRUE, &error)) return;
	query = venture_query_new(VENTURE_TYPE_MAIL_ACCOUNT);
	venture_query_add_filter_string(query, "active", VENTURE_FILTER_OP_EQ, "true", NULL);
	venture_query_add_filter_string(query, "reply-alias-prefix", VENTURE_FILTER_OP_NE, "", NULL);
	venture_query_add_order(query, "last-synced-at", VENTURE_SORT_ASCENDING, NULL);
	venture_query_add_order(query, "id", VENTURE_SORT_ASCENDING, NULL);
	venture_query_set_limit(query, 1000);
	accounts = venture_database_find(database, query, &error);
	if (!accounts) {
		g_warning("Booking reply mailbox sweep could not list accounts: %s", error ? error->message : "unknown error");
		return;
	}
	now = g_date_time_new_now_utc();
	for (i = 0; i < accounts->len; i++) {
		VentureEntity *account = g_ptr_array_index(accounts, i);
		g_autoptr(GDateTime) last = NULL, next = NULL;
		g_autoptr(VentureMailSyncService) service = NULL;
		g_object_get(account, "last-synced-at", &last, "next-attempt-at", &next, NULL);
		if ((next && g_date_time_compare(next, now) > 0) ||
			(last && g_date_time_difference(now, last) < BOOKING_REPLY_REFRESH_SECONDS * G_USEC_PER_SEC)) continue;
		service = venture_mail_sync_service_new_for_context(context);
		g_object_set(service, "message-budget", 25u, "time-budget", 5u, NULL);
		if (venture_mail_sync_service_sync(service, account, NULL, &error) < 0 &&
			!g_error_matches(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT))
			g_warning("Booking reply mailbox %" G_GINT64_FORMAT " did not sync: %s",
				venture_entity_get_id(account), error ? error->message : "unknown error");
		break;
	}
	return;
}

/* The timers: each hands its work to a fiber (VENTURE #98 step 4b) that
 * holds a reference to the context, and skips a tick while the last run of
 * the same timer is still alive. */
static gboolean
mail_delivery_tick(gpointer data)
{
	VentureContext *context = data;

	venture_fiber_tick_fire(g_object_get_data(G_OBJECT(context), "mail-delivery-tick"),
		venture_context_get_database(context), g_object_ref(context), g_object_unref);
	return G_SOURCE_CONTINUE;
}

static gboolean
booking_reply_sync_tick(gpointer data)
{
	VentureContext *context = data;

	venture_fiber_tick_fire(g_object_get_data(G_OBJECT(context), "mail-reply-sync-tick"),
		venture_context_get_database(context), g_object_ref(context), g_object_unref);
	return G_SOURCE_CONTINUE;
}

static void
mail_delivery_source_free(gpointer data)
{
	guint source = GPOINTER_TO_UINT(data);
	if (source) g_source_remove(source);
}

void
venture_mail_delivery_start(VentureContext *context)
{
	guint source;
	g_return_if_fail(VENTURE_IS_CONTEXT(context));
	if (g_object_get_data(G_OBJECT(context), "mail-delivery-source")) return;
	g_object_set_data_full(G_OBJECT(context), "mail-delivery-tick",
		venture_fiber_tick_new("mail delivery", mail_delivery_run),
		(GDestroyNotify)venture_fiber_tick_unref);
	g_object_set_data_full(G_OBJECT(context), "mail-reply-sync-tick",
		venture_fiber_tick_new("booking reply sync", booking_reply_sync_run),
		(GDestroyNotify)venture_fiber_tick_unref);
	source = g_timeout_add_seconds(MAIL_DELIVERY_SECONDS, mail_delivery_tick, context);
	g_source_set_name_by_id(source, "venture-mail-delivery");
	g_object_set_data_full(G_OBJECT(context), "mail-delivery-source", GUINT_TO_POINTER(source), mail_delivery_source_free);
	source = g_timeout_add_seconds(BOOKING_REPLY_SYNC_SECONDS, booking_reply_sync_tick, context);
	g_source_set_name_by_id(source, "venture-booking-reply-sync");
	g_object_set_data_full(G_OBJECT(context), "mail-reply-sync-source", GUINT_TO_POINTER(source), mail_delivery_source_free);
}

void
venture_mail_delivery_stop(VentureContext *context)
{
	g_return_if_fail(VENTURE_IS_CONTEXT(context));
	g_object_set_data(G_OBJECT(context), "mail-delivery-source", NULL);
	g_object_set_data(G_OBJECT(context), "mail-reply-sync-source", NULL);
}
