/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * /api/v1/lightsite/billing: Lightsite binding a business to a plan and
 * reading what it owes. Included after venture-web-account-identity.inc,
 * whose boundary diagnostic and no-store header every answer shares. Like
 * the sign-up, only a bearer token reaches the service, which judges the
 * trusted-service authority; a browser session is no service credential.
 */

static HtmxResponse *
lightsite_billing_finish(HtmxResponse *response)
{
	return account_request_finish(response, "Hosted billing");
}

static gint64
lightsite_billing_organization(VentureWebServer *self)
{
	gint64 id = 0, legacy = 0;
	/* hosted.billing_organization_id; the lightsite.* spelling (VENTURE
	 * #700) is read only when the generic one is unset. */
	g_object_get(venture_context_get_config(self->context), "hosted-billing-organization-id", &id,
		"lightsite-billing-organization-id", &legacy, NULL);
	return id > 0 ? id : legacy;
}

/* NULL to proceed, with @principal set; otherwise the refusal. */
static HtmxResponse *
lightsite_billing_gate(VentureWebServer *self, HtmxRequest *request, VentureAuthPrincipal **principal)
{
	g_autoptr(GError) error = NULL;
	HtmxResponse *response = venture_web_api_require(self, request, VENTURE_USER_ROLE_VIEWER);
	if (response) return response;
	*principal = venture_auth_authenticate(self->auth, request);
	if ((*principal)->token_id <= 0) {
		g_set_error_literal(&error, VENTURE_ERROR, VENTURE_ERROR_UNAUTHENTICATED, "A service bearer token is required");
		return venture_web_error_response(error);
	}
	return NULL;
}

/* POST /api/v1/lightsite/billing/subscriptions. A closed object of exactly
 * organization_id (an integer), plan_code and idempotency_key (strings),
 * at most 4096 bytes. */
static HtmxResponse *
venture_web_lightsite_billing_subscribe(HtmxRequest *request, GHashTable *params, gpointer data)
{
	VentureWebServer *self = data;
	VentureDatabase *database = venture_context_get_database(self->context);
	g_autoptr(VentureAuthPrincipal) principal = NULL;
	g_autoptr(VentureAccessScope) scope = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(JsonNode) result = NULL;
	GBytes *body = htmx_request_get_body_bytes(request);
	const gchar *bytes = NULL, *plan_code, *key;
	JsonObject *object;
	JsonNode *root, *organization, *plan, *idempotency;
	gsize length = 0;
	gboolean created = FALSE;
	HtmxResponse *response = lightsite_billing_gate(self, request, &principal);
	(void)params;
	if (response) return lightsite_billing_finish(response);
	if (body) bytes = g_bytes_get_data(body, &length);
	if (length > 4096) {
		g_set_error_literal(&error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION, "Billing body exceeds 4096 bytes");
		response = venture_web_error_response(error);
		htmx_response_set_status(response, 413);
		return lightsite_billing_finish(response);
	}
	/* An escaped NUL would silently truncate a member once it is a C string. */
	if (!bytes || !length || memchr(bytes, '\0', length) || g_strstr_len(bytes, (gssize)length, "\\u0000") ||
	    !json_parser_load_from_data(parser, bytes, (gssize)length, NULL)) goto malformed;
	root = json_parser_get_root(parser);
	if (!root || !JSON_NODE_HOLDS_OBJECT(root)) goto malformed;
	object = json_node_get_object(root);
	organization = json_object_get_member(object, "organization_id");
	plan = json_object_get_member(object, "plan_code");
	idempotency = json_object_get_member(object, "idempotency_key");
	if (json_object_get_size(object) != 3 ||
	    !organization || !JSON_NODE_HOLDS_VALUE(organization) || json_node_get_value_type(organization) != G_TYPE_INT64 ||
	    !plan || !JSON_NODE_HOLDS_VALUE(plan) || json_node_get_value_type(plan) != G_TYPE_STRING ||
	    !idempotency || !JSON_NODE_HOLDS_VALUE(idempotency) || json_node_get_value_type(idempotency) != G_TYPE_STRING)
		goto malformed;
	/* JSON-GLib clamps an integer too large for 64 bits to the maximum:
	 * that is not the ID the caller sent, so it is not answered as one. */
	if (json_node_get_int(organization) == G_MAXINT64 || json_node_get_int(organization) == G_MININT64)
		goto malformed;
	plan_code = json_node_get_string(plan);
	key = json_node_get_string(idempotency);
	scope = venture_access_policy_enter(venture_database_get_access_policy(database), principal);
	result = venture_lightsite_billing_subscribe(database, lightsite_billing_organization(self),
		json_node_get_int(organization), plan_code, key, &created, &error);
	return lightsite_billing_finish(result ? venture_web_json_response(result, created ? 201 : 200) : venture_web_error_response(error));
malformed:
	g_set_error_literal(&error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
		"Expected a JSON object of exactly organization_id (integer), plan_code and idempotency_key (strings)");
	return lightsite_billing_finish(venture_web_error_response(error));
}

/* GET /api/v1/lightsite/billing/:organization_id */
static HtmxResponse *
venture_web_lightsite_billing_view(HtmxRequest *request, GHashTable *params, gpointer data)
{
	VentureWebServer *self = data;
	VentureDatabase *database = venture_context_get_database(self->context);
	g_autoptr(VentureAuthPrincipal) principal = NULL;
	g_autoptr(VentureAccessScope) scope = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) result = NULL;
	gint64 id = 0;
	HtmxResponse *response = lightsite_billing_gate(self, request, &principal);
	if (response) return lightsite_billing_finish(response);
	if (!g_ascii_string_to_signed(g_hash_table_lookup(params, "organization_id"), 10, 1, G_MAXINT64, &id, NULL)) {
		g_set_error_literal(&error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION, "A positive organization ID is required");
		return lightsite_billing_finish(venture_web_error_response(error));
	}
	scope = venture_access_policy_enter(venture_database_get_access_policy(database), principal);
	if (g_str_has_suffix(htmx_request_get_path(request), "/notifications"))
		result = venture_lightsite_billing_notifications(database, lightsite_billing_organization(self), id, &error);
	else
	if (g_str_has_suffix(htmx_request_get_path(request), "/made-back"))
		result = venture_lightsite_billing_made_back(database, lightsite_billing_organization(self), id, NULL, &error);
	else result = venture_lightsite_billing_view(database, lightsite_billing_organization(self), id, &error);
	return lightsite_billing_finish(result ? venture_web_json_response(result, 200) : venture_web_error_response(error));
}

/* GET /api/v1/lightsite/billing: the staff overview. */
static HtmxResponse *
venture_web_lightsite_billing_overview(HtmxRequest *request, GHashTable *params, gpointer data)
{
	VentureWebServer *self = data;
	VentureDatabase *database = venture_context_get_database(self->context);
	g_autoptr(VentureAuthPrincipal) principal = NULL;
	g_autoptr(VentureAccessScope) scope = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) result = NULL;
	HtmxResponse *response = lightsite_billing_gate(self, request, &principal);
	(void)params;
	if (response) return lightsite_billing_finish(response);
	scope = venture_access_policy_enter(venture_database_get_access_policy(database), principal);
	result = venture_lightsite_billing_overview(database, lightsite_billing_organization(self), &error);
	return lightsite_billing_finish(result ? venture_web_json_response(result, 200) : venture_web_error_response(error));
}

static HtmxResponse *
venture_web_lightsite_billing_enroll(HtmxRequest *request, GHashTable *params, gpointer data)
{
	VentureWebServer *self = data;
	VentureDatabase *db = venture_context_get_database(self->context);
	g_autoptr(VentureAuthPrincipal) principal = NULL;
	g_autoptr(VentureAccessScope) scope = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(JsonNode) result = NULL;
	g_autoptr(GError) error = NULL;
	GBytes *body = htmx_request_get_body_bytes(request);
	gsize length = 0;
	const gchar *bytes = body ? g_bytes_get_data(body, &length) : NULL;
	JsonNode *root, *business, *price, *payment_path, *shares;
	JsonObject *object;
	gboolean created = FALSE;
	HtmxResponse *response = lightsite_billing_gate(self, request, &principal);
	(void)params;
	if (response) return lightsite_billing_finish(response);
	if (!bytes || !length || length > 4096 || memchr(bytes, '\0', length) ||
		g_strstr_len(bytes, length, "\\u0000") ||
		!json_parser_load_from_data(parser, bytes, length, NULL)) goto malformed;
	root = json_parser_get_root(parser);
	if (!root || !JSON_NODE_HOLDS_OBJECT(root)) goto malformed;
	object = json_node_get_object(root);
	business = json_object_get_member(object, "organization_id");
	price = json_object_get_member(object, "plan_price_id");
	payment_path = json_object_get_member(object, "payment_path");
	shares = json_object_get_member(object, "shares");
	if (shares && (!payment_path || !JSON_NODE_HOLDS_ARRAY(shares))) goto malformed;
	if (g_str_has_suffix(htmx_request_get_path(request), "/prepay")) {
		if (!payment_path || !JSON_NODE_HOLDS_VALUE(payment_path) ||
			json_node_get_value_type(payment_path) != G_TYPE_STRING) goto malformed;
	} else if (payment_path) goto malformed;
	if (json_object_get_size(object) != (payment_path ? 3u : 2u) + (shares ? 1u : 0u) || !business || !price ||
		!JSON_NODE_HOLDS_VALUE(business) || json_node_get_value_type(business) != G_TYPE_INT64 ||
		!JSON_NODE_HOLDS_VALUE(price) || json_node_get_value_type(price) != G_TYPE_INT64 ||
		json_node_get_int(business) <= 0 || json_node_get_int(business) == G_MAXINT64 ||
		json_node_get_int(price) <= 0 || json_node_get_int(price) == G_MAXINT64) goto malformed;
	scope = venture_access_policy_enter(venture_database_get_access_policy(db), principal);
	if (payment_path) result = venture_lightsite_billing_prepay(db, lightsite_billing_organization(self),
		json_node_get_int(business), json_node_get_int(price), json_node_get_string(payment_path), shares ? json_node_get_array(shares) : NULL, &created, &error);
	else result = venture_lightsite_billing_enroll(db, lightsite_billing_organization(self),
		json_node_get_int(business), json_node_get_int(price), &created, &error);
	return lightsite_billing_finish(result ? venture_web_json_response(result, created ? 201 : 200) : venture_web_error_response(error));
malformed:
	g_set_error_literal(&error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
		"Expected organization_id and plan_price_id as positive integers");
	return lightsite_billing_finish(venture_web_error_response(error));
}

static HtmxResponse *
venture_web_lightsite_billing_transition(HtmxRequest *request, GHashTable *params, gpointer data)
{
	VentureWebServer *self = data;
	VentureDatabase *db = venture_context_get_database(self->context);
	g_autoptr(VentureAuthPrincipal) principal = NULL;
	g_autoptr(VentureAccessScope) scope = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(JsonNode) result = NULL;
	g_autoptr(GError) error = NULL;
	GBytes *body = htmx_request_get_body_bytes(request);
	gsize length = 0;
	const gchar *bytes = body ? g_bytes_get_data(body, &length) : NULL;
	const gchar *path = htmx_request_get_path(request);
	JsonNode *root, *business, *published;
	JsonObject *object;
	g_autoptr(GDateTime) published_at = NULL;
	gboolean publish = g_str_has_suffix(path, "/publish");
	HtmxResponse *response = lightsite_billing_gate(self, request, &principal);
	(void)params;
	if (response) return lightsite_billing_finish(response);
	if (!bytes || !length || length > 4096 || memchr(bytes, '\0', length) ||
		g_strstr_len(bytes, length, "\\u0000") || !json_parser_load_from_data(parser, bytes, length, NULL)) goto malformed;
	root = json_parser_get_root(parser);
	if (!root || !JSON_NODE_HOLDS_OBJECT(root)) goto malformed;
	object = json_node_get_object(root);
	business = json_object_get_member(object, "organization_id");
	/* Publication alone may say when the site actually went live: a full
	 * ISO 8601 time with its offset, nothing looser. */
	published = publish ? json_object_get_member(object, "published_at") : NULL;
	if (published && (!JSON_NODE_HOLDS_VALUE(published) || json_node_get_value_type(published) != G_TYPE_STRING ||
		!(published_at = g_date_time_new_from_iso8601(json_node_get_string(published), NULL)))) goto malformed;
	if (json_object_get_size(object) != (published ? 2u : 1u) || !business || !JSON_NODE_HOLDS_VALUE(business) ||
		json_node_get_value_type(business) != G_TYPE_INT64 || json_node_get_int(business) <= 0 ||
		json_node_get_int(business) == G_MAXINT64) goto malformed;
	scope = venture_access_policy_enter(venture_database_get_access_policy(db), principal);
	if (g_str_has_suffix(path, "/money-back"))
		result = venture_lightsite_billing_money_back(self->context, lightsite_billing_organization(self), json_node_get_int(business), &error);
	else if (g_str_has_suffix(path, "/cancel"))
		result = venture_lightsite_billing_cancel(db, lightsite_billing_organization(self), json_node_get_int(business), &error);
	else if (g_str_has_suffix(path, "/change-card"))
		result = venture_lightsite_billing_change_card(self->context, lightsite_billing_organization(self), json_node_get_int(business), &error);
	else if (g_str_has_suffix(path, "/setup"))
		result = venture_lightsite_billing_setup(self->context, lightsite_billing_organization(self), json_node_get_int(business), &error);
	else if (publish)
		result = venture_lightsite_billing_publish(self->context, lightsite_billing_organization(self),
			json_node_get_int(business), published_at, &error);
	else result = venture_lightsite_billing_first_charge(self->context, lightsite_billing_organization(self),
		json_node_get_int(business), FALSE, &error);
	return lightsite_billing_finish(result ? venture_web_json_response(result, 200) : venture_web_error_response(error));
malformed:
	g_set_error_literal(&error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
		publish ? "Expected one positive organization_id and an optional published_at time" : "Expected exactly one positive organization_id");
	return lightsite_billing_finish(venture_web_error_response(error));
}

/* Setup, a card change, publication, the first charge and money back can
 * each wait on Stripe, so they are answered from the main loop and every
 * other request is served while they wait (venture-web-later.inc).
 * Cancel never calls Stripe and stays synchronous. */
VENTURE_WEB_LATER_ROUTE(venture_web_lightsite_billing_provider, venture_web_lightsite_billing_transition)

static HtmxResponse *
venture_web_lightsite_billing_guarantee(HtmxRequest *request, GHashTable *params, gpointer data)
{
	VentureWebServer *self = data;
	VentureDatabase *db = venture_context_get_database(self->context);
	g_autoptr(VentureAuthPrincipal) principal = NULL;
	g_autoptr(VentureAccessScope) scope = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(JsonNode) result = NULL;
	g_autoptr(VentureMoney) amount = NULL;
	g_autoptr(GError) error = NULL;
	GBytes *body = htmx_request_get_body_bytes(request);
	gsize length = 0;
	const gchar *bytes = body ? g_bytes_get_data(body, &length) : NULL;
	JsonNode *root, *business, *shortfall, *eligible, *measurement;
	JsonObject *object;
	HtmxResponse *response = lightsite_billing_gate(self, request, &principal);
	(void)params;
	if (response) return lightsite_billing_finish(response);
	if (!bytes || !length || length > 4096 || memchr(bytes, '\0', length) ||
		g_strstr_len(bytes, length, "\\u0000") || !json_parser_load_from_data(parser, bytes, length, NULL)) goto malformed;
	root = json_parser_get_root(parser);
	if (!root || !JSON_NODE_HOLDS_OBJECT(root)) goto malformed;
	object = json_node_get_object(root);
	business = json_object_get_member(object, "organization_id");
	shortfall = json_object_get_member(object, "shortfall");
	eligible = json_object_get_member(object, "eligible");
	measurement = json_object_get_member(object, "measurement");
#define HAS_TYPE(node, type) ((node) && JSON_NODE_HOLDS_VALUE(node) && json_node_get_value_type(node) == (type))
	if (json_object_get_size(object) != 4 || !HAS_TYPE(business, G_TYPE_INT64) ||
		!HAS_TYPE(shortfall, G_TYPE_STRING) || !HAS_TYPE(eligible, G_TYPE_BOOLEAN) ||
		!HAS_TYPE(measurement, G_TYPE_STRING) || json_node_get_int(business) <= 0 ||
		json_node_get_int(business) == G_MAXINT64) goto malformed;
#undef HAS_TYPE
	amount = venture_money_from_string(json_node_get_string(shortfall), NULL, &error);
	if (!amount) return lightsite_billing_finish(venture_web_error_response(error));
	scope = venture_access_policy_enter(venture_database_get_access_policy(db), principal);
	result = venture_lightsite_billing_guarantee(db, lightsite_billing_organization(self), json_node_get_int(business),
		amount, json_node_get_boolean(eligible), json_node_get_string(measurement), &error);
	return lightsite_billing_finish(result ? venture_web_json_response(result, 200) : venture_web_error_response(error));
malformed:
	g_set_error_literal(&error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
		"Expected organization_id, shortfall as exact money, eligible and measurement");
	return lightsite_billing_finish(venture_web_error_response(error));
}

/* POST /api/v1/lightsite/billing/switch-preview and /switch. The owner's
 * own credential (a session, their token or their provider token) or the
 * trusted service's token; the service judges which. A closed object of
 * organization_id and plan_price_id, and for /switch accepted: true. */
static HtmxResponse *
venture_web_lightsite_billing_switch(HtmxRequest *request, GHashTable *params, gpointer data)
{
	VentureWebServer *self = data;
	VentureDatabase *db = venture_context_get_database(self->context);
	g_autoptr(VentureAuthPrincipal) principal = NULL;
	g_autoptr(VentureAccessScope) scope = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(JsonNode) result = NULL;
	g_autoptr(GError) error = NULL;
	GBytes *body = htmx_request_get_body_bytes(request);
	gsize length = 0;
	const gchar *bytes = body ? g_bytes_get_data(body, &length) : NULL;
	gboolean confirm = g_str_has_suffix(htmx_request_get_path(request), "/switch");
	gboolean created = FALSE;
	JsonNode *root, *business, *price, *accepted;
	JsonObject *object;
	HtmxResponse *response = venture_web_api_require(self, request, VENTURE_USER_ROLE_VIEWER);
	(void)params;
	if (response) return lightsite_billing_finish(response);
	principal = venture_auth_authenticate(self->auth, request);
	if (!bytes || !length || length > 4096 || memchr(bytes, '\0', length) ||
		g_strstr_len(bytes, length, "\\u0000") || !json_parser_load_from_data(parser, bytes, length, NULL)) goto malformed;
	root = json_parser_get_root(parser);
	if (!root || !JSON_NODE_HOLDS_OBJECT(root)) goto malformed;
	object = json_node_get_object(root);
	business = json_object_get_member(object, "organization_id");
	price = json_object_get_member(object, "plan_price_id");
	accepted = json_object_get_member(object, "accepted");
	if (json_object_get_size(object) != (confirm ? 3u : 2u) || !business || !price ||
		!JSON_NODE_HOLDS_VALUE(business) || json_node_get_value_type(business) != G_TYPE_INT64 ||
		!JSON_NODE_HOLDS_VALUE(price) || json_node_get_value_type(price) != G_TYPE_INT64 ||
		json_node_get_int(business) <= 0 || json_node_get_int(business) == G_MAXINT64 ||
		json_node_get_int(price) <= 0 || json_node_get_int(price) == G_MAXINT64) goto malformed;
	/* A switch is agreed to, never implied: accepted must be literally true. */
	if (confirm && (!accepted || !JSON_NODE_HOLDS_VALUE(accepted) ||
		json_node_get_value_type(accepted) != G_TYPE_BOOLEAN || !json_node_get_boolean(accepted))) goto malformed;
	scope = venture_access_policy_enter(venture_database_get_access_policy(db), principal);
	result = venture_lightsite_billing_switch(db, lightsite_billing_organization(self), json_node_get_int(business),
		json_node_get_int(price), confirm, &created, &error);
	return lightsite_billing_finish(result ? venture_web_json_response(result, created ? 201 : 200) : venture_web_error_response(error));
malformed:
	g_set_error_literal(&error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION, confirm ?
		"Expected exactly organization_id and plan_price_id as positive integers and accepted: true" :
		"Expected exactly organization_id and plan_price_id as positive integers");
	return lightsite_billing_finish(venture_web_error_response(error));
}

static void
venture_lightsite_billing_web_register(HtmxRouter *router, VentureWebServer *self)
{
	(void)router;
	venture_web_server_add_classified_route(self, HTMX_METHOD_GET, "/api/v1/lightsite/billing/:organization_id/notifications",
		VENTURE_DATA_CLASS_TENANT, VENTURE_HOSTED_ROUTE_NONE, venture_web_lightsite_billing_view, self);
	venture_web_server_add_classified_route(self, HTMX_METHOD_POST, "/api/v1/lightsite/billing/cancel",
		VENTURE_DATA_CLASS_TENANT, VENTURE_HOSTED_ROUTE_NONE, venture_web_lightsite_billing_transition, self);
	venture_web_server_add_classified_route(self, HTMX_METHOD_POST, "/api/v1/lightsite/billing/money-back",
		VENTURE_DATA_CLASS_TENANT, VENTURE_HOSTED_ROUTE_NONE, venture_web_lightsite_billing_provider, self);
	venture_web_server_add_classified_route(self, HTMX_METHOD_POST, "/api/v1/lightsite/billing/prepay",
		VENTURE_DATA_CLASS_TENANT, VENTURE_HOSTED_ROUTE_NONE, venture_web_lightsite_billing_enroll, self);
	venture_web_server_add_classified_route(self, HTMX_METHOD_GET, "/api/v1/lightsite/billing/:organization_id/made-back",
		VENTURE_DATA_CLASS_TENANT, VENTURE_HOSTED_ROUTE_NONE, venture_web_lightsite_billing_view, self);
	venture_web_server_add_classified_route(self, HTMX_METHOD_POST, "/api/v1/lightsite/billing/guarantee",
		VENTURE_DATA_CLASS_TENANT, VENTURE_HOSTED_ROUTE_NONE, venture_web_lightsite_billing_guarantee, self);
	venture_web_server_add_classified_route(self, HTMX_METHOD_POST, "/api/v1/lightsite/billing/setup",
		VENTURE_DATA_CLASS_TENANT, VENTURE_HOSTED_ROUTE_NONE, venture_web_lightsite_billing_provider, self);
	venture_web_server_add_classified_route(self, HTMX_METHOD_POST, "/api/v1/lightsite/billing/change-card",
		VENTURE_DATA_CLASS_TENANT, VENTURE_HOSTED_ROUTE_NONE, venture_web_lightsite_billing_provider, self);
	venture_web_server_add_classified_route(self, HTMX_METHOD_POST, "/api/v1/lightsite/billing/publish",
		VENTURE_DATA_CLASS_TENANT, VENTURE_HOSTED_ROUTE_NONE, venture_web_lightsite_billing_provider, self);
	venture_web_server_add_classified_route(self, HTMX_METHOD_POST, "/api/v1/lightsite/billing/first-charge",
		VENTURE_DATA_CLASS_TENANT, VENTURE_HOSTED_ROUTE_NONE, venture_web_lightsite_billing_provider, self);
	venture_web_server_add_classified_route(self, HTMX_METHOD_POST, "/api/v1/lightsite/billing/switch-preview",
		VENTURE_DATA_CLASS_TENANT, VENTURE_HOSTED_ROUTE_NONE, venture_web_lightsite_billing_switch, self);
	venture_web_server_add_classified_route(self, HTMX_METHOD_POST, "/api/v1/lightsite/billing/switch",
		VENTURE_DATA_CLASS_TENANT, VENTURE_HOSTED_ROUTE_NONE, venture_web_lightsite_billing_switch, self);
	venture_web_server_add_classified_route(self, HTMX_METHOD_POST, "/api/v1/lightsite/billing/enroll",
		VENTURE_DATA_CLASS_TENANT, VENTURE_HOSTED_ROUTE_NONE, venture_web_lightsite_billing_enroll, self);
	venture_web_server_add_classified_route(self, HTMX_METHOD_POST, "/api/v1/lightsite/billing/subscriptions",
		VENTURE_DATA_CLASS_TENANT, VENTURE_HOSTED_ROUTE_NONE, venture_web_lightsite_billing_subscribe, self);
	venture_web_server_add_classified_route(self, HTMX_METHOD_GET, "/api/v1/lightsite/billing/:organization_id",
		VENTURE_DATA_CLASS_TENANT, VENTURE_HOSTED_ROUTE_NONE, venture_web_lightsite_billing_view, self);
	venture_web_server_add_classified_route(self, HTMX_METHOD_GET, "/api/v1/lightsite/billing",
		VENTURE_DATA_CLASS_TENANT, VENTURE_HOSTED_ROUTE_NONE, venture_web_lightsite_billing_overview, self);
}
