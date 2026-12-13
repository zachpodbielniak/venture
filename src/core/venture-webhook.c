/*
 * venture-webhook.c - Telling something outside that a record changed
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "venture.h"
#include "core/venture-fiber-private.h"

#include <libsoup/soup.h>
#include <string.h>

/* How much of an answer is worth keeping: enough to read an error page's
 * first line, not enough to store somebody's whole HTML. */
#define VENTURE_WEBHOOK_EXCERPT (600)

/* A delivery that has not answered in this long is a delivery that is not
 * coming. Short, because these fire on the write path's heels and a slow
 * endpoint should not pile requests up behind it. */
#define VENTURE_WEBHOOK_TIMEOUT (15)

/* The sealed member beside a push token that records the origin it was
 * set for. Never shown and never sent anywhere. */
#define VENTURE_WEBHOOK_BOUND_ORIGIN "x-bound-origin"

/* The longest push token taken: Gotify's are 15 characters and ntfy's 32;
 * anything near this is not a token. */
#define VENTURE_WEBHOOK_MAX_TOKEN (512)

/* What a push says when somebody presses Test. */
#define VENTURE_WEBHOOK_TEST_TITLE "VENTURE"
#define VENTURE_WEBHOOK_TEST_MESSAGE "A test from VENTURE: this webhook reaches you."

/*
 * The types no webhook hears about.
 *
 * A delivery record about a delivery would fire a webhook about a
 * webhook, which is the obvious loop; the rest are bookkeeping whose
 * changes say nothing an outside system could act on, and two of them
 * -- chat and the audit log -- are things nobody outside should be
 * handed wholesale.
 */
static gboolean
venture_webhook_type_is_quiet(const gchar *type_name)
{
	static const gchar *const quiet[] = {
		"webhook", "webhook_delivery", "notification", "watch",
		"audit_entry", "chat_thread", "chat_message", "kb_chunk",
		"kb_link", "federation_replica", "federation_peer", "federation_grant", "api_token", "user", NULL
	};
	gsize i;

	if (NULL == type_name)
		return TRUE;

	for (i = 0; NULL != quiet[i]; i++)
	{
		if (0 == g_strcmp0(quiet[i], type_name))
			return TRUE;
	}

	return FALSE;
}

gchar *
venture_webhook_event_name(
	const gchar		*target_type,
	VentureAuditAction	 action
){
	const gchar *verb;

	if (venture_string_is_empty(target_type))
		return NULL;

	switch (action)
	{
	case VENTURE_AUDIT_ACTION_CREATE: verb = "created"; break;
	case VENTURE_AUDIT_ACTION_UPDATE: verb = "updated"; break;
	case VENTURE_AUDIT_ACTION_DELETE: verb = "deleted"; break;
	default:                          return NULL;
	}

	return g_strdup_printf("%s.%s", target_type, verb);
}

gboolean
venture_webhook_matches(
	const gchar	*events,
	const gchar	*event
){
	g_auto(GStrv) patterns = NULL;
	gsize i;

	if (venture_string_is_empty(event))
		return FALSE;

	/* Nothing named is a webhook nobody has narrowed yet. */
	if (venture_string_is_empty(events))
		return TRUE;

	patterns = g_strsplit(events, ",", -1);

	for (i = 0; NULL != patterns[i]; i++)
	{
		g_autofree gchar *pattern = NULL;

		pattern = g_strstrip(g_strdup(patterns[i]));

		if (venture_string_is_empty(pattern))
			continue;

		if (0 == g_strcmp0(pattern, "*"))
			return TRUE;

		if (0 == g_ascii_strcasecmp(pattern, event))
			return TRUE;

		/* "ticket.*" wants every action on a ticket. */
		if (g_str_has_suffix(pattern, ".*"))
		{
			g_autofree gchar *prefix = NULL;

			prefix = g_strndup(pattern, strlen(pattern) - 1);

			if (g_str_has_prefix(event, prefix))
				return TRUE;
		}
	}

	return FALSE;
}

/* --- The body -------------------------------------------------------------- */

/* The record's address on this install: a comment's is its permalink,
 * which lands on its record's page at the comment for whoever may read
 * it. NULL for no record. */
static gchar *
venture_webhook_record_path(
	const gchar	*target_type,
	gint64		 target_id
){
	if (venture_string_is_empty(target_type) || (0 == target_id))
		return NULL;

	return (0 == g_strcmp0(target_type, "comment"))
		? venture_comment_permalink(target_id)
		: g_strdup_printf("/e/%s/%" G_GINT64_FORMAT, target_type, target_id);
}

/*
 * What goes over the wire. The envelope is always the same shape -- the
 * event, a delivery id the far end can deduplicate on, when, which
 * webhook, and which record -- so a receiver can route on it without
 * knowing VENTURE's types. The record itself rides along only when the
 * webhook asks for it, because a body is a copy of business data leaving
 * the building and that should be a decision rather than a default.
 */
static gchar *
venture_webhook_build_body(
	VentureContext		*context,
	VentureEntity		*webhook,
	const gchar		*event,
	const gchar		*delivery_id,
	const gchar		*target_type,
	gint64			 target_id,
	const gchar		*target_label,
	const gchar		*actor,
	const gchar * const	*changes
){
	g_autoptr(JsonBuilder) builder = NULL;
	g_autoptr(JsonNode) node = NULL;
	g_autoptr(GDateTime) now = NULL;
	g_autofree gchar *when = NULL;
	g_autofree gchar *name = NULL;
	gboolean include = FALSE;

	g_object_get(webhook, "name", &name, "include-record", &include, NULL);
	now = venture_time_now();
	when = venture_time_to_string(now);

	builder = json_builder_new();
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "event");
	json_builder_add_string_value(builder, event);
	json_builder_set_member_name(builder, "delivery");
	json_builder_add_string_value(builder, delivery_id);
	json_builder_set_member_name(builder, "occurred_at");
	json_builder_add_string_value(builder, when);
	json_builder_set_member_name(builder, "actor");

	if (!venture_string_is_empty(actor))
		json_builder_add_string_value(builder, actor);
	else
		json_builder_add_null_value(builder);

	json_builder_set_member_name(builder, "webhook");
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "id");
	json_builder_add_int_value(builder, venture_entity_get_id(webhook));
	json_builder_set_member_name(builder, "name");
	json_builder_add_string_value(builder, name);
	json_builder_end_object(builder);

	json_builder_set_member_name(builder, "record");
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "type");
	json_builder_add_string_value(builder, target_type);
	json_builder_set_member_name(builder, "id");
	json_builder_add_int_value(builder, target_id);
	json_builder_set_member_name(builder, "label");

	if (!venture_string_is_empty(target_label))
		json_builder_add_string_value(builder, target_label);
	else
		json_builder_add_null_value(builder);

	json_builder_set_member_name(builder, "url");

	if (!venture_string_is_empty(target_type) && (0 != target_id))
	{
		g_autofree gchar *url = NULL;

		url = venture_webhook_record_path(target_type, target_id);
		json_builder_add_string_value(builder, url);
	}
	else
	{
		json_builder_add_null_value(builder);
	}

	json_builder_end_object(builder);

	/*
	 * On an update, which fields changed -- by name, never by value: the
	 * audit diff the names come from holds the values, and a body posted
	 * to somebody else's server carries record data only when the
	 * webhook asked for it (include_record, below). A receiver that
	 * mirrors records reads this to decide whether the change is one it
	 * cares about, and fetches the record if it does. Absent on a create,
	 * a delete or a restore, where the whole record is the change.
	 */
	if (NULL != changes)
	{
		guint c;

		json_builder_set_member_name(builder, "changes");
		json_builder_begin_array(builder);
		for (c = 0; NULL != changes[c]; c++)
			json_builder_add_string_value(builder, changes[c]);
		json_builder_end_array(builder);
	}

	json_builder_set_member_name(builder, "data");

	if (include && !venture_string_is_empty(target_type) && (0 != target_id))
	{
		g_autoptr(VentureEntity) record = NULL;
		GType entity_type;

		entity_type = venture_entity_registry_lookup_any(
			venture_context_get_entity_registry(context), target_type);

		if (G_TYPE_INVALID != entity_type)
			record = venture_database_get(
				venture_context_get_database(context), entity_type, target_id,
				NULL);

		/*
		 * Never with sensitive fields. The flag exists so a password
		 * hash and a forge token stay out of a response; a body posted
		 * to somebody else's server is the last place to make an
		 * exception.
		 */
		if (NULL != record)
			json_builder_add_value(builder,
				venture_serializable_to_json(VENTURE_SERIALIZABLE(record),
				                             FALSE));
		else
			json_builder_add_null_value(builder);
	}
	else
	{
		json_builder_add_null_value(builder);
	}

	json_builder_end_object(builder);
	node = json_builder_get_root(builder);

	return venture_json_to_string(node, TRUE);
}

/* --- Push formats: gotify and ntfy ------------------------------------------- */

/*
 * @url's origin -- scheme, host and a port other than the scheme's own --
 * in lower case, or NULL when it is not an http(s) address without
 * credentials. @strict also refuses a path, query or fragment: what an
 * allowlist entry must look like, so an entry that could never match is
 * not mistaken for one that does.
 */
static gchar *
venture_webhook_origin(
	const gchar	*url,
	gboolean	 strict
){
	g_autoptr(GUri) uri = NULL;
	g_autofree gchar *scheme = NULL;
	g_autofree gchar *host = NULL;
	g_autofree gchar *port_text = NULL;
	gboolean literal;
	const gchar *path;
	gint port;

	if (venture_string_is_empty(url))
		return NULL;

	uri = g_uri_parse(url, G_URI_FLAGS_NONE, NULL);

	if ((NULL == uri) || (NULL == g_uri_get_scheme(uri)) || venture_string_is_empty(g_uri_get_host(uri)) ||
	    (NULL != g_uri_get_userinfo(uri)))
		return NULL;

	scheme = g_ascii_strdown(g_uri_get_scheme(uri), -1);

	if ((0 != g_strcmp0(scheme, "http")) && (0 != g_strcmp0(scheme, "https")))
		return NULL;

	path = g_uri_get_path(uri);

	if (strict && ((!venture_string_is_empty(path) && (0 != g_strcmp0(path, "/"))) ||
	               (NULL != g_uri_get_query(uri)) || (NULL != g_uri_get_fragment(uri))))
		return NULL;

	host = g_ascii_strdown(g_uri_get_host(uri), -1);
	port = g_uri_get_port(uri);
	literal = (NULL != strchr(host, ':'));

	if ((port > 0) && !((0 == g_strcmp0(scheme, "http")) && (80 == port)) &&
	    !((0 == g_strcmp0(scheme, "https")) && (443 == port)))
		port_text = g_strdup_printf(":%d", port);

	/* An IPv6 literal comes back from GUri without its brackets. */
	return g_strdup_printf("%s://%s%s%s%s", scheme, literal ? "[" : "", host, literal ? "]" : "",
	                       (NULL != port_text) ? port_text : "");
}

/* Whether @origin is one of webhooks.allowed_origins. Deny by default:
 * an empty list allows nothing. */
static gboolean
venture_webhook_origin_allowed(
	VentureContext	*context,
	const gchar	*origin
){
	g_autofree gchar *configured = NULL;
	g_auto(GStrv) entries = NULL;
	guint i;

	g_object_get(venture_context_get_config(context), "webhooks-allowed-origins", &configured, NULL);
	entries = g_strsplit((NULL != configured) ? configured : "", ",", -1);

	for (i = 0; NULL != entries[i]; i++)
	{
		g_autofree gchar *entry = venture_webhook_origin(g_strstrip(entries[i]), TRUE);

		if ((NULL != entry) && (0 == g_strcmp0(entry, origin)))
			return TRUE;
	}

	return FALSE;
}

/* The credential store's name for a webhook's token. */
static gchar *
venture_webhook_token_key(VentureEntity *webhook)
{
	return g_strconcat("webhook-", venture_entity_get_uuid(webhook), NULL);
}

/*
 * The webhook's sealed token and the origin it was set for, or FALSE with
 * neither set when it has none (or the store has no key to open it with:
 * absent configuration fails closed, as everywhere). Read as the system:
 * this is the trusted adapter boundary, and a delivery runs under whoever
 * happened to write the record that fired it.
 */
static gboolean
venture_webhook_token(
	VentureContext	 *context,
	VentureEntity	 *webhook,
	gchar		**out_token,
	gchar		**out_origin,
	GError		**error
){
	g_autoptr(VentureAccessScope) internal = NULL;
	g_autoptr(VentureIntegrationConnection) binding = NULL;
	g_autoptr(GError) lookup_error = NULL;
	g_autoptr(JsonNode) values = NULL;
	g_autofree gchar *key = NULL;
	VentureIntegrationService *integrations;
	VentureDatabase *database;
	JsonObject *object;

	*out_token = NULL;
	*out_origin = NULL;
	database = venture_context_get_database(context);
	internal = venture_access_policy_enter(venture_database_get_access_policy(database), NULL);
	integrations = venture_integration_service_get(database);
	key = venture_webhook_token_key(webhook);
	binding = venture_integration_service_find(integrations, venture_entity_get_organization_id(webhook),
	                                           key, &lookup_error);

	if (NULL == binding)
	{
		if ((NULL != lookup_error) && !g_error_matches(lookup_error, VENTURE_ERROR, VENTURE_ERROR_CONFIG))
		{
			g_propagate_error(error, g_steal_pointer(&lookup_error));
			return FALSE;
		}

		return TRUE;
	}

	values = venture_integration_service_resolve_version(integrations,
		venture_entity_get_organization_id(webhook), venture_entity_get_id(VENTURE_ENTITY(binding)),
		venture_entity_get_version(VENTURE_ENTITY(binding)), FALSE, error);

	if (NULL == values)
		return FALSE;

	if (!JSON_NODE_HOLDS_OBJECT(values))
		return TRUE;

	object = json_node_get_object(values);
	*out_token = g_strdup(venture_json_object_get_string(object, "token", NULL));
	*out_origin = g_strdup(venture_json_object_get_string(object, VENTURE_WEBHOOK_BOUND_ORIGIN, NULL));

	return TRUE;
}

/* @text with every occurrence of @secret masked: a far end may echo the
 * header it was sent in an error page, and the excerpt is kept. */
static gchar *
venture_webhook_redact(
	const gchar	*text,
	const gchar	*secret
){
	g_auto(GStrv) parts = NULL;

	if ((NULL == text) || venture_string_is_empty(secret))
		return g_strdup(text);

	parts = g_strsplit(text, secret, -1);

	return g_strjoinv("[redacted]", parts);
}

/* What a person calls what happened: "Alert hit", "Ticket updated". */
static gchar *
venture_webhook_push_title(
	VentureContext	*context,
	const gchar	*event,
	const gchar	*target_type
){
	g_autofree gchar *label = NULL;
	GType type;

	if (0 == g_strcmp0(event, "webhook.test"))
		return g_strdup(VENTURE_WEBHOOK_TEST_TITLE);

	type = venture_entity_registry_lookup_any(venture_context_get_entity_registry(context), target_type);
	label = (G_TYPE_INVALID != type) ? venture_entity_type_dup_label(type, FALSE) : g_strdup(target_type);

	if (g_str_has_suffix(event, ".updated"))
		return g_strconcat(label, " updated", NULL);

	if (g_str_has_suffix(event, ".deleted"))
		return g_strconcat(label, " deleted", NULL);

	return g_steal_pointer(&label);
}

/* The record's full address, when server.base_url says where this install
 * is; NULL otherwise -- a path alone opens nothing on a phone. */
static gchar *
venture_webhook_push_link(
	VentureContext	*context,
	const gchar	*target_type,
	gint64		 target_id
){
	g_autofree gchar *base = NULL;
	g_autofree gchar *path = NULL;

	g_object_get(venture_context_get_config(context), "server-base-url", &base, NULL);
	path = venture_webhook_record_path(target_type, target_id);

	if (venture_string_is_empty(base) || (NULL == path) ||
	    !(g_str_has_prefix(base, "https://") || g_str_has_prefix(base, "http://")))
		return NULL;

	while (g_str_has_suffix(base, "/"))
		base[strlen(base) - 1] = '\0';

	return g_strconcat(base, path, NULL);
}

/*
 * A push's request: the address (gotify's /message under the server's
 * URL, ntfy's topic as written), the body, the token as the service wants
 * it, and no redirect followed -- a 302 would carry the token to a host
 * the response chose. The origin is held to webhooks.allowed_origins and
 * to the one the token was set for, so whoever edits the URL afterwards
 * cannot point the token somewhere else.
 */
static SoupMessage *
venture_webhook_push_message(
	VentureContext		 *context,
	VentureEntity		 *webhook,
	VentureWebhookFormat	  format,
	const gchar		 *url,
	const gchar		 *event,
	const gchar		 *target_type,
	gint64			  target_id,
	const gchar		 *target_label,
	gchar			**out_body,
	gchar			**out_token,
	GError			**error
){
	g_autofree gchar *origin = NULL;
	g_autofree gchar *token = NULL;
	g_autofree gchar *bound = NULL;
	g_autofree gchar *title = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *link = NULL;
	g_autofree gchar *address = NULL;
	g_autofree gchar *body = NULL;
	g_autoptr(GBytes) bytes = NULL;
	SoupMessage *message;
	SoupMessageHeaders *headers;
	gint64 priority = 0;

	origin = venture_webhook_origin(url, FALSE);

	if (NULL == origin)
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
		            "\"%s\" is not an http(s) address a push can be sent to", url);
		return NULL;
	}

	if (!venture_webhook_origin_allowed(context, origin))
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG,
		            "%s is not on webhooks.allowed_origins (VENTURE_WEBHOOKS_ALLOWED_ORIGINS), so "
		            "no push goes there", origin);
		return NULL;
	}

	if (!venture_webhook_token(context, webhook, &token, &bound, error))
		return NULL;

	if (venture_string_is_empty(token) && (VENTURE_WEBHOOK_FORMAT_GOTIFY == format))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG,
		                    "A gotify webhook needs its application token: set it on the Webhooks "
		                    "page or with venturectl webhook token ID");
		return NULL;
	}

	if (!venture_string_is_empty(token) && (0 != g_strcmp0(bound, origin)))
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG,
		            "The token was set for %s and the webhook now posts to %s: set the token "
		            "again to send it there", !venture_string_is_empty(bound) ? bound : "no address",
		            origin);
		return NULL;
	}

	g_object_get(webhook, "priority", &priority, NULL);
	title = venture_webhook_push_title(context, event, target_type);
	link = venture_webhook_push_link(context, target_type, target_id);

	if (0 == g_strcmp0(event, "webhook.test"))
		text = g_strdup(VENTURE_WEBHOOK_TEST_MESSAGE);
	else if (!venture_string_is_empty(target_label))
		text = g_strdup(target_label);
	else
		text = g_strdup_printf("%s #%" G_GINT64_FORMAT, title, target_id);

	if (VENTURE_WEBHOOK_FORMAT_GOTIFY == format)
	{
		g_autoptr(JsonBuilder) builder = json_builder_new();
		g_autoptr(JsonNode) node = NULL;
		g_autofree gchar *base = g_strdup(url);

		while (g_str_has_suffix(base, "/"))
			base[strlen(base) - 1] = '\0';

		address = g_str_has_suffix(base, "/message") ? g_strdup(base) : g_strconcat(base, "/message", NULL);

		json_builder_begin_object(builder);
		json_builder_set_member_name(builder, "title");
		json_builder_add_string_value(builder, title);
		json_builder_set_member_name(builder, "message");

		if (NULL != link)
		{
			g_autofree gchar *with_link = g_strdup_printf("%s\n%s", text, link);

			json_builder_add_string_value(builder, with_link);
		}
		else
		{
			json_builder_add_string_value(builder, text);
		}

		json_builder_set_member_name(builder, "priority");
		json_builder_add_int_value(builder, (priority > 0) ? CLAMP(priority, 1, 10) : 5);

		/* A tap on the notification opens the record. */
		if (NULL != link)
		{
			json_builder_set_member_name(builder, "extras");
			json_builder_begin_object(builder);
			json_builder_set_member_name(builder, "client::notification");
			json_builder_begin_object(builder);
			json_builder_set_member_name(builder, "click");
			json_builder_begin_object(builder);
			json_builder_set_member_name(builder, "url");
			json_builder_add_string_value(builder, link);
			json_builder_end_object(builder);
			json_builder_end_object(builder);
			json_builder_end_object(builder);
		}

		json_builder_end_object(builder);
		node = json_builder_get_root(builder);
		body = venture_json_to_string(node, FALSE);
	}
	else
	{
		address = g_strdup(url);
		body = g_strdup(text);
	}

	message = soup_message_new(SOUP_METHOD_POST, address);

	if (NULL == message)
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
		            "\"%s\" is not a URL anything can be posted to", address);
		return NULL;
	}

	soup_message_add_flags(message, SOUP_MESSAGE_NO_REDIRECT);
	headers = soup_message_get_request_headers(message);
	bytes = g_bytes_new(body, strlen(body));

	if (VENTURE_WEBHOOK_FORMAT_GOTIFY == format)
	{
		soup_message_set_request_body_from_bytes(message, "application/json", bytes);
		soup_message_headers_append(headers, "X-Gotify-Key", token);
	}
	else
	{
		g_autofree gchar *level = g_strdup_printf("%" G_GINT64_FORMAT,
		                                          (priority > 0) ? CLAMP((priority + 1) / 2, 1, 5) : 3);

		soup_message_set_request_body_from_bytes(message, "text/plain; charset=utf-8", bytes);
		soup_message_headers_append(headers, "Title", title);
		soup_message_headers_append(headers, "Priority", level);

		if (NULL != link)
			soup_message_headers_append(headers, "Click", link);

		if (!venture_string_is_empty(token))
		{
			g_autofree gchar *bearer = g_strconcat("Bearer ", token, NULL);

			soup_message_headers_append(headers, "Authorization", bearer);
		}
	}

	*out_body = g_steal_pointer(&body);
	*out_token = g_steal_pointer(&token);

	return message;
}

/*
 * The request a delivery makes, in the webhook's format: VENTURE's
 * envelope signed with the webhook's secret, or a push. @out_body is what
 * the delivery record keeps (never a token); @out_token, for a push, is
 * what to mask in whatever comes back. One function for a delivery and
 * for Test, so Test tries exactly what a delivery would send.
 */
static SoupMessage *
venture_webhook_build_message(
	VentureContext		 *context,
	VentureEntity		 *webhook,
	const gchar		 *event,
	const gchar		 *delivery_id,
	const gchar		 *target_type,
	gint64			  target_id,
	const gchar		 *target_label,
	const gchar		 *actor,
	const gchar * const	 *changes,
	gchar			**out_body,
	gchar		**out_token,
	GError		**error
){
	g_autofree gchar *url = NULL;
	g_autofree gchar *secret = NULL;
	g_autofree gchar *body = NULL;
	g_autoptr(GBytes) bytes = NULL;
	SoupMessageHeaders *headers;
	SoupMessage *message;
	VentureWebhookFormat format = VENTURE_WEBHOOK_FORMAT_VENTURE;

	*out_body = NULL;
	*out_token = NULL;
	g_object_get(webhook, "url", &url, "secret", &secret, "format", &format, NULL);

	if (venture_string_is_empty(url))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION, "That webhook names no URL");
		return NULL;
	}

	if (VENTURE_WEBHOOK_FORMAT_VENTURE != format)
		message = venture_webhook_push_message(context, webhook, format, url, event, target_type, target_id,
		                                       target_label, out_body, out_token, error);
	else
	{
		body = venture_webhook_build_body(context, webhook, event, delivery_id, target_type, target_id,
		                                  target_label, actor, changes);
		message = soup_message_new(SOUP_METHOD_POST, url);

		if (NULL == message)
		{
			*out_body = g_steal_pointer(&body);
			g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
			            "\"%s\" is not a URL anything can be posted to", url);
			return NULL;
		}

		bytes = g_bytes_new(body, strlen(body));
		soup_message_set_request_body_from_bytes(message, "application/json", bytes);
		headers = soup_message_get_request_headers(message);

		if (!venture_string_is_empty(secret))
		{
			g_autofree gchar *hex = NULL;
			g_autofree gchar *signature = NULL;

			hex = g_compute_hmac_for_data(G_CHECKSUM_SHA256, (const guchar *)secret, strlen(secret),
			                              (const guchar *)body, strlen(body));
			signature = g_strconcat("sha256=", hex, NULL);
			soup_message_headers_append(headers, "X-Venture-Signature", signature);
		}

		*out_body = g_steal_pointer(&body);
	}

	if (NULL == message)
		return NULL;

	headers = soup_message_get_request_headers(message);
	soup_message_headers_append(headers, "X-Venture-Event", event);
	soup_message_headers_append(headers, "X-Venture-Delivery", delivery_id);

	return message;
}

/* --- Sending --------------------------------------------------------------- */

typedef struct
{
	VentureContext	*context;
	SoupSession	*session;
	SoupMessage	*message;
	gint64		 webhook_id;
	gint64		 organization_id;
	gchar		*event;
	gchar		*delivery_id;
	gchar		*target_type;
	gint64		 target_id;
	gchar		*target_label;
	gchar		*body;
	gchar		*token;		/* a push's, to mask in what comes back */
	gint64		 started;
} VentureWebhookJob;

static void
venture_webhook_job_free(VentureWebhookJob *job)
{
	if (NULL == job)
		return;

	g_clear_object(&job->context);
	g_clear_object(&job->session);
	g_clear_object(&job->message);
	g_free(job->event);
	g_free(job->delivery_id);
	g_free(job->target_type);
	g_free(job->target_label);
	g_free(job->body);
	g_free(job->token);
	g_free(job);
}

/*
 * Writes what happened, and moves the webhook's failure count. A tenth
 * consecutive failure switches the webhook off and says so in the
 * delivery, which is the only place anybody will look.
 */
static VentureEntity *
venture_webhook_record_delivery(
	VentureContext	*context,
	gint64		 webhook_id,
	gint64		 organization_id,
	const gchar	*event,
	const gchar	*target_type,
	gint64		 target_id,
	const gchar	*target_label,
	const gchar	*body,
	guint		 status,
	const gchar	*response,
	const gchar	*failure,
	gint64		 duration_ms
){
	VentureDatabase *database;
	g_autoptr(VentureWebhookDelivery) delivery = NULL;
	g_autoptr(VentureAccessScope) internal = NULL;
	g_autoptr(VentureEntity) webhook = NULL;
	g_autoptr(GDateTime) now = NULL;
	g_autofree gchar *excerpt = NULL;
	VentureActor actor;
	gboolean succeeded;

	database = venture_context_get_database(context);
	/* A completion may run inside another request's nested main loop. */
	internal = venture_access_policy_enter(venture_database_get_access_policy(database), NULL);
	succeeded = (status >= 200) && (status < 300);
	now = venture_time_now();
	excerpt = venture_truncate(response, VENTURE_WEBHOOK_EXCERPT);

	actor.kind = VENTURE_ACTOR_KIND_SYSTEM;
	actor.name = "webhook";
	actor.prompt = NULL;
	actor.request_id = NULL;
	actor.approved_by = NULL;

	delivery = venture_webhook_delivery_new();
	g_object_set(delivery,
	             "webhook-id", webhook_id,
	             "event", event,
	             "state", succeeded ? VENTURE_DELIVERY_STATE_SUCCEEDED
	                                : VENTURE_DELIVERY_STATE_FAILED,
	             "target-type", target_type,
	             "target-id", target_id,
	             "target-label", target_label,
	             "status-code", (gint64)status,
	             "duration-ms", duration_ms,
	             "attempted-at", now,
	             "request-body", body,
	             "response-excerpt", excerpt,
	             "failure-reason", failure,
	             NULL);
	venture_entity_set_organization_id(VENTURE_ENTITY(delivery),
		organization_id);

	if (!venture_database_save(database, VENTURE_ENTITY(delivery), &actor,
	                           NULL))
		return NULL;

	webhook = venture_database_get(database, VENTURE_TYPE_WEBHOOK, webhook_id,
	                               NULL);

	if (NULL != webhook && venture_entity_get_organization_id(webhook) == organization_id)
	{
		gint64 failures = 0;

		g_object_get(webhook, "failure-count", &failures, NULL);
		failures = succeeded ? 0 : failures + 1;
		g_object_set(webhook, "failure-count", failures,
		             "last-delivery-at", now, NULL);

		if (failures >= VENTURE_WEBHOOK_FAILURE_LIMIT)
		{
			g_autofree gchar *name = NULL;
			g_autofree gchar *title = NULL;

			g_object_get(webhook, "name", &name, NULL);
			g_object_set(webhook, "active", FALSE, NULL);
			title = g_strdup_printf("Webhook switched off: %s", name);
			venture_notify_broadcast(context, VENTURE_USER_ROLE_ADMIN,
				VENTURE_NOTIFICATION_KIND_SYSTEM, title,
				"Ten deliveries in a row failed. Fix the endpoint and "
				"switch it back on.", "webhook", webhook_id, name, NULL,
				NULL);
		}

		venture_database_save(database, webhook, &actor, NULL);
	}

	return VENTURE_ENTITY(g_steal_pointer(&delivery));
}

static void
venture_webhook_sent(
	GObject		*source,
	GAsyncResult	*result,
	gpointer	 user_data
){
	VentureWebhookJob *job = user_data;
	g_autoptr(GBytes) response = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	gint64 duration;
	guint status = 0;

	response = soup_session_send_and_read_finish(SOUP_SESSION(source), result,
	                                             &error);
	duration = (g_get_monotonic_time() - job->started) / 1000;

	if (NULL != response)
	{
		gsize length = 0;
		const gchar *data;

		status = soup_message_get_status(job->message);
		data = g_bytes_get_data(response, &length);

		/* The answer is somebody else's bytes: it may be binary, and it
		 * may not be terminated. Copy the first stretch and let the
		 * truncation in the recorder decide how much to keep. */
		if ((NULL != data) && (length > 0))
			text = g_strndup(data, MIN(length,
			                           (gsize)VENTURE_WEBHOOK_EXCERPT * 2));
	}

	{
		g_autofree gchar *masked = venture_webhook_redact(text, job->token);
		g_autofree gchar *failure = venture_webhook_redact((NULL != error) ? error->message : NULL,
		                                                   job->token);

		venture_webhook_record_delivery(job->context, job->webhook_id, job->organization_id, job->event,
			job->target_type, job->target_id, job->target_label, job->body,
			status, masked, failure, duration);
	}

	venture_webhook_job_free(job);
}

/*
 * Builds the webhook's request (venture_webhook_build_message()) and
 * posts it. A request that cannot be built -- a URL nothing can be posted
 * to, a push to an origin the operator did not allow, a gotify webhook
 * with no token -- is recorded as a failed delivery, so it counts towards
 * switching the webhook off and the reason is where somebody will look.
 */
static void
venture_webhook_send(
	VentureContext		*context,
	VentureEntity		*webhook,
	const gchar		*event,
	const gchar		*target_type,
	gint64			 target_id,
	const gchar		*target_label,
	const gchar		*actor,
	const gchar * const	*changes
){
	VentureWebhookJob *job;
	g_autofree gchar *url = NULL;
	g_autoptr(GError) error = NULL;

	if (!venture_tenant_service_check_resource(venture_tenant_service_get(
	        venture_context_get_database(context)), G_OBJECT(webhook), TRUE, NULL)) return;

	g_object_get(webhook, "url", &url, NULL);

	if (venture_string_is_empty(url))
		return;

	job = g_new0(VentureWebhookJob, 1);
	job->context = g_object_ref(context);
	job->webhook_id = venture_entity_get_id(webhook);
	job->organization_id = venture_entity_get_organization_id(webhook);
	job->event = g_strdup(event);
	job->delivery_id = g_uuid_string_random();
	job->target_type = g_strdup(target_type);
	job->target_id = target_id;
	job->target_label = g_strdup(target_label);
	job->message = venture_webhook_build_message(context, webhook, event, job->delivery_id, target_type,
	                                             target_id, target_label, actor, changes, &job->body,
	                                             &job->token, &error);

	if (NULL == job->message)
	{
		venture_webhook_record_delivery(context, job->webhook_id, job->organization_id, event,
			target_type, target_id, target_label, (NULL != job->body) ? job->body : "", 0, NULL,
			error->message, 0);
		venture_webhook_job_free(job);
		return;
	}

	job->session = soup_session_new();
	soup_session_set_timeout(job->session, VENTURE_WEBHOOK_TIMEOUT);
	soup_session_set_user_agent(job->session, "VENTURE/" VENTURE_VERSION_S " ");
	job->started = g_get_monotonic_time();

	/*
	 * Asynchronous, on the default main context. This runs from inside a
	 * database write, and a blocking POST there would make every save in
	 * the program wait on somebody else's server. The answer is recorded
	 * from a fiber of its own (VENTURE #98 step 4c).
	 */
	soup_session_send_and_read_async(job->session, job->message,
	                                 G_PRIORITY_DEFAULT, NULL, venture_fiber_ready,
	                                 venture_fiber_ready_new(venture_context_get_database(context),
	                                                         venture_webhook_sent, job));
}

/* --- The hook -------------------------------------------------------------- */

static GPtrArray *
venture_webhook_active(VentureContext *context, gint64 organization_id)
{
	g_autoptr(VentureQuery) query = NULL;

	query = venture_query_new(VENTURE_TYPE_WEBHOOK);
	venture_query_set_organization(query, organization_id);
	venture_query_add_filter_string(query, "active", VENTURE_FILTER_OP_EQ,
	                                "true", NULL);
	venture_query_set_limit(query, 0);

	return venture_database_find(venture_context_get_database(context), query,
	                             NULL);
}

static void
venture_webhook_on_audit(
	VentureDatabase	*database,
	VentureEntity	*entry,
	gpointer	 user_data
){
	VentureContext *context;
	g_autoptr(GPtrArray) webhooks = NULL;
	g_autoptr(VentureAccessScope) internal = NULL;
	g_autofree gchar *target_type = NULL;
	g_autofree gchar *target_label = NULL;
	g_autofree gchar *actor = NULL;
	g_autofree gchar *event = NULL;
	g_auto(GStrv) changes = NULL;
	VentureAuditAction action;
	gint64 target_id = 0;
	guint i;

	context = user_data;

	if (!venture_context_module_enabled(context, "webhooks"))
		return;

	g_object_get(entry, "action", &action, "actor", &actor,
	             "target-type", &target_type, "target-id", &target_id,
	             "target-label", &target_label, NULL);

	if (venture_webhook_type_is_quiet(target_type) || (0 == target_id) || venture_entity_get_organization_id(entry) <= 0)
		return;
	internal = venture_access_policy_enter(venture_database_get_access_policy(database), NULL);
	{
		g_autoptr(VentureEntity) target = NULL;
		GType type = venture_entity_registry_lookup_any(venture_context_get_entity_registry(context), target_type);
		if (type == G_TYPE_INVALID) return;
		target = venture_database_get(database, type, target_id, NULL);
		/* Private data is never published through organization-wide
		 * notification excerpts or outbound integration events. */
		if (!target || venture_entity_get_organization_id(target) != venture_entity_get_organization_id(entry) || venture_access_policy_record_is_personal(venture_database_get_access_policy(database), target)) return;
	}


	event = venture_webhook_event_name(target_type, action);

	if (NULL == event)
		return;

	webhooks = venture_webhook_active(context, venture_entity_get_organization_id(entry));

	/*
	 * An update's changed fields, by name, from the audit diff -- the one
	 * record of what this save did, sensitive values already reduced to
	 * "changed" there.
	 */
	if (VENTURE_AUDIT_ACTION_UPDATE == action)
	{
		g_autofree gchar *diff_text = NULL;
		g_autoptr(JsonNode) diff = NULL;
		g_autoptr(GStrvBuilder) names = g_strv_builder_new();

		g_object_get(entry, "diff", &diff_text, NULL);
		if (NULL != diff_text)
			diff = venture_json_parse(diff_text, NULL);

		if (NULL != diff && JSON_NODE_HOLDS_OBJECT(diff))
		{
			GList *members = json_object_get_members(
				json_node_get_object(diff));
			GList *l;

			for (l = members; NULL != l; l = l->next)
				g_strv_builder_add(names, l->data);
			g_list_free(members);
		}

		changes = g_strv_builder_end(names);
	}

	for (i = 0; (NULL != webhooks) && (i < webhooks->len); i++)
	{
		VentureEntity *webhook;
		g_autofree gchar *events = NULL;
		gboolean business_events = FALSE;

		webhook = g_ptr_array_index(webhooks, i);
		g_object_get(webhook, "events", &events, "business-events", &business_events, NULL);
		if (business_events)
			continue;

		if (!venture_webhook_matches(events, event))
			continue;

		venture_webhook_send(context, webhook, event, target_type, target_id,
		                     target_label, actor,
		                     (const gchar * const *)changes);
	}
}

void
venture_webhook_install(VentureContext *context)
{
	VentureDatabase *database;

	g_return_if_fail(VENTURE_IS_CONTEXT(context));

	database = venture_context_get_database(context);

	/* The database can outlive the context (a second context on the
	 * same handle), and a second install must not send every event
	 * twice: tied to the context, and replaced rather than added to. */
	g_signal_handlers_disconnect_by_func(database,
	                                     G_CALLBACK(venture_webhook_on_audit),
	                                     context);
	g_signal_connect_object(database, "audit",
	                        G_CALLBACK(venture_webhook_on_audit), context, 0);
}

/* --- Operator actions ------------------------------------------------------ */

gchar *
venture_webhook_set_secret(
	VentureContext		 *context,
	VentureEntity		 *webhook,
	const gchar		 *secret,
	const VentureActor	 *actor,
	GError			**error
){
	g_autofree gchar *generated = NULL;
	g_autoptr(GDateTime) now = NULL;
	const gchar *value;

	g_return_val_if_fail(VENTURE_IS_CONTEXT(context), NULL);
	g_return_val_if_fail(VENTURE_IS_WEBHOOK(webhook), NULL);

	if (venture_string_is_empty(secret))
	{
		generated = venture_generate_token(32);
		value = generated;
	}
	else
	{
		value = secret;
	}

	now = venture_time_now();
	g_object_set(webhook, "secret", value, "secret-set-at", now, NULL);

	if (!venture_database_save(venture_context_get_database(context), webhook,
	                           actor, error))
		return NULL;

	return g_strdup(value);
}

gboolean
venture_webhook_set_token(
	VentureContext		 *context,
	VentureEntity		 *webhook,
	const gchar		 *token,
	const VentureActor	 *actor,
	GError			**error
){
	g_autoptr(VentureIntegrationConnection) binding = NULL;
	g_autoptr(VentureIntegrationConnection) saved = NULL;
	g_autoptr(GError) lookup_error = NULL;
	g_autoptr(JsonObject) sealed = NULL;
	g_autoptr(JsonNode) node = NULL;
	g_autofree gchar *url = NULL;
	g_autofree gchar *origin = NULL;
	g_autofree gchar *key = NULL;
	g_autofree gchar *trimmed = NULL;
	VentureIntegrationService *integrations;
	VentureWebhookFormat format = VENTURE_WEBHOOK_FORMAT_VENTURE;
	const gchar *p;

	g_return_val_if_fail(VENTURE_IS_CONTEXT(context), FALSE);
	g_return_val_if_fail(VENTURE_IS_WEBHOOK(webhook), FALSE);

	if (!venture_tenant_service_check_resource(venture_tenant_service_get(
	        venture_context_get_database(context)), G_OBJECT(webhook), TRUE, error))
		return FALSE;

	g_object_get(webhook, "url", &url, "format", &format, NULL);

	if (VENTURE_WEBHOOK_FORMAT_VENTURE == format)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
		                    "A venture webhook is signed with its secret, not a token; set the format "
		                    "to gotify or ntfy first");
		return FALSE;
	}

	trimmed = g_strstrip(g_strdup((NULL != token) ? token : ""));

	if (venture_string_is_empty(trimmed) || (strlen(trimmed) > VENTURE_WEBHOOK_MAX_TOKEN) ||
	    !g_utf8_validate(trimmed, -1, NULL))
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
		            "A token is text of 1 to %d characters", VENTURE_WEBHOOK_MAX_TOKEN);
		return FALSE;
	}

	/* It goes into a header: nothing that would end one. */
	for (p = trimmed; '\0' != *p; p++)
	{
		if (g_ascii_iscntrl(*p) || (' ' == *p))
		{
			g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
			                    "A token holds no spaces or control characters");
			return FALSE;
		}
	}

	/* Bound now, to where the webhook posts now, and only somewhere the
	 * operator allows: a token sealed for an origin it can never reach
	 * would be a token waiting for the allowlist to change. */
	origin = venture_webhook_origin(url, FALSE);

	if (NULL == origin)
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
		            "The webhook's URL is not an http(s) address a push can be sent to");
		return FALSE;
	}

	if (!venture_webhook_origin_allowed(context, origin))
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG,
		            "%s is not on webhooks.allowed_origins (VENTURE_WEBHOOKS_ALLOWED_ORIGINS); "
		            "allow it before setting a token for it", origin);
		return FALSE;
	}

	integrations = venture_integration_service_get(venture_context_get_database(context));
	key = venture_webhook_token_key(webhook);
	binding = venture_integration_service_find(integrations, venture_entity_get_organization_id(webhook), key,
	                                           &lookup_error);

	if ((NULL == binding) && (NULL != lookup_error) &&
	    !g_error_matches(lookup_error, VENTURE_ERROR, VENTURE_ERROR_CONFIG))
	{
		g_propagate_error(error, g_steal_pointer(&lookup_error));
		return FALSE;
	}

	sealed = json_object_new();
	json_object_set_string_member(sealed, "token", trimmed);
	json_object_set_string_member(sealed, VENTURE_WEBHOOK_BOUND_ORIGIN, origin);
	node = json_node_new(JSON_NODE_OBJECT);
	json_node_set_object(node, sealed);

	/* Replacing one rotates the same binding. */
	saved = venture_integration_service_configure(integrations, venture_entity_get_organization_id(webhook),
		key, venture_entity_get_uuid(webhook), "live", node,
		(NULL != binding) ? venture_entity_get_version(VENTURE_ENTITY(binding)) : 0, actor, error);

	return NULL != saved;
}

/* The bound on a Test's wait, past the session's own timeout. */
typedef struct
{
	GCancellable	*cancel;
	gboolean	 expired;
} VentureWebhookGuard;

static gboolean
venture_webhook_test_guard(gpointer user_data)
{
	VentureWebhookGuard *guard = user_data;

	guard->expired = TRUE;
	g_cancellable_cancel(guard->cancel);

	return G_SOURCE_REMOVE;
}

VentureEntity *
venture_webhook_test(
	VentureContext	 *context,
	VentureEntity	 *webhook,
	GError		**error
){
	g_autoptr(SoupSession) session = NULL;
	g_autoptr(SoupMessage) message = NULL;
	g_autoptr(GCancellable) cancel = NULL;
	g_autoptr(GMainContext) waited_on = NULL;
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GBytes) response = NULL;
	g_autoptr(GError) send_error = NULL;
	g_autofree gchar *delivery_id = NULL;
	g_autofree gchar *body = NULL;
	g_autofree gchar *token = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *masked = NULL;
	g_autofree gchar *failure = NULL;
	g_autofree gchar *label = NULL;
	VentureWebhookGuard guard;
	VentureFiberWait *wait;
	VentureEntity *delivery;
	GSource *bound;
	gint64 started;
	guint status = 0;

	g_return_val_if_fail(VENTURE_IS_CONTEXT(context), NULL);
	g_return_val_if_fail(VENTURE_IS_WEBHOOK(webhook), NULL);

	if (!venture_tenant_service_check_resource(venture_tenant_service_get(
	        venture_context_get_database(context)), G_OBJECT(webhook), TRUE, error)) return NULL;

	label = venture_entity_get_display_name(webhook);
	delivery_id = g_uuid_string_random();
	message = venture_webhook_build_message(context, webhook, "webhook.test", delivery_id, "webhook",
	                                        venture_entity_get_id(webhook), label, NULL, NULL, &body,
	                                        &token, error);

	if (NULL == message)
		return NULL;

	/*
	 * Somebody pressed Test and is waiting to be told whether the far end
	 * is there, so the call has an answer before it returns. It is never
	 * waited for by blocking the main loop: that stops every source in
	 * the process, including whatever serves the far end when the far end
	 * is this program -- the case an operator tries first, pointing a
	 * webhook at their own install, which deadlocked until the timeout.
	 *
	 * Nor in a nested main loop, as it once was: that kept the read
	 * workers' gate shut and every waiter beneath it held for as long as
	 * this took (ticket #98). The routes answer from a fiber, which
	 * yields here (venture_fiber_wait_begin()); a plain stack -- a test,
	 * a request under a support scope -- waits on a private context with
	 * nothing of the main loop's nested inside it.
	 *
	 * Made after the wait begins, so the session and the bound bind to
	 * the context the wait runs.
	 */
	wait = venture_fiber_wait_begin(venture_context_get_database(context));
	session = soup_session_new();
	soup_session_set_timeout(session, VENTURE_WEBHOOK_TIMEOUT);
	soup_session_set_user_agent(session, "VENTURE/" VENTURE_VERSION_S " ");
	cancel = g_cancellable_new();
	started = g_get_monotonic_time();

	/* A bound, in case the session's own timeout never fires: it cancels
	 * the send, which then calls back, so the wait always ends. */
	guard.cancel = cancel;
	guard.expired = FALSE;
	waited_on = g_main_context_ref_thread_default();
	bound = g_timeout_source_new((guint)(VENTURE_WEBHOOK_TIMEOUT + 5) * 1000U);
	g_source_set_callback(bound, venture_webhook_test_guard, &guard, NULL);
	g_source_set_static_name(bound, "venture-webhook-test-bound");
	g_source_attach(bound, waited_on);

	soup_session_send_and_read_async(session, message, G_PRIORITY_DEFAULT,
	                                 cancel, venture_fiber_wait_ready, wait);
	result = venture_fiber_wait_end(wait);

	g_source_destroy(bound);
	g_source_unref(bound);

	response = soup_session_send_and_read_finish(session, result, &send_error);

	if (NULL != response)
	{
		gsize length = 0;
		const gchar *data;

		status = soup_message_get_status(message);
		data = g_bytes_get_data(response, &length);

		if ((NULL != data) && (length > 0))
			text = g_strndup(data, MIN(length,
			                           (gsize)VENTURE_WEBHOOK_EXCERPT * 2));
	}

	/* Cut off by the bound, the send's error is the cancellation: what
	 * happened is that the far end did not answer. (The bound may also
	 * fire after the answer came and before this stack resumed.) */
	masked = venture_webhook_redact(text, token);
	failure = venture_webhook_redact((guard.expired && NULL == response) ? "It did not answer"
	                                               : ((NULL != send_error) ? send_error->message : NULL),
	                                 token);
	delivery = venture_webhook_record_delivery(context,
		venture_entity_get_id(webhook), venture_entity_get_organization_id(webhook), "webhook.test", "webhook",
		venture_entity_get_id(webhook), label, body, status, masked, failure,
		(g_get_monotonic_time() - started) / 1000);

	return delivery;
}

JsonNode *
venture_webhook_describe(
	VentureContext	 *context,
	GError		**error
){
	g_autoptr(JsonBuilder) builder = NULL;
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GPtrArray) webhooks = NULL;
	guint i;

	g_return_val_if_fail(VENTURE_IS_CONTEXT(context), NULL);

	if (!venture_context_module_enabled(context, "webhooks"))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND,
		                    "The webhooks module is disabled on this install "
		                    "(modules.webhooks.enabled)");
		return NULL;
	}

	query = venture_query_new(VENTURE_TYPE_WEBHOOK);
	venture_query_add_order(query, "id", VENTURE_SORT_ASCENDING, NULL);
	venture_query_set_limit(query, 0);
	webhooks = venture_database_find(venture_context_get_database(context),
	                                 query, error);

	if (NULL == webhooks)
		return NULL;

	builder = json_builder_new();
	json_builder_begin_array(builder);

	for (i = 0; i < webhooks->len; i++)
	{
		VentureEntity *webhook;
		g_autoptr(VentureQuery) deliveries_query = NULL;
		g_autoptr(GPtrArray) deliveries = NULL;
		g_autofree gchar *name = NULL;
		g_autofree gchar *url = NULL;
		g_autofree gchar *events = NULL;
		g_autofree gchar *secret = NULL;
		g_autoptr(GDateTime) last = NULL;
		g_autofree gchar *token = NULL;
		g_autofree gchar *bound = NULL;
		VentureWebhookFormat format = VENTURE_WEBHOOK_FORMAT_VENTURE;
		gint64 failures = 0;
		gint64 priority = 0;
		gboolean active = FALSE;
		gboolean include = FALSE;
		guint j;

		webhook = g_ptr_array_index(webhooks, i);
		g_object_get(webhook, "name", &name, "url", &url, "events", &events,
		             "secret", &secret, "active", &active,
		             "include-record", &include, "failure-count", &failures,
		             "last-delivery-at", &last, "format", &format, "priority", &priority, NULL);

		json_builder_begin_object(builder);
		json_builder_set_member_name(builder, "id");
		json_builder_add_int_value(builder, venture_entity_get_id(webhook));
		json_builder_set_member_name(builder, "name");
		json_builder_add_string_value(builder, name);
		json_builder_set_member_name(builder, "url");
		json_builder_add_string_value(builder, url);
		json_builder_set_member_name(builder, "events");
		json_builder_add_string_value(builder,
			venture_string_is_empty(events) ? "*" : events);
		json_builder_set_member_name(builder, "active");
		json_builder_add_boolean_value(builder, active);
		json_builder_set_member_name(builder, "include_record");
		json_builder_add_boolean_value(builder, include);
		json_builder_set_member_name(builder, "failure_count");
		json_builder_add_int_value(builder, failures);

		/* Whether it is signed, never the secret itself. */
		json_builder_set_member_name(builder, "signed");
		json_builder_add_boolean_value(builder,
		                               !venture_string_is_empty(secret));
		json_builder_set_member_name(builder, "format");
		json_builder_add_string_value(builder,
			venture_enum_to_nick(VENTURE_TYPE_WEBHOOK_FORMAT, (gint)format));
		json_builder_set_member_name(builder, "priority");
		json_builder_add_int_value(builder, priority);

		/* A push says whether its token is set, and where it may go;
		 * never the token. A store that cannot be read says unset. */
		if (VENTURE_WEBHOOK_FORMAT_VENTURE != format)
		{
			g_autofree gchar *origin = NULL;

			if (!venture_webhook_token(context, webhook, &token, &bound, NULL))
				g_clear_pointer(&token, g_free);

			origin = venture_webhook_origin(url, FALSE);
			json_builder_set_member_name(builder, "token_set");
			json_builder_add_boolean_value(builder, !venture_string_is_empty(token));
			json_builder_set_member_name(builder, "origin_allowed");
			json_builder_add_boolean_value(builder,
				(NULL != origin) && venture_webhook_origin_allowed(context, origin));
		}

		json_builder_set_member_name(builder, "last_delivery_at");

		if (NULL != last)
		{
			g_autofree gchar *when = NULL;

			when = venture_time_to_string(last);
			json_builder_add_string_value(builder, when);
		}
		else
		{
			json_builder_add_null_value(builder);
		}

		deliveries_query = venture_query_new(VENTURE_TYPE_WEBHOOK_DELIVERY);
		venture_query_add_filter_int(deliveries_query, "webhook-id",
		                             VENTURE_FILTER_OP_EQ,
		                             venture_entity_get_id(webhook), NULL);
		venture_query_add_order(deliveries_query, "id", VENTURE_SORT_DESCENDING,
		                        NULL);
		venture_query_set_limit(deliveries_query, 10);
		deliveries = venture_database_find(
			venture_context_get_database(context), deliveries_query, NULL);

		json_builder_set_member_name(builder, "deliveries");
		json_builder_begin_array(builder);

		for (j = 0; (NULL != deliveries) && (j < deliveries->len); j++)
		{
			VentureEntity *delivery;
			g_autofree gchar *event = NULL;
			g_autofree gchar *failure = NULL;
			g_autoptr(GDateTime) attempted = NULL;
			VentureDeliveryState state;
			gint64 status_code = 0;
			gint64 duration = 0;

			delivery = g_ptr_array_index(deliveries, j);
			g_object_get(delivery, "event", &event, "state", &state,
			             "status-code", &status_code, "duration-ms", &duration,
			             "failure-reason", &failure,
			             "attempted-at", &attempted, NULL);

			json_builder_begin_object(builder);
			json_builder_set_member_name(builder, "id");
			json_builder_add_int_value(builder,
			                           venture_entity_get_id(delivery));
			json_builder_set_member_name(builder, "event");
			json_builder_add_string_value(builder, event);
			json_builder_set_member_name(builder, "state");
			json_builder_add_string_value(builder,
				venture_enum_to_nick(VENTURE_TYPE_DELIVERY_STATE,
				                     (gint)state));
			json_builder_set_member_name(builder, "status_code");
			json_builder_add_int_value(builder, status_code);
			json_builder_set_member_name(builder, "duration_ms");
			json_builder_add_int_value(builder, duration);
			json_builder_set_member_name(builder, "failure_reason");

			if (!venture_string_is_empty(failure))
				json_builder_add_string_value(builder, failure);
			else
				json_builder_add_null_value(builder);

			json_builder_set_member_name(builder, "attempted_at");

			if (NULL != attempted)
			{
				g_autofree gchar *when = NULL;

				when = venture_time_to_string(attempted);
				json_builder_add_string_value(builder, when);
			}
			else
			{
				json_builder_add_null_value(builder);
			}

			json_builder_end_object(builder);
		}

		json_builder_end_array(builder);
		json_builder_end_object(builder);
	}

	json_builder_end_array(builder);

	return json_builder_get_root(builder);
}
