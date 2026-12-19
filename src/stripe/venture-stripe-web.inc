/* SPDX-License-Identifier: AGPL-3.0-or-later */

/* Tests put a service with an offline transport on the context; the
 * routes use its transport. Production has none and uses the network. */
static StripeTransport *
stripe_connect_transport(VentureWebServer *self)
{
	VentureStripeService *installed = venture_context_get_stripe_service(self->context);
	return installed ? venture_stripe_service_get_transport(installed) : NULL;
}

static HtmxResponse *
venture_web_stripe_settings(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
	static const gint roles[] = { VENTURE_ORGANIZATION_ROLE_OWNER, VENTURE_ORGANIZATION_ROLE_ADMIN };
	static const gchar *const fields[] = { "secret_key", "publishable_key", "webhook_secret", "api_version", "success_url", "cancel_url", "environment" };
	static const gchar *const labels[] = { "Secret API key", "Publishable API key", "Webhook signing secret", "API version", "Success URL", "Cancel URL", "Environment" };
	VentureWebServer *self = user_data;
	VentureDatabase *database = venture_context_get_database(self->context);
	VentureIntegrationService *integrations = venture_integration_service_get(database);
	g_autoptr(VentureAuthPrincipal) principal = NULL;
	g_autoptr(VentureIntegrationConnection) connection = NULL;
	g_autoptr(VentureEntity) organization = NULL;
	g_autoptr(JsonNode) stored_settings = NULL;
	g_autoptr(GString) content = g_string_new("<h1>Stripe settings</h1>");
	g_autoptr(GError) error = NULL;
	g_autoptr(GError) read_error = NULL;
	g_autofree gchar *account = NULL;
	g_autofree gchar *environment = NULL;
	const gchar *suffix = NULL;
	gint64 id = g_ascii_strtoll(g_hash_table_lookup(params, "id"), NULL, 10);
	gint64 version = 0;
	guint i;
	HtmxResponse *gate = venture_web_ui_require_session(self, request);
	VentureActor actor;
	if (gate) return gate;
	gate = venture_web_require_module_ui(self, request, "stripe");
	if (gate) return gate;
	principal = venture_auth_authenticate(self->auth, request);
	if (!venture_access_policy_has_organization_role(venture_database_get_access_policy(database),
		principal, id, roles, G_N_ELEMENTS(roles)))
	{
		g_set_error_literal(&error, VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED, "Organization integration administration is required");
		return venture_web_error_response(error);
	}
	organization = venture_database_get(database, VENTURE_TYPE_ORGANIZATION, id, &error);
	if (!organization) return venture_web_error_response(error);
	venture_auth_to_actor(principal, &actor);
	if (htmx_request_get_method(request) == HTMX_METHOD_POST)
	{
		const gchar *operation = htmx_request_get_form_value(request, "operation");
		const gchar *version_text = htmx_request_get_form_value(request, "version");
		const gchar *connection_text = htmx_request_get_form_value(request, "connection_id");
		gint64 expected_connection = connection_text ? g_ascii_strtoll(connection_text, NULL, 10) : 0;
		version = version_text ? g_ascii_strtoll(version_text, NULL, 10) : 0;
		if (!g_strcmp0(operation, "configure"))
		{
			g_autoptr(JsonNode) settings = json_node_new(JSON_NODE_OBJECT);
			JsonObject *object = json_object_new();
			json_node_take_object(settings, object);
			json_object_set_boolean_member(object, "ach_enabled",
				!g_strcmp0(htmx_request_get_form_value(request, "ach_enabled"), "on"));
			for (i = 0; i < G_N_ELEMENTS(fields); i++)
			{
				const gchar *value = htmx_request_get_form_value(request, fields[i]);
				json_object_set_string_member(object, fields[i], value ? value : "");
			}
			json_object_set_string_member(object, "statement_descriptor_suffix",
				htmx_request_get_form_value(request, "statement_descriptor_suffix") ?
				htmx_request_get_form_value(request, "statement_descriptor_suffix") : "");
			connection = venture_stripe_settings_configure(database, id, settings, version, expected_connection, stripe_connect_transport(self), &actor, &error);
		}
		else if (!g_strcmp0(operation, "descriptor"))
		{
			g_autoptr(VentureIntegrationConnection) current = venture_integration_service_find(integrations, id, "stripe", &error);
			g_autoptr(JsonNode) settings = NULL;
			if (current && venture_entity_get_id(VENTURE_ENTITY(current)) != expected_connection)
				g_set_error_literal(&error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT,
					"Stripe connection changed; reload settings before retrying");
			if (current && !error)
				settings = venture_integration_service_resolve_version(integrations, id,
					expected_connection, version, FALSE, &error);
			if (settings)
			{
				const gchar *value = htmx_request_get_form_value(request, "statement_descriptor_suffix");
				json_object_set_string_member(json_node_get_object(settings),
					"statement_descriptor_suffix", value ? value : "");
				connection = venture_stripe_settings_configure(database, id, settings,
					version, expected_connection, stripe_connect_transport(self), &actor, &error);
			}
		}
		else if (!g_strcmp0(operation, "test"))
		{
			if (venture_stripe_settings_test(database, id, stripe_connect_transport(self), &error))
				g_string_append(content, "<p>Stripe verified the configured account.</p>");
		}
		else if (!g_strcmp0(operation, "disconnect"))
		{
			if (venture_integration_service_disable(integrations, id,
				expected_connection, version, &actor, &error))
				g_string_append(content, "<p>Disconnected. Historical payment callbacks retain their original account binding.</p>");
		}
		else
			g_set_error_literal(&error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION, "Choose a Stripe settings operation");
		if (error)
		{
			g_string_append(content, "<p role=\"alert\">");
			venture_html_escape_append(content, error->message);
			g_string_append(content, "</p>");
		}
		g_clear_object(&connection);
	}
	connection = venture_integration_service_find(integrations, id, "stripe", NULL);
	version = connection ? venture_entity_get_version(VENTURE_ENTITY(connection)) : 0;
	if (connection)
	{
		JsonNode *suffix_node;
		stored_settings = venture_integration_service_resolve_version(integrations, id,
			venture_entity_get_id(VENTURE_ENTITY(connection)), version, FALSE, &read_error);
		if (!stored_settings) return venture_web_error_response(read_error);
		suffix_node = json_object_get_member(json_node_get_object(stored_settings), "statement_descriptor_suffix");
		if (suffix_node && JSON_NODE_HOLDS_VALUE(suffix_node) &&
			json_node_get_value_type(suffix_node) == G_TYPE_STRING)
			suffix = json_node_get_string(suffix_node);
		g_object_get(connection, "account-id", &account, "environment", &environment, NULL);
		g_string_append(content, "<p>Connected account: ");
		venture_html_escape_append(content, account);
		g_string_append(content, " · ");
		venture_html_escape_append(content, environment);
		g_string_append_printf(content, "</p><p>Webhook path: <code>/webhooks/stripe/%" G_GINT64_FORMAT "</code></p>", venture_entity_get_id(VENTURE_ENTITY(connection)));
	}
	else g_string_append(content, "<p>No Stripe account is connected to this organization.</p>");
	if (connection)
	{
		g_string_append_printf(content, "<form method=\"post\"><input type=\"hidden\" name=\"version\" value=\"%" G_GINT64_FORMAT "\"><input type=\"hidden\" name=\"connection_id\" value=\"%" G_GINT64_FORMAT "\"><label>Name on card statements<input name=\"statement_descriptor_suffix\" maxlength=\"22\" value=\"", version, venture_entity_get_id(VENTURE_ENTITY(connection)));
		venture_html_escape_append(content, suffix ? suffix : "");
		g_string_append(content, "\"></label><p>Stripe calls this a statement descriptor suffix. The shortened account prefix, separator and name must fit within 22 characters. Leave it empty for Stripe's default.</p><button name=\"operation\" value=\"descriptor\">Save statement name</button></form>");
	}
	g_string_append(content, "<p>Credentials are write-only. Supply all values when connecting or rotating. To change only the success and cancel URLs, leave the three keys empty. To change account or environment, disconnect first.</p><form method=\"post\">");
	g_string_append_printf(content, "<input type=\"hidden\" name=\"version\" value=\"%" G_GINT64_FORMAT "\">", version);
	g_string_append_printf(content, "<input type=\"hidden\" name=\"connection_id\" value=\"%" G_GINT64_FORMAT "\">", connection ? venture_entity_get_id(VENTURE_ENTITY(connection)) : 0);
	for (i = 0; i < G_N_ELEMENTS(fields); i++)
	{
		g_string_append_printf(content, "<label>%s<input name=\"%s\" type=\"%s\" autocomplete=\"off\"></label>",
			labels[i], fields[i], i < 3 ? "password" : "text");
	}
	g_string_append(content, "<input type=\"hidden\" name=\"statement_descriptor_suffix\" value=\"");
	venture_html_escape_append(content, suffix ? suffix : "");
	g_string_append(content, "\"><label><input type=\"checkbox\" name=\"ach_enabled\">Offer ACH debit alongside cards for USD invoices of at least $0.50</label><p>Enable ACH Direct Debit in Stripe first. Supply this choice again when rotating credentials. Bank verification and mandate acceptance take place on Stripe Checkout.</p><p>Environment: test or live. Return URLs: HTTPS. API version: your pinned Stripe API version.</p><button name=\"operation\" value=\"configure\">Connect or rotate</button>");
	if (connection) g_string_append(content, "<button name=\"operation\" value=\"test\">Test connection</button><button name=\"operation\" value=\"disconnect\">Disconnect</button>");
	g_string_append(content, "</form>");
	return venture_web_html_response(venture_web_page(self, request, "/organizations", "Stripe settings", content->str), error ? 400 : 200);
}

static void
venture_stripe_web_settings_link(VentureWebServer *self, GString *content,
	VentureEntity *record, const VentureAuthPrincipal *principal)
{
	static const gint roles[] = { VENTURE_ORGANIZATION_ROLE_OWNER, VENTURE_ORGANIZATION_ROLE_ADMIN };
	gint64 id = venture_entity_get_id(record);
	if (G_OBJECT_TYPE(record) != VENTURE_TYPE_ORGANIZATION ||
		!venture_context_module_enabled(self->context, "stripe")) return;
	if (!venture_access_policy_has_organization_role(venture_database_get_access_policy(
		venture_context_get_database(self->context)), principal, id, roles, G_N_ELEMENTS(roles))) return;
	g_string_append_printf(content, "<p><a class=\"btn\" href=\"/organizations/%" G_GINT64_FORMAT "/settings/stripe\">Stripe settings</a></p>", id);
}

/* The invoice a customer link shows: its number and its lines, each with
 * its amount. FALSE with @error when they cannot be read. */
static gboolean
stripe_payment_page_invoice(VentureDatabase *database, gint64 invoice_id, GString *html, GError **error)
{
	g_autoptr(VentureEntity) invoice = venture_database_get(database, VENTURE_TYPE_INVOICE, invoice_id, error);
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_INVOICE_LINE);
	g_autoptr(GPtrArray) lines = NULL;
	g_autofree gchar *number = NULL;
	guint i;
	if (!invoice) return FALSE;
	g_object_get(invoice, "number", &number, NULL);
	venture_query_set_limit(query, 0);
	venture_query_set_organization(query, venture_entity_get_organization_id(invoice));
	if (!venture_query_add_filter_int(query, "invoice-id", VENTURE_FILTER_OP_EQ, invoice_id, error) ||
		!venture_query_add_order(query, "position", VENTURE_SORT_ASCENDING, error))
		return FALSE;
	lines = venture_database_find(database, query, error);
	if (!lines) return FALSE;
	g_string_append(html, "<h2>Invoice ");
	venture_html_escape_append(html, number ? number : "");
	g_string_append(html, "</h2><table style=\"width:100%;border-collapse:collapse\"><tbody>");
	for (i = 0; i < lines->len; i++)
	{
		VentureInvoiceLine *line = g_ptr_array_index(lines, i);
		g_autoptr(VentureMoney) amount = venture_invoice_line_get_amount(line, error);
		g_autofree gchar *description = NULL, *formatted = NULL;
		if (!amount) return FALSE;
		g_object_get(line, "description", &description, NULL);
		formatted = venture_money_to_display_string(amount, TRUE);
		g_string_append(html, "<tr><td>");
		venture_html_escape_append(html, description ? description : "");
		g_string_append(html, "</td><td style=\"text-align:right\">");
		venture_html_escape_append(html, formatted);
		g_string_append(html, "</td></tr>");
	}
	g_string_append(html, "</tbody></table>");
	return TRUE;
}

/* A payment capability authenticates itself before any invoice is read.
 * GET /pay/<token> is the customer's invoice page; GET /pay/<token>/checkout
 * is its Pay now button, and the one in the invoice email: a plain link a
 * mail client opens with no Origin, so it must not depend on one. A POST
 * to /pay/<token> is the older form and does the same. A link sent before
 * the business connected an account is bound to none: its page shows the
 * invoice, and offers Pay only once the organization has an account that
 * can take it; until then its checkout address is the same page. */
static HtmxResponse *
venture_web_stripe_payment_link(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
	VentureWebServer *self = user_data;
	VentureDatabase *database = venture_context_get_database(self->context);
	g_autoptr(VentureStripePaymentLink) link = NULL;
	g_autoptr(VentureStripeService) configured = NULL;
	VentureStripeService *service = venture_context_get_stripe_service(self->context);
	g_autoptr(VentureStripeCheckout) checkout = NULL;
	g_autoptr(VentureMoney) balance = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GString) html = g_string_new("<!doctype html><html><head><meta charset=\"utf-8\">"
		"<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\"><title>Invoice payment</title></head>"
		"<body style=\"font-family:sans-serif;max-width:32rem;margin:2rem auto;padding:0 1rem\"><h1>Invoice payment</h1>");
	g_autofree gchar *amount = NULL, *url = NULL, *state = NULL, *business = NULL;
	const gchar *token = g_hash_table_lookup(params, "token");
	const gchar *closed;
	gboolean pay = htmx_request_get_method(request) == HTMX_METHOD_POST ||
		g_str_has_suffix(htmx_request_get_path(request), "/checkout");
	gboolean payable = TRUE;
	gint64 invoice_id, connection_id, organization;
	HtmxResponse *response;
	link = venture_stripe_service_resolve_payment_link(database, token, NULL, &error);
	if (!link)
	{
		/* Paid or voided says so, and never reaches Stripe. */
		closed = venture_stripe_service_payment_link_closed(database, token, NULL);
		if (!closed)
		{
			/* Retired by Send again, not merely out of date while still
			 * enabled: that one stays the bare unavailable page. */
			business = venture_stripe_service_payment_link_replaced(database, token, NULL);
			if (!business) goto unavailable;
			g_string_append(html, "<p>This invoice has changed since this email was sent. Use the newer email, or contact ");
			venture_html_escape_append(html, business[0] != '\0' ? business : "the business");
			g_string_append(html, ".</p>");
			g_string_append(html, "</body></html>");
			response = htmx_response_new_with_content(html->str);
			goto headers;
		}
		g_string_append(html, !g_strcmp0(closed, "paid") ?
			"<p>This invoice is paid. Thank you. Nothing more is due.</p>" :
			"<p>This invoice was voided. Nothing is due.</p>");
		g_string_append(html, "</body></html>");
		response = htmx_response_new_with_content(html->str);
		goto headers;
	}
	g_object_get(link, "invoice-id", &invoice_id, "connection-id", &connection_id, NULL);
	organization = venture_entity_get_organization_id(VENTURE_ENTITY(link));
	if (!connection_id)
	{
		gint64 owner = 0;
		if (service) g_object_get(service, "organization-id", &owner, NULL);
		if (!service || owner != organization)
		{
			configured = venture_stripe_service_for_organization(database, organization,
				venture_context_get_stripe_transport(self->context), NULL);
			service = configured;
		}
		payable = service && venture_stripe_service_can_checkout(service, invoice_id, NULL);
		if (!payable) pay = FALSE;
	}
	if (pay)
	{
		if (!service)
		{
			configured = venture_stripe_service_for_connection(database,
				organization, connection_id, FALSE,
				venture_context_get_stripe_transport(self->context), &error);
			service = configured;
		}
		if (!service) goto unavailable;
		checkout = venture_stripe_service_pay_link(service, token, NULL, &error);
		/* The invoice changed while an earlier payment page was open and
		 * that page could not be closed (VENTURE #39): refused, never sent
		 * to the old page, and said so rather than the bare 404. */
		if (!checkout && g_error_matches(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT))
		{
			g_debug("Pay now refused for invoice %" G_GINT64_FORMAT ": %s", invoice_id, error->message);
			g_string_append(html, "<p>A payment page for this invoice could not be opened just now. "
				"Nothing was charged. Try again in a few minutes.</p></body></html>");
			response = htmx_response_new_with_content(html->str);
			htmx_response_set_status(response, 409);
			goto headers;
		}
		if (!checkout) goto unavailable;
		g_object_get(checkout, "url", &url, "status", &state, NULL);
		if (!g_strcmp0(state, "open") && venture_web_url_is_web(url))
		{
			response = htmx_response_new();
			htmx_response_set_status(response, 303);
			htmx_response_add_header(response, "Location", url);
			goto headers;
		}
		/* An earlier payment page its signed completion settled while this
		 * click was retiring it. */
		if (!g_strcmp0(state, "complete"))
			g_string_append(html, "<p>Your payment for this invoice was received. Thank you. Do not start another payment.</p>");
		else
			g_string_append(html, "<p>Payment is pending verification. Do not start another payment.</p>");
	}
	else
	{
		balance = venture_settlement_service_invoice_balance(venture_settlement_service_get(database), invoice_id, NULL, &error);
		if (!balance || venture_money_get_amount(balance) <= 0) goto unavailable;
		if (!stripe_payment_page_invoice(database, invoice_id, html, &error)) goto unavailable;
		amount = venture_money_to_string(balance);
		g_string_append(html, "<p>Amount due: ");
		venture_html_escape_append(html, amount);
		g_string_append(html, "</p>");
		/* An invoice paid in parts (VENTURE #663): each part, what is
		 * still owed on it, and that Pay now pays the part due. */
		{
			g_autoptr(GPtrArray) parts = venture_payment_plan_parts(database, invoice_id, NULL);
			g_autoptr(VentureMoney) now_due = venture_payment_plan_payable_now(database, invoice_id, balance);
			guint p;

			if (parts != NULL && parts->len > 0)
			{
				g_autofree gchar *due_now = venture_money_to_string(now_due);

				g_string_append(html, "<table class=\"payment-plan\"><caption>Payment plan</caption>"
					"<thead><tr><th>Part</th><th>Due</th><th>Amount</th><th>Still to pay</th></tr></thead><tbody>");
				for (p = 0; p < parts->len; p++)
				{
					VenturePaymentPlanPart *part = g_ptr_array_index(parts, p);
					g_autoptr(GDateTime) due = NULL;
					g_autofree gchar *day = NULL, *asked = NULL, *left = NULL;

					g_object_get(part->installment, "due-at", &due, NULL);
					day = venture_time_to_date_string(due, NULL);
					asked = venture_money_to_string(part->amount);
					left = venture_money_to_string(part->remaining);
					g_string_append_printf(html, "<tr><td>%" G_GINT64_FORMAT "</td><td>", part->position);
					venture_html_escape_append(html, day);
					g_string_append(html, "</td><td>");
					venture_html_escape_append(html, asked);
					g_string_append(html, "</td><td>");
					venture_html_escape_append(html, left);
					g_string_append(html, "</td></tr>");
				}
				g_string_append(html, "</tbody></table><p>Pay now pays the part due now: ");
				venture_html_escape_append(html, due_now);
				g_string_append(html, ".</p>");
			}
		}
		/* The token is already in this page's address; the link only adds
		 * the step. It is a link, not a form, for the same reason as the
		 * email's: no Origin to be refused. */
		if (payable)
		{
			g_string_append_printf(html, "<p><a href=\"/pay/%s/checkout\" style=\"display:inline-block;padding:16px 32px;"
				"background:#1a56db;color:#ffffff;font-size:20px;font-weight:bold;text-decoration:none;border-radius:6px\">"
				"Pay now</a></p><p>Card", token);
			g_string_append(html, ", or bank account where offered, on a secure payment page.</p>");
		}
	}
	g_string_append(html, "</body></html>");
	response = htmx_response_new_with_content(html->str);
	goto headers;
unavailable:
	response = htmx_response_new_with_content("Payment link is unavailable");
	htmx_response_set_status(response, 404);
headers:
	htmx_response_add_header(response, "Cache-Control", "no-store");
	/* Preserve the form Origin while withholding its capability from the
	 * external payment provider. no-referrer makes browser POST Origin null. */
	htmx_response_add_header(response, "Referrer-Policy", "same-origin");
	return response;
}

/*
 * What asks Stripe answers from a fiber, so nobody else waits on it
 * (venture-web-later.inc): checkout, the customer's payment (POST, and the
 * Pay now button GET /pay/<token>/checkout the invoice email carries; the
 * plain GET page does not ask), and the settings operations (configure, the statement
 * name and the key test; the page itself does not ask).
 */
VENTURE_WEB_LATER_ROUTE(venture_web_stripe_checkout_later, venture_web_stripe_checkout)
VENTURE_WEB_LATER_ROUTE(venture_web_stripe_payment_link_later, venture_web_stripe_payment_link)
VENTURE_WEB_LATER_ROUTE(venture_web_stripe_settings_later, venture_web_stripe_settings)
