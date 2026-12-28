/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * POST /api/v1/hosted/signups: the hosted platform's daemon finishing a self
 * sign-up. A workspace administrator's service token asserts a verified
 * email; Venture creates or links the user, makes the business they own and
 * keeps a receipt, all in one transaction. Everything here goes through a
 * real hosted server and real bearer tokens, because the authority checks
 * live in the request path as much as in the service.
 *
 * What breaks if these regress: a retried sign-up makes a second user or a
 * second business; a failed step leaves an orphan; an ordinary member's
 * token -- or a browser session -- creates identities; an unknown member is
 * silently ignored; a deactivated person is revived by an email address;
 * a sign-up without the owner's names is accepted; the same key with a
 * changed name writes another business; an existing member's display name
 * is overwritten.
 */
#include <venture.h>
#include <libsoup/soup.h>
#include <string.h>
#include "venture-test-accounting.h"
#include "venture-test-util.h"
#include "venture-test-ready-database.h"

#define WORKSPACE "8f062b79-1d2b-4d7f-99e5-bd3bf588e05a"
#define ORIGIN "https://example.test:8443"
#define AUTHORITY "example.test:8443"
#define ISSUER "https://id.example.test/realms/lightsite"
#define SIGNUPS "/api/v1/hosted/signups"

typedef struct {
	VentureDatabase *db;
	VentureConfig *config;
	VentureContext *context;
	VentureWebServer *server;
	VentureTenantService *service;
	SoupSession *session;
	gchar *directory;
	gchar *admin_secret;
	gint64 admin_id;
	gint64 home;
} Fixture;

typedef struct { gboolean done; GBytes *body; GError *error; } Reply;

typedef struct {
	guint users;
	guint organizations;
	guint org_members;
	guint tenant_members;
	guint receipts;
} Counts;

static void
received(GObject *source, GAsyncResult *result, gpointer data)
{
	Reply *reply = data;
	reply->body = soup_session_send_and_read_finish(SOUP_SESSION(source), result, &reply->error);
	reply->done = TRUE;
}

/* One exchange; the status is returned, the body handed back as text. */
static guint
exchange(Fixture *f, const gchar *method, const gchar *path, const gchar *host, const gchar *cookie,
	const gchar *token, const gchar *content_type, const gchar *payload, gchar **out_cookie, gchar **out_body,
	gboolean *no_store)
{
	g_autofree gchar *url = g_strconcat(venture_web_server_get_base_url(f->server), path, NULL);
	g_autoptr(SoupMessage) message = soup_message_new(method, url);
	SoupMessageHeaders *headers = soup_message_get_request_headers(message);
	Reply reply = { FALSE, NULL, NULL };
	const gchar *bytes, *cache;
	gsize length;
	soup_message_set_flags(message, SOUP_MESSAGE_NO_REDIRECT);
	soup_message_headers_replace(headers, "Host", host ? host : AUTHORITY);
	if (cookie) soup_message_headers_replace(headers, "Cookie", cookie);
	if (token) {
		g_autofree gchar *header = g_strconcat("Bearer ", token, NULL);
		soup_message_headers_replace(headers, "Authorization", header);
	}
	if (payload) {
		g_autoptr(GBytes) body = g_bytes_new(payload, strlen(payload));
		soup_message_set_request_body_from_bytes(message, content_type, body);
	}
	soup_session_send_and_read_async(f->session, message, G_PRIORITY_DEFAULT, NULL, received, &reply);
	while (!reply.done) g_main_context_iteration(NULL, TRUE);
	g_assert_no_error(reply.error);
	if (out_cookie) {
		const gchar *set = soup_message_headers_get_one(soup_message_get_response_headers(message), "Set-Cookie");
		*out_cookie = set ? g_strndup(set, strcspn(set, ";")) : NULL;
	}
	cache = soup_message_headers_get_one(soup_message_get_response_headers(message), "Cache-Control");
	if (no_store) *no_store = g_strcmp0(cache, "no-store") == 0;
	bytes = g_bytes_get_data(reply.body, &length);
	if (out_body) *out_body = g_strndup(bytes, length);
	g_bytes_unref(reply.body);
	return soup_message_get_status(message);
}

/* A sign-up POST. Every answer from this route, refusals included, must be
 * uncacheable: a cached 200 would replay one person's account to another. */
static JsonNode *
signup_full(Fixture *f, const gchar *token, const gchar *host, const gchar *payload, guint expected)
{
	g_autofree gchar *body = NULL;
	g_autoptr(GError) error = NULL;
	JsonNode *node;
	gboolean no_store = FALSE;
	guint status = exchange(f, "POST", SIGNUPS, host, NULL, token, "application/json", payload, NULL, &body, &no_store);
	if (status != expected) g_test_message("unexpected %u for %s: %s", status, payload, body);
	g_assert_cmpuint(status, ==, expected);
	g_assert_true(no_store);
	node = venture_json_parse(body, &error);
	g_assert_no_error(error); g_assert_nonnull(node);
	return node;
}

static JsonNode *
signup(Fixture *f, const gchar *payload, guint expected)
{
	return signup_full(f, f->admin_secret, NULL, payload, expected);
}

static gchar *
body_for(const gchar *key, const gchar *email, const gchar *subject, const gchar *business)
{
	return g_strdup_printf("{\"first_name\":\"Alex\",\"last_name\":\"Example\",\"idempotency_key\":\"%s\",\"email\":\"%s\",\"issuer\":\"" ISSUER "\","
		"\"subject\":\"%s\",\"business_name\":\"%s\"}", key, email, subject, business);
}

static JsonNode *
get_json(Fixture *f, const gchar *path, const gchar *token, guint expected)
{
	g_autofree gchar *body = NULL;
	g_autoptr(GError) error = NULL;
	JsonNode *node;
	g_assert_cmpuint(exchange(f, "GET", path, NULL, NULL, token, NULL, NULL, NULL, &body, NULL), ==, expected);
	node = venture_json_parse(body, &error);
	g_assert_no_error(error);
	return node;
}

static void
sql(VentureDatabase *db, const gchar *statement)
{
	g_autoptr(GError) error = NULL;
	gboolean ok = venture_database_execute(db, statement, NULL, &error);
	g_assert_no_error(error); g_assert_true(ok);
}

static guint
count_type(VentureDatabase *db, GType type)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GPtrArray) rows = NULL;
	if (type == G_TYPE_INVALID) return 0;
	query = venture_query_new(type);
	venture_query_set_include_deleted(query, TRUE);
	rows = venture_database_find(db, query, &error);
	g_assert_no_error(error); g_assert_nonnull(rows);
	return rows->len;
}

static GType
receipt_type(void)
{
	return venture_entity_registry_lookup(venture_entity_registry_get_default(), "tenant_signup");
}

static Counts
counts(Fixture *f, gboolean with_org_members)
{
	Counts c;
	c.users = count_type(f->db, VENTURE_TYPE_USER);
	c.organizations = count_type(f->db, VENTURE_TYPE_ORGANIZATION);
	c.org_members = with_org_members ? count_type(f->db, VENTURE_TYPE_ORGANIZATION_MEMBERSHIP) : 0;
	c.tenant_members = count_type(f->db, VENTURE_TYPE_TENANT_MEMBERSHIP);
	c.receipts = count_type(f->db, receipt_type());
	return c;
}

static void
assert_counts(Counts a, Counts b)
{
	g_assert_cmpuint(a.users, ==, b.users);
	g_assert_cmpuint(a.organizations, ==, b.organizations);
	g_assert_cmpuint(a.org_members, ==, b.org_members);
	g_assert_cmpuint(a.tenant_members, ==, b.tenant_members);
	g_assert_cmpuint(a.receipts, ==, b.receipts);
}

/* Tokens are minted the way the account-identity tests mint them: saved
 * directly, so the access policy captures the membership snapshot. */
static gchar *
mint(VentureDatabase *db, gint64 user_id, gint role)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureApiToken) token = venture_api_token_new();
	gchar *secret;
	g_object_set(token, "name", "Hosted service", "user-id", user_id, "role", role, NULL);
	secret = venture_api_token_generate(token);
	g_assert_true(venture_database_save(db, VENTURE_ENTITY(token), NULL, &error)); g_assert_no_error(error);
	return secret;
}

/* What an accepted invitation produces, made under maintenance. */
static VentureEntity *
hosted_member(Fixture *f, const gchar *username, const gchar *email, gint64 organization, gint role, gboolean tenant)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureTenantMaintenance) maintenance = venture_tenant_service_enter_maintenance(f->service, "Provision a member", &error);
	g_autoptr(VentureEntity) tenant_member = NULL;
	g_autoptr(VentureEntity) org_member = NULL;
	VentureEntity *user = g_object_new(VENTURE_TYPE_USER, "username", username, "email", email, "display-name", "Established Person", "organization-id", organization,
		"role", VENTURE_USER_ROLE_EDITOR, "active", TRUE, NULL);
	g_assert_no_error(error); g_assert_nonnull(maintenance);
	g_assert_true(venture_user_set_password(VENTURE_USER(user), "member-test-password", 2000, &error));
	{ gboolean saved = venture_database_save(f->db, user, NULL, &error); g_assert_no_error(error); g_assert_true(saved); }
	if (tenant) {
		tenant_member = g_object_new(VENTURE_TYPE_TENANT_MEMBERSHIP, "name", username,
			"user-id", venture_entity_get_id(user), "role", VENTURE_TENANT_ROLE_MEMBER, "active", TRUE, NULL);
		g_assert_true(venture_database_save(f->db, tenant_member, NULL, &error)); g_assert_no_error(error);
		org_member = g_object_new(VENTURE_TYPE_ORGANIZATION_MEMBERSHIP, "organization-id", organization,
			"user-id", venture_entity_get_id(user), "role", role, "active", TRUE, NULL);
		g_assert_true(venture_database_save(f->db, org_member, NULL, &error)); g_assert_no_error(error);
	}
	g_assert_true(venture_tenant_maintenance_finish(maintenance, &error)); g_assert_no_error(error);
	return user;
}

static VentureEntity *
organization_member(Fixture *f, gint64 organization, gint64 user)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_ORGANIZATION_MEMBERSHIP);
	VentureEntity *member;
	venture_query_set_organization(query, organization);
	venture_query_add_filter_int(query, "user-id", VENTURE_FILTER_OP_EQ, user, NULL);
	member = venture_database_find_one(f->db, query, &error);
	g_assert_no_error(error);
	return member;
}

static guint
login_status(Fixture *f, const gchar *username, const gchar *password, gchar **cookie)
{
	g_autofree gchar *form = g_strdup_printf("username=%s&password=%s", username, password);
	return exchange(f, "POST", "/login", NULL, NULL, NULL, "application/x-www-form-urlencoded", form, cookie, NULL, NULL);
}

static void
setup(Fixture *f, gconstpointer data)
{
	g_autoptr(GInetAddress) loopback_address = g_inet_address_new_loopback(G_SOCKET_FAMILY_IPV4);
	g_autofree gchar *loopback = g_inet_address_to_string(loopback_address);
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_USER);
	g_autoptr(GPtrArray) users = NULL;
	g_autoptr(VentureEntity) home = g_object_new(VENTURE_TYPE_ORGANIZATION, "name", "Provider", "active", TRUE,
		"is-default", TRUE, NULL);
	gboolean ok;
	(void)data;
	f->db = venture_test_accounting_database(&error); g_assert_no_error(error);
	f->config = venture_config_new();
	f->directory = g_dir_make_tmp("venture-signup-XXXXXX", &error); g_assert_no_error(error);
	f->session = soup_session_new_with_options("timeout", 10, NULL);
	g_object_set(f->config, "hosted-enabled", TRUE, "hosted-workspace-id", WORKSPACE, "hosted-origin", ORIGIN,
		"security-password-iterations", (gint64)2000, "state-dir", f->directory,
		"server-bind-address", loopback, "server-port", (gint64)0, NULL);
	ok = venture_test_database_make_ready(f->db, &error);
	g_assert_no_error(error); g_assert_true(ok);
	f->service = venture_tenant_service_get(f->db);
	g_assert_true(venture_tenant_service_configure(f->service, f->config, &error)); g_assert_no_error(error);
	g_assert_true(venture_tenant_service_initialize(f->service, &error)); g_assert_no_error(error);
	g_assert_true(venture_database_save(f->db, home, NULL, &error)); g_assert_no_error(error);
	f->home = venture_entity_get_id(home);
	g_assert_true(venture_tenant_service_bootstrap_admin(f->service, f->config, "provisioner", "private-test-password",
		FALSE, "Sign-up fixture", &error)); g_assert_no_error(error);
	users = venture_database_find(f->db, query, &error); g_assert_no_error(error);
	g_assert_cmpuint(users->len, ==, 1);
	f->admin_id = venture_entity_get_id(g_ptr_array_index(users, 0));
	f->admin_secret = mint(f->db, f->admin_id, VENTURE_USER_ROLE_EDITOR);
	f->context = venture_context_new(f->config, f->db);
	f->server = venture_web_server_new(f->context, &error); g_assert_no_error(error);
	g_assert_true(venture_web_server_start(f->server, &error)); g_assert_no_error(error);
}

static void
teardown(Fixture *f, gconstpointer data)
{
	(void)data;
	venture_web_server_stop(f->server);
	g_clear_object(&f->server);
	g_clear_object(&f->context);
	g_clear_object(&f->session);
	venture_test_accounting_database_cleanup(f->db);
	g_clear_object(&f->db);
	g_clear_object(&f->config);
	venture_test_remove_tree(f->directory);
	g_free(f->directory);
	g_free(f->admin_secret);
}

/* A new person: a passwordless active user, a business, an owner
 * membership, a receipt, and an ordinary account reference. */
static void
test_creates_owner(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *payload = body_for("signup:new-1", "new.owner@example.test", "kc-sub-1", "Example Co");
	g_autofree gchar *identity_path = NULL, *owner_secret = NULL, *password_hash = NULL, *username = NULL;
	g_autofree gchar *email = NULL, *name = NULL, *cookie = NULL;
	g_autoptr(JsonNode) result = NULL, identity = NULL;
	g_autoptr(VentureEntity) user = NULL, organization = NULL, member = NULL;
	JsonObject *object;
	Counts before = counts(f, TRUE), after;
	gint64 user_id, organization_id;
	gboolean active = FALSE;
	gint role = 0;
	(void)data;
	result = signup(f, payload, 201);
	object = json_node_get_object(result);
	g_assert_cmpuint(json_object_get_size(object), ==, 7);
	g_assert_true(g_str_has_prefix(json_object_get_string_member(object, "schedule_token"), "vk_"));
	g_assert_cmpstr(json_object_get_string_member(object, "origin"), ==, ORIGIN);
	g_assert_cmpstr(json_object_get_string_member(object, "workspace_id"), ==, WORKSPACE);
	g_assert_false(json_object_get_boolean_member(object, "linked"));
	g_assert_cmpstr(json_object_get_string_member(object, "state"), ==, "active");
	organization_id = json_object_get_int_member(object, "organization_id");
	user_id = json_object_get_int_member(object, "user_id");
	g_assert_cmpint(organization_id, >, 0); g_assert_cmpint(user_id, >, 0);
	after = counts(f, TRUE);
	g_assert_cmpuint(after.users, ==, before.users + 1);
	g_assert_cmpuint(after.organizations, ==, before.organizations + 1);
	g_assert_cmpuint(after.org_members, ==, before.org_members + 1);
	g_assert_cmpuint(after.tenant_members, ==, before.tenant_members + 1);
	g_assert_cmpuint(after.receipts, ==, before.receipts + 1);

	user = venture_database_get(f->db, VENTURE_TYPE_USER, user_id, &error); g_assert_no_error(error);
	g_object_get(user, "username", &username, "email", &email, "password-hash", &password_hash,
		"active", &active, "role", &role, NULL);
	g_assert_cmpstr(username, ==, "new.owner");
	{
		/* A friendly name for screens and mail, never a raw ID. */
		g_autofree gchar *display = NULL;
		g_object_get(user, "display-name", &display, NULL);
		g_assert_cmpstr(display, ==, "Alex Example");
	}
	g_assert_cmpstr(email, ==, "new.owner@example.test");
	g_assert_true(venture_string_is_empty(password_hash));
	g_assert_true(active);
	g_assert_cmpint(role, ==, VENTURE_USER_ROLE_EDITOR);
	/* A member of the workspace, never its administrator. */
	g_assert_true(venture_tenant_service_is_member(f->service, user_id, FALSE));
	g_assert_false(venture_tenant_service_is_member(f->service, user_id, TRUE));

	organization = venture_database_get(f->db, VENTURE_TYPE_ORGANIZATION, organization_id, &error); g_assert_no_error(error);
	g_object_get(organization, "name", &name, "active", &active, NULL);
	g_assert_cmpstr(name, ==, "Example Co"); g_assert_true(active);
	member = organization_member(f, organization_id, user_id);
	g_assert_nonnull(member);
	g_object_get(member, "role", &role, "active", &active, NULL);
	g_assert_cmpint(role, ==, VENTURE_ORGANIZATION_ROLE_OWNER); g_assert_true(active);

	/* No password exists, so password sign-in cannot succeed. */
	g_assert_false(venture_user_check_password(VENTURE_USER(user), "anything"));
	g_assert_cmpuint(login_status(f, "new.owner", "anything", &cookie), !=, 302);

	/* The reference is an ordinary account: the owner's own credential
	 * validates it exactly like any other business. */
	owner_secret = mint(f->db, user_id, VENTURE_USER_ROLE_EDITOR);
	identity_path = g_strdup_printf("/api/v1/account-identity/%" G_GINT64_FORMAT, organization_id);
	identity = get_json(f, identity_path, owner_secret, 200);
	g_assert_cmpuint(json_object_get_size(json_node_get_object(identity)), ==, 4);
	g_assert_cmpstr(json_object_get_string_member(json_node_get_object(identity), "origin"), ==, ORIGIN);
	g_assert_cmpstr(json_object_get_string_member(json_node_get_object(identity), "workspace_id"), ==, WORKSPACE);
	g_assert_cmpint(json_object_get_int_member(json_node_get_object(identity), "organization_id"), ==, organization_id);
	g_assert_cmpstr(json_object_get_string_member(json_node_get_object(identity), "state"), ==, "active");
	/* The service token is not enlarged by the business it just made: its
	 * snapshot predates that organization, as for any later grant. */
	g_clear_pointer(&identity, json_node_unref);
	identity = get_json(f, identity_path, f->admin_secret, 403);
}

/* A known person, by a differently-cased address: linked, not duplicated. */
static void
test_links_existing(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) olive = hosted_member(f, "olive", "Olive.Owner@Example.Test", f->home, VENTURE_ORGANIZATION_ROLE_VIEWER, TRUE);
	g_autofree gchar *payload = body_for("signup:olive", "olive.owner@example.test", "kc-sub-olive", "Example Studio");
	g_autoptr(JsonNode) result = NULL;
	g_autoptr(VentureEntity) user = NULL, member = NULL;
	Counts before = counts(f, TRUE), after;
	gint64 organization_id;
	gint role = 0;
	gboolean active = FALSE;
	(void)data;
	result = signup(f, payload, 201);
	g_assert_true(json_object_get_boolean_member(json_node_get_object(result), "linked"));
	g_assert_cmpint(json_object_get_int_member(json_node_get_object(result), "user_id"), ==, venture_entity_get_id(olive));
	organization_id = json_object_get_int_member(json_node_get_object(result), "organization_id");
	after = counts(f, TRUE);
	g_assert_cmpuint(after.users, ==, before.users);
	g_assert_cmpuint(after.tenant_members, ==, before.tenant_members);
	g_assert_cmpuint(after.organizations, ==, before.organizations + 1);
	g_assert_cmpuint(after.org_members, ==, before.org_members + 1);
	g_assert_cmpuint(after.receipts, ==, before.receipts + 1);
	/* Linking changes nothing about the person: password, role, workspace
	 * membership and existing businesses stay as they were. */
	user = venture_database_get(f->db, VENTURE_TYPE_USER, venture_entity_get_id(olive), &error); g_assert_no_error(error);
	g_assert_true(venture_user_check_password(VENTURE_USER(user), "member-test-password"));
	{
		g_autofree gchar *display = NULL;
		g_object_get(user, "display-name", &display, NULL);
		g_assert_cmpstr(display, ==, "Established Person");
	}
	g_assert_true(venture_tenant_service_is_member(f->service, venture_entity_get_id(olive), FALSE));
	g_assert_false(venture_tenant_service_is_member(f->service, venture_entity_get_id(olive), TRUE));
	member = organization_member(f, organization_id, venture_entity_get_id(olive));
	g_object_get(member, "role", &role, "active", &active, NULL);
	g_assert_cmpint(role, ==, VENTURE_ORGANIZATION_ROLE_OWNER); g_assert_true(active);
	g_clear_object(&member);
	member = organization_member(f, f->home, venture_entity_get_id(olive));
	g_object_get(member, "role", &role, NULL);
	g_assert_cmpint(role, ==, VENTURE_ORGANIZATION_ROLE_VIEWER);
}

/* A retry is answered from the receipt; a reused key with another body is
 * a conflict. Neither writes a row. */
static void
test_replay(Fixture *f, gconstpointer data)
{
	g_autofree gchar *payload = body_for("signup:replay", "replay@example.test", "kc-sub-replay", "Replay Co");
	g_autofree gchar *other_name = body_for("signup:replay", "replay@example.test", "kc-sub-replay", "Replay Company");
	g_autofree gchar *other_email = body_for("signup:replay", "other@example.test", "kc-sub-replay", "Replay Co");
	g_autofree gchar *other_subject = body_for("signup:replay", "replay@example.test", "kc-sub-other", "Replay Co");
	g_autofree gchar *first_text = NULL, *second_text = NULL;
	g_autoptr(JsonNode) first = NULL, second = NULL, conflict = NULL;
	Counts created;
	(void)data;
	first = signup(f, payload, 201);
	g_assert_true(g_str_has_prefix(json_object_get_string_member(json_node_get_object(first), "schedule_token"), "vk_"));
	created = counts(f, TRUE);
	second = signup(f, payload, 200);
	g_assert_false(json_object_has_member(json_node_get_object(second), "schedule_token"));
	json_object_remove_member(json_node_get_object(first), "schedule_token");
	first_text = venture_json_to_string(first, FALSE);
	second_text = venture_json_to_string(second, FALSE);
	g_assert_cmpstr(first_text, ==, second_text);
	assert_counts(counts(f, TRUE), created);
	conflict = signup(f, other_name, 409); g_clear_pointer(&conflict, json_node_unref);
	conflict = signup(f, other_email, 409); g_clear_pointer(&conflict, json_node_unref);
	conflict = signup(f, other_subject, 409); g_clear_pointer(&conflict, json_node_unref);
	assert_counts(counts(f, TRUE), created);
	/* Still answered from the receipt after the conflicts. */
	g_clear_pointer(&second, json_node_unref); g_clear_pointer(&second_text, g_free);
	second = signup(f, payload, 200);
	second_text = venture_json_to_string(second, FALSE);
	g_assert_cmpstr(first_text, ==, second_text);
	assert_counts(counts(f, TRUE), created);
}

static void
test_schedule_token(Fixture *f, gconstpointer data)
{
	g_autofree gchar *payload = body_for("signup:schedule", "schedule@example.test", "kc-sub-schedule", "Schedule Co");
	g_autofree gchar *second_payload = body_for("signup:schedule-other", "schedule@example.test", "kc-sub-schedule", "Other Co");
	g_autoptr(JsonNode) result = signup(f, payload, 201);
	g_autoptr(JsonNode) second = NULL;
	g_autofree gchar *token = g_strdup(json_object_get_string_member(json_node_get_object(result), "schedule_token"));
	g_autofree gchar *body = NULL, *path = NULL, *sweep = NULL, *other = NULL, *replacement = NULL, *second_token = NULL;
	g_autoptr(JsonNode) rotated = NULL;
	gint64 organization = json_object_get_int_member(json_node_get_object(result), "organization_id");
	guint status;
	(void)data;
	path = g_strdup_printf("/api/v1/organization/%" G_GINT64_FORMAT, organization);
	g_assert_cmpuint(exchange(f, "GET", path, NULL, NULL, token, NULL, NULL, NULL, &body, NULL), ==, 403);
	sweep = g_strdup_printf("{\"organization_id\":%" G_GINT64_FORMAT ",\"limit\":25}", organization);
	status = exchange(f, "POST", "/api/v1/dunning_policy/0/actions/sweep", NULL, NULL, token,
		"application/json", sweep, NULL, NULL, NULL);
	g_assert_cmpuint(status, ==, 200);
	second = signup(f, second_payload, 201);
	second_token = g_strdup(json_object_get_string_member(json_node_get_object(second), "schedule_token"));
	other = g_strdup_printf("{\"organization_id\":%" G_GINT64_FORMAT ",\"limit\":25}",
		json_object_get_int_member(json_node_get_object(second), "organization_id"));
	status = exchange(f, "POST", "/api/v1/dunning_policy/0/actions/sweep", NULL, NULL, token,
		"application/json", other, NULL, NULL, NULL);
	g_assert_cmpuint(status, !=, 200);
	status = exchange(f, "POST", "/api/v1/dunning_policy/0/actions/sweep", NULL, NULL, second_token,
		"application/json", sweep, NULL, NULL, NULL);
	g_assert_cmpuint(status, !=, 200);
	g_free(path); path = g_strdup_printf("/api/v1/hosted/schedule-tokens/%" G_GINT64_FORMAT "/rotate", organization);
	g_clear_pointer(&body, g_free);
	g_assert_cmpuint(exchange(f, "POST", path, NULL, NULL, f->admin_secret, NULL, NULL, NULL, &body, NULL), ==, 200);
	rotated = venture_json_parse(body, NULL);
	g_assert_nonnull(rotated);
	replacement = g_strdup(json_object_get_string_member(json_node_get_object(rotated), "schedule_token"));
	g_assert_true(g_str_has_prefix(replacement, "vk_"));
	g_assert_cmpuint(exchange(f, "POST", "/api/v1/dunning_policy/0/actions/sweep", NULL, NULL, token,
		"application/json", sweep, NULL, NULL, NULL), ==, 401);
	g_free(path); path = g_strdup_printf("/api/v1/hosted/schedule-tokens/%" G_GINT64_FORMAT "/revoke", organization);
	g_assert_cmpuint(exchange(f, "POST", path, NULL, NULL, f->admin_secret, NULL, NULL, NULL, NULL, NULL), ==, 200);
	g_assert_cmpuint(exchange(f, "POST", "/api/v1/dunning_policy/0/actions/sweep", NULL, NULL, replacement,
		"application/json", sweep, NULL, NULL, NULL), ==, 401);
}

/* An email is evidence of who someone is, never a way to revive them. */
static void
test_refuses_unavailable_identity(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) ivy = hosted_member(f, "ivy", "ivy@example.test", f->home, VENTURE_ORGANIZATION_ROLE_VIEWER, TRUE);
	g_autoptr(VentureEntity) dee = hosted_member(f, "dee", "dee@example.test", f->home, VENTURE_ORGANIZATION_ROLE_VIEWER, TRUE);
	g_autoptr(VentureEntity) ops = hosted_member(f, "ops", "ops@example.test", f->home, VENTURE_ORGANIZATION_ROLE_VIEWER, FALSE);
	g_autofree gchar *inactive = g_strdup_printf("UPDATE users SET active=FALSE WHERE id=%" G_GINT64_FORMAT, venture_entity_get_id(ivy));
	g_autofree gchar *deleted = g_strdup_printf("UPDATE users SET deleted_at='2026-01-01T00:00:00Z' WHERE id=%" G_GINT64_FORMAT, venture_entity_get_id(dee));
	g_autofree gchar *ivy_body = body_for("signup:ivy", "IVY@example.test", "kc-ivy", "Ivy Ltd");
	g_autofree gchar *dee_body = body_for("signup:dee", "dee@example.test", "kc-dee", "Dee Ltd");
	g_autofree gchar *ops_body = body_for("signup:ops", "ops@example.test", "kc-ops", "Ops Ltd");
	g_autoptr(JsonNode) result = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) stored = NULL;
	Counts before;
	gboolean active = TRUE;
	(void)data;
	sql(f->db, inactive);
	sql(f->db, deleted);
	before = counts(f, TRUE);
	result = signup(f, ivy_body, 409); g_clear_pointer(&result, json_node_unref);
	result = signup(f, dee_body, 409); g_clear_pointer(&result, json_node_unref);
	/* An identity outside the workspace membership -- a support operator,
	 * say -- cannot be turned into a customer by its address either. */
	result = signup(f, ops_body, 409); g_clear_pointer(&result, json_node_unref);
	assert_counts(counts(f, TRUE), before);
	stored = venture_database_get(f->db, VENTURE_TYPE_USER, venture_entity_get_id(ivy), &error); g_assert_no_error(error);
	g_object_get(stored, "active", &active, NULL);
	g_assert_false(active);
	g_assert_false(venture_tenant_service_is_member(f->service, venture_entity_get_id(ops), FALSE));
}

/* Only a workspace administrator's bearer token may sign people up; its
 * authority is checked now and as captured when the token was minted. */
static void
test_authority(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) mo = hosted_member(f, "mo", "mo@example.test", f->home, VENTURE_ORGANIZATION_ROLE_OWNER, TRUE);
	g_autofree gchar *payload = body_for("signup:authority", "authority@example.test", "kc-auth", "Authority Ltd");
	g_autofree gchar *member_secret = mint(f->db, venture_entity_get_id(mo), VENTURE_USER_ROLE_EDITOR);
	g_autofree gchar *viewer_secret = mint(f->db, f->admin_id, VENTURE_USER_ROLE_VIEWER);
	g_autofree gchar *unsnapshotted = mint(f->db, f->admin_id, VENTURE_USER_ROLE_EDITOR);
	g_autofree gchar *cookie = NULL, *body = NULL, *strip = NULL;
	g_autoptr(JsonNode) result = NULL;
	Counts before = counts(f, TRUE);
	(void)data;
	result = signup_full(f, NULL, NULL, payload, 401); g_clear_pointer(&result, json_node_unref);
	result = signup_full(f, "invalid", NULL, payload, 401); g_clear_pointer(&result, json_node_unref);
	/* A browser session is not a service credential. */
	g_assert_cmpuint(login_status(f, "provisioner", "private-test-password", &cookie), ==, 302);
	g_assert_nonnull(cookie);
	g_assert_cmpuint(exchange(f, "POST", SIGNUPS, NULL, cookie, NULL, "application/json", payload, NULL, &body, NULL), ==, 401);
	result = signup_full(f, member_secret, NULL, payload, 403); g_clear_pointer(&result, json_node_unref);
	result = signup_full(f, viewer_secret, NULL, payload, 403); g_clear_pointer(&result, json_node_unref);
	result = signup_full(f, f->admin_secret, "wrong.example", payload, 403); g_clear_pointer(&result, json_node_unref);
	/* The token's own record of workspace authority is required as well as
	 * the current membership. */
	strip = g_strdup_printf("UPDATE api_tokens SET membership_snapshot='{}' WHERE id=(SELECT MAX(id) FROM api_tokens)");
	sql(f->db, strip);
	result = signup_full(f, unsnapshotted, NULL, payload, 403); g_clear_pointer(&result, json_node_unref);
	sql(f->db, "UPDATE tenant_workspaces SET state='read_only'");
	result = signup(f, payload, 403); g_clear_pointer(&result, json_node_unref);
	sql(f->db, "UPDATE tenant_workspaces SET state='active'");
	sql(f->db, "UPDATE tenant_memberships SET role='member' WHERE name='provisioner'");
	result = signup(f, payload, 403); g_clear_pointer(&result, json_node_unref);
	sql(f->db, "UPDATE tenant_memberships SET role='admin' WHERE name='provisioner'");
	assert_counts(counts(f, TRUE), before);
	result = signup(f, payload, 201);
}

/* The newest token row, read as the server's own code reads it. */
static VentureEntity *
last_token(Fixture *f)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_API_TOKEN);
	VentureEntity *token;
	venture_query_add_order(query, "id", VENTURE_SORT_DESCENDING, NULL);
	token = venture_database_find_one(f->db, query, &error);
	g_assert_no_error(error); g_assert_nonnull(token);
	return token;
}

/* The credential an operator mints on the server for the sign-up and billing
 * programs (VENTURE #1052). If this regresses, either those programs stop
 * every ninety days, or a leaked one opens the whole workspace. */
static void
test_service_token(Fixture *f, gconstpointer data)
{
	static const gchar *const elsewhere[] = {
		"/api/v1/organization", "/api/v1/user", "/api/v1/api_token", "/api/v1/schema", "/account/tokens", "/",
		"/api/v1/hosted" };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *payload = body_for("signup:service", "service@example.test", "kc-service", "Service Ltd");
	g_autofree gchar *again = body_for("signup:service-2", "service2@example.test", "kc-service-2", "Second Ltd");
	g_autofree gchar *both = NULL, *billing = NULL, *dated = NULL, *scopes = NULL, *cookie = NULL, *page = NULL;
	g_autoptr(JsonNode) result = NULL;
	g_autoptr(VentureEntity) token = NULL, ended = NULL;
	g_autoptr(GDateTime) end = NULL, used = NULL, now = g_date_time_new_now_utc();
	guint i;
	(void)data;

	/* Until revoked: no end, whatever the ninety-day bound says. */
	both = venture_tenant_service_create_service_token(f->service, "provisioner",
		" hosted:billing , hosted:provisioning", 0, "Sign-up and billing daemon", &error);
	g_assert_no_error(error); g_assert_nonnull(both);
	token = last_token(f);
	g_object_get(token, "expires-at", &end, "scopes", &scopes, NULL);
	g_assert_null(end);
	g_assert_cmpstr(scopes, ==, "hosted:provisioning,hosted:billing");
	result = signup_full(f, both, NULL, payload, 201); g_clear_pointer(&result, json_node_unref);

	/* The administrator's rights do not come with it. */
	for (i = 0; i < G_N_ELEMENTS(elsewhere); i++) {
		guint status = exchange(f, "GET", elsewhere[i], NULL, NULL, both, NULL, NULL, NULL, NULL, NULL);
		if (status != 403) g_test_message("%s answered %u", elsewhere[i], status);
		g_assert_cmpuint(status, ==, 403);
	}
	g_assert_cmpuint(exchange(f, "POST", "/api/v1/tokens", NULL, NULL, both, "application/json", "{}", NULL, NULL, NULL), ==, 403);

	/* One scope alone does not open the other's routes. */
	billing = venture_tenant_service_create_service_token(f->service, "provisioner", "hosted:billing", 0, "Billing", &error);
	g_assert_no_error(error);
	g_assert_cmpuint(exchange(f, "POST", SIGNUPS, NULL, NULL, billing, "application/json", again, NULL, NULL, NULL), ==, 403);
	g_assert_true(venture_tenant_service_scope_allows("hosted:billing", "/api/v1/hosted/billing/enroll"));
	g_assert_false(venture_tenant_service_scope_allows("hosted:provisioning", "/api/v1/hosted/billing/enroll"));
	g_assert_false(venture_tenant_service_scope_allows("hosted:provisioning", "/api/v1/hosted//billing/enroll"));
	g_assert_false(venture_tenant_service_scope_allows("hosted:provisioning", "/api/v1/hosted/%62illing/enroll"));
	g_assert_true(venture_tenant_service_scope_allows("hosted:provisioning", SIGNUPS));
	g_assert_false(venture_tenant_service_scope_allows("metrics,hosted:billing", "/metrics"));
	g_assert_true(venture_tenant_service_scope_allows("metrics", "/metrics"));
	g_assert_true(venture_tenant_service_scope_allows(NULL, "/api/v1/user"));

	/* An end of the operator's choice, well past ninety days. */
	dated = venture_tenant_service_create_service_token(f->service, "provisioner", "hosted:provisioning", 730, "Two years", &error);
	g_assert_no_error(error);
	ended = last_token(f);
	g_object_get(ended, "expires-at", &end, NULL);
	g_assert_nonnull(end);
	g_assert_cmpint(g_date_time_difference(end, now) / G_TIME_SPAN_DAY, >=, 729);
	g_assert_cmpint(g_date_time_difference(end, now) / G_TIME_SPAN_DAY, <=, 730);

	/* Listed with its last use beside the administrator's others. */
	g_clear_object(&token);
	{
		g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_API_TOKEN);
		venture_query_add_filter_string(query, "description", VENTURE_FILTER_OP_EQ, "Sign-up and billing daemon", NULL);
		token = venture_database_find_one(f->db, query, &error);
		g_assert_no_error(error); g_assert_nonnull(token);
	}
	g_object_get(token, "last-used-at", &used, NULL);
	g_assert_nonnull(used);
	g_assert_cmpuint(login_status(f, "provisioner", "private-test-password", &cookie), ==, 302);
	g_assert_cmpuint(exchange(f, "GET", "/account/tokens", NULL, cookie, NULL, NULL, NULL, NULL, &page, NULL), ==, 200);
	g_assert_nonnull(strstr(page, "Hosted service"));

	/* Revoking it, or ending the administrator's authority, ends it. */
	g_object_set(token, "active", FALSE, NULL);
	g_assert_true(venture_database_save(f->db, token, NULL, &error)); g_assert_no_error(error);
	result = signup_full(f, both, NULL, again, 401); g_clear_pointer(&result, json_node_unref);
	sql(f->db, "UPDATE tenant_memberships SET role='member' WHERE name='provisioner'");
	result = signup_full(f, dated, NULL, again, 403); g_clear_pointer(&result, json_node_unref);
	sql(f->db, "UPDATE tenant_memberships SET role='admin' WHERE name='provisioner'");
	result = signup_full(f, dated, NULL, again, 201);
}

/* Who may be given one, and by whom. Nothing refused leaves a token. */
static void
test_service_token_refused(Fixture *f, gconstpointer data)
{
	static const struct { const gchar *username, *scopes; gint days; const gchar *reason; } refused[] = {
		{ "nobody", "hosted:billing", 0, "Reason" },
		{ "member", "hosted:billing", 0, "Reason" },
		{ "provisioner", "", 0, "Reason" },
		{ "provisioner", "hosted:everything", 0, "Reason" },
		{ "provisioner", "hosted:billing,metrics", 0, "Reason" },
		{ "provisioner", "hosted:billing", -1, "Reason" },
		{ "provisioner", "hosted:billing", 3651, "Reason" },
		{ "provisioner", "hosted:billing", 0, "" } };
	g_autoptr(VentureEntity) member = hosted_member(f, "member", "member@example.test", f->home, VENTURE_ORGANIZATION_ROLE_OWNER, TRUE);
	guint i, before = count_type(f->db, VENTURE_TYPE_API_TOKEN);
	(void)data;
	for (i = 0; i < G_N_ELEMENTS(refused); i++) {
		g_autoptr(GError) error = NULL;
		g_assert_null(venture_tenant_service_create_service_token(f->service, refused[i].username,
			refused[i].scopes, refused[i].days, refused[i].reason, &error));
		g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED);
	}
	/* A request, whoever makes it, is not the operator at the server. */
	{
		g_autoptr(GError) error = NULL;
		g_autoptr(VentureAuthPrincipal) actor = g_new0(VentureAuthPrincipal, 1);
		g_autoptr(VentureAccessScope) scope = NULL;
		actor->authenticated = TRUE; actor->user_id = f->admin_id; actor->role = VENTURE_USER_ROLE_EDITOR;
		scope = venture_access_policy_enter(venture_database_get_access_policy(f->db), actor);
		g_assert_null(venture_tenant_service_create_service_token(f->service, "provisioner", "hosted:billing", 0, "Reason", &error));
		g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED);
	}
	g_assert_cmpuint(count_type(f->db, VENTURE_TYPE_API_TOKEN), ==, before);
}

/* The body is a closed, bounded object. Every refusal writes nothing. */
static void
test_body(Fixture *f, gconstpointer data)
{
	static const gchar *const refused[] = {
		"not json",
		"[]",
		"{}",
		"\"text\"",
		"{\"first_name\":\"Alex\",\"last_name\":\"Example\",\"idempotency_key\":\"k1\",\"email\":\"a@example.test\",\"issuer\":\"" ISSUER "\",\"subject\":\"s\"}",
		"{\"first_name\":\"Alex\",\"last_name\":\"Example\",\"idempotency_key\":\"k1\",\"email\":\"a@example.test\",\"issuer\":\"" ISSUER "\",\"subject\":\"s\",\"business_name\":\"B\",\"role\":\"admin\"}",
		"{\"first_name\":\"Alex\",\"last_name\":\"Example\",\"idempotency_key\":1,\"email\":\"a@example.test\",\"issuer\":\"" ISSUER "\",\"subject\":\"s\",\"business_name\":\"B\"}",
		"{\"first_name\":\"Alex\",\"last_name\":\"Example\",\"idempotency_key\":\"k1\",\"email\":null,\"issuer\":\"" ISSUER "\",\"subject\":\"s\",\"business_name\":\"B\"}",
		"{\"first_name\":\"Alex\",\"last_name\":\"Example\",\"idempotency_key\":\"k1\",\"email\":\"a@example.test\",\"issuer\":\"" ISSUER "\",\"subject\":\"s\",\"business_name\":{\"x\":1}}",
		"{\"first_name\":\"Alex\",\"last_name\":\"Example\",\"idempotency_key\":\"\",\"email\":\"a@example.test\",\"issuer\":\"" ISSUER "\",\"subject\":\"s\",\"business_name\":\"B\"}",
		"{\"first_name\":\"Alex\",\"last_name\":\"Example\",\"idempotency_key\":\"has space\",\"email\":\"a@example.test\",\"issuer\":\"" ISSUER "\",\"subject\":\"s\",\"business_name\":\"B\"}",
		"{\"first_name\":\"Alex\",\"last_name\":\"Example\",\"idempotency_key\":\"k/1\",\"email\":\"a@example.test\",\"issuer\":\"" ISSUER "\",\"subject\":\"s\",\"business_name\":\"B\"}",
		"{\"first_name\":\"Alex\",\"last_name\":\"Example\",\"idempotency_key\":\"k1\",\"email\":\"no-at.example.test\",\"issuer\":\"" ISSUER "\",\"subject\":\"s\",\"business_name\":\"B\"}",
		"{\"first_name\":\"Alex\",\"last_name\":\"Example\",\"idempotency_key\":\"k1\",\"email\":\"a@b@example.test\",\"issuer\":\"" ISSUER "\",\"subject\":\"s\",\"business_name\":\"B\"}",
		"{\"first_name\":\"Alex\",\"last_name\":\"Example\",\"idempotency_key\":\"k1\",\"email\":\"a b@example.test\",\"issuer\":\"" ISSUER "\",\"subject\":\"s\",\"business_name\":\"B\"}",
		"{\"first_name\":\"Alex\",\"last_name\":\"Example\",\"idempotency_key\":\"k1\",\"email\":\"@example.test\",\"issuer\":\"" ISSUER "\",\"subject\":\"s\",\"business_name\":\"B\"}",
		"{\"first_name\":\"Alex\",\"last_name\":\"Example\",\"idempotency_key\":\"k1\",\"email\":\"a@localhost\",\"issuer\":\"" ISSUER "\",\"subject\":\"s\",\"business_name\":\"B\"}",
		"{\"first_name\":\"Alex\",\"last_name\":\"Example\",\"idempotency_key\":\"k1\",\"email\":\"a@example.test\",\"issuer\":\"http://id.example.test/realms/x\",\"subject\":\"s\",\"business_name\":\"B\"}",
		"{\"first_name\":\"Alex\",\"last_name\":\"Example\",\"idempotency_key\":\"k1\",\"email\":\"a@example.test\",\"issuer\":\"https://u:p@id.example.test/realms/x\",\"subject\":\"s\",\"business_name\":\"B\"}",
		"{\"first_name\":\"Alex\",\"last_name\":\"Example\",\"idempotency_key\":\"k1\",\"email\":\"a@example.test\",\"issuer\":\"https://id.example.test/realms/x?q=1\",\"subject\":\"s\",\"business_name\":\"B\"}",
		"{\"first_name\":\"Alex\",\"last_name\":\"Example\",\"idempotency_key\":\"k1\",\"email\":\"a@example.test\",\"issuer\":\"https://id.example.test/realms/x#f\",\"subject\":\"s\",\"business_name\":\"B\"}",
		"{\"first_name\":\"Alex\",\"last_name\":\"Example\",\"idempotency_key\":\"k1\",\"email\":\"a@example.test\",\"issuer\":\"not a url\",\"subject\":\"s\",\"business_name\":\"B\"}",
		"{\"first_name\":\"Alex\",\"last_name\":\"Example\",\"idempotency_key\":\"k1\",\"email\":\"a@example.test\",\"issuer\":\"" ISSUER "\",\"subject\":\"\",\"business_name\":\"B\"}",
		"{\"first_name\":\"Alex\",\"last_name\":\"Example\",\"idempotency_key\":\"k1\",\"email\":\"a@example.test\",\"issuer\":\"" ISSUER "\",\"subject\":\"s\\u0001\",\"business_name\":\"B\"}",
		"{\"first_name\":\"Alex\",\"last_name\":\"Example\",\"idempotency_key\":\"k1\",\"email\":\"a@example.test\",\"issuer\":\"" ISSUER "\",\"subject\":\"s\",\"business_name\":\"\"}",
		"{\"first_name\":\"Alex\",\"last_name\":\"Example\",\"idempotency_key\":\"k1\",\"email\":\"a@example.test\",\"issuer\":\"" ISSUER "\",\"subject\":\"s\",\"business_name\":\"Bad\\u0007Name\"}",
		"{\"first_name\":\"Alex\",\"last_name\":\"Example\",\"idempotency_key\":\"k1\",\"email\":\"a@example.test\",\"issuer\":\"" ISSUER "\",\"subject\":\"s\",\"business_name\":\"Line\\nBreak\"}",
		"{\"first_name\":\"Alex\",\"last_name\":\"Example\",\"idempotency_key\":\"k1\",\"email\":\"a@example.test\",\"issuer\":\"" ISSUER "\",\"subject\":\"s\",\"business_name\":\"   \"}",
	};
	g_autoptr(GString) long_key = g_string_new(NULL), long_subject = g_string_new(NULL);
	g_autoptr(GString) long_name = g_string_new(NULL), max_name = g_string_new(NULL), huge = g_string_new(NULL);
	g_autoptr(JsonNode) result = NULL;
	g_autofree gchar *payload = NULL;
	Counts before = counts(f, TRUE), after;
	guint i;
	(void)data;
	for (i = 0; i < G_N_ELEMENTS(refused); i++) {
		result = signup(f, refused[i], 422);
		g_clear_pointer(&result, json_node_unref);
	}
	for (i = 0; i < 129; i++) g_string_append_c(long_key, 'k');
	payload = body_for(long_key->str, "a@example.test", "s", "B");
	result = signup(f, payload, 422); g_clear_pointer(&result, json_node_unref); g_clear_pointer(&payload, g_free);
	for (i = 0; i < 256; i++) g_string_append_c(long_subject, 's');
	payload = body_for("k1", "a@example.test", long_subject->str, "B");
	result = signup(f, payload, 422); g_clear_pointer(&result, json_node_unref); g_clear_pointer(&payload, g_free);
	for (i = 0; i < 201; i++) g_string_append(long_name, "\xc3\xa9");
	payload = body_for("k1", "a@example.test", "s", long_name->str);
	result = signup(f, payload, 422); g_clear_pointer(&result, json_node_unref); g_clear_pointer(&payload, g_free);
	/* Larger than the 4096-byte bound, whatever it says. */
	for (i = 0; i < 4200; i++) g_string_append_c(huge, 'x');
	payload = body_for("k1", "a@example.test", "s", huge->str);
	result = signup(f, payload, 413); g_clear_pointer(&result, json_node_unref); g_clear_pointer(&payload, g_free);
	assert_counts(counts(f, TRUE), before);
	/* The bounds themselves are accepted: a 128-character key, 255-character
	 * subject and a 200-character (400-byte) name. */
	g_string_truncate(long_key, 128);
	g_string_truncate(long_subject, 255);
	for (i = 0; i < 200; i++) g_string_append(max_name, "\xc3\xa9");
	g_string_truncate(long_key, 120); g_string_append(long_key, "Az09._:-");
	payload = body_for(long_key->str, "bounds@example.test", long_subject->str, max_name->str);
	result = signup(f, payload, 201);
	after = counts(f, TRUE);
	g_assert_cmpuint(after.organizations, ==, before.organizations + 1);
}

/* A failure after the user and organization were written leaves none of
 * them, and the same request then succeeds: undone, and resumable. */
static void
test_rollback(Fixture *f, gconstpointer data)
{
	g_autofree gchar *payload = body_for("signup:rollback", "rollback@example.test", "kc-rb", "Rollback Ltd");
	g_autoptr(JsonNode) result = NULL;
	Counts before = counts(f, FALSE), after;
	(void)data;
	sql(f->db, "ALTER TABLE organization_memberships RENAME TO membership_unavailable");
	result = signup(f, payload, 500); g_clear_pointer(&result, json_node_unref);
	assert_counts(counts(f, FALSE), before);
	sql(f->db, "ALTER TABLE membership_unavailable RENAME TO organization_memberships");
	result = signup(f, payload, 201);
	after = counts(f, FALSE);
	g_assert_cmpuint(after.users, ==, before.users + 1);
	g_assert_cmpuint(after.organizations, ==, before.organizations + 1);
	g_assert_cmpuint(after.receipts, ==, before.receipts + 1);
}

/* Usernames come from the address's local part, made valid and unique. */
static void
test_usernames(Fixture *f, gconstpointer data)
{
	static const struct { const gchar *email; const gchar *username; } cases[] = {
		{ "sam.plumbing@zero.example", "sam.plumbing" },
	{ "sam@one.example", "sam" },
		{ "SAM@two.example", "sam-2" },
		{ "!!!@three.example", "user" },
		{ "Jo+Shop@four.example", "joshop" },
	};
	guint i;
	(void)data;
	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autoptr(GError) error = NULL;
		g_autofree gchar *key = g_strdup_printf("signup:user-%u", i);
		g_autofree gchar *payload = body_for(key, cases[i].email, key, "Named Ltd");
		g_autoptr(JsonNode) result = signup(f, payload, 201);
		g_autoptr(VentureEntity) user = venture_database_get(f->db, VENTURE_TYPE_USER,
			json_object_get_int_member(json_node_get_object(result), "user_id"), &error);
		g_autofree gchar *username = NULL;
		g_assert_no_error(error);
		g_object_get(user, "username", &username, NULL);
		g_assert_cmpstr(username, ==, cases[i].username);
	}
}

/* What a passwordless owner can do today: nothing interactive until an
 * administrator runs the existing targeted recovery, which sets the first
 * password. Ownership survives it. */
static void
test_passwordless_recovery(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *payload = body_for("signup:recover", "recover@example.test", "kc-rec", "Recovered Ltd");
	g_autofree gchar *capability = NULL, *cookie = NULL;
	g_autoptr(JsonNode) result = signup(f, payload, 201);
	g_autoptr(VentureTenantInvitation) invitation = NULL;
	g_autoptr(VentureUser) recovered = NULL;
	g_autoptr(VentureEntity) member = NULL;
	gint64 user_id = json_object_get_int_member(json_node_get_object(result), "user_id");
	gint64 organization_id = json_object_get_int_member(json_node_get_object(result), "organization_id");
	VentureAuthPrincipal administrator;
	gint role = 0;
	gboolean active = FALSE;
	(void)data;
	administrator.user_id = f->admin_id;
	administrator.token_id = 0;
	administrator.role = VENTURE_USER_ROLE_EDITOR;
	administrator.name = (gchar *)"provisioner";
	administrator.authenticated = TRUE;
	{
		g_autoptr(VentureAccessScope) scope = venture_access_policy_enter(venture_database_get_access_policy(f->db), &administrator);
		/* Activation with no password is the quarantine rule, unchanged. */
		g_assert_true(venture_tenant_service_set_membership(f->service, user_id, "member", FALSE, "Prepare first password", &error));
		g_assert_no_error(error);
		g_assert_false(venture_tenant_service_set_membership(f->service, user_id, "member", TRUE, "No shortcut", &error));
		g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED); g_clear_error(&error);
		invitation = venture_tenant_service_invite_recovery(f->service, user_id, 600, "First password for a signed-up owner", &error);
		g_assert_no_error(error); g_assert_nonnull(invitation);
		g_object_get(invitation, "capability", &capability, NULL);
	}
	recovered = venture_tenant_service_accept_invitation(f->service, f->config, capability, "recover", "owner-chosen-password", &error);
	g_assert_no_error(error); g_assert_nonnull(recovered);
	g_assert_cmpint(venture_entity_get_id(VENTURE_ENTITY(recovered)), ==, user_id);
	g_assert_true(venture_user_check_password(recovered, "owner-chosen-password"));
	member = organization_member(f, organization_id, user_id);
	g_object_get(member, "role", &role, "active", &active, NULL);
	g_assert_cmpint(role, ==, VENTURE_ORGANIZATION_ROLE_OWNER); g_assert_true(active);
	g_assert_cmpuint(login_status(f, "recover", "owner-chosen-password", &cookie), ==, 302);
}

/* Names are part of the saved request, not an email-derived guess. */
static void
test_person_names(Fixture *f, gconstpointer data)
{
	g_autofree gchar *base = body_for("signup:names", "person@example.test", "person-subject", "Example Co");
	g_autoptr(JsonNode) request = venture_json_parse(base, NULL);
	JsonObject *object = json_node_get_object(request);
	g_autofree gchar *payload = NULL, *display = NULL, *original = NULL, *replayed = NULL;
	g_autoptr(JsonNode) result = NULL;
	g_autoptr(VentureEntity) user = NULL;
	g_autoptr(GError) error = NULL;
	Counts after;
	(void)data;
	json_object_set_string_member(object, "first_name", "  Renée  ");
	json_object_set_string_member(object, "last_name", "  García López  ");
	payload = venture_json_to_string(request, FALSE);
	result = signup(f, payload, 201);
	json_object_remove_member(json_node_get_object(result), "schedule_token");
	original = venture_json_to_string(result, FALSE);
	user = venture_database_get(f->db, VENTURE_TYPE_USER,
		json_object_get_int_member(json_node_get_object(result), "user_id"), &error);
	g_assert_no_error(error); g_assert_nonnull(user);
	g_object_get(user, "display-name", &display, NULL);
	g_assert_cmpstr(display, ==, "Renée García López");
	after = counts(f, TRUE);
	g_clear_pointer(&result, json_node_unref); g_clear_pointer(&payload, g_free);
	json_object_set_string_member(object, "first_name", "Renée");
	json_object_set_string_member(object, "last_name", "García López");
	payload = venture_json_to_string(request, FALSE);
	result = signup(f, payload, 200);
	replayed = venture_json_to_string(result, FALSE);
	g_assert_cmpstr(replayed, ==, original);
	g_clear_pointer(&result, json_node_unref); g_clear_pointer(&payload, g_free);
	json_object_set_string_member(object, "first_name", "Other");
	payload = venture_json_to_string(request, FALSE);
	result = signup(f, payload, 409);
	g_clear_pointer(&result, json_node_unref); g_clear_pointer(&payload, g_free);
	json_object_set_string_member(object, "first_name", "Renée");
	json_object_set_string_member(object, "last_name", "Other");
	payload = venture_json_to_string(request, FALSE);
	result = signup(f, payload, 409);
	assert_counts(counts(f, TRUE), after);
}

static void
test_required_names(Fixture *f, gconstpointer data)
{
	static const gchar *const members[] = { "first_name", "last_name" };
	static const gchar *const invalid[] = { "", "   ", "\t\n", "\xc2\xa0", "Line\nBreak", "Bad\001Name" };
	g_autofree gchar *base = body_for("signup:invalid-name", "person@example.test", "person-subject", "Example Co");
	Counts before = counts(f, TRUE);
	guint i, j;
	(void)data;
	{
		g_autoptr(JsonNode) request = venture_json_parse(base, NULL);
		g_autofree gchar *payload = NULL;
		g_autoptr(JsonNode) result = NULL;
		json_object_remove_member(json_node_get_object(request), "first_name");
		json_object_remove_member(json_node_get_object(request), "last_name");
		payload = venture_json_to_string(request, FALSE);
		result = signup(f, payload, 422);
		assert_counts(counts(f, TRUE), before);
	}
	for (i = 0; i < G_N_ELEMENTS(members); i++) {
		g_autoptr(JsonNode) request = venture_json_parse(base, NULL);
		JsonObject *object = json_node_get_object(request);
		for (j = 0; j < G_N_ELEMENTS(invalid) + 4; j++) {
			g_autofree gchar *payload = NULL;
			g_autoptr(JsonNode) result = NULL;
			g_autofree gchar *long_name = g_strnfill(201, 'x');
			if (j < G_N_ELEMENTS(invalid)) json_object_set_string_member(object, members[i], invalid[j]);
			else if (j == G_N_ELEMENTS(invalid)) json_object_remove_member(object, members[i]);
			else if (j == G_N_ELEMENTS(invalid) + 1) json_object_set_null_member(object, members[i]);
			else if (j == G_N_ELEMENTS(invalid) + 2) json_object_set_int_member(object, members[i], 1);
			else json_object_set_string_member(object, members[i], long_name);
			payload = venture_json_to_string(request, FALSE);
			result = signup(f, payload, 422);
			assert_counts(counts(f, TRUE), before);
		}
	}
	{
		g_autoptr(GString) limit = g_string_new(NULL);
		g_autoptr(JsonNode) request = venture_json_parse(base, NULL), result = NULL;
		g_autoptr(VentureEntity) user = NULL;
		g_autofree gchar *payload = NULL, *display = NULL;
		g_autoptr(GError) error = NULL;
		for (i = 0; i < 200; i++) g_string_append(limit, "é");
		json_object_set_string_member(json_node_get_object(request), "first_name", limit->str);
		json_object_set_string_member(json_node_get_object(request), "last_name", limit->str);
		payload = venture_json_to_string(request, FALSE);
		result = signup(f, payload, 201);
		user = venture_database_get(f->db, VENTURE_TYPE_USER,
			json_object_get_int_member(json_node_get_object(result), "user_id"), &error);
		g_assert_no_error(error); g_assert_nonnull(user);
		g_object_get(user, "display-name", &display, NULL);
		g_assert_cmpint(g_utf8_strlen(display, -1), ==, 401);
	}
}

/* A new business can take money the day it is made: a sent quote the
 * customer accepts becomes an issued invoice without anyone first adding a
 * chart of accounts. Without the starter chart, acceptance refused with
 * "Configure the cash, receivable and income accounts" and the quote stayed
 * Sent. */
static void
test_business_takes_money(Fixture *f, gconstpointer data)
{
	g_autofree gchar *payload = body_for("signup:books-1", "books.owner@example.test", "kc-sub-books", "Example Books");
	g_autoptr(JsonNode) result = NULL;
	g_autoptr(VentureAccessScope) internal = NULL;
	g_autoptr(VentureEntity) company = NULL, quote = NULL, line = NULL, request = NULL, accepted = NULL;
	g_autoptr(VentureQuery) invoices = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *classes[] = { "cash", "receivables", "income" };
	gint64 business;
	gint status = 0;
	guint i;
	(void)data;
	result = signup(f, payload, 201);
	business = json_object_get_int_member(json_node_get_object(result), "organization_id");
	internal = venture_access_policy_enter(venture_database_get_access_policy(f->db), NULL);
	for (i = 0; i < G_N_ELEMENTS(classes); i++) {
		g_assert_cmpint(venture_setup_resolve_account(f->db, business, classes[i], "organization", 0, NULL, &error), >, 0);
		g_assert_no_error(error);
	}
	company = g_object_new(VENTURE_TYPE_COMPANY, "organization-id", business, "name", "Example Customer",
		"email", "customer@example.test", NULL);
	g_assert_true(venture_database_save(f->db, company, NULL, &error)); g_assert_no_error(error);
	quote = g_object_new(VENTURE_TYPE_QUOTE, "organization-id", business, "number", "Q-BOOKS",
		"company-id", venture_entity_get_id(company), "currency", "USD", NULL);
	g_assert_true(venture_database_save(f->db, quote, NULL, &error)); g_assert_no_error(error);
	line = g_object_new(VENTURE_TYPE_QUOTE_LINE, "organization-id", business, "quote-id", venture_entity_get_id(quote),
		"description", "Example service", "quantity", (gint64)1, NULL);
	g_assert_true(venture_entity_set_field_from_string(line, "unit-price", "100.00 USD", &error)); g_assert_no_error(error);
	g_assert_true(venture_database_save(f->db, line, NULL, &error)); g_assert_no_error(error);
	for (i = 0; i < 2; i++) {
		g_autoptr(VentureEntity) fresh = venture_database_get(f->db, VENTURE_TYPE_QUOTE, venture_entity_get_id(quote), &error);
		g_assert_no_error(error);
		g_clear_object(&request);
		request = g_object_new(VENTURE_TYPE_QUOTE_ACTION, "organization-id", business, "quote-id", venture_entity_get_id(fresh),
			"expected-version", venture_entity_get_version(fresh), "action", i ? "accept" : "send", "accepted-by", "Example Customer", NULL);
		{ gboolean saved = venture_database_save(f->db, request, NULL, &error); g_assert_no_error(error); g_assert_true(saved); }
	}
	accepted = venture_database_get(f->db, VENTURE_TYPE_QUOTE, venture_entity_get_id(quote), &error);
	g_assert_no_error(error);
	g_object_get(accepted, "status", &status, NULL);
	g_assert_cmpint(status, ==, VENTURE_QUOTE_ACCEPTED);
	invoices = venture_query_new(VENTURE_TYPE_INVOICE);
	venture_query_set_organization(invoices, business);
	g_assert_cmpint(venture_database_count(f->db, invoices, &error), ==, 1);
	g_assert_no_error(error);
}

/* The hosted platform owns its welcome email; neither provisioning nor a retry may
 * introduce a second, unrelated Venture welcome into this business. */
static void
test_no_venture_welcome(Fixture *f, gconstpointer data)
{
	g_autofree gchar *payload = body_for("signup:mail-1", "mail.owner@example.test", "kc-sub-mail", "Example Mail");
	g_autoptr(JsonNode) result = NULL;
	g_autoptr(VentureAccessScope) internal = NULL;
	g_autoptr(VentureQuery) messages = venture_query_new(VENTURE_TYPE_MAIL_MESSAGE);
	g_autoptr(GError) error = NULL;
	gint64 business;
	guint i;
	(void)data;
	for (i = 0; i < 2; i++) {
		g_clear_pointer(&result, json_node_unref);
		result = signup(f, payload, i ? 200 : 201);
		business = json_object_get_int_member(json_node_get_object(result), "organization_id");
		internal = venture_access_policy_enter(venture_database_get_access_policy(f->db), NULL);
		venture_query_set_organization(messages, business);
		g_assert_cmpint(venture_database_count(f->db, messages, &error), ==, 0);
		g_assert_no_error(error);
		g_clear_object(&internal);
	}
}

/* --- GET /api/v1/hosted/owner: who signed up through this subject ---- */

#define OWNER_READ "/api/v1/hosted/owner"

/* A sign-up with chosen names, built as JSON so any name survives quoting. */
static JsonNode *
signup_named(Fixture *f, const gchar *key, const gchar *email, const gchar *subject, const gchar *business,
	const gchar *first, const gchar *last)
{
	g_autofree gchar *base = body_for(key, email, subject, business), *payload = NULL;
	g_autoptr(JsonNode) request = venture_json_parse(base, NULL);
	json_object_set_string_member(json_node_get_object(request), "first_name", first);
	json_object_set_string_member(json_node_get_object(request), "last_name", last);
	payload = venture_json_to_string(request, FALSE);
	return signup(f, payload, 201);
}

/* The owner read. Every answer, refusals included, is uncacheable. */
static JsonNode *
owner_read(Fixture *f, const gchar *token, const gchar *host, const gchar *issuer, const gchar *subject, guint expected)
{
	g_autofree gchar *escaped_issuer = g_uri_escape_string(issuer, NULL, FALSE);
	g_autofree gchar *escaped_subject = g_uri_escape_string(subject, NULL, FALSE);
	g_autofree gchar *path = g_strdup_printf(OWNER_READ "?issuer=%s&subject=%s", escaped_issuer, escaped_subject);
	g_autofree gchar *body = NULL;
	g_autoptr(GError) error = NULL;
	gboolean no_store = FALSE;
	guint status = exchange(f, "GET", path, host, NULL, token, NULL, NULL, NULL, &body, &no_store);
	JsonNode *node;
	if (status != expected) g_test_message("unexpected %u for %s: %s", status, path, body);
	g_assert_cmpuint(status, ==, expected);
	g_assert_true(no_store);
	node = venture_json_parse(body, &error);
	g_assert_no_error(error); g_assert_nonnull(node);
	return node;
}

/* After a sign-up the subject finds the business, its name and the owner's
 * address: for a person Venture created and for a member it linked. */
static void
test_owner_found(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) olive = hosted_member(f, "olive", "Olive.Owner@Example.Test", f->home, VENTURE_ORGANIZATION_ROLE_VIEWER, TRUE);
	static const struct { const gchar *subject, *email, *business, *expected_email; } rows[] = {
		{ "kc-owner-new", "new.owner@example.test", "Example Co", "new.owner@example.test" },
		{ "kc-owner-olive", "olive.owner@example.test", "Example Studio", "Olive.Owner@Example.Test" },
	};
	guint i;
	(void)data;
	for (i = 0; i < G_N_ELEMENTS(rows); i++) {
		g_autofree gchar *key = g_strdup_printf("owner:found-%u", i);
		g_autoptr(JsonNode) signed_up = signup_named(f, key, rows[i].email, rows[i].subject, rows[i].business, "Alex", "Example");
		g_autoptr(JsonNode) owner = owner_read(f, f->admin_secret, NULL, ISSUER, rows[i].subject, 200);
		JsonObject *object = json_node_get_object(owner);
		g_assert_cmpuint(json_object_get_size(object), ==, 5);
		g_assert_cmpint(json_object_get_int_member(object, "organization_id"), ==,
			json_object_get_int_member(json_node_get_object(signed_up), "organization_id"));
		g_assert_cmpstr(json_object_get_string_member(object, "business_name"), ==, rows[i].business);
		g_assert_cmpstr(json_object_get_string_member(object, "email"), ==, rows[i].expected_email);
	}
	g_assert_cmpint(venture_entity_get_id(olive), >, 0);
}

/* The names come back as they were given at sign-up (trimmed, as the
 * sign-up trims them), never re-split from the joined display name -- and
 * for a linked member whose display name is something else entirely. */
static void
test_owner_names(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) olive = hosted_member(f, "olive", "olive@example.test", f->home, VENTURE_ORGANIZATION_ROLE_VIEWER, TRUE);
	static const struct { const gchar *email, *first, *last, *want_first, *want_last; } rows[] = {
		{ "alex@example.test", "Alex", "Example", "Alex", "Example" },
		{ "renee@example.test", "  Ren\xc3\xa9" "e  ", "  Garc\xc3\xad" "a L\xc3\xb3" "pez  ", "Ren\xc3\xa9" "e", "Garc\xc3\xad" "a L\xc3\xb3" "pez" },
		{ "mary@example.test", "Mary Ann", "de la Cruz", "Mary Ann", "de la Cruz" },
		{ "olive@example.test", "Olive", "O'Brien-Smith", "Olive", "O'Brien-Smith" },
	};
	guint i;
	(void)data;
	for (i = 0; i < G_N_ELEMENTS(rows); i++) {
		g_autofree gchar *key = g_strdup_printf("owner:names-%u", i), *subject = g_strdup_printf("kc-names-%u", i);
		g_autoptr(JsonNode) signed_up = signup_named(f, key, rows[i].email, subject, "Named Co", rows[i].first, rows[i].last);
		g_autoptr(JsonNode) owner = owner_read(f, f->admin_secret, NULL, ISSUER, subject, 200);
		g_assert_cmpstr(json_object_get_string_member(json_node_get_object(owner), "first_name"), ==, rows[i].want_first);
		g_assert_cmpstr(json_object_get_string_member(json_node_get_object(owner), "last_name"), ==, rows[i].want_last);
	}
	g_assert_cmpint(venture_entity_get_id(olive), >, 0);
}

/* No sign-up through this issuer and subject is 404; a request that does
 * not name a valid issuer and subject is 422. */
static void
test_owner_not_found(Fixture *f, gconstpointer data)
{
	static const struct { const gchar *issuer, *subject; guint status; } rows[] = {
		{ ISSUER, "kc-nobody", 404 },
		{ ISSUER, "kc-owner-case", 200 },
		{ ISSUER, "KC-OWNER-CASE", 404 },
		{ "https://id.example.test/realms/other", "kc-owner-case", 404 },
		{ "http://id.example.test/realms/lightsite", "kc-owner-case", 422 },
		{ ISSUER, "", 422 },
	};
	g_autoptr(JsonNode) before = NULL, signed_up = NULL;
	guint i;
	(void)data;
	before = owner_read(f, f->admin_secret, NULL, ISSUER, "kc-owner-case", 404);
	signed_up = signup_named(f, "owner:case", "case@example.test", "kc-owner-case", "Case Co", "Alex", "Example");
	for (i = 0; i < G_N_ELEMENTS(rows); i++) {
		g_autoptr(JsonNode) answer = owner_read(f, f->admin_secret, NULL, rows[i].issuer, rows[i].subject, rows[i].status);
		g_assert_nonnull(answer);
	}
}

/* Exactly the sign-up's authority: a workspace administrator's own
 * write-capable bearer token, now and as minted. */
static void
test_owner_authority(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) mo = hosted_member(f, "mo", "mo@example.test", f->home, VENTURE_ORGANIZATION_ROLE_OWNER, TRUE);
	g_autofree gchar *member_secret = mint(f->db, venture_entity_get_id(mo), VENTURE_USER_ROLE_EDITOR);
	g_autofree gchar *viewer_secret = mint(f->db, f->admin_id, VENTURE_USER_ROLE_VIEWER);
	g_autofree gchar *cookie = NULL, *body = NULL, *path = NULL, *escaped = g_uri_escape_string(ISSUER, NULL, FALSE);
	gboolean no_store = FALSE;
	g_autoptr(JsonNode) signed_up = NULL;
	static const guint expected[] = { 401, 401, 403, 403, 403 };
	const gchar *tokens[G_N_ELEMENTS(expected)];
	guint i;
	(void)data;
	tokens[0] = NULL; tokens[1] = "invalid"; tokens[2] = member_secret; tokens[3] = viewer_secret; tokens[4] = f->admin_secret;
	signed_up = signup_named(f, "owner:authority", "authority@example.test", "kc-owner-authority", "Authority Ltd", "Alex", "Example");
	for (i = 0; i < G_N_ELEMENTS(expected); i++) {
		g_autoptr(JsonNode) answer = owner_read(f, tokens[i], i == 4 ? "wrong.example" : NULL, ISSUER, "kc-owner-authority", expected[i]);
		g_assert_false(json_object_has_member(json_node_get_object(answer), "email"));
	}
	/* A browser session is not a service credential, and that refusal is
	 * uncacheable too: a cached 401 is the wrong answer after a token mint. */
	g_assert_cmpuint(login_status(f, "provisioner", "private-test-password", &cookie), ==, 302);
	path = g_strdup_printf(OWNER_READ "?issuer=%s&subject=kc-owner-authority", escaped);
	no_store = FALSE;
	g_assert_cmpuint(exchange(f, "GET", path, NULL, cookie, NULL, NULL, NULL, NULL, &body, &no_store), ==, 401);
	g_assert_true(no_store);
}

/* The business name and the email are read now, so a rename shows. The
 * earliest receipt answers, and it keeps answering after a later sign-up;
 * once that earliest business or its owner is gone the read is 404 and does
 * not fall through to the later one. A receipt with no stored names (one
 * written before the columns) answers both as empty. */
static void
test_owner_follows_records(Fixture *f, gconstpointer data)
{
	g_autoptr(JsonNode) first = NULL, second = NULL, owner = NULL, gone = NULL;
	g_autofree gchar *rename = NULL, *remail = NULL, *drop_org = NULL, *drop_user = NULL, *blank_names = NULL;
	JsonObject *object;
	gint64 organization_id, user_id, later_id;
	(void)data;
	first = signup_named(f, "owner:live-1", "live@example.test", "kc-owner-live", "Live Co", "Alex", "Example");
	object = json_node_get_object(first);
	organization_id = json_object_get_int_member(object, "organization_id");
	user_id = json_object_get_int_member(object, "user_id");
	rename = g_strdup_printf("UPDATE organizations SET name='Live Co Renamed' WHERE id=%" G_GINT64_FORMAT, organization_id);
	remail = g_strdup_printf("UPDATE users SET email='live.renamed@example.test' WHERE id=%" G_GINT64_FORMAT, user_id);
	sql(f->db, rename);
	sql(f->db, remail);
	owner = owner_read(f, f->admin_secret, NULL, ISSUER, "kc-owner-live", 200);
	g_assert_cmpstr(json_object_get_string_member(json_node_get_object(owner), "business_name"), ==, "Live Co Renamed");
	g_assert_cmpstr(json_object_get_string_member(json_node_get_object(owner), "email"), ==, "live.renamed@example.test");
	/* A receipt from before the name columns: nothing is guessed from the
	 * joined display name. */
	blank_names = g_strdup_printf("UPDATE tenant_signups SET first_name=NULL, last_name=NULL WHERE business_id=%" G_GINT64_FORMAT, organization_id);
	sql(f->db, blank_names);
	g_clear_pointer(&owner, json_node_unref);
	owner = owner_read(f, f->admin_secret, NULL, ISSUER, "kc-owner-live", 200);
	g_assert_cmpstr(json_object_get_string_member(json_node_get_object(owner), "first_name"), ==, "");
	g_assert_cmpstr(json_object_get_string_member(json_node_get_object(owner), "last_name"), ==, "");
	second = signup_named(f, "owner:live-2", "later@example.test", "kc-owner-live", "Later Co", "Blair", "Later");
	later_id = json_object_get_int_member(json_node_get_object(second), "organization_id");
	g_assert_cmpint(later_id, !=, organization_id);
	g_clear_pointer(&owner, json_node_unref);
	owner = owner_read(f, f->admin_secret, NULL, ISSUER, "kc-owner-live", 200);
	g_assert_cmpint(json_object_get_int_member(json_node_get_object(owner), "organization_id"), ==, organization_id);
	g_assert_cmpstr(json_object_get_string_member(json_node_get_object(owner), "business_name"), ==, "Live Co Renamed");
	drop_org = g_strdup_printf("UPDATE organizations SET deleted_at='2026-01-01T00:00:00Z' WHERE id=%" G_GINT64_FORMAT, organization_id);
	sql(f->db, drop_org);
	gone = owner_read(f, f->admin_secret, NULL, ISSUER, "kc-owner-live", 404);
	g_assert_false(json_object_has_member(json_node_get_object(gone), "email"));
	drop_user = g_strdup_printf(
		"UPDATE organizations SET deleted_at=NULL WHERE id=%" G_GINT64_FORMAT
		"; UPDATE users SET deleted_at='2026-01-01T00:00:00Z' WHERE id=%" G_GINT64_FORMAT,
		organization_id, user_id);
	sql(f->db, drop_user);
	g_clear_pointer(&gone, json_node_unref);
	gone = owner_read(f, f->admin_secret, NULL, ISSUER, "kc-owner-live", 404);
	g_assert_false(json_object_has_member(json_node_get_object(gone), "organization_id"));
}

/* The business time zone, sent as an optional eighth member. Without it a
 * new business reads as UTC, so an owner's quiet hours, campaigns and
 * after-hours run on the wrong clock. */
static gchar *
body_with_zone(const gchar *key, const gchar *email, const gchar *subject, const gchar *zone_json)
{
	return g_strdup_printf("{\"first_name\":\"Alex\",\"last_name\":\"Example\",\"idempotency_key\":\"%s\",\"email\":\"%s\",\"issuer\":\"" ISSUER "\","
		"\"subject\":\"%s\",\"business_name\":\"Zone Co\",\"timezone\":%s}", key, email, subject, zone_json);
}

static gchar *
organization_zone(Fixture *f, JsonNode *result)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) organization = venture_database_get(f->db, VENTURE_TYPE_ORGANIZATION,
		json_object_get_int_member(json_node_get_object(result), "organization_id"), &error);
	gchar *zone = NULL;
	g_assert_no_error(error); g_assert_nonnull(organization);
	g_object_get(organization, "timezone", &zone, NULL);
	return zone;
}

static void
test_timezone_saved(Fixture *f, gconstpointer data)
{
	g_autofree gchar *payload = body_with_zone("signup:zone", "zone@example.test", "kc-zone", "\"America/New_York\"");
	g_autoptr(JsonNode) result = NULL;
	g_autofree gchar *zone = NULL;
	(void)data;
	result = signup(f, payload, 201);
	zone = organization_zone(f, result);
	g_assert_cmpstr(zone, ==, "America/New_York");
}

/* Not a zone: 422, and no user, business, membership or receipt. */
static void
test_timezone_refused(Fixture *f, gconstpointer data)
{
	static const gchar *const refused[] = {
		"\"Mars/Base\"", "\"\"", "\"   \"", "\"/etc/localtime\"", "\"../zoneinfo/UTC\"", "\"America/New_York\\u0001\"",
		"null", "5", "{\"name\":\"America/New_York\"}",
	};
	g_autoptr(JsonNode) result = NULL;
	Counts before = counts(f, TRUE);
	guint i;
	(void)data;
	for (i = 0; i < G_N_ELEMENTS(refused); i++) {
		g_autofree gchar *payload = body_with_zone("signup:bad-zone", "bad.zone@example.test", "kc-bad-zone", refused[i]);
		result = signup(f, payload, 422); g_clear_pointer(&result, json_node_unref);
	}
	assert_counts(counts(f, TRUE), before);
}

/* No member at all: exactly as before, and the zone stays blank. */
static void
test_timezone_absent(Fixture *f, gconstpointer data)
{
	g_autofree gchar *payload = body_for("signup:no-zone", "no.zone@example.test", "kc-no-zone", "No Zone Co");
	g_autoptr(JsonNode) result = NULL;
	g_autofree gchar *zone = NULL;
	(void)data;
	result = signup(f, payload, 201);
	g_assert_cmpuint(json_object_get_size(json_node_get_object(result)), ==, 7);
	zone = organization_zone(f, result);
	g_assert_true(venture_string_is_empty(zone));
}

/* A repeat is answered from the receipt, whatever zone it carries: the
 * saved zone is not changed and nothing is written. */
static void
test_timezone_repeat(Fixture *f, gconstpointer data)
{
	g_autofree gchar *payload = body_with_zone("signup:zone-repeat", "zone.repeat@example.test", "kc-zone-repeat", "\"America/New_York\"");
	g_autofree gchar *other = body_with_zone("signup:zone-repeat", "zone.repeat@example.test", "kc-zone-repeat", "\"Europe/Berlin\"");
	g_autofree gchar *bare = NULL, *zone = NULL;
	g_autoptr(JsonNode) first = NULL, second = NULL;
	Counts created;
	gint64 organization_id;
	(void)data;
	first = signup(f, payload, 201);
	organization_id = json_object_get_int_member(json_node_get_object(first), "organization_id");
	created = counts(f, TRUE);
	second = signup(f, other, 200);
	g_assert_cmpint(json_object_get_int_member(json_node_get_object(second), "organization_id"), ==, organization_id);
	g_clear_pointer(&second, json_node_unref);
	bare = g_strdup_printf("{\"first_name\":\"Alex\",\"last_name\":\"Example\",\"idempotency_key\":\"signup:zone-repeat\","
		"\"email\":\"zone.repeat@example.test\",\"issuer\":\"" ISSUER "\",\"subject\":\"kc-zone-repeat\",\"business_name\":\"Zone Co\"}");
	second = signup(f, bare, 200);
	g_assert_cmpint(json_object_get_int_member(json_node_get_object(second), "organization_id"), ==, organization_id);
	assert_counts(counts(f, TRUE), created);
	zone = organization_zone(f, first);
	g_assert_cmpstr(zone, ==, "America/New_York");
}

/* The route's documentation names the member, under its generic spelling (VENTURE #700). */
static void
test_timezone_documented(void)
{
	static const gchar *const files[] = { "docs/api.org", "docs/hosted-accounts.org" };
	guint i;
	for (i = 0; i < G_N_ELEMENTS(files); i++) {
		g_autofree gchar *text = NULL;
		const gchar *route;
		g_assert_true(g_file_get_contents(files[i], &text, NULL, NULL));
		route = g_strstr_len(text, -1, "=POST /api/v1/hosted/signups=");
		g_assert_nonnull(route);
		g_assert_nonnull(g_strstr_len(route, -1, "=timezone="));
	}
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_test_add("/signup/person-names", Fixture, NULL, setup, test_person_names, teardown);
	g_test_add("/signup/required-names", Fixture, NULL, setup, test_required_names, teardown);
	g_test_add("/hosted-signup/creates-owner", Fixture, NULL, setup, test_creates_owner, teardown);
	g_test_add("/hosted-signup/no-venture-welcome", Fixture, NULL, setup, test_no_venture_welcome, teardown);
	g_test_add("/hosted-signup/business-takes-money", Fixture, NULL, setup, test_business_takes_money, teardown);
	g_test_add("/hosted-signup/links-existing", Fixture, NULL, setup, test_links_existing, teardown);
	g_test_add("/hosted-signup/replay", Fixture, NULL, setup, test_replay, teardown);
	g_test_add("/hosted-signup/schedule-token", Fixture, NULL, setup, test_schedule_token, teardown);
	g_test_add("/hosted-signup/refuses-unavailable-identity", Fixture, NULL, setup, test_refuses_unavailable_identity, teardown);
	g_test_add("/hosted-signup/authority", Fixture, NULL, setup, test_authority, teardown);
	g_test_add("/hosted-signup/service-token/confined", Fixture, NULL, setup, test_service_token, teardown);
	g_test_add("/hosted-signup/service-token/refused", Fixture, NULL, setup, test_service_token_refused, teardown);
	g_test_add("/hosted-signup/body", Fixture, NULL, setup, test_body, teardown);
	g_test_add("/hosted-signup/rollback", Fixture, NULL, setup, test_rollback, teardown);
	g_test_add("/hosted-signup/usernames", Fixture, NULL, setup, test_usernames, teardown);
	g_test_add("/hosted-signup/passwordless-recovery", Fixture, NULL, setup, test_passwordless_recovery, teardown);
	g_test_add("/hosted-signup/timezone/saved", Fixture, NULL, setup, test_timezone_saved, teardown);
	g_test_add("/hosted-signup/timezone/refused", Fixture, NULL, setup, test_timezone_refused, teardown);
	g_test_add("/hosted-signup/timezone/absent", Fixture, NULL, setup, test_timezone_absent, teardown);
	g_test_add("/hosted-signup/timezone/repeat", Fixture, NULL, setup, test_timezone_repeat, teardown);
	g_test_add_func("/hosted-signup/timezone/documented", test_timezone_documented);
	g_test_add("/hosted-owner/found", Fixture, NULL, setup, test_owner_found, teardown);
	g_test_add("/hosted-owner/names", Fixture, NULL, setup, test_owner_names, teardown);
	g_test_add("/hosted-owner/not-found", Fixture, NULL, setup, test_owner_not_found, teardown);
	g_test_add("/hosted-owner/authority", Fixture, NULL, setup, test_owner_authority, teardown);
	g_test_add("/hosted-owner/follows-records", Fixture, NULL, setup, test_owner_follows_records, teardown);
	return g_test_run();
}
