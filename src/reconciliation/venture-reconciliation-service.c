/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "venture.h"
#include "venture-reconciliation-private.h"

struct _VentureReconciliationService { GObject parent_instance; GWeakRef context; };
G_DEFINE_FINAL_TYPE(VentureReconciliationService, venture_reconciliation_service, G_TYPE_OBJECT)
static void
service_get(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
	if (id == 1) g_value_take_object(value, g_weak_ref_get(&VENTURE_RECONCILIATION_SERVICE(object)->context));
	else G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
}
static void
service_set(GObject *object, guint id, const GValue *value, GParamSpec *pspec)
{
	if (id == 1) g_weak_ref_set(&VENTURE_RECONCILIATION_SERVICE(object)->context, g_value_get_object(value));
	else G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
}
static void
service_free(GObject *object)
{
	g_weak_ref_clear(&VENTURE_RECONCILIATION_SERVICE(object)->context);
	G_OBJECT_CLASS(venture_reconciliation_service_parent_class)->finalize(object);
}
static void
venture_reconciliation_service_class_init(VentureReconciliationServiceClass *klass)
{
	GObjectClass *oc = G_OBJECT_CLASS(klass);
	oc->get_property = service_get; oc->set_property = service_set; oc->finalize = service_free;
	g_object_class_install_property(oc, 1, g_param_spec_object("context", "Context", "Owner (weak reference)",
		VENTURE_TYPE_CONTEXT, G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS));
}
static void venture_reconciliation_service_init(VentureReconciliationService *self) { g_weak_ref_init(&self->context, NULL); }
VentureReconciliationService *venture_reconciliation_service_new(VentureContext *context)
{ return g_object_new(VENTURE_TYPE_RECONCILIATION_SERVICE, "context", context, NULL); }

/* Without banking, plugin field metadata supplies a useful candidate seam. */
static GPtrArray *
collect_candidates(VentureContext *context, VentureEntity *transaction, GError **error)
{
	VentureDatabase *db = venture_context_get_database(context);
	g_autoptr(GPtrArray) result = g_ptr_array_new_with_free_func(g_object_unref);
	g_autofree GType *types = NULL;
	guint n, i, j;
	if (VENTURE_IS_BANK_TRANSACTION(transaction))
		return venture_bank_transaction_candidates(db, transaction, error);
	types = venture_entity_registry_list_types(venture_context_get_entity_registry(context), &n);
	for (i = 0; i < n; i++)
	{
		g_autoptr(VentureEntity) prototype = g_object_new(types[i], NULL);
		g_autoptr(GPtrArray) specs = venture_entity_get_field_specs(prototype);
		g_autoptr(VentureQuery) query = NULL;
		g_autoptr(GPtrArray) rows = NULL;
		gboolean amount = FALSE, date = FALSE;
		for (j = 0; j < specs->len; j++)
		{
			VentureFieldSpec *spec = g_ptr_array_index(specs, j);
			if (venture_field_spec_get_flags(spec) & VENTURE_COLUMN_FLAG_SENSITIVE) continue;
			if (g_str_equal(venture_field_spec_get_name(spec), "amount") && venture_field_spec_get_kind(spec) == VENTURE_FIELD_KIND_MONEY) amount = TRUE;
			if (g_str_equal(venture_field_spec_get_name(spec), "date") && venture_field_spec_get_kind(spec) == VENTURE_FIELD_KIND_DATE) date = TRUE;
		}
		if (!amount || !date) continue;
		query = venture_query_new(types[i]);
		venture_query_add_filter_int(query, "organization-id", VENTURE_FILTER_OP_EQ, venture_entity_get_organization_id(transaction), NULL);
		venture_query_add_order(query, "id", VENTURE_SORT_ASCENDING, NULL);
		venture_query_set_limit(query, 200);
		rows = venture_database_find(db, query, error);
		if (rows == NULL) return NULL;
		for (j = 0; j < rows->len; j++)
		{
			VentureEntity *candidate = g_ptr_array_index(rows, j);
			if (G_OBJECT_TYPE(candidate) == G_OBJECT_TYPE(transaction) && venture_entity_get_id(candidate) == venture_entity_get_id(transaction)) continue;
			g_ptr_array_add(result, g_object_ref(candidate));
		}
	}
	return g_steal_pointer(&result);
}
static gboolean
match_allowed(VentureAction *action, VentureEntity *transaction, const VentureActor *actor, GError **error)
{
	g_autofree gchar *state = NULL;
	(void)action;
	(void)actor;
	g_object_get(transaction, "state", &state, NULL);
	if (g_strcmp0(state, "unmatched") == 0) return TRUE;
	g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT, "Matching requires an unmatched bank transaction");
	return FALSE;
}

static VentureEntity *
match_invoke(VentureAction *action, VentureEntity *transaction, GHashTable *params,
	const VentureActor *actor, GError **error)
{
	g_autoptr(JsonObject) args = json_object_new();
	JsonNode *parts = g_hash_table_lookup(params, "parts");
	if (parts != NULL) json_object_set_member(args, "parts", json_node_copy(parts));
	/* Only the bank service may create match evidence and update its line. */
	return venture_bank_match_service_execute(venture_action_get_data(action), "match",
		venture_entity_get_id(transaction), args, actor, error);
}

static VentureAction *
match_action(VentureDatabase *db, GError **error)
{
	VentureActionRegistry *registry = venture_database_get_action_registry(db);
	VentureAction *existing = venture_action_registry_lookup(registry, "bank_transaction", "match");
	g_autoptr(VentureAction) action = NULL;
	g_autoptr(GPtrArray) parameters = g_ptr_array_new_with_free_func((GDestroyNotify)venture_field_spec_free);
	VentureFieldSpec *parts;
	if (existing != NULL) return existing;
	parts = venture_field_spec_new("parts", "Matching documents", VENTURE_FIELD_KIND_JSON);
	parts->required = TRUE;
	g_ptr_array_add(parameters, parts);
	action = g_object_new(VENTURE_TYPE_ACTION, "data-class", VENTURE_DATA_CLASS_TENANT, "type-name", "bank_transaction", "name", "match",
		"label", "Match", "description", "Match cash documents through the banking service",
		"parameters", parameters, "stageable", TRUE, "roles", VENTURE_USER_ROLE_EDITOR, NULL);
	if (!venture_action_registry_register(registry, action, match_allowed, match_invoke,
		g_object_ref(venture_database_get_bank_match_service(db)), g_object_unref, error)) return NULL;
	return venture_action_registry_lookup(registry, "bank_transaction", "match");
}
JsonNode *
venture_reconciliation_service_suggest(VentureReconciliationService *self, const gchar *type,
	gint64 id, const gchar *matcher, gint threshold, const VentureActor *actor, const gchar *via, GError **error)
{
	g_autoptr(VentureContext) context = g_weak_ref_get(&self->context);
	g_autoptr(VentureEntity) transaction = NULL;
	g_autoptr(GPtrArray) candidates = NULL;
	g_autoptr(GPtrArray) suggestions = NULL;
	g_autoptr(VentureReconciliationRegistry) selected = NULL;
	g_autoptr(JsonBuilder) builder = json_builder_new();
	VentureReconciliationRegistry *registry;
	VentureDatabase *db;
	GType record_type;
	VentureAction *action = NULL;
	guint i;
	if (context == NULL || !venture_context_module_enabled(context, "reconciliation"))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND, "The reconciliation module is disabled"); return NULL;
	}
	if (type == NULL || id <= 0 || threshold < 0 || threshold > 100)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT, "A type, positive ID and threshold from 0 through 100 are required"); return NULL;
	}
	db = venture_context_get_database(context);
	record_type = venture_entity_registry_lookup(venture_context_get_entity_registry(context), type);
	if (record_type == G_TYPE_INVALID)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND, "Unknown reconciliation transaction type"); return NULL;
	}
	transaction = venture_database_get(db, record_type, id, error);
	if (transaction == NULL || venture_entity_is_deleted(transaction))
	{
		if (error == NULL || *error == NULL)
			g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND, "The reconciliation transaction does not exist or was deleted");
		return NULL;
	}
	candidates = collect_candidates(context, transaction, error);
	if (candidates == NULL) return NULL;
	registry = venture_context_get_reconciliation_registry(context);
	if (matcher != NULL)
	{
		VentureReconciliationMatcher *implementation = venture_reconciliation_registry_lookup(registry, matcher);
		if (implementation == NULL)
		{
			g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND, "Unknown reconciliation matcher: %s", matcher); return NULL;
		}
		selected = venture_reconciliation_registry_new();
		venture_reconciliation_registry_add(selected, g_object_ref(implementation));
		registry = selected;
	}
	suggestions = venture_reconciliation_registry_suggest_all(registry, db, transaction, candidates, NULL, error);
	if (suggestions == NULL) return NULL;
	if (VENTURE_IS_BANK_TRANSACTION(transaction) && venture_context_module_enabled(context, "banking"))
	{
		action = match_action(db, error);
		if (action == NULL) return NULL;
	}
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "suggestions");
	json_builder_begin_array(builder);
	for (i = 0; i < suggestions->len; i++)
	{
		g_autoptr(VentureEntity) candidate = NULL;
		g_autofree gchar *why = NULL;
		gint confidence, kind;
		g_object_get(g_ptr_array_index(suggestions, i), "candidate", &candidate, "confidence", &confidence, "rationale", &why, "kind", &kind, NULL);
		json_builder_begin_object(builder);
		json_builder_set_member_name(builder, "type"); json_builder_add_string_value(builder, venture_entity_get_entity_name(candidate));
		json_builder_set_member_name(builder, "id"); json_builder_add_int_value(builder, venture_entity_get_id(candidate));
		json_builder_set_member_name(builder, "confidence"); json_builder_add_int_value(builder, confidence);
		json_builder_set_member_name(builder, "rationale"); json_builder_add_string_value(builder, why != NULL ? why : "");
		json_builder_set_member_name(builder, "kind"); json_builder_add_string_value(builder, kind == VENTURE_MATCH_EXACT ? "exact" : kind == VENTURE_MATCH_PARTIAL ? "partial" : "none");
		if (action != NULL && confidence > threshold && kind != VENTURE_MATCH_NONE)
		{
			g_autoptr(VentureMoney) amount = venture_reconciliation_dup_field(transaction, "amount", VENTURE_TYPE_MONEY);
			g_autoptr(JsonNode) proposal = json_node_new(JSON_NODE_OBJECT);
			g_autoptr(GHashTable) parameters = NULL;
			g_autofree gchar *text = NULL;
			JsonObject *args = json_object_new();
			JsonArray *parts = json_array_new();
			JsonObject *part = json_object_new();
			VentureConfirmation *confirmation;
			json_node_take_object(proposal, args);
			json_object_set_array_member(args, "parts", parts);
			json_array_add_object_element(parts, part);
			if (amount == NULL)
			{
				g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION, "A transaction amount is required to stage a match"); return NULL;
			}
			text = venture_money_to_string(amount);
			json_object_set_string_member(part, "type", venture_entity_get_entity_name(candidate));
			json_object_set_int_member(part, "id", venture_entity_get_id(candidate));
			json_object_set_string_member(part, "amount", text);
			parameters = venture_action_parameters_from_json(proposal, error);
			if (parameters == NULL) return NULL;
			confirmation = venture_confirmation_store_stage_action(venture_context_get_confirmations(context), action,
				transaction, parameters, actor, VENTURE_USER_ROLE_EDITOR, via, error);
			if (confirmation == NULL) return NULL;
			json_builder_set_member_name(builder, "confirmation");
			json_builder_add_value(builder, venture_confirmation_to_json(confirmation));
		}
		json_builder_end_object(builder);
	}
	json_builder_end_array(builder);
	json_builder_set_member_name(builder, "note");
	json_builder_add_string_value(builder, action == NULL ? "Suggestions only: no banking action applies to this source. Nothing applied." : "Matches above the threshold await confirmation. Nothing applied.");
	json_builder_end_object(builder);
	return json_builder_get_root(builder);
}

JsonNode *
venture_reconciliation_service_request(VentureReconciliationService *self, JsonObject *input,
	const VentureActor *actor, const gchar *via, GError **error)
{
	const gchar *names[] = { "type", "id", "matcher", "threshold" };
	GType types[] = { G_TYPE_STRING, G_TYPE_INT64, G_TYPE_STRING, G_TYPE_INT64 };
	guint i;
	gint64 threshold = 80;
	for (i = 0; i < G_N_ELEMENTS(names); i++)
	{
		JsonNode *node = json_object_get_member(input, names[i]);
		if (node == NULL && i >= 2) continue;
		if (node == NULL || !JSON_NODE_HOLDS_VALUE(node) || json_node_get_value_type(node) != types[i])
		{
			g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT, "Invalid reconciliation %s", names[i]); return NULL;
		}
	}
	if (json_object_has_member(input, "threshold")) threshold = json_object_get_int_member(input, "threshold");
	if (threshold < 0 || threshold > 100)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT, "Threshold must be between 0 and 100"); return NULL;
	}
	return venture_reconciliation_service_suggest(self, json_object_get_string_member(input, "type"),
		json_object_get_int_member(input, "id"), venture_json_object_get_string(input, "matcher", NULL),
		(gint)threshold, actor, via, error);
}

/* --- The automatic sweep (VENTURE #664) ------------------------------------- */

/* One entry of the sweep's answer. */
static void
auto_entry(JsonBuilder *builder, VentureEntity *transaction, VentureEntity *candidate, gint confidence,
	const gchar *why)
{
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "transaction_id");
	json_builder_add_int_value(builder, venture_entity_get_id(transaction));
	json_builder_set_member_name(builder, "type");
	json_builder_add_string_value(builder, venture_entity_get_entity_name(candidate));
	json_builder_set_member_name(builder, "id");
	json_builder_add_int_value(builder, venture_entity_get_id(candidate));
	json_builder_set_member_name(builder, "confidence");
	json_builder_add_int_value(builder, confidence);
	json_builder_set_member_name(builder, "rationale");
	json_builder_add_string_value(builder, NULL != why ? why : "");
	json_builder_end_object(builder);
}

/* Matches one bank line, or puts it on the check list, or passes over it. */
static gboolean
sweep_line(VentureContext *context, VentureEntity *transaction, gint auto_threshold, gint review_threshold,
	gboolean dry_run, const VentureActor *automatic, JsonBuilder *applied, JsonBuilder *check, guint *skipped,
	GError **error)
{
	VentureReconciliationRegistry *registry = venture_context_get_reconciliation_registry(context);
	VentureDatabase *db = venture_context_get_database(context);
	g_autoptr(GPtrArray) candidates = NULL;
	g_autoptr(GPtrArray) suggestions = NULL;
	g_autoptr(VentureEntity) top = NULL;
	g_autofree gchar *why = NULL;
	gint confidence = 0, kind = VENTURE_MATCH_NONE, runner_up = -1;

	candidates = collect_candidates(context, transaction, error);
	if (NULL == candidates)
		return FALSE;
	suggestions = venture_reconciliation_registry_suggest_all(registry, db, transaction, candidates, NULL, error);
	if (NULL == suggestions)
		return FALSE;
	if (0 == suggestions->len)
	{
		(*skipped)++;
		return TRUE;
	}
	g_object_get(g_ptr_array_index(suggestions, 0), "candidate", &top, "confidence", &confidence,
		"rationale", &why, "kind", &kind, NULL);
	if (suggestions->len > 1)
		g_object_get(g_ptr_array_index(suggestions, 1), "confidence", &runner_up, NULL);

	/* Applied on its own only above the high band, and only when it
	 * is the one clear answer: a tie with another record is a
	 * question for a person. */
	if (auto_threshold > 0 && confidence >= auto_threshold && kind != VENTURE_MATCH_NONE &&
	    runner_up < confidence)
	{
		if (!dry_run)
		{
			g_autoptr(JsonObject) args = json_object_new();
			g_autoptr(VentureEntity) result = NULL;
			JsonArray *parts = json_array_new();
			JsonObject *part = json_object_new();

			json_object_set_string_member(part, "type", venture_entity_get_entity_name(top));
			json_object_set_int_member(part, "id", venture_entity_get_id(top));
			json_array_add_object_element(parts, part);
			json_object_set_array_member(args, "parts", parts);
			result = venture_bank_match_service_execute(venture_database_get_bank_match_service(db), "match",
				venture_entity_get_id(transaction), args, automatic, error);
			if (NULL == result)
				return FALSE;
		}
		auto_entry(applied, transaction, top, confidence, why);
	}
	else if (confidence >= review_threshold && kind != VENTURE_MATCH_NONE)
		auto_entry(check, transaction, top, confidence, why);
	else
		(*skipped)++;
	return TRUE;
}

JsonNode *
venture_reconciliation_service_auto(VentureReconciliationService *self, gint64 organization_id,
	gint auto_threshold, gint review_threshold, guint limit, gboolean dry_run, const VentureActor *actor,
	GError **error)
{
	g_autoptr(VentureContext) context = g_weak_ref_get(&self->context);
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GPtrArray) lines = NULL;
	g_autoptr(JsonBuilder) applied = json_builder_new();
	g_autoptr(JsonBuilder) check = json_builder_new();
	g_autoptr(JsonBuilder) failed = json_builder_new();
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autoptr(JsonNode) applied_node = NULL;
	g_autoptr(JsonNode) check_node = NULL;
	g_autoptr(JsonNode) failed_node = NULL;
	g_autoptr(GError) first = NULL;
	g_autofree gchar *who = NULL;
	VentureDatabase *db;
	VentureActor automatic;
	guint i;
	guint skipped = 0, failures = 0;

	if (context == NULL || !venture_context_module_enabled(context, "reconciliation") ||
	    !venture_context_module_enabled(context, "banking"))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND,
			"Automatic matching needs the reconciliation and banking modules");
		return NULL;
	}
	if (organization_id <= 0 || auto_threshold < 0 || auto_threshold > 100 || review_threshold < 0 ||
	    review_threshold > 100)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
			"An organization and thresholds from 0 through 100 are required");
		return NULL;
	}
	db = venture_context_get_database(context);

	/* A match applied on its own is the automation's, with the person who
	 * ran the sweep beside it: "nothing is ever recorded as system
	 * without a person behind it" (#659). */
	automatic.kind = VENTURE_ACTOR_KIND_AUTOMATION;
	automatic.name = "matched automatically";
	automatic.prompt = NULL;
	automatic.request_id = (NULL != actor) ? actor->request_id : NULL;
	automatic.approved_by = (NULL != actor) ? actor->name : NULL;

	query = venture_query_new(VENTURE_TYPE_BANK_TRANSACTION);
	venture_query_set_organization(query, organization_id);
	venture_query_add_filter_string(query, "state", VENTURE_FILTER_OP_EQ, "unmatched", NULL);
	venture_query_add_order(query, "id", VENTURE_SORT_ASCENDING, NULL);
	venture_query_set_limit(query, CLAMP(limit, 1, 500));
	lines = venture_database_find(db, query, error);
	if (NULL == lines)
		return NULL;

	json_builder_begin_array(applied);
	json_builder_begin_array(check);
	json_builder_begin_array(failed);
	for (i = 0; i < lines->len; i++)
	{
		VentureEntity *transaction = g_ptr_array_index(lines, i);
		g_autoptr(GError) reason = NULL;

		if (sweep_line(context, transaction, auto_threshold, review_threshold, dry_run, &automatic,
			applied, check, &skipped, &reason))
			continue;
		/* A line no matcher can read, or one the bank service refuses,
		 * does not keep the lines after it from being matched. Each match
		 * is its own transaction, so nothing of this one was kept. */
		g_warning("reconciliation sweep: bank transaction %" G_GINT64_FORMAT " was not matched: %s",
			venture_entity_get_id(transaction), reason->message);
		json_builder_begin_object(failed);
		json_builder_set_member_name(failed, "transaction_id");
		json_builder_add_int_value(failed, venture_entity_get_id(transaction));
		json_builder_set_member_name(failed, "error");
		json_builder_add_string_value(failed, reason->message);
		json_builder_end_object(failed);
		failures++;
		if (NULL == first)
			first = g_steal_pointer(&reason);
	}
	/* Every line failing is a sweep that does not work -- the model is
	 * down, say -- and is answered as the failure it is. */
	if (failures > 0 && failures == lines->len)
	{
		g_propagate_error(error, g_steal_pointer(&first));
		return NULL;
	}
	json_builder_end_array(failed);
	json_builder_end_array(applied);
	json_builder_end_array(check);
	applied_node = json_builder_get_root(applied);
	check_node = json_builder_get_root(check);
	failed_node = json_builder_get_root(failed);

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "applied");
	json_builder_add_value(builder, g_steal_pointer(&applied_node));
	json_builder_set_member_name(builder, "check");
	json_builder_add_value(builder, g_steal_pointer(&check_node));
	json_builder_set_member_name(builder, "failed");
	json_builder_add_value(builder, g_steal_pointer(&failed_node));
	json_builder_set_member_name(builder, "skipped");
	json_builder_add_int_value(builder, skipped);
	json_builder_set_member_name(builder, "dry_run");
	json_builder_add_boolean_value(builder, dry_run);
	json_builder_set_member_name(builder, "note");
	who = g_strdup_printf("Applied at %d or above, put on the check list from %d. An applied match is "
		"recorded as \"matched automatically\" and undone with the unmatch action.", auto_threshold, review_threshold);
	json_builder_add_string_value(builder, who);
	json_builder_end_object(builder);
	return json_builder_get_root(builder);
}
