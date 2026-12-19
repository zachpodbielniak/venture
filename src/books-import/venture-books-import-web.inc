/* SPDX-License-Identifier: AGPL-3.0-or-later */
static HtmxResponse *
venture_books_import_web_preview(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
	VentureWebServer *self = user_data;
	g_autoptr(VentureAuthPrincipal) principal = NULL;
	g_autoptr(JsonNode) body = NULL;
	g_autoptr(VentureEntity) result = NULL;
	g_autoptr(GError) error = NULL;
	VentureActor actor;
	HtmxResponse *gate;
	(void)params;
	gate = venture_web_api_require(self, request, VENTURE_USER_ROLE_EDITOR);
	if (gate != NULL) return gate;
	gate = venture_web_require_module_api(self, "books_import");
	if (gate != NULL) return gate;
	principal = venture_auth_authenticate(self->auth, request);
	venture_auth_to_actor(principal, &actor);
	body = htmx_request_get_json(request, &error);
	if (body == NULL || !JSON_NODE_HOLDS_OBJECT(body))
	{
		g_clear_error(&error);
		g_set_error_literal(&error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION, "Books import preview requires a JSON manifest");
		return venture_web_error_response(error);
	}
	/* A migration lands in the selected legal entity; "all" is refused. */
	result = venture_books_import_service_preview(venture_books_import_service_get(venture_context_get_database(self->context)),
		venture_web_active_organization(self, request), json_node_get_object(body), &actor, &error);
	if (result == NULL) return venture_web_error_response(error);
	return venture_web_json_response(venture_serializable_to_json(VENTURE_SERIALIZABLE(result), FALSE), 200);
}

static HtmxResponse *
venture_books_import_web_action(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
	VentureWebServer *self = user_data;
	g_autoptr(VentureAuthPrincipal) principal = NULL;
	g_autoptr(VentureEntity) result = NULL;
	g_autoptr(GError) error = NULL;
	VentureActor actor;
	HtmxResponse *gate;
	const gchar *action = g_hash_table_lookup(params, "action");
	const gchar *id = g_hash_table_lookup(params, "id");
	GHashTable *empty;
	gate = venture_web_api_require(self, request, VENTURE_USER_ROLE_EDITOR);
	if (gate != NULL) return gate;
	gate = venture_web_require_module_api(self, "books_import");
	if (gate != NULL) return gate;
	principal = venture_auth_authenticate(self->auth, request);
	venture_auth_to_actor(principal, &actor);
	empty = g_hash_table_new(g_str_hash, g_str_equal);
	result = venture_action_registry_perform(venture_database_get_action_registry(venture_context_get_database(self->context)),
		"books_import", id != NULL ? g_ascii_strtoll(id, NULL, 10) : 0, action, empty, &actor,
		VENTURE_USER_ROLE_EDITOR, &error);
	g_hash_table_unref(empty);
	if (result == NULL) return venture_web_error_response(error);
	return venture_web_json_response(venture_serializable_to_json(VENTURE_SERIALIZABLE(result), FALSE), 200);
}

/* --- QuickBooks Online: one Connect button (VENTURE #655) ------------------ */

/* This server's callback, as registered with Intuit. */
static gchar *
venture_books_import_qbo_redirect(VentureWebServer *self)
{
	g_autofree gchar *configured = NULL;
	const gchar *base;
	g_object_get(venture_context_get_config(self->context), "server-base-url", &configured, NULL);
	base = !venture_string_is_empty(configured) ? configured : venture_web_server_get_base_url(self);
	return g_strdup_printf("%s/books-import/quickbooks/callback", base != NULL ? base : "");
}

/* The page and the two halves of the sign-in share one gate: a session, the
 * module, and an editor of books imports in the selected business. */
static HtmxResponse *
venture_books_import_qbo_gate(VentureWebServer *self, HtmxRequest *request, VentureAuthPrincipal **principal)
{
	g_autoptr(GError) error = NULL;
	HtmxResponse *gate = venture_web_ui_require_session(self, request);
	if (gate != NULL)
		return gate;
	gate = venture_web_require_module_ui(self, request, "books_import");
	if (gate != NULL)
		return gate;
	*principal = venture_auth_authenticate(self->auth, request);
	if (!venture_web_require_for_type(self, *principal, VENTURE_TYPE_BOOKS_IMPORT, VENTURE_USER_ROLE_EDITOR, &error))
		return venture_web_error_response(g_steal_pointer(&error));
	return NULL;
}

/* GET /books-import/quickbooks: the Connect button, with the dates. */
static HtmxResponse *
venture_books_import_qbo_page(HtmxRequest *request, GHashTable *params, gpointer data)
{
	VentureWebServer *self = data;
	g_autoptr(VentureAuthPrincipal) principal = NULL;
	g_autoptr(GString) html = g_string_new(NULL);
	HtmxResponse *gate = venture_books_import_qbo_gate(self, request, &principal);
	(void)params;
	if (gate != NULL)
		return gate;
	g_string_append(html, "<div class=\"page-head\"><h1>Bring in QuickBooks Online</h1>"
		"<p>Connect once. VENTURE reads the company's whole history, lets QuickBooks go, and shows you a "
		"preview to check before anything is imported.</p></div>"
		"<div class=\"card\"><form method=\"get\" action=\"/books-import/quickbooks/connect\" data-no-inline>"
		"<label class=\"field\"><span class=\"field-label\">First day</span>"
		"<input type=\"date\" name=\"start\"><small>Empty: the day QuickBooks says the company started.</small></label>"
		"<label class=\"field\"><span class=\"field-label\">Last day</span>"
		"<input type=\"date\" name=\"export_date\"><small>Empty: today.</small></label>"
		"<button class=\"btn primary\" type=\"submit\">Connect QuickBooks Online</button></form></div>");
	return venture_web_html_response(venture_web_page(self, request, "/books-import/quickbooks", "QuickBooks import",
		html->str), 200);
}

/* GET /books-import/quickbooks/connect: off to Intuit's sign-in. */
static HtmxResponse *
venture_books_import_qbo_connect(HtmxRequest *request, GHashTable *params, gpointer data)
{
	VentureWebServer *self = data;
	g_autoptr(VentureAuthPrincipal) principal = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *redirect = NULL, *url = NULL;
	HtmxResponse *gate = venture_books_import_qbo_gate(self, request, &principal);
	(void)params;
	if (gate != NULL)
		return gate;
	redirect = venture_books_import_qbo_redirect(self);
	url = venture_quickbooks_begin(venture_context_get_database(self->context), venture_context_get_config(self->context),
		venture_web_active_organization(self, request), principal != NULL ? principal->user_id : 0, redirect,
		htmx_request_get_query_param(request, "start"), htmx_request_get_query_param(request, "export_date"), &error);
	if (url == NULL)
		return venture_web_error_response(g_steal_pointer(&error));
	return venture_web_redirect_to(url);
}

/* GET /books-import/quickbooks/callback: read the company, show its
 * preview. A writing GET: it makes the preview batch. */
static HtmxResponse *
venture_books_import_qbo_callback(HtmxRequest *request, GHashTable *params, gpointer data)
{
	VentureWebServer *self = data;
	g_autoptr(VentureAuthPrincipal) principal = NULL;
	g_autoptr(VentureEntity) batch = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *redirect = NULL, *path = NULL;
	VentureActor actor;
	HtmxResponse *gate = venture_books_import_qbo_gate(self, request, &principal);
	(void)params;
	if (gate != NULL)
		return gate;
	if (htmx_request_get_query_param(request, "error") != NULL)
	{
		g_set_error_literal(&error, VENTURE_ERROR, VENTURE_ERROR_UNAUTHENTICATED,
			"QuickBooks did not grant access. Nothing was read; connect again when you are ready.");
		return venture_web_error_response(g_steal_pointer(&error));
	}
	venture_auth_to_actor(principal, &actor);
	redirect = venture_books_import_qbo_redirect(self);
	batch = venture_quickbooks_complete(venture_context_get_database(self->context), venture_context_get_config(self->context),
		htmx_request_get_query_param(request, "state"), htmx_request_get_query_param(request, "code"),
		htmx_request_get_query_param(request, "realmId"), principal != NULL ? principal->user_id : 0, redirect, &actor, &error);
	if (batch == NULL)
		return venture_web_error_response(g_steal_pointer(&error));
	path = g_strdup_printf("/e/books_import/%" G_GINT64_FORMAT, venture_entity_get_id(batch));
	return venture_web_redirect_to(path);
}

static void
venture_books_import_web_register(HtmxRouter *router, VentureWebServer *self)
{
	(void)router;
	venture_web_server_add_classified_route(self, HTMX_METHOD_POST, "/api/v1/books_imports/preview", VENTURE_DATA_CLASS_TENANT, VENTURE_HOSTED_ROUTE_NONE, venture_books_import_web_preview, self);
	venture_web_server_add_classified_route(self, HTMX_METHOD_POST, "/api/v1/books_imports/:id/:action", VENTURE_DATA_CLASS_TENANT, VENTURE_HOSTED_ROUTE_NONE, venture_books_import_web_action, self);
	venture_web_server_add_classified_route(self, HTMX_METHOD_GET, "/books-import/quickbooks", VENTURE_DATA_CLASS_TENANT, VENTURE_HOSTED_ROUTE_NONE, venture_books_import_qbo_page, self);
	venture_web_server_add_classified_route(self, HTMX_METHOD_GET, "/books-import/quickbooks/connect", VENTURE_DATA_CLASS_TENANT, VENTURE_HOSTED_ROUTE_NONE, venture_books_import_qbo_connect, self);
	venture_web_server_add_classified_route(self, HTMX_METHOD_GET, "/books-import/quickbooks/callback", VENTURE_DATA_CLASS_TENANT, VENTURE_HOSTED_ROUTE_NONE, venture_books_import_qbo_callback, self);
}
