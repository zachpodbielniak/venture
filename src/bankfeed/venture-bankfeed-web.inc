/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * POST /bankfeed/:id/sync and /api/v1/bankfeed/:id/sync. Answered from a
 * fiber (bankfeed_sync() below): the provider's answer is waited for by
 * yielding, and the server goes on meanwhile. It once waited in a nested
 * run of the default main context, which kept the read workers' gate shut
 * and held every request beneath it for as long as the bank took (ticket
 * #98).
 */
static HtmxResponse *
bankfeed_sync_perform(HtmxRequest *request, GHashTable *params, gpointer data)
{
	VentureWebServer *self = data;
	g_autoptr(VentureAuthPrincipal) principal = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) body = NULL;
	g_autoptr(JsonNode) node = json_node_new(JSON_NODE_OBJECT);
	g_autoptr(JsonObject) object = json_object_new();
	g_autoptr(GDateTime) from = NULL, to = NULL;
	VentureBankFeedService *service;
	VentureActor actor;
	gint imported;
	const gchar *id = g_hash_table_lookup(params, "id");
	HtmxResponse *gate = venture_web_api_require(self, request, VENTURE_USER_ROLE_EDITOR);
	if (gate != NULL) return gate;
	gate = venture_web_require_module_api(self, "bankfeed");
	if (gate != NULL) return gate;
	service = venture_context_get_bankfeed_service(self->context);
	if (service == NULL)
	{
		g_set_error_literal(&error, VENTURE_ERROR, VENTURE_ERROR_CONFIG, "Bank feed module is disabled (bankfeed.enabled)");
		return venture_web_error_response(error);
	}
	{
		g_autoptr(VentureEntity) connection = venture_database_get(venture_context_get_database(self->context),
			VENTURE_TYPE_BANK_CONNECTION, id != NULL ? g_ascii_strtoll(id, NULL, 10) : 0, &error);
		if (connection == NULL)
			return venture_web_error_response(error);
		if (venture_entity_get_organization_id(connection) != venture_web_active_organization(self, request))
		{
			g_set_error_literal(&error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND, "Bank connection is not in the active organization");
			return venture_web_error_response(error);
		}
	}
	principal = venture_auth_authenticate(self->auth, request);
	venture_auth_to_actor(principal, &actor);
	body = htmx_request_get_json(request, NULL);
	if (body != NULL && JSON_NODE_HOLDS_OBJECT(body))
	{
		const gchar *start = venture_json_object_get_string(json_node_get_object(body), "period_start", NULL);
		const gchar *end = venture_json_object_get_string(json_node_get_object(body), "period_end", NULL);
		if (start != NULL)
		{
			g_autofree gchar *iso = strlen(start) == 10 ? g_strconcat(start, "T00:00:00Z", NULL) : g_strdup(start);
			from = g_date_time_new_from_iso8601(iso, NULL);
		}
		if (end != NULL)
		{
			g_autofree gchar *iso = strlen(end) == 10 ? g_strconcat(end, "T00:00:00Z", NULL) : g_strdup(end);
			to = g_date_time_new_from_iso8601(iso, NULL);
		}
	}
	imported = venture_bankfeed_service_sync(service, id != NULL ? g_ascii_strtoll(id, NULL, 10) : 0,
		from, to, &actor, &error);
	if (imported < 0) return venture_web_error_response(error);
	if (htmx_request_get_form_value(request, "action") != NULL)
		return venture_web_redirect_to("/bankfeed");
	json_object_set_int_member(object, "imported", imported);
	json_node_take_object(node, g_steal_pointer(&object));
	return venture_web_json_response(node, 200);
}

/* The sync waits on a provider: answered from a fiber, except under a
 * support scope, which stays on its dispatch and blocks on a private
 * context instead (venture_web_waits_later()). */
static HtmxResponse *
bankfeed_sync(HtmxRequest *request, GHashTable *params, gpointer data)
{
	if (venture_web_waits_later(data))
		return venture_web_answer_later(data, request, params, bankfeed_sync_perform);
	return bankfeed_sync_perform(request, params, data);
}

/*
 * GET /bankfeed - how an owner gets their bank into the books.
 *
 * A statement file is the way that works for every business on every
 * install: banks offer CSV, OFX or QFX, and the account's own page imports
 * it, matches it and reconciles it. A live connection needs a provider's
 * access, which an owner may not have, so it is offered second and says
 * so. Before this page, an owner with no provider access found only a
 * form of provider fields.
 */
static void
bankfeed_ui_accounts(VentureWebServer *self, HtmxRequest *request, GString *content, GError **error)
{
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_BANK_ACCOUNT);
	g_autoptr(GPtrArray) accounts = NULL;
	guint i;
	venture_query_set_organization(query, venture_web_active_organization(self, request));
	accounts = venture_database_find(venture_context_get_database(self->context), query, error);
	if (accounts == NULL) return;
	g_string_append(content,
		"<div class=\"card\"><div class=\"card-head\"><h2>Connect your bank</h2></div><ol>"
		"<li>Add your bank account. <a class=\"btn\" href=\"/e/bank_account/new\">Add a bank account</a></li>"
		"<li>Download a statement from your bank's website as a CSV, OFX or QFX file.</li>"
		"<li>Open the account below. Under Banking actions, choose <strong>import</strong> and pick the file.</li>"
		"<li>Match each line to your books, then choose <strong>reconcile</strong> on the statement.</li></ol>");
	if (accounts->len == 0)
	{
		g_string_append(content, "<p class=\"muted\">No bank accounts yet.</p></div>");
		return;
	}
	g_string_append(content, "<table><thead><tr><th>Bank account</th></tr></thead><tbody>");
	for (i = 0; i < accounts->len; i++)
	{
		VentureEntity *account = g_ptr_array_index(accounts, i);
		g_autofree gchar *name = NULL;
		g_object_get(account, "name", &name, NULL);
		g_string_append_printf(content, "<tr><td><a href=\"/e/bank_account/%" G_GINT64_FORMAT "\">",
			venture_entity_get_id(account));
		venture_html_escape_append(content, name);
		g_string_append(content, "</a></td></tr>");
	}
	g_string_append(content, "</tbody></table></div>");
}

static HtmxResponse *
bankfeed_ui(HtmxRequest *request, GHashTable *params, gpointer data)
{
	VentureWebServer *self = data;
	g_autoptr(GString) content = g_string_new("<div class=\"page-head\"><h1>Bank feeds</h1></div>");
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GPtrArray) rows = NULL;
	g_autoptr(GError) error = NULL;
	guint i;
	HtmxResponse *gate = venture_web_ui_require_session(self, request);
	(void)params;
	if (gate != NULL) return gate;
	gate = venture_web_require_module_ui(self, request, "bankfeed");
	if (gate != NULL) return gate;
	bankfeed_ui_accounts(self, request, content, &error);
	if (error != NULL) return venture_web_error_response(error);
	query = venture_query_new(VENTURE_TYPE_BANK_CONNECTION);
	venture_query_set_organization(query, venture_web_active_organization(self, request));
	rows = venture_database_find(venture_context_get_database(self->context), query, &error);
	if (rows == NULL) return venture_web_error_response(error);
	g_string_append(content,
		"<div class=\"card\"><div class=\"card-head\"><h2>Live connection</h2>"
		"<a class=\"btn\" href=\"/e/bank_connection/new\">Link a provider account</a></div>"
		"<p class=\"muted\">A live connection brings in new transactions by itself. It needs access from a "
		"bank-data provider. If you have that access, link the account, then enter the access under Settings. "
		"Without it, import statements as shown above.</p>");
	if (rows->len == 0)
	{
		g_string_append(content, "</div>");
		return venture_web_html_response(venture_web_page(self, request, "/bankfeed", "Bank feeds", content->str), 200);
	}
	g_string_append(content, "<table><thead><tr><th>Name</th><th>Provider</th><th>Status</th><th></th></tr></thead><tbody>");
	for (i = 0; i < rows->len; i++)
	{
		VentureEntity *row = g_ptr_array_index(rows, i);
		g_autofree gchar *name = NULL, *provider = NULL, *status = NULL;
		g_object_get(row, "name", &name, "provider", &provider, "status", &status, NULL);
		g_string_append_printf(content, "<tr><td><a href=\"/e/bank_connection/%" G_GINT64_FORMAT "\">",
			venture_entity_get_id(row));
		venture_html_escape_append(content, name);
		g_string_append_printf(content, "</a> · <a href=\"/bankfeed/%" G_GINT64_FORMAT "/settings\">Settings</a></td><td>", venture_entity_get_id(row));
		venture_html_escape_append(content, provider);
		g_string_append(content, "</td><td>");
		venture_html_escape_append(content, status);
		g_string_append_printf(content, "</td><td><form method=\"post\" action=\"/bankfeed/%" G_GINT64_FORMAT "/sync\">"
			"<input type=\"hidden\" name=\"action\" value=\"sync\"><button>Sync</button></form></td></tr>",
			venture_entity_get_id(row));
	}
	g_string_append(content, "</tbody></table></div>");
	return venture_web_html_response(venture_web_page(self, request, "/bankfeed", "Bank feeds", content->str), 200);
}

static HtmxResponse *
bankfeed_settings_perform(HtmxRequest *request, GHashTable *params, gpointer data)
{
	static const gint roles[] = { VENTURE_ORGANIZATION_ROLE_OWNER, VENTURE_ORGANIZATION_ROLE_ADMIN };
	VentureWebServer *self = data;
	VentureDatabase *database = venture_context_get_database(self->context);
	VentureIntegrationService *integrations = venture_integration_service_get(database);
	g_autoptr(VentureBankFeedService) service = NULL;
	g_autoptr(VentureEntity) connection = NULL;
	g_autoptr(VentureIntegrationConnection) binding = NULL;
	g_autoptr(VentureAuthPrincipal) principal = NULL;
	g_autoptr(JsonNode) schema = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GString) content = g_string_new("<h1>Bank feed settings</h1>");
	g_autofree gchar *provider = NULL, *key = NULL;
	gint64 id, org, binding_id = 0, version = 0;
	VentureActor actor;
	HtmxResponse *gate = venture_web_ui_require_session(self, request);
	if (gate != NULL) return gate;
	gate = venture_web_require_module_ui(self, request, "bankfeed");
	if (gate != NULL) return gate;
	gate = venture_web_require_module_ui(self, request, "integrations");
	if (gate != NULL) return gate;
	{
		GBytes *bytes = htmx_request_get_body_bytes(request);
		if (bytes != NULL && g_bytes_get_size(bytes) > 256 * 1024)
		{
			g_set_error_literal(&error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION, "Bank feed settings request exceeds 256 KiB");
			return venture_web_error_response(error);
		}
	}
	if (!g_ascii_string_to_signed(g_hash_table_lookup(params, "id"), 10, 1, G_MAXINT64, &id, &error))
		return venture_web_error_response(error);
	connection = venture_database_get(database, VENTURE_TYPE_BANK_CONNECTION, id, &error);
	if (connection == NULL) return venture_web_error_response(error);
	if (venture_entity_is_deleted(connection))
	{
		g_set_error_literal(&error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND, "Bank connection is unavailable");
		return venture_web_error_response(error);
	}
	org = venture_entity_get_organization_id(connection);
	principal = venture_auth_authenticate(self->auth, request);
	if (!venture_access_policy_has_organization_role(venture_database_get_access_policy(database), principal,
		org, roles, G_N_ELEMENTS(roles)))
	{
		g_set_error_literal(&error, VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED, "Organization integration administration is required");
		return venture_web_error_response(error);
	}
	venture_auth_to_actor(principal, &actor);
	/* Preserve explicitly registered provider factories on the live service. */
	if (venture_context_get_bankfeed_service(self->context) != NULL)
		service = g_object_ref(venture_context_get_bankfeed_service(self->context));
	else service = venture_bankfeed_service_new(database, org, NULL, &error);
	if (service == NULL) return venture_web_error_response(error);
	g_object_get(connection, "provider", &provider, NULL);
	schema = venture_bankfeed_service_settings_schema(service, provider, &error);
	if (schema == NULL) return venture_web_error_response(error);
	key = g_strconcat("bankfeed-", venture_entity_get_uuid(connection), NULL);
	binding = venture_integration_service_find(integrations, org, key, &error);
	if (error != NULL && !venture_error_is_unconfigured(error)) return venture_web_error_response(error);
	g_clear_error(&error);
	binding_id = binding ? venture_entity_get_id(VENTURE_ENTITY(binding)) : 0;
	version = binding ? venture_entity_get_version(VENTURE_ENTITY(binding)) : 0;
	if (htmx_request_get_method(request) == HTMX_METHOD_POST)
	{
		const gchar *operation = htmx_request_get_form_value(request, "operation");
		const gchar *binding_text = htmx_request_get_form_value(request, "binding_id");
		const gchar *version_text = htmx_request_get_form_value(request, "version");
		gint64 expected_binding, expected_version;
		if (binding_text == NULL || version_text == NULL ||
			!g_ascii_string_to_signed(binding_text, 10, 0, G_MAXINT64, &expected_binding, NULL) ||
			!g_ascii_string_to_signed(version_text, 10, 0, G_MAXINT64, &expected_version, NULL) ||
			expected_binding != binding_id || expected_version != version)
			g_set_error_literal(&error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT, "Bank feed binding changed; reload settings");
		else if (!g_strcmp0(operation, "configure"))
		{
			g_autoptr(JsonObject) values = venture_integration_web_values(request, schema, &error);
			g_autoptr(VentureIntegrationConnection) updated = NULL;
			if (values != NULL) updated = venture_bankfeed_service_configure(service, id, values, binding_id, version, &actor, &error);
			if (updated != NULL) g_string_append(content, "<p>Settings saved. Sync and test to verify access and import statement evidence.</p>");
		}
		else if (!g_strcmp0(operation, "disconnect") && binding != NULL)
		{
			if (venture_integration_service_disable(integrations, org, binding_id, version, &actor, &error))
				g_string_append(content, "<p>Disconnected. Previously imported statement evidence is retained.</p>");
		}
		else if (!g_strcmp0(operation, "test") && binding != NULL)
		{
			gint imported = venture_bankfeed_service_sync(service, id, NULL, NULL, &actor, &error);
			if (imported >= 0) g_string_append_printf(content, "<p>Provider access verified. Imported %d new statement rows; replayed rows were skipped.</p>", imported);
		}
		else g_set_error_literal(&error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION, "Choose a bank feed settings operation");
		if (error != NULL)
		{
			g_string_append(content, "<p role=\"alert\">");
			venture_html_escape_append(content, error->message);
			g_string_append(content, "</p>");
		}
		g_clear_object(&binding);
		binding = venture_integration_service_find(integrations, org, key, NULL);
		binding_id = binding ? venture_entity_get_id(VENTURE_ENTITY(binding)) : 0;
		version = binding ? venture_entity_get_version(VENTURE_ENTITY(binding)) : 0;
	}
	g_string_append(content, binding ? "<p>Organization-owned configuration. Saved credentials are write-only.</p>" :
		"<p>Unconfigured. Installation tokens are not used.</p>");
	g_string_append_printf(content, "<form method=\"post\"><input type=\"hidden\" name=\"binding_id\" value=\"%" G_GINT64_FORMAT "\">"
		"<input type=\"hidden\" name=\"version\" value=\"%" G_GINT64_FORMAT "\">", binding_id, version);
	venture_integration_web_fields(content, schema);
	g_string_append(content, "<button name=\"operation\" value=\"configure\">Save settings</button></form>");
	if (binding != NULL)
		g_string_append_printf(content, "<form method=\"post\"><input type=\"hidden\" name=\"binding_id\" value=\"%" G_GINT64_FORMAT "\">"
			"<input type=\"hidden\" name=\"version\" value=\"%" G_GINT64_FORMAT "\">"
			"<button name=\"operation\" value=\"test\">Sync and test</button> "
			"<button name=\"operation\" value=\"disconnect\">Disconnect</button></form>", binding_id, version);
	g_string_append(content, "<p><a href=\"/bankfeed\">Back to bank feeds</a></p>");
	{
		HtmxResponse *reply = venture_web_html_response(venture_web_page(self, request, "/bankfeed", "Bank feed settings", content->str), error ? 400 : 200);
		htmx_response_add_header(reply, "Cache-Control", "no-store");
		return reply;
	}
}

/*
 * GET/POST /bankfeed/:id/settings. Its "Sync and test" runs a real sync,
 * which waits on the provider: that post is answered from a fiber, as the
 * sync route is; everything else answers here.
 */
static HtmxResponse *
bankfeed_settings(HtmxRequest *request, GHashTable *params, gpointer data)
{
	if (htmx_request_get_method(request) == HTMX_METHOD_POST &&
	    !g_strcmp0(htmx_request_get_form_value(request, "operation"), "test") &&
	    venture_web_waits_later(data))
		return venture_web_answer_later(data, request, params, bankfeed_settings_perform);
	return bankfeed_settings_perform(request, params, data);
}

static void
venture_bankfeed_web_register(HtmxRouter *router, VentureWebServer *self)
{
	(void)router;
	venture_web_server_add_classified_route(self, HTMX_METHOD_GET, "/bankfeed", VENTURE_DATA_CLASS_TENANT, VENTURE_HOSTED_ROUTE_NONE, bankfeed_ui, self);
	venture_web_server_add_classified_route(self, HTMX_METHOD_GET, "/bankfeed/:id/settings", VENTURE_DATA_CLASS_TENANT, VENTURE_HOSTED_ROUTE_NONE, bankfeed_settings, self);
	venture_web_server_add_classified_route(self, HTMX_METHOD_POST, "/bankfeed/:id/settings", VENTURE_DATA_CLASS_TENANT, VENTURE_HOSTED_ROUTE_NONE, bankfeed_settings, self);
	venture_web_server_add_classified_route(self, HTMX_METHOD_POST, "/bankfeed/:id/sync", VENTURE_DATA_CLASS_TENANT, VENTURE_HOSTED_ROUTE_NONE, bankfeed_sync, self);
	venture_web_server_add_classified_route(self, HTMX_METHOD_POST, "/api/v1/bankfeed/:id/sync", VENTURE_DATA_CLASS_TENANT, VENTURE_HOSTED_ROUTE_NONE, bankfeed_sync, self);
}
