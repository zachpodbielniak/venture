/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef VENTURE_SEQUENCE_SERVICE_PRIVATE_H
#define VENTURE_SEQUENCE_SERVICE_PRIVATE_H

/* Private dispatch continuation; only the database supplies this callback. */
typedef gboolean (*VentureSequenceSaveContinuation)(VentureDatabase *database,
	VentureEntity *record, const VentureActor *actor, GError **error);
/**
 * venture_sequences_save_hook: (skip)
 * @database: the database
 * @record: proposed save
 * @actor: (nullable): audit actor
 * @save: downstream persistence after already-authorized service hooks
 * @handled: (out): whether the service performed the write
 * @error: (out) (optional): error
 * Returns: TRUE if the save is allowed or complete
 */
gboolean venture_sequences_save_hook(VentureDatabase *database, VentureEntity *record,
	const VentureActor *actor, VentureSequenceSaveContinuation save, gboolean *handled, GError **error);

void venture_sequence_mail_install(VentureSequenceService *service, VentureDatabase *database);
/* The attachments an email delivery carries (VENTURE #657): @step's
 * documents then @enrollment's, duplicates dropped, as the outbox's JSON;
 * NULL when there are none. Refuses a malformed list, a non-document, a
 * document of another organization or a deleted one, and more than
 * VENTURE_SEQUENCE_MAX_ATTACHMENTS; the outbox holds the 20 MiB bound. */
#define VENTURE_SEQUENCE_MAX_ATTACHMENTS 10
gchar *venture_sequence_attachments_merge(VentureDatabase *database, gint64 organization,
	const gchar *step, const gchar *enrollment, GError **error);
/* The message the outbox would store for an email delivery; writes nothing.
 * The enqueue path and the mail preview both build through it. */
VentureMailMessage *venture_sequence_mail_build(VentureDatabase *database, VentureEntity *delivery, GError **error);
/* @refused gets the reason when the outbox refuses the message itself (a
 * document that cannot be sent, a malformed address), which no retry
 * changes; every other failure leaves it alone. */
gboolean venture_sequence_mail_enqueue(VentureDatabase *database, VentureEntity *delivery,
	const VentureActor *actor, gchar **refused, GError **error);
/* Queues every retained delivery it can: one the outbox refuses becomes a
 * failed delivery, any other failure is the first one reported at the end. */
gboolean venture_sequence_mail_recover(VentureDatabase *database, gint64 organization, GDateTime *now,
	const VentureActor *actor, GError **error);
gboolean venture_sequence_mail_unsubscribe(VentureDatabase *database, const gchar *token, GError **error);
gboolean venture_sequence_delivery_eligible(VentureDatabase *database, VentureEntity *delivery,
	GDateTime *now, gboolean *defer, GError **error);

/* Enrols @contact_id in @trigger's journey once per @identity: 1 enrolled,
 * 0 not (already, suppressed, inactive), -1 on failure. Works inside or
 * outside a sequence transition. */
gint venture_sequence_trigger_enroll(VentureSequenceService *self, VentureEntity *trigger, gint64 contact_id,
	gint64 deal_id, const gchar *identity, const gchar *reason, GDateTime *at, GError **error);
/* Deal stage changed: called by the save hook after the deal is written. */
gboolean venture_sequence_triggers_deal(VentureSequenceService *self, VentureEntity *deal, VentureEntity *previous, GError **error);
/* The registered executor for a channel, if any. */
gboolean venture_sequence_channel_lookup(gint channel, VentureSequenceChannelExecute *execute, gpointer *data);
/* Whether a branch step's condition held on the enrollment's latest email
 * by @deadline, the end of its wait. Opens and clicks judged a machine's
 * do not count. */
gboolean venture_sequence_branch_taken(VentureDatabase *database, VentureEntity *enrollment, VentureEntity *step,
	GPtrArray *history, GDateTime *deadline, gboolean *taken, GError **error);
/* Each installed VentureSequenceEmailGate in turn; the first skip wins. */
gboolean venture_sequence_email_gates_ask(VentureDatabase *database, VentureEntity *sequence, VentureEntity *contact,
	GDateTime *as_of, gchar **skip_reason, GError **error);

#endif
