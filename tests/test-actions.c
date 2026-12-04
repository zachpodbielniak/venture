/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <venture.h>
#include "venture-test-fiber.h"

/* Every surface must share the database's registry, rather than maintaining
 * its own declarations or a process-global action catalogue. */
static void
test_database_registry(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureDatabase) database = venture_database_new("sqlite://:memory:", &error);
	GParamSpec *property;
	g_assert_no_error(error);
	property = g_object_class_find_property(G_OBJECT_GET_CLASS(database), "action-registry");
	g_assert_nonnull(property);
	g_assert_true(g_type_is_a(G_PARAM_SPEC_VALUE_TYPE(property), G_TYPE_OBJECT));
}

static gboolean
allow(VentureAction *action, VentureEntity *entity, const VentureActor *actor, GError **error)
{
	return TRUE;
}

static VentureEntity *
invoke(VentureAction *action, VentureEntity *entity, GHashTable *params,
	const VentureActor *actor, GError **error)
{
	guint *calls = venture_action_get_data(action);
	(*calls)++;
	return g_object_ref(entity);
}

static GError *
veto(VentureActionRegistry *registry, VentureAction *action, VentureEntity *entity, gpointer data)
{
	return g_error_new_literal(VENTURE_ERROR, VENTURE_ERROR_CONFLICT, "held by reviewer");
}

static void
test_dispatch(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureDatabase) database = venture_database_new("sqlite://:memory:", &error);
	g_autoptr(VentureAction) action = g_object_new(VENTURE_TYPE_ACTION,
		"type-name", "organization", "name", "review", "label", "Review",
		"description", "Review this organization", "stageable", TRUE,
		"roles", VENTURE_USER_ROLE_EDITOR, NULL);
	g_autoptr(VentureEntity) entity = NULL;
	g_autoptr(GHashTable) params = g_hash_table_new(g_str_hash, g_str_equal);
	g_autoptr(GPtrArray) actions = NULL;
	g_autoptr(JsonNode) description = NULL;
	g_autoptr(VentureConfirmationStore) store = NULL;
	VentureConfirmation *confirmation;
	g_autofree gchar *confirmation_id = NULL;
	VentureActionRegistry *registry;
	guint calls = 0;
	gulong handler;
	g_assert_no_error(error);
	g_assert_true(venture_database_migrate(database, venture_entity_registry_get_default(), &error));
	g_assert_no_error(error);
	registry = venture_database_get_action_registry(database);
	g_assert_true(venture_action_registry_register(registry, action, allow, invoke, &calls, NULL, &error));
	g_assert_no_error(error);
	g_assert_true(venture_action_registry_lookup(registry, "organizations", "review") == action);
	actions = venture_action_registry_list_for_type(registry, "organization");
	g_assert_cmpuint(actions->len, ==, 1);
	description = venture_action_registry_describe(registry, "organization");
	g_assert_cmpuint(json_array_get_length(json_node_get_array(description)), ==, 1);
	g_assert_null(venture_action_registry_perform(registry, "organization", 1, "missing", params, NULL, VENTURE_USER_ROLE_OWNER, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND);
	g_clear_error(&error);
	g_assert_null(venture_action_registry_perform(registry, "organization", 1, "review", params, NULL, VENTURE_USER_ROLE_VIEWER, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED);
	g_clear_error(&error);
	handler = g_signal_connect(registry, "performing", G_CALLBACK(veto), NULL);
	g_assert_null(venture_action_registry_perform(registry, "organization", 1, "review", params, NULL, VENTURE_USER_ROLE_OWNER, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT);
	g_assert_cmpuint(calls, ==, 0);
	g_clear_error(&error);
	g_signal_handler_disconnect(registry, handler);
	entity = venture_action_registry_perform(registry, "organization", 1, "review", params, NULL, VENTURE_USER_ROLE_OWNER, &error);
	g_assert_no_error(error);
	g_assert_nonnull(entity);
	g_assert_cmpuint(calls, ==, 1);
	store = venture_confirmation_store_new(database, 3600, 10);
	confirmation = venture_confirmation_store_stage_action(store, action, entity, params, NULL,
		VENTURE_USER_ROLE_OWNER, "test", &error);
	g_assert_no_error(error);
	g_assert_nonnull(confirmation);
	g_assert_cmpuint(calls, ==, 1);
	confirmation_id = g_strdup(venture_confirmation_get_id(confirmation));
	handler = g_signal_connect(registry, "performing", G_CALLBACK(veto), NULL);
	g_assert_false(venture_confirmation_store_approve_as(store, confirmation_id, "reviewer", VENTURE_USER_ROLE_OWNER, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT);
	g_assert_cmpuint(calls, ==, 1);
	g_clear_error(&error);
	g_signal_handler_disconnect(registry, handler);
	g_assert_null(venture_confirmation_store_find(store, confirmation_id));
}

/* --- A staged action that waits is applied once (VENTURE #98) ---------- */

typedef struct
{
	guint		 calls;
	GPtrArray	*waiting;	/* GTask: each invocation's provider call */
} SlowReview;

/* Stands in for an action that calls a provider: it yields its fiber until
 * the test answers the call, as an OCR step or a Stripe action does. */
static VentureEntity *
slow_invoke(VentureAction *action, VentureEntity *entity, GHashTable *params,
	const VentureActor *actor, GError **error)
{
	SlowReview *slow = venture_action_get_data(action);
	VentureFiberWait *wait;
	g_autoptr(GAsyncResult) result = NULL;
	GTask *task;

	(void)params; (void)actor;
	slow->calls++;
	wait = venture_fiber_wait_begin(NULL);
	task = g_task_new(NULL, NULL, venture_fiber_wait_ready, wait);
	g_ptr_array_add(slow->waiting, task);
	result = venture_fiber_wait_end(wait);
	if (!g_task_propagate_boolean(G_TASK(result), error))
		return NULL;
	return g_object_ref(entity);
}

typedef struct
{
	VentureConfirmationStore	*store;
	const gchar			*id;
	gboolean			 decided;
	gboolean			 ok;
	GError				*error;
} Approval;

static void
approval_run(gpointer data)
{
	Approval *approval = data;

	approval->ok = venture_confirmation_store_approve_as(approval->store,
		approval->id, "reviewer", VENTURE_USER_ROLE_OWNER, &approval->error);
}

static void
approval_done(gpointer data)
{
	((Approval *)data)->decided = TRUE;
}

/* Starts an approval on a fiber of its own, as a request would run it. */
static void
approval_start(Approval *approval)
{
	VentureFiber *fiber;

	venture_fiber_init();
	fiber = venture_fiber_new(approval_run, approval_done, NULL, approval);
	g_assert_nonnull(fiber);
	venture_fiber_wake(fiber);
}

/*
 * Breaks if an approval does not claim its change before the action
 * waits. Since every request answers on a fiber, the wait yields, and a
 * second approval of the same id -- another request, the API -- ran while
 * the first one waited: it found the change still pending and applied it
 * again. The second approval must be refused and the action run once.
 */
static void
test_waiting_action_applied_once(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureDatabase) database = venture_database_new("sqlite://:memory:", &error);
	g_autoptr(VentureAction) action = g_object_new(VENTURE_TYPE_ACTION,
		"type-name", "organization", "name", "slow_review", "label", "Slow review",
		"description", "Review that asks a provider", "stageable", TRUE,
		"service-transaction", TRUE, "roles", VENTURE_USER_ROLE_EDITOR, NULL);
	g_autoptr(VentureEntity) entity = NULL;
	g_autoptr(GHashTable) params = g_hash_table_new(g_str_hash, g_str_equal);
	g_autoptr(VentureConfirmationStore) store = NULL;
	g_autoptr(GPtrArray) waiting = g_ptr_array_new_with_free_func(g_object_unref);
	g_autofree gchar *id = NULL;
	VentureConfirmation *confirmation;
	SlowReview slow;
	Approval first;
	Approval second;
	guint i;

	g_assert_no_error(error);
	g_assert_true(venture_database_migrate(database, venture_entity_registry_get_default(), &error));
	g_assert_no_error(error);
	slow.calls = 0;
	slow.waiting = waiting;
	g_assert_true(venture_action_registry_register(venture_database_get_action_registry(database),
		action, allow, slow_invoke, &slow, NULL, &error));
	g_assert_no_error(error);
	entity = venture_database_get(database, VENTURE_TYPE_ORGANIZATION, 1, &error);
	g_assert_no_error(error);
	g_assert_nonnull(entity);
	store = venture_confirmation_store_new(database, 3600, 10);
	confirmation = venture_confirmation_store_stage_action(store, action, entity, params, NULL,
		VENTURE_USER_ROLE_OWNER, "test", &error);
	g_assert_no_error(error);
	g_assert_nonnull(confirmation);
	id = g_strdup(venture_confirmation_get_id(confirmation));

	/* The first approval reaches the provider and waits there. */
	memset(&first, 0, sizeof first);
	first.store = store;
	first.id = id;
	approval_start(&first);
	while (0 == slow.calls && !first.decided)
		g_main_context_iteration(NULL, TRUE);
	g_assert_false(first.decided);
	g_assert_cmpuint(slow.calls, ==, 1);

	/* A second approval of the same change while the first one waits. */
	memset(&second, 0, sizeof second);
	second.store = store;
	second.id = id;
	approval_start(&second);
	while (!second.decided && slow.calls < 2)
		g_main_context_iteration(NULL, TRUE);
	g_test_message("second approval: decided %d, action calls %u", second.decided, slow.calls);
	g_assert_cmpuint(slow.calls, ==, 1);
	g_assert_true(second.decided);
	g_assert_false(second.ok);
	g_assert_error(second.error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT);
	g_clear_error(&second.error);
	g_assert_nonnull(venture_confirmation_store_find(store, id));

	/* The provider answers; the first approval applies it, once. */
	for (i = 0; i < waiting->len; i++)
		g_task_return_boolean(g_ptr_array_index(waiting, i), TRUE);
	while (!first.decided)
		g_main_context_iteration(NULL, TRUE);
	g_assert_no_error(first.error);
	g_assert_true(first.ok);
	g_assert_cmpuint(slow.calls, ==, 1);
	g_assert_null(venture_confirmation_store_find(store, id));
	g_assert_false(venture_confirmation_store_approve_as(store, id, "reviewer", VENTURE_USER_ROLE_OWNER, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND);
}

static void
test_parameter_contract(void)
{
	g_autoptr(GPtrArray) specs = g_ptr_array_new_with_free_func((GDestroyNotify)venture_field_spec_free);
	g_autoptr(GPtrArray) exposed = NULL;
	g_autoptr(VentureAction) action = NULL;
	g_autoptr(GHashTable) values = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)json_node_unref);
	g_autoptr(GError) error = NULL;
	VentureFieldSpec *choice = venture_field_spec_new("decision", "Decision", VENTURE_FIELD_KIND_ENUM);
	JsonNode *value = json_node_new(JSON_NODE_VALUE);
	choice->required = TRUE;
	choice->choices = g_strsplit("yes,no", ",", -1);
	g_ptr_array_add(specs, choice);
	action = g_object_new(VENTURE_TYPE_ACTION, "type-name", "organization", "name", "decide",
		"label", "Decide", "description", "Record a decision", "parameters", specs, NULL);
	json_node_set_string(value, "invented");
	g_hash_table_insert(values, g_strdup("decision"), value);
	g_assert_false(venture_action_validate_parameters(action, values, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
	g_clear_error(&error);
	g_object_get(action, "parameters", &exposed, NULL);
	g_ptr_array_set_size(exposed, 0);
	g_hash_table_remove_all(values);
	g_assert_false(venture_action_validate_parameters(action, values, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
}

static void
test_parameter_registration(void)
{
	g_autoptr(VentureDatabase) db = venture_database_new("sqlite://:memory:", NULL);
	g_autoptr(GPtrArray) specs = g_ptr_array_new_with_free_func((GDestroyNotify)venture_field_spec_free);
	g_autoptr(VentureAction) action = NULL;
	g_autoptr(GError) error = NULL;
	guint calls = 0;
	g_ptr_array_add(specs, venture_field_spec_new("id", "Identity", VENTURE_FIELD_KIND_INTEGER));
	action = g_object_new(VENTURE_TYPE_ACTION, "type-name", "organization", "name", "bad",
		"label", "Bad", "description", "Cannot override the target ID", "parameters", specs, NULL);
	g_assert_false(venture_action_registry_register(venture_database_get_action_registry(db), action,
		allow, invoke, &calls, NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT);
}

/* The approval card and the eventual invocation must retain the same input,
 * even if a caller reuses its nested JSON object after staging. */
static void
test_confirmation_snapshot(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureDatabase) db = venture_database_new("sqlite://:memory:", &error);
	g_autoptr(GPtrArray) specs = g_ptr_array_new_with_free_func((GDestroyNotify)venture_field_spec_free);
	g_autoptr(VentureAction) action = NULL;
	g_autoptr(VentureEntity) entity = NULL;
	g_autoptr(VentureConfirmationStore) store = NULL;
	g_autoptr(JsonNode) input = venture_json_parse("{\"payload\":{\"amount\":10}}", &error);
	g_autoptr(GHashTable) params = venture_action_parameters_from_json(input, &error);
	g_autoptr(JsonNode) view = NULL;
	VentureConfirmation *confirmation;
	JsonObject *payload;
	JsonObject *diff;
	guint calls = 0;
	g_assert_no_error(error);
	g_assert_true(venture_database_migrate(db, venture_entity_registry_get_default(), &error));
	g_ptr_array_add(specs, venture_field_spec_new("payload", "Payload", VENTURE_FIELD_KIND_JSON));
	action = g_object_new(VENTURE_TYPE_ACTION, "type-name", "organization", "name", "snapshot",
		"label", "Snapshot", "description", "Retain proposed parameters", "parameters", specs,
		"stageable", TRUE, NULL);
	g_assert_true(venture_action_registry_register(venture_database_get_action_registry(db), action,
		allow, invoke, &calls, NULL, &error));
	entity = venture_database_get(db, VENTURE_TYPE_ORGANIZATION, 1, &error);
	store = venture_confirmation_store_new(db, 3600, 10);
	confirmation = venture_confirmation_store_stage_action(store, action, entity, params, NULL,
		VENTURE_USER_ROLE_OWNER, "test", &error);
	g_assert_no_error(error);
	g_assert_nonnull(confirmation);
	payload = json_node_get_object(g_hash_table_lookup(params, "payload"));
	json_object_set_int_member(payload, "amount", 999);
	view = venture_confirmation_to_json(confirmation);
	diff = json_object_get_object_member(json_node_get_object(view), "diff");
	g_assert_cmpint(json_object_get_int_member(json_object_get_object_member(diff, "payload"), "amount"), ==, 10);
}

/* The same generic action may prepare drafts or post them. Service-owned
 * transactions keep that policy identical to direct API calls. */
static void
test_batch_posting_boundary(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureDatabase) db = venture_database_new("sqlite://:memory:", &error);
	g_autoptr(VentureConfig) config = venture_config_new();
	g_autoptr(VentureContext) context = NULL;
	g_autoptr(VentureCompany) company = venture_company_new();
	g_autoptr(VentureAccountingApprovalRule) rule = venture_accounting_approval_rule_new();
	g_autoptr(VentureEntity) result = NULL;
	g_autoptr(VentureQuery) approvals = venture_query_new(VENTURE_TYPE_ACCOUNTING_APPROVAL);
	g_autoptr(VentureQuery) invoices = venture_query_new(VENTURE_TYPE_INVOICE);
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(JsonNode) body = json_node_new(JSON_NODE_OBJECT);
	g_autofree gchar *draft = NULL;
	g_autofree gchar *posted = NULL;
	JsonObject *object = json_object_new();
	VentureActor alice, bob;
	gint64 org;
	g_assert_no_error(error);
	g_assert_true(venture_database_migrate(db, venture_entity_registry_get_default(), &error));
	g_assert_no_error(error);
	context = venture_context_new(config, db);
	org = venture_context_get_default_organization_id(context);
	g_object_set(company, "name", "Batch customer", "organization-id", org, NULL);
	g_assert_true(venture_database_save(db, VENTURE_ENTITY(company), NULL, &error));
	g_object_set(rule, "organization-id", org, "action", "post", "require-second-actor", TRUE, NULL);
	g_assert_true(venture_database_save(db, VENTURE_ENTITY(rule), NULL, &error));
	g_assert_no_error(error);
	alice.kind = VENTURE_ACTOR_KIND_USER; alice.name = "alice";
	alice.prompt = NULL; alice.request_id = NULL; alice.approved_by = NULL;
	bob.kind = VENTURE_ACTOR_KIND_USER; bob.name = "bob";
	bob.prompt = NULL; bob.request_id = NULL; bob.approved_by = NULL;
	draft = g_strdup_printf("[{\"number\":\"ACTION-DRAFT\",\"company_id\":%" G_GINT64_FORMAT ",\"issued_at\":\"2026-08-10\",\"lines\":[{\"description\":\"Work\",\"quantity\":1,\"unit_price\":\"10 USD\"}]}]", venture_entity_get_id(VENTURE_ENTITY(company)));
	posted = g_strdup_printf("[{\"number\":\"ACTION-POST\",\"company_id\":%" G_GINT64_FORMAT ",\"issued_at\":\"2026-08-10\",\"lines\":[{\"description\":\"Work\",\"quantity\":1,\"unit_price\":\"10 USD\"}]}]", venture_entity_get_id(VENTURE_ENTITY(company)));
	json_node_take_object(body, object);
	json_object_set_string_member(object, "payload", draft);
	json_object_set_string_member(object, "format", "json");
	json_object_set_boolean_member(object, "post", FALSE);
	params = venture_action_parameters_from_json(body, &error);
	g_assert_no_error(error);
	result = venture_action_registry_perform(venture_database_get_action_registry(db), "invoice", 0,
		"batch_create", params, &alice, VENTURE_USER_ROLE_OWNER, &error);
	g_assert_no_error(error); g_assert_nonnull(result);
	g_assert_cmpint(venture_database_count(db, invoices, &error), ==, 1);
	g_assert_no_error(error);
	g_assert_cmpint(venture_database_count(db, approvals, &error), ==, 0);
	g_assert_no_error(error);
	g_clear_object(&result); g_clear_pointer(&params, g_hash_table_unref);
	json_object_set_string_member(object, "payload", posted);
	json_object_set_boolean_member(object, "post", TRUE);
	params = venture_action_parameters_from_json(body, &error);
	g_assert_no_error(error);
	result = venture_action_registry_perform(venture_database_get_action_registry(db), "invoice", 0,
		"batch_create", params, &alice, VENTURE_USER_ROLE_OWNER, &error);
	g_assert_null(result); g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED);
	g_clear_error(&error);
	g_assert_cmpint(venture_database_count(db, approvals, &error), ==, 1);
	g_assert_no_error(error);
	result = venture_action_registry_perform(venture_database_get_action_registry(db), "invoice", 0,
		"batch_create", params, &bob, VENTURE_USER_ROLE_OWNER, &error);
	g_assert_no_error(error); g_assert_nonnull(result);
	g_assert_cmpint(venture_database_count(db, invoices, &error), ==, 2);
	g_assert_no_error(error);
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	venture_entity_registry_register_builtins(venture_entity_registry_get_default());
	g_test_add_func("/actions/database-registry", test_database_registry);
	g_test_add_func("/actions/dispatch-role-veto", test_dispatch);
	g_test_add_func("/actions/parameter-contract", test_parameter_contract);
	g_test_add_func("/actions/parameter-registration", test_parameter_registration);
	g_test_add_func("/actions/confirmation-snapshot", test_confirmation_snapshot);
	g_test_add_func("/actions/waiting-action-applied-once", test_waiting_action_applied_once);
	g_test_add_func("/actions/batch-posting-boundary", test_batch_posting_boundary);
	return g_test_run();
}
