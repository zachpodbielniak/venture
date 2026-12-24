/*
 * venture-confirmation-store.c - Changes proposed but not yet made
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "venture.h"

#include <string.h>

/* ==========================================================================
 * One staged change
 * ========================================================================== */

struct _VentureConfirmation
{
	GObject parent_instance;

	gchar				*id;
	gchar				*summary;
	gchar				*origin;
	gchar				*via;
	gchar				*prompt;
	VentureActorKind		 origin_kind;
	VentureAuditAction		 action;
	JsonNode			*diff;
	VentureConfirmationState	 state;
	GDateTime			*created_at;
	GDateTime			*expires_at;

	/*
	 * The record with the change already applied in memory, held until a
	 * decision is made. Staging the object rather than the instruction
	 * means approval cannot re-interpret the request differently from
	 * what the diff showed.
	 *
	 * @original is the row as it stood when this was staged. It is what
	 * makes a stale approval explainable: on a conflict it is compared
	 * against the row as it is now, so the refusal can name the fields
	 * somebody else moved instead of saying only that something did.
	 */
	VentureEntity			*staged;
	VentureEntity			*original;
	gint64 proposer_user_id;
	gint64 proposer_token_id;
	gboolean activity_completion;
	gint64 deal_stage_id;
	gchar *deal_move_note;
	/* A staged sequence enrollment transition (pause, resume, exit or
	 * goal) and its reason: approval makes it through the sequence
	 * service, as the direct call does. */
	gchar *sequence_action;
	gchar *sequence_reason;
	gchar *record_action;
	GHashTable *parameters;

	/*
	 * Set when a later attempt at the same change was folded into this
	 * card instead of getting one of its own. It is how a caller learns
	 * that the id it was handed is one that already existed.
	 */
	gboolean restaged;

	/* A staged invoice create whose body said "send": approval saves
	 * and sends it, as the direct write would have. */
	gboolean send;

	/* The record approval wrote, once it has: what the approve reply
	 * names, so a caller learns the id of the record it asked for. */
	VentureEntity *result;

	/* A staged composition: the document type ("invoice" or "quote") and
	 * its organization. The composer's JSON is the diff, and approval
	 * hands it to the composer a direct call would have reached. */
	gchar *compose;
	gint64 compose_organization;

	/*
	 * Set while an approval is applying this change (VENTURE #98). The
	 * action behind it can wait on a provider -- an OCR engine, a
	 * payment processor -- and since every request answers on a fiber,
	 * that wait yields to the main loop. Another request then runs before
	 * the first approval has finished. The flag is the claim: it is set
	 * before the change is applied, on the main thread and without a
	 * yield in between, so a second approval, a rejection, a sweep or a
	 * restage that runs during the wait sees it and leaves the card to
	 * the approval that holds it.
	 */
	gboolean applying;

	/*
	 * The repository the store that made this belongs to, so the JSON can
	 * say whose token asked. Weak: the database owns the store and the
	 * store owns this, and a strong reference back would be a cycle.
	 */
	GWeakRef database;
};

G_DEFINE_FINAL_TYPE(VentureConfirmation, venture_confirmation, G_TYPE_OBJECT)

static void
venture_confirmation_finalize(GObject *object)
{
	VentureConfirmation *self;

	self = VENTURE_CONFIRMATION(object);

	g_clear_pointer(&self->id, g_free);
	g_clear_pointer(&self->summary, g_free);
	g_clear_pointer(&self->origin, g_free);
	g_clear_pointer(&self->via, g_free);
	g_clear_pointer(&self->prompt, g_free);
	g_clear_pointer(&self->diff, json_node_unref);
	g_clear_pointer(&self->created_at, g_date_time_unref);
	g_clear_pointer(&self->expires_at, g_date_time_unref);
	g_clear_object(&self->staged);
	g_clear_object(&self->original);
	g_clear_object(&self->result);
	g_free(self->deal_move_note);
	g_free(self->sequence_action);
	g_free(self->sequence_reason);
	g_free(self->record_action);
	g_free(self->compose);
	g_clear_pointer(&self->parameters, g_hash_table_unref);
	g_weak_ref_clear(&self->database);

	G_OBJECT_CLASS(venture_confirmation_parent_class)->finalize(object);
}

static void
venture_confirmation_class_init(VentureConfirmationClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = venture_confirmation_finalize;
}

static void
venture_confirmation_init(VentureConfirmation *self)
{
	self->state = VENTURE_CONFIRMATION_STATE_PENDING;
	self->origin_kind = VENTURE_ACTOR_KIND_SYSTEM;
	g_weak_ref_init(&self->database, NULL);
}

const gchar *
venture_confirmation_get_id(VentureConfirmation *self)
{
	g_return_val_if_fail(VENTURE_IS_CONFIRMATION(self), NULL);

	return self->id;
}

const gchar *
venture_confirmation_get_summary(VentureConfirmation *self)
{
	g_return_val_if_fail(VENTURE_IS_CONFIRMATION(self), NULL);

	return self->summary;
}

JsonNode *
venture_confirmation_get_diff(VentureConfirmation *self)
{
	g_return_val_if_fail(VENTURE_IS_CONFIRMATION(self), NULL);

	return self->diff;
}

GType
venture_confirmation_get_entity_type(VentureConfirmation *self)
{
	g_return_val_if_fail(VENTURE_IS_CONFIRMATION(self), G_TYPE_INVALID);

	if (NULL == self->staged)
		return G_TYPE_INVALID;

	return G_OBJECT_TYPE(self->staged);
}

VentureEntity *
venture_confirmation_get_result(VentureConfirmation *self)
{
	g_return_val_if_fail(VENTURE_IS_CONFIRMATION(self), NULL);

	return self->result;
}

JsonNode *
venture_confirmation_to_json(VentureConfirmation *self)
{
	return venture_confirmation_to_json_with_names(self, NULL);
}

JsonNode *
venture_confirmation_to_json_with_names(
	VentureConfirmation	*self,
	VentureActorNames	*names
){
	g_autoptr(JsonBuilder) builder = NULL;
	g_autoptr(VentureActorNames) own_names = NULL;
	g_autoptr(VentureConfirmation) held = NULL;
	const gchar *username;
	gboolean token_origin;

	g_return_val_if_fail(VENTURE_IS_CONFIRMATION(self), NULL);

	/* The lookup below reads the database and may yield, and whoever runs
	 * then may decide this card, which drops it from the queue. */
	held = g_object_ref(self);

	/*
	 * Whose token asked, for the reader of the current scope. A caller
	 * listing many shares one cache; one card alone makes its own, and
	 * only when there is a token to ask about.
	 */
	username = NULL;
	token_origin = (0 != venture_actor_names_parse_token(self->origin));

	if (token_origin)
	{
		if (NULL == names)
		{
			g_autoptr(VentureDatabase) database = NULL;

			database = g_weak_ref_get(&self->database);

			if (NULL != database)
				own_names = venture_actor_names_new(database);

			names = own_names;
		}

		if (NULL != names)
			username = venture_actor_names_lookup(names, self->origin);
	}

	builder = json_builder_new();
	json_builder_begin_object(builder);

	json_builder_set_member_name(builder, "id");
	json_builder_add_string_value(builder, self->id);

	json_builder_set_member_name(builder, "summary");
	json_builder_add_string_value(builder, self->summary);

	json_builder_set_member_name(builder, "action");
	json_builder_add_string_value(builder,
		self->record_action ? "action" : venture_enum_to_nick(VENTURE_TYPE_AUDIT_ACTION, (gint)self->action));
	if (self->record_action)
	{
		json_builder_set_member_name(builder, "action_name");
		json_builder_add_string_value(builder, self->record_action);
	}

	/* Present only when true: a fresh card has nothing to say here. */
	if (self->restaged)
	{
		json_builder_set_member_name(builder, "restaged");
		json_builder_add_boolean_value(builder, TRUE);
	}

	json_builder_set_member_name(builder, "state");
	json_builder_add_string_value(builder,
		venture_enum_to_nick(VENTURE_TYPE_CONFIRMATION_STATE,
		                     (gint)self->state));

	/*
	 * The type, the record and its label, so somebody reading this in
	 * another program can decide without the request that produced it.
	 * A decision inbox in another process is the intended reader and it
	 * cannot go and look at the HTTP call.
	 */
	if (NULL != self->staged)
	{
		g_autofree gchar *label = NULL;

		json_builder_set_member_name(builder, "type");
		json_builder_add_string_value(builder,
			venture_entity_get_entity_name(self->staged));

		label = venture_entity_get_display_name(self->staged);
		json_builder_set_member_name(builder, "label");
		json_builder_add_string_value(builder, label);

		/* Absent rather than zero for a creation: there is no record
		 * yet, and a client that read 0 as an id would go looking. */
		if (0 != venture_entity_get_id(self->staged))
		{
			json_builder_set_member_name(builder, "record_id");
			json_builder_add_int_value(builder,
				venture_entity_get_id(self->staged));
		}
	}

	/*
	 * Who asked, and how. The prompt behind an assistant-staged change is
	 * deliberately *not* here: this endpoint is open to any viewer, and a
	 * prompt is the text of somebody's private chat thread. It reaches
	 * the audit trail instead, which is where "why did this change"
	 * belongs.
	 */
	json_builder_set_member_name(builder, "origin");
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "kind");
	json_builder_add_string_value(builder,
		venture_enum_to_nick(VENTURE_TYPE_ACTOR_KIND, (gint)self->origin_kind));
	json_builder_set_member_name(builder, "name");
	json_builder_add_string_value(builder, self->origin);

	/* Beside "name", never instead of it: clawtilla routes a decision by
	 * matching "name" against whoami's actor. */
	if (NULL != username)
	{
		json_builder_set_member_name(builder, "username");
		json_builder_add_string_value(builder, username);
	}

	/* Stable ids, so a client need not parse "API token #N". token_id is
	 * not secret: name already says it. user_id follows exactly the rule
	 * that decides username: a token's owner only when the reader may know
	 * who that is, a person's own id always. */
	if (self->proposer_token_id > 0)
	{
		json_builder_set_member_name(builder, "token_id");
		json_builder_add_int_value(builder, self->proposer_token_id);
	}

	if (self->proposer_user_id > 0 && (!token_origin || NULL != username))
	{
		json_builder_set_member_name(builder, "user_id");
		json_builder_add_int_value(builder, self->proposer_user_id);
	}

	/* The record's organization: the reader can already read the staged
	 * record, which is how they see the card at all. */
	if (NULL != self->staged && venture_entity_get_organization_id(self->staged) > 0)
	{
		json_builder_set_member_name(builder, "organization_id");
		json_builder_add_int_value(builder,
			venture_entity_get_organization_id(self->staged));
	}

	json_builder_set_member_name(builder, "via");
	json_builder_add_string_value(builder, self->via);
	json_builder_end_object(builder);

	if (NULL != self->diff)
	{
		json_builder_set_member_name(builder, "diff");
		json_builder_add_value(builder, json_node_ref(self->diff));
	}

	if (NULL != self->created_at)
	{
		g_autofree gchar *text = NULL;

		text = venture_time_to_string(self->created_at);
		json_builder_set_member_name(builder, "created_at");
		json_builder_add_string_value(builder, text);
	}

	if (NULL != self->expires_at)
	{
		g_autofree gchar *text = NULL;

		text = venture_time_to_string(self->expires_at);
		json_builder_set_member_name(builder, "expires_at");
		json_builder_add_string_value(builder, text);
	}

	json_builder_end_object(builder);

	return json_builder_get_root(builder);
}

/* ==========================================================================
 * The queue
 * ========================================================================== */

struct _VentureConfirmationStore
{
	GObject parent_instance;

	VentureDatabase	*database;
	gint64		 ttl_seconds;
	gint64		 limit;

	/* Confirmation id -> VentureConfirmation. */
	GHashTable	*pending;
};

G_DEFINE_FINAL_TYPE(VentureConfirmationStore, venture_confirmation_store,
                    G_TYPE_OBJECT)

static void
venture_confirmation_store_finalize(GObject *object)
{
	VentureConfirmationStore *self;

	self = VENTURE_CONFIRMATION_STORE(object);

	g_clear_pointer(&self->pending, g_hash_table_unref);
	g_clear_object(&self->database);

	G_OBJECT_CLASS(venture_confirmation_store_parent_class)->finalize(object);
}

static void
venture_confirmation_store_class_init(VentureConfirmationStoreClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = venture_confirmation_store_finalize;
}

static void
venture_confirmation_store_init(VentureConfirmationStore *self)
{
	self->pending = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                                      g_object_unref);
}

VentureConfirmationStore *
venture_confirmation_store_new(
	VentureDatabase	*database,
	gint64		 ttl_seconds,
	gint64		 limit
){
	VentureConfirmationStore *self;

	g_return_val_if_fail(VENTURE_IS_DATABASE(database), NULL);

	self = g_object_new(VENTURE_TYPE_CONFIRMATION_STORE, NULL);
	self->database = g_object_ref(database);
	self->ttl_seconds = (ttl_seconds > 0) ? ttl_seconds : 3600;
	self->limit = (limit > 0) ? limit : 0;

	return self;
}

/*
 * Drops everything that has run out of time.
 *
 * An entry is *removed*, not merely marked, and that is the difference
 * between a queue and a leak: the previous implementation flipped the state
 * to expired and left the object in the table, so a server left running for
 * a month accumulated every change nobody ever answered. Nothing reads an
 * expired confirmation -- it cannot be approved, and its staged object is
 * pinned to a version the row has almost certainly moved past.
 */
static void
venture_confirmation_store_sweep(VentureConfirmationStore *self)
{
	g_autoptr(GDateTime) now = NULL;
	GHashTableIter iter;
	gpointer value;

	now = venture_time_now();

	g_hash_table_iter_init(&iter, self->pending);

	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
		VentureConfirmation *confirmation;

		confirmation = value;

		/* A card being applied is decided already: it is removed by
		 * the approval that holds it, not by the clock. */
		if (confirmation->applying)
			continue;

		if ((NULL != confirmation->expires_at) &&
		    (g_date_time_compare(now, confirmation->expires_at) >= 0))
		{
			confirmation->state = VENTURE_CONFIRMATION_STATE_EXPIRED;
			g_hash_table_iter_remove(&iter);
		}
	}
}

/*
 * Serializes a create's diff for comparison with another.
 *
 * A create's diff is the whole new record, and a new record carries values
 * the object generated for itself: a uuid and the created and updated
 * timestamps. Two attempts at the same create always differ in those, so
 * compared whole the "identical retry" could never be identical. They are
 * dropped from a copy; every field the caller supplied stays in.
 *
 * Returns: (transfer full) (nullable): the diff as compact JSON
 */
static gchar *
venture_confirmation_diff_fingerprint(JsonNode *diff)
{
	g_autoptr(JsonNode) copy = NULL;
	g_autofree gchar *text = NULL;
	JsonObject *object;

	if (NULL == diff)
		return NULL;

	/* json-glib has no deep copy, and removing members from the shared
	 * tree would edit the diff the approver sees; a round trip through
	 * text makes a tree of its own. */
	text = venture_json_to_string(diff, FALSE);
	copy = json_from_string(text, NULL);

	if (NULL == copy)
		return g_steal_pointer(&text);

	object = JSON_NODE_HOLDS_OBJECT(copy) ? json_node_get_object(copy) : NULL;

	if (NULL != object)
	{
		json_object_remove_member(object, "uuid");
		json_object_remove_member(object, "created_at");
		json_object_remove_member(object, "updated_at");
	}

	return venture_json_to_string(copy, FALSE);
}

/*
 * Builds the one-line description a person is shown.
 *
 * Written here rather than at each staging site so that a change proposed by
 * the assistant and the same change proposed over the REST API read
 * identically in the queue. Two spellings would look like two kinds of
 * change.
 */
static gchar *
venture_confirmation_summarise(
	VentureAuditAction	 action,
	VentureEntity		*record
){
	g_autofree gchar *label = NULL;

	label = venture_entity_get_display_name(record);

	switch (action)
	{
	case VENTURE_AUDIT_ACTION_CREATE:
		return g_strdup_printf("Create %s \"%s\"",
		                       venture_entity_get_entity_name(record), label);

	case VENTURE_AUDIT_ACTION_DELETE:
		/* Saying it is recoverable matters: deletion here is a soft
		 * delete, and presenting it as destruction invites a refusal
		 * that costs more than the change would have. */
		return g_strdup_printf("Delete %s \"%s\" (recoverable)",
		                       venture_entity_get_entity_name(record), label);

	case VENTURE_AUDIT_ACTION_UPDATE:
	case VENTURE_AUDIT_ACTION_LOGIN:
	case VENTURE_AUDIT_ACTION_LOGOUT:
	case VENTURE_AUDIT_ACTION_TOOL_CALL:
	case VENTURE_AUDIT_ACTION_CONFIRM:
	case VENTURE_AUDIT_ACTION_REJECT:
	case VENTURE_AUDIT_ACTION_AUTOMATION:
	case VENTURE_AUDIT_ACTION_EXPORT:
	default:
		break;
	}

	return g_strdup_printf("Update %s \"%s\"",
	                       venture_entity_get_entity_name(record), label);
}

/*
 * Records on the card who is asking: the actor the change will be audited
 * under, the prompt behind it and the account the access policy judges.
 */
static void
venture_confirmation_set_origin(
	VentureConfirmationStore	*self,
	VentureConfirmation		*confirmation,
	const VentureActor		*origin
){
	const VentureAuthPrincipal *principal;

	principal = venture_access_policy_get_actor(
		venture_database_get_access_policy(self->database));

	if (NULL != principal)
	{
		confirmation->proposer_user_id = principal->user_id;
		confirmation->proposer_token_id = principal->token_id;
	}

	if (NULL != origin)
	{
		confirmation->origin_kind = origin->kind;
		g_free(confirmation->origin);
		confirmation->origin = g_strdup(origin->name);
		g_free(confirmation->prompt);
		confirmation->prompt = g_strdup(origin->prompt);
	}
}

/*
 * Whether @existing already holds an @action on the record @staged is: the
 * type and the id say which record, never the summary. The summary carries
 * the display name, which two records can share -- keyed on it, a change to
 * one John Smith replaced the waiting change to the other -- and which an
 * edit of the name itself changes, so a retry of one got a second card.
 *
 * An action or a composition is a request of its own and never takes a
 * plain write.
 */
static gboolean
venture_confirmation_is_for_record(
	VentureConfirmation	*existing,
	VentureAuditAction	 action,
	VentureEntity		*staged
){
	if ((NULL != existing->record_action) || (NULL != existing->compose))
		return FALSE;

	return (existing->action == action) &&
	       (G_OBJECT_TYPE(existing->staged) == G_OBJECT_TYPE(staged)) &&
	       (venture_entity_get_id(existing->staged) == venture_entity_get_id(staged));
}

static VentureConfirmation *
venture_confirmation_store_stage_full(
	VentureConfirmationStore	 *self,
	VentureAuditAction		  action,
	VentureEntity			 *staged,
	VentureEntity			 *original,
	const VentureActor		 *origin,
	const gchar			 *via,
	gboolean			  send,
	GError				**error
){
	g_autoptr(JsonNode) diff = NULL;
	g_autofree gchar *summary = NULL;
	g_autoptr(GDateTime) now = NULL;
	VentureConfirmation *confirmation;
	GHashTableIter iter;
	gpointer value;

	g_return_val_if_fail(VENTURE_IS_CONFIRMATION_STORE(self), NULL);
	g_return_val_if_fail(VENTURE_IS_ENTITY(staged), NULL);
	if (VENTURE_IS_BILLING_REQUEST(staged) && !venture_billing_prepare_request(venture_billing_service_get(self->database), VENTURE_BILLING_REQUEST(staged), error))
		return NULL;

	if (!venture_orgaccess_check_proposal(self->database, staged, action, via, error)) return NULL;
	/* The approver reads the diff: a bare amount must show in the book
	 * currency it will be saved in, not in the install's. */
	if (!venture_database_resolve_bare_money(self->database, staged, error)) return NULL;

	venture_confirmation_store_sweep(self);

	/* Validate before staging, so nobody is ever asked to approve
	 * something that would fail anyway. */
	venture_custom_fields_derive_key(staged);

	if ((VENTURE_AUDIT_ACTION_DELETE != action) &&
	    !venture_entity_validate(staged, error))
		return NULL;

	switch (action)
	{
	case VENTURE_AUDIT_ACTION_CREATE:
		diff = venture_serializable_to_json(VENTURE_SERIALIZABLE(staged),
		                                    FALSE);
		/* The approver reads that it will be sent, and a retry with
		 * and one without are two different changes. */
		if (send)
			json_object_set_boolean_member(json_node_get_object(diff), "send", TRUE);
		break;

	case VENTURE_AUDIT_ACTION_DELETE:
		/* Nothing changes field by field; the summary carries it. */
		break;

	case VENTURE_AUDIT_ACTION_UPDATE:
	case VENTURE_AUDIT_ACTION_LOGIN:
	case VENTURE_AUDIT_ACTION_LOGOUT:
	case VENTURE_AUDIT_ACTION_TOOL_CALL:
	case VENTURE_AUDIT_ACTION_CONFIRM:
	case VENTURE_AUDIT_ACTION_REJECT:
	case VENTURE_AUDIT_ACTION_AUTOMATION:
	case VENTURE_AUDIT_ACTION_EXPORT:
	default:
		if (NULL == original)
		{
			g_set_error_literal(error, VENTURE_ERROR,
			                    VENTURE_ERROR_INVALID_ARGUMENT,
			                    "An update cannot be staged without the "
			                    "record it would change");
			return NULL;
		}

		diff = venture_entity_diff(original, staged);

		if (0 == json_object_get_size(json_node_get_object(diff)))
		{
			g_set_error_literal(error, VENTURE_ERROR,
			                    VENTURE_ERROR_VALIDATION,
			                    "That would not change anything");
			return NULL;
		}

		break;
	}

	summary = venture_confirmation_summarise(action, staged);

	/*
	 * A change that is already waiting is not staged twice.
	 *
	 * Models retry: a call that answers "awaiting approval" rather than
	 * "ok" reads to some of them as a failure worth another go, and the
	 * operator then faces three identical cards for one change and has to
	 * work out whether approving all three makes three records. It would.
	 * Returning the waiting confirmation makes the retry a no-op and
	 * keeps the count of cards equal to the count of changes.
	 *
	 * What "the same change" means depends on the action:
	 *
	 *  - UPDATE and DELETE: the same action on the same record -- its type
	 *    and id -- from the same origin. The newest attempt replaces the
	 *    waiting one, whole, and keeps its card.
	 *  - CREATE: there is no record yet, so the summary cannot tell two
	 *    different creates apart -- a ticket comment is "Ticket comment
	 *    #0" whatever it says, and two comments from one token would
	 *    collapse into one card and silently lose the first. A create is
	 *    the same change only when its diff is identical as
	 *    serialized JSON, ignoring the uuid and timestamps the new object
	 *    generated for itself. Anything else is a new change with its own card;
	 *    an identical retry returns the existing one and has nothing to
	 *    replace.
	 *
	 * A reused card is marked restaged so the caller can tell.
	 */
	g_hash_table_iter_init(&iter, self->pending);

	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
		VentureConfirmation *existing;

		existing = value;

		/* A card being applied cannot take a newer attempt: the
		 * approval holding it is already writing what it staged. */
		if (existing->applying)
			continue;

		if (!venture_confirmation_is_for_record(existing, action, staged) ||
		    ((VENTURE_IS_QUOTE_ACTION(staged) || VENTURE_IS_QUOTE_ACTION(existing->staged)) &&
		     g_strcmp0(existing->via, via) != 0) ||
		    (0 != g_strcmp0(existing->origin, origin ? origin->name : NULL)))
			continue;

		/* A create is the same change only if its diff is identical. */
		if (VENTURE_AUDIT_ACTION_CREATE == action)
		{
			g_autofree gchar *waiting_text = NULL;
			g_autofree gchar *new_text = NULL;

			waiting_text = venture_confirmation_diff_fingerprint(existing->diff);
			new_text = venture_confirmation_diff_fingerprint(diff);

			if (0 != g_strcmp0(waiting_text, new_text))
				continue;

			/* Identical, so nothing to replace. */
			existing->restaged = TRUE;
			return existing;
		}

		/*
		 * Same update or delete from the same asker. Replace the staged
		 * object so the newest attempt wins -- a retry usually carries
		 * more of the fields, not fewer -- but keep the one card.
		 *
		 * Everything goes with it, the operation too: what approval runs
		 * is what the card now shows. A card that kept its deal move or
		 * its activity completion showed the new edit and, approved,
		 * made the old move and dropped the edit. A move, a completion
		 * or a transition says so again after this returns.
		 */
		existing->restaged = TRUE;
		existing->activity_completion = FALSE;
		existing->deal_stage_id = 0;
		g_clear_pointer(&existing->deal_move_note, g_free);
		g_clear_pointer(&existing->sequence_action, g_free);
		g_clear_pointer(&existing->sequence_reason, g_free);
		venture_confirmation_set_origin(self, existing, origin);
		g_free(existing->summary);
		existing->summary = g_steal_pointer(&summary);
		g_set_object(&existing->staged, staged);
		g_set_object(&existing->original, original);
		g_free(existing->via);
		existing->via = g_strdup(via);
		g_clear_pointer(&existing->diff, json_node_unref);
		existing->diff = (NULL != diff) ? json_node_ref(diff) : NULL;

		return existing;
	}

	/*
	 * A cap as well as a lifetime. The lifetime bounds how long one
	 * change waits; only the cap bounds how many an agent in a retry loop
	 * can pile up inside that window, and "it clears itself in an hour"
	 * is no comfort to a server that ran out of memory in ten minutes.
	 */
	if ((self->limit > 0) &&
	    ((gint64)g_hash_table_size(self->pending) >= self->limit))
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT,
		            "There are already %" G_GINT64_FORMAT " changes waiting "
		            "for a decision, which is the configured limit "
		            "(ai.confirmation_limit). Approve or reject some before "
		            "staging more.", self->limit);
		return NULL;
	}

	confirmation = g_object_new(VENTURE_TYPE_CONFIRMATION, NULL);
	g_weak_ref_set(&confirmation->database, self->database);
	confirmation->id = venture_generate_token(8);
	confirmation->summary = g_steal_pointer(&summary);
	confirmation->action = action;
	confirmation->send = send;
	confirmation->diff = (NULL != diff) ? json_node_ref(diff) : NULL;
	confirmation->staged = g_object_ref(staged);
	confirmation->original = (NULL != original) ? g_object_ref(original) : NULL;
	confirmation->via = g_strdup(via);
	venture_confirmation_set_origin(self, confirmation, origin);

	now = venture_time_now();
	confirmation->created_at = g_date_time_ref(now);
	confirmation->expires_at = g_date_time_add_seconds(now,
		(gdouble)self->ttl_seconds);

	if (via != NULL && g_str_has_prefix(via, "quote-discount:") &&
		!venture_quote_service_discount_pending(venture_database_get_quote_service(self->database), staged, origin, error))
	{
		g_object_unref(confirmation);
		return NULL;
	}

	g_hash_table_insert(self->pending, g_strdup(confirmation->id),
	                    confirmation);

	return confirmation;
}

VentureConfirmation *
venture_confirmation_store_stage(
	VentureConfirmationStore	 *self,
	VentureAuditAction		  action,
	VentureEntity			 *staged,
	VentureEntity			 *original,
	const VentureActor		 *origin,
	const gchar			 *via,
	GError				**error
){
	return venture_confirmation_store_stage_full(self, action, staged,
		original, origin, via, FALSE, error);
}

VentureConfirmation *
venture_confirmation_store_stage_send(
	VentureConfirmationStore	 *self,
	VentureEntity			 *invoice,
	const VentureActor		 *origin,
	const gchar			 *via,
	GError				**error
){
	g_return_val_if_fail(VENTURE_IS_INVOICE(invoice), NULL);
	g_return_val_if_fail(!venture_entity_is_persisted(invoice), NULL);

	/* Validated before staging, as every create is: a send that could
	 * only be refused is not put to anybody. */
	if (!venture_settlement_service_check_new_send(venture_settlement_service_get(self->database),
	                                               VENTURE_INVOICE(invoice), error))
		return NULL;

	return venture_confirmation_store_stage_full(self,
		VENTURE_AUDIT_ACTION_CREATE, invoice, NULL, origin, via, TRUE,
		error);
}

VentureConfirmation *
venture_confirmation_store_stage_compose(
	VentureConfirmationStore	 *self,
	VentureEntity			 *document,
	gint64				  organization_id,
	JsonObject			 *spec,
	const VentureActor		 *origin,
	const gchar			 *via,
	GError				**error
){
	g_autoptr(JsonNode) node = json_node_new(JSON_NODE_OBJECT);
	g_autoptr(JsonNode) diff = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *fingerprint = NULL;
	g_autoptr(GDateTime) now = NULL;
	VentureConfirmation *confirmation;
	VentureAccessPolicy *policy;
	const gchar *type;
	GHashTableIter iter;
	gpointer value;

	g_return_val_if_fail(VENTURE_IS_CONFIRMATION_STORE(self), NULL);
	g_return_val_if_fail(VENTURE_IS_INVOICE(document) || VENTURE_IS_QUOTE(document), NULL);
	g_return_val_if_fail(NULL != spec, NULL);

	type = venture_entity_get_entity_name(document);
	/* The composer's own checks, so a spec the direct call refuses is
	 * refused now rather than waiting, unapprovable, for its TTL. */
	if (!venture_document_service_validate_compose(venture_document_service_get(self->database),
	                                               G_OBJECT_TYPE(document), organization_id, spec, error))
		return NULL;
	if (!venture_orgaccess_check_proposal(self->database, document,
	                                      VENTURE_AUDIT_ACTION_CREATE, via, error))
		return NULL;

	/* The card owns a copy: the caller's object is the request's. */
	json_node_set_object(node, spec);
	text = venture_json_to_string(node, FALSE);
	diff = venture_json_parse(text, error);
	if (NULL == diff)
		return NULL;
	fingerprint = venture_confirmation_diff_fingerprint(diff);

	venture_confirmation_store_sweep(self);

	/* An identical retry is the card already waiting, as for a create. */
	g_hash_table_iter_init(&iter, self->pending);
	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
		VentureConfirmation *existing = value;
		g_autofree gchar *waiting = NULL;

		if (0 != g_strcmp0(existing->compose, type) ||
		    existing->compose_organization != organization_id ||
		    0 != g_strcmp0(existing->origin, origin ? origin->name : NULL))
			continue;
		waiting = venture_confirmation_diff_fingerprint(existing->diff);
		if (0 != g_strcmp0(waiting, fingerprint))
			continue;
		existing->restaged = TRUE;
		return existing;
	}

	if ((self->limit > 0) &&
	    ((gint64)g_hash_table_size(self->pending) >= self->limit))
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT,
		            "There are already %" G_GINT64_FORMAT " changes waiting "
		            "for a decision, which is the configured limit "
		            "(ai.confirmation_limit). Approve or reject some before "
		            "staging more.", self->limit);
		return NULL;
	}

	confirmation = g_object_new(VENTURE_TYPE_CONFIRMATION, NULL);
	g_weak_ref_set(&confirmation->database, self->database);
	confirmation->id = venture_generate_token(8);
	confirmation->summary = g_strdup_printf("%s %s",
		venture_json_object_get_bool(spec, "send", FALSE) ? "Compose and send" : "Compose",
		type);
	confirmation->action = VENTURE_AUDIT_ACTION_CREATE;
	confirmation->diff = g_steal_pointer(&diff);
	confirmation->staged = g_object_ref(document);
	confirmation->via = g_strdup(via);
	confirmation->compose = g_strdup(type);
	confirmation->compose_organization = organization_id;
	policy = venture_database_get_access_policy(self->database);
	if (NULL != venture_access_policy_get_actor(policy))
	{
		confirmation->proposer_user_id = venture_access_policy_get_actor(policy)->user_id;
		confirmation->proposer_token_id = venture_access_policy_get_actor(policy)->token_id;
	}
	if (NULL != origin)
	{
		confirmation->origin_kind = origin->kind;
		confirmation->origin = g_strdup(origin->name);
		confirmation->prompt = g_strdup(origin->prompt);
	}
	now = venture_time_now();
	confirmation->created_at = g_date_time_ref(now);
	confirmation->expires_at = g_date_time_add_seconds(now,
		(gdouble)self->ttl_seconds);

	g_hash_table_insert(self->pending, g_strdup(confirmation->id),
	                    confirmation);

	return confirmation;
}

static gint
venture_confirmation_compare_created(
	gconstpointer	a,
	gconstpointer	b
){
	VentureConfirmation *first;
	VentureConfirmation *second;

	first = *(VentureConfirmation * const *)a;
	second = *(VentureConfirmation * const *)b;

	if ((NULL == first->created_at) || (NULL == second->created_at))
		return 0;

	return g_date_time_compare(first->created_at, second->created_at);
}

/*
 * Whether the current scope may see @confirmation. The policy reads the
 * database and a request's read yields, so another request can restage or
 * decide the card meanwhile: the caller holds the card, and this holds what
 * a restage would replace.
 */
static gboolean
venture_confirmation_store_can_see(
	VentureConfirmationStore	*self,
	VentureConfirmation		*confirmation
){
	g_autoptr(VentureEntity) staged = NULL;
	g_autofree gchar *via = NULL;

	staged = g_object_ref(confirmation->staged);
	via = g_strdup(confirmation->via);

	return venture_orgaccess_confirmation_visible(self->database, staged,
	                                              confirmation->proposer_user_id, via);
}

GPtrArray *
venture_confirmation_store_list_pending(VentureConfirmationStore *self)
{
	g_autoptr(GPtrArray) waiting = NULL;
	GPtrArray *pending;
	GHashTableIter iter;
	gpointer value;
	guint i;

	g_return_val_if_fail(VENTURE_IS_CONFIRMATION_STORE(self), NULL);

	venture_confirmation_store_sweep(self);

	/*
	 * Snapshot first, ask afterwards. Asking who may see a card can yield,
	 * and the request that runs meanwhile may decide one or stage another:
	 * that invalidates an iterator over the queue and, without a
	 * reference, frees the card. The list holds its cards for the same
	 * reason -- whoever renders them reads the database between two.
	 */
	waiting = g_ptr_array_new_with_free_func(g_object_unref);
	pending = g_ptr_array_new_with_free_func(g_object_unref);

	g_hash_table_iter_init(&iter, self->pending);

	while (g_hash_table_iter_next(&iter, NULL, &value))
		g_ptr_array_add(waiting, g_object_ref(value));

	for (i = 0; i < waiting->len; i++)
	{
		VentureConfirmation *confirmation = g_ptr_array_index(waiting, i);

		if (venture_confirmation_store_can_see(self, confirmation))
			g_ptr_array_add(pending, g_object_ref(confirmation));
	}

	/* One decided while the others were asked about is no longer waiting. */
	for (i = pending->len; i > 0; i--)
	{
		VentureConfirmation *confirmation = g_ptr_array_index(pending, i - 1);

		if (g_hash_table_lookup(self->pending, confirmation->id) != confirmation)
			g_ptr_array_remove_index(pending, i - 1);
	}

	/* A hash table has no order, and a decision queue that reshuffles
	 * itself between two reads is one nobody can work through. */
	g_ptr_array_sort(pending, venture_confirmation_compare_created);

	return pending;
}

VentureConfirmation *
venture_confirmation_store_find(
	VentureConfirmationStore	*self,
	const gchar			*confirmation_id
){
	g_autoptr(VentureConfirmation) held = NULL;
	VentureConfirmation *confirmation;

	g_return_val_if_fail(VENTURE_IS_CONFIRMATION_STORE(self), NULL);

	if (NULL == confirmation_id)
		return NULL;

	venture_confirmation_store_sweep(self);

	confirmation = g_hash_table_lookup(self->pending, confirmation_id);

	if (NULL == confirmation)
		return NULL;

	held = g_object_ref(confirmation);

	if (!venture_confirmation_store_can_see(self, confirmation))
		return NULL;

	/* Decided while the policy was asked: the queue let go of it, and
	 * what is returned here belongs to the queue. */
	if (g_hash_table_lookup(self->pending, confirmation_id) != confirmation)
		return NULL;

	return confirmation;
}

/*
 * Names what somebody else changed under a staged update.
 *
 * "Someone changed it since you loaded it" is true and useless: whoever is
 * holding the confirmation has to go and work out what moved before they can
 * decide whether their change still makes sense. The original snapshot is
 * kept precisely so this can be answered.
 */
static gchar *
venture_confirmation_describe_drift(
	VentureConfirmationStore	*self,
	VentureConfirmation		*confirmation
){
	g_autoptr(VentureEntity) current = NULL;
	g_autoptr(JsonNode) drift = NULL;
	g_autoptr(GString) names = NULL;
	JsonObject *object;
	GList *members;
	GList *iter;

	if (NULL == confirmation->original)
		return NULL;

	current = venture_database_get(self->database,
	                               G_OBJECT_TYPE(confirmation->original),
	                               venture_entity_get_id(confirmation->original),
	                               NULL);

	if (NULL == current)
		return g_strdup("it has since been removed");

	drift = venture_entity_diff(confirmation->original, current);
	object = json_node_get_object(drift);

	if (0 == json_object_get_size(object))
		return NULL;

	names = g_string_new(NULL);
	members = json_object_get_members(object);

	for (iter = members; NULL != iter; iter = iter->next)
	{
		if (names->len > 0)
			g_string_append(names, ", ");

		g_string_append(names, iter->data);
	}

	g_list_free(members);

	return g_strdup_printf("%s changed since this was staged", names->str);
}

/*
 * Applies @confirmation, which the caller has claimed
 * (venture_confirmation_store_approve_as()). Removes it from the queue
 * when it is decided either way; the caller's reference keeps it alive
 * until the caller lets go of the claim.
 */
static gboolean
venture_confirmation_store_apply(
	VentureConfirmationStore	 *self,
	VentureConfirmation		 *confirmation,
	const gchar			 *confirmation_id,
	const gchar			 *approver,
	VentureUserRole role,
	GError				**error
){
	g_autoptr(GError) local_error = NULL;
	g_autoptr(VentureEntity) made = NULL;
	VentureActor actor;
	gboolean ok;

	/*
	 * The actor says all three things the trail has to distinguish: who
	 * asked (kind and name, carried from the staging call), that this
	 * went through the queue at all (the confirmation id in request_id,
	 * which a direct write never sets), and who let it through
	 * (approved_by). A staged-then-approved change, a direct one and the
	 * assistant's own are then three different rows rather than three
	 * readings of one.
	 */
	actor.kind = confirmation->origin_kind;
	actor.name = confirmation->origin;
	actor.prompt = confirmation->prompt;
	actor.request_id = confirmation->id;
	actor.approved_by = approver;

	/* A settings change needs an approver allowed to change that setting,
	 * whoever proposed it (docs/settings.org). */
	if (NULL != confirmation->via && g_str_has_prefix(confirmation->via, "settings:") &&
	    !venture_settings_check_approval(self->database, confirmation->staged, confirmation->via, error))
		return FALSE;

	if (confirmation->via != NULL && g_str_has_prefix(confirmation->via, "quote-discount:"))
	{
		ok = venture_quote_service_decide_discount(venture_database_get_quote_service(self->database),
			confirmation->staged, confirmation->proposer_user_id, TRUE, NULL, &actor, &local_error);
		made = g_object_ref(confirmation->staged);
	}
	else
	if (NULL != confirmation->via && g_str_has_prefix(confirmation->via, "orgaccess:journal-post:"))
	{
		ok = venture_orgaccess_apply_post(self->database, confirmation->original, confirmation->via, &actor, role, &local_error);
		made = g_object_ref(confirmation->original);
	}
	else
	if (NULL != confirmation->record_action)
	{
		g_autoptr(VentureEntity) current = NULL;
		g_autoptr(VentureEntity) result = NULL;
		const gchar *type = venture_entity_get_entity_name(confirmation->staged);
		current = venture_entity_get_id(confirmation->staged) ?
			venture_database_get(self->database, G_OBJECT_TYPE(confirmation->staged), venture_entity_get_id(confirmation->staged), &local_error) :
			g_object_new(G_OBJECT_TYPE(confirmation->staged), NULL);
		if (current && venture_entity_get_version(current) != venture_entity_get_version(confirmation->staged))
			g_set_error_literal(&local_error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT, "The action target changed; stage it again");
		if (current && !local_error)
			result = venture_action_registry_perform(venture_database_get_action_registry(self->database),
				type, venture_entity_get_id(current), confirmation->record_action,
				confirmation->parameters, &actor, role, &local_error);
		ok = NULL != result;
		if (ok)
			g_set_object(&confirmation->result, result);
		/* An action proposal describes one attempt against a particular state. */
		g_hash_table_remove(self->pending, confirmation_id);
		if (!ok) g_propagate_error(error, g_steal_pointer(&local_error));
		return ok;
	}
	else if (confirmation->deal_stage_id > 0)
	{
		g_autoptr(VentureDeal) moved = venture_deal_service_move_stage(
			venture_database_get_deal_service(self->database), VENTURE_DEAL(confirmation->original),
			confirmation->deal_stage_id, confirmation->deal_move_note, &actor, &local_error);
		ok = NULL != moved;
		made = VENTURE_ENTITY(g_steal_pointer(&moved));
	}
	else if (NULL != confirmation->sequence_action)
	{
		ok = venture_sequence_service_transition(venture_sequence_service_get(self->database),
			venture_entity_get_organization_id(confirmation->staged),
			venture_entity_get_id(confirmation->staged), confirmation->sequence_action,
			confirmation->sequence_reason, &actor, &local_error);
		/* Committed: the reply names the enrollment as it now is, or as
		 * staged if it cannot be read back. */
		if (ok)
		{
			made = venture_database_get(self->database, VENTURE_TYPE_SEQUENCE_ENROLLMENT,
				venture_entity_get_id(confirmation->staged), NULL);
			if (NULL == made)
				made = g_object_ref(confirmation->staged);
		}
	}
	else if (NULL != confirmation->compose)
	{
		VentureDocumentService *documents = venture_document_service_get(self->database);
		JsonObject *spec = json_node_get_object(confirmation->diff);

		made = (0 == g_strcmp0(confirmation->compose, "quote"))
			? venture_document_service_compose_quote(documents,
				confirmation->compose_organization, spec, &actor, &local_error)
			: venture_document_service_compose_invoice(documents,
				confirmation->compose_organization, spec, &actor, &local_error);
		ok = NULL != made;
	}
	else if (g_strcmp0(confirmation->via, "lead-convert") == 0)
	{
		ok = venture_lead_service_apply_staged(venture_database_get_lead_service(self->database),
			confirmation->staged, &actor, &local_error);
		made = g_object_ref(confirmation->staged);
	}
	else if (VENTURE_AUDIT_ACTION_DELETE == confirmation->action)
	{
		ok = venture_database_delete(self->database, confirmation->staged,
		                             &actor, &local_error);
		made = g_object_ref(confirmation->staged);
	}
	else if (confirmation->activity_completion)
	{
		g_autofree gchar *outcome = NULL;
		g_autoptr(VentureEntity) completed = NULL;
		g_object_get(confirmation->staged, "outcome", &outcome, NULL);
		completed = venture_activity_service_complete(venture_database_get_activity_service(self->database),
			confirmation->staged, outcome, &actor, &local_error);
		ok = completed != NULL;
		made = g_steal_pointer(&completed);
	}
	else
	{
		gboolean setting = NULL != confirmation->via && g_str_has_prefix(confirmation->via, "settings:");

		if (setting)
			venture_settings_write_begin();
		ok = confirmation->send
			? venture_settlement_service_save_and_send(
				venture_settlement_service_get(self->database),
				VENTURE_INVOICE(confirmation->staged), &actor, &local_error)
			: venture_database_save(self->database, confirmation->staged,
			                        &actor, &local_error);
		if (setting)
			venture_settings_write_end();
		made = g_object_ref(confirmation->staged);
		/* A staged quote action (send, accept, revise...) answers with
		 * the quote it acted on, or the revision it made: the action
		 * row is the service's evidence, not the caller's record. */
		if (ok && VENTURE_IS_QUOTE_ACTION(confirmation->staged))
		{
			gint64 quote_id = 0, result_id = 0;
			VentureEntity *quote;

			g_object_get(confirmation->staged, "quote-id", &quote_id,
			             "result-quote-id", &result_id, NULL);
			quote = venture_database_get(self->database, VENTURE_TYPE_QUOTE,
			                             (0 != result_id) ? result_id : quote_id, NULL);
			if (NULL != quote)
			{
				g_object_unref(made);
				made = quote;
			}
		}
	}

	if (ok)
	{
		g_set_object(&confirmation->result, made);
		confirmation->state = VENTURE_CONFIRMATION_STATE_APPROVED;
		g_hash_table_remove(self->pending, confirmation_id);
		return TRUE;
	}

	/*
	 * A conflict is terminal for this confirmation and only for this one.
	 * venture_database_save() bumps the staged record's version before the
	 * UPDATE that then matched no row, so the object now describes a
	 * version that never existed and approving it again could not work.
	 * Drop it, say what moved, and let the change be staged afresh
	 * against the record as it is.
	 */
	if (g_error_matches(local_error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT))
	{
		g_autofree gchar *drift = NULL;

		drift = venture_confirmation_describe_drift(self, confirmation);

		confirmation->state = VENTURE_CONFIRMATION_STATE_FAILED;

		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT,
		            "%s was not applied: %s. Nothing was written -- the "
		            "record was not overwritten with what was staged. "
		            "Look at it as it is now and stage the change again.",
		            confirmation->summary,
		            (NULL != drift) ? drift
		                            : local_error->message);

		g_hash_table_remove(self->pending, confirmation_id);
		return FALSE;
	}

	/*
	 * Anything else -- a validation failure, a reference pointing at a
	 * record that does not exist yet -- is refused before the save
	 * touches the record, so the staged object is exactly as it was and
	 * the confirmation stays approvable once the cause is fixed.
	 */
	g_propagate_error(error, g_steal_pointer(&local_error));

	return FALSE;
}

/*
 * Approves and applies a staged change, claimed first (see the
 * #VentureConfirmation applying field and venture-action.h).
 */
gboolean
venture_confirmation_store_approve_as(
	VentureConfirmationStore	 *self,
	const gchar			 *confirmation_id,
	const gchar			 *approver,
	VentureUserRole role,
	GError				**error
){
	g_autoptr(VentureConfirmation) claimed = NULL;
	VentureConfirmation *confirmation;
	gboolean ok;

	g_return_val_if_fail(VENTURE_IS_CONFIRMATION_STORE(self), FALSE);
	g_return_val_if_fail(NULL != confirmation_id, FALSE);

	venture_confirmation_store_sweep(self);

	confirmation = venture_confirmation_store_find(self, confirmation_id);

	if (NULL == confirmation)
	{
		/* An expired one has been swept, so "no such change" covers
		 * both cases; saying which would need a tombstone whose only
		 * consumer is this message. */
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND,
		            "There is no change waiting with id %s. It may have "
		            "expired, or already been decided.", confirmation_id);
		return FALSE;
	}

	if (confirmation->applying)
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT,
		            "%s is already being applied by another approval. "
		            "It is decided once that one finishes.",
		            confirmation->summary);
		return FALSE;
	}

	/*
	 * The claim, taken before anything below can yield. The fibers share
	 * one thread and switch only where a call yields, so nothing runs
	 * between the check above and this. The reference keeps the card --
	 * and the actor strings borrowed from it -- alive while the action
	 * waits, even after the card has left the queue.
	 */
	claimed = g_object_ref(confirmation);
	claimed->applying = TRUE;

	ok = venture_confirmation_store_apply(self, claimed, confirmation_id,
	                                      approver, role, error);

	/* A change left approvable (a validation failure, a missing
	 * reference) can be approved again once its cause is fixed. */
	claimed->applying = FALSE;

	return ok;
}

gboolean
venture_confirmation_store_reject_with_reason(
	VentureConfirmationStore	 *self,
	const gchar			 *confirmation_id,
	const gchar			 *approver,
	const gchar *reason,
	GError				**error
){
	g_autoptr(VentureAuditEntry) entry = NULL;
	g_autoptr(VentureConfirmation) claimed = NULL;
	VentureConfirmation *confirmation;

	g_return_val_if_fail(VENTURE_IS_CONFIRMATION_STORE(self), FALSE);
	g_return_val_if_fail(NULL != confirmation_id, FALSE);

	venture_confirmation_store_sweep(self);

	confirmation = venture_confirmation_store_find(self, confirmation_id);

	if (NULL == confirmation)
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND,
		            "There is no change waiting with id %s. It may have "
		            "expired, or already been decided.", confirmation_id);
		return FALSE;
	}

	/* An approval is applying it (see venture_confirmation_store_approve_as()):
	 * rejecting now would record a refusal of a change that is being
	 * written, and the change would land anyway. */
	if (confirmation->applying)
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT,
		            "%s is being applied by an approval and can no longer "
		            "be rejected.", confirmation->summary);
		return FALSE;
	}

	/* The same claim an approval takes, for the same reason: recording the
	 * refusal can yield, and an approval let in meanwhile would write what
	 * is being refused. */
	claimed = g_object_ref(confirmation);
	claimed->applying = TRUE;

	if (confirmation->via != NULL && g_str_has_prefix(confirmation->via, "quote-discount:"))
	{
		VentureActor actor;
		actor.kind = confirmation->origin_kind;
		actor.name = confirmation->origin;
		actor.prompt = confirmation->prompt;
		actor.request_id = confirmation->id;
		actor.approved_by = approver;
		if (!venture_quote_service_decide_discount(venture_database_get_quote_service(self->database),
			confirmation->staged, confirmation->proposer_user_id, FALSE, reason, &actor, error))
		{
			claimed->applying = FALSE;
			return FALSE;
		}
	}

	confirmation->state = VENTURE_CONFIRMATION_STATE_REJECTED;

	/* The refusal is audited too: knowing what was proposed and denied is
	 * as useful as knowing what was done. */
	entry = venture_audit_entry_new_for_change(VENTURE_AUDIT_ACTION_REJECT,
		confirmation->origin_kind, confirmation->origin,
		confirmation->staged, confirmation->diff);

	g_object_set(entry,
	             "prompt", confirmation->prompt,
	             "request-id", confirmation->id,
	             "approved-by", approver,
	             "source", (NULL != confirmation->via) ? confirmation->via
	                                                   : "confirmation",
	             NULL);

	venture_database_save(self->database, VENTURE_ENTITY(entry), NULL, NULL);

	g_hash_table_remove(self->pending, confirmation_id);
	claimed->applying = FALSE;

	return TRUE;
}

gboolean
venture_confirmation_parse_stage_flag(
	const gchar	 *value,
	gboolean	 *out_stage,
	GError		**error
){
	static const gchar *const truths[] = { "1", "true", "yes", "on", NULL };
	static const gchar *const falsehoods[] = { "0", "false", "no", "off",
	                                           NULL };

	g_return_val_if_fail(NULL != out_stage, FALSE);

	*out_stage = FALSE;

	if ((NULL == value) || ('\0' == value[0]))
		return TRUE;

	if (g_strv_contains(truths, value))
	{
		*out_stage = TRUE;
		return TRUE;
	}

	if (g_strv_contains(falsehoods, value))
		return TRUE;

	/*
	 * Refused rather than read as false. A caller who wrote a spelling
	 * this build does not know was trying to hold the write back; taking
	 * the unknown value as "no" applies it instead, and the record is
	 * changed by the very request that asked for a review.
	 */
	g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
	            "stage=%s is not a value this understands. Use stage=1 to "
	            "propose the change for approval, or leave it out to apply "
	            "it.", value);

	return FALSE;
}

VentureConfirmation *
venture_confirmation_store_stage_activity_complete(VentureConfirmationStore *self,
	VentureEntity *activity, const gchar *outcome, const VentureActor *origin, const gchar *via, GError **error)
{
	g_autoptr(VentureEntity) staged = NULL;
	VentureConfirmation *confirmation;
	gint status;
	g_return_val_if_fail(VENTURE_IS_ACTIVITY(activity), NULL);
	g_object_get(activity, "status", &status, NULL);
	if (status != VENTURE_ACTIVITY_STATUS_PLANNED)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT,
			"VentureActivityService: Only planned activities may be completed");
		return NULL;
	}
	staged = g_object_new(VENTURE_TYPE_ACTIVITY, NULL);
	venture_entity_copy_properties_from(staged, activity, FALSE);
	g_object_set(staged, "status", VENTURE_ACTIVITY_STATUS_DONE, "outcome", outcome, NULL);
	confirmation = venture_confirmation_store_stage(self, VENTURE_AUDIT_ACTION_UPDATE,
		staged, activity, origin, via, error);
	if (confirmation != NULL)
		confirmation->activity_completion = TRUE;
	return confirmation;
}

VentureConfirmation *
venture_confirmation_store_stage_deal_move(VentureConfirmationStore *self,
	VentureDeal *deal, gint64 stage_id, const gchar *note,
	const VentureActor *actor, const gchar *via, GError **error)
{
	g_autoptr(VentureDeal) staged = venture_deal_new();
	VentureConfirmation *confirmation;
	if (stage_id <= 0 || !venture_entity_is_persisted(VENTURE_ENTITY(deal)))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
			"VentureDealService: a persisted deal and destination stage are required");
		return NULL;
	}
	venture_entity_copy_properties_from(VENTURE_ENTITY(staged), VENTURE_ENTITY(deal), FALSE);
	g_object_set(staged, "stage-id", stage_id, NULL);
	confirmation = venture_confirmation_store_stage(self, VENTURE_AUDIT_ACTION_UPDATE,
		VENTURE_ENTITY(staged), VENTURE_ENTITY(deal), actor, via, error);
	if (NULL != confirmation)
	{
		confirmation->deal_stage_id = stage_id;
		g_free(confirmation->deal_move_note);
		confirmation->deal_move_note = g_strdup(note);
	}
	return confirmation;
}

VentureConfirmation *
venture_confirmation_store_stage_sequence_transition(VentureConfirmationStore *self,
	VentureEntity *enrollment, const gchar *action, const gchar *reason,
	const VentureActor *origin, const gchar *via, GError **error)
{
	g_autoptr(VentureEntity) staged = NULL;
	VentureConfirmation *confirmation;
	gint status, target;
	g_return_val_if_fail(VENTURE_IS_SEQUENCE_ENROLLMENT(enrollment), NULL);
	g_object_get(enrollment, "status", &status, NULL);
	/* The transitions venture_sequence_service_transition() makes, from
	 * the states it makes them from: one it would refuse is not staged. */
	if (g_strcmp0(action, "pause") == 0)
		target = 1;
	else if (g_strcmp0(action, "resume") == 0)
		target = 0;
	else if (g_strcmp0(action, "exit") == 0 || g_strcmp0(action, "goal") == 0)
		target = 3;
	else
		target = -1;
	if (target < 0 || status > 1)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT,
			"This enrollment cannot perform that transition");
		return NULL;
	}
	staged = g_object_new(VENTURE_TYPE_SEQUENCE_ENROLLMENT, NULL);
	venture_entity_copy_properties_from(staged, enrollment, FALSE);
	g_object_set(staged, "status", target, NULL);
	if (target == 3)
		g_object_set(staged, "exit-reason", venture_string_is_empty(reason) ? action : reason,
			"next-run-at", NULL, NULL);
	confirmation = venture_confirmation_store_stage(self, VENTURE_AUDIT_ACTION_UPDATE,
		staged, enrollment, origin, via, error);
	if (NULL != confirmation)
	{
		g_free(confirmation->sequence_action);
		confirmation->sequence_action = g_strdup(action);
		g_free(confirmation->sequence_reason);
		confirmation->sequence_reason = g_strdup(reason);
	}
	return confirmation;
}

VentureConfirmation *
venture_confirmation_store_stage_action(VentureConfirmationStore *self, VentureAction *action,
	VentureEntity *entity, GHashTable *params, const VentureActor *origin,
	VentureUserRole role, const gchar *via, GError **error)
{
	g_autoptr(VentureEntity) current = NULL;
	g_autoptr(GDateTime) now = venture_time_now();
	g_autofree gchar *name = NULL;
	g_autofree gchar *label = NULL;
	g_autoptr(JsonNode) values = json_node_new(JSON_NODE_OBJECT);
	g_autofree gchar *snapshot = NULL;
	JsonObject *object = json_object_new();
	GHashTableIter iter;
	gpointer key, value;
	VentureConfirmation *confirmation;
	gboolean stageable;
	g_object_get(action, "stageable", &stageable, "name", &name, "label", &label, NULL);
	json_node_take_object(values, object);
	if (!stageable)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_UNSUPPORTED, "This action cannot be staged");
		return NULL;
	}
	current = venture_entity_get_id(entity) ? venture_database_get(self->database, G_OBJECT_TYPE(entity), venture_entity_get_id(entity), error) : g_object_new(G_OBJECT_TYPE(entity), NULL);
	if (!current || !venture_action_validate_parameters(action, params, error) ||
		!venture_action_prepare_target(action, current, params, error) ||
		!venture_action_require_organization(action, current, self->database, error) ||
		!venture_action_registry_allowed(venture_database_get_action_registry(self->database),
			action, current, origin, role, error) ||
		!venture_access_policy_check_write(venture_database_get_access_policy(self->database), current, "write", error)) return NULL;
	venture_confirmation_store_sweep(self);
	if (self->limit > 0 && (gint64)g_hash_table_size(self->pending) >= self->limit)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT, "Confirmation queue is full");
		return NULL;
	}
	g_hash_table_iter_init(&iter, params);
	while (g_hash_table_iter_next(&iter, &key, &value))
		json_object_set_member(object, key, json_node_ref(value));
	confirmation = g_object_new(VENTURE_TYPE_CONFIRMATION, NULL);
	g_weak_ref_set(&confirmation->database, self->database);
	confirmation->id = venture_generate_token(8);
	confirmation->record_action = g_strdup(name);
	confirmation->summary = g_strdup_printf("%s %s #%" G_GINT64_FORMAT, label,
		venture_entity_get_entity_name(current), venture_entity_get_id(current));
	confirmation->staged = g_steal_pointer(&current);
	confirmation->parameters = venture_action_parameters_from_json(values, error);
	/* The approval card must own its nested values just as the invocation
	 * does; retaining caller nodes lets later edits misrepresent the action. */
	snapshot = venture_json_to_string(values, FALSE);
	confirmation->diff = venture_json_parse(snapshot, NULL);
	confirmation->via = g_strdup(via);
	if (NULL != venture_access_policy_get_actor(venture_database_get_access_policy(self->database)))
	{
		confirmation->proposer_user_id = venture_access_policy_get_actor(venture_database_get_access_policy(self->database))->user_id;
		confirmation->proposer_token_id = venture_access_policy_get_actor(venture_database_get_access_policy(self->database))->token_id;
	}
	confirmation->created_at = g_date_time_ref(now);
	confirmation->expires_at = g_date_time_add_seconds(now, (gdouble)self->ttl_seconds);
	if (origin)
	{
		confirmation->origin_kind = origin->kind;
		confirmation->origin = g_strdup(origin->name);
		confirmation->prompt = g_strdup(origin->prompt);
	}
	g_hash_table_insert(self->pending, g_strdup(confirmation->id), confirmation);
	return confirmation;
}

gboolean
venture_confirmation_store_approve(VentureConfirmationStore *self, const gchar *id,
	const gchar *approver, GError **error)
{
	VentureConfirmation *confirmation = venture_confirmation_store_find(self, id);
	VentureUserRole role = VENTURE_USER_ROLE_VIEWER;
	if (confirmation && (confirmation->record_action || (confirmation->via && g_str_has_prefix(confirmation->via, "orgaccess:journal-post:"))))
	{
		g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_USER);
		g_autoptr(VentureEntity) user = NULL;
		gboolean active = FALSE;
		if (approver)
		{
			venture_query_add_filter_string(query, "username", VENTURE_FILTER_OP_EQ, approver, NULL);
			user = venture_database_find_one(self->database, query, error);
			if (error && *error) return FALSE;
			if (user) g_object_get(user, "role", &role, "active", &active, NULL);
		}
		if (!active)
		{
			g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED, "Action approval requires an active named user");
			return FALSE;
		}
	}
	return venture_confirmation_store_approve_as(self, id, approver, role, error);
}

gboolean
venture_confirmation_store_reject(VentureConfirmationStore *self, const gchar *id,
	const gchar *approver, GError **error)
{
	return venture_confirmation_store_reject_with_reason(self, id, approver, NULL, error);
}

VentureConfirmation *
venture_confirmation_store_find_quote_discount(VentureConfirmationStore *self, VentureEntity *quote)
{
	g_autoptr(GPtrArray) pending = venture_confirmation_store_list_pending(self);
	guint i;
	for (i = 0; i < pending->len; i++)
	{
		VentureConfirmation *c = g_ptr_array_index(pending, i);
		gint64 id = 0, version = 0;
		if (c->via == NULL || !g_str_has_prefix(c->via, "quote-discount:") || !VENTURE_IS_QUOTE_ACTION(c->staged)) continue;
		g_object_get(c->staged, "quote-id", &id, "expected-version", &version, NULL);
		if (id == venture_entity_get_id(quote) && version == venture_entity_get_version(quote) &&
			venture_entity_get_organization_id(c->staged) == venture_entity_get_organization_id(quote)) return c;
	}
	return NULL;
}
