/*
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include "venture.h"
#include "db/venture-database-context-private.h"
#include "ledger/venture-ledger-private.h"

#include <vk-kernels.h>

#include <string.h>

struct _VenturePostingService
{
	GObject parent_instance;
	/* The database owns the canonical service, so the reverse edge is weak. */
	GWeakRef database;
	VenturePostingRuleRegistry *rules;
	GPtrArray *pending;
	GHashTable *active_journals;
	GHashTable *active_sources;
	VentureEntity *write_permit;
	VentureEntity *source_permit;
	/* GType -> LedgerSource: the record types whose every save posts. */
	GHashTable *source_types;
};

/* One registration of venture_ledger_register_source_type(). */
typedef struct
{
	GType type;
	gchar *rule_name;
	VentureLedgerPostableFunc postable;
	gchar *date_property;
	VentureLedgerSourceFlags flags;
	gpointer user_data;
	GDestroyNotify destroy;
} LedgerSource;

static void
ledger_source_free(gpointer data)
{
	LedgerSource *source = data;

	if (NULL != source->destroy)
		source->destroy(source->user_data);
	g_free(source->rule_name);
	g_free(source->date_property);
	g_free(source);
}

/* The registration a save of @type posts through: its own, else its
 * nearest registered ancestor's, so a subtype of sale still posts as a
 * sale unless it says otherwise. */
static LedgerSource *
lookup_source(VenturePostingService *self, GType type)
{
	for (; 0 != type; type = g_type_parent(type))
	{
		LedgerSource *source = g_hash_table_lookup(self->source_types, GSIZE_TO_POINTER(type));

		if (NULL != source)
			return source;
	}
	return NULL;
}

static gboolean
add_source(VenturePostingService *self, GType type, const gchar *rule_name,
	VentureLedgerPostableFunc postable, const gchar *date_property,
	VentureLedgerSourceFlags flags, gpointer user_data, GDestroyNotify destroy, GError **error)
{
	LedgerSource *source;

	if (!g_type_is_a(type, VENTURE_TYPE_ENTITY))
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
			"%s is not a record type, so its saves cannot post", g_type_name(type));
		return FALSE;
	}
	if (NULL == rule_name || '\0' == *rule_name)
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
			"A posting source needs the name of its posting rule (%s)", g_type_name(type));
		return FALSE;
	}
	/* Checked here rather than at the first save: a misspelt date would
	 * otherwise post every record at its creation time, silently. */
	if (NULL != date_property)
	{
		GObjectClass *klass = g_type_class_ref(type);
		GParamSpec *spec = g_object_class_find_property(klass, date_property);
		gboolean dated = NULL != spec && G_PARAM_SPEC_VALUE_TYPE(spec) == G_TYPE_DATE_TIME;

		g_type_class_unref(klass);
		if (!dated)
		{
			g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
				"%s has no date-time property named %s to date its journals by",
				g_type_name(type), date_property);
			return FALSE;
		}
	}
	if (g_hash_table_contains(self->source_types, GSIZE_TO_POINTER(type)))
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_ALREADY_EXISTS,
			"Saves of %s already post, through rule %s", g_type_name(type),
			((LedgerSource *)g_hash_table_lookup(self->source_types, GSIZE_TO_POINTER(type)))->rule_name);
		return FALSE;
	}
	source = g_new0(LedgerSource, 1);
	source->type = type;
	source->rule_name = g_strdup(rule_name);
	source->postable = postable;
	source->date_property = g_strdup(date_property);
	source->flags = flags;
	source->user_data = user_data;
	source->destroy = destroy;
	g_hash_table_insert(self->source_types, GSIZE_TO_POINTER(type), source);
	return TRUE;
}

/* Sale and expense go through the same door as anyone else's type, with
 * exactly the behaviour they had when they were the only two: posted once
 * the amount is set, dated by when it happened, and a posted amount may
 * not be cleared. */
static void
register_builtin_sources(VenturePostingService *self)
{
	g_autoptr(GError) error = NULL;

	if (!add_source(self, VENTURE_TYPE_SALE, "sale", venture_ledger_postable_when_set,
			"occurred-at", VENTURE_LEDGER_SOURCE_REFUSE_UNPOST, (gpointer)"gross", NULL, &error) ||
		!add_source(self, VENTURE_TYPE_EXPENSE, "expense", venture_ledger_postable_when_set,
			"occurred-at", VENTURE_LEDGER_SOURCE_REFUSE_UNPOST, (gpointer)"amount", NULL, &error))
		g_error("Built-in posting sources: %s", error->message);
}

gboolean
venture_ledger_register_source_type(VentureDatabase *database, GType type,
	const gchar *rule_name, VentureLedgerPostableFunc postable, const gchar *date_property,
	VentureLedgerSourceFlags flags, gpointer user_data, GDestroyNotify destroy, GError **error)
{
	g_return_val_if_fail(VENTURE_IS_DATABASE(database), FALSE);
	g_return_val_if_fail(NULL == error || NULL == *error, FALSE);
	return add_source(venture_database_get_posting_service(database), type, rule_name,
		postable, date_property, flags, user_data, destroy, error);
}

const gchar *
venture_ledger_lookup_source_type(VentureDatabase *database, GType type)
{
	LedgerSource *source;

	g_return_val_if_fail(VENTURE_IS_DATABASE(database), NULL);
	source = lookup_source(venture_database_get_posting_service(database), type);
	return NULL != source ? source->rule_name : NULL;
}

gboolean
venture_ledger_postable_when_set(VentureEntity *entity, gpointer property_name)
{
	GParamSpec *spec;
	GValue value = G_VALUE_INIT;
	gboolean set;
	GType fundamental;

	g_return_val_if_fail(VENTURE_IS_ENTITY(entity), FALSE);
	g_return_val_if_fail(NULL != property_name, FALSE);
	spec = g_object_class_find_property(G_OBJECT_GET_CLASS(entity), (const gchar *)property_name);
	if (NULL == spec)
		return FALSE;
	fundamental = G_TYPE_FUNDAMENTAL(G_PARAM_SPEC_VALUE_TYPE(spec));
	if (G_TYPE_STRING != fundamental && G_TYPE_BOXED != fundamental && G_TYPE_OBJECT != fundamental)
		return FALSE;
	g_value_init(&value, G_PARAM_SPEC_VALUE_TYPE(spec));
	g_object_get_property(G_OBJECT(entity), (const gchar *)property_name, &value);
	if (G_TYPE_STRING == fundamental)
		set = NULL != g_value_get_string(&value);
	else if (G_TYPE_BOXED == fundamental)
		set = NULL != g_value_get_boxed(&value);
	else
		set = NULL != g_value_get_object(&value);
	g_value_unset(&value);
	return set;
}

/* Whether this version of a registered source posts at all. */
static gboolean
source_postable(const LedgerSource *source, VentureEntity *entity)
{
	return NULL == source->postable || source->postable(entity, source->user_data);
}

enum { PROP_0, PROP_DATABASE, N_PROPERTIES };
enum { POSTING, POSTED, DATE_POSTABLE, N_SIGNALS };
static guint signals[N_SIGNALS];
G_DEFINE_FINAL_TYPE(VenturePostingService, venture_posting_service, G_TYPE_OBJECT)

/* Fingerprint inspectable policy configuration without pointer identities.
 * The whole-operation snapshot also binds persisted exchange-rate rows. */
static GVariant *
exchange_arguments(VentureExchangePolicy *policy)
{
	GVariantBuilder builder;
	g_autofree GParamSpec **properties = NULL;
	guint count = 0, i;
	const gchar *name = policy != NULL ? venture_exchange_policy_get_name(policy) : NULL;
	g_variant_builder_init(&builder, G_VARIANT_TYPE("a{ss}"));
	if (policy != NULL)
		properties = g_object_class_list_properties(G_OBJECT_GET_CLASS(policy), &count);
	for (i = 0; i < count; i++)
	{
		GParamSpec *property = properties[i];
		GType fundamental = G_TYPE_FUNDAMENTAL(G_PARAM_SPEC_VALUE_TYPE(property));
		GValue value = G_VALUE_INIT;
		g_autofree gchar *text = NULL, *typed = NULL;
		if (!(property->flags & G_PARAM_READABLE)) continue;
		if (fundamental != G_TYPE_BOOLEAN && fundamental != G_TYPE_CHAR && fundamental != G_TYPE_UCHAR &&
			fundamental != G_TYPE_INT && fundamental != G_TYPE_UINT && fundamental != G_TYPE_LONG &&
			fundamental != G_TYPE_ULONG && fundamental != G_TYPE_INT64 && fundamental != G_TYPE_UINT64 &&
			fundamental != G_TYPE_FLOAT && fundamental != G_TYPE_DOUBLE && fundamental != G_TYPE_STRING &&
			fundamental != G_TYPE_ENUM && fundamental != G_TYPE_FLAGS) continue;
		g_value_init(&value, G_PARAM_SPEC_VALUE_TYPE(property));
		g_object_get_property(G_OBJECT(policy), property->name, &value);
		text = g_strdup_value_contents(&value);
		typed = g_strdup_printf("%s:%s", G_VALUE_TYPE_NAME(&value), text);
		g_variant_builder_add(&builder, "{ss}", property->name, typed);
		g_value_unset(&value);
	}
	return g_variant_new("(ss@a{ss})", policy != NULL ? G_OBJECT_TYPE_NAME(policy) : "",
		name != NULL ? name : "", g_variant_builder_end(&builder));
}

/* Opaque plugin state cannot be certified by inspecting scalar properties.
 * Approved operations support only the exact snapshotted built-in rate table. */
static gboolean
approved_exchange_policy(VentureDatabase *db, VentureExchangePolicy *policy,
	gint64 org, GError **error)
{
	if (policy == NULL || !venture_accounting_operation_is_approved(db)) return TRUE;
	if (VENTURE_IS_RATE_TABLE_POLICY(policy) &&
		venture_rate_table_policy_matches(VENTURE_RATE_TABLE_POLICY(policy), db, org)) return TRUE;
	g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED,
		"Second-actor approval requires the organization's stored exchange-rate policy; opaque or cross-organization policies are unsupported");
	return FALSE;
}

static gboolean
ledger_enabled(GError **error)
{
	if (0 != venture_entity_registry_lookup(venture_entity_registry_get_default(), "journal"))
		return TRUE;
	g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED,
		"The ledger module is disabled");
	return FALSE;
}

static VentureEntity *
copy_record(VentureEntity *entity)
{
	VentureEntity *copy = g_object_new(G_OBJECT_TYPE(entity), NULL);

	venture_entity_copy_properties_from(copy, entity, FALSE);
	return copy;
}

static GPtrArray *
copy_lines(GPtrArray *rows)
{
	GPtrArray *copy = g_ptr_array_new_with_free_func(g_object_unref);
	guint i;

	for (i = 0; i < rows->len; i++)
		g_ptr_array_add(copy, copy_record(g_ptr_array_index(rows, i)));
	return copy;
}

static gboolean
first_error(GSignalInvocationHint *hint, GValue *accumulator, const GValue *value, gpointer data)
{
	(void)hint;
	(void)data;
	if (NULL == g_value_get_boxed(value))
		return TRUE;
	g_value_copy(value, accumulator);
	return FALSE;
}

static void
transaction_finished(VentureDatabase *db, gboolean committed, VenturePostingService *self)
{
	g_autoptr(GPtrArray) pending = NULL;
	guint i;

	/* Detach before emission: a posted observer may itself post a new journal. */
	pending = self->pending;
	self->pending = g_ptr_array_new_with_free_func(g_object_unref);
	if (committed)
	{
		venture_accounting_operation_suspend(db);
		for (i = 0; i < pending->len; i++)
			g_signal_emit(self, signals[POSTED], 0, g_ptr_array_index(pending, i));
		venture_accounting_operation_resume(db);
	}
}

static void
venture_posting_service_set_property(GObject *object, guint id, const GValue *value, GParamSpec *spec)
{
	VenturePostingService *self = VENTURE_POSTING_SERVICE(object);

	if (PROP_DATABASE == id)
		g_weak_ref_set(&self->database, g_value_get_object(value));
	else
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, spec);
}
static void
venture_posting_service_get_property(GObject *object, guint id, GValue *value, GParamSpec *spec)
{
	VenturePostingService *self = VENTURE_POSTING_SERVICE(object);

	if (PROP_DATABASE == id)
		g_value_take_object(value, g_weak_ref_get(&self->database));
	else
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, spec);
}
static void
venture_posting_service_constructed(GObject *object)
{
	VenturePostingService *self = VENTURE_POSTING_SERVICE(object);
	g_autoptr(VentureDatabase) db = g_weak_ref_get(&self->database);

	G_OBJECT_CLASS(venture_posting_service_parent_class)->constructed(object);
	if (NULL != db)
		g_signal_connect_object(db, "transaction-finished",
			G_CALLBACK(transaction_finished), self, 0);
}
static void
venture_posting_service_finalize(GObject *object)
{
	VenturePostingService *self = VENTURE_POSTING_SERVICE(object);

	g_weak_ref_clear(&self->database);
	g_clear_object(&self->rules);
	g_ptr_array_unref(self->pending);
	g_hash_table_unref(self->active_journals);
	g_hash_table_unref(self->active_sources);
	g_hash_table_unref(self->source_types);
	G_OBJECT_CLASS(venture_posting_service_parent_class)->finalize(object);
}
static void
venture_posting_service_class_init(VenturePostingServiceClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->set_property = venture_posting_service_set_property;
	object_class->get_property = venture_posting_service_get_property;
	object_class->constructed = venture_posting_service_constructed;
	object_class->finalize = venture_posting_service_finalize;
	g_object_class_install_property(object_class, PROP_DATABASE,
		g_param_spec_object("database", "Database", "Owning ledger database",
			VENTURE_TYPE_DATABASE, G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS));
	/**
	 * VenturePostingService::posting:
	 * @self: the service
	 * @journal: detached header snapshot
	 * @lines: (element-type VentureJournalLine): detached valued line snapshots
	 *
	 * RUN_LAST, after validation and date-postable, before any journal writes.
	 * Snapshot edits have no effect. The first non-NULL error stops emission.
	 * Returns: (transfer full) (nullable): a veto error, or NULL to allow
	 */
	signals[POSTING] = g_signal_new("posting", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, first_error, NULL, NULL, G_TYPE_ERROR, 2,
		VENTURE_TYPE_JOURNAL, G_TYPE_PTR_ARRAY);
	/**
	 * VenturePostingService::posted:
	 * @self: the service
	 * @journal: committed journal snapshot
	 *
	 * Emitted in posting order after the outermost successful commit. Rollback
	 * discards queued emissions. Accounting writes and their audit precede it.
	 */
	signals[POSTED] = g_signal_new("posted", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1, VENTURE_TYPE_JOURNAL);
	/**
	 * VenturePostingService::date-postable:
	 * @self: the service
	 * @organization_id: legal entity
	 * @when: accounting date
	 *
	 * Period/close implementations connect here. Emitted inside the posting
	 * transaction before posting. No period policy is implied by an empty hook.
	 * Returns: (transfer full) (nullable): a veto error, or NULL
	 */
	signals[DATE_POSTABLE] = g_signal_new("date-postable", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, first_error, NULL, NULL, G_TYPE_ERROR, 2,
		G_TYPE_INT64, G_TYPE_DATE_TIME);
}
static void
venture_posting_service_init(VenturePostingService *self)
{
	g_weak_ref_init(&self->database, NULL);
	self->pending = g_ptr_array_new_with_free_func(g_object_unref);
	self->rules = venture_posting_rule_registry_new();
	self->active_journals = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	self->active_sources = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	self->source_types = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, ledger_source_free);
	venture_ledger_register_rules(self->rules);
	register_builtin_sources(self);
}

VenturePostingService *
venture_database_get_posting_service(VentureDatabase *db)
{
	VenturePostingService *service;

	g_return_val_if_fail(VENTURE_IS_DATABASE(db), NULL);
	service = g_object_get_data(G_OBJECT(db), "venture-posting-service");
	if (NULL == service)
	{
		service = g_object_new(VENTURE_TYPE_POSTING_SERVICE, "database", db, NULL);
		g_object_set_data_full(G_OBJECT(db), "venture-posting-service", service, g_object_unref);
	}
	return service;
}
VenturePostingService *
venture_context_get_posting_service(VentureContext *context)
{
	g_return_val_if_fail(VENTURE_IS_CONTEXT(context), NULL);
	if (!venture_context_module_enabled(context, "ledger"))
		return NULL;
	return venture_database_get_posting_service(venture_context_get_database(context));
}
VenturePostingRuleRegistry *
venture_posting_service_get_rules(VenturePostingService *self)
{
	g_return_val_if_fail(VENTURE_IS_POSTING_SERVICE(self), NULL);
	return self->rules;
}

static gboolean
permission_error(GError **error)
{
	g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED,
		"Posted journals, their lines and ledger projections are immutable; use a reversing journal");
	return FALSE;
}

static VentureEntity *
required_record(VentureDatabase *db, GType type, gint64 id, GError **error)
{
	VentureEntity *entity = venture_database_get(db, type, id, error);

	if (NULL == entity && (NULL == error || NULL == *error))
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND,
			"Required %s #%" G_GINT64_FORMAT " does not exist", g_type_name(type), id);
	return entity;
}

static gboolean
parent_is_draft(VentureDatabase *db, VentureEntity *line, GError **error)
{
	g_autoptr(VentureEntity) parent = NULL;
	gint64 id;
	VentureJournalState state;
	VenturePostingService *service = g_object_get_data(G_OBJECT(db), "venture-posting-service");

	g_object_get(line, "journal-id", &id, NULL);
	parent = required_record(db, VENTURE_TYPE_JOURNAL, id, error);
	if (NULL == parent)
		return FALSE;
	g_object_get(parent, "state", &state, NULL);
	if (VENTURE_JOURNAL_DRAFT != state || venture_entity_is_deleted(parent) ||
		(NULL != service && g_hash_table_contains(service->active_journals, venture_entity_get_uuid(parent))))
		return permission_error(error);
	return TRUE;
}

gboolean
venture_ledger_check_write(VentureDatabase *db, VentureEntity *entity,
	VentureEntity *previous, gboolean removing, gboolean *authorized, GError **error)
{
	g_autoptr(VentureEntity) stored = NULL;
	VenturePostingService *service;

	if (NULL != authorized)
		*authorized = FALSE;
	service = g_object_get_data(G_OBJECT(db), "venture-posting-service");
	if (NULL != service && service->write_permit == entity && !removing)
	{
		/* Consume BEFORE generic validators or signals can re-enter. */
		service->write_permit = NULL;
		if (NULL != authorized)
			*authorized = TRUE;
		return TRUE;
	}
	if (VENTURE_IS_LEDGER_ENTRY(entity))
		return permission_error(error);
	/* Account membership is part of the posted evidence. Moving or purging
	 * it would remove a leg from the old organization's trial balance. */
	if (VENTURE_IS_ACCOUNT(entity) && venture_entity_is_persisted(entity))
	{
		g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_JOURNAL_LINE);
		g_autoptr(GPtrArray) references = NULL;
		guint i;

		stored = required_record(db, VENTURE_TYPE_ACCOUNT, venture_entity_get_id(entity), error);
		if (NULL == stored)
			return FALSE;
		if (!removing && venture_entity_get_organization_id(stored) == venture_entity_get_organization_id(entity))
			return TRUE;
		if (G_TYPE_INVALID == venture_entity_registry_lookup(venture_entity_registry_get_default(), "journal_line"))
		{
			g_autoptr(VentureJournalLine) prototype = venture_journal_line_new();
			gboolean exists = FALSE;
			if (!venture_database_has_table(db, venture_entity_get_table_name(VENTURE_ENTITY(prototype)), &exists, error))
				return FALSE;
			if (!exists)
				return TRUE;
		}
		venture_query_set_limit(query, 0);
		venture_query_add_filter_int(query, "account-id", VENTURE_FILTER_OP_EQ, venture_entity_get_id(entity), NULL);
		references = venture_database_find(db, query, error);
		if (NULL == references)
			return FALSE;
		for (i = 0; i < references->len; i++)
			if (!parent_is_draft(db, g_ptr_array_index(references, i), error))
				return FALSE;
		return TRUE;
	}
	if (!VENTURE_IS_JOURNAL(entity) && !VENTURE_IS_JOURNAL_LINE(entity))
		return TRUE;
	if (NULL == previous && venture_entity_is_persisted(entity))
	{
		stored = required_record(db, G_OBJECT_TYPE(entity), venture_entity_get_id(entity), error);
		if (NULL == stored)
			return FALSE;
		previous = stored;
	}
	if (VENTURE_IS_JOURNAL(entity))
	{
		VentureJournalState state;
		gint64 reverses;
		g_autoptr(GDateTime) posted_at = NULL;

		if (NULL != service &&
			(g_hash_table_contains(service->active_journals, venture_entity_get_uuid(entity)) ||
			 (NULL != previous && g_hash_table_contains(service->active_journals, venture_entity_get_uuid(previous)))))
			return permission_error(error);
		g_object_get(entity, "state", &state, "reverses-id", &reverses,
			"posted-at", &posted_at, NULL);
		if (VENTURE_JOURNAL_DRAFT != state || reverses != 0 || NULL != posted_at)
			return permission_error(error);
		if (NULL != previous)
		{
			g_object_get(previous, "state", &state, NULL);
			if (VENTURE_JOURNAL_DRAFT != state)
				return permission_error(error);
		}
		return TRUE;
	}
	if (NULL != previous && !parent_is_draft(db, previous, error))
		return FALSE;
	return parent_is_draft(db, entity, error);
}

static gboolean
save_authorized(VenturePostingService *self, VentureDatabase *db,
	VentureEntity *entity, const VentureActor *actor, GError **error)
{
	gboolean ok;
	g_autoptr(VentureEntity) expected = copy_record(entity);
	g_autoptr(JsonNode) diff = NULL;

	venture_database_turn_take(db);
	self->write_permit = entity;
	ok = venture_database_save(db, entity, actor, error);
	self->write_permit = NULL;
	venture_database_turn_give(db);
	if (ok)
	{
		/* Generic validators may supply defaults for ordinary records. They
		 * cannot change values that the posting service already balanced. */
		diff = venture_entity_diff(expected, entity);
		if (json_object_get_size(json_node_get_object(diff)) != 0 ||
			g_strcmp0(venture_entity_get_uuid(expected), venture_entity_get_uuid(entity)) != 0 ||
			(venture_entity_is_persisted(expected) &&
			 venture_entity_get_id(expected) != venture_entity_get_id(entity)) ||
			venture_entity_is_deleted(entity))
		{
			g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT,
				"A save hook changed the validated journal; nothing was posted");
			return FALSE;
		}
	}
	return ok;
}

gboolean
venture_posting_service_is_date_postable(VenturePostingService *self,
	gint64 org, GDateTime *when, GError **error)
{
	GError *veto_error = NULL;
	g_autoptr(VentureDatabase) db = NULL;

	g_return_val_if_fail(VENTURE_IS_POSTING_SERVICE(self), FALSE);
	if (!ledger_enabled(error))
		return FALSE;
	if (org <= 0 || NULL == when)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
			"A journal requires a legal entity and accounting date");
		return FALSE;
	}
	db = g_weak_ref_get(&self->database);
	if (NULL == db)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_DATABASE, "The database has been closed");
		return FALSE;
	}
	if (!venture_period_guard_is_postable(VENTURE_PERIOD_GUARD(venture_database_get_period_guard(db)),
		db, org, when, error))
		return FALSE;
	venture_accounting_operation_suspend(db);
	g_signal_emit(self, signals[DATE_POSTABLE], 0, org, when, &veto_error);
	venture_accounting_operation_resume(db);
	if (NULL == veto_error)
		return TRUE;
	g_propagate_error(error, veto_error);
	return FALSE;
}

static GPtrArray *
journal_lines(VentureDatabase *db, gint64 id, GError **error)
{
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_JOURNAL_LINE);

	venture_query_set_limit(query, 0);
	venture_query_add_filter_int(query, "journal-id", VENTURE_FILTER_OP_EQ, id, NULL);
	venture_query_add_order(query, "id", VENTURE_SORT_ASCENDING, NULL);
	return venture_database_find(db, query, error);
}

static gboolean
validate_header(VenturePostingService *self, VentureDatabase *db,
	VentureJournal *header, gboolean reversing, GError **error)
{
	g_autoptr(VentureEntity) organization = NULL;
	g_autoptr(VentureEntity) source = NULL;
	g_autofree gchar *source_type = NULL;
	g_autofree gchar *currency = NULL;
	g_autoptr(GDateTime) when = NULL;
	gint64 org = venture_entity_get_organization_id(VENTURE_ENTITY(header));
	gint64 source_id;
	gint64 reverses_id;
	GType source_gtype;
	VentureJournalState state;

	g_object_get(header, "source-type", &source_type, "source-id", &source_id,
		"occurred-at", &when, "currency", &currency, "state", &state,
		"reverses-id", &reverses_id, NULL);
	if (VENTURE_JOURNAL_DRAFT != state || venture_entity_is_deleted(VENTURE_ENTITY(header)))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT, "Only a live draft can be posted");
		return FALSE;
	}
	if (!reversing && reverses_id != 0)
		return permission_error(error);
	if (!venture_posting_service_is_date_postable(self, org, when, error))
		return FALSE;
	organization = required_record(db, VENTURE_TYPE_ORGANIZATION, org, error);
	if (NULL == organization)
		return FALSE;
	source_gtype = (NULL != source_type) ? venture_entity_registry_lookup_any(
		venture_entity_registry_get_default(), source_type) : 0;
	if (venture_entity_is_deleted(organization) || !source_gtype || source_id <= 0 ||
		!venture_currency_is_valid(currency))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
			"A journal requires an existing source document, legal entity and currency code");
		return FALSE;
	}
	source = required_record(db, source_gtype, source_id, error);
	if (NULL == source)
		return FALSE;
	if (!reversing && (venture_entity_is_deleted(source) ||
		(VENTURE_IS_ORGANIZATION(source) ? source_id != org :
		 venture_entity_get_organization_id(source) != org)))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
			"The source must belong to the journal's legal entity");
		return FALSE;
	}
	return TRUE;
}

/* The lines a ledger kernel folds (vk_ledger), in posting order. */
static GPtrArray *
kernel_lines_new(void)
{
	return g_ptr_array_new_with_free_func((GDestroyNotify)vk_ledger_line_free);
}

/* The error a fold that left the 64-bit range reports, worded as the
 * VentureMoney addition it replaced worded it. */
static void
set_overflow_error(GError **error)
{
	g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		"Monetary addition overflows a 64-bit minor-unit amount");
}

static void
kernel_lines_add(GPtrArray *lines, const VentureMoney *amount, gboolean debit)
{
	g_ptr_array_add(lines, vk_ledger_line_new(amount->amount, (gint64)amount->exponent, debit));
}

/* Adds @amount to @lines for a total kept in @currency, refusing another
 * currency (or no amount) as adding VentureMoney values refused it: a
 * kernel sees amounts of one currency only. */
static gboolean
kernel_lines_add_checked(GPtrArray *lines, const gchar *currency, const VentureMoney *amount,
	gboolean debit, GError **error)
{
	if (NULL == amount)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION, "A ledger line has no amount");
		return FALSE;
	}
	if (0 != g_ascii_strcasecmp(currency, amount->currency))
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
			"Cannot combine %s and %s: no exchange rate is available "
			"and guessing one would be wrong", currency, amount->currency);
		return FALSE;
	}
	kernel_lines_add(lines, amount, debit);
	return TRUE;
}

/* A fold's total as money in @currency at the exponent it reached, or the
 * overflow error. */
static VentureMoney *
kernel_total_money(VkLedgerTotal *total, const gchar *currency, GError **error)
{
	if (VK_LEDGER_TOTAL_SUM != total->tag)
	{
		set_overflow_error(error);
		return NULL;
	}
	return venture_money_new(total->u.sum.amount, currency, (guint8)total->u.sum.exponent);
}

/* The exponent a fold starts from: a zero of @currency, as the running
 * VentureMoney sums the kernels replaced started from. */
static gint64
start_exponent(const gchar *currency)
{
	g_autoptr(VentureMoney) zero = venture_money_new_zero(currency);

	return NULL != zero ? (gint64)zero->exponent : 0;
}

static gboolean
value_lines(VentureDatabase *db, VentureJournal *journal, GPtrArray *rows,
	VentureExchangePolicy *policy, gboolean reversing, GError **error)
{
	g_autoptr(GPtrArray) valued_lines = NULL;
	g_autoptr(VkLedgerJournal) check = NULL;
	g_autofree gchar *currency = NULL;
	g_autoptr(GDateTime) when = NULL;
	gint64 org = venture_entity_get_organization_id(VENTURE_ENTITY(journal));
	VentureBookTreatment book_treatment;
	gboolean converted = FALSE;
	guint i;

	if (!vk_ledger_enough_lines((gint64)rows->len))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION, "A journal needs at least two lines");
		return FALSE;
	}
	g_object_get(journal, "currency", &currency, "occurred-at", &when, NULL);
	book_treatment = venture_currency_get_book_treatment(currency);
	/* A reversal copies what was posted, whatever the currency is now:
	 * changing a treatment never makes history unreversible. */
	if (!reversing && VENTURE_BOOK_TREATMENT_MEMO == book_treatment)
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
			"%s is a memo currency: it is tracked as quantities and never posted to the ledger", currency);
		return FALSE;
	}
	valued_lines = kernel_lines_new();
	for (i = 0; i < rows->len; i++)
	{
		VentureEntity *row = g_ptr_array_index(rows, i);
		g_autoptr(VentureEntity) acct = NULL;
		g_autoptr(VentureMoney) amount = NULL;
		g_autoptr(VentureMoney) valued = NULL;
		VentureLedgerSide side;
		gint64 account_id;
		gint64 line_org;
		gboolean active;

		if (!VENTURE_IS_JOURNAL_LINE(row))
		{
			g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION, "Expected journal lines");
			return FALSE;
		}
		line_org = venture_entity_get_organization_id(row);
		g_object_get(row, "amount", &amount, "side", &side, "account-id", &account_id, NULL);
		if (NULL == amount || amount->amount < 0 || (line_org != 0 && line_org != org) ||
			(side != VENTURE_LEDGER_SIDE_DEBIT && side != VENTURE_LEDGER_SIDE_CREDIT))
		{
			g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
				"Lines require nonnegative money, a debit/credit side and the journal's legal entity");
			return FALSE;
		}
		acct = required_record(db, VENTURE_TYPE_ACCOUNT, account_id, error);
		if (NULL == acct)
			return FALSE;
		g_object_get(acct, "active", &active, NULL);
		if ((!active && !reversing) || venture_entity_is_deleted(acct) ||
			venture_entity_get_organization_id(acct) != org)
		{
			g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
				"The account must be active and belong to the journal's legal entity");
			return FALSE;
		}
		if (!reversing && VENTURE_BOOK_TREATMENT_MEMO == venture_currency_get_book_treatment(amount->currency))
		{
			g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
				"%s is a memo currency: it is tracked as quantities and never posted to the ledger",
				amount->currency);
			return FALSE;
		}
		if (reversing)
			g_object_get(row, "book-amount", &valued, NULL);
		else if (0 == g_strcmp0(currency, amount->currency))
			valued = venture_money_copy(amount);
		/* Refused here rather than left to the policy: a rate recorded for
		 * a separate-book currency must still never value it, whoever calls. */
		else if (VENTURE_BOOK_TREATMENT_SEPARATE_BOOK == venture_currency_get_book_treatment(amount->currency) ||
			VENTURE_BOOK_TREATMENT_SEPARATE_BOOK == book_treatment)
		{
			g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
				"%s and %s cannot share a journal: %s is kept in a separate book and never converted. "
				"Post each currency's lines on their own, or with create_and_post, which balances "
				"each currency through currency clearing",
				amount->currency, currency,
				VENTURE_BOOK_TREATMENT_SEPARATE_BOOK == book_treatment ? currency : amount->currency);
			return FALSE;
		}
		else if (NULL != policy)
		{
			valued = venture_exchange_policy_convert(policy, amount, currency, when, error);
			converted = TRUE;
		}
		else
		{
			g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
				"Mixed currencies require an explicit exchange policy");
			return FALSE;
		}
		if (NULL == valued)
		{
			if (NULL == error || NULL == *error)
				g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION, "The exchange policy returned no valuation");
			return FALSE;
		}
		if (valued->amount < 0 || 0 != g_strcmp0(valued->currency, currency))
		{
			g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
				"The exchange policy must return nonnegative money in the book currency");
			return FALSE;
		}
		kernel_lines_add(valued_lines, valued, side == VENTURE_LEDGER_SIDE_DEBIT);
		g_object_set(row, "book-amount", valued, "organization-id", org, NULL);
	}
	/* Double entry itself is vk_ledger_check_journal: enough lines, none
	 * negative, and the valued debits equal to the valued credits at
	 * their common exponent. The checks above already refused the first
	 * two with their own words; the kernel states the whole rule. */
	check = vk_ledger_check_journal(valued_lines, start_exponent(currency));
	switch (check->tag)
	{
	case VK_LEDGER_JOURNAL_BALANCED:
		break;
	case VK_LEDGER_JOURNAL_TOO_LARGE:
		set_overflow_error(error);
		return FALSE;
	case VK_LEDGER_JOURNAL_UNBALANCED:
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_BALANCE,
			"The journal's valued debits and credits do not balance");
		return FALSE;
	case VK_LEDGER_JOURNAL_TOO_FEW_LINES:
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION, "A journal needs at least two lines");
		return FALSE;
	case VK_LEDGER_JOURNAL_NEGATIVE:
	default:
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
			"Lines require nonnegative money, a debit/credit side and the journal's legal entity");
		return FALSE;
	}
	/* Only a policy that valued something is evidence: the rate-table
	 * policy is now offered to every document posting, and a journal whose
	 * lines were all in its own currency was not valued by it. */
	if (NULL != policy && converted)
	{
		const gchar *name = venture_exchange_policy_get_name(policy);

		if (NULL == name || '\0' == *name)
		{
			g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION, "Exchange policy must identify its rate set");
			return FALSE;
		}
		g_object_set(journal, "exchange-policy", name, NULL);
	}
	else if (!reversing)
		g_object_set(journal, "exchange-policy", NULL, NULL);
	return TRUE;
}

static gboolean
save_projection(VenturePostingService *self, VentureDatabase *db, VentureJournal *journal,
	VentureEntity *row, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureLedgerEntry) entry = venture_ledger_entry_new();
	g_autoptr(VentureMoney) amount = NULL;
	g_autoptr(GDateTime) when = NULL;
	g_autofree gchar *source_type = NULL;
	g_autofree gchar *memo = NULL;
	gint64 account_id;
	gint64 source_id;
	VentureLedgerSide side;

	g_object_get(journal, "occurred-at", &when, "source-type", &source_type, "source-id", &source_id, NULL);
	g_object_get(row, "book-amount", &amount, "side", &side, "account-id", &account_id, "memo", &memo, NULL);
	g_object_set(entry, "transaction-id", venture_entity_get_uuid(VENTURE_ENTITY(journal)),
		"journal-line-id", venture_entity_get_id(row), "account-id", account_id,
		"amount", amount, "side", side, "occurred-at", when, "memo", memo,
		"source-type", source_type, "source-id", source_id,
		"organization-id", venture_entity_get_organization_id(VENTURE_ENTITY(journal)), NULL);
	return save_authorized(self, db, VENTURE_ENTITY(entry), actor, error);
}

/*
 * Reads every bare amount on a journal's header and @rows in the book
 * currency of the organization posting them. Lines built by a generic
 * decoder -- create_and_post, a recurring template, an imported batch --
 * carry amounts marked as bare (venture_entity_resolve_bare_money()), and
 * the posting service splits, balances and values them long before any of
 * them is saved. Resolved only at the save, the plan was made in the
 * install's currency: a USD journal whose saved lines said EUR.
 */
static gboolean
resolve_bare_rows(VentureDatabase *db, VentureEntity *header, gint64 org, GPtrArray *rows, GError **error)
{
	g_autofree gchar *book = NULL;
	guint i;
	gboolean any;

	any = NULL != header && venture_entity_has_bare_money(header);
	for (i = 0; !any && NULL != rows && i < rows->len; i++)
		any = venture_entity_has_bare_money(g_ptr_array_index(rows, i));
	if (!any)
		return TRUE;
	/* A header that names its currency decides, as any document does. */
	if (NULL != header)
		g_object_get(header, "currency", &book, NULL);
	if (!venture_currency_is_valid(book))
	{
		g_free(book);
		book = venture_database_get_book_currency(db, org);
	}
	if (NULL != header && !venture_entity_resolve_bare_money(header, book, error))
		return FALSE;
	for (i = 0; NULL != rows && i < rows->len; i++)
		if (!venture_entity_resolve_bare_money(g_ptr_array_index(rows, i), book, error))
			return FALSE;
	return TRUE;
}

static VentureJournal *
post_internal(VenturePostingService *self, VentureJournal *input, GPtrArray *input_lines,
	VentureExchangePolicy *policy, const VentureActor *actor, gboolean reversing, GError **error)
{
	g_autoptr(VentureDatabase) db = g_weak_ref_get(&self->database);
	g_autoptr(VentureEntity) approval = NULL;
	g_autoptr(GPtrArray) proposal_rows = NULL;
	g_autoptr(VentureJournal) journal = NULL;
	g_autoptr(GPtrArray) rows = NULL;
	g_autoptr(GDateTime) now = NULL;
	g_autoptr(VentureEntity) stored = NULL;
	g_autofree gchar *active_uuid = NULL;
	gint64 id = venture_entity_get_id(VENTURE_ENTITY(input));
	guint i;

	if (!ledger_enabled(error) || NULL == db)
		return NULL;
	if (input_lines == NULL && id != 0)
	{
		proposal_rows = journal_lines(db, id, error);
		if (proposal_rows == NULL)
			return NULL;
	}
	if (!venture_accounting_approval_allow(db, "post", VENTURE_ENTITY(input),
		input_lines != NULL ? input_lines : proposal_rows, actor, &approval, error))
		return NULL;
	if (!venture_database_begin(db, error))
		return NULL;
	if (id != 0)
	{
		VentureJournalState state;

		stored = required_record(db, VENTURE_TYPE_JOURNAL, id, error);
		if (NULL == stored)
			goto fail;
		g_object_get(stored, "state", &state, NULL);
		if (state != VENTURE_JOURNAL_DRAFT ||
			g_strcmp0(venture_entity_get_uuid(stored), venture_entity_get_uuid(VENTURE_ENTITY(input))) != 0 ||
			venture_entity_get_version(stored) != venture_entity_get_version(VENTURE_ENTITY(input)))
		{
			g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT,
				"The journal is already posted or the draft changed");
			goto fail;
		}
	}
	if ((id != 0 && NULL != input_lines) || (id == 0 && NULL == input_lines))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
			"New journals take unsaved lines; saved drafts post all their saved lines");
		goto fail;
	}
	journal = VENTURE_JOURNAL(copy_record(VENTURE_ENTITY(input)));
	/* Date and exchange policies are callbacks too. Protect a saved draft
	 * before any extension can observe or change its already-read lines. */
	if (g_hash_table_contains(self->active_journals, venture_entity_get_uuid(VENTURE_ENTITY(journal))))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT, "This journal is already being posted");
		goto fail;
	}
	active_uuid = g_strdup(venture_entity_get_uuid(VENTURE_ENTITY(journal)));
	g_hash_table_add(self->active_journals, g_strdup(active_uuid));
	if (NULL != input_lines)
	{
		for (i = 0; i < input_lines->len; i++)
		{
			VentureEntity *row = g_ptr_array_index(input_lines, i);
			gint64 parent;

			if (!VENTURE_IS_JOURNAL_LINE(row) || venture_entity_is_persisted(row))
			{
				g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION, "New journals take new journal lines");
				goto fail;
			}
			g_object_get(row, "journal-id", &parent, NULL);
			if (parent != 0)
			{
				g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION, "A new line cannot belong to another journal");
				goto fail;
			}
		}
		rows = copy_lines(input_lines);
	}
	else
		rows = journal_lines(db, id, error);
	if (NULL == rows || !validate_header(self, db, journal, reversing, error) ||
		!value_lines(db, journal, rows, policy, reversing, error))
		goto fail;
	{
		GError *veto_error = NULL;
		g_autoptr(VentureEntity) snapshot = copy_record(VENTURE_ENTITY(journal));
		g_autoptr(GPtrArray) snapshots = copy_lines(rows);

		venture_accounting_operation_suspend(db);
		g_signal_emit(self, signals[POSTING], 0, snapshot, snapshots, &veto_error);
		venture_accounting_operation_resume(db);
		if (NULL != veto_error)
		{
			g_propagate_error(error, veto_error);
			goto fail;
		}
	}
	if (!save_authorized(self, db, VENTURE_ENTITY(journal), actor, error))
		goto fail;
	id = venture_entity_get_id(VENTURE_ENTITY(journal));
	for (i = 0; i < rows->len; i++)
	{
		VentureEntity *row = g_ptr_array_index(rows, i);

		g_object_set(row, "journal-id", id, NULL);
		if (!save_authorized(self, db, row, actor, error) ||
			!save_projection(self, db, journal, row, actor, error))
			goto fail;
	}
	now = venture_time_now();
	g_object_set(journal, "state", VENTURE_JOURNAL_POSTED, "posted-at", now, NULL);
	if (!save_authorized(self, db, VENTURE_ENTITY(journal), actor, error))
		goto fail;
	g_ptr_array_add(self->pending, copy_record(VENTURE_ENTITY(journal)));
	g_hash_table_remove(self->active_journals, active_uuid);
	if (!venture_accounting_approval_consume(db, approval, actor, error))
		goto fail;
	if (!venture_database_commit(db, error))
		return NULL;
	return g_steal_pointer(&journal);
fail:
	if (NULL != active_uuid)
		g_hash_table_remove(self->active_journals, active_uuid);
	venture_database_rollback(db);
	return NULL;
}

VentureJournal *
venture_posting_service_post(VenturePostingService *self, VentureJournal *journal,
	GPtrArray *rows, VentureExchangePolicy *policy, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureDatabase) db = NULL;
	g_autoptr(VentureAccountingOperation) operation = NULL;
	g_autoptr(VentureJournal) result = NULL;
	g_autoptr(GPtrArray) stored_rows = NULL;
	g_return_val_if_fail(VENTURE_IS_POSTING_SERVICE(self), NULL);
	g_return_val_if_fail(VENTURE_IS_JOURNAL(journal), NULL);
	g_return_val_if_fail(NULL == policy || VENTURE_IS_EXCHANGE_POLICY(policy), NULL);
	db = g_weak_ref_get(&self->database);
	if (db == NULL) return NULL;
	if (!resolve_bare_rows(db, VENTURE_ENTITY(journal),
		venture_entity_get_organization_id(VENTURE_ENTITY(journal)), rows, error)) return NULL;
	if (rows == NULL && venture_entity_is_persisted(VENTURE_ENTITY(journal)))
	{
		stored_rows = journal_lines(db, venture_entity_get_id(VENTURE_ENTITY(journal)), error);
		if (stored_rows == NULL) return NULL;
	}
	operation = venture_accounting_operation_begin(db, "ledger.post", VENTURE_ENTITY(journal),
		rows != NULL ? rows : stored_rows, exchange_arguments(policy),
		venture_entity_get_organization_id(VENTURE_ENTITY(journal)), actor, error);
	if (operation == NULL || !approved_exchange_policy(db, policy,
		venture_entity_get_organization_id(VENTURE_ENTITY(journal)), error)) return NULL;
	result = post_internal(self, journal, rows, policy, actor, FALSE, error);
	if (result == NULL || !venture_accounting_operation_finish(operation, error)) return NULL;
	return g_steal_pointer(&result);
}

GPtrArray *
venture_posting_service_find_source(VenturePostingService *self, const gchar *source_type,
	gint64 source_id, gint64 org, GError **error)
{
	g_autoptr(VentureDatabase) db = g_weak_ref_get(&self->database);
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_JOURNAL);

	if (!ledger_enabled(error) || NULL == db)
		return NULL;
	if (NULL == source_type || source_id <= 0 || org <= 0)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT, "Source lookup requires a type, id and legal entity");
		return NULL;
	}
	venture_query_set_limit(query, 0);
	venture_query_set_include_deleted(query, TRUE);
	venture_query_set_organization(query, org);
	venture_query_add_filter_string(query, "source-type", VENTURE_FILTER_OP_EQ, source_type, NULL);
	venture_query_add_filter_int(query, "source-id", VENTURE_FILTER_OP_EQ, source_id, NULL);
	venture_query_add_order(query, "id", VENTURE_SORT_ASCENDING, NULL);
	return venture_database_find(db, query, error);
}

gboolean
venture_posting_service_source_has_reversal(VenturePostingService *self, const gchar *source_type,
	gint64 source_id, gint64 organization_id, GError **error)
{
	g_autoptr(GPtrArray) journals = NULL;
	guint i;

	journals = venture_posting_service_find_source(self, source_type, source_id, organization_id, error);
	if (journals == NULL)
		return FALSE;
	for (i = 0; i < journals->len; i++)
	{
		gint64 reverses_id = 0;

		g_object_get(g_ptr_array_index(journals, i), "reverses-id", &reverses_id, NULL);
		if (reverses_id > 0)
			return TRUE;
	}
	return FALSE;
}

static VentureJournal *
reverse_impl(VenturePostingService *self, gint64 journal_id,
	GDateTime *when, const gchar *memo, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureDatabase) db = g_weak_ref_get(&self->database);
	g_autoptr(VentureEntity) original = NULL;
	g_autoptr(VentureJournal) draft = NULL;
	g_autoptr(VentureJournal) posted = NULL;
	g_autoptr(GPtrArray) original_rows = NULL;
	g_autoptr(GPtrArray) rows = g_ptr_array_new_with_free_func(g_object_unref);
	g_autoptr(GDateTime) original_date = NULL;
	VentureJournalState state;
	guint i;

	if (!ledger_enabled(error) || NULL == db || !venture_database_begin(db, error))
		return NULL;
	original = required_record(db, VENTURE_TYPE_JOURNAL, journal_id, error);
	if (NULL == original)
		goto fail;
	g_object_get(original, "state", &state, "occurred-at", &original_date, NULL);
	if (state != VENTURE_JOURNAL_POSTED)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT, "Only a posted journal can be reversed once");
		goto fail;
	}
	if (NULL == when || g_date_time_compare(when, original_date) < 0)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION, "A reversal cannot precede its original");
		goto fail;
	}
	draft = VENTURE_JOURNAL(venture_entity_duplicate(original));
	g_object_set(draft, "state", VENTURE_JOURNAL_DRAFT, "reverses-id", journal_id,
		"posted-at", NULL, "occurred-at", when, "memo", memo, "rule-name", "reversal",
		"posting-key", NULL, NULL);
	original_rows = journal_lines(db, journal_id, error);
	if (NULL == original_rows)
		goto fail;
	for (i = 0; i < original_rows->len; i++)
	{
		VentureEntity *row = venture_entity_duplicate(g_ptr_array_index(original_rows, i));
		VentureLedgerSide side;

		g_object_get(row, "side", &side, NULL);
		g_object_set(row, "journal-id", (gint64)0, "side",
			side == VENTURE_LEDGER_SIDE_DEBIT ? VENTURE_LEDGER_SIDE_CREDIT : VENTURE_LEDGER_SIDE_DEBIT, NULL);
		g_ptr_array_add(rows, row);
	}
	/* Stored valuations are reversed exactly; today's rates cannot rewrite yesterday. */
	posted = post_internal(self, draft, rows, NULL, actor, TRUE, error);
	if (NULL == posted)
		goto fail;
	g_object_set(original, "state", VENTURE_JOURNAL_REVERSED, NULL);
	if (!save_authorized(self, db, original, actor, error))
		goto fail;
	if (!venture_database_commit(db, error))
		return NULL;
	return g_steal_pointer(&posted);
fail:
	venture_database_rollback(db);
	return NULL;
}

/* Reversal consent names the original journal, never its generated draft. */
VentureJournal *
venture_posting_service_reverse(VenturePostingService *self, gint64 journal_id,
	GDateTime *when, const gchar *memo, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureDatabase) db = g_weak_ref_get(&self->database);
	g_autoptr(VentureAccountingOperation) operation = NULL;
	g_autoptr(VentureEntity) original = NULL;
	g_autoptr(GPtrArray) rows = NULL;
	g_autoptr(VentureJournal) result = NULL;
	g_autofree gchar *date = when != NULL ? g_date_time_format_iso8601(when) : NULL;
	if (db == NULL || !ledger_enabled(error)) return NULL;
	original = required_record(db, VENTURE_TYPE_JOURNAL, journal_id, error);
	if (original == NULL) return NULL;
	rows = journal_lines(db, journal_id, error);
	if (rows == NULL) return NULL;
	operation = venture_accounting_operation_begin(db, "ledger.reverse", original, rows,
		g_variant_new("(ss)", date != NULL ? date : "", memo != NULL ? memo : ""),
		venture_entity_get_organization_id(original), actor, error);
	if (operation == NULL) return NULL;
	result = reverse_impl(self, journal_id, when, memo, actor, error);
	if (result == NULL || !venture_accounting_operation_finish(operation, error)) return NULL;
	return g_steal_pointer(&result);
}

VentureMoney *
venture_posting_service_account_balance(VenturePostingService *self, gint64 account_id,
	gint64 org, const gchar *currency, GDateTime *as_of, GError **error)
{
	g_autoptr(VentureDatabase) db = g_weak_ref_get(&self->database);
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_JOURNAL);
	g_autoptr(GPtrArray) journals = NULL;
	g_autoptr(GPtrArray) lines = NULL;
	g_autoptr(VentureMoney) zero = NULL;
	g_autoptr(VkLedgerTotal) total = NULL;
	VentureMoney *balance;
	guint i;

	if (!ledger_enabled(error) || NULL == db)
		return NULL;
	if (account_id <= 0 || org <= 0 || !venture_currency_is_valid(currency) || NULL == as_of)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT, "Balance requires account, legal entity, currency and as-of date");
		return NULL;
	}
	if (!venture_database_begin(db, error))
		return NULL;
	venture_query_set_limit(query, 0);
	venture_query_set_include_deleted(query, TRUE);
	venture_query_set_organization(query, org);
	journals = venture_database_find(db, query, error);
	if (NULL == journals)
		goto fail;
	zero = venture_money_new_zero(currency);
	lines = kernel_lines_new();
	for (i = 0; i < journals->len; i++)
	{
		VentureEntity *journal = g_ptr_array_index(journals, i);
		g_autoptr(GDateTime) when = NULL;
		g_autofree gchar *book_currency = NULL;
		g_autoptr(GPtrArray) rows = NULL;
		VentureJournalState state;
		gboolean tax_book = FALSE;
		guint j;

		g_object_get(journal, "state", &state, "occurred-at", &when, "currency", &book_currency,
			"tax-book", &tax_book, NULL);
		/* Tax depreciation is a second opinion on the same asset: adding it
		 * to the book's would count the asset's cost twice. Statements leave
		 * the tax book out, so a balance must too. */
		if (tax_book || (state != VENTURE_JOURNAL_POSTED && state != VENTURE_JOURNAL_REVERSED) ||
			NULL == when || g_date_time_compare(when, as_of) > 0 || g_strcmp0(currency, book_currency) != 0)
			continue;
		rows = journal_lines(db, venture_entity_get_id(journal), error);
		if (NULL == rows)
			goto fail;
		for (j = 0; j < rows->len; j++)
		{
			VentureEntity *row = g_ptr_array_index(rows, j);
			gint64 acct;
			VentureLedgerSide side;
			g_autoptr(VentureMoney) amount = NULL;

			g_object_get(row, "account-id", &acct, "side", &side, "book-amount", &amount, NULL);
			if (acct != account_id)
				continue;
			if (!kernel_lines_add_checked(lines, zero->currency, amount, side == VENTURE_LEDGER_SIDE_DEBIT, error))
				goto fail;
		}
	}
	/* The balance is the lines' signed sum in posting order: a debit adds,
	 * a credit subtracts (vk_ledger_net). */
	total = vk_ledger_net(lines, (gint64)zero->exponent);
	balance = kernel_total_money(total, zero->currency, error);
	if (NULL == balance)
		goto fail;
	if (!venture_database_commit(db, error))
	{
		venture_money_free(balance);
		return NULL;
	}
	return balance;
fail:
	venture_database_rollback(db);
	return NULL;
}

/* How many journal ids go into one IN (...) when reading their lines. Far
 * under SQLite's bound-parameter limit and PostgreSQL's; large enough that a
 * year of a small business is a handful of statements. */
#define POSTING_BALANCES_IN_BATCH 500

/*
 * Every account's balance in one pass (VENTURE #682).
 *
 * venture_posting_service_account_balance() reads every journal of the
 * organization and every journal's lines for one account, so a report that
 * asked it once per account cost accounts x journals line queries: sixty
 * accounts and 1,500 journals ran past five minutes on PostgreSQL. This
 * reads the journals once and their lines in batches, and nets each
 * account exactly as the single-account call does -- same journals (posted
 * or reversed, dated on or before @as_of, in @currency, never the tax
 * book's), same book
 * amounts, in the same order, through the same kernel -- so the two never
 * disagree; test-ledger holds them to equal figures.
 */
GHashTable *
venture_posting_service_account_balances(VenturePostingService *self,
	gint64 org, const gchar *currency, GDateTime *as_of, GError **error)
{
	g_autoptr(VentureDatabase) db = g_weak_ref_get(&self->database);
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_JOURNAL);
	g_autoptr(GPtrArray) journals = NULL;
	g_autoptr(GArray) wanted = g_array_new(FALSE, FALSE, sizeof(gint64));
	g_autoptr(GHashTable) by_journal = g_hash_table_new_full(g_int64_hash, g_int64_equal,
		g_free, (GDestroyNotify)g_ptr_array_unref);
	/* account id -> GPtrArray of kernel lines, in posting order */
	g_autoptr(GHashTable) lines = g_hash_table_new_full(g_int64_hash, g_int64_equal,
		g_free, (GDestroyNotify)g_ptr_array_unref);
	g_autoptr(GHashTable) balances = g_hash_table_new_full(g_int64_hash, g_int64_equal,
		g_free, (GDestroyNotify)venture_money_free);
	g_autoptr(VentureMoney) zero = NULL;
	GHashTableIter iter;
	gpointer key, value;
	guint i;

	g_return_val_if_fail(VENTURE_IS_POSTING_SERVICE(self), NULL);

	if (!ledger_enabled(error) || NULL == db)
		return NULL;
	if (org <= 0 || !venture_currency_is_valid(currency) || NULL == as_of)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT, "Balances require legal entity, currency and as-of date");
		return NULL;
	}
	if (!venture_database_begin(db, error))
		return NULL;

	/* The journals that count, exactly as the single-account balance picks
	 * them. */
	venture_query_set_limit(query, 0);
	venture_query_set_include_deleted(query, TRUE);
	venture_query_set_organization(query, org);
	journals = venture_database_find(db, query, error);
	if (NULL == journals)
		goto fail;
	for (i = 0; i < journals->len; i++)
	{
		VentureEntity *journal = g_ptr_array_index(journals, i);
		g_autoptr(GDateTime) when = NULL;
		g_autofree gchar *book_currency = NULL;
		VentureJournalState state;
		gboolean tax_book = FALSE;
		gint64 id;

		g_object_get(journal, "state", &state, "occurred-at", &when, "currency", &book_currency,
			"tax-book", &tax_book, NULL);
		/* Tax depreciation is a second opinion on the same asset: adding it
		 * to the book's would count the asset's cost twice. Statements leave
		 * the tax book out, so a balance must too. */
		if (tax_book || (state != VENTURE_JOURNAL_POSTED && state != VENTURE_JOURNAL_REVERSED) ||
			NULL == when || g_date_time_compare(when, as_of) > 0 || g_strcmp0(currency, book_currency) != 0)
			continue;
		id = venture_entity_get_id(journal);
		g_array_append_val(wanted, id);
	}

	/* Their lines, a batch of journals per statement, filed by journal. */
	for (i = 0; i < wanted->len; i += POSTING_BALANCES_IN_BATCH)
	{
		g_autoptr(VentureQuery) line_query = venture_query_new(VENTURE_TYPE_JOURNAL_LINE);
		g_autoptr(GPtrArray) values = g_ptr_array_new_with_free_func(g_free);
		g_autoptr(GPtrArray) rows = NULL;
		guint j;

		for (j = i; j < wanted->len && j < i + POSTING_BALANCES_IN_BATCH; j++)
			g_ptr_array_add(values, g_strdup_printf("%" G_GINT64_FORMAT, g_array_index(wanted, gint64, j)));
		venture_query_set_limit(line_query, 0);
		if (!venture_query_add_filter(line_query, "journal-id", VENTURE_FILTER_OP_IN, values, error))
			goto fail;
		venture_query_add_order(line_query, "id", VENTURE_SORT_ASCENDING, NULL);
		rows = venture_database_find(db, line_query, error);
		if (NULL == rows)
			goto fail;
		for (j = 0; j < rows->len; j++)
		{
			VentureEntity *row = g_ptr_array_index(rows, j);
			gint64 journal_id;
			GPtrArray *filed;

			g_object_get(row, "journal-id", &journal_id, NULL);
			filed = g_hash_table_lookup(by_journal, &journal_id);
			if (NULL == filed)
			{
				filed = g_ptr_array_new_with_free_func(g_object_unref);
				g_hash_table_insert(by_journal, g_memdup2(&journal_id, sizeof(journal_id)), filed);
			}
			g_ptr_array_add(filed, g_object_ref(row));
		}
	}

	/* Each account's lines in posting order: journal by journal as the
	 * journals came back, each journal's lines by id. */
	zero = venture_money_new_zero(currency);
	for (i = 0; i < wanted->len; i++)
	{
		gint64 journal_id = g_array_index(wanted, gint64, i);
		GPtrArray *rows = g_hash_table_lookup(by_journal, &journal_id);
		guint j;

		for (j = 0; NULL != rows && j < rows->len; j++)
		{
			VentureEntity *row = g_ptr_array_index(rows, j);
			gint64 acct;
			VentureLedgerSide side;
			g_autoptr(VentureMoney) amount = NULL;
			GPtrArray *account_lines;

			g_object_get(row, "account-id", &acct, "side", &side, "book-amount", &amount, NULL);
			account_lines = g_hash_table_lookup(lines, &acct);
			if (NULL == account_lines)
			{
				account_lines = kernel_lines_new();
				g_hash_table_insert(lines, g_memdup2(&acct, sizeof(acct)), account_lines);
			}
			if (!kernel_lines_add_checked(account_lines, zero->currency, amount, side == VENTURE_LEDGER_SIDE_DEBIT, error))
				goto fail;
		}
	}

	/* Net each account's lines as the single-account balance does. */
	g_hash_table_iter_init(&iter, lines);
	while (g_hash_table_iter_next(&iter, &key, &value))
	{
		g_autoptr(VkLedgerTotal) total = vk_ledger_net(value, (gint64)zero->exponent);
		VentureMoney *balance = kernel_total_money(total, zero->currency, error);

		if (NULL == balance)
			goto fail;
		g_hash_table_insert(balances, g_memdup2(key, sizeof(gint64)), balance);
	}
	if (!venture_database_commit(db, error))
		return NULL;
	return g_steal_pointer(&balances);
fail:
	venture_database_rollback(db);
	return NULL;
}

/* --- One rule for every currency ---------------------------------------------
 *
 * Every journal a document, the inventory service or create_and_post makes
 * goes through the plan below, so the rule is written once:
 *
 *   - an amount in the book currency goes to the book-currency journal;
 *   - a valued currency with a rate on the accounting date goes there too,
 *     keeping its original amount and valued by the organization's
 *     exchange-rate table;
 *   - a separate-book currency, or a valued one with no rate, gets a
 *     balanced journal of its own currency (a rate is never invented);
 *   - a memo currency is never posted.
 *
 * A document whose lines land in more than one journal balances each one
 * through the currency clearing account, in that journal's currency.
 */

gchar *
venture_posting_service_book_currency(VenturePostingService *self,
	gint64 organization_id, GError **error)
{
	g_autoptr(VentureDatabase) db = NULL;
	g_autoptr(VentureEntity) organization = NULL;
	gchar *currency = NULL;

	g_return_val_if_fail(VENTURE_IS_POSTING_SERVICE(self), NULL);
	db = g_weak_ref_get(&self->database);
	if (NULL == db)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_DATABASE, "The database has been closed");
		return NULL;
	}
	organization = required_record(db, VENTURE_TYPE_ORGANIZATION, organization_id, error);
	if (NULL == organization)
		return NULL;
	g_object_get(organization, "default-currency", &currency, NULL);
	if (NULL == currency || '\0' == *currency)
	{
		g_free(currency);
		currency = g_strdup(venture_money_get_default_currency());
	}
	return currency;
}

gchar *
venture_database_get_book_currency(VentureDatabase *database, gint64 organization_id)
{
	gchar *currency = NULL;

	g_return_val_if_fail(VENTURE_IS_DATABASE(database), g_strdup(venture_money_get_default_currency()));
	/* No organization is the install's own answer, not an error to report:
	 * the callers are defaults, and a default that failed would refuse a
	 * write that named nothing wrong. */
	if (organization_id > 0)
		currency = venture_posting_service_book_currency(
			venture_database_get_posting_service(database), organization_id, NULL);
	if (venture_string_is_empty(currency))
	{
		g_free(currency);
		currency = g_strdup(venture_money_get_default_currency());
	}
	return currency;
}

gboolean
venture_posting_service_route_currency(VenturePostingService *self, gint64 organization_id,
	const gchar *currency, GDateTime *when, VentureBookRoute *route,
	gchar **book_currency, GError **error)
{
	g_autoptr(VentureDatabase) db = NULL;
	g_autoptr(GDateTime) now = NULL;
	g_autofree gchar *book = NULL;
	VentureBookTreatment treatment;
	VentureBookRoute answer;

	g_return_val_if_fail(VENTURE_IS_POSTING_SERVICE(self), FALSE);
	if (!venture_currency_is_valid(currency))
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
			"\"%s\" is not a currency code", NULL != currency ? currency : "");
		return FALSE;
	}
	db = g_weak_ref_get(&self->database);
	book = venture_posting_service_book_currency(self, organization_id, error);
	if (NULL == db || NULL == book)
		return FALSE;
	treatment = venture_currency_get_book_treatment(currency);
	if (VENTURE_BOOK_TREATMENT_MEMO == treatment)
		answer = VENTURE_BOOK_ROUTE_MEMO;
	else if (0 == g_strcmp0(currency, book))
		answer = VENTURE_BOOK_ROUTE_BOOK;
	else if (VENTURE_BOOK_TREATMENT_SEPARATE_BOOK == treatment ||
		VENTURE_BOOK_TREATMENT_SEPARATE_BOOK == venture_currency_get_book_treatment(book))
		answer = VENTURE_BOOK_ROUTE_SEPARATE;
	else
	{
		g_autoptr(VentureExchangePolicy) policy = venture_rate_table_policy_new(db, organization_id);
		g_autoptr(VentureMoney) zero = venture_money_new_zero(currency);
		g_autoptr(VentureMoney) trial = NULL;
		g_autoptr(GError) missing = NULL;

		if (NULL == when)
			when = now = venture_time_now();
		/* Asked with nothing, so the only refusal is "no rate": a rate is
		 * never invented, and without one the currency keeps its own books
		 * exactly as it always did. */
		trial = venture_exchange_policy_convert(policy, zero, book, when, &missing);
		if (NULL != trial)
			answer = VENTURE_BOOK_ROUTE_CONVERTED;
		else if (g_error_matches(missing, VENTURE_ERROR, VENTURE_ERROR_VALIDATION))
			answer = VENTURE_BOOK_ROUTE_SEPARATE;
		else
		{
			g_propagate_error(error, g_steal_pointer(&missing));
			return FALSE;
		}
	}
	if (NULL != route)
		*route = answer;
	if (NULL != book_currency)
		*book_currency = g_steal_pointer(&book);
	return TRUE;
}

gchar *
venture_posting_service_book_label(VenturePostingService *self, gint64 organization_id,
	const gchar *currency, GDateTime *when, GError **error)
{
	g_autofree gchar *book = NULL;
	VentureBookRoute route;

	g_return_val_if_fail(VENTURE_IS_POSTING_SERVICE(self), NULL);
	if (!venture_posting_service_route_currency(self, organization_id, currency, when,
		&route, &book, error))
		return NULL;
	/* A statement reads journals that were posted by the rule as it
	 * stood then; the label says why a section exists today, so a
	 * section whose currency would now be converted says it predates the
	 * rate rather than pretending to be the book. */
	switch (route)
	{
	case VENTURE_BOOK_ROUTE_BOOK:
		return g_strdup_printf("Book currency: %s", currency);
	case VENTURE_BOOK_ROUTE_CONVERTED:
		return g_strdup_printf("Own book: %s (posted before a rate to %s)", currency, book);
	case VENTURE_BOOK_ROUTE_MEMO:
		return g_strdup_printf("Memo: %s (posted before it was memo)", currency);
	case VENTURE_BOOK_ROUTE_SEPARATE:
	default:
		break;
	}
	if (VENTURE_BOOK_TREATMENT_SEPARATE_BOOK == venture_currency_get_book_treatment(currency) ||
		VENTURE_BOOK_TREATMENT_SEPARATE_BOOK == venture_currency_get_book_treatment(book))
		return g_strdup_printf("Separate book: %s", currency);
	return g_strdup_printf("Own book: %s (no rate to %s)", currency, book);
}

typedef struct
{
	gchar *currency;
	/* The book currency's journal: the only one the policy values. */
	gboolean book;
	GPtrArray *lines;
} PostingGroup;

static void
posting_group_free(gpointer data)
{
	PostingGroup *group = data;

	g_free(group->currency);
	g_ptr_array_unref(group->lines);
	g_free(group);
}

static gint
posting_group_order(gconstpointer a, gconstpointer b)
{
	const PostingGroup *left = *(PostingGroup *const *)a;
	const PostingGroup *right = *(PostingGroup *const *)b;

	/* The book journal first, then the others by code: the same document
	 * always produces the same journals in the same order, which is what
	 * lets a re-save recognise that nothing changed. */
	if (left->book != right->book)
		return left->book ? -1 : 1;
	return g_strcmp0(left->currency, right->currency);
}

/* The account a spanning document balances each journal through. A
 * control-map entry wins; otherwise one equity account per organization,
 * made on first use under a scoped code so it can never be mistaken for an
 * account a chart already gives 3900 to. Its balance is kept per book
 * currency like every account's, so it is one clearing account per
 * currency in effect. */
static gint64
clearing_account(VentureDatabase *db, gint64 org, GDateTime *when, GError **error)
{
	g_autoptr(GError) local = NULL;
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(VentureEntity) found = NULL;
	g_autoptr(VentureAccount) created = NULL;
	g_autofree gchar *code = g_strdup_printf("%" G_GINT64_FORMAT ":3900", org);
	gint64 id;

	id = venture_setup_resolve_account(db, org, "currency_clearing", "organization", 0, when, &local);
	if (NULL != local)
	{
		g_propagate_error(error, g_steal_pointer(&local));
		return 0;
	}
	if (id > 0)
		return id;
	query = venture_query_new(VENTURE_TYPE_ACCOUNT);
	venture_query_set_organization(query, org);
	venture_query_add_filter_string(query, "code", VENTURE_FILTER_OP_EQ, code, NULL);
	found = venture_database_find_one(db, query, error);
	if (NULL != found)
		return venture_entity_get_id(found);
	if (NULL != error && NULL != *error)
		return 0;
	created = venture_account_new();
	g_object_set(created, "organization-id", org, "code", code, "name", "Currency clearing",
		"kind", VENTURE_ACCOUNT_KIND_EQUITY, "active", TRUE, NULL);
	if (!venture_database_save(db, VENTURE_ENTITY(created), NULL, error))
		return 0;
	return venture_entity_get_id(VENTURE_ENTITY(created));
}

/* Debits minus credits of @group, valued in its journal's currency. The
 * valuation is C's (it may ask the exchange policy); the net is
 * vk_ledger_net. */
static VentureMoney *
group_net(PostingGroup *group, VentureExchangePolicy *policy, GDateTime *when, GError **error)
{
	g_autoptr(VentureMoney) zero = venture_money_new_zero(group->currency);
	g_autoptr(GPtrArray) lines = kernel_lines_new();
	g_autoptr(VkLedgerTotal) total = NULL;
	guint i;

	for (i = 0; i < group->lines->len; i++)
	{
		g_autoptr(VentureMoney) amount = NULL;
		g_autoptr(VentureMoney) valued = NULL;
		VentureLedgerSide side;

		g_object_get(g_ptr_array_index(group->lines, i), "amount", &amount, "side", &side, NULL);
		valued = 0 == g_strcmp0(amount->currency, group->currency) ? venture_money_copy(amount) :
			venture_exchange_policy_convert(policy, amount, group->currency, when, error);
		if (NULL == valued)
			return NULL;
		if (!kernel_lines_add_checked(lines, zero->currency, valued, VENTURE_LEDGER_SIDE_DEBIT == side, error))
			return NULL;
	}
	total = vk_ledger_net(lines, (gint64)zero->exponent);
	return kernel_total_money(total, zero->currency, error);
}

/* Sorts @lines into the journals the rule above makes. Nothing is written
 * except, when a document spans journals, the clearing account on first
 * use. An empty result means every line was in a memo currency. */
static GPtrArray *
plan_by_currency(VenturePostingService *self, VentureDatabase *db, VentureJournal *header,
	GPtrArray *lines, VentureExchangePolicy *policy, GError **error)
{
	g_autoptr(GPtrArray) groups = g_ptr_array_new_with_free_func(posting_group_free);
	g_autoptr(GHashTable) routes = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	g_autoptr(GDateTime) when = NULL;
	g_autofree gchar *book = NULL;
	g_autofree gchar *memo = NULL;
	gint64 org = venture_entity_get_organization_id(VENTURE_ENTITY(header));
	gint64 clearing = 0;
	guint i;
	guint j;

	g_object_get(header, "occurred-at", &when, NULL);
	if (NULL == when)
		when = venture_time_now();
	if (NULL == lines)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION, "A journal needs at least two lines");
		return NULL;
	}
	for (i = 0; i < lines->len; i++)
	{
		VentureEntity *row = g_ptr_array_index(lines, i);
		g_autoptr(VentureMoney) amount = NULL;
		PostingGroup *group = NULL;
		const gchar *target;
		gpointer cached;
		VentureBookRoute route;

		if (!VENTURE_IS_JOURNAL_LINE(row))
		{
			g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION, "Expected journal lines");
			return NULL;
		}
		g_object_get(row, "amount", &amount, NULL);
		if (NULL == amount)
		{
			g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
				"Lines require nonnegative money, a debit/credit side and the journal's legal entity");
			return NULL;
		}
		if (g_hash_table_lookup_extended(routes, amount->currency, NULL, &cached))
			route = (VentureBookRoute)GPOINTER_TO_INT(cached);
		else
		{
			g_autofree gchar *answer_book = NULL;

			if (!venture_posting_service_route_currency(self, org, amount->currency, when,
				&route, &answer_book, error))
				return NULL;
			g_hash_table_insert(routes, g_strdup(amount->currency), GINT_TO_POINTER(route));
			if (NULL == book)
				book = g_steal_pointer(&answer_book);
		}
		if (VENTURE_BOOK_ROUTE_MEMO == route)
		{
			if (NULL == memo)
				memo = g_strdup(amount->currency);
			continue;
		}
		target = VENTURE_BOOK_ROUTE_SEPARATE == route ? amount->currency : book;
		for (j = 0; j < groups->len && NULL == group; j++)
			if (0 == g_strcmp0(((PostingGroup *)g_ptr_array_index(groups, j))->currency, target))
				group = g_ptr_array_index(groups, j);
		if (NULL == group)
		{
			group = g_new0(PostingGroup, 1);
			group->currency = g_strdup(target);
			group->book = VENTURE_BOOK_ROUTE_SEPARATE != route;
			group->lines = g_ptr_array_new_with_free_func(g_object_unref);
			g_ptr_array_add(groups, group);
		}
		g_ptr_array_add(group->lines, copy_record(row));
	}
	g_ptr_array_sort(groups, posting_group_order);
	for (i = 0; i < groups->len; i++)
	{
		PostingGroup *group = g_ptr_array_index(groups, i);
		g_autoptr(VentureMoney) net = NULL;
		g_autoptr(VentureMoney) magnitude = NULL;
		g_autoptr(VkLedgerClearing) settle = NULL;
		VentureJournalLine *line;

		/* One journal balances on its own or not at all: only a document
		 * that spans journals has anything to clear against. */
		if (groups->len < 2 && NULL == memo)
			break;
		net = group_net(group, policy, when, error);
		if (NULL == net)
			return NULL;
		/* The line that settles the net: |net| on the opposite side
		 * (vk_ledger_clearing), so every group nets to zero. */
		settle = vk_ledger_clearing(net->amount);
		if (VK_LEDGER_CLEARING_SETTLED == settle->tag)
			continue;
		if (groups->len < 2)
		{
			g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_BALANCE,
				"%s is a memo currency and is never posted; the %s lines left do not balance on their own",
				memo, group->currency);
			return NULL;
		}
		if (VK_LEDGER_CLEARING_POST != settle->tag)
		{
			g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION, "Amount magnitude overflows");
			return NULL;
		}
		if (0 == clearing)
		{
			clearing = clearing_account(db, org, when, error);
			if (0 == clearing)
				return NULL;
		}
		magnitude = venture_money_new(settle->u.post.amount, net->currency, net->exponent);
		line = venture_journal_line_new();
		g_object_set(line, "account-id", clearing, "amount", magnitude, "organization-id", org,
			"side", settle->u.post.debit ? VENTURE_LEDGER_SIDE_DEBIT : VENTURE_LEDGER_SIDE_CREDIT,
			"memo", "Currency clearing", NULL);
		g_ptr_array_add(group->lines, line);
	}
	return g_steal_pointer(&groups);
}

/* Posts a plan's journals in order. The caller holds the transaction. */
static GPtrArray *
post_plan(VenturePostingService *self, VentureJournal *header, GPtrArray *groups,
	VentureExchangePolicy *policy, const VentureActor *actor, GError **error)
{
	g_autoptr(GPtrArray) posted = g_ptr_array_new_with_free_func(g_object_unref);
	g_autofree gchar *key = NULL;
	guint i;

	g_object_get(header, "posting-key", &key, NULL);
	for (i = 0; i < groups->len; i++)
	{
		PostingGroup *group = g_ptr_array_index(groups, i);
		/* The first journal is the header itself; each other one is a new
		 * record with the same source and an identity of its own. */
		g_autoptr(VentureJournal) journal = VENTURE_JOURNAL(i == 0 ?
			copy_record(VENTURE_ENTITY(header)) : venture_entity_duplicate(VENTURE_ENTITY(header)));
		VentureJournal *result;

		g_object_set(journal, "currency", group->currency, NULL);
		/* The key is unique; the first journal keeps it so a retry of the
		 * whole document is still refused by it. */
		if (i > 0 && NULL != key && '\0' != *key)
		{
			g_autofree gchar *scoped = g_strdup_printf("%s:%s", key, group->currency);

			g_object_set(journal, "posting-key", scoped, NULL);
		}
		result = venture_posting_service_post(self, journal, group->lines,
			group->book ? policy : NULL, actor, error);
		if (NULL == result)
			return NULL;
		g_ptr_array_add(posted, result);
	}
	return g_steal_pointer(&posted);
}

GPtrArray *
venture_posting_service_post_by_currency(VenturePostingService *self, VentureJournal *header,
	GPtrArray *lines, const VentureActor *actor, GError **error)
{
	return venture_posting_service_post_by_currency_full(self, header, lines, FALSE, actor, NULL, error);
}

GPtrArray *
venture_posting_service_post_by_currency_full(VenturePostingService *self, VentureJournal *header,
	GPtrArray *lines, gboolean replace_memo, const VentureActor *actor, GPtrArray **out_movements,
	GError **error)
{
	g_autoptr(VentureDatabase) db = NULL;
	g_autoptr(VentureAccountingOperation) operation = NULL;
	g_autoptr(VentureExchangePolicy) policy = NULL;
	g_autoptr(GPtrArray) groups = NULL;
	g_autoptr(GPtrArray) posted = NULL;
	gint64 org;

	g_return_val_if_fail(VENTURE_IS_POSTING_SERVICE(self), NULL);
	g_return_val_if_fail(VENTURE_IS_JOURNAL(header), NULL);
	db = g_weak_ref_get(&self->database);
	if (!ledger_enabled(error) || NULL == db)
		return NULL;
	if (venture_entity_is_persisted(VENTURE_ENTITY(header)))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
			"New journals take unsaved lines; saved drafts post all their saved lines");
		return NULL;
	}
	org = venture_entity_get_organization_id(VENTURE_ENTITY(header));
	if (org <= 0)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
			"A journal requires a legal entity and accounting date");
		return NULL;
	}
	if (!resolve_bare_rows(db, VENTURE_ENTITY(header), org, lines, error))
		return NULL;
	policy = venture_rate_table_policy_new(db, org);
	operation = venture_accounting_operation_begin(db, "ledger.post_by_currency", VENTURE_ENTITY(header),
		lines, exchange_arguments(policy), org, actor, error);
	if (NULL == operation || !venture_database_begin(db, error))
		return NULL;
	groups = plan_by_currency(self, db, header, lines, policy, error);
	if (NULL == groups)
		goto fail;
	posted = post_plan(self, header, groups, policy, actor, error);
	if (NULL == posted)
		goto fail;
	/* A memo line on a holding is not dropped: it is the holding's
	 * movement, written in the same transaction as the journals, so a
	 * refusal of either leaves neither. */
	if (!venture_holdings_record_memo(db, header, lines, replace_memo, actor, out_movements, error))
		goto fail;
	if (!venture_database_commit(db, error) || !venture_accounting_operation_finish(operation, error))
		return NULL;
	return g_steal_pointer(&posted);
fail:
	venture_database_rollback(db);
	return NULL;
}

/* The accounting date of @source: @date_property when it is set, its
 * creation time otherwise, which never moves and so is a stable date. */
static GDateTime *
source_date(VentureEntity *source, const gchar *date_property)
{
	GDateTime *when = NULL;

	if (NULL != date_property && NULL != g_object_class_find_property(G_OBJECT_GET_CLASS(source), date_property))
		g_object_get(source, date_property, &when, NULL);
	if (NULL == when)
		g_object_get(source, "created-at", &when, NULL);
	return when;
}

/* The date property post_document has always used for a source it was
 * handed by name rather than by registration. */
static const gchar *
document_date_property(VentureEntity *source)
{
	return VENTURE_IS_INVOICE(source) ? "paid-at" : "occurred-at";
}

static VentureJournal *
document_header(VentureEntity *source, const gchar *rule_name, const gchar *date_property,
	GPtrArray *rows, GError **error)
{
	g_autoptr(VentureJournal) journal = venture_journal_new();
	g_autoptr(GDateTime) when = NULL;
	g_autoptr(VentureMoney) amount = NULL;
	g_autofree gchar *memo = venture_entity_get_display_name(source);

	if (rows->len == 0 || !VENTURE_IS_JOURNAL_LINE(g_ptr_array_index(rows, 0)))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION, "The posting rule returned no journal lines");
		return NULL;
	}
	when = source_date(source, date_property);
	g_object_get(g_ptr_array_index(rows, 0), "amount", &amount, NULL);
	g_object_set(journal, "source-type", venture_entity_get_entity_name(source),
		"source-id", venture_entity_get_id(source), "source-version", venture_entity_get_version(source),
		"organization-id", VENTURE_IS_ORGANIZATION(source) ? venture_entity_get_id(source) :
			venture_entity_get_organization_id(source),
		"occurred-at", when, "currency", NULL != amount ? amount->currency : NULL,
		"memo", memo, "rule-name", rule_name, NULL);
	return g_steal_pointer(&journal);
}

static GPtrArray *
build_document_lines(VenturePostingService *self, VentureDatabase *db,
	const gchar *name, VentureEntity *source, GError **error)
{
	g_autoptr(VenturePostingRule) rule = NULL;
	VenturePostingRule *registered = venture_posting_rule_registry_lookup(self->rules, name);

	if (NULL == registered)
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND, "No posting rule named %s", name);
		return NULL;
	}
	/* A rule may replace its registry entry while running. */
	rule = g_object_ref(registered);
	return venture_posting_rule_build_lines(rule, db, source, error);
}

VentureJournal *
venture_posting_service_post_document(VenturePostingService *self, const gchar *name,
	VentureEntity *source, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureAccountingOperation) operation = NULL;
	g_autoptr(VentureDatabase) db = g_weak_ref_get(&self->database);
	g_autoptr(VentureJournal) journal = NULL;
	g_autoptr(VentureJournal) posted = NULL;
	g_autoptr(VentureEntity) current = NULL;
	g_autoptr(GPtrArray) rows = NULL;
	g_autoptr(GPtrArray) existing = NULL;
	guint i;

	if (!ledger_enabled(error) || db == NULL) return NULL;
	operation = venture_accounting_operation_begin(db, "ledger.post_document", source, NULL,
		g_variant_new("(s)", name != NULL ? name : ""), venture_entity_get_organization_id(source), actor, error);
	if (operation == NULL) return NULL;
	if (!ledger_enabled(error) || NULL == db || !venture_database_begin(db, error))
		return NULL;
	current = required_record(db, G_OBJECT_TYPE(source), venture_entity_get_id(source), error);
	if (NULL == current)
		goto fail;
	/* Invoices are posted by issuance and allocation, never a second
	 * document rule over the same receipt. */
	if (VENTURE_IS_INVOICE(current))
	{
		permission_error(error);
		goto fail;
	}
	if (VENTURE_IS_SALE(current) && !venture_receivables_check_sale(db, current, error))
		goto fail;
	if (venture_entity_get_version(current) != venture_entity_get_version(source))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT, "The source document changed");
		goto fail;
	}
	rows = build_document_lines(self, db, name, current, error);
	if (NULL == rows)
		goto fail;
	journal = document_header(current, name, document_date_property(current), rows, error);
	if (NULL == journal)
		goto fail;
	existing = venture_posting_service_find_source(self, venture_entity_get_entity_name(current),
		venture_entity_get_id(current), venture_entity_get_organization_id(VENTURE_ENTITY(journal)), error);
	if (NULL == existing)
		goto fail;
	for (i = 0; i < existing->len; i++)
	{
		g_autofree gchar *rule_name = NULL;
		gint64 version;
		VentureJournalState state;

		g_object_get(g_ptr_array_index(existing, i), "rule-name", &rule_name,
			"source-version", &version, "state", &state, NULL);
		if (state != VENTURE_JOURNAL_DRAFT && g_strcmp0(rule_name, name) == 0 &&
			version == venture_entity_get_version(current))
		{
			g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_ALREADY_EXISTS, "This document version was already posted by this rule");
			goto fail;
		}
	}
	{
		g_autoptr(VentureExchangePolicy) policy = venture_rate_table_policy_new(db,
			venture_entity_get_organization_id(VENTURE_ENTITY(journal)));
		g_autoptr(GPtrArray) groups = plan_by_currency(self, db, journal, rows, policy, error);
		g_autoptr(GPtrArray) journals = NULL;

		if (NULL == groups)
			goto fail;
		if (0 == groups->len)
		{
			g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
				"Nothing to post: every amount on this %s is in a memo currency, which is never posted to the ledger",
				venture_entity_get_entity_name(current));
			goto fail;
		}
		journals = post_plan(self, journal, groups, policy, actor, error);
		if (NULL == journals)
			goto fail;
		/* The book journal, or the first separate one: callers that want
		 * every journal of the document ask find_source. */
		posted = g_object_ref(g_ptr_array_index(journals, 0));
	}
	if (!venture_database_commit(db, error) || !venture_accounting_operation_finish(operation, error))
		return NULL;
	return g_steal_pointer(&posted);
fail:
	venture_database_rollback(db);
	return NULL;
}

gboolean
venture_ledger_wrap_source(VentureDatabase *db, VentureEntity *entity)
{
	VenturePostingService *service = g_object_get_data(G_OBJECT(db), "venture-posting-service");

	if (venture_receivables_is_projection_write(db, entity))
		return FALSE;
	if (NULL != service && service->source_permit == entity)
	{
		service->source_permit = NULL;
		return FALSE;
	}
	/* The registry decides which saves post; there is no list of types
	 * here, so a module's or a plugin's record posts the day it registers. */
	if (NULL == service)
		service = venture_database_get_posting_service(db);
	return NULL != lookup_source(service, G_OBJECT_TYPE(entity)) && ledger_enabled(NULL);
}

static gboolean
same_posting(VentureJournal *a, GPtrArray *a_rows, VentureEntity *b, GPtrArray *b_rows)
{
	g_autoptr(GDateTime) a_date = NULL;
	g_autoptr(GDateTime) b_date = NULL;
	guint i;

	if (a_rows->len != b_rows->len ||
		venture_entity_get_organization_id(VENTURE_ENTITY(a)) != venture_entity_get_organization_id(b))
		return FALSE;
	g_object_get(a, "occurred-at", &a_date, NULL);
	g_object_get(b, "occurred-at", &b_date, NULL);
	if (NULL == a_date || NULL == b_date || !g_date_time_equal(a_date, b_date))
		return FALSE;
	for (i = 0; i < a_rows->len; i++)
	{
		g_autoptr(VentureMoney) a_money = NULL;
		g_autoptr(VentureMoney) b_money = NULL;
		gint64 a_account;
		gint64 b_account;
		VentureLedgerSide a_side;
		VentureLedgerSide b_side;

		g_object_get(g_ptr_array_index(a_rows, i), "amount", &a_money, "account-id", &a_account, "side", &a_side, NULL);
		g_object_get(g_ptr_array_index(b_rows, i), "amount", &b_money, "account-id", &b_account, "side", &b_side, NULL);
		if (a_account != b_account || a_side != b_side || !venture_money_equal(a_money, b_money))
			return FALSE;
	}
	return TRUE;
}

/*
 * Whether a stored record left anything in the books under its rule: a
 * posted journal or a memo movement. Asked before the transaction, only
 * for a save that does not post, to decide whether it needs the posting
 * boundary's consent -- a draft that never posted must stay writable
 * without it.
 */
static gboolean
source_left_trace(VenturePostingService *self, VentureDatabase *db, const LedgerSource *source,
	VentureEntity *entity, gboolean *out_trace, GError **error)
{
	g_autoptr(VentureEntity) stored = NULL;
	g_autoptr(GPtrArray) journals = NULL;
	const gchar *name = venture_entity_get_entity_name(entity);
	gint64 org;
	guint i;

	*out_trace = FALSE;
	stored = venture_database_get(db, G_OBJECT_TYPE(entity), venture_entity_get_id(entity), error);
	if (NULL == stored)
		return NULL == error || NULL == *error;
	org = venture_entity_get_organization_id(stored);
	if (org <= 0)
		return TRUE;
	journals = venture_posting_service_find_source(self, name, venture_entity_get_id(stored), org, error);
	if (NULL == journals)
		return FALSE;
	for (i = 0; i < journals->len && !*out_trace; i++)
	{
		g_autofree gchar *rule = NULL;
		VentureJournalState state;

		g_object_get(g_ptr_array_index(journals, i), "state", &state, "rule-name", &rule, NULL);
		*out_trace = VENTURE_JOURNAL_POSTED == state && 0 == g_strcmp0(rule, source->rule_name);
	}
	if (*out_trace)
		return TRUE;
	return venture_holdings_source_has_memo(db, org, name, venture_entity_get_id(stored),
		source->rule_name, out_trace, error);
}

/*
 * A saved version that posts nothing -- not postable, or its rule built no
 * lines -- takes back whatever an earlier version put in the books: every
 * journal still posted under the rule is reversed, and every memo movement
 * the rule wrote is removed. The books then match the document, which is
 * now in them for nothing. A record that never posted finds nothing to
 * take back, and this writes nothing.
 */
static gboolean
unpost_source(VenturePostingService *self, VentureDatabase *db, const LedgerSource *source,
	VentureEntity *previous, VentureEntity *copy, const VentureActor *actor, GError **error)
{
	g_autoptr(GPtrArray) existing = NULL;
	g_autoptr(GDateTime) when = NULL;
	const gchar *name = venture_entity_get_entity_name(copy);
	gint64 org;
	guint i;

	if (NULL == previous)
		return TRUE;
	org = venture_entity_get_organization_id(previous);
	if (org <= 0)
		return TRUE;
	existing = venture_posting_service_find_source(self, name, venture_entity_get_id(copy), org, error);
	if (NULL == existing)
		return FALSE;
	when = source_date(copy, source->date_property);
	for (i = 0; i < existing->len; i++)
	{
		VentureEntity *old = g_ptr_array_index(existing, i);
		g_autofree gchar *old_rule = NULL;
		g_autoptr(GDateTime) old_when = NULL;
		g_autoptr(VentureJournal) reversed = NULL;
		VentureJournalState state;

		g_object_get(old, "state", &state, "rule-name", &old_rule, "occurred-at", &old_when, NULL);
		if (state != VENTURE_JOURNAL_POSTED || g_strcmp0(old_rule, source->rule_name) != 0)
			continue;
		/* As a correction: a reversal cannot precede what it reverses. */
		reversed = venture_posting_service_reverse(self, venture_entity_get_id(old),
			g_date_time_compare(when, old_when) < 0 ? old_when : when,
			"Source document no longer posts", actor, error);
		if (NULL == reversed)
			return FALSE;
	}
	/* The movements are cleared where they were written, which is the
	 * organization of the version that wrote them. */
	return venture_holdings_clear_memo(db, org, name, venture_entity_get_id(copy),
		source->rule_name, actor, error);
}

gboolean
venture_ledger_save_source(VentureDatabase *db, VentureEntity *entity,
	const VentureActor *actor, GError **error)
{
	g_autoptr(VentureAccountingOperation) operation = NULL;
	VenturePostingService *self = venture_database_get_posting_service(db);
	const LedgerSource *source = lookup_source(self, G_OBJECT_TYPE(entity));
	g_autoptr(VentureEntity) copy = copy_record(entity);
	g_autoptr(VentureEntity) previous = NULL;
	g_autoptr(GPtrArray) existing = NULL;
	g_autoptr(GPtrArray) rows = NULL;
	g_autoptr(VentureJournal) draft = NULL;
	g_autoptr(GPtrArray) posted = NULL;
	g_autoptr(GPtrArray) groups = NULL;
	g_autoptr(GPtrArray) current = NULL;
	g_autoptr(VentureExchangePolicy) policy = NULL;
	/* The record's type names its journals' source; the registration
	 * names the rule that builds them. Built-ins use one word for both. */
	const gchar *name = venture_entity_get_entity_name(entity);
	const gchar *rule;
	g_autofree gchar *source_uuid = g_strdup(venture_entity_get_uuid(entity));
	gboolean postable;
	gboolean changed;
	gboolean saved;
	gboolean undone = FALSE;
	guint i;

	if (NULL == source)
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
			"Saves of %s do not post", G_OBJECT_TYPE_NAME(entity));
		return FALSE;
	}
	rule = source->rule_name;
	if (g_hash_table_contains(self->active_sources, source_uuid))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT, "This source is already being posted");
		return FALSE;
	}
	postable = source_postable(source, entity);
	/* A save that posts, or that takes back what an earlier version
	 * posted, crosses the consent boundary. A draft that never posted and
	 * still does not stays writable without it. */
	{
		gboolean needs_consent = postable;

		if (!needs_consent && venture_entity_is_persisted(entity) &&
			0 == (source->flags & VENTURE_LEDGER_SOURCE_REFUSE_UNPOST) &&
			!source_left_trace(self, db, source, entity, &needs_consent, error))
			return FALSE;
		if (needs_consent)
		{
			operation = venture_accounting_operation_begin(db, "ledger.save_source", entity, NULL, NULL,
				venture_entity_get_organization_id(entity), actor, error);
			if (operation == NULL) return FALSE;
		}
	}
	if (!venture_database_begin(db, error))
		return FALSE;
	g_hash_table_add(self->active_sources, g_strdup(source_uuid));
	if (venture_entity_is_persisted(entity))
		previous = venture_database_get(db, G_OBJECT_TYPE(entity), venture_entity_get_id(entity), error);
	if (NULL != error && NULL != *error)
		goto fail;
	/* Reject loss of a posted amount before any source write or callback. */
	if (!postable && previous != NULL && 0 != (source->flags & VENTURE_LEDGER_SOURCE_REFUSE_UNPOST) &&
		source_postable(source, previous))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION, "A posted source cannot lose its amount");
		goto fail;
	}
	/* The permit is set and consumed under the writer turn, so no other
	 * writer can see or change it while this save yields on a statement
	 * (VENTURE #98 step 5). Given back on both paths. */
	venture_database_turn_take(db);
	self->source_permit = copy;
	saved = venture_database_save(db, copy, actor, error);
	if (!saved)
		self->source_permit = NULL;
	venture_database_turn_give(db);
	if (!saved)
		goto fail;
	/* Incomplete operational records are not postable yet. Once one is,
	 * every save is held to the posting rules, regardless of surface; one
	 * that stops being postable takes back what it posted. */
	if (!source_postable(source, copy))
	{
		if (!unpost_source(self, db, source, previous, copy, actor, error))
			goto fail;
		goto commit;
	}
	rows = build_document_lines(self, db, rule, copy, error);
	if (NULL == rows)
		goto fail;
	if (0 == rows->len)
	{
		/* A rule that builds nothing takes the record out of the books
		 * just as a version that is not postable does, and a type that
		 * refuses to lose a posted amount refuses this too. Judged on
		 * what the earlier version left, so a record whose every version
		 * built nothing stays editable. */
		if (previous != NULL && 0 != (source->flags & VENTURE_LEDGER_SOURCE_REFUSE_UNPOST))
		{
			gboolean trace = FALSE;

			if (!source_left_trace(self, db, source, copy, &trace, error))
				goto fail;
			if (trace)
			{
				g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
					"A posted source cannot lose its amount");
				goto fail;
			}
		}
		if (!unpost_source(self, db, source, previous, copy, actor, error))
			goto fail;
		goto commit;
	}
	draft = document_header(copy, rule, source->date_property, rows, error);
	if (NULL == draft)
		goto fail;
	/*
	 * Whether the document changed financially: its lines as the previous
	 * version would build them today against its lines now -- accounts,
	 * sides, original amounts, date. Both are built under today's rule, so
	 * a rate recorded since, a treatment changed since, or a plan that now
	 * splits into a different number of journals is not by itself a
	 * change. A version that cannot be built (not postable yet, no lines,
	 * a reference since removed) is one. This is why a rule must be pure:
	 * it is built twice on every save.
	 */
	{
		gboolean unchanged = FALSE;

		if (NULL != previous && source_postable(source, previous))
		{
			g_autoptr(GError) local = NULL;
			g_autoptr(GPtrArray) old_rows = build_document_lines(self, db, rule, previous, &local);
			g_autoptr(VentureJournal) old_draft = NULL;

			if (NULL != old_rows && old_rows->len > 0)
				old_draft = document_header(previous, rule, source->date_property, old_rows, &local);
			unchanged = NULL != old_draft &&
				same_posting(draft, rows, VENTURE_ENTITY(old_draft), old_rows);
		}
		changed = !unchanged;
	}
	policy = venture_rate_table_policy_new(db, venture_entity_get_organization_id(VENTURE_ENTITY(draft)));
	groups = plan_by_currency(self, db, draft, rows, policy, error);
	if (NULL == groups)
		goto fail;
	existing = venture_posting_service_find_source(self, name, venture_entity_get_id(copy),
		NULL != previous ? venture_entity_get_organization_id(previous) :
			venture_entity_get_organization_id(copy), error);
	if (NULL == existing)
		goto fail;
	current = g_ptr_array_new_with_free_func(g_object_unref);
	for (i = 0; i < existing->len; i++)
	{
		VentureEntity *old = g_ptr_array_index(existing, i);
		g_autofree gchar *old_rule = NULL;
		VentureJournalState state;

		g_object_get(old, "state", &state, "rule-name", &old_rule, NULL);
		if (state == VENTURE_JOURNAL_POSTED && g_strcmp0(old_rule, rule) == 0)
			g_ptr_array_add(current, g_object_ref(old));
		else if (state == VENTURE_JOURNAL_REVERSED && g_strcmp0(old_rule, rule) == 0)
			undone = TRUE;
	}
	/* Unchanged and already in the books -- as journals or as holding
	 * movements -- is left exactly as it is: history is not rewritten by
	 * a save that only changed the notes, whatever rate or treatment was
	 * recorded since. So is one whose journal somebody reversed by hand:
	 * posting it again would undo that decision without a word, and only
	 * a change to what the document says asks for new books. A document
	 * that left no trace (the ledger was off when it was saved) posts
	 * now. */
	if (!changed)
	{
		gboolean memo_written = FALSE;

		if (!venture_holdings_source_has_memo(db,
			venture_entity_get_organization_id(VENTURE_ENTITY(draft)), name,
			venture_entity_get_id(copy), rule, &memo_written, error))
			goto fail;
		if (current->len > 0 || undone || memo_written)
			goto commit;
	}
	/* Memo lines on a holding become its movements, replacing what an
	 * earlier save of this document wrote, so an edited amount moves the
	 * holding once. A document an earlier treatment journaled is reversed
	 * below like any changed one, so its memo lines are only ever counted
	 * once. */
	if (!venture_holdings_record_memo(db, draft, rows, TRUE, actor, NULL, error))
		goto fail;
	/* The journals already posted are the plan's, one for one: only the
	 * memo part changed, and the journals stand. */
	if (current->len == groups->len)
	{
		gboolean same = TRUE;

		for (i = 0; i < current->len && same; i++)
		{
			g_autoptr(GPtrArray) old_rows = journal_lines(db,
				venture_entity_get_id(g_ptr_array_index(current, i)), error);

			if (NULL == old_rows)
				goto fail;
			same = same_posting(draft, ((PostingGroup *)g_ptr_array_index(groups, i))->lines,
				g_ptr_array_index(current, i), old_rows);
		}
		if (same)
			goto commit;
	}
	for (i = 0; i < current->len; i++)
	{
		VentureEntity *old = g_ptr_array_index(current, i);
		g_autoptr(GDateTime) when = NULL;
		g_autoptr(GDateTime) old_when = NULL;
		g_autoptr(VentureJournal) reversed = NULL;

		g_object_get(draft, "occurred-at", &when, NULL);
		g_object_get(old, "occurred-at", &old_when, NULL);
		/* Correcting an earlier accounting date cannot place the reversal
		 * before the original. Both date checks still run through signals. */
		reversed = venture_posting_service_reverse(self, venture_entity_get_id(old),
			g_date_time_compare(when, old_when) < 0 ? old_when : when,
			"Source document correction", actor, error);
		if (NULL == reversed)
			goto fail;
	}
	/* Every amount now in a memo currency: the old journals are reversed
	 * and the movements above are the whole of it. */
	if (0 == groups->len)
		goto commit;
	posted = post_plan(self, draft, groups, policy, actor, error);
	if (NULL == posted)
		goto fail;
commit:
	g_hash_table_remove(self->active_sources, source_uuid);
	if (!venture_database_commit(db, error) || (operation != NULL && !venture_accounting_operation_finish(operation, error)))
		return FALSE;
	venture_entity_copy_properties_from(entity, copy, FALSE);
	return TRUE;
fail:
	g_hash_table_remove(self->active_sources, source_uuid);
	venture_database_rollback(db);
	return FALSE;
}

gboolean
venture_posting_service_post_entries(VenturePostingService *self, GPtrArray *entries,
	VentureExchangePolicy *policy, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureAccountingOperation) operation = NULL;
	g_autoptr(VentureDatabase) db = g_weak_ref_get(&self->database);
	g_autoptr(VentureJournal) draft = venture_journal_new();
	g_autoptr(VentureJournal) posted = NULL;
	g_autoptr(GPtrArray) rows = g_ptr_array_new_with_free_func(g_object_unref);
	g_autofree gchar *transaction = NULL;
	g_autofree gchar *source_type = NULL;
	g_autofree gchar *posting_key = NULL;
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(VentureEntity) existing = NULL;
	g_autoptr(GDateTime) when = NULL;
	gint64 source_id;
	gint64 org;
	guint i;
	gboolean dated;
	VentureEntity *first;

	if (!ledger_enabled(error) || NULL == db)
		return FALSE;
	if (NULL == entries || entries->len == 0 || !VENTURE_IS_LEDGER_ENTRY(g_ptr_array_index(entries, 0)))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION, "A batch needs ledger-entry-shaped inputs");
		return FALSE;
	}
	first = g_ptr_array_index(entries, 0);

	org = venture_entity_get_organization_id(first);
	if (!resolve_bare_rows(db, NULL, org, entries, error))
		return FALSE;
	g_object_get(first, "transaction-id", &transaction, "source-type", &source_type,
		"source-id", &source_id, "occurred-at", &when, NULL);
	dated = NULL != when;
	if (NULL == transaction || '\0' == *transaction)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION, "A batch needs a stable transaction-id");
		return FALSE;
	}
	operation = venture_accounting_operation_begin(db, "ledger.post_entries", first, entries,
		exchange_arguments(policy), org, actor, error);
	if (operation == NULL || !approved_exchange_policy(db, policy, org, error)) return FALSE;
	if (!venture_database_begin(db, error))
		return FALSE;
	posting_key = g_strdup_printf("%" G_GINT64_FORMAT ":%s", org, transaction);
	query = venture_query_new(VENTURE_TYPE_JOURNAL);
	venture_query_set_include_deleted(query, TRUE);
	venture_query_add_filter_string(query, "posting-key", VENTURE_FILTER_OP_EQ, posting_key, NULL);
	existing = venture_database_find_one(db, query, error);
	if (NULL != existing)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_ALREADY_EXISTS, "This batch was already posted");
		goto fail;
	}
	if (NULL != error && NULL != *error)
		goto fail;
	if (NULL == when)
		when = venture_time_now();
	/* Old manual batches had no source. File these against the actual legal
	 * entity rather than inventing a document type or an unresolvable id. */
	if (NULL == source_type || '\0' == *source_type)
	{
		g_free(source_type);
		source_type = g_strdup("organization");
		source_id = org;
	}
	for (i = 0; i < entries->len; i++)
	{
		VentureEntity *entry = g_ptr_array_index(entries, i);
		g_autoptr(VentureJournalLine) row = venture_journal_line_new();
		g_autoptr(VentureMoney) amount = NULL;
		g_autofree gchar *txn = NULL;
		g_autofree gchar *memo = NULL;
		g_autofree gchar *row_source = NULL;
		g_autoptr(GDateTime) row_date = NULL;
		gint64 row_source_id;
		gint64 acct;
		VentureLedgerSide side;

		if (!VENTURE_IS_LEDGER_ENTRY(entry))
		{
			g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION, "Expected ledger-entry-shaped inputs");
			goto fail;
		}
		g_object_get(entry, "source-type", &row_source, "source-id", &row_source_id,
			"occurred-at", &row_date, "transaction-id", &txn, "amount", &amount,
			"account-id", &acct, "side", &side, "memo", &memo, NULL);
		if (NULL == row_source || '\0' == *row_source)
		{
			g_free(row_source);
			row_source = g_strdup("organization");
			row_source_id = org;
		}
		if (venture_entity_is_persisted(entry) || org != venture_entity_get_organization_id(entry) ||
			g_strcmp0(txn, transaction) != 0 || g_strcmp0(row_source, source_type) != 0 ||
			row_source_id != source_id || (NULL != row_date) != dated ||
			(NULL != row_date && !g_date_time_equal(row_date, when)))
		{
			g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
				"A batch must contain new lines for one transaction, legal entity, source and date");
			goto fail;
		}
		if (i == 0)
		{
			g_autofree gchar *book = NULL;
			if (NULL != policy)
			{
				g_autoptr(VentureEntity) organization = required_record(db, VENTURE_TYPE_ORGANIZATION, org, error);
				if (NULL == organization)
					goto fail;
				g_object_get(organization, "default-currency", &book, NULL);
			}
			if (NULL == book || '\0' == *book)
			{
				g_free(book);
				book = g_strdup(NULL != amount ? amount->currency : NULL);
			}
			g_object_set(draft, "currency", book, NULL);
		}
		g_object_set(row, "amount", amount, "account-id", acct, "side", side,
			"memo", memo, "organization-id", org, NULL);
		g_ptr_array_add(rows, g_steal_pointer(&row));
	}
	g_object_set(draft, "organization-id", org, "occurred-at", when, "source-type", source_type,
		"source-id", source_id, "memo", transaction, "posting-key", posting_key,
		"tax-book", g_strcmp0(source_type, "tax_depreciation_entry") == 0, NULL);
	posted = venture_posting_service_post(self, draft, rows, policy, actor, error);
	if (NULL == posted)
		goto fail;
	return venture_database_commit(db, error) && venture_accounting_operation_finish(operation, error);
fail:
	venture_database_rollback(db);
	return FALSE;
}

gboolean
venture_ledger_post_legacy(VentureDatabase *db, GPtrArray *entries,
	const VentureActor *actor, GError **error)
{
	return venture_posting_service_post_entries(venture_database_get_posting_service(db),
		entries, NULL, actor, error);
}
