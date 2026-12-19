/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <venture.h>
#include <string.h>

gboolean
venture_mail_support_save_comment(VentureDatabase *database, VentureEntity *comment,
	const VentureActor *actor,
	gboolean (*save_next)(VentureDatabase *, VentureEntity *,
	                      const VentureActor *, GError **), GError **error)
{
	g_autoptr(VentureEntity) ticket = NULL;
	g_autoptr(VentureEntity) account = NULL;
	g_autoptr(VentureEntity) inbound = NULL;
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(VentureMailMessage) message = NULL;
	g_autoptr(VentureMailMessage) queued = NULL;
	g_autofree gchar *recipient = NULL, *address = NULL, *title = NULL;
	g_autofree gchar *body = NULL, *subject = NULL, *message_id = NULL;
	g_autofree gchar *angle = NULL, *key = NULL, *html_body = NULL;
	gint64 ticket_id = 0, account_id = 0;
	gboolean internal = FALSE;
	gint kind = 0;
	gchar *cursor;
	if (venture_entity_is_persisted(comment) || actor == NULL ||
	    actor->kind == VENTURE_ACTOR_KIND_SYSTEM)
		return save_next(database, comment, actor, error);
	g_object_get(comment, "ticket-id", &ticket_id, "internal", &internal,
	             "body", &body, NULL);
	if (internal || ticket_id <= 0) return save_next(database, comment, actor, error);
	ticket = venture_database_get(database, VENTURE_TYPE_TICKET, ticket_id, error);
	if (!ticket) return error && *error ? FALSE : save_next(database, comment, actor, error);
	g_object_get(ticket, "support-account-id", &account_id,
	             "requester-email", &recipient, "title", &title,
	             "kind", &kind, NULL);
	if (account_id <= 0 || kind != VENTURE_TICKET_KIND_EXTERNAL ||
	    !recipient || !strchr(recipient, '@') || strpbrk(recipient, "\r\n,;<> "))
		return save_next(database, comment, actor, error);
	account = venture_database_get(database, VENTURE_TYPE_MAIL_ACCOUNT, account_id, error);
	if (!account || venture_entity_get_organization_id(account) !=
	                venture_entity_get_organization_id(ticket))
		return error && *error ? FALSE : save_next(database, comment, actor, error);
	g_object_get(account, "address", &address, NULL);
	if (!address || !*address) return save_next(database, comment, actor, error);
	query = venture_query_new(VENTURE_TYPE_MAIL_INBOUND);
	venture_query_set_organization(query, venture_entity_get_organization_id(ticket));
	venture_query_add_filter_int(query, "ticket-id", VENTURE_FILTER_OP_EQ,
	                            ticket_id, NULL);
	venture_query_add_filter_int(query, "duplicate-of-id", VENTURE_FILTER_OP_EQ,
	                            0, NULL);
	venture_query_add_order(query, "id", VENTURE_SORT_DESCENDING, NULL);
	venture_query_set_limit(query, 1);
	inbound = venture_database_find_one(database, query, error);
	if (error && *error) return FALSE;
	if (inbound) g_object_get(inbound, "message-id", &message_id, NULL);
	if (message_id && *message_id && !strpbrk(message_id, "<> \r\n,;") &&
	    strchr(message_id, '@'))
		angle = g_strdup_printf("<%s>", message_id);
	for (cursor = title; cursor && *cursor; cursor++)
		if (*cursor == '\r' || *cursor == '\n') *cursor = ' ';
	subject = g_strdup_printf("Re: [#%" G_GINT64_FORMAT "] %.800s",
	                          ticket_id, title ? title : "Support request");
	key = g_strdup_printf("support-comment:%s", venture_entity_get_uuid(comment));
	/*
	 * The reply is markdown. The HTML part is the same renderer a comment
	 * goes through, with no mention or #type/id resolver: a customer's mail
	 * must not name a colleague or leak a record's title. The plain part is
	 * the source as written, which reads as plain text and keeps its lines
	 * (venture_markdown_to_text() folds a body onto one line).
	 */
	html_body = venture_markdown_to_html(body, NULL);
	message = venture_mail_message_new();
	g_object_set(message,
	             "organization-id", venture_entity_get_organization_id(ticket),
	             "to", recipient, "reply-to", address, "sender-address", address,
	             "subject", subject, "text-body", body ? body : "", "html-body", html_body,
	             "in-reply-to", angle, "reply-references", angle,
	             "related-type", "ticket_comment", "idempotency-key", key, NULL);
	if (!venture_database_begin(database, error)) return FALSE;
	if (!save_next(database, comment, actor, error)) goto rollback;
	g_object_set(message, "related-id", venture_entity_get_id(comment), NULL);
	queued = venture_mail_outbox_enqueue(venture_database_get_mail_outbox(database),
	                                     message, actor, error);
	if (!queued) goto rollback;
	return venture_database_commit(database, error);
rollback:
	venture_database_rollback(database);
	return FALSE;
}
static gchar *invoice_html(VentureDatabase *db, VentureEntity *invoice, GError **error)
{
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_INVOICE_LINE);
	g_autoptr(GPtrArray) lines = NULL;
	g_autoptr(VentureMoney) total = NULL;
	g_autoptr(GString) html = g_string_new("<!doctype html><html><body><h1>Invoice ");
	g_autofree gchar *number = NULL, *terms = NULL;
	g_autoptr(GDateTime) issued = NULL, due = NULL;
	gint64 company_id;
	guint i;
	g_object_get(invoice, "number", &number, "terms", &terms, "issued-at", &issued, "due-at", &due, "company-id", &company_id, NULL);
	venture_query_set_organization(query, venture_entity_get_organization_id(invoice));
	venture_query_add_filter_int(query, "invoice-id", VENTURE_FILTER_OP_EQ, venture_entity_get_id(invoice), NULL);
	venture_query_add_order(query, "position", VENTURE_SORT_ASCENDING, NULL);
	lines = venture_database_find(db, query, error);
	if (!lines) return NULL;
	venture_html_escape_append(html, number);
	g_string_append(html, "</h1><p>");
	{
		g_autoptr(VentureEntity) company = venture_database_get(db, VENTURE_TYPE_COMPANY, company_id, error);
		g_autofree gchar *name = company ? venture_entity_get_display_name(company) : NULL;
		if (error && *error) return NULL;
		g_string_append(html, "Billed to: "); venture_html_escape_append(html, name);
	}
	if (issued) {
		g_autofree gchar *date = g_date_time_format(issued, "%Y-%m-%d");
		g_string_append(html, "<br>Issued: "); venture_html_escape_append(html, date);
	}
	if (due) {
		g_autofree gchar *date = g_date_time_format(due, "%Y-%m-%d");
		g_string_append(html, "<br>Due: "); venture_html_escape_append(html, date);
	}
	g_string_append(html, "</p><table><thead><tr><th>Description</th><th>Quantity</th><th>Unit price</th><th>Amount</th></tr></thead><tbody>");
	for (i = 0; i < lines->len; i++) {
		VentureInvoiceLine *line = g_ptr_array_index(lines, i);
		g_autoptr(VentureMoney) amount = venture_invoice_line_get_amount(line, error);
		g_autofree gchar *description = NULL, *formatted = NULL;
		g_autoptr(VentureMoney) unit = NULL;
		g_autoptr(JsonNode) json = venture_serializable_to_json(VENTURE_SERIALIZABLE(line), FALSE);
		if (!amount) return NULL;
		if (!total) total = venture_money_copy(amount);
		else {
			VentureMoney *sum = venture_money_add(total, amount, error);
			if (!sum) return NULL;
			venture_money_free(g_steal_pointer(&total)); total = sum;
		}
		g_object_get(line, "description", &description, NULL);
		formatted = venture_money_to_display_string(amount, TRUE);
		g_string_append(html, "<tr><td>"); venture_html_escape_append(html, description);
		g_string_append(html, "</td><td>");
		{
			JsonNode *quantity = json_object_get_member(json_node_get_object(json), "quantity");
			g_autofree gchar *value = quantity ? json_to_string(quantity, FALSE) : g_strdup("");
			venture_html_escape_append(html, value);
		}
		g_string_append(html, "</td><td>");
		g_object_get(line, "unit-price", &unit, NULL);
		if (unit) {
			g_autofree gchar *value = venture_money_to_display_string(unit, TRUE);
			venture_html_escape_append(html, value);
		}
		g_string_append(html, "</td><td>"); venture_html_escape_append(html, formatted);
		g_string_append(html, "</td></tr>");
	}
	g_string_append(html, "</tbody><tfoot><tr><th colspan=\"3\">Total</th><td>");
	if (total) {
		g_autofree gchar *formatted = venture_money_to_display_string(total, TRUE);
		venture_html_escape_append(html, formatted);
	}
	g_string_append(html, "</td></tr></tfoot></table><p>");
	venture_html_escape_append(html, terms);
	g_string_append(html, "</p></body></html>");
	return g_string_free(g_steal_pointer(&html), FALSE);
}
/* The customer an invoice is mailed to, refused when there is none. */
static gchar *invoice_recipient(VentureDatabase *db, VentureEntity *invoice, GError **error)
{
	g_autoptr(VentureEntity) company = NULL;
	g_autofree gchar *email = NULL;
	gint64 company_id, org = venture_entity_get_organization_id(invoice);
	gint status;
	g_object_get(invoice, "company-id", &company_id, "status", &status, NULL);
	company = venture_database_get(db, VENTURE_TYPE_COMPANY, company_id, error);
	if (!company || venture_entity_is_deleted(company)) {
		if (!error || !*error) g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND, "Invoice customer not found");
		return NULL;
	}
	g_object_get(company, "email", &email, NULL);
	if (venture_entity_get_organization_id(company) != org || !email || !*email) {
		venture_set_error_validation(error, "company", "Invoice needs a customer email in the same organization"); return NULL;
	}
	if (status == VENTURE_INVOICE_STATUS_VOID) {
		venture_set_error_validation(error, "invoice", "Cannot send a void invoice"); return NULL;
	}
	return g_steal_pointer(&email);
}
static VentureMailTemplate *invoice_template(VentureDatabase *db, gint64 org, gboolean *stored, GError **error)
{
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_MAIL_TEMPLATE);
	g_autoptr(VentureEntity) found = NULL;
	VentureMailTemplate *template;
	venture_query_set_organization(query, org);
	venture_query_add_filter_string(query, "name", VENTURE_FILTER_OP_EQ, "invoice", NULL);
	found = venture_database_find_one(db, query, error);
	if (error && *error) return NULL;
	*stored = found != NULL;
	if (found) return VENTURE_MAIL_TEMPLATE(g_steal_pointer(&found));
	template = venture_mail_template_new();
	g_object_set(template, "organization-id", org, "name", "invoice", "subject", "Invoice {number}",
		"text-body", "Please find invoice {number} below. {terms}", "html-body", "", NULL);
	return template;
}
/* The link for @invoice's email, or NULL when there is none. With an
 * account that can take the invoice it is the Pay now URL and *@pay is
 * TRUE. Otherwise it is the customer's invoice page, bound to no account,
 * which offers Pay once one is connected. The context's provider serves its
 * own organization; another organization's invoice is offered through that
 * organization's own account. */
static gchar *invoice_pay_url(VentureContext *context, VentureEntity *invoice, const VentureActor *actor,
	gboolean *pay, GError **error)
{
	VentureDatabase *db = venture_context_get_database(context);
	VentureStripeService *stripe = venture_context_get_stripe_service(context);
	g_autoptr(VentureStripeService) own = NULL;
	g_autofree gchar *base = NULL;
	gchar *url = NULL;
	*pay = FALSE;
	if (!venture_context_module_enabled(context, "stripe")) return NULL;
	g_object_get(venture_context_get_config(context), "server-base-url", &base, NULL);
	if (stripe) {
		url = venture_stripe_service_invoice_pay_url(stripe, invoice, base, actor, error);
		if (url || (error && *error)) { *pay = url != NULL; return url; }
	}
	own = venture_stripe_service_for_organization(db, venture_entity_get_organization_id(invoice),
		venture_context_get_stripe_transport(context), NULL);
	if (own) {
		url = venture_stripe_service_invoice_pay_url(own, invoice, base, actor, error);
		if (url || (error && *error)) { *pay = url != NULL; return url; }
	}
	return venture_stripe_service_invoice_page_url(db, invoice, base, actor, error);
}
/* A big button the customer cannot miss. Inline styles, because mail
 * clients drop style sheets. */
static gchar *pay_button_html(const gchar *url, const gchar *label)
{
	g_autoptr(GString) html = g_string_new("<p style=\"margin:24px 0\"><a href=\"");
	venture_html_escape_append(html, url);
	g_string_append(html, "\" style=\"display:inline-block;padding:16px 32px;background:#1a56db;color:#ffffff;"
		"font-size:20px;font-weight:bold;text-decoration:none;border-radius:6px\">");
	venture_html_escape_append(html, label);
	g_string_append(html, "</a></p>");
	return g_string_free(g_steal_pointer(&html), FALSE);
}
/* With @pay_url the button goes into the private bodies only: the stored
 * public copy is readable through the API and must not carry the bearer
 * link. The transport sends the private bodies. With @pay it reads Pay
 * now; otherwise it is the invoice page and reads View invoice. */
static VentureMailMessage *invoice_message_build(VentureContext *context, VentureEntity *invoice, const gchar *pay_url, gboolean pay, GError **error);
VentureMailMessage *venture_mail_invoice_message(VentureContext *context, VentureEntity *invoice, GError **error)
{
	return invoice_message_build(context, invoice, NULL, FALSE, error);
}
static VentureMailMessage *invoice_message_build(VentureContext *context, VentureEntity *invoice, const gchar *pay_url, gboolean pay, GError **error)
{
	VentureDatabase *db = venture_context_get_database(context);
	g_autoptr(VentureMailTemplate) template = NULL;
	g_autoptr(VentureMailMessage) message = NULL;
	g_autofree gchar *email = NULL, *html = NULL, *key = NULL;
	gint64 org = venture_entity_get_organization_id(invoice);
	gboolean stored = FALSE;
	email = invoice_recipient(db, invoice, error);
	if (!email) return NULL;
	template = invoice_template(db, org, &stored, error);
	if (!template) return NULL;
	message = venture_mail_template_render(template, invoice, error);
	if (!message) return NULL;
	html = invoice_html(db, invoice, error);
	if (!html) return NULL;
	key = g_strdup_printf("invoice:%s", venture_entity_get_uuid(invoice));
	{
		g_autofree gchar *intro = NULL, *body = NULL;
		g_object_get(message, "html-body", &intro, NULL);
		{
			g_autoptr(GString) composed = g_string_new(html);
			const gchar *start = strstr(html, "<body>");
			g_string_insert(composed, start ? start - html + 6 : 0, intro ? intro : "");
			body = g_string_free(g_steal_pointer(&composed), FALSE);
		}
		g_object_set(message, "to", email, "html-body", body, "idempotency-key", key,
			"related-type", "invoice", "related-id", venture_entity_get_id(invoice), NULL);
		if (pay_url) {
			const gchar *label = pay ? "Pay now" : "View invoice";
			g_autofree gchar *button = pay_button_html(pay_url, label), *text = NULL, *private_text = NULL;
			g_autoptr(GString) private_html = g_string_new(html);
			const gchar *start = strstr(html, "<body>");
			gsize at = start ? (gsize)(start - html) + 6 : 0;
			/* Above the line table, under the operator's own words. */
			g_string_insert(private_html, at, button);
			g_string_insert(private_html, at, intro ? intro : "");
			g_object_get(message, "text-body", &text, NULL);
			private_text = g_strdup_printf("%s\n\n%s: %s\n", text ? text : "", label, pay_url);
			g_object_set(message, "private-html-body", private_html->str, "private-text-body", private_text, NULL);
		}
	}
	/* The invoice itself, as a PDF the customer can print and file. */
	{
		g_autoptr(GBytes) pdf = venture_financial_documents_invoice_pdf(context, invoice, error);
		g_autoptr(JsonBuilder) builder = json_builder_new();
		g_autoptr(JsonNode) root = NULL;
		g_autofree gchar *name = NULL, *encoded = NULL, *attachments = NULL;
		gconstpointer bytes;
		gsize size;
		if (!pdf) return NULL;
		bytes = g_bytes_get_data(pdf, &size);
		encoded = g_base64_encode(bytes, size);
		name = venture_financial_documents_filename(invoice);
		json_builder_begin_array(builder);
		json_builder_begin_object(builder);
		json_builder_set_member_name(builder, "type"); json_builder_add_string_value(builder, "inline");
		json_builder_set_member_name(builder, "name"); json_builder_add_string_value(builder, name);
		json_builder_set_member_name(builder, "mime"); json_builder_add_string_value(builder, "application/pdf");
		json_builder_set_member_name(builder, "data"); json_builder_add_string_value(builder, encoded);
		json_builder_end_object(builder);
		json_builder_end_array(builder);
		root = json_builder_get_root(builder);
		attachments = json_to_string(root, FALSE);
		g_object_set(message, "attachments", attachments, NULL);
	}
	return g_steal_pointer(&message);
}
VentureMailMessage *venture_mail_send_invoice(VentureContext *context, gint64 org, gint64 invoice_id, const VentureActor *actor, GError **error)
{
	VentureDatabase *db = venture_context_get_database(context);
	VentureMailOutbox *outbox = venture_context_get_mail_outbox(context);
	VentureSettlementService *settlement = venture_settlement_service_get(db);
	g_autoptr(VentureEntity) invoice = NULL, existing = NULL;
	g_autoptr(VentureMailTemplate) template = NULL;
	g_autoptr(VentureMailMessage) message = NULL, queued = NULL;
	g_autoptr(VentureQuery) keys = NULL;
	g_autoptr(GDateTime) now = venture_time_now();
	g_autofree gchar *email = NULL, *key = NULL, *pay_url = NULL;
	gboolean stored = FALSE, pay = FALSE;
	gint status;
	if (!outbox || !venture_context_module_enabled(context, "invoicing")) {
		venture_set_error_validation(error, "mail", "Mail and invoicing modules must be enabled"); return NULL;
	}
	if (!venture_database_begin(db, error)) return NULL;
	invoice = venture_database_get(db, VENTURE_TYPE_INVOICE, invoice_id, error);
	if (!invoice || venture_entity_is_deleted(invoice)) { if (!error || !*error) g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND, "Invoice not found"); goto fail; }
	if (org <= 0 || venture_entity_get_organization_id(invoice) != org) {
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND, "Invoice not found"); goto fail;
	}
	key = g_strdup_printf("invoice:%s", venture_entity_get_uuid(invoice));
	keys = venture_query_new(VENTURE_TYPE_MAIL_MESSAGE);
	venture_query_set_organization(keys, org); venture_query_set_include_deleted(keys, TRUE);
	venture_query_add_filter_string(keys, "idempotency-key", VENTURE_FILTER_OP_EQ, key, NULL);
	existing = venture_database_find_one(db, keys, error);
	if (error && *error) goto fail;
	if (existing) {
		if (!venture_database_commit(db, error)) return NULL;
		return VENTURE_MAIL_MESSAGE(g_steal_pointer(&existing));
	}
	email = invoice_recipient(db, invoice, error);
	if (!email) goto fail;
	g_object_get(invoice, "status", &status, NULL);
	if (status == VENTURE_INVOICE_STATUS_DRAFT && !venture_settlement_service_transition(settlement, VENTURE_INVOICE(invoice), "sent", now, actor, error)) goto fail;
	/* The default template is saved on first use so the operator can edit
	 * it; the message is then built exactly as a preview builds it. */
	template = invoice_template(db, org, &stored, error);
	if (!template) goto fail;
	if (!stored && !venture_database_save(db, VENTURE_ENTITY(template), actor, error)) goto fail;
	/* After the transition, so the link is bound to the invoice as sent. */
	pay_url = invoice_pay_url(context, invoice, actor, &pay, error);
	if (!pay_url && error && *error) goto fail;
	message = invoice_message_build(context, invoice, pay_url, pay, error);
	if (!message) goto fail;
	queued = venture_mail_outbox_enqueue(outbox, message, actor, error);
	if (!queued || !venture_settlement_service_record_mail(settlement, VENTURE_INVOICE(invoice), actor, error)) goto fail;
	if (!venture_database_commit(db, error)) return NULL;
	return g_steal_pointer(&queued);
fail:
	venture_database_rollback(db);
	return NULL;
}

/* The queued message for @key, deleted rows included, or %NULL when there
 * is none. A query failure sets @error. */
static VentureEntity *
invoice_mail_by_key(VentureDatabase *db, gint64 org, const gchar *key, GError **error)
{
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_MAIL_MESSAGE);
	venture_query_set_organization(query, org);
	venture_query_set_include_deleted(query, TRUE);
	if (!venture_query_add_filter_string(query, "idempotency-key", VENTURE_FILTER_OP_EQ, key, error))
		return NULL;
	return venture_database_find_one(db, query, error);
}

/* *@any_email is an emailed Pay now link for @invoice. *@current is an
 * enabled one bound to this version or a newer one, so the button in the
 * last email still matches the invoice. */
static gboolean
invoice_email_link_state(VentureDatabase *db, VentureEntity *invoice,
	gboolean *any_email, gboolean *current, GError **error)
{
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_STRIPE_PAYMENT_LINK);
	g_autoptr(GPtrArray) rows = NULL;
	gint64 version = venture_entity_get_version(invoice);
	guint i;
	*any_email = FALSE;
	*current = FALSE;
	venture_query_set_limit(query, 0);
	venture_query_set_organization(query, venture_entity_get_organization_id(invoice));
	if (!venture_query_add_filter_int(query, "invoice-id", VENTURE_FILTER_OP_EQ,
		venture_entity_get_id(invoice), error))
		return FALSE;
	rows = venture_database_find(db, query, error);
	if (!rows)
		return FALSE;
	for (i = 0; i < rows->len; i++)
	{
		gint origin;
		gboolean enabled;
		gint64 link_version;
		g_object_get(g_ptr_array_index(rows, i), "origin", &origin, "enabled", &enabled,
			"invoice-version", &link_version, NULL);
		if (origin != VENTURE_STRIPE_PAYMENT_LINK_ORIGIN_EMAIL)
			continue;
		*any_email = TRUE;
		if (enabled && link_version >= version)
			*current = TRUE;
	}
	return TRUE;
}

static gchar *invoice_changes_since(VentureDatabase *db, VentureEntity *invoice, GDateTime *since);

gboolean
venture_mail_invoice_resend_due(VentureContext *context, VentureEntity *invoice, GError **error)
{
	VentureDatabase *db;
	g_autoptr(VentureEntity) prior = NULL;
	g_autofree gchar *key = NULL;
	gboolean any_email = FALSE;
	gboolean current = FALSE;
	gint status = 0;
	if (!context || !VENTURE_IS_ENTITY(invoice))
		return FALSE;
	g_object_get(invoice, "status", &status, NULL);
	if (status != VENTURE_INVOICE_STATUS_SENT && status != VENTURE_INVOICE_STATUS_PARTIALLY_PAID)
		return FALSE;
	db = venture_context_get_database(context);
	key = g_strdup_printf("invoice:%s", venture_entity_get_uuid(invoice));
	prior = invoice_mail_by_key(db, venture_entity_get_organization_id(invoice), key, error);
	if ((error && *error) || !prior)
		return FALSE;
	/* Without the Stripe module there are no emailed links to be stale:
	 * only the invoice's own changes can make a resend due. */
	if (venture_entity_registry_lookup(venture_entity_registry_get_default(), "stripe_payment_link") != G_TYPE_INVALID)
	{
		if (!invoice_email_link_state(db, invoice, &any_email, &current, error))
			return FALSE;
		if (any_email && !current)
			return TRUE;
	}
	/* Or the invoice itself changed since its latest letter, whether or
	 * not that letter carried a Pay link (VENTURE #661): the customer has
	 * a version that is no longer the invoice. */
	{
		g_autoptr(VentureQuery) letters = venture_query_new(VENTURE_TYPE_MAIL_MESSAGE);
		g_autoptr(VentureEntity) latest = NULL;
		g_autoptr(GDateTime) sent = NULL;
		g_autofree gchar *changes = NULL;
		venture_query_set_organization(letters, venture_entity_get_organization_id(invoice));
		venture_query_add_filter_string(letters, "related-type", VENTURE_FILTER_OP_EQ, "invoice", NULL);
		venture_query_add_filter_int(letters, "related-id", VENTURE_FILTER_OP_EQ, venture_entity_get_id(invoice), NULL);
		venture_query_add_order(letters, "id", VENTURE_SORT_DESCENDING, NULL);
		latest = venture_database_find_one(db, letters, error);
		if (latest == NULL)
			return FALSE;
		g_object_get(latest, "created-at", &sent, NULL);
		changes = invoice_changes_since(db, invoice, sent);
		return changes != NULL;
	}
}

/*
 * What changed on @invoice since @since, in words, from the audit log
 * (VENTURE #661): the invoice's own fields by their labels, and its lines
 * as one item. The letter that goes after an edit says what is new rather
 * than leaving the customer to compare two PDFs.
 */
static gchar *
invoice_changes_since(VentureDatabase *db, VentureEntity *invoice, GDateTime *since)
{
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_AUDIT_ENTRY);
	g_autoptr(VentureQuery) lines = venture_query_new(VENTURE_TYPE_INVOICE_LINE);
	g_autoptr(GPtrArray) entries = NULL;
	g_autoptr(GPtrArray) line_rows = NULL;
	g_autoptr(GPtrArray) names = g_ptr_array_new_with_free_func(g_free);
	g_autofree gchar *after = since != NULL ? venture_time_to_string(since) : NULL;
	gboolean lines_changed = FALSE;
	guint i;

	venture_query_add_filter_string(query, "target-type", VENTURE_FILTER_OP_EQ, "invoice", NULL);
	venture_query_add_filter_int(query, "target-id", VENTURE_FILTER_OP_EQ, venture_entity_get_id(invoice), NULL);
	if (after != NULL)
		venture_query_add_filter_string(query, "occurred-at", VENTURE_FILTER_OP_GT, after, NULL);
	venture_query_set_limit(query, 200);
	entries = venture_database_find(db, query, NULL);
	for (i = 0; entries != NULL && i < entries->len; i++)
	{
		g_autofree gchar *diff_text = NULL;
		g_autoptr(JsonNode) diff = NULL;
		GList *member;
		g_autoptr(GList) members = NULL;
		g_object_get(g_ptr_array_index(entries, i), "diff", &diff_text, NULL);
		diff = diff_text != NULL ? venture_json_parse(diff_text, NULL) : NULL;
		if (diff == NULL || !JSON_NODE_HOLDS_OBJECT(diff))
			continue;
		members = json_object_get_members(json_node_get_object(diff));
		for (member = members; member != NULL; member = member->next)
		{
			GParamSpec *spec = g_object_class_find_property(G_OBJECT_GET_CLASS(invoice), member->data);
			const gchar *label = spec != NULL ? g_param_spec_get_nick(spec) : member->data;
			guint j;
			gboolean seen = FALSE;
			/* Bookkeeping the customer never sees is not news to them. */
			if (g_str_has_suffix(member->data, "-at") && g_strcmp0(member->data, "due-at") != 0 &&
				g_strcmp0(member->data, "issued-at") != 0)
				continue;
			if (g_strcmp0(member->data, "status") == 0 || g_strcmp0(member->data, "version") == 0)
				continue;
			for (j = 0; j < names->len; j++)
				seen = seen || g_ascii_strcasecmp(g_ptr_array_index(names, j), label) == 0;
			if (!seen)
				g_ptr_array_add(names, g_ascii_strdown(label, -1));
		}
	}

	/* A line added, changed or removed after the last letter. */
	venture_query_add_filter_int(lines, "invoice-id", VENTURE_FILTER_OP_EQ, venture_entity_get_id(invoice), NULL);
	venture_query_set_include_deleted(lines, TRUE);
	venture_query_set_limit(lines, 0);
	line_rows = venture_database_find(db, lines, NULL);
	for (i = 0; line_rows != NULL && i < line_rows->len && !lines_changed; i++)
	{
		g_autoptr(GDateTime) updated = NULL;
		g_object_get(g_ptr_array_index(line_rows, i), "updated-at", &updated, NULL);
		lines_changed = since == NULL || (updated != NULL && g_date_time_compare(updated, since) > 0);
	}
	if (lines_changed)
		g_ptr_array_add(names, g_strdup("the lines"));
	if (names->len == 0)
		return NULL;
	g_ptr_array_add(names, NULL);
	return g_strjoinv(", ", (gchar **)names->pdata);
}

/*
 * The resend letter opens by saying it is an update: what changed and
 * the total now. Subject "Your invoice N was updated".
 */
static void
invoice_mark_updated(VentureContext *context, VentureMailMessage *message, VentureEntity *invoice,
	VentureEntity *previous_letter)
{
	VentureDatabase *db = venture_context_get_database(context);
	g_autoptr(GDateTime) since = NULL;
	g_autoptr(VentureMoney) balance = NULL;
	g_autofree gchar *number = NULL, *changes = NULL, *total = NULL, *lead = NULL;
	g_autofree gchar *subject = NULL, *text = NULL, *html = NULL, *private_text = NULL, *private_html = NULL;
	g_autofree gchar *escaped = NULL;
	g_autofree gchar *new_text = NULL, *new_html = NULL, *new_private_text = NULL, *new_private_html = NULL;

	if (previous_letter != NULL)
		g_object_get(previous_letter, "created-at", &since, NULL);
	g_object_get(invoice, "number", &number, NULL);
	changes = invoice_changes_since(db, invoice, since);
	balance = venture_settlement_service_invoice_balance(venture_settlement_service_get(db),
		venture_entity_get_id(invoice), NULL, NULL);
	total = balance != NULL ? venture_money_to_display_string(balance, TRUE) : NULL;
	lead = g_strdup_printf("This is an updated version of invoice %s.%s%s%s",
		number != NULL ? number : "",
		changes != NULL ? " What changed since we first sent it: " : "", changes != NULL ? changes : "",
		changes != NULL ? "." : "");
	if (total != NULL)
	{
		gchar *with_total = g_strdup_printf("%s Amount due now: %s.", lead, total);
		g_free(lead);
		lead = with_total;
	}
	subject = g_strdup_printf("Your invoice %s was updated", number != NULL ? number : "");
	g_object_get(message, "text-body", &text, "html-body", &html,
		"private-text-body", &private_text, "private-html-body", &private_html, NULL);
	escaped = g_markup_escape_text(lead, -1);
	new_text = g_strdup_printf("%s\n\n%s", lead, text != NULL ? text : "");
	new_html = html != NULL && *html != '\0' ? g_strdup_printf("<p>%s</p>%s", escaped, html) : NULL;
	new_private_text = private_text != NULL ? g_strdup_printf("%s\n\n%s", lead, private_text) : NULL;
	new_private_html = private_html != NULL ? g_strdup_printf("<p>%s</p>%s", escaped, private_html) : NULL;
	g_object_set(message, "subject", subject, "text-body", new_text, NULL);
	if (new_html != NULL)
		g_object_set(message, "html-body", new_html, NULL);
	if (new_private_text != NULL)
		g_object_set(message, "private-text-body", new_private_text, NULL);
	if (new_private_html != NULL)
		g_object_set(message, "private-html-body", new_private_html, NULL);
}

VentureMailMessage *
venture_mail_resend_invoice(VentureContext *context, gint64 org, gint64 invoice_id,
	const VentureActor *actor, GError **error)
{
	VentureDatabase *db = venture_context_get_database(context);
	VentureMailOutbox *outbox = venture_context_get_mail_outbox(context);
	VentureSettlementService *settlement = venture_settlement_service_get(db);
	g_autoptr(VentureEntity) invoice = NULL, prior = NULL, existing = NULL;
	g_autoptr(VentureMailMessage) message = NULL, queued = NULL;
	g_autofree gchar *plain = NULL, *versioned = NULL, *pay_url = NULL;
	gboolean pay = FALSE;
	gint64 version;
	gint status;
	if (!outbox || !venture_context_module_enabled(context, "invoicing"))
	{
		venture_set_error_validation(error, "mail", "Mail and invoicing modules must be enabled");
		return NULL;
	}
	if (!venture_database_begin(db, error))
		return NULL;
	invoice = venture_database_get(db, VENTURE_TYPE_INVOICE, invoice_id, error);
	if (!invoice || venture_entity_is_deleted(invoice) || org <= 0 ||
		venture_entity_get_organization_id(invoice) != org)
	{
		if (!error || !*error)
			g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND, "Invoice not found");
		goto fail;
	}
	/* The version the new button and the new key both bind to. Read it
	 * before minting, and do not issue again: Send already did. */
	g_object_get(invoice, "status", &status, NULL);
	version = venture_entity_get_version(invoice);
	plain = g_strdup_printf("invoice:%s", venture_entity_get_uuid(invoice));
	versioned = g_strdup_printf("invoice:%s:v%" G_GINT64_FORMAT, venture_entity_get_uuid(invoice), version);
	existing = invoice_mail_by_key(db, org, versioned, error);
	if (error && *error)
		goto fail;
	if (existing)
	{
		if (!venture_database_commit(db, error))
			return NULL;
		return VENTURE_MAIL_MESSAGE(g_steal_pointer(&existing));
	}
	prior = invoice_mail_by_key(db, org, plain, error);
	if (error && *error)
		goto fail;
	if (!prior)
	{
		venture_set_error_validation(error, "invoice", "Send the invoice before sending it again");
		goto fail;
	}
	if (status != VENTURE_INVOICE_STATUS_SENT && status != VENTURE_INVOICE_STATUS_PARTIALLY_PAID)
	{
		venture_set_error_validation(error, "invoice", "Send again is for an issued invoice that is still open");
		goto fail;
	}
	if (!venture_mail_invoice_resend_due(context, invoice, error))
	{
		if (!error || !*error)
			venture_set_error_validation(error, "invoice",
				"This invoice's emailed Pay now link is already current");
		goto fail;
	}
	/* Same retire-and-mint as a first Send, inside this transaction, so a
	 * failed enqueue puts the old button back. Without an account that can
	 * take it the new email links the invoice page instead; with no link
	 * at all the email still goes, without one. */
	pay_url = invoice_pay_url(context, invoice, actor, &pay, error);
	if (!pay_url && error && *error)
		goto fail;
	message = invoice_message_build(context, invoice, pay_url, pay, error);
	if (!message)
		goto fail;
	invoice_mark_updated(context, message, invoice, prior);
	g_object_set(message, "idempotency-key", versioned, NULL);
	queued = venture_mail_outbox_enqueue(outbox, message, actor, error);
	if (!queued || !venture_settlement_service_record_mail(settlement, VENTURE_INVOICE(invoice), actor, error))
		goto fail;
	if (!venture_database_commit(db, error))
		return NULL;
	return g_steal_pointer(&queued);
fail:
	venture_database_rollback(db);
	return NULL;
}

/* --- Previews ---------------------------------------------------------------- */

static VentureEntity *preview_source(VentureContext *context, GType type, gint64 org, gint64 id, const gchar *what, GError **error)
{
	VentureEntity *row = venture_database_get(venture_context_get_database(context), type, id, NULL);
	if (!row || venture_entity_is_deleted(row) || venture_entity_get_organization_id(row) != org) {
		g_clear_object(&row);
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND, "%s not found", what);
	}
	return row;
}
static VentureMailMessage *invoice_preview(VentureContext *context, gint64 org, gint64 id, GDateTime *now,
	GPtrArray *notes, GError **error)
{
	g_autoptr(VentureEntity) invoice = preview_source(context, VENTURE_TYPE_INVOICE, org, id, "Invoice", error);
	gint status = 0;
	(void)now;
	if (!invoice) return NULL;
	g_object_get(invoice, "status", &status, NULL);
	if (status == VENTURE_INVOICE_STATUS_DRAFT && notes)
		g_ptr_array_add(notes, g_strdup("This invoice is a draft: sending issues it first, which can change the dates shown."));
	return venture_mail_invoice_message(context, invoice, error);
}
VentureMailMessage *venture_mail_user_message(VentureEntity *user, gboolean reset)
{
	VentureMailMessage *message = venture_mail_message_new();
	g_autofree gchar *email = NULL, *key = NULL;
	g_object_get(user, "email", &email, NULL);
	key = g_strdup_printf("user:%s:%s:%" G_GINT64_FORMAT, venture_entity_get_uuid(user), reset ? "reset" : "welcome", venture_entity_get_version(user));
	g_object_set(message, "organization-id", venture_entity_get_organization_id(user), "to", email,
		"subject", reset ? "Your password was reset" : "Welcome to Venture",
		"text-body", reset ? "Your Venture password was changed. Contact your administrator if you did not request this change." : "Your Venture account is ready. Contact your administrator for sign-in instructions.",
		"idempotency-key", key, "related-type", "user", "related-id", venture_entity_get_id(user), NULL);
	return message;
}
static VentureMailMessage *account_preview(VentureContext *context, gint64 org, gint64 id, gboolean reset, GError **error)
{
	g_autoptr(VentureEntity) user = preview_source(context, VENTURE_TYPE_USER, org, id, "User", error);
	g_autofree gchar *email = NULL;
	if (!user) return NULL;
	g_object_get(user, "email", &email, NULL);
	if (venture_string_is_empty(email)) {
		venture_set_error_validation(error, "email", "This user has no email address, so no account mail is sent");
		return NULL;
	}
	return venture_mail_user_message(user, reset);
}
static VentureMailMessage *welcome_preview(VentureContext *context, gint64 org, gint64 id, GDateTime *now,
	GPtrArray *notes, GError **error)
{
	(void)now; (void)notes;
	return account_preview(context, org, id, FALSE, error);
}
static VentureMailMessage *reset_preview(VentureContext *context, gint64 org, gint64 id, GDateTime *now,
	GPtrArray *notes, GError **error)
{
	(void)now; (void)notes;
	return account_preview(context, org, id, TRUE, error);
}
static const VentureMailPreviewKind invoice_kind = {
	"invoice", "Invoice", "invoicing", "invoice", "invoice", FALSE, invoice_preview
};
static const VentureMailPreviewKind welcome_kind = {
	"account-welcome", "Account welcome", "mail", "user", "user", FALSE, welcome_preview
};
static const VentureMailPreviewKind reset_kind = {
	"account-password-change", "Password change notice", "mail", "user", "user", FALSE, reset_preview
};
void venture_mail_consumers_preview_register(void)
{
	venture_mail_preview_register(&invoice_kind);
	venture_mail_preview_register(&welcome_kind);
	venture_mail_preview_register(&reset_kind);
}
