/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef VENTURE_RECONCILIATION_SERVICE_H
#define VENTURE_RECONCILIATION_SERVICE_H
#if !defined(VENTURE_INSIDE) && !defined(VENTURE_COMPILATION)
#error "Only <venture.h> can be included directly."
#endif
G_BEGIN_DECLS
#define VENTURE_TYPE_RECONCILIATION_SERVICE (venture_reconciliation_service_get_type())
G_DECLARE_FINAL_TYPE(VentureReconciliationService, venture_reconciliation_service,
	VENTURE, RECONCILIATION_SERVICE, GObject)
/**
 * venture_reconciliation_service_new:
 * @context: owner, held weakly
 *
 * Returns: (transfer full): service
 */
VentureReconciliationService *venture_reconciliation_service_new(VentureContext *context);
/**
 * venture_context_get_reconciliation_registry:
 * @context: application context
 *
 * Returns: (transfer none) (nullable): matcher registry, NULL when the module is off
 */
VentureReconciliationRegistry *venture_context_get_reconciliation_registry(VentureContext *context);
/**
 * venture_context_get_reconciliation_service:
 * @context: application context
 *
 * Returns: (transfer none) (nullable): shared service, NULL when the module is off
 */
VentureReconciliationService *venture_context_get_reconciliation_service(VentureContext *context);
/**
 * venture_reconciliation_service_suggest:
 * @self: service
 * @type: registered bank-line type
 * @id: saved bank-line ID
 * @matcher: (nullable): one matcher, NULL for all
 * @threshold: stage scores strictly above this value, 0 through 100
 * @actor: origin of the proposal
 * @via: caller surface
 * @error: (out) (optional): error location
 *
 * Returns: (transfer full) (nullable): ranked suggestions and staged confirmations
 *
 * Never saves records. With no bank_match type, returns suggestions only.
 */
JsonNode *venture_reconciliation_service_suggest(VentureReconciliationService *self,
	const gchar *type, gint64 id, const gchar *matcher, gint threshold,
	const VentureActor *actor, const gchar *via, GError **error);
/**
 * venture_reconciliation_service_request:
 * @self: service
 * @input: type, id, optional matcher and threshold
 * @actor: origin
 * @via: caller surface
 * @error: (out) (optional): error location
 *
 * Returns: (transfer full) (nullable): suggestions and confirmations
 */
/**
 * venture_reconciliation_service_auto: (skip)
 * @self: service
 * @organization_id: one organization
 * @auto_threshold: confidence at or above which a match is applied (0: never)
 * @review_threshold: confidence at or above which it goes on the check list
 * @limit: unmatched bank lines read, at most 500
 * @dry_run: decide and report without applying anything
 * @actor: (nullable): who ran the sweep; named beside the automation
 * @error: (out) (optional): error location
 *
 * The automatic matching sweep (VENTURE #664): every matcher is asked about
 * each unmatched bank line. One clear answer at or above @auto_threshold is
 * applied through the banking service as "matched automatically" (undone
 * with unmatch); one from @review_threshold is put on the "check these"
 * list with its suggested record; the rest are skipped. A line that fails
 * is logged and listed under failed, and the sweep goes on; it is an error
 * only when every line fails.
 *
 * Returns: (transfer full) (nullable): {applied, check, failed, skipped, dry_run, note}
 */
JsonNode *venture_reconciliation_service_auto(VentureReconciliationService *self, gint64 organization_id,
	gint auto_threshold, gint review_threshold, guint limit, gboolean dry_run, const VentureActor *actor,
	GError **error);
JsonNode *venture_reconciliation_service_request(VentureReconciliationService *self,
	JsonObject *input, const VentureActor *actor, const gchar *via, GError **error);
G_END_DECLS
#endif
