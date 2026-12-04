/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <venture.h>
#include "core/venture-fiber-private.h"

static gboolean
stripe_prepayment_tick(VentureContext *context, GDateTime *now)
{
	VentureDatabase *database = venture_context_get_database(context);
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_STRIPE_PREPAYMENT);
	g_autoptr(VentureEntity) group = NULL;
	g_autoptr(VentureStripeService) configured = NULL;
	g_autoptr(JsonNode) result = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *cutoff = venture_time_to_string(now), *path = NULL;
	VentureStripeService *service = venture_context_get_stripe_service(context);
	VentureActor actor = { VENTURE_ACTOR_KIND_SYSTEM, "Prepaid collection", NULL, NULL, NULL };
	gint64 subscription = 0, binding = 0, group_id = 0;
	venture_query_add_filter_string(query, "state", VENTURE_FILTER_OP_NE, "paid", NULL);
	venture_query_add_filter_string(query, "state", VENTURE_FILTER_OP_NE, "failed", NULL);
	venture_query_add_filter_string(query, "state", VENTURE_FILTER_OP_NE, "cancelled", NULL);
	venture_query_add_filter_string(query, "next-attempt-at", VENTURE_FILTER_OP_LTE, cutoff, NULL);
	venture_query_add_order(query, "next-attempt-at", VENTURE_SORT_ASCENDING, NULL);
	venture_query_add_order(query, "id", VENTURE_SORT_ASCENDING, NULL);
	group = venture_database_find_one(database, query, &error);
	if (!group) return FALSE;
	group_id = venture_entity_get_id(group);
	g_object_get(group, "subscription-id", &subscription, "connection-id", &binding, "payment-path", &path, NULL);
	if (!service) {
		configured = venture_stripe_service_for_connection(database, venture_entity_get_organization_id(group), binding, FALSE, NULL, &error);
		service = configured;
	}
	if (service) result = venture_stripe_service_prepay(service, subscription, path, NULL, FALSE, &actor, &error);
	if (!result) {
		g_autoptr(GDateTime) retry = g_date_time_add_minutes(now, 5);
		g_clear_error(&error);
		g_clear_object(&group);
		group = venture_database_get(database, VENTURE_TYPE_STRIPE_PREPAYMENT, group_id, &error);
		if (group) {
			g_object_set(group, "next-attempt-at", retry, NULL);
			venture_stripe_save_owned(database, group, &actor, NULL);
		}
	}
	return TRUE;
}

/* One authorization event the webhook answered without a provider read.
 * Returns TRUE when it tried one, so the tick does nothing else this time. */
static gboolean
stripe_deferred_event_tick(VentureContext *context, GDateTime *now)
{
	VentureDatabase *database = venture_context_get_database(context);
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_STRIPE_EVENT);
	g_autoptr(GPtrArray) rows = NULL;
	g_autoptr(VentureStripeService) configured = NULL;
	g_autoptr(GError) error = NULL;
	VentureStripeService *service = venture_context_get_stripe_service(context);
	VentureActor actor = { VENTURE_ACTOR_KIND_SYSTEM, "Stripe setup verification", NULL, NULL, NULL };
	VentureEntity *record = NULL;
	gint64 binding = 0;
	guint i;
	venture_query_add_filter_string(query, "result", VENTURE_FILTER_OP_EQ, "verifying", NULL);
	venture_query_add_order(query, "id", VENTURE_SORT_ASCENDING, NULL);
	venture_query_set_limit(query, 0);
	rows = venture_database_find(database, query, &error);
	for (i = 0; rows && i < rows->len && !record; i++)
		if (venture_stripe_service_deferred_event_due(g_ptr_array_index(rows, i), now))
			record = g_ptr_array_index(rows, i);
	if (!record) return FALSE;
	g_object_get(record, "connection-id", &binding, NULL);
	if (!service)
	{
		configured = venture_stripe_service_for_connection(database,
			venture_entity_get_organization_id(record), binding, TRUE, NULL, &error);
		service = configured;
	}
	if (!service)
	{
		/* No usable connection: wait like a failed attempt, never spin. */
		g_object_set(record, "processed-at", now, NULL);
		venture_stripe_save_owned(database, record, &actor, NULL);
		return TRUE;
	}
	venture_stripe_service_finish_event(service, venture_entity_get_id(record), &actor, &error);
	return TRUE;
}

/* Timers run only outside an authenticated request/transaction. The work
 * runs on a fiber of its own (VENTURE #98 step 4b), which starts with no
 * actor and no tenant scope, and holds a reference to @data. While it waits
 * -- on Stripe, or for a customer's hold another fiber has -- it is
 * suspended and other fibers run, each with its own actor and scope, so it
 * never inherits another caller's authority; but what it read before the
 * wait may have changed by the time it resumes (see
 * venture_stripe_service_collect_due()). */
static void
stripe_collection_run(gpointer data)
{
	VentureContext *context = data;
	VentureDatabase *database = venture_context_get_database(context);
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_STRIPE_AUTHORIZATION);
	g_autoptr(GPtrArray) rows = NULL;
	g_autoptr(VentureStripeService) configured = NULL;
	VentureStripeService *service;
	g_autoptr(GDateTime) now = venture_time_now();
	g_autofree gchar *cutoff = venture_time_to_string(now);
	g_autoptr(GError) error = NULL;
	VentureEntity *authorization;
	VentureActor actor;
	gint64 binding;
	if (!venture_context_module_enabled(context, "stripe") || !venture_context_module_enabled(context, "billing") ||
		venture_database_has_transaction(database) || venture_access_policy_get_actor(venture_database_get_access_policy(database)))
		return;
	if (!venture_tenant_service_check_operation(venture_tenant_service_get(database), TRUE, &error))
		return;
	if (stripe_deferred_event_tick(context, now)) return;
	if (stripe_prepayment_tick(context, now)) return;
	venture_query_set_limit(query, 1);
	venture_query_add_filter_int(query, "enabled", VENTURE_FILTER_OP_EQ, TRUE, NULL);
	venture_query_add_filter_string(query, "status", VENTURE_FILTER_OP_EQ, "active", NULL);
	venture_query_add_filter_string(query, "next-check-at", VENTURE_FILTER_OP_LTE, cutoff, NULL);
	venture_query_add_order(query, "next-check-at", VENTURE_SORT_ASCENDING, NULL);
	venture_query_add_order(query, "id", VENTURE_SORT_ASCENDING, NULL);
	rows = venture_database_find(database, query, &error);
	if (!rows || !rows->len) return;
	authorization = g_ptr_array_index(rows, 0);
	g_object_get(authorization, "connection-id", &binding, NULL);
	actor.kind = VENTURE_ACTOR_KIND_SYSTEM;
	actor.name = "authorized subscription collection";
	actor.prompt = NULL;
	actor.request_id = NULL;
	actor.approved_by = NULL;
	/* The context override is explicit test injection. Production constructs
	 * from the retained organization and enabled connection on every tick. */
	service = venture_context_get_stripe_service(context);
	if (!service)
	{
		configured = venture_stripe_service_for_connection(database,
			venture_entity_get_organization_id(authorization), binding, FALSE, NULL, &error);
		service = configured;
	}
	if (service && venture_stripe_service_collect_due(service, now, 1, &actor, &error) >= 0)
		return;
	{
		g_autoptr(GDateTime) next = g_date_time_add_minutes(now, 5);
		g_clear_error(&error);
		g_object_set(authorization, "next-check-at", next, "collection-note",
			"Collection paused: verify this organization's Stripe connection and authorization settings", NULL);
		venture_stripe_save_owned(database, authorization, &actor, &error);
	}
	return;
}

/* The timer: hands the work to a fiber, unless the last run is alive. */
static gboolean
stripe_collection_tick(gpointer data)
{
	VentureContext *context = data;

	venture_fiber_tick_fire(g_object_get_data(G_OBJECT(context), "stripe-collection-tick"),
		venture_context_get_database(context), g_object_ref(context), g_object_unref);
	return G_SOURCE_CONTINUE;
}

static void
stripe_collection_source_free(gpointer data)
{
	guint source = GPOINTER_TO_UINT(data);
	if (source) g_source_remove(source);
}

void
venture_stripe_collection_start(VentureContext *context)
{
	guint source;
	g_return_if_fail(VENTURE_IS_CONTEXT(context));
	if (g_object_get_data(G_OBJECT(context), "stripe-collection-source")) return;
	g_object_set_data_full(G_OBJECT(context), "stripe-collection-tick",
		venture_fiber_tick_new("stripe collection", stripe_collection_run),
		(GDestroyNotify)venture_fiber_tick_unref);
	source = g_timeout_add_seconds(5, stripe_collection_tick, context);
	g_source_set_name_by_id(source, "venture-stripe-collection");
	g_object_set_data_full(G_OBJECT(context), "stripe-collection-source", GUINT_TO_POINTER(source), stripe_collection_source_free);
}

void
venture_stripe_collection_stop(VentureContext *context)
{
	g_return_if_fail(VENTURE_IS_CONTEXT(context));
	g_object_set_data(G_OBJECT(context), "stripe-collection-source", NULL);
}
