/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * Connect with Stripe over HTTP. Included after venture-stripe-web.inc,
 * whose transport it uses (stripe_connect_transport()).
 *
 *   GET  /api/v1/organizations/:organization_id/stripe/connect   the state
 *   POST /api/v1/organizations/:organization_id/stripe/connect   account + link
 *   POST /webhooks/stripe/connect                                 platform events
 *
 * The two API routes act as the calling person: only an owner or admin of
 * the business passes (the same check as the Stripe settings page). With
 * the Stripe module off, GET still answers {"state":"not_connected"}: no
 * payment processor is a state a caller shows, not an error.
 */

static const gchar *
stripe_connect_member(JsonObject *object, const gchar *name)
{
	JsonNode *node = json_object_get_member(object, name);
	return node && JSON_NODE_HOLDS_VALUE(node) && json_node_get_value_type(node) == G_TYPE_STRING ?
		json_node_get_string(node) : NULL;
}

static HtmxResponse *
venture_web_stripe_connect(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
	VentureWebServer *self = user_data;
	VentureDatabase *database = venture_context_get_database(self->context);
	g_autoptr(VentureAuthPrincipal) principal = NULL;
	g_autoptr(VentureAccessScope) scope = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(JsonNode) result = NULL;
	g_autoptr(GError) error = NULL;
	GBytes *body = htmx_request_get_body_bytes(request);
	gsize length = 0;
	const gchar *bytes = body ? g_bytes_get_data(body, &length) : NULL;
	gint64 organization_id = 0;
	gboolean enabled;
	VentureActor actor;
	HtmxResponse *response = venture_web_api_require(self, request, VENTURE_USER_ROLE_VIEWER);
	if (response) return response;
	enabled = venture_context_module_enabled(self->context, "stripe");
	/* With the module off, the state is still answered: not connected. */
	if (!enabled && htmx_request_get_method(request) != HTMX_METHOD_GET)
	{
		g_set_error_literal(&error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND, "Stripe module is disabled");
		return venture_web_error_response(error);
	}
	if (!g_ascii_string_to_signed(g_hash_table_lookup(params, "organization_id"), 10, 1, G_MAXINT64 - 1, &organization_id, NULL))
	{
		g_set_error_literal(&error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION, "A positive organization ID is required");
		return venture_web_error_response(error);
	}
	principal = venture_auth_authenticate(self->auth, request);
	venture_auth_to_actor(principal, &actor);
	scope = venture_access_policy_enter(venture_database_get_access_policy(database), principal);
	if (!enabled)
		result = venture_stripe_connect_status_off(database, organization_id, &error);
	else if (htmx_request_get_method(request) == HTMX_METHOD_GET)
		result = venture_stripe_connect_status(database, organization_id, stripe_connect_transport(self), &actor, &error);
	else
	{
		JsonNode *root;
		JsonObject *object;
		const gchar *return_url, *refresh_url, *success_url, *cancel_url;
		VentureStripeConnectPrefill prefill = { NULL, NULL, NULL, NULL };
		JsonNode *given;
		guint size = 4;
		/* An escaped NUL would silently cut a URL once it is a C string. */
		if (!bytes || !length || length > 4096 || memchr(bytes, '\0', length) ||
			g_strstr_len(bytes, (gssize)length, "\\u0000") || !json_parser_load_from_data(parser, bytes, (gssize)length, NULL))
			goto malformed;
		root = json_parser_get_root(parser);
		if (!root || !JSON_NODE_HOLDS_OBJECT(root)) goto malformed;
		object = json_node_get_object(root);
		return_url = stripe_connect_member(object, "return_url");
		refresh_url = stripe_connect_member(object, "refresh_url");
		success_url = stripe_connect_member(object, "success_url");
		cancel_url = stripe_connect_member(object, "cancel_url");
		/* An optional prefill object of the four string fields, no other. */
		given = json_object_get_member(object, "prefill");
		if (given)
		{
			static const gchar *const names[] = { "business_url", "mcc", "product_description", "support_phone" };
			const gchar **slots[] = { &prefill.business_url, &prefill.mcc, &prefill.product_description, &prefill.support_phone };
			JsonObject *fields;
			guint i, found = 0;
			if (!JSON_NODE_HOLDS_OBJECT(given)) goto malformed;
			fields = json_node_get_object(given);
			for (i = 0; i < G_N_ELEMENTS(names); i++)
			{
				if (!json_object_has_member(fields, names[i])) continue;
				if (!(*slots[i] = stripe_connect_member(fields, names[i]))) goto malformed;
				found++;
			}
			if (found != json_object_get_size(fields)) goto malformed;
			size = 5;
		}
		if (json_object_get_size(object) != size || !return_url || !refresh_url || !success_url || !cancel_url)
			goto malformed;
		result = venture_stripe_connect_start_prefill(database, organization_id, return_url, refresh_url,
			success_url, cancel_url, &prefill, stripe_connect_transport(self), &actor, &error);
	}
	response = result ? venture_web_json_response(result, 200) : venture_web_error_response(error);
	htmx_response_add_header(response, "Cache-Control", "no-store");
	return response;
malformed:
	g_set_error_literal(&error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
		"Expected a JSON object of exactly return_url, refresh_url, success_url and cancel_url (HTTPS strings), "
		"and optionally prefill: an object of business_url, mcc, product_description and support_phone strings");
	return venture_web_error_response(error);
}

/* 200 when handled or ignored, 400 when refused, 503 when Stripe or
 * Connect is off on this installation: Stripe retries the last two. */
static HtmxResponse *
venture_web_stripe_connect_webhook(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
	VentureWebServer *self = user_data;
	g_autoptr(GError) error = NULL;
	HtmxResponse *response = htmx_response_new();
	GBytes *body = htmx_request_get_body_bytes(request);
	SoupMessageHeaders *headers = soup_server_message_get_request_headers(htmx_request_get_message(request));
	const gchar *signature = soup_message_headers_get_one(headers, "Stripe-Signature");
	(void)params;
	if (!venture_context_module_enabled(self->context, "stripe"))
	{
		htmx_response_set_status(response, 503);
		venture_web_stripe_webhook_refused(503, "Connect", "the Stripe module is disabled");
	}
	else if (!body)
	{
		htmx_response_set_status(response, 400);
		venture_web_stripe_webhook_refused(400, "Connect", "the request has no body");
	}
	else if (venture_stripe_connect_webhook(venture_context_get_database(self->context), body, signature,
		stripe_connect_transport(self), &error))
		htmx_response_set_status(response, 200);
	else
	{
		guint status = g_error_matches(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND) ||
			g_error_matches(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG) ? 503 : 400;
		htmx_response_set_status(response, status);
		venture_web_stripe_webhook_refused(status, "Connect", error ? error->message : "refused without a reason");
	}
	return response;
}

/* Both the state and the start ask Stripe (venture-web-later.inc). */
VENTURE_WEB_LATER_ROUTE(venture_web_stripe_connect_later, venture_web_stripe_connect)

/* Before /webhooks/stripe/:connection_id: the router takes the first match. */
static void
venture_stripe_connect_web_register(VentureWebServer *self)
{
	venture_web_server_add_classified_route(self, HTMX_METHOD_POST, "/webhooks/stripe/connect",
		VENTURE_DATA_CLASS_TENANT, VENTURE_HOSTED_ROUTE_NONE, venture_web_stripe_connect_webhook, self);
	venture_web_server_add_classified_route(self, HTMX_METHOD_GET, "/api/v1/organizations/:organization_id/stripe/connect",
		VENTURE_DATA_CLASS_TENANT, VENTURE_HOSTED_ROUTE_NONE, venture_web_stripe_connect_later, self);
	venture_web_server_add_classified_route(self, HTMX_METHOD_POST, "/api/v1/organizations/:organization_id/stripe/connect",
		VENTURE_DATA_CLASS_TENANT, VENTURE_HOSTED_ROUTE_NONE, venture_web_stripe_connect_later, self);
}
