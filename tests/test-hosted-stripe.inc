/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Reuse the provider fixture to prove the hosted boundary, including the
 * absence of payment during Setup and idempotent signed settlement. */
static void assert_hosted_notice(Fixture *f, gint64 business, const gchar *kind)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) answer = venture_lightsite_billing_notifications(f->database, f->organization_id, business, &error);
	JsonArray *events;
	guint i;
	gboolean found = FALSE;
	g_assert_no_error(error); g_assert_nonnull(answer);
	events = json_object_get_array_member(json_node_get_object(answer), "events");
	for (i = 0; i < json_array_get_length(events); i++)
		if (!g_strcmp0(json_object_get_string_member(json_array_get_object_element(events, i), "kind"), kind)) found = TRUE;
	g_assert_true(found);
}

/* The money-back promise: inside thirty days of going live, the business is
 * cancelled now and every settled hosted payment is refunded in full through
 * the provider, once, however often the request is repeated. */
static void
money_back_after_payment(Fixture *f, FakeTransport *transport, gint64 business, const gchar *kind)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) refunded = NULL, replayed = NULL;
	g_autoptr(GPtrArray) refunds = NULL;
	JsonObject *object;
	JsonArray *list;
	gint state = 0;
	transport->refund_amount = 1000;
	if (!g_strcmp0(kind, "money-back-late")) {
		g_autoptr(GDateTime) now = venture_time_now(), past = g_date_time_add_days(now, -31);
		g_autofree gchar *date = venture_time_to_string(past);
		g_autofree gchar *sql = g_strdup_printf("UPDATE lightsite_billing_receipts SET result='{\"go_live_at\":\"%s\"}' WHERE business_id=%" G_GINT64_FORMAT " AND outcome='publish'", date, business);
		{
			g_autoptr(VentureAccessScope) internal = venture_access_policy_enter(venture_database_get_access_policy(f->database), NULL);
			g_assert_true(venture_database_execute(f->database, sql, NULL, &error)); g_assert_no_error(error);
		}
		g_assert_null(venture_lightsite_billing_money_back(f->context, f->organization_id, business, &error));
		g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT);
		g_assert_cmpuint(transport->refund_creates, ==, 0);
		g_test_message("Money back after thirty days: refused, no provider call");
		return;
	}
	if (!g_strcmp0(kind, "money-back-lost")) {
		/* The provider makes the refund but the answer is lost: the request
		 * fails, and the retry finds that refund instead of making another. */
		transport->drop_refund = TRUE;
		g_assert_null(venture_lightsite_billing_money_back(f->context, f->organization_id, business, &error));
		g_assert_nonnull(error); g_clear_error(&error);
		g_assert_cmpuint(transport->refund_creates, ==, 1);
	}
	refunded = venture_lightsite_billing_money_back(f->context, f->organization_id, business, &error);
	g_assert_no_error(error); g_assert_nonnull(refunded);
	object = json_node_get_object(refunded);
	g_assert_cmpint(json_object_get_int_member(object, "organization_id"), ==, business);
	g_assert_cmpstr(json_object_get_string_member(object, "state"), ==, "refunded");
	list = json_object_get_array_member(object, "refunds");
	g_assert_cmpuint(json_array_get_length(list), ==, 1);
	g_assert_true(g_str_has_prefix(json_object_get_string_member(json_array_get_object_element(list, 0), "refund"), "re_"));
	g_assert_cmpstr(json_object_get_string_member(json_object_get_object_member(json_array_get_object_element(list, 0), "amount"), "amount"), ==, "10.00");
	g_assert_false(json_object_get_boolean_member(json_array_get_object_element(list, 0), "by_hand"));
	g_assert_cmpuint(transport->refund_creates, ==, 1);
	g_assert_nonnull(strstr(transport->refund_key, "money-back"));
	replayed = venture_lightsite_billing_money_back(f->context, f->organization_id, business, &error);
	g_assert_no_error(error);
	g_assert_true(json_node_equal(refunded, replayed));
	g_assert_cmpuint(transport->refund_creates, ==, 1);
	{
		g_autoptr(VentureAccessScope) internal = venture_access_policy_enter(venture_database_get_access_policy(f->database), NULL);
		g_autoptr(VentureEntity) sub = venture_database_get(f->database, VENTURE_TYPE_CUSTOMER_SUBSCRIPTION,
			json_object_get_int_member(object, "subscription_id"), &error);
		g_assert_no_error(error); g_object_get(sub, "status", &state, NULL); g_assert_cmpint(state, ==, 4);
		refunds = rows(f, "refund");
		g_assert_cmpuint(refunds->len, ==, 1);
	}
	assert_hosted_notice(f, business, "refund");
	g_test_message("Money back: cancelled now, one full provider refund booked once; replay identical%s",
		!g_strcmp0(kind, "money-back-lost") ? "; a lost refund answer recovered from the provider" : "");
}

/* The card on file as the billing view shows it: brand, last four and
 * expiry, and nothing else. */
static void
assert_view_card(Fixture *f, gint64 business, const gchar *brand, const gchar *last4, gint64 month, gint64 year)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) view = venture_lightsite_billing_view(f->database, f->organization_id, business, &error);
	JsonObject *card;
	g_assert_no_error(error); g_assert_nonnull(view);
	card = json_object_get_object_member(json_node_get_object(view), "card");
	g_assert_nonnull(card);
	g_assert_cmpuint(json_object_get_size(card), ==, 4);
	g_assert_cmpstr(json_object_get_string_member(card, "brand"), ==, brand);
	g_assert_cmpstr(json_object_get_string_member(card, "last4"), ==, last4);
	g_assert_cmpint(json_object_get_int_member(card, "exp_month"), ==, month);
	g_assert_cmpint(json_object_get_int_member(card, "exp_year"), ==, year);
}

static guint
hosted_notice_count(Fixture *f, gint64 business, const gchar *kind)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) answer = venture_lightsite_billing_notifications(f->database, f->organization_id, business, &error);
	JsonArray *events;
	guint i, count = 0;
	g_assert_no_error(error); g_assert_nonnull(answer);
	events = json_object_get_array_member(json_node_get_object(answer), "events");
	for (i = 0; i < json_array_get_length(events); i++)
		if (!g_strcmp0(json_object_get_string_member(json_array_get_object_element(events, i), "kind"), kind)) count++;
	return count;
}

static VentureEntity *
authorization_at(Fixture *f, guint index, gchar **status, gboolean *enabled)
{
	g_autoptr(VentureAccessScope) internal = venture_access_policy_enter(venture_database_get_access_policy(f->database), NULL);
	g_autoptr(GPtrArray) found = rows(f, "stripe_authorization");
	VentureEntity *row;
	g_assert_cmpuint(found->len, >, index);
	row = g_object_ref(g_ptr_array_index(found, index));
	g_object_get(row, "status", status, "enabled", enabled, NULL);
	return row;
}

/* The owner changes the card on file. The card in use stays in use until
 * Stripe confirms the new one; then the new one is charged and shown, and
 * the old one is kept as evidence but never charged again. If this breaks,
 * an owner either cannot replace an expired card or is left with no card
 * at all while the hosted page is open. */
static void
hosted_change_card(Fixture *f, VentureStripeService *provider, FakeTransport *transport, gint64 business, gboolean on_return)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) change = NULL, again = NULL, refused = NULL;
	g_autoptr(VentureEntity) first = NULL, second = NULL;
	g_autofree gchar *url = NULL, *status = NULL, *body = NULL, *sig = NULL, *detached = NULL, *detached_sig = NULL;
	g_autoptr(GBytes) raw = NULL, raw_detached = NULL;
	g_autoptr(GPtrArray) events = NULL;
	gboolean enabled = FALSE;
	assert_view_card(f, business, "visa", "4242", 8, 2028);
	change = venture_lightsite_billing_change_card(f->context, f->organization_id, business, &error);
	g_assert_no_error(error); g_assert_nonnull(change);
	g_assert_cmpuint(json_object_get_size(json_node_get_object(change)), ==, 2);
	g_assert_cmpstr(json_object_get_string_member(json_node_get_object(change), "state"), ==, "awaiting_card");
	url = g_strdup(json_object_get_string_member(json_node_get_object(change), "url"));
	g_assert_true(g_str_has_prefix(url, "https://checkout.stripe.com/"));
	/* Asking again while the page is open is the same page, not a second. */
	again = venture_lightsite_billing_change_card(f->context, f->organization_id, business, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(json_object_get_string_member(json_node_get_object(again), "url"), ==, url);
	first = authorization_at(f, 0, &status, &enabled);
	g_assert_cmpstr(status, ==, "active"); g_assert_true(enabled);
	g_clear_pointer(&status, g_free);
	second = authorization_at(f, 1, &status, &enabled);
	g_assert_cmpstr(status, ==, "replacing"); g_assert_false(enabled);
	g_clear_pointer(&status, g_free);
	{
		g_autoptr(VentureAccessScope) internal = venture_access_policy_enter(venture_database_get_access_policy(f->database), NULL);
		g_autoptr(GPtrArray) all = rows(f, "stripe_authorization");
		g_assert_cmpuint(all->len, ==, 2);
	}
	/* Until Stripe confirms, the old card is the card. */
	assert_view_card(f, business, "visa", "4242", 8, 2028);
	/* The owner comes back with the page unfinished: Setup asks Stripe,
	 * answers card_ready (there is a card) and changes nothing. */
	transport->setup_open = TRUE;
	{
		g_autoptr(JsonNode) back = venture_lightsite_billing_setup(f->context, f->organization_id, business, &error);
		g_assert_no_error(error);
		g_assert_cmpstr(json_object_get_string_member(json_node_get_object(back), "state"), ==, "card_ready");
	}
	transport->setup_open = FALSE;
	assert_view_card(f, business, "visa", "4242", 8, 2028);
	if (on_return) {
		/* Back with the page finished, before Stripe's callback: the
		 * answer comes from Stripe's record of the Setup, so the new card
		 * is the card the moment the owner is back. */
		g_autoptr(JsonNode) back = venture_lightsite_billing_setup(f->context, f->organization_id, business, &error);
		g_assert_no_error(error);
		g_assert_cmpstr(json_object_get_string_member(json_node_get_object(back), "state"), ==, "card_ready");
		assert_view_card(f, business, "mastercard", "4444", 12, 2030);
		g_test_message("Change card confirmed on return, with no callback");
		return;
	}
	/* Stripe confirms with a signed event. It is answered before any
	 * provider read; the Stripe timer's own step then reads the Setup. */
	body = g_strdup_printf("{\"id\":\"evt_card_change\",\"type\":\"checkout.session.completed\",\"livemode\":false,\"data\":{\"object\":{\"id\":\"cs_setup2\",\"mode\":\"setup\",\"client_reference_id\":\"%s\",\"setup_intent\":\"seti_offline2\"}}}",
		venture_entity_get_uuid(second));
	sig = binding_signature(body, "whsec_original");
	raw = g_bytes_new(body, strlen(body));
	g_assert_true(venture_stripe_service_handle_webhook(provider, raw, sig, &error)); g_assert_no_error(error);
	assert_view_card(f, business, "visa", "4242", 8, 2028);
	{
		g_autoptr(VentureAccessScope) internal = venture_access_policy_enter(venture_database_get_access_policy(f->database), NULL);
		events = rows(f, "stripe_event");
		g_assert_cmpuint(events->len, >=, 1);
		g_assert_true(venture_stripe_service_finish_event(provider,
			venture_entity_get_id(g_ptr_array_index(events, events->len - 1)), NULL, &error));
		g_assert_no_error(error);
	}
	assert_view_card(f, business, "mastercard", "4444", 12, 2030);
	g_clear_object(&first); g_clear_object(&second);
	first = authorization_at(f, 0, &status, &enabled);
	g_assert_cmpstr(status, ==, "replaced"); g_assert_false(enabled);
	g_clear_pointer(&status, g_free);
	second = authorization_at(f, 1, &status, &enabled);
	g_assert_cmpstr(status, ==, "active"); g_assert_true(enabled);
	g_clear_pointer(&status, g_free);
	/* The owner's mail is "card changed", never a second "card saved"
	 * (which promises the first payment). */
	g_assert_cmpuint(hosted_notice_count(f, business, "card_saved"), ==, 1);
	g_assert_cmpuint(hosted_notice_count(f, business, "card_changed"), ==, 1);
	/* Setup still answers card_ready: the business has a card. */
	{
		g_autoptr(JsonNode) ready = venture_lightsite_billing_setup(f->context, f->organization_id, business, &error);
		g_assert_no_error(error);
		g_assert_cmpstr(json_object_get_string_member(json_node_get_object(ready), "state"), ==, "card_ready");
	}
	/* With no card on file there is nothing to change: Setup saves the first. */
	detached = g_strdup("{\"id\":\"evt_card_detached\",\"type\":\"payment_method.detached\",\"livemode\":false,\"data\":{\"object\":{\"id\":\"pm_offline2\"}}}");
	detached_sig = binding_signature(detached, "whsec_original");
	raw_detached = g_bytes_new(detached, strlen(detached));
	g_assert_true(venture_stripe_service_handle_webhook(provider, raw_detached, detached_sig, &error)); g_assert_no_error(error);
	{
		g_autoptr(JsonNode) view = venture_lightsite_billing_view(f->database, f->organization_id, business, &error);
		g_assert_no_error(error);
		g_assert_true(json_node_is_null(json_object_get_member(json_node_get_object(view), "card")));
	}
	refused = venture_lightsite_billing_change_card(f->context, f->organization_id, business, &error);
	g_assert_null(refused);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT);
	(void)transport;
	g_test_message("Change card: old card in use until Stripe confirms; then the new card is shown and charged, one card_changed notice");
}

static void
finish_setup_event(Fixture *f, VentureStripeService *provider, const gchar *event_id,
	const gchar *session, const gchar *reference)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *intent = NULL;
	g_autofree gchar *body = NULL;
	g_autofree gchar *sig = NULL;
	g_autoptr(GBytes) raw = NULL;
	g_autoptr(GPtrArray) events = NULL;
	const gchar *suffix = (session && g_strcmp0(session, "cs_setup")) ? session + strlen("cs_setup") : "";
	intent = g_strdup_printf("seti_offline%s", suffix);
	body = g_strdup_printf("{\"id\":\"%s\",\"type\":\"checkout.session.completed\",\"livemode\":false,\"data\":{\"object\":{\"id\":\"%s\",\"mode\":\"setup\",\"client_reference_id\":\"%s\",\"setup_intent\":\"%s\"}}}",
		event_id, session, reference, intent);
	sig = binding_signature(body, "whsec_original");
	raw = g_bytes_new(body, strlen(body));
	g_assert_true(venture_stripe_service_handle_webhook(provider, raw, sig, &error));
	g_assert_no_error(error);
	{
		g_autoptr(VentureAccessScope) internal = venture_access_policy_enter(venture_database_get_access_policy(f->database), NULL);
		events = rows(f, "stripe_event");
		g_assert_cmpuint(events->len, >=, 1);
		g_assert_true(venture_stripe_service_finish_event(provider,
			venture_entity_get_id(g_ptr_array_index(events, events->len - 1)), NULL, &error));
		g_assert_no_error(error);
	}
}

static guint
enabled_permissions(Fixture *f)
{
	g_autoptr(VentureAccessScope) internal = venture_access_policy_enter(venture_database_get_access_policy(f->database), NULL);
	g_autoptr(GPtrArray) all = rows(f, "stripe_authorization");
	guint i, n = 0;
	for (i = 0; i < all->len; i++)
	{
		gboolean enabled = FALSE;
		g_object_get(g_ptr_array_index(all, i), "enabled", &enabled, NULL);
		if (enabled) n++;
	}
	return n;
}

/* A page with under half an hour left is retired, and a finished retired
 * page must not become a second enabled card. Verification of a change
 * that was left open on purpose still leaves exactly one enabled
 * permission: collection charges whichever enabled row it sees last. */
static void
hosted_retire_dying_page(Fixture *f, VentureStripeService *provider, FakeTransport *transport, gint64 business)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) change = NULL, again = NULL, refused = NULL;
	g_autoptr(VentureEntity) first = NULL, dying = NULL, opened = NULL;
	g_autofree gchar *url = NULL, *url2 = NULL, *status = NULL, *session = NULL, *reference = NULL, *was = NULL;
	gboolean enabled = FALSE;
	gint64 dying_id = 0;
	assert_view_card(f, business, "visa", "4242", 8, 2028);
	{
		g_autoptr(VentureAccessScope) internal = venture_access_policy_enter(venture_database_get_access_policy(f->database), NULL);
		g_autoptr(GPtrArray) subs = rows(f, "customer_subscription");
		g_autofree gchar *sql = NULL;
		VentureEntity *sub;
		g_assert_cmpuint(subs->len, ==, 1);
		sub = g_ptr_array_index(subs, 0);
		g_object_get(sub, "external-id", &was, NULL);
		sql = g_strdup_printf("UPDATE customer_subscriptions SET external_id='prepaid:retire' WHERE id=%" G_GINT64_FORMAT, venture_entity_get_id(sub));
		g_assert_true(venture_database_execute(f->database, sql, NULL, &error));
		g_assert_no_error(error);
	}
	refused = venture_lightsite_billing_change_card(f->context, f->organization_id, business, &error);
	g_assert_null(refused);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT);
	g_clear_error(&error);
	{
		g_autoptr(VentureAccessScope) internal = venture_access_policy_enter(venture_database_get_access_policy(f->database), NULL);
		g_autoptr(GPtrArray) subs = rows(f, "customer_subscription");
		g_autofree gchar *sql = g_strdup_printf("UPDATE customer_subscriptions SET external_id='%s' WHERE id=%" G_GINT64_FORMAT,
			was, venture_entity_get_id(g_ptr_array_index(subs, 0)));
		g_assert_true(venture_database_execute(f->database, sql, NULL, &error));
		g_assert_no_error(error);
	}
	change = venture_lightsite_billing_change_card(f->context, f->organization_id, business, &error);
	g_assert_no_error(error);
	url = g_strdup(json_object_get_string_member(json_node_get_object(change), "url"));
	dying = authorization_at(f, 1, &status, &enabled);
	g_assert_cmpstr(status, ==, "replacing");
	g_assert_false(enabled);
	g_clear_pointer(&status, g_free);
	dying_id = venture_entity_get_id(dying);
	g_object_get(dying, "session-id", &session, "uuid", &reference, NULL);
	{
		g_autoptr(GDateTime) now = g_date_time_new_now_utc();
		g_autoptr(GDateTime) soon = g_date_time_add_minutes(now, 10);
		g_autofree gchar *stored = venture_time_to_string(soon);
		g_autofree gchar *unix_deadline = g_strdup_printf("%" G_GINT64_FORMAT, g_date_time_to_unix(soon));
		g_autofree gchar *sql = g_strdup_printf("UPDATE stripe_authorizations SET expires_at='%s' WHERE id=%" G_GINT64_FORMAT, stored, dying_id);
		g_autoptr(VentureAccessScope) internal = venture_access_policy_enter(venture_database_get_access_policy(f->database), NULL);
		/* The service owns this row. A direct save is refused, and the
		 * next read comes from SQL, so the deadline moves there. */
		g_assert_true(venture_database_execute(f->database, sql, NULL, &error));
		g_assert_no_error(error);
		fake_setup_set_deadline(transport, session, unix_deadline);
	}
	again = venture_lightsite_billing_change_card(f->context, f->organization_id, business, &error);
	g_assert_no_error(error);
	url2 = g_strdup(json_object_get_string_member(json_node_get_object(again), "url"));
	g_assert_cmpstr(url2, !=, url);
	g_clear_object(&first);
	g_clear_object(&dying);
	first = authorization_at(f, 0, &status, &enabled);
	g_assert_cmpstr(status, ==, "active");
	g_assert_true(enabled);
	g_clear_pointer(&status, g_free);
	dying = authorization_at(f, 1, &status, &enabled);
	g_assert_cmpstr(status, ==, "revoked");
	g_assert_false(enabled);
	g_clear_pointer(&status, g_free);
	opened = authorization_at(f, 2, &status, &enabled);
	g_assert_cmpstr(status, ==, "replacing");
	g_assert_false(enabled);
	g_clear_pointer(&status, g_free);
	assert_view_card(f, business, "visa", "4242", 8, 2028);
	finish_setup_event(f, provider, "evt_card_retired", session, reference);
	assert_view_card(f, business, "visa", "4242", 8, 2028);
	g_clear_object(&dying);
	dying = authorization_at(f, 1, &status, &enabled);
	g_assert_cmpstr(status, ==, "revoked");
	g_assert_false(enabled);
	g_clear_pointer(&status, g_free);
	/* Put that retired page back to an open change, which is the state a
	 * second page used to leave behind. Verifying it, then the newer page,
	 * must still end on one enabled card. */
	{
		g_autoptr(VentureAccessScope) internal = venture_access_policy_enter(venture_database_get_access_policy(f->database), NULL);
		g_autofree gchar *sql = g_strdup_printf("UPDATE stripe_authorizations SET status='replacing' WHERE id=%" G_GINT64_FORMAT, dying_id);
		g_assert_true(venture_database_execute(f->database, sql, NULL, &error));
		g_assert_no_error(error);
	}
	finish_setup_event(f, provider, "evt_card_late", session, reference);
	g_assert_cmpuint(enabled_permissions(f), ==, 1);
	{
		g_autofree gchar *newer_session = NULL, *newer_reference = NULL;
		g_object_get(opened, "session-id", &newer_session, "uuid", &newer_reference, NULL);
		finish_setup_event(f, provider, "evt_card_newer", newer_session, newer_reference);
	}
	g_assert_cmpuint(enabled_permissions(f), ==, 1);
	g_clear_object(&first);
	g_clear_object(&dying);
	g_clear_object(&opened);
	first = authorization_at(f, 0, &status, &enabled);
	g_assert_false(enabled);
	g_clear_pointer(&status, g_free);
	dying = authorization_at(f, 1, &status, &enabled);
	g_assert_false(enabled);
	g_clear_pointer(&status, g_free);
	opened = authorization_at(f, 2, &status, &enabled);
	g_assert_cmpstr(status, ==, "active");
	g_assert_true(enabled);
	assert_view_card(f, business, "mastercard", "4444", 12, 2030);
	g_test_message("Dying change page retired; a late confirmation cannot leave two cards enabled");
}

/* Stripe sends setup_intent.succeeded at about the same time as
 * checkout.session.completed, and often first. Until the Checkout event
 * links the Setup, no permission names it. Refusing it with 400 made
 * Stripe retry an event that has nothing to add: the Checkout event
 * carries the same Setup and saves the card. */
static void
hosted_setup_intent_first(Fixture *f, VentureStripeService *provider, VentureEntity *authorization)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *session = NULL, *sig = NULL;
	g_autoptr(GBytes) raw = NULL;
	const gchar *body = "{\"id\":\"evt_setup_first\",\"type\":\"setup_intent.succeeded\",\"livemode\":false,\"data\":{\"object\":{\"id\":\"seti_offline\",\"status\":\"succeeded\"}}}";
	g_object_get(authorization, "session-id", &session, NULL);
	g_assert_nonnull(session);
	sig = binding_signature(body, "whsec_original");
	raw = g_bytes_new(body, strlen(body));
	g_assert_true(venture_stripe_service_handle_webhook(provider, raw, sig, &error));
	g_assert_no_error(error);
	/* Answered, and not applied: a recovered exception here would say the
	 * card was saved before Checkout linked the Setup. */
	{
		g_autoptr(GPtrArray) early = rows(f, "stripe_event");
		g_autoptr(VentureEntity) again = NULL;
		g_autofree gchar *result = NULL, *setup_id = NULL;
		g_assert_cmpuint(early->len, ==, 1);
		g_object_get(g_ptr_array_index(early, 0), "result", &result, NULL);
		g_assert_cmpstr(result, ==, "ignored");
		/* A pending permission is created enabled. What the early Setup
		 * must not do is link a card onto it. */
		again = venture_database_get(f->database, VENTURE_TYPE_STRIPE_AUTHORIZATION,
			venture_entity_get_id(authorization), &error);
		g_assert_no_error(error);
		g_object_get(again, "setup-intent-id", &setup_id, NULL);
		g_assert_true(setup_id == NULL || setup_id[0] == '\0');
	}
	finish_setup_event(f, provider, "evt_setup_completed", session, venture_entity_get_uuid(authorization));
	g_test_message("setup_intent.succeeded before its Checkout event is answered; the Checkout event saves the card");
}

/* A hosted business enrolled on a ten-dollar monthly plan, its provider
 * on @transport and injected into the context, and the service token's
 * secret. The token's scope stays entered for the caller in @scope. */
static gint64
hosted_enrolled(Fixture *f, GObject *transport, VentureStripeService **provider,
	gchar **secret, VentureAccessScope **scope, JsonNode **enrolled)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) settings = binding_settings("whsec_original");
	g_autoptr(GBytes) key = g_bytes_new_take(g_malloc0(32), 32);
	g_autoptr(VentureIntegrationConnection) connection = NULL;
	g_autoptr(VentureEntity) plan = record_new(f, "plan"), price = record_new(f, "plan_price");
	g_autoptr(VentureQuery) users_query = venture_query_new(VENTURE_TYPE_USER);
	g_autoptr(GPtrArray) users = NULL;
	g_autoptr(VentureApiToken) token = venture_api_token_new();
	g_autoptr(JsonNode) signup = NULL;
	VentureTenantService *tenant = venture_tenant_service_get(f->database);
	VentureAuthPrincipal principal = { 0 };
	gboolean created = FALSE;
	gint64 business;
	json_object_set_string_member(json_node_get_object(settings), "api_version", "2024-06-20");
	g_assert_true(venture_integration_service_set_key(venture_integration_service_get(f->database), key, &error));
	connection = venture_stripe_settings_configure(f->database, f->organization_id, settings, 0, 0, STRIPE_TRANSPORT(transport), NULL, &error);
	g_assert_no_error(error);
	*provider = venture_stripe_service_for_organization(f->database, f->organization_id, STRIPE_TRANSPORT(transport), &error);
	g_assert_no_error(error); venture_context_set_stripe_service(f->context, *provider);
	g_object_set(plan, "name", "Example plan", "active", TRUE, NULL); save(f, plan);
	g_object_set(price, "plan-id", venture_entity_get_id(plan), "currency", "USD", "active", TRUE, "product-id", f->product_id, NULL);
	money_field(price, "amount", "10 USD"); save(f, price);
	g_object_set(f->config, "hosted-enabled", TRUE, "hosted-workspace-id", "8f062b79-1d2b-4d7f-99e5-bd3bf588e05a",
		"hosted-origin", "https://example.test", "security-password-iterations", (gint64)2000, NULL);
	g_assert_true(venture_tenant_service_configure(tenant, f->config, &error)); g_assert_no_error(error);
	g_assert_true(venture_tenant_service_initialize(tenant, &error)); g_assert_no_error(error);
	g_assert_true(venture_tenant_service_bootstrap_admin(tenant, f->config, "operator", "fixture-password", FALSE, "Fixture", &error)); g_assert_no_error(error);
	users = venture_database_find(f->database, users_query, &error); g_assert_no_error(error);
	principal.user_id = venture_entity_get_id(g_ptr_array_index(users, 0));
	g_object_set(token, "name", "Example service", "user-id", principal.user_id, "role", VENTURE_USER_ROLE_EDITOR, NULL);
	*secret = venture_api_token_generate(token); save(f, VENTURE_ENTITY(token));
	principal.token_id = venture_entity_get_id(VENTURE_ENTITY(token));
	principal.role = VENTURE_USER_ROLE_EDITOR; principal.authenticated = TRUE; principal.name = (gchar *)"Example service";
	*scope = venture_access_policy_enter(venture_database_get_access_policy(f->database), &principal);
	signup = venture_tenant_service_lightsite_signup(tenant, "hosted-example", "owner@example.test", "https://id.example.test", "example-owner", "Example business", "Alex", "Example", NULL, &created, &error);
	g_assert_no_error(error); g_assert_nonnull(signup);
	business = json_object_get_int_member(json_node_get_object(signup), "organization_id");
	*enrolled = venture_lightsite_billing_enroll(f->database, f->organization_id, business, venture_entity_get_id(price), &created, &error);
	g_assert_no_error(error); g_assert_true(created);
	return business;
}

/* --- Two requests for one business at once ----------------------------------- */

typedef struct { SlowCall *call; FakeTransport *fake; const gchar *hold_key; } RaceWait;

static gboolean
race_settled(gpointer data)
{
	RaceWait *wait = data;
	return g_atomic_int_get(&wait->call->done) || fake_held(wait->fake) >= 2 ||
		(wait->hold_key && venture_fiber_hold_waiting(wait->hold_key) >= 1);
}

/* The hold one business's provider operations run under
 * (LIGHTSITE_HOLD_FORMAT in src/billing/venture-lightsite-billing.c). */
static gchar *
lightsite_hold_key(Fixture *f, gint64 business)
{
	return g_strdup_printf("venture-lightsite-business:%" G_GINT64_FORMAT ":%" G_GINT64_FORMAT,
		f->organization_id, business);
}

/*
 * POSTs @first for @business, and once its first Stripe call is held --
 * suspended in its fiber, mid-operation -- POSTs @second for the same
 * business. The second runs to its own first Stripe call or to its answer
 * while the first is still suspended, or, given @hold_key, until it is
 * queued behind the first for that fiber hold. Then Stripe answers both.
 * Before fibers the second could never have started until the first was
 * done.
 *
 * Returns: whether the second was waiting on @hold_key, unanswered, when
 *   Stripe was let answer
 */
static gboolean
hosted_race(Fixture *f, FakeTransport *fake, gint64 business, const gchar *secret,
	const gchar *first_path, const gchar *second_path, SlowCall *first, SlowCall *second,
	const gchar *hold_key)
{
	g_autoptr(VentureWebServer) server = NULL;
	g_autofree gchar *state_dir = NULL, *body = NULL, *auth = NULL;
	RaceWait wait = { second, fake, hold_key };
	gboolean queued;
	g_object_set(f->config, "lightsite-billing-organization-id", f->organization_id, NULL);
	server = start_server(f, &state_dir);
	body = g_strdup_printf("{\"organization_id\":%" G_GINT64_FORMAT "}", business);
	auth = g_strconcat("Bearer ", secret, NULL);
	first->body = second->body = body;
	first->content_type = second->content_type = "application/json";
	first->auth = second->auth = auth;
	first->host = second->host = "example.test";
	fake_hold(fake, 2);
	slow_call_start(first, server, first_path);
	fake_wait_held(fake, 1);
	slow_call_start(second, server, second_path);
	run_until(race_settled, &wait);
	queued = hold_key && !g_atomic_int_get(&second->done) && venture_fiber_hold_waiting(hold_key) >= 1;
	fake_release_all(fake);
	slow_call_finish(first);
	slow_call_finish(second);
	g_test_message("%s and %s at once: %u and %u%s", first_path, second_path, first->status, second->status,
		queued ? " (the second waited for the first's hold)" : "");
	first->body = second->body = NULL;
	first->auth = second->auth = NULL;
	venture_web_server_stop(server);
	venture_test_remove_tree(state_dir);
	return queued;
}

/*
 * Money back asked for twice at once (VENTURE #70). With @refund_held the
 * first is held at Stripe while it creates the refund, its idempotency key
 * in flight, before the second is sent: the one moment the race needs.
 * Without the business's money-back hold the second read no done receipt,
 * found the first one's plan, sent the same key, and Stripe's 409 reached
 * the owner as a 500. Now it waits for the first and answers what the
 * first wrote: the same body, no key refused, one refund at Stripe and one
 * booked here.
 */
static void
hosted_money_back_race(Fixture *f, FakeTransport *fake, gint64 business, const gchar *secret, gboolean refund_held)
{
	g_autoptr(JsonParser) one_parser = json_parser_new(), two_parser = json_parser_new();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *key = lightsite_hold_key(f, business);
	SlowCall one = { 0 }, two = { 0 };
	gboolean queued;
	gint refused = g_atomic_int_get(&fake->keys_refused);
	fake->refund_amount = 1000;
	if (refund_held) {
		fake->hold_method = "POST";
		fake->hold_url = "/refunds";
	}
	queued = hosted_race(f, fake, business, secret,
		"/api/v1/lightsite/billing/money-back", "/api/v1/lightsite/billing/money-back", &one, &two, key);
	fake->hold_method = fake->hold_url = NULL;
	g_assert_cmpuint(one.status, ==, 200);
	g_assert_cmpuint(two.status, ==, 200);
	if (refund_held) g_assert_true(queued);
	g_assert_cmpint(g_atomic_int_get(&fake->keys_refused), ==, refused);
	g_assert_true(json_parser_load_from_data(one_parser, one.reply, -1, &error)); g_assert_no_error(error);
	g_assert_true(json_parser_load_from_data(two_parser, two.reply, -1, &error)); g_assert_no_error(error);
	g_assert_true(json_node_equal(json_parser_get_root(one_parser), json_parser_get_root(two_parser)));
	g_assert_cmpstr(json_object_get_string_member(json_node_get_object(json_parser_get_root(two_parser)), "state"), ==, "refunded");
	g_assert_cmpuint(fake->refund_creates, ==, 1);
	g_assert_cmpuint(venture_fiber_hold_waiting(key), ==, 0);
	{
		g_autoptr(VentureAccessScope) internal = venture_access_policy_enter(venture_database_get_access_policy(f->database), NULL);
		g_autoptr(GPtrArray) refunds = rows(f, "refund");
		g_assert_cmpuint(refunds->len, ==, 1);
	}
	slow_call_clear(&one);
	slow_call_clear(&two);
}

/*
 * Two card pages for one business at once: Setup ("setup") or a card
 * change ("change-card"), the first held at Stripe while it creates the
 * hosted page, its idempotency key (venture-authorization-<uuid>) in
 * flight, before the second is sent. Without the business's hold the
 * second reused the first one's reservation, sent the same key, and
 * Stripe's 409 reached the owner as a 500. Now it waits for the first and
 * answers the same page: the same body, no key refused, one reservation.
 */
static void
test_hosted_card_race(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GObject) transport = g_object_new(fake_transport_get_type(), NULL);
	g_autoptr(VentureStripeService) provider = NULL;
	g_autoptr(VentureAccessScope) scope = NULL;
	g_autoptr(JsonNode) enrolled = NULL;
	g_autoptr(JsonParser) one_parser = json_parser_new(), two_parser = json_parser_new();
	g_autofree gchar *secret = NULL, *key = NULL, *path = NULL;
	FakeTransport *fake = (FakeTransport *)transport;
	gboolean change = !g_strcmp0(data, "change-card");
	SlowCall one = { 0 }, two = { 0 };
	gboolean queued;
	gint refused;
	JsonObject *answer;
	gint64 business = hosted_enrolled(f, transport, &provider, &secret, &scope, &enrolled);
	key = lightsite_hold_key(f, business);
	if (change) {
		/* A saved card first, as test_hosted_saved_card() saves one. */
		g_autoptr(JsonNode) setup = venture_lightsite_billing_setup(f->context, f->organization_id, business, &error);
		g_autoptr(JsonNode) ready = NULL;
		g_assert_no_error(error); g_assert_nonnull(setup);
		{
			g_autoptr(VentureAccessScope) internal = venture_access_policy_enter(venture_database_get_access_policy(f->database), NULL);
			g_autoptr(GPtrArray) authorizations = rows(f, "stripe_authorization");
			g_assert_cmpuint(authorizations->len, ==, 1);
			g_assert_true(venture_stripe_service_verify_authorization(provider,
				venture_entity_get_id(g_ptr_array_index(authorizations, 0)), NULL, &error));
			g_assert_no_error(error);
		}
		ready = venture_lightsite_billing_setup(f->context, f->organization_id, business, &error);
		g_assert_no_error(error);
		g_assert_cmpstr(json_object_get_string_member(json_node_get_object(ready), "state"), ==, "card_ready");
	}
	/* The page the first opens stays open, so the second, once it has
	 * waited, asks for the same page rather than finding a saved card. */
	fake->setup_open = TRUE;
	fake->hold_method = "POST";
	fake->hold_url = "/checkout/sessions";
	refused = g_atomic_int_get(&fake->keys_refused);
	path = g_strdup_printf("/api/v1/lightsite/billing/%s", change ? "change-card" : "setup");
	queued = hosted_race(f, fake, business, secret, path, path, &one, &two, key);
	fake->hold_method = fake->hold_url = NULL;
	g_test_message("Idempotency keys refused while in flight: %d", g_atomic_int_get(&fake->keys_refused) - refused);
	g_assert_cmpuint(one.status, ==, 200);
	g_assert_cmpuint(two.status, ==, 200);
	g_assert_true(queued);
	g_assert_cmpint(g_atomic_int_get(&fake->keys_refused), ==, refused);
	g_assert_true(json_parser_load_from_data(one_parser, one.reply, -1, &error)); g_assert_no_error(error);
	g_assert_true(json_parser_load_from_data(two_parser, two.reply, -1, &error)); g_assert_no_error(error);
	g_assert_true(json_node_equal(json_parser_get_root(one_parser), json_parser_get_root(two_parser)));
	answer = json_node_get_object(json_parser_get_root(two_parser));
	g_assert_cmpstr(json_object_get_string_member(answer, "state"), ==, "awaiting_card");
	g_assert_true(g_str_has_prefix(json_object_get_string_member(answer, "url"), "https://checkout.stripe.com/"));
	g_assert_cmpuint(venture_fiber_hold_waiting(key), ==, 0);
	{
		/* One reservation for the page: the saved card's and the change's,
		 * or the Setup's alone. */
		g_autoptr(VentureAccessScope) internal = venture_access_policy_enter(venture_database_get_access_policy(f->database), NULL);
		g_autoptr(GPtrArray) authorizations = rows(f, "stripe_authorization");
		g_assert_cmpuint(authorizations->len, ==, change ? 2 : 1);
	}
	slow_call_clear(&one);
	slow_call_clear(&two);
}

/* --- A hosted operation beside a Stripe record action or sweep (#78) ------- */

/* The Stripe service's hold for the customer company of @subscription, in
 * the form stripe_party_key() (src/stripe/venture-stripe-customers.inc)
 * makes it: what the record actions, the collection sweep and, under the
 * business's own hold, the hosted operations take. */
static gchar *
hosted_customer_key(Fixture *f, gint64 subscription)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureAccessScope) internal = venture_access_policy_enter(venture_database_get_access_policy(f->database), NULL);
	g_autoptr(VentureEntity) record = venture_database_get(f->database, VENTURE_TYPE_CUSTOMER_SUBSCRIPTION, subscription, &error);
	gint64 company = 0;
	g_assert_no_error(error);
	g_assert_nonnull(record);
	g_object_get(record, "company-id", &company, NULL);
	g_assert_cmpint(company, >, 0);
	return g_strdup_printf("venture-stripe-party:%" G_GINT64_FORMAT ":company:%" G_GINT64_FORMAT, f->organization_id, company);
}

/* A saved, verified card for @business, as test_hosted_card_race() saves one. */
static void
hosted_save_card(Fixture *f, VentureStripeService *provider, gint64 business)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) setup = venture_lightsite_billing_setup(f->context, f->organization_id, business, &error);
	g_autoptr(JsonNode) ready = NULL;
	g_assert_no_error(error); g_assert_nonnull(setup);
	{
		g_autoptr(VentureAccessScope) internal = venture_access_policy_enter(venture_database_get_access_policy(f->database), NULL);
		g_autoptr(GPtrArray) authorizations = rows(f, "stripe_authorization");
		g_assert_cmpuint(authorizations->len, ==, 1);
		g_assert_true(venture_stripe_service_verify_authorization(provider,
			venture_entity_get_id(g_ptr_array_index(authorizations, 0)), NULL, &error));
		g_assert_no_error(error);
	}
	ready = venture_lightsite_billing_setup(f->context, f->organization_id, business, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(json_object_get_string_member(json_node_get_object(ready), "state"), ==, "card_ready");
}

/* The one invoice the billing organization has: the first period's. */
static gint64
hosted_only_invoice(Fixture *f)
{
	g_autoptr(VentureAccessScope) internal = venture_access_policy_enter(venture_database_get_access_policy(f->database), NULL);
	g_autoptr(GPtrArray) invoices = rows(f, "invoice");
	g_assert_cmpuint(invoices->len, ==, 1);
	return venture_entity_get_id(g_ptr_array_index(invoices, 0));
}

/*
 * A hosted operation for a business and something else that reaches Stripe
 * for the same customer, at once (VENTURE #78). The hosted routes hold the
 * business (lightsite_hold()); the record actions and the collection sweep
 * hold the customer (stripe_party_hold()). Before #78 the two holds never
 * met, so these ran side by side:
 *
 * setup-action:    a hosted Setup held at Stripe opening the card page, its
 *                  key (venture-authorization-<uuid>) in flight, then an
 *                  authorize_payment action on the same subscription. The
 *                  action reused the Setup's reservation and sent its key:
 *                  Stripe's 409, a 500 to the action.
 * action-setup:    the same, the action first. No key was refused: the
 *                  hosted Setup waited for the customer's hold inside Stripe
 *                  customer creation. But it had read the reservation
 *                  before it waited, and then saved that copy over the one
 *                  the action had updated: refused as changed by someone
 *                  else, a 409 to the owner.
 * publish-collect: a hosted publish held at Stripe creating the first
 *                  invoice's collection (venture-collection-<uuid>-create),
 *                  then a collect action on that invoice: the same key, the
 *                  same 409.
 * publish-sweep:   the same publish, then the collection sweep from a plain
 *                  stack, which never waits (a caller not on a fiber; the
 *                  timer ran it so before VENTURE #98 step 4b). It found the
 *                  customer's hold taken, went on unguarded and sent the
 *                  same key. Now it leaves that customer for its next check.
 * publish-sweep-fiber: the same publish, then the sweep on a fiber, as
 *                  stripe_collection_tick() now runs it: it waits for the
 *                  customer's hold, reads the permission again once the
 *                  publish is done (#98), finds the publish's collection
 *                  and sends nothing more.
 *
 * Every wait here is on something that happened -- a held call, a queued
 * fiber, an answer -- never on time.
 */
static void
test_hosted_action_race(Fixture *f, gconstpointer data)
{
	const gchar *mode = data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GObject) transport = g_object_new(fake_transport_get_type(), NULL);
	g_autoptr(VentureStripeService) provider = NULL;
	g_autoptr(VentureAccessScope) scope = NULL;
	g_autoptr(JsonNode) enrolled = NULL;
	g_autoptr(VentureWebServer) server = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *secret = NULL, *key = NULL, *state_dir = NULL, *body = NULL, *auth = NULL;
	g_autofree gchar *hosted_path = NULL, *action_path = NULL;
	FakeTransport *fake = (FakeTransport *)transport;
	gboolean card = g_str_has_prefix(mode, "setup-") || g_str_has_prefix(mode, "action-");
	gboolean action_first = g_str_has_prefix(mode, "action-");
	gboolean sweep = g_str_has_prefix(mode, "publish-sweep");
	gboolean sweep_fiber = !g_strcmp0(mode, "publish-sweep-fiber");
	AutomaticSweep fiber_sweep = { NULL, NULL, NULL, -2, FALSE };
	g_autoptr(GDateTime) sweep_now = NULL;
	SlowCall hosted = { 0 }, action = { 0 };
	SlowCall *first, *second;
	RaceWait wait;
	gboolean queued = FALSE;
	gint refused, processed = -1;
	gint64 business, subscription;
	JsonObject *answer;

	business = hosted_enrolled(f, transport, &provider, &secret, &scope, &enrolled);
	subscription = json_object_get_int_member(json_node_get_object(enrolled), "subscription_id");
	key = hosted_customer_key(f, subscription);
	if (!card) hosted_save_card(f, provider, business);
	g_object_set(f->config, "lightsite-billing-organization-id", f->organization_id, NULL);
	server = start_server(f, &state_dir);
	body = g_strdup_printf("{\"organization_id\":%" G_GINT64_FORMAT "}", business);
	auth = g_strconcat("Bearer ", secret, NULL);
	hosted.body = body; hosted.content_type = "application/json";
	hosted.auth = auth; hosted.host = "example.test";
	action.method = "POST"; action.content_type = "application/x-www-form-urlencoded";
	action.auth = auth; action.host = "example.test";
	fake->hold_method = "POST";
	if (card) {
		/* The page the first opens stays open, so the second, once it has
		 * waited, asks for the same page rather than finding a saved card. */
		fake->setup_open = TRUE;
		fake->hold_url = "/checkout/sessions";
		hosted_path = g_strdup("/api/v1/lightsite/billing/setup");
		action_path = g_strdup_printf("/api/v1/customer_subscription/%" G_GINT64_FORMAT "/actions/authorize_payment", subscription);
		action.body = "limit=10+USD";
	} else {
		/* The collection's first step: POST /v1/invoices. */
		fake->hold_url = "/invoices";
		hosted_path = g_strdup("/api/v1/lightsite/billing/publish");
	}
	refused = g_atomic_int_get(&fake->keys_refused);
	first = action_first ? &action : &hosted;
	second = action_first ? &hosted : &action;
	fake_hold(fake, 1);
	slow_call_start(first, server, action_first ? action_path : hosted_path);
	fake_wait_held(fake, 1);
	if (sweep_fiber) {
		/* The timer's way since #98 step 4b: a fiber of its own, no actor,
		 * no transaction. It queues for the customer the publish holds. */
		sweep_now = venture_time_now();
		fiber_sweep.service = provider;
		fiber_sweep.now = sweep_now;
		venture_fiber_init();
		venture_fiber_wake(venture_fiber_new(automatic_sweep_run, automatic_sweep_done, NULL, &fiber_sweep));
		/* Its reads yield on their statements first (VENTURE #98 step 5):
		 * run the loop until it is queued for the customer. */
		{
			gint64 queued_by = g_get_monotonic_time() + 10 * G_TIME_SPAN_SECOND;

			while (0 == venture_fiber_hold_waiting(key) && !fiber_sweep.done &&
			       g_get_monotonic_time() < queued_by)
				g_main_context_iteration(NULL, TRUE);
		}
		g_assert_false(fiber_sweep.done);
		g_assert_cmpuint(venture_fiber_hold_waiting(key), ==, 1);
	} else if (sweep) {
		/* A plain stack: no fiber, no actor, no transaction. */
		g_autoptr(VentureAccessScope) internal = venture_access_policy_enter(venture_database_get_access_policy(f->database), NULL);
		g_autoptr(GDateTime) now = venture_time_now();
		g_assert_null(venture_fiber_current());
		processed = venture_stripe_service_collect_due(provider, now, 10, NULL, &error);
		g_assert_no_error(error);
		g_test_message("collection sweep beside a held publish: %d examined, keys refused %d",
			processed, g_atomic_int_get(&fake->keys_refused) - refused);
	} else {
		if (!card) {
			/* collect takes no parameters; the route wants a body all the same. */
			action_path = g_strdup_printf("/api/v1/invoice/%" G_GINT64_FORMAT "/actions/collect", hosted_only_invoice(f));
			action.content_type = "application/json";
			action.body = "{}";
		}
		wait.call = second; wait.fake = fake; wait.hold_key = key;
		slow_call_start(second, server, action_first ? hosted_path : action_path);
		run_until(race_settled, &wait);
		queued = !g_atomic_int_get(&second->done) && venture_fiber_hold_waiting(key) >= 1;
	}
	fake_release_all(fake);
	slow_call_finish(first);
	if (!sweep) slow_call_finish(second);
	if (sweep_fiber) {
		while (!fiber_sweep.done)
			g_main_context_iteration(NULL, TRUE);
		g_assert_no_error(fiber_sweep.error);
		processed = fiber_sweep.processed;
		g_test_message("collection sweep on a fiber behind a held publish: %d examined, keys refused %d",
			processed, g_atomic_int_get(&fake->keys_refused) - refused);
	}
	fake->hold_method = fake->hold_url = NULL;
	g_test_message("%s: hosted %u, action %u%s; keys refused while in flight %d", mode, hosted.status, action.status,
		queued ? " (the second waited for the customer's hold)" : "", g_atomic_int_get(&fake->keys_refused) - refused);
	g_test_message("hosted answered %s; action answered %s", hosted.reply ? hosted.reply : "-", action.reply ? action.reply : "-");

	/* Nobody sent a key still in flight. */
	g_assert_cmpint(g_atomic_int_get(&fake->keys_refused), ==, refused);
	g_assert_cmpuint(hosted.status, ==, 200);
	g_assert_true(json_parser_load_from_data(parser, hosted.reply, -1, &error)); g_assert_no_error(error);
	answer = json_node_get_object(json_parser_get_root(parser));
	if (sweep_fiber) {
		/* It waited, then examined the permission once and found the
		 * publish's collection: the payment count below says it sent
		 * nothing of its own. */
		g_assert_cmpint(processed, ==, 1);
	} else if (sweep) {
		/* The sweep left the customer for later, and examined nothing. */
		g_assert_cmpint(processed, ==, 0);
	} else {
		g_assert_true(queued);
		g_assert_cmpuint(action.status, ==, 200);
		g_assert_nonnull(action.reply);
	}
	if (card) {
		/* One reservation, one page, both answered with it. */
		g_autoptr(VentureAccessScope) internal = venture_access_policy_enter(venture_database_get_access_policy(f->database), NULL);
		g_autoptr(GPtrArray) authorizations = rows(f, "stripe_authorization");
		const gchar *url = json_object_get_string_member(answer, "url");
		g_assert_cmpstr(json_object_get_string_member(answer, "state"), ==, "awaiting_card");
		g_assert_true(g_str_has_prefix(url, "https://checkout.stripe.com/"));
		g_assert_nonnull(strstr(action.reply, url));
		g_assert_cmpuint(authorizations->len, ==, 1);
	} else {
		/* One collection for the first invoice, asked for once. */
		g_autoptr(VentureAccessScope) internal = venture_access_policy_enter(venture_database_get_access_policy(f->database), NULL);
		g_autoptr(GPtrArray) attempts = rows(f, "stripe_checkout");
		g_assert_cmpint(json_object_get_int_member(answer, "invoice_id"), ==, hosted_only_invoice(f));
		g_assert_cmpuint(attempts->len, ==, 1);
		g_assert_cmpuint(fake->payment_calls, ==, 1);
	}
	if (sweep) {
		/* Its next check, once publication is done, finds nothing to send. */
		g_autoptr(VentureAccessScope) internal = venture_access_policy_enter(venture_database_get_access_policy(f->database), NULL);
		g_autoptr(GDateTime) later = g_date_time_add_minutes(venture_time_now(), 2);
		guint calls = fake->payment_calls;
		g_assert_cmpint(venture_stripe_service_collect_due(provider, later, 10, NULL, &error), >=, 0);
		g_assert_no_error(error);
		g_assert_cmpint(g_atomic_int_get(&fake->keys_refused), ==, refused);
		g_assert_cmpuint(fake->payment_calls, ==, calls);
	}
	g_assert_cmpuint(venture_fiber_hold_waiting(key), ==, 0);
	slow_call_clear(&hosted);
	slow_call_clear(&action);
	venture_web_server_stop(server);
	venture_test_remove_tree(state_dir);
}

/*
 * The owner back from the hosted page while the card is saved by somebody
 * else (VENTURE #78): the hosted Setup is held at Stripe reading the
 * finished Setup session (verify), and meanwhile the permission is
 * verified on a plain stack -- as the timer finishes a deferred
 * checkout.session.completed (stripe_deferred_event_tick()), or a webhook
 * verifies one, neither of which holds anything. The hosted Setup's own
 * verification then found the record changed and was refused; it took the
 * permission for still pending, asked for a new page for it, and was
 * refused again because it was active: an error for an owner whose card
 * was saved. Now it reads the permission again and answers card_ready.
 */
static void
test_hosted_verify_race(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GObject) transport = g_object_new(fake_transport_get_type(), NULL);
	g_autoptr(VentureStripeService) provider = NULL;
	g_autoptr(VentureAccessScope) scope = NULL;
	g_autoptr(JsonNode) enrolled = NULL, setup = NULL;
	g_autoptr(VentureWebServer) server = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *secret = NULL, *state_dir = NULL, *body = NULL, *auth = NULL, *status = NULL;
	FakeTransport *fake = (FakeTransport *)transport;
	SlowCall hosted = { 0 };
	gint refused;
	gint64 business, authorization;
	(void)data;

	business = hosted_enrolled(f, transport, &provider, &secret, &scope, &enrolled);
	/* The page is opened; the owner finishes it at Stripe. */
	setup = venture_lightsite_billing_setup(f->context, f->organization_id, business, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(json_object_get_string_member(json_node_get_object(setup), "state"), ==, "awaiting_card");
	{
		g_autoptr(VentureAccessScope) internal = venture_access_policy_enter(venture_database_get_access_policy(f->database), NULL);
		g_autoptr(GPtrArray) authorizations = rows(f, "stripe_authorization");
		g_assert_cmpuint(authorizations->len, ==, 1);
		authorization = venture_entity_get_id(g_ptr_array_index(authorizations, 0));
	}
	g_object_set(f->config, "lightsite-billing-organization-id", f->organization_id, NULL);
	server = start_server(f, &state_dir);
	body = g_strdup_printf("{\"organization_id\":%" G_GINT64_FORMAT "}", business);
	auth = g_strconcat("Bearer ", secret, NULL);
	hosted.body = body; hosted.content_type = "application/json";
	hosted.auth = auth; hosted.host = "example.test";
	refused = g_atomic_int_get(&fake->keys_refused);
	/* The hosted Setup's read of the finished session. */
	fake->hold_method = "GET";
	fake->hold_url = "/checkout/sessions/cs_";
	fake_hold(fake, 1);
	slow_call_start(&hosted, server, "/api/v1/lightsite/billing/setup");
	fake_wait_held(fake, 1);
	{
		/* The timer's stack: no fiber, no actor, no transaction. */
		g_autoptr(VentureAccessScope) internal = venture_access_policy_enter(venture_database_get_access_policy(f->database), NULL);
		g_assert_null(venture_fiber_current());
		g_assert_true(venture_stripe_service_verify_authorization(provider, authorization, NULL, &error));
		g_assert_no_error(error);
	}
	fake_release_all(fake);
	slow_call_finish(&hosted);
	fake->hold_method = fake->hold_url = NULL;
	g_test_message("hosted Setup beside a verification on a plain stack: %u %s", hosted.status, hosted.reply ? hosted.reply : "");
	g_assert_cmpuint(hosted.status, ==, 200);
	g_assert_cmpint(g_atomic_int_get(&fake->keys_refused), ==, refused);
	g_assert_true(json_parser_load_from_data(parser, hosted.reply, -1, &error)); g_assert_no_error(error);
	g_assert_cmpstr(json_object_get_string_member(json_node_get_object(json_parser_get_root(parser)), "state"), ==, "card_ready");
	{
		g_autoptr(VentureAccessScope) internal = venture_access_policy_enter(venture_database_get_access_policy(f->database), NULL);
		g_autoptr(GPtrArray) authorizations = rows(f, "stripe_authorization");
		g_assert_cmpuint(authorizations->len, ==, 1);
		g_object_get(g_ptr_array_index(authorizations, 0), "status", &status, NULL);
		g_assert_cmpstr(status, ==, "active");
	}
	slow_call_clear(&hosted);
	venture_web_server_stop(server);
	venture_test_remove_tree(state_dir);
}

/*
 * The timer's deferred-event step, not a direct verify (VENTURE #89).
 * The webhook leaves checkout.session.completed as "verifying" and does
 * not read Stripe. The hosted Setup is then held inside its own read of
 * that session, under the business and the customer. The collection
 * source (stripe_collection_tick(), venture-stripe-schedule.c) is made
 * ready on the plain stack -- no fiber, no actor, no transaction -- and
 * must finish that event while the holds are still taken. The Setup,
 * once the read is released, answers card_ready, and the permission is
 * still the one version that step wrote: the owner's answer does not
 * carry the version conflict.
 */
static void
test_hosted_setup_timer_race(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GObject) transport = g_object_new(fake_transport_get_type(), NULL);
	g_autoptr(VentureStripeService) provider = NULL;
	g_autoptr(VentureAccessScope) scope = NULL;
	g_autoptr(JsonNode) enrolled = NULL, setup = NULL;
	g_autoptr(VentureWebServer) server = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *secret = NULL, *state_dir = NULL, *body = NULL, *auth = NULL;
	g_autofree gchar *key = NULL, *business_key = NULL, *session = NULL, *reference = NULL;
	g_autofree gchar *status = NULL, *event_body = NULL, *intent = NULL, *sig = NULL;
	g_autofree gchar *result = NULL;
	g_autoptr(GBytes) raw = NULL;
	FakeTransport *fake = (FakeTransport *)transport;
	SlowCall hosted = { 0 };
	VentureAccessScope *quiet = NULL;
	GSource *timer = NULL;
	const gchar *suffix;
	gint refused;
	gint64 business, subscription, version, give_up;
	guint source_id, calls_before, ticker;
	(void)data;

	business = hosted_enrolled(f, transport, &provider, &secret, &scope, &enrolled);
	subscription = json_object_get_int_member(json_node_get_object(enrolled), "subscription_id");
	key = hosted_customer_key(f, subscription);
	business_key = lightsite_hold_key(f, business);
	setup = venture_lightsite_billing_setup(f->context, f->organization_id, business, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(json_object_get_string_member(json_node_get_object(setup), "state"), ==, "awaiting_card");
	{
		g_autoptr(VentureAccessScope) internal = venture_access_policy_enter(venture_database_get_access_policy(f->database), NULL);
		g_autoptr(GPtrArray) authorizations = rows(f, "stripe_authorization");
		VentureEntity *permission;

		g_assert_cmpuint(authorizations->len, ==, 1);
		permission = g_ptr_array_index(authorizations, 0);
		g_object_get(permission, "session-id", &session, "status", &status, NULL);
		reference = g_strdup(venture_entity_get_uuid(permission));
	}
	g_assert_cmpstr(status, ==, "pending");
	g_assert_true(g_str_has_prefix(session, "cs_setup"));
	g_clear_pointer(&status, g_free);
	/* Answered before any provider read. The event stays "verifying"
	 * until the timer, not this test, finishes it. */
	calls_before = fake->calls;
	suffix = session + strlen("cs_setup");
	intent = g_strdup_printf("seti_offline%s", suffix);
	event_body = g_strdup_printf("{\"id\":\"evt_timer_setup\",\"type\":\"checkout.session.completed\",\"livemode\":false,\"data\":{\"object\":{\"id\":\"%s\",\"mode\":\"setup\",\"client_reference_id\":\"%s\",\"setup_intent\":\"%s\"}}}",
		session, reference, intent);
	sig = binding_signature(event_body, "whsec_original");
	raw = g_bytes_new(event_body, strlen(event_body));
	g_assert_true(venture_stripe_service_handle_webhook(provider, raw, sig, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(fake->calls, ==, calls_before);
	{
		g_autoptr(VentureAccessScope) internal = venture_access_policy_enter(venture_database_get_access_policy(f->database), NULL);
		g_autoptr(GPtrArray) events = rows(f, "stripe_event");
		g_autoptr(GPtrArray) authorizations = rows(f, "stripe_authorization");

		g_assert_cmpuint(events->len, ==, 1);
		g_assert_cmpuint(authorizations->len, ==, 1);
		g_object_get(g_ptr_array_index(events, 0), "result", &result, NULL);
		g_object_get(g_ptr_array_index(authorizations, 0), "status", &status, NULL);
	}
	g_assert_cmpstr(result, ==, "verifying");
	g_assert_cmpstr(status, ==, "pending");
	g_clear_pointer(&result, g_free);
	g_clear_pointer(&status, g_free);

	g_object_set(f->config, "lightsite-billing-organization-id", f->organization_id, NULL);
	server = start_server(f, &state_dir);
	body = g_strdup_printf("{\"organization_id\":%" G_GINT64_FORMAT "}", business);
	auth = g_strconcat("Bearer ", secret, NULL);
	hosted.body = body;
	hosted.content_type = "application/json";
	hosted.auth = auth;
	hosted.host = "example.test";
	refused = g_atomic_int_get(&fake->keys_refused);
	/* The hosted Setup's read of the finished session. One ticket: the
	 * timer's later read of the same session is not held. */
	fake->hold_method = "GET";
	fake->hold_url = "/checkout/sessions/cs_";
	fake_hold(fake, 1);
	calls_before = fake->calls;
	slow_call_start(&hosted, server, "/api/v1/lightsite/billing/setup");
	fake_wait_held(fake, 1);
	/* The held read has not been answered, so it has not been counted. */
	g_assert_cmpuint(fake->calls, ==, calls_before);
	g_assert_true(venture_fiber_hold_busy(business_key));
	g_assert_true(venture_fiber_hold_busy(key));
	g_assert_null(venture_fiber_current());
	g_assert_false(venture_database_has_transaction(f->database));

	/* Yield restored this thread's service token. The timer refuses to
	 * run while an actor is set, and production's loop has none. Clear
	 * it only around the tick: this scope writes into the live slot, so
	 * it has to be gone before the fiber is resumed. */
	quiet = venture_access_policy_enter(venture_database_get_access_policy(f->database), NULL);
	g_assert_nonnull(quiet);
	g_assert_null(venture_access_policy_get_actor(venture_database_get_access_policy(f->database)));
	g_assert_null(venture_fiber_current());
	g_assert_false(venture_database_has_transaction(f->database));
	g_assert_true(venture_context_module_enabled(f->context, "stripe"));
	g_assert_true(venture_context_module_enabled(f->context, "billing"));
	g_assert_true(venture_tenant_service_check_operation(venture_tenant_service_get(f->database), TRUE, &error));
	g_assert_no_error(error);
	source_id = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(f->context), "stripe-collection-source"));
	g_assert_cmpuint(source_id, >, 0);
	timer = g_main_context_find_source_by_id(NULL, source_id);
	g_assert_nonnull(timer);
	give_up = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;
	ticker = g_timeout_add(20, keep_ticking, NULL);
	while (TRUE)
	{
		g_autoptr(GPtrArray) events = NULL;
		g_autoptr(GDateTime) attempted = NULL;

		g_assert_cmpint(g_get_monotonic_time(), <, give_up);
		g_source_set_ready_time(timer, 0);
		g_main_context_iteration(NULL, TRUE);
		events = rows(f, "stripe_event");
		g_assert_cmpuint(events->len, ==, 1);
		g_free(result);
		result = NULL;
		g_object_get(g_ptr_array_index(events, 0), "result", &result, "processed-at", &attempted, NULL);
		if (!g_strcmp0(result, "processed"))
			break;
		/* Still waiting for the tick. A failed attempt is put back to
		 * "verifying" with a processed-at, and is not due again for a
		 * minute: that is the conflict, not a tick that has not run. */
		g_assert_cmpstr(result, ==, "verifying");
		g_assert_null(attempted);
	}
	g_source_remove(ticker);
	g_assert_cmpuint(fake->calls, ==, calls_before + 1);
	g_assert_cmpint(fake_held(fake), ==, 1);
	g_assert_true(venture_fiber_hold_busy(business_key));
	g_assert_true(venture_fiber_hold_busy(key));
	{
		g_autoptr(GPtrArray) authorizations = rows(f, "stripe_authorization");

		g_assert_cmpuint(authorizations->len, ==, 1);
		g_object_get(g_ptr_array_index(authorizations, 0), "status", &status, NULL);
		version = venture_entity_get_version(g_ptr_array_index(authorizations, 0));
	}
	g_assert_cmpstr(status, ==, "active");
	g_assert_cmpint(version, >, 0);
	g_object_unref(quiet);
	quiet = NULL;

	fake_release_all(fake);
	slow_call_finish(&hosted);
	fake->hold_method = NULL;
	fake->hold_url = NULL;
	g_test_message("hosted Setup beside the timer's deferred verify: %u %s", hosted.status, hosted.reply ? hosted.reply : "");
	g_assert_cmpuint(hosted.status, ==, 200);
	g_assert_cmpint(g_atomic_int_get(&fake->keys_refused), ==, refused);
	g_assert_true(json_parser_load_from_data(parser, hosted.reply, -1, &error));
	g_assert_no_error(error);
	g_assert_cmpstr(json_object_get_string_member(json_node_get_object(json_parser_get_root(parser)), "state"), ==, "card_ready");
	g_assert_null(strstr(hosted.reply, "Authorization changed"));
	{
		g_autoptr(VentureAccessScope) internal = venture_access_policy_enter(venture_database_get_access_policy(f->database), NULL);
		g_autoptr(GPtrArray) authorizations = rows(f, "stripe_authorization");
		g_autofree gchar *after = NULL;
		g_autoptr(GPtrArray) events = rows(f, "stripe_event");
		g_autofree gchar *event_result = NULL;

		g_assert_cmpuint(authorizations->len, ==, 1);
		g_assert_cmpuint(events->len, ==, 1);
		g_object_get(g_ptr_array_index(authorizations, 0), "status", &after, NULL);
		g_object_get(g_ptr_array_index(events, 0), "result", &event_result, NULL);
		g_assert_cmpstr(after, ==, "active");
		g_assert_cmpstr(event_result, ==, "processed");
		g_assert_cmpint(venture_entity_get_version(g_ptr_array_index(authorizations, 0)), ==, version);
	}
	g_assert_false(venture_fiber_hold_busy(key));
	g_assert_cmpuint(venture_fiber_hold_waiting(key), ==, 0);
	slow_call_clear(&hosted);
	venture_web_server_stop(server);
	venture_test_remove_tree(state_dir);
}

static void
test_hosted_saved_card(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GObject) transport = g_object_new(fake_transport_get_type(), NULL);
	g_autoptr(VentureStripeService) provider = NULL;
	g_autoptr(GPtrArray) invoices = NULL, authorizations = NULL, attempts = NULL;
	g_autoptr(VentureAccessScope) scope = NULL;
	g_autoptr(JsonNode) enrolled = NULL, setup = NULL, charged = NULL, repeated = NULL, paid = NULL;
	g_autofree gchar *secret = NULL;
	gint64 business, invoice;
	business = hosted_enrolled(f, transport, &provider, &secret, &scope, &enrolled);
	setup = venture_lightsite_billing_setup(f->context, f->organization_id, business, &error);
	g_assert_no_error(error); g_assert_nonnull(setup);
	g_assert_cmpstr(json_object_get_string_member(json_node_get_object(setup), "state"), ==, "awaiting_card");
	g_assert_true(g_str_has_prefix(json_object_get_string_member(json_node_get_object(setup), "url"), "https://checkout.stripe.com/"));
	/* Inspect service-owned records under maintenance, as the hosted API does. */
	{
		g_autoptr(VentureAccessScope) internal = venture_access_policy_enter(venture_database_get_access_policy(f->database), NULL);
		invoices = rows(f, "invoice"); authorizations = rows(f, "stripe_authorization");
		g_assert_cmpuint(invoices->len, ==, 0); g_assert_cmpuint(authorizations->len, ==, 1);
		if (data && !g_strcmp0(data, "setup-intent-first")) {
			hosted_setup_intent_first(f, provider, g_ptr_array_index(authorizations, 0));
		} else if (!data || g_strcmp0(data, "confirm-on-return")) {
			g_assert_true(venture_stripe_service_verify_authorization(provider, venture_entity_get_id(g_ptr_array_index(authorizations, 0)), NULL, &error));
			g_assert_no_error(error);
		}
	}
	if (data && !g_strcmp0(data, "confirm-on-return")) {
		/* The owner is back from the hosted page before Stripe's callback
		 * has been handled. The answer comes from the provider's own
		 * record of the Setup, not from whether the webhook got here
		 * first: an unfinished Setup still waits for the card... */
		((FakeTransport *)transport)->setup_open = TRUE;
		g_clear_pointer(&setup, json_node_unref);
		setup = venture_lightsite_billing_setup(f->context, f->organization_id, business, &error);
		g_assert_no_error(error);
		g_assert_cmpstr(json_object_get_string_member(json_node_get_object(setup), "state"), ==, "awaiting_card");
		((FakeTransport *)transport)->setup_open = FALSE;
		/* ...and a finished one is a saved card, with no callback at all. */
	}
	g_clear_pointer(&setup, json_node_unref);
	setup = venture_lightsite_billing_setup(f->context, f->organization_id, business, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(json_object_get_string_member(json_node_get_object(setup), "state"), ==, "card_ready");
	assert_hosted_notice(f, business, "card_saved");
	if (data && !g_strcmp0(data, "change-card-retire")) {
		hosted_retire_dying_page(f, provider, (FakeTransport *)transport, business);
		return;
	}
	if (data && g_str_has_prefix(data, "change-card")) {
		hosted_change_card(f, provider, (FakeTransport *)transport, business, !g_strcmp0(data, "change-card-return"));
		return;
	}
	gboolean expired = data && !g_strcmp0(data, "expired");
	if (expired) {
		/* A saved card is not consent to charge before go-live. On day 31,
		 * past expires_at, the sweep, the provider collector and the
		 * unpublished first charge issue nothing and call the provider
		 * for nothing; publishing then activates, invoices and collects. */
		g_autoptr(JsonNode) waiting = venture_lightsite_billing_first_charge(f->context, f->organization_id, business, FALSE, &error);
		g_autoptr(JsonNode) late = NULL;
		g_autoptr(GDateTime) now = venture_time_now(), enrolled_at = g_date_time_add_days(now, -31), end = g_date_time_add_days(enrolled_at, 30);
		g_autofree gchar *start = venture_time_to_string(enrolled_at), *date = venture_time_to_string(end), *receipt = NULL, *sql = NULL;
		g_autoptr(VentureAccessScope) internal = NULL;
		g_autoptr(VentureEntity) sweep = record_new(f, "billing_request");
		guint calls;
		g_assert_no_error(error);
		internal = venture_access_policy_enter(venture_database_get_access_policy(f->database), NULL);
		g_assert_cmpstr(json_object_get_string_member(json_node_get_object(waiting), "state"), ==, "building");
		g_assert_cmpint(json_object_get_int_member(json_node_get_object(waiting), "invoice_id"), ==, 0);
		json_object_set_string_member(json_node_get_object(enrolled), "enrolled_at", start);
		json_object_set_string_member(json_node_get_object(enrolled), "expires_at", date);
		receipt = venture_json_to_string(enrolled, FALSE);
		sql = g_strdup_printf("UPDATE lightsite_billing_receipts SET result='%s' WHERE business_id=%" G_GINT64_FORMAT " AND outcome='enroll'", receipt, business);
		g_assert_true(venture_database_execute(f->database, sql, NULL, &error)); g_assert_no_error(error);
		g_clear_pointer(&sql, g_free);
		sql = g_strdup_printf("UPDATE customer_subscriptions SET current_period_start='%s',current_period_end='%s',trial_end='%s',billing_anchor='%s',last_event_at='%s' WHERE id=%" G_GINT64_FORMAT,
			start, date, date, date, start, json_object_get_int_member(json_node_get_object(enrolled), "subscription_id"));
		g_assert_true(venture_database_execute(f->database, sql, NULL, &error)); g_assert_no_error(error);
		calls = ((FakeTransport *)transport)->calls;
		g_object_set(sweep, "action", "renew-sweep", "at", now, NULL); save(f, sweep);
		g_assert_cmpint(venture_stripe_service_collect_due(provider, now, 10, NULL, &error), >=, 0); g_assert_no_error(error);
		/* The hosted operation runs as the service token, as the API does. */
		g_clear_object(&internal);
		late = venture_lightsite_billing_first_charge(f->context, f->organization_id, business, FALSE, &error);
		g_assert_no_error(error);
		g_assert_cmpstr(json_object_get_string_member(json_node_get_object(late), "state"), ==, "expired");
		g_assert_cmpint(json_object_get_int_member(json_node_get_object(late), "invoice_id"), ==, 0);
		internal = venture_access_policy_enter(venture_database_get_access_policy(f->database), NULL);
		g_clear_pointer(&invoices, g_ptr_array_unref); invoices = rows(f, "invoice");
		g_assert_cmpuint(invoices->len, ==, 0);
		g_assert_cmpuint(((FakeTransport *)transport)->calls, ==, calls);
		g_assert_cmpuint(((FakeTransport *)transport)->payment_calls, ==, 0);
		g_test_message("Day 31 unpublished with a saved card: zero invoices, zero provider requests, state expired");
		g_clear_object(&internal);
	}
	if (data && !g_strcmp0(data, "concurrent")) {
		/* Publication and the first charge for one business at once:
		 * one invoice, one collection, one charge at Stripe. */
		SlowCall publish = { 0 }, first = { 0 };
		g_autoptr(JsonParser) parser = json_parser_new();
		g_autofree gchar *key = lightsite_hold_key(f, business);
		gint refused = g_atomic_int_get(&((FakeTransport *)transport)->keys_refused);
		hosted_race(f, (FakeTransport *)transport, business, secret,
			"/api/v1/lightsite/billing/publish", "/api/v1/lightsite/billing/first-charge", &publish, &first, key);
		g_test_message("Idempotency keys refused while in flight: %d",
			g_atomic_int_get(&((FakeTransport *)transport)->keys_refused) - refused);
		g_assert_cmpuint(publish.status, ==, 200);
		g_assert_cmpuint(first.status, ==, 200);
		/* The second waited for the first: it sent no key the first
		 * still had in flight. */
		g_assert_cmpint(g_atomic_int_get(&((FakeTransport *)transport)->keys_refused), ==, refused);
		g_assert_true(json_parser_load_from_data(parser, publish.reply, -1, &error)); g_assert_no_error(error);
		charged = json_node_copy(json_parser_get_root(parser));
		g_assert_cmpuint(((FakeTransport *)transport)->payment_calls, ==, 1);
		{
			g_autoptr(VentureAccessScope) internal = venture_access_policy_enter(venture_database_get_access_policy(f->database), NULL);
			g_autoptr(GPtrArray) exceptions = rows(f, "processor_exception");
			guint i;
			for (i = 0; i < exceptions->len; i++) {
				gboolean resolved = FALSE;
				g_object_get(g_ptr_array_index(exceptions, i), "resolved", &resolved, NULL);
				g_assert_true(resolved);
			}
		}
		slow_call_clear(&publish);
		slow_call_clear(&first);
	}
	else
		charged = venture_lightsite_billing_first_charge(f->context, f->organization_id, business, TRUE, &error);
	g_assert_no_error(error); g_assert_nonnull(charged);
	invoice = json_object_get_int_member(json_node_get_object(charged), "invoice_id"); g_assert_cmpint(invoice, >, 0);
	if (expired) {
		g_autoptr(VentureAccessScope) internal = venture_access_policy_enter(venture_database_get_access_policy(f->database), NULL);
		g_autoptr(VentureEntity) sub = venture_database_get(f->database, VENTURE_TYPE_CUSTOMER_SUBSCRIPTION,
			json_object_get_int_member(json_node_get_object(enrolled), "subscription_id"), &error);
		gint state = -1;
		g_assert_no_error(error); g_object_get(sub, "status", &state, NULL);
		g_assert_cmpint(state, ==, 1);
		g_test_message("Published after the window: activated, one invoice, collection started");
	}
	repeated = venture_lightsite_billing_first_charge(f->context, f->organization_id, business, TRUE, &error);
	g_assert_no_error(error);
	g_assert_cmpint(json_object_get_int_member(json_node_get_object(repeated), "invoice_id"), ==, invoice);
	{
		g_autoptr(VentureAccessScope) internal = venture_access_policy_enter(venture_database_get_access_policy(f->database), NULL);
		g_clear_pointer(&invoices, g_ptr_array_unref); invoices = rows(f, "invoice"); attempts = rows(f, "stripe_checkout");
		g_assert_cmpuint(invoices->len, ==, 1); g_assert_cmpuint(attempts->len, ==, 1);
		g_assert_true(automatic_fixture_event(provider, (FakeTransport *)transport, "evt_hosted_paid", TRUE, &error)); g_assert_no_error(error);
	}
	paid = venture_lightsite_billing_first_charge(f->context, f->organization_id, business, TRUE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(json_object_get_string_member(json_node_get_object(paid), "state"), ==, "paid");
	assert_hosted_notice(f, business, "receipt");
	{
		g_autoptr(VentureAccessScope) internal = venture_access_policy_enter(venture_database_get_access_policy(f->database), NULL);
		g_autoptr(VentureEntity) retained = venture_database_get(f->database, VENTURE_TYPE_STRIPE_AUTHORIZATION, venture_entity_get_id(g_ptr_array_index(authorizations, 0)), &error);
		g_assert_no_error(error);
		g_object_set(retained, "enabled", FALSE, "status", "revoked", NULL);
		g_assert_true(venture_stripe_save_owned(f->database, retained, NULL, &error)); g_assert_no_error(error);
	}
	assert_hosted_notice(f, business, "card_saved");
	if (data && g_str_has_prefix(data, "money-back")) {
		money_back_after_payment(f, (FakeTransport *)transport, business, data);
		return;
	}
	if (data && (!g_strcmp0(data, "concurrent") || !g_strcmp0(data, "refund-held"))) {
		/* Money back asked for twice at once: one refund at Stripe, booked once. */
		hosted_money_back_race(f, (FakeTransport *)transport, business, secret, !g_strcmp0(data, "refund-held"));
		return;
	}

	g_test_message("Hosted enrollment + verified Setup: zero invoices; publish replay: one invoice and one collection; signed fixture settlement: paid");
}

/* A Stripe call that does not answer delays its own request and nothing
 * else: a health check sent while the card page is held on the provider is
 * answered, and the card page is answered once Stripe is. With "fails",
 * Stripe's held answer is a deadline, and only the card page says so. */
static void
test_hosted_slow_provider(Fixture *f, gconstpointer data)
{
	g_autoptr(GObject) transport = g_object_new(fake_transport_get_type(), NULL);
	g_autoptr(VentureStripeService) provider = NULL;
	g_autoptr(VentureAccessScope) scope = NULL;
	g_autoptr(JsonNode) enrolled = NULL;
	g_autoptr(VentureWebServer) server = NULL;
	g_autofree gchar *secret = NULL, *state_dir = NULL, *body = NULL, *auth = NULL;
	SlowCall card = { 0 }, health = { 0 };
	FakeTransport *fake = (FakeTransport *)transport;
	gboolean fails = data && !g_strcmp0(data, "fails");
	gint64 business = hosted_enrolled(f, transport, &provider, &secret, &scope, &enrolled);
	g_clear_object(&scope);
	g_object_set(f->config, "lightsite-billing-organization-id", f->organization_id, NULL);
	server = start_server(f, &state_dir);
	body = g_strdup_printf("{\"organization_id\":%" G_GINT64_FORMAT "}", business);
	auth = g_strconcat("Bearer ", secret, NULL);
	card.body = body; card.content_type = "application/json"; card.auth = auth; card.host = "example.test";
	health.host = "example.test";
	fake_hold(fake, 1);
	fake->hold_times_out = fails;
	slow_call_start(&card, server, "/api/v1/lightsite/billing/setup");
	fake_wait_held(fake, 1);
	slow_call_start(&health, server, "/api/v1/health");
	slow_call_finish(&health);
	g_assert_cmpuint(health.status, ==, 200);
	g_assert_false(g_atomic_int_get(&card.done));
	/* Released: the held call answers (or times out); the rest pass. */
	fake_release(fake, 0);
	slow_call_finish(&card);
	g_test_message("Card page held on Stripe: health answered %u meanwhile; card page then %u", health.status, card.status);
	if (fails) g_assert_cmpuint(card.status, >=, 500);
	else g_assert_cmpuint(card.status, ==, 200);
	fake_release_all(fake);
	slow_call_clear(&card);
	slow_call_clear(&health);
	venture_web_server_stop(server);
	venture_test_remove_tree(state_dir);
}

/* Two card pages waiting on Stripe at once are each answered when their
 * own answer arrives. The first to wait is answered while the second is
 * still held: in a nested main loop it would have had to wait for the
 * second, since a nested wait ends only after every wait begun inside it. */
static void
test_hosted_slow_provider_order(Fixture *f, gconstpointer data)
{
	g_autoptr(GObject) transport = g_object_new(fake_transport_get_type(), NULL);
	g_autoptr(VentureStripeService) provider = NULL;
	g_autoptr(VentureAccessScope) scope = NULL;
	g_autoptr(JsonNode) enrolled = NULL;
	g_autoptr(VentureWebServer) server = NULL;
	g_autofree gchar *secret = NULL, *state_dir = NULL, *body = NULL, *auth = NULL;
	g_autoptr(JsonNode) second = NULL, second_enrolled = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *second_body = NULL;
	SlowCall first = { 0 }, later = { 0 };
	FakeTransport *fake = (FakeTransport *)transport;
	gboolean created = FALSE;
	gint64 business = hosted_enrolled(f, transport, &provider, &secret, &scope, &enrolled), other;
	(void)data;
	/* Two businesses, so neither request waits on the other's records. */
	second = venture_tenant_service_lightsite_signup(venture_tenant_service_get(f->database), "hosted-second",
		"second@example.test", "https://id.example.test", "second-owner", "Second business", "Sam", "Second", NULL, &created, &error);
	g_assert_no_error(error); g_assert_nonnull(second);
	other = json_object_get_int_member(json_node_get_object(second), "organization_id");
	second_enrolled = venture_lightsite_billing_enroll(f->database, f->organization_id, other,
		json_object_get_int_member(json_node_get_object(enrolled), "plan_price_id"), &created, &error);
	g_assert_no_error(error); g_assert_true(created);
	g_clear_object(&scope);
	g_object_set(f->config, "lightsite-billing-organization-id", f->organization_id, NULL);
	server = start_server(f, &state_dir);
	body = g_strdup_printf("{\"organization_id\":%" G_GINT64_FORMAT "}", business);
	second_body = g_strdup_printf("{\"organization_id\":%" G_GINT64_FORMAT "}", other);
	auth = g_strconcat("Bearer ", secret, NULL);
	first.body = body; later.body = second_body; later.content_type = first.content_type = "application/json";
	later.auth = first.auth = auth; later.host = first.host = "example.test";
	fake->distinct_customers = TRUE;
	/* The first Stripe call of each page is held: ticket 0 is the first
	 * page's, because the second is sent only once it is held. */
	fake_hold(fake, 2);
	slow_call_start(&first, server, "/api/v1/lightsite/billing/setup");
	fake_wait_held(fake, 1);
	slow_call_start(&later, server, "/api/v1/lightsite/billing/setup");
	fake_wait_held(fake, 2);
	fake_release(fake, 0);
	slow_call_finish(&first);
	g_test_message("First page answered %u while the second was still held on Stripe", first.status);
	g_assert_cmpuint(first.status, ==, 200);
	g_assert_false(g_atomic_int_get(&later.done));
	fake_release(fake, 1);
	slow_call_finish(&later);
	g_assert_cmpuint(later.status, ==, 200);
	fake_release_all(fake);
	slow_call_clear(&first);
	slow_call_clear(&later);
	venture_web_server_stop(server);
	venture_test_remove_tree(state_dir);
}
