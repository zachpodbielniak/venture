/*
 * venture-books-import-quickbooks.c - Connect QuickBooks Online once, read
 * its whole history into a books import (VENTURE #655)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The owner's path is one button. It sends them to Intuit's sign-in
 * (OAuth 2.0, the com.intuit.quickbooks.accounting scope -- Intuit has no
 * narrower one, and nothing here ever writes), and Intuit sends them back
 * with a one-time code and the company's id. The callback exchanges the
 * code for a token, reads every entity and three reports, revokes the
 * token and makes a books import preview from what it read. The token is
 * never stored: it lives for one read, in one worker's memory, and is
 * wiped there. The connection is gone when the preview exists; a second
 * read is a second Connect.
 *
 * The reading is blocking HTTP and runs on a GTask worker, waited for the
 * fiber's way (venture-forge-call.c is the shape), so the request yields
 * the loop while Intuit answers. The worker touches no database and no
 * configuration: everything it needs is copied into a
 * VentureQuickbooksRequest on the main thread, and the company comes back
 * as JSON text, parsed on the main thread.
 *
 * Every Intuit address is fixed. The one exception is
 * quickbooks.endpoint_override, which stands in for all of them and is
 * honoured only for a loopback http origin -- a test's fake Intuit, never
 * a host a credential could be sent to.
 */

#include "venture.h"
#include "core/venture-fiber-private.h"
#include "books-import/venture-books-import-quickbooks.h"
#include <openssl/crypto.h>
#include <openssl/rand.h>
#include <string.h>

#define QB_AUTHORIZE_URL "https://appcenter.intuit.com/connect/oauth2"
#define QB_TOKEN_URL "https://oauth.platform.intuit.com/oauth2/v1/tokens/bearer"
#define QB_REVOKE_URL "https://developer.api.intuit.com/v2/oauth2/tokens/revoke"
#define QB_API_PRODUCTION "https://quickbooks.api.intuit.com"
#define QB_API_SANDBOX "https://sandbox-quickbooks.api.intuit.com"
#define QB_SCOPE "com.intuit.quickbooks.accounting"
#define QB_MINOR_VERSION "75"
#define QB_PENDING_KEY "venture-quickbooks-pending"
#define QB_PENDING_SECONDS (10 * 60)
#define QB_TIMEOUT_SECONDS (60)

/* --- the request ----------------------------------------------------------- */

static void
qb_wipe(gchar *text)
{
	if (text != NULL)
		OPENSSL_cleanse(text, strlen(text));
	g_free(text);
}

void
venture_quickbooks_request_free(VentureQuickbooksRequest *request)
{
	if (request == NULL)
		return;
	g_free(request->token_url);
	g_free(request->revoke_url);
	g_free(request->api_base);
	g_free(request->client_id);
	qb_wipe(request->client_secret);
	qb_wipe(request->code);
	g_free(request->redirect_uri);
	g_free(request->realm);
	g_free(request->as_of);
	g_free(request);
}

/* --- the worker's HTTP -------------------------------------------------------- */

/* Basic credentials for the client: "Basic " + base64(id:secret). */
static gchar *
qb_basic(const VentureQuickbooksRequest *request)
{
	g_autofree gchar *pair = g_strconcat(request->client_id, ":", request->client_secret, NULL);
	g_autofree gchar *encoded = g_base64_encode((const guchar *)pair, strlen(pair));
	gchar *header = g_strconcat("Basic ", encoded, NULL);
	OPENSSL_cleanse(pair, strlen(pair));
	OPENSSL_cleanse(encoded, strlen(encoded));
	return header;
}

/*
 * One exchange with Intuit: no redirect followed (a 302 would carry the
 * Authorization header to a host the answer chose), a bounded body, and an
 * error that names what was asked and the status -- never the address,
 * whose query or path could carry the company id.
 */
static JsonNode *
qb_exchange(SoupSession *session, const gchar *method, const gchar *url, const gchar *authorization,
	const gchar *content_type, const gchar *body, const gchar *what, GCancellable *cancellable, GError **error)
{
	g_autoptr(SoupMessage) message = soup_message_new(method, url);
	g_autoptr(GBytes) reply = NULL;
	g_autoptr(GError) local = NULL;
	g_autoptr(JsonParser) parser = NULL;
	guint status;
	if (message == NULL)
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_NOT_CONFIGURED, "QuickBooks: the address for %s is not usable", what);
		return NULL;
	}
	soup_message_set_flags(message, SOUP_MESSAGE_NO_REDIRECT);
	soup_message_headers_append(soup_message_get_request_headers(message), "Accept", "application/json");
	soup_message_headers_append(soup_message_get_request_headers(message), "Authorization", authorization);
	if (body != NULL)
	{
		g_autoptr(GBytes) payload = g_bytes_new(body, strlen(body));
		soup_message_set_request_body_from_bytes(message, content_type, payload);
	}
	reply = soup_session_send_and_read(session, message, cancellable, &local);
	if (reply == NULL)
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_NETWORK, "QuickBooks could not be reached for %s", what);
		return NULL;
	}
	status = soup_message_get_status(message);
	if (g_bytes_get_size(reply) > VENTURE_QUICKBOOKS_MAX_REPLY)
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_NETWORK, "QuickBooks answered %s with more than %u bytes",
			what, (guint)VENTURE_QUICKBOOKS_MAX_REPLY);
		return NULL;
	}
	if (status == 401 || status == 403)
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_UNAUTHENTICATED,
			"QuickBooks refused %s (HTTP %u); connect again", what, status);
		return NULL;
	}
	if (status != 200)
	{
		g_set_error(error, VENTURE_ERROR, status >= 500 || status == 429 ? VENTURE_ERROR_NETWORK : VENTURE_ERROR_FAILED,
			"QuickBooks answered %s with HTTP %u", what, status);
		return NULL;
	}
	parser = json_parser_new();
	if (!json_parser_load_from_data(parser, g_bytes_get_data(reply, NULL), (gssize)g_bytes_get_size(reply), NULL) ||
		!JSON_NODE_HOLDS_OBJECT(json_parser_get_root(parser)))
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_FAILED, "QuickBooks answered %s with something that is not JSON", what);
		return NULL;
	}
	return json_node_copy(json_parser_get_root(parser));
}

/* Intuit answers a query on a list -- the chart, the people, the items --
 * with its active records only, unless Active is asked for. A retired
 * account still has its balance and its postings, so without it documents
 * name an account the import never saw. Transactions have no such field
 * and refuse a query that names it. */
static gboolean
qb_is_list(const gchar *entity)
{
	static const gchar *const lists[] = { "Account", "Customer", "Vendor", "Item", NULL };
	return g_strv_contains(lists, entity);
}

/* Every row of one entity, a page at a time, onto @into. */
static gboolean
qb_query_all(SoupSession *session, const VentureQuickbooksRequest *request, const gchar *bearer, const gchar *entity,
	JsonArray *into, guint *total, GCancellable *cancellable, GError **error)
{
	guint start = 1;
	for (;;)
	{
		g_autofree gchar *query = g_strdup_printf("select * from %s%s startposition %u maxresults %u", entity,
			qb_is_list(entity) ? " where Active in (true, false)" : "", start, (guint)VENTURE_QUICKBOOKS_PAGE);
		g_autofree gchar *escaped = g_uri_escape_string(query, NULL, FALSE);
		g_autofree gchar *url = g_strdup_printf("%s/v3/company/%s/query?query=%s&minorversion=" QB_MINOR_VERSION,
			request->api_base, request->realm, escaped);
		g_autofree gchar *what = g_strdup_printf("the %s query", entity);
		g_autoptr(JsonNode) answer = qb_exchange(session, SOUP_METHOD_GET, url, bearer, NULL, NULL, what, cancellable, error);
		JsonObject *response;
		JsonArray *rows;
		guint i, count;
		if (answer == NULL)
			return FALSE;
		response = json_object_get_object_member(json_node_get_object(answer), "QueryResponse");
		rows = response != NULL && json_object_has_member(response, entity) &&
			JSON_NODE_HOLDS_ARRAY(json_object_get_member(response, entity))
			? json_object_get_array_member(response, entity) : NULL;
		count = rows != NULL ? json_array_get_length(rows) : 0;
		for (i = 0; i < count; i++)
			json_array_add_element(into, json_node_copy(json_array_get_element(rows, i)));
		*total += count;
		if (*total > VENTURE_QUICKBOOKS_MAX_ROWS)
		{
			g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
				"QuickBooks holds more than %u rows; a history this size is imported from a file, not read at once",
				(guint)VENTURE_QUICKBOOKS_MAX_ROWS);
			return FALSE;
		}
		if (count < VENTURE_QUICKBOOKS_PAGE)
			return TRUE;
		start += count;
	}
}

gchar *
venture_quickbooks_read_company(const VentureQuickbooksRequest *request, GCancellable *cancellable, GError **error)
{
	g_autoptr(SoupSession) session = soup_session_new();
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autoptr(JsonGenerator) generator = json_generator_new();
	g_autoptr(JsonNode) token = NULL;
	g_autoptr(JsonNode) root = NULL;
	g_autofree gchar *basic = NULL;
	g_auto(GStrv) entities = g_strsplit(VENTURE_QUICKBOOKS_ENTITIES, ",", -1);
	gchar *access = NULL, *refresh = NULL, *bearer = NULL;
	gchar *text = NULL;
	gboolean ok = TRUE;
	guint total = 0, i;
	static const struct { const gchar *name; const gchar *date; const gchar *extra; } reports[] = {
		{ "TrialBalance", "end_date", "&accounting_method=Accrual" },
		{ "AgedReceivables", "report_date", "" },
		{ "AgedPayables", "report_date", "" },
	};

	g_return_val_if_fail(request != NULL, NULL);
	soup_session_set_timeout(session, request->timeout_seconds > 0 ? request->timeout_seconds : QB_TIMEOUT_SECONDS);
	soup_session_set_idle_timeout(session, request->timeout_seconds > 0 ? request->timeout_seconds : QB_TIMEOUT_SECONDS);
	basic = qb_basic(request);

	/* The code for a token, once. */
	{
		g_autoptr(GHashTable) form = g_hash_table_new(g_str_hash, g_str_equal);
		g_autofree gchar *encoded = NULL;
		JsonObject *object;
		g_hash_table_insert(form, (gpointer)"grant_type", (gpointer)"authorization_code");
		g_hash_table_insert(form, (gpointer)"code", request->code);
		g_hash_table_insert(form, (gpointer)"redirect_uri", request->redirect_uri);
		encoded = soup_form_encode_hash(form);
		token = qb_exchange(session, SOUP_METHOD_POST, request->token_url, basic, "application/x-www-form-urlencoded",
			encoded, "the sign-in", cancellable, error);
		OPENSSL_cleanse(encoded, strlen(encoded));
		if (token == NULL)
		{
			OPENSSL_cleanse(basic, strlen(basic));
			return NULL;
		}
		object = json_node_get_object(token);
		access = g_strdup(json_object_get_string_member_with_default(object, "access_token", ""));
		refresh = g_strdup(json_object_get_string_member_with_default(object, "refresh_token", ""));
		/* The parsed answer holds the tokens too; it is cleared below by
		 * dropping it as soon as they are copied out. */
		g_clear_pointer(&token, json_node_unref);
		if (*access == '\0')
		{
			g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_UNAUTHENTICATED,
				"QuickBooks did not grant access; connect again");
			qb_wipe(access);
			qb_wipe(refresh);
			OPENSSL_cleanse(basic, strlen(basic));
			return NULL;
		}
		bearer = g_strconcat("Bearer ", access, NULL);
	}

	/* Every entity, then the company's own facts, then the reports. */
	json_builder_begin_object(builder);
	for (i = 0; ok && entities[i] != NULL; i++)
	{
		JsonArray *rows = json_array_new();
		JsonNode *node = json_node_new(JSON_NODE_ARRAY);
		ok = qb_query_all(session, request, bearer, entities[i], rows, &total, cancellable, error);
		json_node_take_array(node, rows);
		json_builder_set_member_name(builder, entities[i]);
		json_builder_add_value(builder, node);
	}
	if (ok)
	{
		JsonArray *info = json_array_new();
		ok = qb_query_all(session, request, bearer, "CompanyInfo", info, &total, cancellable, error);
		json_builder_set_member_name(builder, "CompanyInfo");
		if (ok && json_array_get_length(info) > 0)
			json_builder_add_value(builder, json_node_copy(json_array_get_element(info, 0)));
		else
			json_builder_add_null_value(builder);
		json_array_unref(info);
	}
	if (ok)
	{
		json_builder_set_member_name(builder, "reports");
		json_builder_begin_object(builder);
		for (i = 0; ok && i < G_N_ELEMENTS(reports); i++)
		{
			g_autofree gchar *url = g_strdup_printf("%s/v3/company/%s/reports/%s?%s=%s%s&minorversion=" QB_MINOR_VERSION,
				request->api_base, request->realm, reports[i].name, reports[i].date, request->as_of, reports[i].extra);
			g_autofree gchar *what = g_strdup_printf("the %s report", reports[i].name);
			JsonNode *report = qb_exchange(session, SOUP_METHOD_GET, url, bearer, NULL, NULL, what, cancellable, error);
			ok = report != NULL;
			if (ok)
			{
				json_builder_set_member_name(builder, reports[i].name);
				json_builder_add_value(builder, report);
			}
		}
		json_builder_end_object(builder);
	}
	json_builder_end_object(builder);

	/* The connection ends here, read or not: revoke the token (Intuit
	 * revokes the pair from either half) and wipe both. A revocation that
	 * fails changes nothing for the import; the token lapses in an hour. */
	{
		g_autofree gchar *body = g_strdup_printf("{\"token\":\"%s\"}", *refresh != '\0' ? refresh : access);
		g_autoptr(GError) ignored = NULL;
		g_autoptr(JsonNode) revoked = qb_exchange(session, SOUP_METHOD_POST, request->revoke_url, basic,
			"application/json", body, "the revocation", NULL, &ignored);
		(void)revoked;
		OPENSSL_cleanse(body, strlen(body));
	}
	qb_wipe(bearer);
	qb_wipe(access);
	qb_wipe(refresh);
	OPENSSL_cleanse(basic, strlen(basic));
	if (!ok)
		return NULL;
	root = json_builder_get_root(builder);
	json_generator_set_root(generator, root);
	text = json_generator_to_data(generator, NULL);
	return text;
}

/* --- the main thread: begin and complete ------------------------------------- */

typedef struct
{
	gint64 organization;
	gint64 user;
	gint64 expires;
	gchar *start;
	gchar *export_date;
} QbPending;

static void
qb_pending_free(gpointer data)
{
	QbPending *pending = data;
	g_free(pending->start);
	g_free(pending->export_date);
	g_free(pending);
}

static GHashTable *
qb_pending(VentureDatabase *database)
{
	GHashTable *table = g_object_get_data(G_OBJECT(database), QB_PENDING_KEY);
	if (table == NULL)
	{
		table = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, qb_pending_free);
		g_object_set_data_full(G_OBJECT(database), QB_PENDING_KEY, table, (GDestroyNotify)g_hash_table_unref);
	}
	return table;
}

static gboolean
qb_expired(gpointer key, gpointer value, gpointer now)
{
	(void)key;
	return ((QbPending *)value)->expires <= *(gint64 *)now;
}

static gchar *
qb_config_string(VentureConfig *config, const gchar *property)
{
	gchar *value = NULL;
	g_object_get(config, property, &value, NULL);
	return value;
}

/*
 * Where every Intuit request goes: the fixed addresses, or the loopback
 * stand-in for all of them. Anything else in the override is refused, so
 * no setting can send the client secret or a token off this machine to a
 * host it names.
 */
static gboolean
qb_endpoints(VentureConfig *config, gchar **authorize, gchar **token, gchar **revoke, gchar **api, GError **error)
{
	g_autofree gchar *override = qb_config_string(config, "quickbooks-endpoint-override");
	g_autofree gchar *environment = qb_config_string(config, "quickbooks-environment");
	if (!venture_string_is_empty(override))
	{
		g_autoptr(GUri) uri = g_uri_parse(override, G_URI_FLAGS_NONE, NULL);
		const gchar *host = uri != NULL ? g_uri_get_host(uri) : NULL;
		if (uri == NULL || g_strcmp0(g_uri_get_scheme(uri), "http") != 0 ||
			(g_strcmp0(host, "127.0.0.1") != 0 && g_strcmp0(host, "::1") != 0 && g_strcmp0(host, "localhost") != 0))
		{
			g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_ENDPOINT_NOT_ALLOWED,
				"quickbooks.endpoint_override must be a loopback http origin; it is for a test's stand-in only");
			return FALSE;
		}
		*authorize = g_strconcat(override, "/connect/oauth2", NULL);
		*token = g_strconcat(override, "/oauth2/v1/tokens/bearer", NULL);
		*revoke = g_strconcat(override, "/v2/oauth2/tokens/revoke", NULL);
		*api = g_strdup(override);
		return TRUE;
	}
	*authorize = g_strdup(QB_AUTHORIZE_URL);
	*token = g_strdup(QB_TOKEN_URL);
	*revoke = g_strdup(QB_REVOKE_URL);
	*api = g_strdup(g_strcmp0(environment, "sandbox") == 0 ? QB_API_SANDBOX : QB_API_PRODUCTION);
	return TRUE;
}

/* A YYYY-MM-DD date, or none. */
static gboolean
qb_date_ok(const gchar *text)
{
	g_autofree gchar *iso = NULL;
	g_autoptr(GDateTime) parsed = NULL;
	if (venture_string_is_empty(text))
		return TRUE;
	if (strlen(text) != 10)
		return FALSE;
	iso = g_strconcat(text, "T00:00:00Z", NULL);
	parsed = g_date_time_new_from_iso8601(iso, NULL);
	return parsed != NULL;
}

/**
 * venture_quickbooks_begin: (skip)
 * @database: the database the pending sign-in is kept beside
 * @config: the configuration (client id, environment)
 * @organization_id: the organization the import will land in
 * @user_id: who is connecting; only they may finish it
 * @redirect_uri: this server's callback, as registered with Intuit
 * @start: (nullable): the first day to import, YYYY-MM-DD; NULL for the
 *   company's start date
 * @export_date: (nullable): the last day, YYYY-MM-DD; NULL for today
 * @error: (out) (optional): why the sign-in cannot start
 *
 * Returns: (transfer full) (nullable): the Intuit sign-in address to send
 *   the browser to, carrying a one-use state good for ten minutes
 */
gchar *
venture_quickbooks_begin(VentureDatabase *database, VentureConfig *config, gint64 organization_id, gint64 user_id,
	const gchar *redirect_uri, const gchar *start, const gchar *export_date, GError **error)
{
	g_autofree gchar *client = qb_config_string(config, "quickbooks-client-id");
	g_autofree gchar *authorize = NULL, *token = NULL, *revoke = NULL, *api = NULL;
	g_autofree gchar *state = NULL, *escaped_client = NULL, *escaped_redirect = NULL;
	guint8 bytes[16];
	gint64 now = g_get_real_time() / G_USEC_PER_SEC;
	QbPending *pending;
	guint i;
	if (venture_string_is_empty(client))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_NOT_CONFIGURED,
			"QuickBooks is not connected to this server: set quickbooks.client_id and its secret's variable");
		return NULL;
	}
	if (organization_id <= 0)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
			"Pick the business the books go into before connecting QuickBooks");
		return NULL;
	}
	if (!qb_date_ok(start) || !qb_date_ok(export_date))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION, "start and export_date are YYYY-MM-DD");
		return NULL;
	}
	if (!qb_endpoints(config, &authorize, &token, &revoke, &api, error))
		return NULL;
	if (RAND_bytes(bytes, sizeof bytes) != 1)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_FAILED, "No randomness for the sign-in state");
		return NULL;
	}
	state = g_malloc0(sizeof bytes * 2 + 1);
	for (i = 0; i < sizeof bytes; i++)
		g_snprintf(state + i * 2, 3, "%02x", bytes[i]);
	g_hash_table_foreach_remove(qb_pending(database), qb_expired, &now);
	pending = g_new0(QbPending, 1);
	pending->organization = organization_id;
	pending->user = user_id;
	pending->expires = now + QB_PENDING_SECONDS;
	pending->start = g_strdup(venture_string_is_empty(start) ? NULL : start);
	pending->export_date = g_strdup(venture_string_is_empty(export_date) ? NULL : export_date);
	g_hash_table_replace(qb_pending(database), g_strdup(state), pending);
	escaped_client = g_uri_escape_string(client, NULL, FALSE);
	escaped_redirect = g_uri_escape_string(redirect_uri, NULL, FALSE);
	return g_strdup_printf("%s?client_id=%s&response_type=code&scope=" QB_SCOPE "&redirect_uri=%s&state=%s",
		authorize, escaped_client, escaped_redirect, state);
}

static void
qb_read_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	GError *error = NULL;
	gchar *text;
	(void)source;
	text = venture_quickbooks_read_company(data, cancellable, &error);
	if (text == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, text, g_free);
}

/**
 * venture_quickbooks_complete: (skip)
 * @database: the database
 * @config: the configuration
 * @state: the state Intuit sent back
 * @code: the one-time code
 * @realm: the company id Intuit sent back
 * @user_id: who came back; must be who began
 * @redirect_uri: the same callback address the sign-in named
 * @actor: (nullable): who the preview is made by
 * @error: (out) (optional): why there is no preview
 *
 * Consumes @state, reads the company on a worker (the request yields while
 * it waits) and makes a books import preview of it in the organization the
 * sign-in began for.
 *
 * Returns: (transfer full) (nullable): the books_import batch, in preview
 */
VentureEntity *
venture_quickbooks_complete(VentureDatabase *database, VentureConfig *config, const gchar *state, const gchar *code,
	const gchar *realm, gint64 user_id, const gchar *redirect_uri, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureQuickbooksRequest) request = NULL;
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(JsonObject) manifest = json_object_new();
	g_autofree gchar *text = NULL, *authorize = NULL, *secret_env = NULL, *currency = NULL;
	g_autofree gchar *start = NULL, *export_date = NULL;
	gint64 now = g_get_real_time() / G_USEC_PER_SEC;
	gint64 organization;
	QbPending *pending;
	VentureFiberWait *wait;
	GTask *task;
	g_hash_table_foreach_remove(qb_pending(database), qb_expired, &now);
	pending = state != NULL ? g_hash_table_lookup(qb_pending(database), state) : NULL;
	/* One answer for a state that is unknown, spent, expired or someone
	 * else's: nothing here says which. */
	if (pending == NULL || pending->user != user_id)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_UNAUTHENTICATED,
			"This QuickBooks sign-in is not one this server started for you, or it has expired; connect again");
		return NULL;
	}
	organization = pending->organization;
	start = g_strdup(pending->start);
	export_date = g_strdup(pending->export_date);
	g_hash_table_remove(qb_pending(database), state);
	if (venture_string_is_empty(code) || venture_string_is_empty(realm))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_UNAUTHENTICATED,
			"QuickBooks did not grant access to a company; nothing was read");
		return NULL;
	}
	request = g_new0(VentureQuickbooksRequest, 1);
	if (!qb_endpoints(config, &authorize, &request->token_url, &request->revoke_url, &request->api_base, error))
		return NULL;
	request->client_id = qb_config_string(config, "quickbooks-client-id");
	secret_env = qb_config_string(config, "quickbooks-client-secret-env");
	request->client_secret = g_strdup(!venture_string_is_empty(secret_env) && g_getenv(secret_env) != NULL ? g_getenv(secret_env) : "");
	if (venture_string_is_empty(request->client_secret))
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_NOT_CONFIGURED,
			"QuickBooks' client secret is not in the environment (%s)", secret_env != NULL ? secret_env : "unset");
		return NULL;
	}
	request->code = g_strdup(code);
	request->redirect_uri = g_strdup(redirect_uri);
	request->realm = g_strdup(realm);
	if (export_date == NULL)
	{
		g_autoptr(GDateTime) today = venture_time_now();
		export_date = g_date_time_format(today, "%Y-%m-%d");
	}
	request->as_of = g_strdup(export_date);
	request->timeout_seconds = QB_TIMEOUT_SECONDS;

	/* The reading, on a worker; the request yields while it runs. */
	wait = venture_fiber_wait_begin(database);
	task = g_task_new(NULL, NULL, venture_fiber_wait_ready, wait);
	g_task_set_source_tag(task, venture_quickbooks_complete);
	g_task_set_static_name(task, "venture-quickbooks-read");
	g_task_set_task_data(task, g_steal_pointer(&request), (GDestroyNotify)venture_quickbooks_request_free);
	g_task_run_in_thread(task, qb_read_thread);
	g_object_unref(task);
	result = venture_fiber_wait_end(wait);
	text = g_task_propagate_pointer(G_TASK(result), error);
	if (text == NULL)
		return NULL;

	/* Back on the main thread: the company becomes a manifest, and the
	 * manifest a preview, exactly as a file would. */
	if (!json_parser_load_from_data(parser, text, -1, error))
		return NULL;
	if (start == NULL)
	{
		JsonObject *company = json_node_get_object(json_parser_get_root(parser));
		JsonNode *info = json_object_get_member(company, "CompanyInfo");
		const gchar *begun = info != NULL && JSON_NODE_HOLDS_OBJECT(info)
			? json_object_get_string_member_with_default(json_node_get_object(info), "CompanyStartDate", "") : "";
		if (strlen(begun) < 10)
		{
			g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
				"QuickBooks does not say when the company started; connect again with a start date");
			return NULL;
		}
		start = g_strndup(begun, 10);
	}
	currency = venture_database_get_book_currency(database, organization);
	json_object_set_string_member(manifest, "source", "quickbooks_online");
	json_object_set_string_member(manifest, "start", start);
	json_object_set_string_member(manifest, "export_date", export_date);
	json_object_set_string_member(manifest, "currency", currency);
	json_object_set_member(manifest, "quickbooks", json_node_copy(json_parser_get_root(parser)));
	return venture_books_import_service_preview(venture_books_import_service_get(database), organization, manifest,
		actor, error);
}
