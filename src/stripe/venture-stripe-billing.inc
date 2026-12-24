/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * The event that billed @invoice_id, NULL without an error when none did.
 * A manual receipt taken with the billing action =collect= records an event
 * naming the same invoice; it says money came in, not what was billed, and
 * counting it as a second source stopped the subscription's collection.
 */
static gboolean
stripe_billing_source(VentureStripeService *self, gint64 invoice_id, const gchar *field,
	VentureEntity **source, GError **error)
{
	g_autoptr(GPtrArray) events = find_id(self, VENTURE_TYPE_SUBSCRIPTION_EVENT, field, invoice_id, error);
	guint i;
	*source = NULL;
	if (!events) return FALSE;
	for (i = 0; i < events->len; i++)
	{
		VentureEntity *event = g_ptr_array_index(events, i);
		gint kind;
		g_object_get(event, "kind", &kind, NULL);
		if (kind == 10) continue; /* collected */
		if (*source)
		{
			g_clear_object(source);
			return refuse(error, "Invoice has ambiguous subscription history");
		}
		*source = g_object_ref(event);
	}
	return TRUE;
}

/* Whether the invoice is owed today. One paid in agreed parts is owed only
 * the first unpaid part, and only from that part's day. */
static gboolean
stripe_part_due(VentureStripeService *self, gint64 invoice_id, GDateTime *now, gboolean *due, GError **error)
{
	g_autoptr(GPtrArray) parts = venture_payment_plan_parts(self->database, invoice_id, error);
	guint i;
	*due = TRUE;
	if (!parts) return FALSE;
	for (i = 0; i < parts->len; i++)
	{
		VenturePaymentPlanPart *part = g_ptr_array_index(parts, i);
		if (venture_money_get_amount(part->remaining) <= 0) continue;
		*due = !part->due || g_date_time_compare(part->due, now) <= 0;
		break;
	}
	return TRUE;
}

static gboolean
stripe_billing_payment_state(VentureStripeService *self, gint64 invoice_id,
	gboolean success, const VentureActor *actor, GError **error)
{
	g_autoptr(GPtrArray) invoices = NULL;
	g_autoptr(VentureEntity) source = NULL, subscription = NULL;
	g_autoptr(VentureBillingRequest) request = NULL;
	g_autoptr(GDateTime) now = venture_time_now();
	gint64 subscription_id;
	gint state;
	guint i;
	/* Disabling billing must not discard verified cash for retained invoices.
	 * Its next enabled sweep can derive the outstanding recovery transition. */
	if (venture_entity_registry_lookup(venture_entity_registry_get_default(), "customer_subscription") == G_TYPE_INVALID) return TRUE;
	if (!stripe_billing_source(self, invoice_id, "invoice-id", &source, error)) return FALSE;
	if (!source) return TRUE;
	subscription_id = stripe_number(source, "subscription-id");
	subscription = owned_get(self, VENTURE_TYPE_CUSTOMER_SUBSCRIPTION, subscription_id, error);
	if (!subscription) return FALSE;
	g_object_get(subscription, "status", &state, NULL);
	if ((!success && state != 1) || (success && state != 2)) return TRUE;
	if (success)
	{
		invoices = find_id(self, VENTURE_TYPE_SUBSCRIPTION_EVENT, "subscription-id", subscription_id, error);
		if (!invoices) return FALSE;
		for (i = 0; i < invoices->len; i++)
		{
			gint64 outstanding_id = stripe_number(g_ptr_array_index(invoices, i), "invoice-id");
			g_autoptr(VentureMoney) balance = NULL;
			if (!outstanding_id) continue;
			balance = venture_settlement_service_invoice_balance(venture_settlement_service_get(self->database), outstanding_id, NULL, error);
			if (!balance) return FALSE;
			if (venture_money_get_amount(balance) > 0)
			{
				/* Parts agreed for later days are not overdue: a customer
				 * who keeps to the plan is not past due until it ends. */
				gboolean due;
				if (!stripe_part_due(self, outstanding_id, now, &due, error)) return FALSE;
				if (due) return TRUE;
			}
			{
				g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_STRIPE_CHECKOUT);
				g_autoptr(GPtrArray) pending = NULL;
				venture_query_set_organization(query, self->organization_id); venture_query_set_limit(query, 1);
				if (!venture_query_add_filter_int(query, "invoice-id", VENTURE_FILTER_OP_EQ, outstanding_id, error) ||
					!venture_query_add_filter_int(query, "active", VENTURE_FILTER_OP_EQ, TRUE, error)) return FALSE;
				pending = venture_database_find(self->database, query, error);
				if (!pending) return FALSE;
				/* Manual receipts may cover the balance while another provider
				 * attempt remains uncertain; recovery waits for reconciliation. */
				if (pending->len) return TRUE;
			}
		}
	}
	request = venture_billing_request_new();
	venture_entity_set_organization_id(VENTURE_ENTITY(request), self->organization_id);
	g_object_set(request, "action", success ? "recover" : "mark-payment-failed",
		"subscription-id", subscription_id, "at", now, NULL);
	return venture_billing_service_execute(venture_billing_service_get(self->database), request, actor, error);
}

static gboolean
stripe_resolve_payment_failures(VentureStripeService *self, gint64 checkout_id,
	const VentureActor *actor, GError **error)
{
	g_autoptr(GPtrArray) exceptions = find_id(self, VENTURE_TYPE_PROCESSOR_EXCEPTION, "checkout-id", checkout_id, error);
	guint i;
	if (!exceptions) return FALSE;
	for (i = 0; i < exceptions->len; i++)
	{
		VentureEntity *exception = g_ptr_array_index(exceptions, i);
		g_autofree gchar *kind = NULL;
		g_object_get(exception, "kind", &kind, NULL);
		if (g_strcmp0(kind, "payment_failed") || stripe_flag(exception, "resolved")) continue;
		g_object_set(exception, "resolved", TRUE, NULL);
		if (!venture_stripe_save_owned(self->database, exception, actor, error)) return FALSE;
	}
	return TRUE;
}
