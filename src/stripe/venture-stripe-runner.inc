/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* A sweep advances at most one renewal and one collection per permission.
 * Commercial periods still belong exclusively to the existing billing service. */
static gboolean
stripe_collect_authorization(VentureStripeService *self, VentureEntity *authorization,
	GDateTime *now, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureEntity) subscription = NULL;
	g_autoptr(GDateTime) end = NULL;
	g_autoptr(GPtrArray) sources = NULL;
	g_autoptr(VentureBillingRequest) renewal = NULL;
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_SUBSCRIPTION_EVENT);
	gint state;
	guint i;
	gint64 subscription_id = stripe_number(authorization, "subscription-id");
	if (!stripe_authorized_terms_for_collection(self, authorization, TRUE, error)) return FALSE;
	subscription = owned_get(self, VENTURE_TYPE_CUSTOMER_SUBSCRIPTION, subscription_id, error);
	if (!subscription) return FALSE;
	g_object_get(subscription, "status", &state, "current-period-end", &end, NULL);
	if (end && g_date_time_compare(end, now) <= 0 && (state == 0 || state == 1 ||
		(state < 4 && stripe_flag(subscription, "cancel-at-period-end"))))
	{
		renewal = venture_billing_request_new();
		venture_entity_set_organization_id(VENTURE_ENTITY(renewal), self->organization_id);
		g_object_set(renewal, "action", "renew", "subscription-id", subscription_id, "at", now, NULL);
		if (!venture_billing_service_execute(venture_billing_service_get(self->database), renewal, actor, error) ||
			!stripe_authorized_terms_for_collection(self, authorization, TRUE, error)) return FALSE;
	}
	g_clear_object(&subscription);
	subscription = owned_get(self, VENTURE_TYPE_CUSTOMER_SUBSCRIPTION, subscription_id, error);
	if (!subscription) return FALSE;
	g_object_get(subscription, "status", &state, NULL);
	venture_query_set_organization(query, self->organization_id); venture_query_set_limit(query, 0);
	if (!venture_query_add_filter_int(query, "subscription-id", VENTURE_FILTER_OP_EQ, subscription_id, error) ||
		!venture_query_add_order(query, "id", VENTURE_SORT_ASCENDING, error)) return FALSE;
	sources = venture_database_find(self->database, query, error);
	if (!sources) return FALSE;
	for (i = 0; i < sources->len; i++)
	{
		gint64 invoice_id = stripe_number(g_ptr_array_index(sources, i), "invoice-id");
		g_autoptr(VentureMoney) balance = NULL;
		g_autoptr(GPtrArray) attempts = NULL;
		g_autoptr(VentureStripeCheckout) collected = NULL;
		gboolean due;
		guint j;
		/* A cancelled subscription can collect only its terminal usage bill;
		 * it cannot reuse consent for ordinary invoices after termination. */
		if (state == 4 || !invoice_id)
			invoice_id = stripe_number(g_ptr_array_index(sources, i), "final-invoice-id");
		if (!invoice_id) continue;
		balance = venture_settlement_service_invoice_balance(venture_settlement_service_get(self->database), invoice_id, NULL, error);
		if (!balance) return FALSE;
		if (venture_money_get_amount(balance) <= 0)
		{
			if (!stripe_billing_payment_state(self, invoice_id, TRUE, actor, error)) return FALSE;
			continue;
		}
		attempts = find_id(self, VENTURE_TYPE_STRIPE_CHECKOUT, "invoice-id", invoice_id, error);
		if (!attempts) return FALSE;
		for (j = 0; j < attempts->len; j++)
		{
			VentureEntity *attempt = g_ptr_array_index(attempts, j);
			g_autofree gchar *phase = NULL, *channel = NULL;
			g_autoptr(GDateTime) next = NULL;
			if (!stripe_flag(attempt, "active")) continue;
			g_object_get(attempt, "collection-phase", &phase, "channel", &channel, "next-attempt-at", &next, NULL);
			if (g_strcmp0(channel, "automatic")) return TRUE;
			if (!g_strcmp0(phase, "retry_wait"))
			{
				if (!next || g_date_time_compare(now, next) < 0) return TRUE;
				collected = venture_stripe_service_retry_collection(self, venture_entity_get_id(attempt), now, actor, error);
				return collected != NULL;
			}
			if (!g_strcmp0(phase, "requires_action") || !g_strcmp0(phase, "exhausted")) return TRUE;
		}
		/* The card is charged for a part on its agreed day, not before. */
		if (!stripe_part_due(self, invoice_id, now, &due, error)) return FALSE;
		if (!due) continue;
		collected = venture_stripe_service_collect_invoice(self, invoice_id, actor, error);
		return collected != NULL;
	}
	return TRUE;
}

gint
venture_stripe_service_collect_due(VentureStripeService *self, GDateTime *now,
	guint limit, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_STRIPE_AUTHORIZATION);
	g_autoptr(GPtrArray) rows = NULL;
	g_autofree gchar *cutoff = NULL;
	guint i;
	gint processed = 0;
	g_return_val_if_fail(VENTURE_IS_STRIPE_SERVICE(self), -1);
	if (!venture_tenant_service_check_operation(venture_tenant_service_get(self->database), TRUE, error)) return -1;
	if (!stripe_finance(self, error) || !stripe_automatic_ready(self, error)) return -1;
	if (!now || limit < 1 || limit > 100 || venture_database_has_transaction(self->database))
	{
		refuse(error, "Collection sweep requires a clock, a limit from 1 to 100 and an idle transaction boundary"); return -1;
	}
	cutoff = venture_time_to_string(now);
	venture_query_set_organization(query, self->organization_id); venture_query_set_limit(query, limit);
	if (!venture_query_add_filter_int(query, "connection-id", VENTURE_FILTER_OP_EQ, self->connection_id, error) ||
		!venture_query_add_filter_int(query, "enabled", VENTURE_FILTER_OP_EQ, TRUE, error) ||
		!venture_query_add_filter_string(query, "status", VENTURE_FILTER_OP_EQ, "active", error) ||
		!venture_query_add_filter_string(query, "next-check-at", VENTURE_FILTER_OP_LTE, cutoff, error) ||
		!venture_query_add_order(query, "next-check-at", VENTURE_SORT_ASCENDING, error) ||
		!venture_query_add_order(query, "id", VENTURE_SORT_ASCENDING, error)) return -1;
	rows = venture_database_find(self->database, query, error);
	if (!rows) return -1;
	for (i = 0; i < rows->len; i++)
	{
		g_autoptr(VentureEntity) current = NULL;
		g_autoptr(GDateTime) due = NULL, next = g_date_time_add_seconds(now, 60);
		g_autoptr(GError) item_error = NULL;
		g_autoptr(VentureFiberHold) hold = NULL;
		gboolean ok;
		if (!venture_database_begin_serializable(self->database, error)) return -1;
		current = owned_get(self, VENTURE_TYPE_STRIPE_AUTHORIZATION,
			venture_entity_get_id(g_ptr_array_index(rows, i)), error);
		if (!current) { venture_database_rollback(self->database); return -1; }
		g_object_get(current, "next-check-at", &due, NULL);
		if (!stripe_flag(current, "enabled") || !due || g_date_time_compare(due, now) > 0)
		{
			venture_database_rollback(self->database); continue;
		}
		/* Durable rotation prevents one unavailable account or failed invoice
		 * from starving the rest, and releases the database before provider I/O. */
		g_object_set(current, "next-check-at", next, NULL);
		if (!venture_stripe_save_owned(self->database, current, actor, error) || !venture_database_commit(self->database, error))
		{
			venture_database_rollback(self->database); return -1;
		}
		/* Held by the customer, as a collect, retry or Setup of theirs from
		 * the record action route is (venture_stripe_service_hold_record()):
		 * this sweep is one of those actions too, answered from a fiber, and
		 * the two would otherwise send one collection's idempotency key at
		 * once. Taken with no transaction open, and let go after each. */
		/* Lock order: business (src/billing/ hosted_hold()), then customer; this is the customer. */
		hold = stripe_party_hold(self, stripe_number(current, "company-id"), 0);
		/* A plain stack -- a caller of this function that is not on a
		 * fiber -- cannot wait for the hold. It runs to its end while the
		 * fiber that holds it -- a hosted publish, a collect action -- is
		 * suspended mid-call, so going on would send that fiber's
		 * collection keys while they are in flight (VENTURE #78). Left for
		 * later instead: the check was already moved a minute on above,
		 * and is not counted. */
		if (!hold && stripe_party_busy(self, stripe_number(current, "company-id"), 0))
		{
			g_clear_object(&current);
			continue;
		}
		/* On a fiber -- the Stripe timer runs this sweep on one
		 * (stripe_collection_tick() in venture-stripe-schedule.c), and so
		 * does the collect_due record action -- the hold WAITS for its
		 * holder instead: a revoke, a cancel, a collect or retry action, or
		 * a hosted publish, suspended at Stripe. Whatever the holder did
		 * to this permission happened after @current was read, and the
		 * consent check below (stripe_terms()) judges the object it is
		 * given. So read the permission again and ask again what the query
		 * and the check above asked: still enabled, still active, and its
		 * next check still the one this sweep just committed -- another
		 * sweep that moved it has already examined it. One that no longer
		 * qualifies is left, uncounted, as the busy case above is. Read
		 * whenever a hold was taken: only a hold can have waited (VENTURE
		 * #98). */
		if (hold)
		{
			g_autoptr(GDateTime) moved = NULL;
			g_autofree gchar *status = NULL, *moved_text = NULL, *next_text = NULL;
			g_clear_object(&current);
			current = owned_get(self, VENTURE_TYPE_STRIPE_AUTHORIZATION,
				venture_entity_get_id(g_ptr_array_index(rows, i)), error);
			if (!current) return -1;
			g_object_get(current, "status", &status, "next-check-at", &moved, NULL);
			moved_text = moved ? venture_time_to_string(moved) : NULL;
			next_text = venture_time_to_string(next);
			if (!stripe_flag(current, "enabled") || g_strcmp0(status, "active") || g_strcmp0(moved_text, next_text))
			{
				g_clear_pointer(&hold, venture_fiber_release);
				g_clear_object(&current);
				continue;
			}
		}
		ok = stripe_collect_authorization(self, current, now, actor, &item_error);
		g_clear_pointer(&hold, venture_fiber_release);
		g_clear_object(&current);
		current = owned_get(self, VENTURE_TYPE_STRIPE_AUTHORIZATION, venture_entity_get_id(g_ptr_array_index(rows, i)), error);
		if (!current) return -1;
		/* Provider errors can contain remote data. Persist a fixed operational
		 * instruction; detailed accounting conflicts already have scoped exceptions. */
		g_object_set(current, "collection-note", ok ? "Collection check completed" :
			"Collection needs attention: inspect retained attempts, authorization terms and processor exceptions", NULL);
		if (!venture_stripe_save_owned(self->database, current, actor, error)) return -1;
		processed++;
	}
	return processed;
}
