/* Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later */

static HtmxResponse *
quote_error(guint code, const gchar *message)
{
	HtmxResponse *response = htmx_response_new_with_content(message);
	htmx_response_set_status(response, code);
	return response;
}

static void
quote_money_html(GString *html, VentureEntity *record, const gchar *field)
{
	g_autoptr(VentureMoney) amount = NULL;
	g_autofree gchar *text = NULL;
	g_object_get(record, field, &amount, NULL);
	if (amount == NULL) return;
	text = venture_money_to_display_string(amount, TRUE);
	venture_html_escape_append(html, text);
}

/* Whitelisted commercial fields only: public pages never serialize entities. */
static HtmxResponse *
quote_document(VentureWebServer *self, VentureEntity *quote, gboolean public_page)
{
	g_autoptr(GString) html = g_string_new("<!doctype html><html><head><meta charset=\"utf-8\">"
		"<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\"><title>Quote</title><style>");
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_QUOTE_LINE);
	g_autoptr(GPtrArray) lines = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *number = NULL;
	g_autofree gchar *terms = NULL;
	g_autoptr(GDateTime) until = NULL;
	gint state;
	gint64 revision;
	guint i;
	const gchar *fields[] = { "subtotal", "discount", "tax", "total" };
	const gchar *labels[] = { "Subtotal", "Discount", "Tax", "Total" };
	venture_query_set_organization(query, venture_entity_get_organization_id(quote));
	venture_query_set_limit(query, 0);
	venture_query_add_filter_int(query, "quote-id", VENTURE_FILTER_OP_EQ, venture_entity_get_id(quote), NULL);
	venture_query_add_order(query, "position", VENTURE_SORT_ASCENDING, NULL);
	lines = venture_database_find(venture_context_get_database(self->context), query, &error);
	if (lines == NULL) return venture_web_error_response(error);
	g_object_get(quote, "number", &number, "terms", &terms, "valid-until", &until,
		"status", &state, "revision", &revision, NULL);
	g_string_append(html, VENTURE_DOCUMENT_PRINT_STYLE);
	g_string_append(html, "</style></head><body><h1>Quote ");
	venture_html_escape_append(html, number);
	g_string_append_printf(html, "</h1><p>Revision %" G_GINT64_FORMAT " · ", revision);
	{ g_autofree gchar *label = venture_web_label_from_name(venture_enum_to_nick(venture_quote_status_get_type(), state)); venture_html_escape_append(html, label); }
	g_string_append(html, "</p>");
	{
		gint64 company_id = 0;
		g_object_get(quote, "company-id", &company_id, NULL);
		venture_web_append_document_parties(self, html, venture_entity_get_organization_id(quote),
			company_id, "Prepared for", !public_page);
	}
	{
		g_autofree gchar *address = NULL;
		g_object_get(quote, "service-address", &address, NULL);
		if (!venture_string_is_empty(address))
		{
			g_string_append(html, "<section><h2>Service address</h2><p style=\"white-space:pre-line\">");
			venture_html_escape_append(html, address);
			g_string_append(html, "</p></section>");
		}
	}
	if (until != NULL)
	{
		/* A day the customer reads, in the business's zone: "19 November
		 * 2026", not "2026-11-19 19:36 UTC". */
		g_autoptr(GDateTime) local = g_date_time_to_timezone(until, venture_context_get_timezone(self->context));
		g_autofree gchar *date = g_date_time_format(local, "%-d %B %Y");
		g_string_append(html, "<p>Valid until ");
		venture_html_escape_append(html, date);
		g_string_append(html, "</p>");
	}
	g_string_append(html, "<div class=\"table-wrap\"><table><thead><tr><th>Description</th><th>Quantity</th><th>Unit price</th><th>Discount %</th><th>Tax</th></tr></thead><tbody>");
	for (i = 0; i < lines->len; i++)
	{
		VentureEntity *line = g_ptr_array_index(lines, i);
		g_autofree gchar *description = NULL;
		g_autofree gchar *rate_name = NULL;
		gint64 quantity, discount, tax, code;
		g_object_get(line, "description", &description, "quantity", &quantity,
			"discount-percent", &discount, "tax-percent", &tax, "tax-code-id", &code, NULL);
		/* A line taxed by a rate record says which rate, as the invoice
		 * will; the whole percent is only for lines written before. */
		if (code != 0)
		{
			g_autoptr(VentureEntity) rate = venture_database_get(
				venture_context_get_database(self->context), VENTURE_TYPE_TAX_CODE, code, NULL);
			if (rate != NULL && venture_entity_get_organization_id(rate) ==
				venture_entity_get_organization_id(quote))
				rate_name = venture_entity_get_display_name(rate);
		}
		else
			rate_name = venture_quote_service_describe_tax(venture_database_get_quote_service(
				venture_context_get_database(self->context)), quote, line);
		g_string_append(html, "<tr><td>");
		venture_html_escape_append(html, description);
		g_string_append_printf(html, "</td><td>%" G_GINT64_FORMAT "</td><td>", quantity);
		quote_money_html(html, line, "unit-price");
		g_string_append_printf(html, "</td><td>%" G_GINT64_FORMAT "</td><td>", discount);
		if (rate_name != NULL)
			venture_html_escape_append(html, rate_name);
		else
			g_string_append_printf(html, "%" G_GINT64_FORMAT "%%", tax);
		g_string_append(html, "</td></tr>");
	}
	g_string_append(html, "</tbody></table></div><table>");
	for (i = 0; i < G_N_ELEMENTS(fields); i++)
	{
		g_string_append(html, "<tr><th>");
		venture_html_escape_append(html, labels[i]);
		g_string_append(html, "</th><td class=\"num\">");
		quote_money_html(html, quote, fields[i]);
		g_string_append(html, "</td></tr>");
	}
	g_string_append(html, "</table><div class=\"terms\">");
	venture_html_escape_append(html, terms);
	g_string_append(html, "</div>");
	/* A printed quote is signed on paper; the public page has its own
	 * accept button instead. */
	if (!public_page && (state == VENTURE_QUOTE_DRAFT || state == VENTURE_QUOTE_SENT))
		g_string_append(html, "<div class=\"sign\"><span>Accepted by (name and signature)</span><span>Date</span></div>");
	if (public_page && state == VENTURE_QUOTE_SENT)
		g_string_append(html, "<form method=\"post\" action=\"\"><label>Your full name <input name=\"accepted_by\" maxlength=\"200\" required></label><button>Accept quote</button></form>");
	g_string_append(html, "</body></html>");
	return htmx_response_new_with_content(html->str);
}

/* After the customer accepts: what happens next, from whom. */
static HtmxResponse *
quote_accepted_page(VentureWebServer *self, VentureEntity *quote)
{
	g_autoptr(GString) html = g_string_new("<!doctype html><html><head><meta charset=\"utf-8\">"
		"<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\"><title>Quote accepted</title><style>");
	g_autoptr(VentureEntity) business = venture_database_get(venture_context_get_database(self->context),
		VENTURE_TYPE_ORGANIZATION, venture_entity_get_organization_id(quote), NULL);
	g_autofree gchar *name = business != NULL ? venture_entity_get_display_name(business) : NULL;
	g_string_append(html, VENTURE_DOCUMENT_PRINT_STYLE);
	g_string_append(html, "</style></head><body><h1>Quote accepted</h1><p>Thank you. ");
	venture_html_escape_append(html, !venture_string_is_empty(name) ? name : "We");
	g_string_append(html, " will be in touch to book the work.</p></body></html>");
	return htmx_response_new_with_content(html->str);
}

static HtmxResponse *
quote_public(HtmxRequest *request, GHashTable *params, gpointer data)
{
	VentureWebServer *self = data;
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_QUOTE);
	g_autoptr(VentureEntity) quote = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *ip = venture_auth_remote_address(request);
	const gchar *token = g_hash_table_lookup(params, "token");
	gint state;
	if (!venture_web_module_enabled(self, "quotes")) return quote_error(404, "Not found");
	if (self->quote_limiter == NULL) self->quote_limiter = htmx_rate_limiter_new(30, 0.5);
	if (!htmx_rate_limiter_allow(self->quote_limiter, ip != NULL ? ip : "unknown"))
		return quote_error(429, "Try again later");
	if (token == NULL || strlen(token) != 64) return quote_error(404, "Not found");
	venture_query_add_filter_string(query, "acceptance-token", VENTURE_FILTER_OP_EQ, token, NULL);
	quote = venture_database_find_one(venture_context_get_database(self->context), query, &error);
	if (quote == NULL) return quote_error(404, "Not found");
	g_object_get(quote, "status", &state, NULL);
	if (state == VENTURE_QUOTE_DRAFT) return quote_error(404, "Not found");
	if (htmx_request_get_method(request) == HTMX_METHOD_POST)
	{
		g_autoptr(VentureEntity) action = VENTURE_ENTITY(venture_quote_action_new());
		g_autoptr(JsonNode) body = htmx_request_get_json(request, NULL);
		const gchar *by = htmx_request_get_form_value(request, "accepted_by");
		VentureActor actor;
		/* A second press or a reload of the answer: they did accept it. The
		 * route holds the writer turn, so a press sent at the same moment
		 * reads what the first one recorded. */
		if (state == VENTURE_QUOTE_ACCEPTED) return quote_accepted_page(self, quote);
		if (body != NULL && JSON_NODE_HOLDS_OBJECT(body))
			by = venture_json_object_get_string(json_node_get_object(body), "accepted_by", "");
		actor.kind = VENTURE_ACTOR_KIND_USER;
		actor.name = "public quote acceptance";
		actor.prompt = NULL;
		actor.request_id = NULL;
		actor.approved_by = NULL;
		venture_entity_set_organization_id(action, venture_entity_get_organization_id(quote));
		g_object_set(action, "quote-id", venture_entity_get_id(quote), "action", "accept",
			"expected-version", venture_entity_get_version(quote), "accepted-by", by, NULL);
		if (!venture_quote_service_execute(venture_database_get_quote_service(venture_context_get_database(self->context)),
			action, "web", ip, &actor, &error))
			return quote_error(400, "This quote cannot be accepted. Contact the sender.");
		return quote_accepted_page(self, quote);
	}
	return quote_document(self, quote, TRUE);
}

static HtmxResponse *
quote_route(HtmxRequest *request, GHashTable *params, gpointer data)
{
	VentureWebServer *self = data;
	g_autoptr(VentureEntity) quote = NULL;
	g_autoptr(VentureEntity) action = NULL;
	g_autoptr(VentureAuthPrincipal) principal = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) body = NULL;
	g_autoptr(JsonNode) result = NULL;
	const gchar *verb = g_hash_table_lookup(params, "action");
	const gchar *by;
	const gchar *reason;
	HtmxResponse *gate;
	VentureActor actor;
	gint64 id = g_ascii_strtoll(g_hash_table_lookup(params, "id"), NULL, 10);
	gboolean api = g_str_has_prefix(htmx_request_get_path(request), "/api/");
	gboolean staged = FALSE;
	if (!api)
	{
		gate = venture_web_ui_require_session(self, request);
		if (gate != NULL) return gate;
	}
	gate = venture_web_api_require(self, request, verb == NULL ? VENTURE_USER_ROLE_VIEWER : VENTURE_USER_ROLE_EDITOR);
	if (gate != NULL) return gate;
	gate = venture_web_require_module_api(self, "quotes");
	if (gate != NULL) return gate;
	quote = venture_database_get(venture_context_get_database(self->context), VENTURE_TYPE_QUOTE, id, &error);
	if (quote == NULL || venture_entity_is_deleted(quote))
	{
		if (error == NULL) g_set_error_literal(&error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND, "Quote not found");
		return venture_web_error_response(error);
	}
	if (verb == NULL) return quote_document(self, quote, FALSE);
	principal = venture_auth_authenticate(self->auth, request);
	venture_auth_to_actor(principal, &actor);
	body = htmx_request_get_json(request, NULL);
	by = htmx_request_get_form_value(request, "accepted_by");
	reason = htmx_request_get_form_value(request, "reason");
	if (body != NULL && JSON_NODE_HOLDS_OBJECT(body))
	{
		by = venture_json_object_get_string(json_node_get_object(body), "accepted_by", "");
		reason = venture_json_object_get_string(json_node_get_object(body), "reason", "");
	}
	action = VENTURE_ENTITY(venture_quote_action_new());
	venture_entity_set_organization_id(action, venture_entity_get_organization_id(quote));
	g_object_set(action, "quote-id", id, "action", verb, "expected-version", venture_entity_get_version(quote),
		"accepted-by", by, "reason", reason, NULL);
	if (!venture_confirmation_parse_stage_flag(htmx_request_get_query_param(request, "stage"), &staged, &error))
		return venture_web_error_response(error);
	if (staged)
		return venture_web_api_stage(self, action, NULL, principal, VENTURE_AUDIT_ACTION_CREATE);
	/* The page's "Send quote" promises an email. With no address to mail
	 * it is refused, as invoice Send is, and Share link is the way out. */
	if (!api && g_strcmp0(verb, "send") == 0)
	{
		g_autofree gchar *recipient = venture_quote_mail_recipient(venture_context_get_database(self->context), quote, &error);
		if (error != NULL) return venture_web_error_response(error);
		if (recipient == NULL)
		{
			venture_set_error_validation(&error, "customer",
				"This customer has no email address. Add one, or use Share link to mark the quote sent and copy the customer's link");
			return venture_web_error_response(error);
		}
	}
	if (!venture_quote_service_execute(venture_database_get_quote_service(venture_context_get_database(self->context)),
		action, "manual", NULL, &actor, &error))
	{
		VentureConfirmation *pending = venture_confirmation_store_find_quote_discount(
			venture_context_get_confirmations(self->context), quote);
		if (g_error_matches(error, VENTURE_ERROR, VENTURE_ERROR_AI_CONFIRMATION_REQUIRED) && pending != NULL)
		{
			g_autoptr(JsonBuilder) builder = json_builder_new();
			if (!api)
			{
				g_autofree gchar *destination = g_strdup_printf("/e/quote/%" G_GINT64_FORMAT, id);
				return venture_web_redirect_to(destination);
			}
			json_builder_begin_object(builder);
			json_builder_set_member_name(builder, "staged");
			json_builder_add_boolean_value(builder, TRUE);
			json_builder_set_member_name(builder, "confirmation");
			json_builder_add_value(builder, venture_confirmation_to_json(pending));
			json_builder_end_object(builder);
			result = json_builder_get_root(builder);
			return venture_web_json_response(result, 202);
		}
		return venture_web_error_response(error);
	}
	if (!api)
	{
		gint64 result_id = 0;
		g_autofree gchar *destination = NULL;
		g_object_get(action, "result-quote-id", &result_id, NULL);
		destination = g_strdup_printf("/e/quote/%" G_GINT64_FORMAT, result_id != 0 ? result_id : id);
		return venture_web_redirect_to(destination);
	}
	result = venture_serializable_to_json(VENTURE_SERIALIZABLE(action), FALSE);
	return venture_web_json_response(result, 200);
}

/*
 * What an accepted subscription quote led to, or the one step that starts
 * it: the page answers "did we put them on the plan?" before anything else.
 */
static void
quote_subscription_block(VentureWebServer *self, GString *html, VentureEntity *record)
{
	VentureDatabase *database = venture_context_get_database(self->context);
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GPtrArray) lines = NULL;
	gint64 id = venture_entity_get_id(record), subscription_id = 0;
	gint state = 0;
	guint i;
	gboolean proposes = FALSE;
	if (!venture_web_module_enabled(self, "billing")) return;
	g_object_get(record, "subscription-id", &subscription_id, "status", &state, NULL);
	if (subscription_id != 0)
	{
		g_autoptr(VentureEntity) sub = venture_database_get(database, VENTURE_TYPE_CUSTOMER_SUBSCRIPTION, subscription_id, NULL);
		g_autofree gchar *name = sub != NULL ? venture_entity_get_display_name(sub) : g_strdup_printf("#%" G_GINT64_FORMAT, subscription_id);
		g_string_append_printf(html, "<p>Started subscription <a href=\"/e/customer_subscription/%" G_GINT64_FORMAT "\">", subscription_id);
		venture_html_escape_append(html, name);
		g_string_append(html, "</a>.</p>");
		return;
	}
	query = venture_query_new(VENTURE_TYPE_QUOTE_LINE);
	venture_query_set_limit(query, 0);
	venture_query_add_filter_int(query, "quote-id", VENTURE_FILTER_OP_EQ, id, NULL);
	lines = venture_database_find(database, query, NULL);
	for (i = 0; lines != NULL && i < lines->len; i++)
	{
		gint64 price = 0;
		g_object_get(g_ptr_array_index(lines, i), "plan-price-id", &price, NULL);
		if (price != 0) proposes = TRUE;
	}
	if (!proposes) return;
	if (state == VENTURE_QUOTE_ACCEPTED)
		g_string_append_printf(html, "<form method=\"post\" action=\"/quotes/%" G_GINT64_FORMAT "/start-subscription\">"
			"<button>Start subscription</button> <span class=\"field-help\">Puts the customer on the quoted plan and "
			"seats; the subscription issues its own first invoice.</span></form>", id);
	else
		g_string_append(html, "<p class=\"field-help\">Once accepted, this quote starts a subscription on its plan line.</p>");
}

/*
 * The absolute customer link of a sent quote, or NULL. Built from the
 * configured public address, never the address this server happens to
 * listen on: a loopback link is no use on a customer's phone. The page
 * shows it, and the compose API returns it so an integration that mails
 * the customer itself can include it.
 */
static gchar *
quote_public_link(VentureWebServer *self, VentureEntity *record)
{
	g_autofree gchar *token = NULL, *relative = NULL, *public_url = NULL;
	gint state = 0;
	if (!VENTURE_IS_QUOTE(record)) return NULL;
	g_object_get(record, "status", &state, "acceptance-token", &token, NULL);
	if (state != VENTURE_QUOTE_SENT || venture_string_is_empty(token)) return NULL;
	g_object_get(venture_context_get_config(self->context), "server-base-url", &public_url, NULL);
	if (venture_string_is_empty(public_url)) return NULL;
	relative = g_strconcat("/q/", token, NULL);
	return g_uri_resolve_relative(public_url, relative, G_URI_FLAGS_NONE, NULL);
}

/*
 * A sent quote's customer link, to copy into a text or an email of the
 * owner's own, and a plain word when the send emailed nobody: a server
 * with no public address keeps the delivery for later and mails nothing.
 */
static void
quote_link_block(VentureWebServer *self, GString *html, VentureEntity *record)
{
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GPtrArray) deliveries = NULL;
	g_autofree gchar *token = NULL, *relative = NULL, *url = NULL;
	gboolean emailed = FALSE, unmailed = FALSE;
	gint state = 0;
	guint i;
	g_object_get(record, "status", &state, "acceptance-token", &token, NULL);
	if (state != VENTURE_QUOTE_SENT || venture_string_is_empty(token)) return;
	query = venture_query_new(VENTURE_TYPE_QUOTE_DELIVERY);
	venture_query_set_limit(query, 0);
	venture_query_set_organization(query, venture_entity_get_organization_id(record));
	venture_query_add_filter_int(query, "quote-id", VENTURE_FILTER_OP_EQ, venture_entity_get_id(record), NULL);
	deliveries = venture_database_find(venture_context_get_database(self->context), query, NULL);
	for (i = 0; deliveries != NULL && i < deliveries->len; i++)
	{
		g_autofree gchar *channel = NULL, *recipient = NULL;
		g_object_get(g_ptr_array_index(deliveries, i), "channel", &channel, "recipient", &recipient, NULL);
		if (g_strcmp0(channel, "email") != 0) continue;
		if (venture_string_is_empty(recipient)) unmailed = TRUE; else emailed = TRUE;
	}
	if (unmailed && !emailed)
		g_string_append(html, "<div class=\"banner banner-warn\" role=\"status\"><strong>Not emailed.</strong> "
			"This server has no public web address set, so no email went out. Copy the link below and send it to the customer yourself.</div>");
	relative = g_strconcat("/q/", token, NULL);
	url = quote_public_link(self, record);
	/* Shown as well as copied: the clipboard needs a secure context, and
	 * this server is often reached over plain http on a LAN. */
	g_string_append(html, "<div class=\"quote-link\"><label class=\"field-label\" for=\"quote-link\">Customer link</label>"
		"<input id=\"quote-link\" type=\"text\" readonly value=\"");
	venture_html_escape_append(html, url != NULL ? url : relative);
	g_string_append(html, "\"> <button type=\"button\" class=\"btn\" data-copy=\"");
	venture_html_escape_append(html, url != NULL ? url : relative);
	g_string_append(html, "\">Copy link</button>");
	if (url == NULL)
		g_string_append(html, "<p class=\"field-help\">This is the path on this server; set the server's public address "
			"so the link opens from a customer's phone.</p>");
	g_string_append(html, "</div>");
}

static void
quote_buttons(VentureWebServer *self, GString *html, VentureEntity *record)
{
	g_autofree gchar *mode = NULL;
	gint64 id, company = 0;
	gint state = 0;
	if (!VENTURE_IS_QUOTE(record)) return;
	id = venture_entity_get_id(record);
	{
		VentureConfirmation *pending = venture_confirmation_store_find_quote_discount(
			venture_context_get_confirmations(self->context), record);
		if (pending != NULL)
		{
			const gchar *confirmation_id = venture_confirmation_get_id(pending);
			JsonNode *diff = venture_confirmation_get_diff(pending);
			g_string_append(html, "<section class=\"banner banner-warn\"><h3>Pending discount approval</h3><p>The quote has not been sent. Another user in the configured approver role must decide.</p>");
			if (diff != NULL && JSON_NODE_HOLDS_OBJECT(diff))
			{
				g_string_append(html, "<p>");
				venture_html_escape_append(html, venture_json_object_get_string(json_node_get_object(diff), "reason", ""));
				g_string_append(html, "</p>");
			}
			g_string_append_printf(html,
				"<form method=\"post\" action=\"/api/v1/confirmations/%s/approve\"><input type=\"hidden\" name=\"quote_id\" value=\"%" G_GINT64_FORMAT "\"><button>Approve quote</button></form>"
				"<form method=\"post\" action=\"/api/v1/confirmations/%s/reject\"><input type=\"hidden\" name=\"quote_id\" value=\"%" G_GINT64_FORMAT "\"><label>Reason <input name=\"reason\" required></label><button>Reject discount</button></form></section>",
				confirmation_id, id, confirmation_id, id);
		}
	}
	quote_subscription_block(self, html, record);
	quote_link_block(self, html, record);
	g_object_get(record, "status", &state, "billing-mode", &mode, "company-id", &company, NULL);
	g_string_append_printf(html, "<p><a href=\"/quotes/%" G_GINT64_FORMAT "/print\">Print quote</a></p>", id);
	/* Only what applies to where the quote is: an accepted quote sent,
	 * accepted or declined again is a stale page waiting to be pressed. */
	if (state == VENTURE_QUOTE_DRAFT || state == VENTURE_QUOTE_SENT)
		g_string_append_printf(html,
			"<form method=\"post\" action=\"/quotes/%" G_GINT64_FORMAT "/send\"><button>Send quote</button></form>"
			"<form method=\"post\" action=\"/quotes/%" G_GINT64_FORMAT "/share\"><button>Share link</button>"
			" <span class=\"field-help\">Marks it sent without email and gives you the customer's link to text or paste.</span></form>"
			"<form method=\"post\" action=\"/quotes/%" G_GINT64_FORMAT "/accept\"><input name=\"accepted_by\" placeholder=\"Acceptor's full name\" required><button>Accept</button></form>"
			"<form method=\"post\" action=\"/quotes/%" G_GINT64_FORMAT "/decline\"><input name=\"reason\" placeholder=\"Reason\" required><button>Decline</button></form>",
			id, id, id, id);
	if (state != VENTURE_QUOTE_ACCEPTED && state != VENTURE_QUOTE_SUPERSEDED)
		g_string_append_printf(html,
			"<form method=\"post\" action=\"/quotes/%" G_GINT64_FORMAT "/revise\"><button>New revision</button></form>", id);
	/* Accepted: the next thing is the visit. */
	if (state == VENTURE_QUOTE_ACCEPTED && venture_web_module_enabled(self, "jobs"))
		g_string_append_printf(html,
			"<p><a class=\"btn btn-primary\" href=\"/e/job/new?company_id=%" G_GINT64_FORMAT "&amp;quote_id=%" G_GINT64_FORMAT "\">"
			"Book the job</a></p>", company, id);
	if (state == VENTURE_QUOTE_ACCEPTED && g_strcmp0(mode, "progress") == 0)
		g_string_append_printf(html,
			"<form method=\"post\" action=\"/api/v1/quotes/%" G_GINT64_FORMAT "/actions/progress_invoice\"><input name=\"percent\" value=\"50\"><button>Progress invoice</button></form>", id);
}
