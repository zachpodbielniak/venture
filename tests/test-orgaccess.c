/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <venture.h>
#include <libsoup/soup.h>
#include <string.h>

#include "venture-test-util.h"
#include "web/venture-web-later-private.h"

/* Access records must participate in the generated model, not a private
 * authorization table that the forms and CLI cannot manage. */
static void
test_records(void)
{
	VentureEntityRegistry *registry;
	g_autoptr(VentureDatabase) db = NULL;
	g_autoptr(VentureEntity) user = NULL;
	g_autoptr(VentureEntity) membership = NULL;
	g_autoptr(VentureEntity) duplicate = NULL;
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(VentureEntity) org = NULL;
	g_autoptr(GError) error = NULL;
	GType type;
	GType owned[5];
	guint i;

	registry = venture_entity_registry_get_default();
	type = venture_entity_registry_lookup(registry, "organization_membership");
	g_assert_cmpuint(type, !=, G_TYPE_INVALID);
	g_assert_cmpuint(venture_entity_registry_lookup(registry, "team"), !=, G_TYPE_INVALID);
	g_assert_cmpuint(venture_entity_registry_lookup(registry, "team_membership"), !=, G_TYPE_INVALID);
	owned[0] = VENTURE_TYPE_COMPANY;
	owned[1] = VENTURE_TYPE_CONTACT;
	owned[2] = VENTURE_TYPE_DEAL;
	owned[3] = VENTURE_TYPE_TICKET;
	owned[4] = VENTURE_TYPE_VENTURE;
	for (i = 0; i < G_N_ELEMENTS(owned); i++)
	{
		g_autoptr(VentureEntity) entity = g_object_new(owned[i], NULL);
		g_assert_nonnull(g_object_class_find_property(G_OBJECT_GET_CLASS(entity), "owner-user-id"));
		g_assert_nonnull(g_object_class_find_property(G_OBJECT_GET_CLASS(entity), "team-id"));
	}
	db = venture_database_new("sqlite://:memory:", &error);
	g_assert_no_error(error);
	g_assert_true(venture_database_migrate(db, registry, &error));
	g_assert_no_error(error);
	query = venture_query_new(VENTURE_TYPE_ORGANIZATION);
	org = venture_database_find_one(db, query, &error);
	g_assert_nonnull(org);
	user = g_object_new(VENTURE_TYPE_USER, "username", "member", "active", TRUE, NULL);
	g_assert_true(venture_database_save(db, user, NULL, &error));
	membership = g_object_new(type, "user-id", venture_entity_get_id(user),
		"organization-id", venture_entity_get_id(org), "active", TRUE, NULL);
	g_assert_true(venture_database_save(db, membership, NULL, &error));
	g_assert_no_error(error);
	duplicate = g_object_new(type, "user-id", venture_entity_get_id(user),
		"organization-id", venture_entity_get_id(org), "active", TRUE, NULL);
	g_assert_false(venture_database_save(db, duplicate, NULL, &error));
	g_assert_nonnull(error);
}

static void
test_module(void)
{
	g_autoptr(VentureConfig) config = venture_config_new();
	g_autoptr(VentureDatabase) db = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(VentureContext) context = venture_context_new(config, db);
	g_assert_true(venture_context_module_enabled(context, "orgaccess"));
	venture_config_set_module_enabled(config, "orgaccess", FALSE);
	g_assert_cmpuint(venture_entity_registry_lookup(venture_entity_registry_get_default(), "team"), ==, G_TYPE_INVALID);
	venture_config_set_module_enabled(config, "orgaccess", TRUE);
}

/* Build only the two historical tables: this fixture has no access schema
 * or migration history and contains two legal entities before upgrade. */
static void
test_upgrade(void)
{
	g_autoptr(VentureDatabase) db = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GPtrArray) rows = NULL;
	GType type;
	guint i;
	{
		g_autoptr(VentureDatabaseTurn) writer_turn = venture_database_lock_scope(db);
		g_assert_nonnull(writer_turn);
		g_assert_true(venture_schema_create_table(venture_database_get_connection(db), VENTURE_TYPE_USER, &error));
	}
	{
		g_autoptr(VentureDatabaseTurn) writer_turn = venture_database_lock_scope(db);
		g_assert_nonnull(writer_turn);
		g_assert_true(venture_schema_create_table(venture_database_get_connection(db), VENTURE_TYPE_ORGANIZATION, &error));
	}
	g_assert_true(venture_database_execute(db,
		"INSERT INTO users (id, uuid, username, role, active) VALUES (17, 'old-owner', 'old-owner', 'owner', 1), (18, 'old-editor', 'old-editor', 'editor', 1);"
		"INSERT INTO organizations (id, uuid, name, slug, active) VALUES (31, 'old-a', 'Entity A', 'a', 1), (32, 'old-b', 'Entity B', 'b', 1)", NULL, &error));
	g_assert_no_error(error);
	g_assert_true(venture_database_migrate(db, venture_entity_registry_get_default(), &error));
	g_assert_no_error(error);
	type = venture_entity_registry_lookup(venture_entity_registry_get_default(), "organization_membership");
	query = venture_query_new(type);
	rows = venture_database_find(db, query, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(rows->len, ==, 2);
	for (i = 0; i < rows->len; i++)
	{
		gint64 user_id;
		gboolean active;
		gint role;
		VentureEntity *row = g_ptr_array_index(rows, i);
		g_object_get(row, "user-id", &user_id, "active", &active, NULL);
		g_object_get(row, "role", &role, NULL);
		g_assert_cmpint(user_id, ==, 17);
		g_assert_true(active);
		g_assert_cmpint(role, ==, VENTURE_ORGANIZATION_ROLE_OWNER);
	}
	g_assert_true(venture_database_migrate(db, venture_entity_registry_get_default(), &error));
	g_assert_cmpint(venture_database_count(db, query, &error), ==, 2);
	g_assert_no_error(error);
}

static void
test_bootstrap(void)
{
	g_autoptr(VentureConfig) config = venture_config_new();
	g_autoptr(VentureDatabase) db = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(VentureContext) context = NULL;
	g_autoptr(VentureAuth) auth = NULL;
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_ORGANIZATION_MEMBERSHIP);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *password = NULL;
	g_setenv("ORGACCESS_TEST_SECRET", "test-only-secret", TRUE);
	g_object_set(config, "security-session-secret-env", "ORGACCESS_TEST_SECRET", "security-password-iterations", (gint64)100000, NULL);
	g_assert_true(venture_database_migrate(db, venture_entity_registry_get_default(), &error));
	context = venture_context_new(config, db);
	auth = venture_auth_new(context);
	password = venture_auth_ensure_owner(auth, "test-password", &error);
	g_assert_no_error(error);
	g_assert_cmpint(venture_database_count(db, query, &error), ==, 1);
	g_unsetenv("ORGACCESS_TEST_SECRET");
}

static void
test_token_scope(void)
{
	g_autoptr(VentureConfig) config = venture_config_new();
	g_autoptr(VentureDatabase) db = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(VentureContext) context = NULL;
	g_autoptr(VentureEntity) user = NULL;
	g_autoptr(VentureEntity) org = NULL;
	g_autoptr(VentureEntity) member = NULL;
	g_autoptr(VentureEntity) company = NULL;
	g_autoptr(VentureApiToken) token = venture_api_token_new();
	g_autofree gchar *secret = NULL;
	VentureAuthPrincipal actor;
	gchar actor_name[] = "token";
	gint64 first;
	g_assert_true(venture_database_migrate(db, venture_entity_registry_get_default(), NULL));
	context = venture_context_new(config, db);
	first = venture_context_get_default_organization_id(context);
	user = g_object_new(VENTURE_TYPE_USER, "username", "token-minter", "role", VENTURE_USER_ROLE_EDITOR, "active", TRUE, NULL);
	g_assert_true(venture_database_save(db, user, NULL, NULL));
	member = g_object_new(VENTURE_TYPE_ORGANIZATION_MEMBERSHIP, "organization-id", first,
		"user-id", venture_entity_get_id(user), "active", TRUE, "role", VENTURE_ORGANIZATION_ROLE_EDITOR, NULL);
	g_assert_true(venture_database_save(db, member, NULL, NULL));
	g_object_set(token, "name", "limited", "user-id", venture_entity_get_id(user), "role", VENTURE_USER_ROLE_EDITOR, NULL);
	secret = venture_api_token_generate(token);
	g_assert_true(venture_database_save(db, VENTURE_ENTITY(token), NULL, NULL));
	org = g_object_new(VENTURE_TYPE_ORGANIZATION, "name", "Later grant", "slug", "later", NULL);
	g_assert_true(venture_database_save(db, org, NULL, NULL));
	g_clear_object(&member);
	member = g_object_new(VENTURE_TYPE_ORGANIZATION_MEMBERSHIP, "organization-id", venture_entity_get_id(org),
		"user-id", venture_entity_get_id(user), "active", TRUE, "role", VENTURE_ORGANIZATION_ROLE_EDITOR, NULL);
	g_assert_true(venture_database_save(db, member, NULL, NULL));
	company = g_object_new(VENTURE_TYPE_COMPANY, "name", "Later data", "organization-id", venture_entity_get_id(org), NULL);
	actor.user_id = venture_entity_get_id(user);
	actor.token_id = venture_entity_get_id(VENTURE_ENTITY(token));
	actor.role = VENTURE_USER_ROLE_EDITOR;
	actor.name = actor_name;
	actor.authenticated = TRUE;
	g_assert_false(venture_access_policy_can(venture_database_get_access_policy(db), &actor, "read", company, NULL));
	venture_entity_set_organization_id(company, first);
	g_assert_true(venture_access_policy_can(venture_database_get_access_policy(db), &actor, "read", company, NULL));
	{
		g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_ORGANIZATION_MEMBERSHIP);
		g_autoptr(VentureEntity) original_member = NULL;
		g_autoptr(VentureEntity) journal = g_object_new(VENTURE_TYPE_JOURNAL, "organization-id", first, NULL);
		g_autoptr(GError) error = NULL;
		venture_query_add_filter_int(query, "organization-id", VENTURE_FILTER_OP_EQ, first, NULL);
		original_member = venture_database_find_one(db, query, NULL);
		g_object_set(original_member, "role", VENTURE_ORGANIZATION_ROLE_VIEWER, NULL);
		g_assert_true(venture_database_save(db, original_member, NULL, NULL));
		g_clear_object(&token);
		token = venture_api_token_new();
		g_object_set(token, "name", "viewer-token", "user-id", actor.user_id, "role", VENTURE_USER_ROLE_EDITOR, NULL);
		g_clear_pointer(&secret, g_free);
		secret = venture_api_token_generate(token);
		g_assert_true(venture_database_save(db, VENTURE_ENTITY(token), NULL, NULL));
		actor.token_id = venture_entity_get_id(VENTURE_ENTITY(token));
		g_object_set(original_member, "role", VENTURE_ORGANIZATION_ROLE_EDITOR, NULL);
		g_assert_true(venture_database_save(db, original_member, NULL, NULL));
		g_assert_false(venture_access_policy_requires_approval(venture_database_get_access_policy(db), &actor, "post", journal, &error));
		g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED);
	}

}

static void
test_ai_boundary(void)
{
	g_autoptr(VentureConfig) config = venture_config_new();
	g_autoptr(VentureDatabase) db = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(VentureContext) context = NULL;
	g_autoptr(VentureAiService) ai = NULL;
	g_autoptr(VentureEntity) user = NULL;
	g_autoptr(VentureEntity) company = NULL;
	g_autoptr(AiToolUse) tool = ai_tool_use_new_from_json_string("probe", "venture_query", "{\"type\":\"company\"}");
	g_autofree gchar *result = NULL;
	g_autoptr(GError) error = NULL;
	VentureAuthPrincipal actor;
	g_object_set(config, "ai-enabled", TRUE, "ai-provider", "ollama", NULL);
	g_assert_true(venture_database_migrate(db, venture_entity_registry_get_default(), &error));
	context = venture_context_new(config, db);
	user = g_object_new(VENTURE_TYPE_USER, "username", "ai-caller", "active", TRUE, "role", VENTURE_USER_ROLE_EDITOR, NULL);
	g_assert_true(venture_database_save(db, user, NULL, &error));
	company = g_object_new(VENTURE_TYPE_COMPANY, "name", "PrivateBoundaryMarker",
		"organization-id", venture_context_get_default_organization_id(context), NULL);
	g_assert_true(venture_database_save(db, company, NULL, &error));
	ai = venture_ai_service_new(context, &error);
	g_assert_no_error(error);
	g_assert_nonnull(ai);
	actor.user_id = venture_entity_get_id(user);
	actor.token_id = 0;
	actor.role = VENTURE_USER_ROLE_EDITOR;
	actor.name = NULL;
	actor.authenticated = TRUE;
	result = venture_ai_service_execute_tool(ai, tool, &actor, &error);
	g_assert_no_error(error);
	g_assert_nonnull(result);
	g_assert_null(strstr(result, "PrivateBoundaryMarker"));
}

static void
test_role_matrix(gconstpointer data)
{
	g_autoptr(VentureConfig) config = venture_config_new();
	g_autoptr(VentureDatabase) db = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(VentureContext) context = NULL;
	g_autoptr(VentureEntity) user = g_object_new(VENTURE_TYPE_USER, "username", "matrix", "active", TRUE, NULL);
	g_autoptr(VentureEntity) member = NULL;
	g_autoptr(VentureEntity) company = NULL;
	g_autoptr(VentureEntity) expense = NULL;
	g_autoptr(VentureEntity) thread = NULL;
	g_autoptr(VentureEntity) approval_rule = NULL;
	VentureAuthPrincipal actor = { 0 };
	VentureAccessPolicy *policy;
	gint role;
	gint64 org;
	g_assert_true(venture_database_migrate(db, venture_entity_registry_get_default(), NULL));
	if (NULL == data)
	{
		context = venture_context_new(config, db);
		org = venture_context_get_default_organization_id(context);
	}
	else
	{
		g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_ORGANIZATION);
		g_autoptr(VentureEntity) first = venture_database_find_one(db, query, NULL);
		org = venture_entity_get_id(first);
	}
	g_assert_true(venture_database_save(db, user, NULL, NULL));
	actor.authenticated = TRUE;
	actor.user_id = venture_entity_get_id(user);
	actor.role = VENTURE_USER_ROLE_EDITOR;
	policy = venture_database_get_access_policy(db);
	member = g_object_new(VENTURE_TYPE_ORGANIZATION_MEMBERSHIP, "user-id", actor.user_id, "organization-id", org, "active", TRUE, NULL);
	{
		g_autoptr(VentureModuleRegistry) modules = venture_module_registry_new();
		static const gchar *const dependencies[] = { "receivables", NULL };
		static GType (*const types[])(void) = { venture_expense_get_type, NULL };
		static const VentureModuleInfo extension = {
			"future-financial-extension", "Extension", "Financial extension",
			dependencies, NULL, types, NULL, NULL, FALSE
		};
		/* Future modules inherit finance restrictions from their dependencies. */
		venture_module_registry_register_builtins(modules);
		venture_access_type_set_financial(VENTURE_TYPE_EXPENSE, FALSE);
		venture_access_records_tag_module(modules, &extension);
	}
	company = g_object_new(VENTURE_TYPE_COMPANY, "organization-id", org, "owner-user-id", actor.user_id, NULL);
	expense = g_object_new(VENTURE_TYPE_EXPENSE, "organization-id", org, NULL);
	thread = g_object_new(VENTURE_TYPE_CHAT_THREAD, "organization-id", org, NULL);
	approval_rule = g_object_new(VENTURE_TYPE_ACCOUNTING_APPROVAL_RULE, "organization-id", org, NULL);
	for (role = VENTURE_ORGANIZATION_ROLE_VIEWER; role <= VENTURE_ORGANIZATION_ROLE_SUPPORT; role++)
	{
		gboolean finance = role == VENTURE_ORGANIZATION_ROLE_OWNER || role == VENTURE_ORGANIZATION_ROLE_ADMIN || role == VENTURE_ORGANIZATION_ROLE_FINANCE;
		gboolean all = finance || role == VENTURE_ORGANIZATION_ROLE_EDITOR;
		g_object_set(member, "role", role, NULL);
		g_assert_true(venture_database_save(db, member, NULL, NULL));
		g_object_set(company, "owner-user-id", actor.user_id, NULL);
		g_assert_true(venture_access_policy_can(policy, &actor, "read", company, NULL));
		g_assert_true(venture_access_policy_can(policy, &actor, "export", company, NULL));
		g_assert_cmpint(venture_access_policy_can(policy, &actor, "write", company, NULL), ==, role != VENTURE_ORGANIZATION_ROLE_VIEWER);
		g_assert_cmpint(venture_access_policy_can(policy, &actor, "delete", company, NULL), ==, role != VENTURE_ORGANIZATION_ROLE_VIEWER);
		g_assert_cmpint(venture_access_policy_can(policy, &actor, "read", expense, NULL), ==, finance);
		g_assert_cmpint(venture_access_policy_can(policy, &actor, "write", expense, NULL), ==, finance);
		/* Finance may operate under the rule, but only administrators set it. */
		g_assert_cmpint(venture_access_policy_can(policy, &actor, "write", approval_rule, NULL), ==,
			role == VENTURE_ORGANIZATION_ROLE_OWNER || role == VENTURE_ORGANIZATION_ROLE_ADMIN);
		g_assert_cmpint(venture_access_policy_can(policy, &actor, "delete", approval_rule, NULL), ==,
			role == VENTURE_ORGANIZATION_ROLE_OWNER || role == VENTURE_ORGANIZATION_ROLE_ADMIN);
		/* Organization administration must never grant another user's personal records. */
		g_object_set(thread, "user-id", actor.user_id + 100, NULL);
		g_assert_false(venture_access_policy_can(policy, &actor, "read", thread, NULL));
		g_assert_false(venture_access_policy_can(policy, &actor, "write", thread, NULL));
		g_object_set(thread, "user-id", actor.user_id, NULL);
		g_assert_true(venture_access_policy_can(policy, &actor, "read", thread, NULL));
		g_object_set(company, "owner-user-id", (gint64)0, NULL);
		g_assert_cmpint(venture_access_policy_can(policy, &actor, "read", company, NULL), ==, all);
	}
	g_object_set(company, "owner-user-id", actor.user_id, "organization-id", org + 100, NULL);
	g_assert_false(venture_access_policy_can(policy, &actor, "read", company, NULL));
	actor.role = VENTURE_USER_ROLE_OWNER;
	g_assert_true(venture_access_policy_can(policy, &actor, "delete", company, NULL));
	actor.role = VENTURE_USER_ROLE_ADMIN;
	g_assert_true(venture_access_policy_can(policy, &actor, "export", expense, NULL));
}

/* A household member, including its administrator, cannot read another
 * member's personal ledger or the bank account rooted in it. */
static void
test_household_account_privacy(void)
{
	g_autoptr(VentureDatabase) db = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_ORGANIZATION);
	g_autoptr(VentureEntity) org = NULL, user = NULL, member = NULL;
	g_autoptr(VentureEntity) account = NULL, bank = NULL, other = NULL, other_member = NULL;
	g_autoptr(VentureEntity) expense = NULL, document = NULL, share = NULL, stranger = NULL, stranger_member = NULL;
	g_autoptr(VentureMoney) share_amount = venture_money_new(2500, "USD", 2);
	g_autoptr(GDateTime) purchase_date = g_date_time_new_utc(2026, 1, 1, 0, 0, 0);
	VentureAuthPrincipal actor = { 0 };
	VentureAccessPolicy *policy;
	gint64 organization;
	g_assert_true(venture_database_migrate(db, venture_entity_registry_get_default(), NULL));
	org = venture_database_find_one(db, query, NULL);
	organization = venture_entity_get_id(org);
	user = g_object_new(VENTURE_TYPE_USER, "username", "household-reader", "active", TRUE, NULL);
	g_assert_true(venture_database_save(db, user, NULL, NULL));
	member = g_object_new(VENTURE_TYPE_ORGANIZATION_MEMBERSHIP,
		"organization-id", organization, "user-id", venture_entity_get_id(user),
		"active", TRUE, "role", VENTURE_ORGANIZATION_ROLE_OWNER, NULL);
	g_assert_true(venture_database_save(db, member, NULL, NULL));
	account = g_object_new(VENTURE_TYPE_ACCOUNT, "organization-id", organization,
		"code", "household-private", "name", "Personal savings", "kind", VENTURE_ACCOUNT_KIND_ASSET, NULL);
	g_assert_nonnull(g_object_class_find_property(G_OBJECT_GET_CLASS(account), "private-owner-id"));
	g_object_set(account, "private-owner-id", venture_entity_get_id(user), NULL);
	g_assert_true(venture_database_save(db, account, NULL, NULL));
	bank = g_object_new(VENTURE_TYPE_BANK_ACCOUNT, "organization-id", organization,
		"name", "Personal savings", "account-id", venture_entity_get_id(account), "currency", "USD", NULL);
	g_assert_true(venture_database_save(db, bank, NULL, NULL));
	expense = g_object_new(VENTURE_TYPE_EXPENSE, "organization-id", organization,
		"description", "Private purchase", "cash-account-id", venture_entity_get_id(account), NULL);
	g_assert_true(venture_database_save(db, expense, NULL, NULL));
	document = g_object_new(VENTURE_TYPE_DOCUMENT, "organization-id", organization,
		"title", "Private receipt", "expense-id", venture_entity_get_id(expense),
		"private-owner-id", venture_entity_get_id(user), NULL);
	g_assert_true(venture_database_save(db, document, NULL, NULL));
	policy = venture_database_get_access_policy(db);
	actor.authenticated = TRUE;
	actor.role = VENTURE_USER_ROLE_EDITOR;
	actor.user_id = venture_entity_get_id(user);
	g_assert_true(venture_access_policy_can(policy, &actor, "read", bank, NULL));
	g_assert_true(venture_access_policy_can(policy, &actor, "read", expense, NULL));
	g_assert_true(venture_access_policy_can(policy, &actor, "export", document, NULL));
	g_assert_true(venture_access_policy_can(policy, &actor, "export", account, NULL));
	g_assert_cmpint(venture_access_policy_get_personal_owner(policy, bank), ==, actor.user_id);
	other = g_object_new(VENTURE_TYPE_USER, "username", "household-other", "active", TRUE, NULL);
	g_assert_true(venture_database_save(db, other, NULL, NULL));
	other_member = g_object_new(VENTURE_TYPE_ORGANIZATION_MEMBERSHIP,
		"organization-id", organization, "user-id", venture_entity_get_id(other),
		"active", TRUE, "role", VENTURE_ORGANIZATION_ROLE_OWNER, NULL);
	g_assert_true(venture_database_save(db, other_member, NULL, NULL));
	{
		g_autoptr(VentureAccessScope) shared = venture_access_policy_enter_shared(policy, organization);
		g_autoptr(VentureQuery) accounts = venture_query_new(VENTURE_TYPE_BANK_ACCOUNT);
		g_autoptr(GPtrArray) visible = venture_database_find(db, accounts, NULL);
		g_assert_nonnull(visible);
		g_assert_cmpuint(visible->len, ==, 0);
		g_assert_false(venture_access_policy_check_read(policy, document, NULL));
	}
	share = g_object_new(VENTURE_TYPE_HOUSEHOLD_SHARE, "organization-id", organization,
		"description", "Shared groceries", "payer-id", venture_entity_get_id(user),
		"member-id", venture_entity_get_id(other), "amount", share_amount, "date", purchase_date, NULL);
	g_assert_true(venture_database_save(db, share, NULL, NULL));
	g_assert_true(venture_access_policy_can(policy, &actor, "read", share, NULL));
	actor.user_id = venture_entity_get_id(other);
	g_assert_true(venture_access_policy_can(policy, &actor, "read", share, NULL));
	g_object_set(share, "settled", TRUE, NULL);
	g_assert_true(venture_database_save(db, share, NULL, NULL));
	g_assert_false(venture_access_policy_can(policy, &actor, "read", bank, NULL));
	g_assert_false(venture_access_policy_can(policy, &actor, "export", bank, NULL));
	g_assert_false(venture_access_policy_can(policy, &actor, "read", expense, NULL));
	g_assert_false(venture_access_policy_can(policy, &actor, "export", document, NULL));
	g_assert_false(venture_access_policy_can(policy, &actor, "read", account, NULL));
	g_assert_false(venture_access_policy_can(policy, &actor, "export", account, NULL));
	/* Only the account owner may explicitly share or stop sharing. Derived
	 * records follow the account, including attachments and exports. */
	g_assert_nonnull(g_object_class_find_property(G_OBJECT_GET_CLASS(account), "household-shared"));
	g_object_set(account, "household-shared", TRUE, NULL);
	{
		g_autoptr(VentureAccessScope) scope = venture_access_policy_enter(policy, &actor);
		g_assert_false(venture_database_save(db, account, NULL, NULL));
	}
	actor.user_id = venture_entity_get_id(user);
	{
		g_autoptr(VentureAccessScope) scope = venture_access_policy_enter(policy, &actor);
		g_assert_true(venture_database_save(db, account, NULL, NULL));
	}
	actor.user_id = venture_entity_get_id(other);
	g_assert_true(venture_access_policy_can(policy, &actor, "read", bank, NULL));
	g_assert_true(venture_access_policy_can(policy, &actor, "export", expense, NULL));
	g_assert_true(venture_access_policy_can(policy, &actor, "export", document, NULL));
	g_object_set(account, "household-shared", FALSE, NULL);
	{
		g_autoptr(VentureAccessScope) scope = venture_access_policy_enter(policy, &actor);
		g_assert_false(venture_database_save(db, account, NULL, NULL));
	}
	actor.user_id = venture_entity_get_id(user);
	{
		g_autoptr(VentureAccessScope) scope = venture_access_policy_enter(policy, &actor);
		g_assert_true(venture_database_save(db, account, NULL, NULL));
	}
	actor.user_id = venture_entity_get_id(other);
	g_assert_false(venture_access_policy_can(policy, &actor, "read", bank, NULL));
	g_assert_false(venture_access_policy_can(policy, &actor, "export", document, NULL));
	g_object_set(account, "private-owner-id", actor.user_id, NULL);
	g_assert_false(venture_database_save(db, account, NULL, NULL));
	stranger = g_object_new(VENTURE_TYPE_USER, "username", "third-household-member", "active", TRUE, NULL);
	g_assert_true(venture_database_save(db, stranger, NULL, NULL));
	stranger_member = g_object_new(VENTURE_TYPE_ORGANIZATION_MEMBERSHIP, "organization-id", organization,
		"user-id", venture_entity_get_id(stranger), "active", TRUE, "role", VENTURE_ORGANIZATION_ROLE_OWNER, NULL);
	g_assert_true(venture_database_save(db, stranger_member, NULL, NULL));
	actor.user_id = venture_entity_get_id(stranger);
	g_assert_false(venture_access_policy_can(policy, &actor, "read", share, NULL));
	g_assert_false(venture_access_policy_can(policy, &actor, "export", share, NULL));
	g_assert_false(venture_access_policy_can(policy, &actor, "write", share, NULL));
	/* Private ownership must not bypass read-only or finance roles. */
	g_object_set(account, "private-owner-id", venture_entity_get_id(user), NULL);
	actor.user_id = venture_entity_get_id(user);
	actor.role = VENTURE_USER_ROLE_VIEWER;
	g_assert_true(venture_access_policy_can(policy, &actor, "read", account, NULL));
	g_assert_false(venture_access_policy_can(policy, &actor, "write", account, NULL));
	actor.role = VENTURE_USER_ROLE_EDITOR;
	g_object_set(member, "role", VENTURE_ORGANIZATION_ROLE_VIEWER, NULL);
	g_assert_true(venture_database_save(db, member, NULL, NULL));
	g_assert_false(venture_access_policy_can(policy, &actor, "write", account, NULL));

}

static void
test_household_privacy_upgrade(void)
{
	g_autoptr(VentureDatabase) db = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(VentureEntity) account = NULL, reloaded = NULL;
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_ACCOUNT);
	g_autoptr(GError) error = NULL;
	gint64 owner = -1;
	g_assert_true(venture_database_migrate(db, venture_entity_registry_get_default(), &error));
	account = venture_database_find_one(db, query, &error);
	g_assert_no_error(error);
	g_assert_nonnull(account);
	g_assert_true(venture_database_execute(db,
		"DROP INDEX IF EXISTS idx_accounts_private_owner_id; ALTER TABLE accounts DROP COLUMN private_owner_id; DELETE FROM schema_migrations WHERE version >= 986", NULL, &error));
	{
		gboolean migrated = venture_database_migrate(db, venture_entity_registry_get_default(), &error);
		g_assert_no_error(error);
		g_assert_true(migrated);
	}
	g_assert_true(venture_database_migrate(db, venture_entity_registry_get_default(), &error));
	reloaded = venture_database_get(db, VENTURE_TYPE_ACCOUNT, venture_entity_get_id(account), &error);
	g_assert_no_error(error);
	g_assert_nonnull(reloaded);
	g_assert_cmpstr(venture_entity_get_uuid(account), ==, venture_entity_get_uuid(reloaded));
	g_object_get(reloaded, "private-owner-id", &owner, NULL);
	g_assert_cmpint(owner, ==, 0);
}

static void
test_team_revocation(void)
{
	g_autoptr(VentureConfig) config = venture_config_new();
	g_autoptr(VentureDatabase) db = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(VentureContext) context = NULL;
	g_autoptr(VentureEntity) user = g_object_new(VENTURE_TYPE_USER, "username", "team-user", "active", TRUE, NULL);
	g_autoptr(VentureEntity) member = NULL;
	g_autoptr(VentureEntity) team = NULL;
	g_autoptr(VentureEntity) teammate = NULL;
	g_autoptr(VentureEntity) company = NULL;
	VentureAuthPrincipal actor = { 0 };
	VentureAccessPolicy *policy;
	gint64 org;
	g_assert_true(venture_database_migrate(db, venture_entity_registry_get_default(), NULL));
	context = venture_context_new(config, db);
	org = venture_context_get_default_organization_id(context);
	g_assert_true(venture_database_save(db, user, NULL, NULL));
	actor.authenticated = TRUE;
	actor.user_id = venture_entity_get_id(user);
	actor.role = VENTURE_USER_ROLE_EDITOR;
	policy = venture_database_get_access_policy(db);
	member = g_object_new(VENTURE_TYPE_ORGANIZATION_MEMBERSHIP, "user-id", actor.user_id, "organization-id", org, "role", VENTURE_ORGANIZATION_ROLE_SALES, "active", TRUE, NULL);
	g_assert_true(venture_database_save(db, member, NULL, NULL));
	team = g_object_new(VENTURE_TYPE_TEAM, "name", "Sales", "organization-id", org, NULL);
	g_assert_true(venture_database_save(db, team, NULL, NULL));
	teammate = g_object_new(VENTURE_TYPE_TEAM_MEMBERSHIP, "user-id", actor.user_id, "organization-id", org, "team-id", venture_entity_get_id(team), "active", TRUE, NULL);
	g_assert_true(venture_database_save(db, teammate, NULL, NULL));
	company = g_object_new(VENTURE_TYPE_COMPANY, "name", "Team account", "organization-id", org, "team-id", venture_entity_get_id(team), NULL);
	g_assert_true(venture_access_policy_can(policy, &actor, "read", company, NULL));
	g_object_set(member, "active", FALSE, NULL);
	g_assert_true(venture_database_save(db, member, NULL, NULL));
	g_assert_false(venture_access_policy_can(policy, &actor, "read", company, NULL));
	/* Revoking organization access must not prevent cleaning up team access. */
	g_object_set(teammate, "active", FALSE, NULL);
	g_assert_true(venture_database_save(db, teammate, NULL, NULL));
	g_object_set(member, "active", TRUE, NULL);
	g_assert_true(venture_database_save(db, member, NULL, NULL));
	g_assert_false(venture_access_policy_can(policy, &actor, "read", company, NULL));
	g_object_set(company, "organization-id", org + 100, NULL);
	g_assert_false(venture_database_save(db, company, NULL, NULL));
	g_object_set(company, "organization-id", org, NULL);
	g_assert_true(venture_database_save(db, company, NULL, NULL));
	g_assert_true(venture_database_delete(db, team, NULL, NULL));
	g_object_set(company, "name", "Historical team reference", NULL);
	g_assert_true(venture_database_save(db, company, NULL, NULL));

}

static gboolean
fail_second_membership(VentureDatabase *db, VentureEntity *entity, VentureEntity *previous, gpointer data, GError **error)
{
	guint *writes = data;
	if (++*writes == 2)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION, "Injected second membership failure");
		return FALSE;
	}
	return TRUE;
}

static void
test_bootstrap_rollback(void)
{
	g_autoptr(VentureDatabase) db = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(VentureEntity) second = g_object_new(VENTURE_TYPE_ORGANIZATION, "name", "Second", "slug", "second", NULL);
	g_autoptr(VentureUser) user = g_object_new(VENTURE_TYPE_USER, "username", "bootstrap", "role", VENTURE_USER_ROLE_OWNER, "active", TRUE, NULL);
	g_autoptr(VentureQuery) users = venture_query_new(VENTURE_TYPE_USER);
	g_autoptr(VentureQuery) members = venture_query_new(VENTURE_TYPE_ORGANIZATION_MEMBERSHIP);
	g_autoptr(GError) error = NULL;
	guint writes = 0;
	g_assert_true(venture_database_migrate(db, venture_entity_registry_get_default(), NULL));
	g_assert_true(venture_database_save(db, second, NULL, NULL));
	venture_database_add_save_validator(db, VENTURE_TYPE_ORGANIZATION_MEMBERSHIP, fail_second_membership, &writes, NULL);
	g_assert_false(venture_orgaccess_bootstrap_owner(db, user, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
	g_assert_cmpuint(writes, ==, 2);
	g_assert_cmpint(venture_database_count(db, users, NULL), ==, 0);
	g_assert_cmpint(venture_database_count(db, members, NULL), ==, 0);
}

static void
test_pagination_and_picker(void)
{
	g_autoptr(VentureDatabase) db = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(VentureEntity) user = g_object_new(VENTURE_TYPE_USER, "username", "sales", "active", TRUE, NULL);
	g_autoptr(VentureEntity) member = NULL;
	g_autoptr(VentureEntity) home = NULL;
	g_autoptr(VentureEntity) child = NULL;
	g_autoptr(VentureQuery) orgs = venture_query_new(VENTURE_TYPE_ORGANIZATION);
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_COMPANY);
	g_autoptr(GPtrArray) rows = NULL;
	g_autoptr(VentureAccessScope) scope = NULL;
	VentureAccessPolicy *policy;
	VentureAuthPrincipal actor = { 0 };
	guint i;
	gint64 last = 0;
	g_assert_true(venture_database_migrate(db, venture_entity_registry_get_default(), NULL));
	home = venture_database_find_one(db, orgs, NULL);
	child = g_object_new(VENTURE_TYPE_ORGANIZATION, "name", "Hidden child", "slug", "child", "parent-id", venture_entity_get_id(home), NULL);
	g_assert_true(venture_database_save(db, child, NULL, NULL));
	g_assert_true(venture_database_save(db, user, NULL, NULL));
	actor.authenticated = TRUE;
	actor.user_id = venture_entity_get_id(user);
	actor.role = VENTURE_USER_ROLE_EDITOR;
	member = g_object_new(VENTURE_TYPE_ORGANIZATION_MEMBERSHIP, "user-id", actor.user_id,
		"organization-id", venture_entity_get_id(home), "active", TRUE, "role", VENTURE_ORGANIZATION_ROLE_SALES, NULL);
	g_assert_true(venture_database_save(db, member, NULL, NULL));
	for (i = 0; i < 3; i++)
	{
		g_autoptr(VentureEntity) company = g_object_new(VENTURE_TYPE_COMPANY, "name", "Page row",
			"organization-id", venture_entity_get_id(home), "owner-user-id", i == 1 ? (gint64)0 : actor.user_id, NULL);
		g_assert_true(venture_database_save(db, company, NULL, NULL));
		last = venture_entity_get_id(company);
	}
	policy = venture_database_get_access_policy(db);
	scope = venture_access_policy_enter(policy, &actor);
	rows = venture_database_find(db, orgs, NULL);
	g_assert_cmpuint(rows->len, ==, 1);
	g_assert_cmpint(venture_entity_get_id(g_ptr_array_index(rows, 0)), ==, venture_entity_get_id(home));
	g_assert_false(venture_access_policy_can(policy, &actor, "read", child, NULL));
	g_clear_pointer(&rows, g_ptr_array_unref);
	venture_query_add_order(query, "id", VENTURE_SORT_ASCENDING, NULL);
	venture_query_set_limit(query, 1);
	venture_query_set_offset(query, 1);
	rows = venture_database_find(db, query, NULL);
	g_assert_cmpuint(rows->len, ==, 1);
	g_assert_cmpint(venture_entity_get_id(g_ptr_array_index(rows, 0)), ==, last);
	g_assert_cmpint(venture_database_count(db, query, NULL), ==, 2);
	{
		g_autoptr(VentureAccessScope) nested = NULL;
		VentureAuthPrincipal outsider = actor;
		outsider.user_id += 100;
		nested = venture_access_policy_enter(policy, &outsider);
		g_assert_cmpint(venture_database_count(db, query, NULL), ==, 0);
	}
	g_assert_cmpint(venture_database_count(db, query, NULL), ==, 2);
	g_assert_cmpuint(venture_query_get_limit(query), ==, 1);
	g_assert_cmpuint(venture_query_get_offset(query), ==, 1);
}

static void
assert_protocol_authority(HtmxContext *http, gpointer data)
{
	VentureAccessPolicy *policy = data;
	g_assert_null(venture_access_policy_get_actor(policy));
}

/* A writer's privacy boundary must not hide another user's watch from the
 * trusted notification consumer, nor expose that watch to the writer. */
static void
test_watched_change_scope(void)
{
	g_autoptr(VentureConfig) config = venture_config_new();
	g_autoptr(VentureDatabase) db = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(VentureContext) context = NULL;
	g_autoptr(VentureEntity) writer = g_object_new(VENTURE_TYPE_USER, "username", "writer", "active", TRUE, NULL);
	g_autoptr(VentureEntity) watcher = g_object_new(VENTURE_TYPE_USER, "username", "watcher", "active", TRUE, NULL);
	g_autoptr(VentureEntity) member = NULL;
	g_autoptr(VentureEntity) watcher_member = NULL;
	g_autoptr(VentureEntity) company = NULL;
	g_autoptr(VentureAccessScope) scope = NULL;
	g_autoptr(GError) error = NULL;
	VentureAuthPrincipal principal;
	VentureActor actor;
	gchar writer_name[] = "writer";
	gchar watcher_name[] = "watcher";
	gint64 org;
	g_assert_true(venture_database_migrate(db, venture_entity_registry_get_default(), &error));
	context = venture_context_new(config, db);
	org = venture_context_get_default_organization_id(context);
	g_assert_true(venture_database_save(db, writer, NULL, &error));
	g_assert_true(venture_database_save(db, watcher, NULL, &error));
	member = g_object_new(VENTURE_TYPE_ORGANIZATION_MEMBERSHIP, "user-id", venture_entity_get_id(writer), "organization-id", org, "active", TRUE, "role", VENTURE_ORGANIZATION_ROLE_EDITOR, NULL);
	g_assert_true(venture_database_save(db, member, NULL, &error));
	watcher_member = g_object_new(VENTURE_TYPE_ORGANIZATION_MEMBERSHIP, "user-id", venture_entity_get_id(watcher), "organization-id", org, "active", TRUE, "role", VENTURE_ORGANIZATION_ROLE_EDITOR, NULL);
	g_assert_true(venture_database_save(db, watcher_member, NULL, &error));
	company = g_object_new(VENTURE_TYPE_COMPANY, "name", "Before", "organization-id", org, NULL);
	g_assert_true(venture_database_save(db, company, NULL, &error));
	g_assert_true(venture_notify_watch(context, venture_entity_get_id(watcher), "company", venture_entity_get_id(company), &error));
	principal.user_id = venture_entity_get_id(writer);
	principal.token_id = 0;
	principal.name = writer_name;
	principal.role = VENTURE_USER_ROLE_EDITOR;
	principal.authenticated = TRUE;
	venture_auth_to_actor(&principal, &actor);
	scope = venture_access_policy_enter(venture_database_get_access_policy(db), &principal);
	g_object_set(company, "name", "After", NULL);
	g_assert_true(venture_database_save(db, company, &actor, &error));
	g_assert_no_error(error);
	g_assert_cmpint(venture_notify_unread_count(context, venture_entity_get_id(watcher)), ==, 0);
	g_clear_object(&scope);
	g_assert_cmpint(venture_notify_unread_count(context, venture_entity_get_id(watcher)), ==, 1);
	principal.user_id = venture_entity_get_id(watcher);
	principal.name = watcher_name;
	scope = venture_access_policy_enter(venture_database_get_access_policy(db), &principal);
	g_assert_cmpint(venture_notify_unread_count(context, principal.user_id), ==, 1);
	g_clear_object(&scope);
	/* A sales member without ownership still has membership, but cannot
	 * read retained excerpts of the company they no longer administer. */
	g_object_set(watcher_member, "role", VENTURE_ORGANIZATION_ROLE_SALES, NULL);
	g_assert_true(venture_database_save(db, watcher_member, NULL, &error));
	scope = venture_access_policy_enter(venture_database_get_access_policy(db), &principal);
	g_assert_cmpint(venture_notify_unread_count(context, principal.user_id), ==, 0);
}

/* Webhooks may arrive inside a nested main loop driven by an unrelated
 * authenticated request. Their protocol authority must be independent. */
/* Assignment is metadata-driven and additive to explicit ownership. A token
 * label is deliberately not the username; matching it would deny valid tokens. */
static void
test_assignment_ownership(void)
{
	g_autoptr(VentureConfig) config = venture_config_new();
	g_autoptr(VentureDatabase) db = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(VentureContext) context = venture_context_new(config, db);
	g_autoptr(VentureEntity) user = g_object_new(VENTURE_TYPE_USER, "username", "assigned-user", "active", TRUE, "role", VENTURE_USER_ROLE_EDITOR, NULL);
	g_autoptr(VentureEntity) member = NULL;
	g_autoptr(VentureApiToken) token = venture_api_token_new();
	g_autofree gchar *secret = NULL;
	g_autofree gchar *label = NULL;
	VentureAccessPolicy *policy = venture_database_get_access_policy(db);
	VentureAuthPrincipal actor;
	GType types[] = { VENTURE_TYPE_LEAD, VENTURE_TYPE_ACTIVITY, VENTURE_TYPE_DEAL, VENTURE_TYPE_TICKET };
	gint64 org;
	guint i;
	g_assert_true(venture_database_migrate(db, venture_entity_registry_get_default(), NULL));
	org = venture_context_get_default_organization_id(context);
	g_assert_true(venture_database_save(db, user, NULL, NULL));
	member = g_object_new(VENTURE_TYPE_ORGANIZATION_MEMBERSHIP, "user-id", venture_entity_get_id(user),
		"organization-id", org, "role", VENTURE_ORGANIZATION_ROLE_SALES, "active", TRUE, NULL);
	g_assert_true(venture_database_save(db, member, NULL, NULL));
	g_object_set(token, "name", "assignment-token", "user-id", venture_entity_get_id(user), "role", VENTURE_USER_ROLE_EDITOR, NULL);
	secret = venture_api_token_generate(token);
	g_assert_true(venture_database_save(db, VENTURE_ENTITY(token), NULL, NULL));
	/* What venture_auth names a token principal, never its name. */
	label = g_strdup_printf("API token #%" G_GINT64_FORMAT, venture_entity_get_id(VENTURE_ENTITY(token)));
	actor.authenticated = TRUE;
	actor.user_id = venture_entity_get_id(user);
	actor.token_id = venture_entity_get_id(VENTURE_ENTITY(token));
	actor.role = VENTURE_USER_ROLE_EDITOR;
	actor.name = label;
	for (i = 0; i < G_N_ELEMENTS(types); i++)
	{
		const gchar *field = types[i] == VENTURE_TYPE_TICKET ? "assignee" : "owner";
		g_autoptr(VentureEntity) row = g_object_new(types[i], "organization-id", org, field, "assigned-user", NULL);
		g_assert_true(venture_access_policy_can(policy, &actor, "read", row, NULL));
		g_assert_true(venture_access_policy_can(policy, &actor, "write", row, NULL));
		g_object_set(row, field, "someone-else", NULL);
		g_assert_false(venture_access_policy_can(policy, &actor, "read", row, NULL));
		g_object_set(row, field, label, NULL);
		g_assert_false(venture_access_policy_can(policy, &actor, "read", row, NULL));
		if (g_object_class_find_property(G_OBJECT_GET_CLASS(row), "owner-user-id"))
		{
			g_object_set(row, "owner-user-id", actor.user_id, NULL);
			g_assert_true(venture_access_policy_can(policy, &actor, "read", row, NULL));
			g_object_set(row, "owner-user-id", (gint64)0, NULL);
		}
		g_object_set(row, field, "assigned-user", "organization-id", org + 10000, NULL);
		g_assert_false(venture_access_policy_can(policy, &actor, "read", row, NULL));
		g_object_set(row, "organization-id", org, NULL);
		g_object_set(member, "role", VENTURE_ORGANIZATION_ROLE_VIEWER, NULL);
		g_assert_true(venture_database_save(db, member, NULL, NULL));
		g_assert_true(venture_access_policy_can(policy, &actor, "read", row, NULL));
		g_assert_false(venture_access_policy_can(policy, &actor, "write", row, NULL));
		g_object_set(member, "role", VENTURE_ORGANIZATION_ROLE_SALES, NULL);
		g_assert_true(venture_database_save(db, member, NULL, NULL));
	}
}

/* The custom CRM tools must establish their principal before any typed read
 * or service call, including when the AI policy applies writes immediately. */
static void
test_crm_ai_scopes(void)
{
	g_autoptr(VentureConfig) config = venture_config_new();
	g_autoptr(VentureDatabase) db = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(VentureContext) context = venture_context_new(config, db);
	g_autoptr(VentureEntity) user = g_object_new(VENTURE_TYPE_USER, "username", "crm-user", "active", TRUE, "role", VENTURE_USER_ROLE_EDITOR, NULL);
	g_autoptr(VentureEntity) member = NULL;
	g_autoptr(GPtrArray) rows = g_ptr_array_new_with_free_func(g_object_unref);
	g_autoptr(GDateTime) due = venture_time_from_string("2026-09-13T10:00:00Z", NULL);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *username = g_strdup("crm-user");
	const gchar *tools[] = { "venture_lead_convert", "venture_activity_complete", "venture_deal_move" };
	VentureAuthPrincipal principal;
	gint64 org;
	guint i, mode;
	g_assert_true(venture_database_migrate(db, venture_entity_registry_get_default(), &error));
	g_assert_no_error(error);
	org = venture_context_get_default_organization_id(context);
	g_assert_true(venture_database_save(db, user, NULL, &error));
	g_assert_no_error(error);
	/* Assign while the representative belongs to the organization, then
	 * revoke membership before testing both CRM tool policies. */
	member = g_object_new(VENTURE_TYPE_ORGANIZATION_MEMBERSHIP, "user-id", venture_entity_get_id(user),
		"organization-id", org, "role", VENTURE_ORGANIZATION_ROLE_EDITOR, "active", TRUE, NULL);
	g_assert_true(venture_database_save(db, member, NULL, &error));
	g_assert_no_error(error);
	g_ptr_array_add(rows, g_object_new(VENTURE_TYPE_LEAD, "organization-id", org, "name", "Private lead", "owner", username, "status", VENTURE_LEAD_QUALIFIED, NULL));
	g_ptr_array_add(rows, g_object_new(VENTURE_TYPE_ACTIVITY, "organization-id", org, "subject", "Private activity", "owner", username, "due-at", due, NULL));
	g_ptr_array_add(rows, g_object_new(VENTURE_TYPE_DEAL, "organization-id", org, "name", "Private deal", "owner", username, NULL));
	for (i = 0; i < rows->len; i++)
	{
		g_assert_true(venture_database_save(db, g_ptr_array_index(rows, i), NULL, &error));
		g_assert_no_error(error);
	}
	g_object_set(member, "active", FALSE, NULL);
	g_assert_true(venture_database_save(db, member, NULL, &error));
	g_assert_no_error(error);
	principal.authenticated = TRUE;
	principal.user_id = venture_entity_get_id(user);
	principal.token_id = 0;
	principal.role = VENTURE_USER_ROLE_EDITOR;
	principal.name = username;
	for (mode = 0; mode < 4; mode++)
	{
		g_autoptr(VentureAiService) ai = NULL;
		g_object_set(config, "ai-enabled", TRUE, "ai-provider", "ollama",
			"ai-policy", mode % 2 ? VENTURE_AI_POLICY_AUTONOMOUS : VENTURE_AI_POLICY_CONFIRM_WRITES, NULL);
		if (mode == 2)
		{
			g_object_set(member, "role", VENTURE_ORGANIZATION_ROLE_VIEWER, "active", TRUE, NULL);
			g_assert_true(venture_database_save(db, member, NULL, &error));
			g_assert_no_error(error);
		}
		ai = venture_ai_service_new(context, &error);
		g_assert_no_error(error);
		for (i = 0; i < rows->len; i++)
		{
			VentureEntity *row = g_ptr_array_index(rows, i);
			g_autoptr(VentureEntity) current = NULL;
			g_autoptr(GPtrArray) pending = NULL;
			g_autofree gchar *input = g_strdup_printf("{\"id\":%" G_GINT64_FORMAT "%s}", venture_entity_get_id(row), i == 1 ? ",\"outcome\":\"Done\"" : i == 2 ? ",\"stage_id\":2" : "");
			g_autoptr(AiToolUse) use = ai_tool_use_new_from_json_string("scope", tools[i], input);
			g_autofree gchar *response = venture_ai_service_execute_tool(ai, use, &principal, &error);
			g_assert_no_error(error);
			g_assert_nonnull(response);
			g_assert_nonnull(strstr(response, "error"));
			if (mode < 2) g_assert_nonnull(strstr(response, "No such record"));
			pending = venture_confirmation_store_list_pending(venture_context_get_confirmations(context));
			g_assert_cmpuint(pending->len, ==, 0);
			current = venture_database_get(db, G_OBJECT_TYPE(row), venture_entity_get_id(row), &error);
			g_assert_no_error(error);
			g_assert_cmpint(venture_entity_get_version(current), ==, venture_entity_get_version(row));
		}
	}
}

typedef struct {
	const gchar *name;
	HtmxMethod method;
	const gchar *path;
	gboolean protocol;
} ProtocolCase;
static const ProtocolCase protocol_cases[] = {
	{ "/orgaccess/payment-link-get-scope", HTMX_METHOD_GET, "/pay/11111111-1111-4111-8111-111111111111.aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", TRUE },
	{ "/orgaccess/payment-link-post-scope", HTMX_METHOD_POST, "/pay/11111111-1111-4111-8111-111111111111.aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", TRUE },
	{ "/orgaccess/payment-link-bad-token", HTMX_METHOD_POST, "/pay/arbitrary", FALSE },
	{ "/orgaccess/stripe-webhook-scope", HTMX_METHOD_POST, "/webhooks/stripe", TRUE },
	{ "/orgaccess/private-stripe-webhook-get", HTMX_METHOD_GET, "/webhooks/stripe", FALSE },
	{ "/orgaccess/stripe-bound-webhook-scope", HTMX_METHOD_POST, "/webhooks/stripe/17", TRUE },
	{ "/orgaccess/private-stripe-bound-get", HTMX_METHOD_GET, "/webhooks/stripe/17", FALSE },
	{ "/orgaccess/private-stripe-bound-suffix", HTMX_METHOD_POST, "/webhooks/stripe/17/extra", FALSE },
	{ "/orgaccess/private-stripe-bound-nonnumeric", HTMX_METHOD_POST, "/webhooks/stripe/not-an-id", FALSE },
	{ "/orgaccess/stripe-connect-webhook-scope", HTMX_METHOD_POST, "/webhooks/stripe/connect", TRUE },
	{ "/orgaccess/private-stripe-connect-get", HTMX_METHOD_GET, "/webhooks/stripe/connect", FALSE },
	{ "/orgaccess/private-stripe-connect-suffix", HTMX_METHOD_POST, "/webhooks/stripe/connect/extra", FALSE },
	{ "/orgaccess/nested-protocol-scope", HTMX_METHOD_POST, "/hooks/forge/1", TRUE },
	{ "/orgaccess/public-capture-scope", HTMX_METHOD_POST, "/f/token", TRUE },
	{ "/orgaccess/public-quote-get", HTMX_METHOD_GET, "/q/token", TRUE },
	{ "/orgaccess/public-quote-post", HTMX_METHOD_POST, "/q/token", TRUE },
	{ "/orgaccess/public-quote-accept", HTMX_METHOD_POST, "/q/token/accept", TRUE },
	{ "/orgaccess/private-capture-get", HTMX_METHOD_GET, "/f/token", FALSE },
	{ "/orgaccess/private-capture-subpath", HTMX_METHOD_POST, "/f/token/other", FALSE },
	{ "/orgaccess/private-quote-accept-get", HTMX_METHOD_GET, "/q/token/accept", FALSE },
	{ "/orgaccess/private-quote-delete", HTMX_METHOD_DELETE, "/q/token", FALSE },
	{ "/orgaccess/private-quote-subpath", HTMX_METHOD_POST, "/q/token/other", FALSE }
};
static void
assert_local_authority(HtmxContext *http, gpointer data)
{
	g_assert_nonnull(venture_access_policy_get_actor(data));
}

static void
test_nested_protocol_scope(gconstpointer data)
{
	const ProtocolCase *test = data;
	g_autoptr(VentureConfig) config = venture_config_new();
	g_autoptr(VentureDatabase) db = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(VentureContext) context = venture_context_new(config, db);
	g_autoptr(VentureAuth) auth = NULL;
	g_autoptr(HtmxRequest) request = htmx_request_new_for_path(test->method, test->path);
	g_autoptr(HtmxContext) http = htmx_context_new(request);
	g_autoptr(VentureAccessScope) outer = NULL;
	VentureAccessPolicy *policy = venture_database_get_access_policy(db);
	VentureAuthPrincipal actor;
	actor.user_id = 1;
	actor.token_id = 0;
	actor.role = VENTURE_USER_ROLE_EDITOR;
	actor.name = NULL;
	actor.authenticated = TRUE;
	g_object_set(config, "security-require-auth", FALSE, NULL);
	auth = venture_auth_new(context);
	outer = venture_access_policy_enter(policy, &actor);
	venture_orgaccess_web_dispatch(auth, context, http, test->protocol ? assert_protocol_authority : assert_local_authority, policy);
	g_assert_nonnull(venture_access_policy_get_actor(policy));
	g_assert_cmpint(venture_access_policy_get_actor(policy)->user_id, ==, actor.user_id);
}

/* A member of @org with @role, returned as the principal a request carries. */
static void
type_level_member(VentureDatabase *db, gint64 org, gint role, const gchar *username, VentureAuthPrincipal *principal)
{
	g_autoptr(VentureEntity) user = g_object_new(VENTURE_TYPE_USER, "username", username, "active", TRUE,
		"role", VENTURE_USER_ROLE_EDITOR, NULL);
	g_autoptr(VentureEntity) member = NULL;
	g_autoptr(GError) error = NULL;
	g_assert_true(venture_database_save(db, user, NULL, &error));
	g_assert_no_error(error);
	member = g_object_new(VENTURE_TYPE_ORGANIZATION_MEMBERSHIP, "user-id", venture_entity_get_id(user),
		"organization-id", org, "role", role, "active", TRUE, NULL);
	g_assert_true(venture_database_save(db, member, NULL, &error));
	g_assert_no_error(error);
	principal->authenticated = TRUE;
	principal->user_id = venture_entity_get_id(user);
	principal->token_id = 0;
	principal->role = VENTURE_USER_ROLE_EDITOR;
	principal->name = NULL;
}

/* Performs @type_name/@name at ID zero as @principal inside its request
 * scope, the way the REST route, the CLI and the assistant do. */
static VentureEntity *
type_level_perform(VentureDatabase *db, VentureAuthPrincipal *principal, const gchar *type_name,
	const gchar *name, gint64 organization_id, gboolean stage, VentureContext *context, GError **error)
{
	g_autoptr(VentureAccessScope) scope = venture_access_policy_enter(venture_database_get_access_policy(db), principal);
	g_autoptr(GHashTable) params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)json_node_unref);
	VentureActionRegistry *registry = venture_database_get_action_registry(db);
	VentureActor actor;
	venture_auth_to_actor(principal, &actor);
	if (organization_id != 0)
	{
		JsonNode *node = json_node_new(JSON_NODE_VALUE);
		json_node_set_int(node, organization_id);
		g_hash_table_insert(params, g_strdup("organization_id"), node);
	}
	if (g_strcmp0(name, "batch_create") == 0)
	{
		JsonNode *node = json_node_new(JSON_NODE_VALUE);
		json_node_set_string(node, "[]");
		g_hash_table_insert(params, g_strdup("payload"), node);
	}
	if (g_strcmp0(name, "sweep") == 0 || g_strcmp0(name, "run") == 0 || g_strcmp0(name, "batch_create") == 0)
	{
		JsonNode *node = json_node_new(JSON_NODE_VALUE);
		json_node_set_boolean(node, TRUE);
		g_hash_table_insert(params, g_strdup("dry_run"), node);
	}
	if (stage)
	{
		g_autoptr(VentureEntity) placeholder = g_object_new(venture_entity_registry_lookup(venture_entity_registry_get_default(), type_name), NULL);
		VentureConfirmation *confirmation = venture_confirmation_store_stage_action(venture_context_get_confirmations(context),
			venture_action_registry_lookup(registry, type_name, name), placeholder, params, &actor, principal->role, "test", error);
		/* The staged copy is private to the store; success is the answer. */
		return confirmation != NULL ? g_steal_pointer(&placeholder) : NULL;
	}
	return venture_action_registry_perform(registry, type_name, 0, name, params, &actor, principal->role, error);
}

/*
 * A type-level action (a sweep, a run) is performed on an unsaved
 * placeholder, and the placeholder belonged to no organization, so the
 * policy refused every member who was not a global owner or admin: an
 * organization's own finance member could not run its reminders through
 * REST, the CLI or the assistant. The action's organization_id names the
 * organization it runs in; the ordinary role matrix then decides, so a
 * member of another organization, and an editor on a financial type, stay
 * refused, and a member who names no organization is told to name one.
 */
static void
test_type_level_actions(void)
{
	g_autoptr(VentureConfig) config = venture_config_new();
	g_autoptr(VentureDatabase) db = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(VentureContext) context = NULL;
	g_autoptr(VentureEntity) other = NULL;
	g_autoptr(VentureEntity) result = NULL;
	g_autoptr(GError) error = NULL;
	VentureAuthPrincipal finance_a, editor_a, finance_b, owner;
	gint64 org_a, org_b;
	g_assert_true(venture_database_migrate(db, venture_entity_registry_get_default(), &error));
	g_assert_no_error(error);
	context = venture_context_new(config, db);
	org_a = venture_context_get_default_organization_id(context);
	other = g_object_new(VENTURE_TYPE_ORGANIZATION, "name", "Other entity", "slug", "other-entity", NULL);
	g_assert_true(venture_database_save(db, other, NULL, &error));
	g_assert_no_error(error);
	org_b = venture_entity_get_id(other);
	type_level_member(db, org_a, VENTURE_ORGANIZATION_ROLE_FINANCE, "finance-a", &finance_a);
	type_level_member(db, org_a, VENTURE_ORGANIZATION_ROLE_EDITOR, "editor-a", &editor_a);
	type_level_member(db, org_b, VENTURE_ORGANIZATION_ROLE_FINANCE, "finance-b", &finance_b);
	owner.authenticated = TRUE;
	owner.user_id = finance_a.user_id;
	owner.token_id = 0;
	owner.role = VENTURE_USER_ROLE_OWNER;
	owner.name = NULL;

	/* The organization's finance member runs its reminders and its schedules,
	 * directly and staged, and the answer is about that organization. */
	result = type_level_perform(db, &finance_a, "dunning_policy", "sweep", org_a, FALSE, context, &error);
	g_assert_no_error(error);
	g_assert_nonnull(result);
	g_assert_cmpint(venture_entity_get_organization_id(result), ==, org_a);
	g_clear_object(&result);
	result = type_level_perform(db, &finance_a, "recurring_schedule", "run", org_a, FALSE, context, &error);
	g_assert_no_error(error);
	g_assert_nonnull(result);
	g_clear_object(&result);
	/* A type-level batch declared no organization_id at all, so no member
	 * could ever name one; it now takes the parameter like the others. */
	result = type_level_perform(db, &finance_a, "invoice", "batch_create", org_a, FALSE, context, &error);
	g_assert_no_error(error);
	g_assert_nonnull(result);
	g_clear_object(&result);
	result = type_level_perform(db, &finance_a, "dunning_policy", "sweep", org_a, TRUE, context, &error);
	g_assert_no_error(error);
	g_assert_nonnull(result);
	g_clear_object(&result);

	/* A member of another organization asking for this one learns nothing,
	 * directly or staged. */
	result = type_level_perform(db, &finance_b, "dunning_policy", "sweep", org_a, FALSE, context, &error);
	g_assert_null(result);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND);
	g_clear_error(&error);
	result = type_level_perform(db, &finance_b, "dunning_policy", "sweep", org_a, TRUE, context, &error);
	g_assert_null(result);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND);
	g_clear_error(&error);

	/* Reminders are financial: an organization editor may not run them. */
	result = type_level_perform(db, &editor_a, "dunning_policy", "sweep", org_a, FALSE, context, &error);
	g_assert_null(result);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED);
	g_clear_error(&error);

	/* A member who names no organization is told to, not told "no such record". */
	result = type_level_perform(db, &finance_a, "dunning_policy", "sweep", 0, FALSE, context, &error);
	g_assert_null(result);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
	g_assert_nonnull(strstr(error->message, "organization_id"));
	g_clear_error(&error);
	result = type_level_perform(db, &finance_a, "dunning_policy", "sweep", -3, FALSE, context, &error);
	g_assert_null(result);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
	g_clear_error(&error);

	/* A global owner keeps the default organization, as before. */
	result = type_level_perform(db, &owner, "dunning_policy", "sweep", 0, FALSE, context, &error);
	g_assert_no_error(error);
	g_assert_nonnull(result);
	g_assert_cmpint(venture_entity_get_organization_id(result), ==, org_a);
}

typedef struct { GBytes *bytes; GError *error; gboolean done; } CostResult;

static void
cost_done(GObject *source, GAsyncResult *result, gpointer data)
{
	CostResult *r = data;
	r->bytes = soup_session_send_and_read_finish(SOUP_SESSION(source), result, &r->error);
	r->done = TRUE;
}

typedef struct { const gchar *path; guint64 statements; guint answered; } CostWatch;

static void
cost_seen(HtmxRequest *request, guint64 statements, guint64 rows, gpointer data)
{
	CostWatch *watch = data;
	(void)rows;
	if (0 != g_strcmp0(htmx_request_get_path(request), watch->path))
		return;
	watch->statements = statements;
	watch->answered++;
}

/*
 * The statements one signed-in GET of @path sends: the request fiber's own
 * tally. The database-wide count also takes in whatever a timer sends while
 * the request is parked on a statement (tickets #143, #170).
 */
static guint64
page_statements(VentureWebServer *server, const gchar *secret, const gchar *path)
{
	g_autoptr(SoupSession) session = soup_session_new_with_options("timeout", 30, NULL);
	g_autofree gchar *url = g_strconcat(venture_web_server_get_base_url(server), path, NULL);
	g_autofree gchar *bearer = g_strconcat("Bearer ", secret, NULL);
	g_autoptr(SoupMessage) message = soup_message_new("GET", url);
	CostResult result = { NULL, NULL, FALSE };
	CostWatch watch = { path, 0, 0 };
	venture_web_later_set_cost_hook(cost_seen, &watch);
	soup_message_set_flags(message, SOUP_MESSAGE_NO_REDIRECT);
	soup_message_headers_replace(soup_message_get_request_headers(message), "Authorization", bearer);
	soup_session_send_and_read_async(session, message, G_PRIORITY_DEFAULT, NULL, cost_done, &result);
	while (!result.done)
		g_main_context_iteration(NULL, TRUE);
	g_assert_no_error(result.error);
	g_bytes_unref(result.bytes);
	venture_web_later_set_cost_hook(NULL, NULL);
	g_assert_cmpuint(soup_message_get_status(message), ==, 200);
	g_assert_cmpuint(watch.answered, ==, 1);
	g_assert_cmpuint(watch.statements, >, 0);
	return watch.statements;
}

/* A business's pages cost what its own records cost. On a shared install
 * every list read every organization and checked each row one at a time,
 * so an owner with no customers waited on everybody else's (owner usability
 * epic, speed lane). */
static void
test_list_cost_is_local(void)
{
	g_autoptr(VentureConfig) config = venture_config_new();
	g_autoptr(VentureDatabase) db = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(VentureContext) context = NULL;
	g_autoptr(VentureWebServer) server = NULL;
	g_autoptr(VentureEntity) user = NULL;
	g_autoptr(VentureEntity) member = NULL;
	g_autoptr(VentureEntity) own = NULL;
	g_autoptr(VentureApiToken) token = venture_api_token_new();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *secret = NULL;
	g_autofree gchar *directory = g_dir_make_tmp("venture-cost-XXXXXX", NULL);
	const gchar *paths[] = { "/e/company", "/api/v1/companies" };
	guint64 alone[G_N_ELEMENTS(paths)];
	gint64 first;
	guint i, j;
	g_assert_true(venture_database_migrate(db, venture_entity_registry_get_default(), NULL));
	context = venture_context_new(config, db);
	first = venture_context_get_default_organization_id(context);
	user = g_object_new(VENTURE_TYPE_USER, "username", "owner", "role", VENTURE_USER_ROLE_EDITOR, "active", TRUE, NULL);
	g_assert_true(venture_database_save(db, user, NULL, NULL));
	member = g_object_new(VENTURE_TYPE_ORGANIZATION_MEMBERSHIP, "organization-id", first,
		"user-id", venture_entity_get_id(user), "active", TRUE, "role", VENTURE_ORGANIZATION_ROLE_OWNER, NULL);
	g_assert_true(venture_database_save(db, member, NULL, NULL));
	g_object_set(token, "name", "owner", "user-id", venture_entity_get_id(user), "role", VENTURE_USER_ROLE_EDITOR, NULL);
	secret = venture_api_token_generate(token);
	g_assert_true(venture_database_save(db, VENTURE_ENTITY(token), NULL, NULL));
	own = g_object_new(VENTURE_TYPE_COMPANY, "name", "Own customer", "organization-id", first, NULL);
	g_assert_true(venture_database_save(db, own, NULL, NULL));
	g_object_set(config, "state-dir", directory, "server-bind-address", "127.0.0.1", "server-port", (gint64)0, NULL);
	server = venture_web_server_new(context, &error);
	g_assert_no_error(error);
	g_assert_true(venture_web_server_start(server, &error));
	g_assert_no_error(error);
	for (i = 0; i < G_N_ELEMENTS(paths); i++)
	{
		page_statements(server, secret, paths[i]);
		alone[i] = page_statements(server, secret, paths[i]);
	}
	for (i = 0; i < 20; i++)
	{
		g_autofree gchar *name = g_strdup_printf("Other business %u", i);
		g_autofree gchar *slug = g_strdup_printf("other-%u", i);
		g_autoptr(VentureEntity) other = g_object_new(VENTURE_TYPE_ORGANIZATION, "name", name, "slug", slug, NULL);
		g_assert_true(venture_database_save(db, other, NULL, NULL));
		for (j = 0; j < 10; j++)
		{
			g_autoptr(VentureEntity) company = g_object_new(VENTURE_TYPE_COMPANY, "name", "Their customer",
				"organization-id", venture_entity_get_id(other), NULL);
			g_assert_true(venture_database_save(db, company, NULL, NULL));
		}
	}
	for (i = 0; i < G_N_ELEMENTS(paths); i++)
	{
		guint64 shared = page_statements(server, secret, paths[i]);
		g_test_message("%s: %" G_GUINT64_FORMAT " statements alone, %" G_GUINT64_FORMAT " beside 20 businesses",
			paths[i], alone[i], shared);
		g_assert_cmpuint(shared, ==, alone[i]);
	}
	venture_web_server_stop(server);
	venture_test_remove_tree(directory);
}

/* --- Paging what a reader may only partly see ---------------------------- */

/*
 * A "decide" handler that refuses nothing. Any handler at all makes the
 * policy judge a list row by row (it might veto a row), so connecting
 * this one gives the reference answer to hold the SQL shortcut to.
 */
static GError *
judged_rows(VentureAccessPolicy *policy, gpointer actor, const gchar *action, VentureEntity *entity, gpointer data)
{
	guint *calls = data;
	(void)policy;
	(void)actor;
	(void)action;
	(void)entity;
	if (NULL != calls)
		(*calls)++;
	return NULL;
}

static GArray *
listed_ids(VentureDatabase *db, GType type, guint limit, guint offset, gint64 *total)
{
	g_autoptr(VentureQuery) query = venture_query_new(type);
	g_autoptr(GPtrArray) rows = NULL;
	GArray *ids = g_array_new(FALSE, FALSE, sizeof(gint64));
	guint i;
	venture_query_add_order(query, "id", VENTURE_SORT_ASCENDING, NULL);
	venture_query_set_limit(query, limit);
	venture_query_set_offset(query, offset);
	rows = venture_database_find(db, query, NULL);
	g_assert_nonnull(rows);
	for (i = 0; i < rows->len; i++)
	{
		gint64 id = venture_entity_get_id(g_ptr_array_index(rows, i));
		g_array_append_val(ids, id);
	}
	*total = venture_database_count(db, query, NULL);
	/* The caller's query is never narrowed in place. */
	g_assert_cmpuint(venture_query_get_limit(query), ==, limit);
	g_assert_cmpuint(venture_query_get_offset(query), ==, offset);
	return ids;
}

static gint64
paging_member(VentureDatabase *db, const gchar *name, gint64 user_id, gint64 organization_id, gint role)
{
	g_autoptr(VentureEntity) member = g_object_new(VENTURE_TYPE_ORGANIZATION_MEMBERSHIP, "user-id", user_id,
		"organization-id", organization_id, "active", TRUE, "role", role, NULL);
	(void)name;
	g_assert_true(venture_database_save(db, member, NULL, NULL));
	return venture_entity_get_id(member);
}

/*
 * A list a reader may only partly see used to build every row of the type
 * and judge each one in C, for the page and again for its total -- a
 * fifty-row page of a large table cost the whole table twice. Where the
 * reader's role decides by organization alone, the page and the total are
 * now asked of SQL. Breaks if that shortcut ever answers differently from
 * judging row by row: for every role, both kinds of type (an ordinary one
 * and a financial one), with and without an organization pinned, and for
 * every paging window, the ids and the total must be identical.
 */
static void
test_list_paging_matches_row_by_row(void)
{
	g_autoptr(VentureConfig) config = venture_config_new();
	g_autoptr(VentureDatabase) db = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(VentureContext) context = NULL;
	VentureAccessPolicy *policy;
	static const guint windows[][2] = { { 0, 0 }, { 3, 0 }, { 3, 2 }, { 5, 7 }, { 1, 100 }, { 4, 13 } };
	GType types[2];
	gint64 orgs[3];
	gint64 users[6];
	VentureAuthPrincipal actors[7];
	guint a, t, w, p, i;

	g_assert_true(venture_database_migrate(db, venture_entity_registry_get_default(), NULL));
	context = venture_context_new(config, db);
	policy = venture_database_get_access_policy(db);
	types[0] = VENTURE_TYPE_COMPANY;
	types[1] = VENTURE_TYPE_INVOICE;
	orgs[0] = venture_context_get_default_organization_id(context);
	for (i = 1; i < G_N_ELEMENTS(orgs); i++)
	{
		g_autofree gchar *name = g_strdup_printf("Paging business %u", i);
		g_autofree gchar *slug = g_strdup_printf("paging-%u", i);
		g_autoptr(VentureEntity) org = g_object_new(VENTURE_TYPE_ORGANIZATION, "name", name, "slug", slug, NULL);
		g_assert_true(venture_database_save(db, org, NULL, NULL));
		orgs[i] = venture_entity_get_id(org);
	}
	for (i = 0; i < G_N_ELEMENTS(users); i++)
	{
		g_autofree gchar *name = g_strdup_printf("pager-%u", i);
		g_autoptr(VentureEntity) user = g_object_new(VENTURE_TYPE_USER, "username", name, "active", TRUE,
			"role", VENTURE_USER_ROLE_EDITOR, NULL);
		g_assert_true(venture_database_save(db, user, NULL, NULL));
		users[i] = venture_entity_get_id(user);
	}
	/* 0: editor at home, finance in the second business.
	 * 1: finance in the second business only.
	 * 2: editor at home, viewer in the third (a row-level role).
	 * 3: owner of the third business.
	 * 4: no membership at all.
	 * 5: accountant at home (a row-level rule for documents). */
	paging_member(db, "editor", users[0], orgs[0], VENTURE_ORGANIZATION_ROLE_EDITOR);
	paging_member(db, "editor", users[0], orgs[1], VENTURE_ORGANIZATION_ROLE_FINANCE);
	paging_member(db, "finance", users[1], orgs[1], VENTURE_ORGANIZATION_ROLE_FINANCE);
	paging_member(db, "mixed", users[2], orgs[0], VENTURE_ORGANIZATION_ROLE_EDITOR);
	paging_member(db, "mixed", users[2], orgs[2], VENTURE_ORGANIZATION_ROLE_VIEWER);
	paging_member(db, "owner", users[3], orgs[2], VENTURE_ORGANIZATION_ROLE_OWNER);
	paging_member(db, "accountant", users[5], orgs[0], VENTURE_ORGANIZATION_ROLE_ACCOUNTANT);

	/* Rows in every business, interleaved so a page crosses them, some
	 * owned by the viewer so its "owned" rule has rows to find. */
	for (i = 0; i < 24; i++)
	{
		gint64 org = orgs[i % G_N_ELEMENTS(orgs)];
		g_autoptr(VentureEntity) company = g_object_new(VENTURE_TYPE_COMPANY, "name", "Paged customer",
			"organization-id", org, "owner-user-id", (i % 4 == 0) ? users[2] : (gint64)0, NULL);
		g_autoptr(VentureEntity) invoice = NULL;
		g_autofree gchar *number = g_strdup_printf("PAGE-%02u", i);
		g_assert_true(venture_database_save(db, company, NULL, NULL));
		invoice = g_object_new(VENTURE_TYPE_INVOICE, "organization-id", org,
			"company-id", venture_entity_get_id(company), "number", number, NULL);
		g_assert_true(venture_database_save(db, invoice, NULL, NULL));
	}

	for (a = 0; a < G_N_ELEMENTS(actors); a++)
	{
		memset(&actors[a], 0, sizeof actors[a]);
		actors[a].authenticated = TRUE;
		if (a < G_N_ELEMENTS(users))
		{
			actors[a].user_id = users[a];
			actors[a].role = VENTURE_USER_ROLE_EDITOR;
		}
		else
		{
			/* A workspace administrator, who reads everything. */
			actors[a].user_id = users[0];
			actors[a].role = VENTURE_USER_ROLE_ADMIN;
		}
	}

	for (a = 0; a < G_N_ELEMENTS(actors); a++)
		for (p = 0; p <= G_N_ELEMENTS(orgs); p++)
			for (t = 0; t < G_N_ELEMENTS(types); t++)
				for (w = 0; w < G_N_ELEMENTS(windows); w++)
				{
					g_autoptr(VentureAccessScope) scope = NULL;
					g_autoptr(GArray) fast = NULL;
					g_autoptr(GArray) slow = NULL;
					gint64 fast_total, slow_total;
					gulong handler;

					/* p == 0: no organization pinned; otherwise the pth one. */
					scope = (0 == p) ? venture_access_policy_enter(policy, &actors[a]) :
						venture_access_policy_enter_organization(policy, &actors[a], orgs[p - 1]);
					fast = listed_ids(db, types[t], windows[w][0], windows[w][1], &fast_total);
					handler = g_signal_connect(policy, "decide", G_CALLBACK(judged_rows), NULL);
					slow = listed_ids(db, types[t], windows[w][0], windows[w][1], &slow_total);
					g_signal_handler_disconnect(policy, handler);

					if (fast->len != slow->len || fast_total != slow_total ||
					    (fast->len > 0 && 0 != memcmp(fast->data, slow->data, fast->len * sizeof(gint64))))
						g_error("actor %u, pin %u, %s, limit %u offset %u: shortcut gave %u rows of %" G_GINT64_FORMAT
						        ", row by row %u of %" G_GINT64_FORMAT, a, p, g_type_name(types[t]),
						        windows[w][0], windows[w][1], fast->len, fast_total, slow->len, slow_total);
				}
}

/*
 * The row-by-row path stops at a full page. It used to build and judge
 * every row of the type before paging, so a five-row page of sixty rows
 * judged sixty. Breaks if it reads to the end again.
 */
static void
test_list_page_stops_early(void)
{
	g_autoptr(VentureConfig) config = venture_config_new();
	g_autoptr(VentureDatabase) db = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(VentureContext) context = NULL;
	g_autoptr(VentureEntity) user = NULL;
	g_autoptr(VentureAccessScope) scope = NULL;
	g_autoptr(GArray) ids = NULL;
	VentureAccessPolicy *policy;
	VentureAuthPrincipal actor;
	gint64 home, total;
	guint calls = 0;
	gulong handler;
	guint i;

	g_assert_true(venture_database_migrate(db, venture_entity_registry_get_default(), NULL));
	context = venture_context_new(config, db);
	policy = venture_database_get_access_policy(db);
	home = venture_context_get_default_organization_id(context);
	user = g_object_new(VENTURE_TYPE_USER, "username", "early", "active", TRUE, "role", VENTURE_USER_ROLE_EDITOR, NULL);
	g_assert_true(venture_database_save(db, user, NULL, NULL));
	paging_member(db, "early", venture_entity_get_id(user), home, VENTURE_ORGANIZATION_ROLE_EDITOR);
	for (i = 0; i < 60; i++)
	{
		g_autoptr(VentureEntity) company = g_object_new(VENTURE_TYPE_COMPANY, "name", "Early row",
			"organization-id", home, NULL);
		g_assert_true(venture_database_save(db, company, NULL, NULL));
	}

	memset(&actor, 0, sizeof actor);
	actor.authenticated = TRUE;
	actor.user_id = venture_entity_get_id(user);
	actor.role = VENTURE_USER_ROLE_EDITOR;
	scope = venture_access_policy_enter(policy, &actor);
	handler = g_signal_connect(policy, "decide", G_CALLBACK(judged_rows), &calls);
	{
		g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_COMPANY);
		g_autoptr(GPtrArray) rows = NULL;
		venture_query_add_order(query, "id", VENTURE_SORT_ASCENDING, NULL);
		venture_query_set_limit(query, 5);
		rows = venture_database_find(db, query, NULL);
		g_assert_cmpuint(rows->len, ==, 5);
	}
	g_assert_cmpuint(calls, ==, 5);
	calls = 0;
	ids = listed_ids(db, VENTURE_TYPE_COMPANY, 5, 0, &total);
	g_assert_cmpint(total, ==, 60);
	g_signal_handler_disconnect(policy, handler);
}

/* A "decide" handler that refuses every company up to the id in @data. */
static GError *
refuse_first(VentureAccessPolicy *policy, gpointer actor, const gchar *action, VentureEntity *entity, gpointer data)
{
	(void)policy;
	(void)actor;
	(void)action;
	if (!VENTURE_IS_COMPANY(entity) || venture_entity_get_id(entity) > *(gint64 *)data)
		return NULL;
	return g_error_new_literal(VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED, "Refused by the test");
}

/*
 * The row-by-row path asks the database for no more rows than the page
 * could need (VENTURE #936), and for more when the policy refused some.
 * Breaks if a page behind a long run of refused rows comes back short or
 * shifted, or if a full page still reads the table.
 */
static void
test_list_page_past_refused_rows(void)
{
	/* limit, offset, rows expected */
	static const guint windows[][3] = { { 5, 0, 5 }, { 5, 2, 5 }, { 80, 0, 80 }, { 5, 98, 2 }, { 5, 100, 0 }, { 0, 0, 100 } };
	g_autoptr(VentureConfig) config = venture_config_new();
	g_autoptr(VentureDatabase) db = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(VentureContext) context = NULL;
	g_autoptr(VentureEntity) user = NULL;
	g_autoptr(VentureAccessScope) scope = NULL;
	g_autoptr(GArray) made = g_array_new(FALSE, FALSE, sizeof(gint64));
	VentureAccessPolicy *policy;
	VentureAuthPrincipal actor;
	guint64 streamed;
	gint64 home, last_refused, none_refused = 0;
	gulong handler;
	guint i, j;

	g_assert_true(venture_database_migrate(db, venture_entity_registry_get_default(), NULL));
	context = venture_context_new(config, db);
	policy = venture_database_get_access_policy(db);
	home = venture_context_get_default_organization_id(context);
	user = g_object_new(VENTURE_TYPE_USER, "username", "refused", "active", TRUE, "role", VENTURE_USER_ROLE_EDITOR, NULL);
	g_assert_true(venture_database_save(db, user, NULL, NULL));
	paging_member(db, "refused", venture_entity_get_id(user), home, VENTURE_ORGANIZATION_ROLE_EDITOR);
	g_assert_true(venture_database_begin(db, NULL));
	for (i = 0; i < 400; i++)
	{
		g_autoptr(VentureEntity) company = g_object_new(VENTURE_TYPE_COMPANY, "name", "Refused row",
			"organization-id", home, NULL);
		gint64 id;
		g_assert_true(venture_database_save(db, company, NULL, NULL));
		id = venture_entity_get_id(company);
		g_array_append_val(made, id);
	}
	g_assert_true(venture_database_commit(db, NULL));

	memset(&actor, 0, sizeof actor);
	actor.authenticated = TRUE;
	actor.user_id = venture_entity_get_id(user);
	actor.role = VENTURE_USER_ROLE_EDITOR;
	scope = venture_access_policy_enter(policy, &actor);

	/* Three hundred refused, then a hundred that may be read. */
	last_refused = g_array_index(made, gint64, 299);
	handler = g_signal_connect(policy, "decide", G_CALLBACK(refuse_first), &last_refused);
	for (i = 0; i < G_N_ELEMENTS(windows); i++)
	{
		g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_COMPANY);
		g_autoptr(GPtrArray) rows = NULL;

		venture_query_add_order(query, "id", VENTURE_SORT_ASCENDING, NULL);
		venture_query_set_limit(query, windows[i][0]);
		venture_query_set_offset(query, windows[i][1]);
		rows = venture_database_find(db, query, NULL);
		g_assert_nonnull(rows);
		g_assert_cmpuint(rows->len, ==, windows[i][2]);
		for (j = 0; j < rows->len; j++)
			g_assert_cmpint(venture_entity_get_id(g_ptr_array_index(rows, j)), ==,
			                g_array_index(made, gint64, 300 + windows[i][1] + j));
	}
	g_signal_handler_disconnect(policy, handler);

	/* Nothing refused: a page of five hands over five rows. */
	handler = g_signal_connect(policy, "decide", G_CALLBACK(refuse_first), &none_refused);
	streamed = venture_database_get_streamed_row_count(db);
	{
		g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_COMPANY);
		g_autoptr(GPtrArray) rows = NULL;

		venture_query_add_order(query, "id", VENTURE_SORT_ASCENDING, NULL);
		venture_query_set_limit(query, 5);
		rows = venture_database_find(db, query, NULL);
		g_assert_cmpuint(rows->len, ==, 5);
	}
	g_assert_cmpuint(venture_database_get_streamed_row_count(db) - streamed, ==, 5);
	g_signal_handler_disconnect(policy, handler);
}

/* Runs one assistant tool and returns its answer, which must be an error
 * containing @expected. */
static void
assert_tool_error(VentureAiService *ai, VentureAuthPrincipal *actor, const gchar *name,
	const gchar *input, const gchar *expected)
{
	g_autoptr(AiToolUse) tool = ai_tool_use_new_from_json_string("missing", name, input);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *answer = venture_ai_service_execute_tool(ai, tool, actor, &error);

	g_assert_no_error(error);
	g_assert_nonnull(answer);
	g_assert_nonnull(strstr(answer, "\"error\""));
	if (NULL == strstr(answer, expected))
		g_error("%s %s answered %s, not \"%s\"", name, input, answer, expected);
}

/*
 * Approving a card applies it, so a record nobody may write by hand must
 * not reach one. The assistant kept a list of its own that lacked most of
 * them: a model talked into it could stage mail that never arrived, or a
 * delivery that never happened, for somebody to approve.
 */
static void
test_ai_stages_nothing_unwritable(void)
{
	static const gchar *const types[] = { "audit_entry", "mail_inbound", "webhook_delivery",
		"data_source_run", "external_posting", "alert_hit", "calendar_event", "form_version", "ledger_entry" };
	g_autoptr(VentureConfig) config = venture_config_new();
	g_autoptr(VentureDatabase) db = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(VentureContext) context = NULL;
	g_autoptr(VentureAiService) ai = NULL;
	g_autoptr(VentureEntity) user = NULL;
	g_autoptr(GPtrArray) pending = NULL;
	g_autoptr(GError) error = NULL;
	VentureAuthPrincipal actor;
	guint checked = 0;
	guint i;

	g_object_set(config, "ai-enabled", TRUE, "ai-provider", "ollama", NULL);
	g_assert_true(venture_database_migrate(db, venture_entity_registry_get_default(), &error));
	g_assert_no_error(error);
	context = venture_context_new(config, db);
	user = g_object_new(VENTURE_TYPE_USER, "username", "asker", "active", TRUE, "role", VENTURE_USER_ROLE_OWNER, NULL);
	g_assert_true(venture_database_save(db, user, NULL, &error));
	g_assert_no_error(error);
	ai = venture_ai_service_new(context, &error);
	g_assert_no_error(error);
	actor.authenticated = TRUE;
	actor.user_id = venture_entity_get_id(user);
	actor.token_id = 0;
	actor.role = VENTURE_USER_ROLE_OWNER;
	actor.name = (gchar *)"asker";

	for (i = 0; i < G_N_ELEMENTS(types); i++)
	{
		g_autofree gchar *create = g_strdup_printf("{\"type\":\"%s\",\"fields\":{}}", types[i]);
		g_autofree gchar *update = g_strdup_printf("{\"type\":\"%s\",\"id\":1,\"fields\":{}}", types[i]);

		/* A type whose module is off is refused for that; it proves nothing. */
		if (venture_entity_registry_lookup(venture_entity_registry_get_default(), types[i]) == G_TYPE_INVALID)
			continue;
		checked++;
		assert_tool_error(ai, &actor, "venture_create", create, "not available to the assistant");
		assert_tool_error(ai, &actor, "venture_update", update, "not available to the assistant");
		assert_tool_error(ai, &actor, "venture_delete", update, "not available to the assistant");
	}
	g_assert_cmpuint(checked, >=, 5);
	pending = venture_confirmation_store_list_pending(venture_context_get_confirmations(context));
	g_assert_cmpuint(pending->len, ==, 0);
}

/*
 * A model names records that do not exist and days that are not in the
 * calendar. venture_database_get() answers the first with NULL and no
 * error, and the date parser used to do the same for the second, so the
 * tool read the message of a NULL error and the server crashed.
 */
static void
test_ai_missing_record_is_an_answer(void)
{
	static const gchar *const desk[] = { "sla", "triage", "summarise", "draft", "worklog", "macro" };
	g_autoptr(VentureConfig) config = venture_config_new();
	g_autoptr(VentureDatabase) db = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(VentureContext) context = NULL;
	g_autoptr(VentureEntity) user = NULL;
	g_autoptr(VentureEntity) expense = NULL;
	g_autoptr(GError) error = NULL;
	VentureAuthPrincipal actor;
	gint mode;

	g_object_set(config, "ai-enabled", TRUE, "ai-provider", "ollama", NULL);
	g_assert_true(venture_database_migrate(db, venture_entity_registry_get_default(), &error));
	g_assert_no_error(error);
	context = venture_context_new(config, db);
	user = g_object_new(VENTURE_TYPE_USER, "username", "asker", "active", TRUE, "role", VENTURE_USER_ROLE_OWNER, NULL);
	g_assert_true(venture_database_save(db, user, NULL, &error));
	g_assert_no_error(error);
	expense = g_object_new(VENTURE_TYPE_EXPENSE, "description", "Paper",
		"organization-id", venture_context_get_default_organization_id(context), NULL);
	g_assert_true(venture_entity_set_field_from_string(expense, "amount", "5 USD", &error));
	g_assert_true(venture_entity_set_field_from_string(expense, "occurred-at", "2026-01-05", &error));
	g_assert_true(venture_database_save(db, expense, NULL, &error));
	g_assert_no_error(error);
	actor.authenticated = TRUE;
	actor.user_id = venture_entity_get_id(user);
	actor.token_id = 0;
	actor.role = VENTURE_USER_ROLE_OWNER;
	actor.name = (gchar *)"asker";

	for (mode = 0; mode < 2; mode++)
	{
		g_autoptr(VentureAiService) ai = NULL;
		g_autofree gchar *update = NULL;
		guint i;

		g_object_set(config, "ai-policy", 0 == mode ? VENTURE_AI_POLICY_CONFIRM_WRITES : VENTURE_AI_POLICY_AUTONOMOUS, NULL);
		ai = venture_ai_service_new(context, &error);
		g_assert_no_error(error);
		/* A macro cannot be staged, so only the last mode reads its ticket. */
		for (i = 0; i < G_N_ELEMENTS(desk) - (0 == mode ? 1 : 0); i++)
		{
			g_autofree gchar *input = g_strdup_printf("{\"action\":\"%s\",\"id\":987654,\"hours\":1.5,\"macro\":\"x\"}", desk[i]);
			assert_tool_error(ai, &actor, "venture_desk", input, "There is no ticket with id 987654");
		}
		assert_tool_error(ai, &actor, "venture_desk", "{\"action\":\"sprint\",\"id\":987654}", "There is no sprint with id 987654");
		assert_tool_error(ai, &actor, "venture_factory", "{\"action\":\"forecast\",\"id\":987654}", "There is no milestone with id 987654");
		assert_tool_error(ai, &actor, "venture_factory", "{\"action\":\"readiness\",\"id\":987654}", "There is no release with id 987654");
		assert_tool_error(ai, &actor, "venture_create",
			"{\"type\":\"expense\",\"values\":{\"description\":\"x\",\"amount\":\"5 USD\",\"occurred_at\":\"2026-02-30\"}}",
			"not a timestamp");
		update = g_strdup_printf("{\"type\":\"expense\",\"id\":%" G_GINT64_FORMAT ",\"values\":{\"occurred_at\":\"02/30/2026\"}}",
			venture_entity_get_id(expense));
		assert_tool_error(ai, &actor, "venture_update", update, "not a timestamp");
	}
}

/* venture_database_get_existing() always says why it returned nothing. */
static void
test_get_existing(void)
{
	g_autoptr(VentureDatabase) db = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(VentureEntity) company = g_object_new(VENTURE_TYPE_COMPANY, "name", "Here", NULL);
	g_autoptr(VentureEntity) found = NULL;
	g_autoptr(VentureEntity) absent = NULL;
	g_autoptr(GError) error = NULL;

	g_assert_true(venture_database_migrate(db, venture_entity_registry_get_default(), &error));
	g_assert_no_error(error);
	g_assert_true(venture_database_save(db, company, NULL, &error));
	g_assert_no_error(error);
	found = venture_database_get_existing(db, VENTURE_TYPE_COMPANY, venture_entity_get_id(company), &error);
	g_assert_no_error(error);
	g_assert_nonnull(found);
	absent = venture_database_get_existing(db, VENTURE_TYPE_COMPANY, 987654, &error);
	g_assert_null(absent);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND);
	g_assert_cmpstr(error->message, ==, "There is no company with id 987654");
	/* A caller that does not want the message may still pass NULL. */
	g_assert_null(venture_database_get_existing(db, VENTURE_TYPE_COMPANY, 987654, NULL));
}

int
main(int argc, char **argv)
{
	guint i;
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/orgaccess/records", test_records);
	g_test_add_func("/orgaccess/module", test_module);
	g_test_add_func("/orgaccess/upgrade", test_upgrade);
	g_test_add_func("/orgaccess/bootstrap", test_bootstrap);
	g_test_add_func("/orgaccess/token-scope", test_token_scope);
	g_test_add_func("/orgaccess/ai", test_ai_boundary);
	g_test_add_data_func("/orgaccess/role-matrix", NULL, test_role_matrix);
	g_test_add_data_func("/orgaccess/role-without-context", "standalone", test_role_matrix);
	g_test_add_func("/orgaccess/team-revocation", test_team_revocation);
	g_test_add_func("/orgaccess/bootstrap-rollback", test_bootstrap_rollback);
	g_test_add_func("/orgaccess/pagination-and-picker", test_pagination_and_picker);
	for (i = 0; i < G_N_ELEMENTS(protocol_cases); i++)
		g_test_add_data_func(protocol_cases[i].name, &protocol_cases[i], test_nested_protocol_scope);
	g_test_add_func("/orgaccess/watched-change-scope", test_watched_change_scope);
	g_test_add_func("/orgaccess/assignment-ownership", test_assignment_ownership);
	g_test_add_func("/orgaccess/crm-ai-scopes", test_crm_ai_scopes);
	g_test_add_func("/orgaccess/type-level-actions", test_type_level_actions);
	g_test_add_func("/orgaccess/list-cost-is-local", test_list_cost_is_local);
	g_test_add_func("/orgaccess/list-paging-matches-row-by-row", test_list_paging_matches_row_by_row);
	g_test_add_func("/orgaccess/list-page-stops-early", test_list_page_stops_early);
	g_test_add_func("/orgaccess/list-page-past-refused-rows", test_list_page_past_refused_rows);
	g_test_add_func("/orgaccess/household-account-privacy", test_household_account_privacy);
	g_test_add_func("/orgaccess/household-privacy-upgrade", test_household_privacy_upgrade);
	g_test_add_func("/orgaccess/ai-stages-nothing-unwritable", test_ai_stages_nothing_unwritable);
	g_test_add_func("/orgaccess/ai-missing-record", test_ai_missing_record_is_an_answer);
	g_test_add_func("/orgaccess/get-existing", test_get_existing);
	return g_test_run();
}
