/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef VENTURE_TENANT_SERVICE_H
#define VENTURE_TENANT_SERVICE_H
#if !defined(VENTURE_INSIDE) && !defined(VENTURE_COMPILATION)
#error "Only <venture.h> can be included directly."
#endif
G_BEGIN_DECLS
#define VENTURE_TYPE_TENANT_SERVICE (venture_tenant_service_get_type())
G_DECLARE_FINAL_TYPE(VentureTenantService, venture_tenant_service, VENTURE, TENANT_SERVICE, GObject)
/**
 * venture_tenant_service_get:
 * @database: database, weakly held
 * Returns: (transfer none): database-owned hosted lifecycle service
 */
VentureTenantService *venture_tenant_service_get(VentureDatabase *database);
/**
 * venture_tenant_service_configure:
 * @self: service
 * @config: trusted startup configuration
 * @error: (out) (optional): invalid or changed configuration
 *
 * Pins configuration in memory before migration. Reconfiguration cannot change
 * identity or disable an enabled boundary within a running process.
 * Returns: whether configuration was accepted
 */
gboolean venture_tenant_service_configure(VentureTenantService *self, VentureConfig *config, GError **error);
/**
 * venture_tenant_service_initialize:
 * @self: configured service
 * @error: (out) (optional): durable identity mismatch
 *
 * Pins the workspace after migrations, without requiring an administrator.
 * An existing hosted database cannot be opened with hosted mode disabled.
 * Returns: whether the durable boundary is ready
 */
gboolean venture_tenant_service_initialize(VentureTenantService *self, GError **error);
/**
 * venture_tenant_service_is_enabled:
 * @self: service
 * Returns: whether hosted enforcement is configured
 */
gboolean venture_tenant_service_is_enabled(VentureTenantService *self);
/**
 * venture_tenant_service_get_workspace_id:
 * @self: service
 * Returns: (nullable) (transfer none): immutable configured workspace UUID
 */
const gchar *venture_tenant_service_get_workspace_id(VentureTenantService *self);
/**
 * venture_tenant_service_get_origin:
 * @self: service
 * Returns: (nullable) (transfer none): immutable configured public origin
 */
const gchar *venture_tenant_service_get_origin(VentureTenantService *self);
/**
 * venture_tenant_service_account_authority:
 * @self: initialized hosted tenant service
 * @error: (out) (optional): lifecycle, authority or storage refusal
 *
 * Lists the current principal's explicit active memberships, bounded to twenty.
 * The management decision intersects current roles with token snapshots.
 * No arbitrary user lookup or workspace-administrator membership inference.
 *
 * Returns: (transfer full) (nullable): current account authority document
 */
JsonNode *venture_tenant_service_account_authority(VentureTenantService *self, GError **error);

/**
 * venture_tenant_service_account_identity:
 * @self: initialized hosted service
 * @organization_id: owning organization, greater than zero
 * @error: (out) (optional): lifecycle or authority refusal
 *
 * Describes one provisioning account for the authenticated principal in the
 * database access scope. The caller must authenticate credentials before
 * entering that scope. Rechecks current tenant and organization authority,
 * including the token's membership snapshot; no tenant-admin access is granted.
 * Only active workspaces and organization owners/administrators are accepted.
 * Returns: (transfer full) (nullable): canonical account identity, or %NULL
 */
JsonNode *venture_tenant_service_account_identity(VentureTenantService *self,
	gint64 organization_id, GError **error);
/**
 * venture_tenant_service_hosted_signup:
 * @self: the hosted tenant service
 * @idempotency_key: caller's key, 1-128 of `[A-Za-z0-9._:-]`
 * @email: address the caller has verified
 * @issuer: https URL of the caller's identity realm, kept as evidence
 * @subject: provider subject, kept as evidence; never a sign-in link
 * @business_name: name of the organization to create
 * @first_name: required given name; surrounding ASCII whitespace is trimmed
 * @last_name: required family name; surrounding ASCII whitespace is trimmed
 * @timezone: (nullable): IANA zone saved on the new organization, for
 *   example America/New_York; %NULL leaves it blank (read as UTC)
 * @created: (out) (optional): %TRUE when this call wrote the sign-up
 * @error: return location for a #GError
 *
 * Finishes a self sign-up for a workspace administrator's service token:
 * links the active member holding @email (ASCII case-insensitive) or makes
 * a passwordless one, creates the organization and its owner membership,
 * and stores a receipt, in one transaction. A receipt for the same key and
 * request is replayed without writing; a different request is a conflict.
 * Names are each 1-200 UTF-8 characters after trimming, without controls.
 * Their trimmed values form the new user's display name and are included in
 * the request hash. Linking an existing member never changes their name.
 * A @timezone that GLib cannot resolve is refused before anything is
 * written. It is not part of the request hash: a replay never changes the
 * saved zone.
 *
 * Returns: (transfer full) (nullable): the account reference, or %NULL
 */
JsonNode *venture_tenant_service_hosted_signup(VentureTenantService *self, const gchar *idempotency_key,
	const gchar *email, const gchar *issuer, const gchar *subject, const gchar *business_name,
	const gchar *first_name, const gchar *last_name, const gchar *timezone,
	gboolean *created, GError **error);
/**
 * venture_tenant_service_hosted_owner:
 * @self: the hosted tenant service
 * @issuer: https URL of the identity realm, as sent at sign-up
 * @subject: provider subject, as sent at sign-up
 * @error: return location for a #GError
 *
 * Reads the business a hosted sign-up made for @issuer and @subject
 * (matched exactly; the earliest receipt if the person signed up more than
 * once), under the authority of venture_tenant_service_check_trusted_service().
 * No such receipt, or a business or owner removed since, is
 * %VENTURE_ERROR_NOT_FOUND. The earliest receipt answers when the same
 * issuer and subject signed up more than once; a later one is not tried
 * when that earliest business or owner is gone.
 *
 * Returns: (transfer full) (nullable): {organization_id, business_name,
 *   first_name, last_name, email}, or %NULL with @error
 */
JsonNode *venture_tenant_service_hosted_owner(VentureTenantService *self,
	const gchar *issuer, const gchar *subject, GError **error);
/**
 * venture_tenant_service_hosted_schedule_token:
 * @self: the tenant service
 * @organization_id: the business from a hosted sign-up
 * @revoke: %TRUE to revoke without a replacement
 * @error: return location for an error
 *
 * Changes only the schedule token for the specified business.
 * Returns: (transfer full) (nullable): a one-time token or revocation result
 */
JsonNode *venture_tenant_service_hosted_schedule_token(VentureTenantService *self,
	gint64 organization_id, gboolean revoke, GError **error);
/**
 * venture_tenant_service_trusts_identity:
 * @issuer: (nullable): an issuer to compare, or %NULL for any
 *
 * Returns: whether this hosted workspace trusts an identity provider
 * (hosted.identity_issuer), and that it is @issuer when one is given
 */
gboolean venture_tenant_service_trusts_identity(VentureTenantService *self, const gchar *issuer);
/**
 * venture_tenant_service_identity_principal:
 * @token: a bearer value that may be the provider's access token
 *
 * Verifies @token against the trusted provider (signature, issuer, audience,
 * times) and resolves its subject through an active link to an active user
 * who has not signed out everywhere since it was issued.
 *
 * Returns: (transfer full) (nullable): that user as a principal, marked
 *   provider_token, or %NULL
 */
VentureAuthPrincipal *venture_tenant_service_identity_principal(VentureTenantService *self, const gchar *token);
/**
 * venture_tenant_service_link_identity:
 * @token: the person's own provider access token
 *
 * Links the subject of @token to the current actor, who must be signed in to
 * Venture itself (a session or their own API token, never a provider token).
 * The same link again is accepted; a subject linked to someone else is a
 * conflict.
 *
 * Returns: (transfer full) (nullable): {linked, issuer}, or %NULL with @error
 */
JsonNode *venture_tenant_service_link_identity(VentureTenantService *self, const gchar *token, GError **error);
/**
 * venture_tenant_service_check_trusted_service:
 * @self: the hosted tenant service
 * @actor_user_id: (out) (optional): the administrator the token belongs to
 * @error: return location for a #GError
 *
 * The authority of a trusted-service operation such as the hosted
 * sign-up or hosted billing: the current principal, read from the
 * database access scope, must be a write-capable bearer token of an active
 * member who is a workspace administrator both now and as the token
 * captured it when minted, in an initialized hosted workspace whose
 * lifecycle allows writes. Platform roles are not tenant authority.
 *
 * Returns: %TRUE when the operation may proceed
 */
gboolean venture_tenant_service_check_trusted_service(VentureTenantService *self, gint64 *actor_user_id, GError **error);
/**
 * venture_tenant_service_check_organization_owner:
 * @self: the hosted tenant service
 * @organization_id: the business the operation acts on
 * @membership_version: (out) (optional): version of the owner membership judged
 * @error: return location for a #GError
 *
 * The authority of an owner's own operation on their business, such as a
 * plan switch or an invitation: the current principal, read from the
 * database access scope, must be an active hosted member holding an active
 * explicit owner membership of @organization_id, with a write-capable
 * credential whose minted snapshot also says owner. Workspace
 * administration does not stand in for ownership, and a later promotion
 * never enlarges an existing token.
 *
 * Returns: %TRUE when the operation may proceed
 */
gboolean venture_tenant_service_check_organization_owner(VentureTenantService *self, gint64 organization_id,
	gint64 *membership_version, GError **error);
/**
 * venture_tenant_service_check_operation:
 * @self: service
 * @write: whether an operation writes or starts an external side effect
 * @error: (out) (optional): lifecycle refusal
 *
 * Re-reads durable lifecycle state. Internal callers are not maintenance
 * operators merely because they lack a request actor.
 * Returns: whether the operation may proceed
 */
gboolean venture_tenant_service_check_operation(VentureTenantService *self, gboolean write, GError **error);
/**
 * venture_tenant_service_check_write:
 * @self: service
 * @entity: proposed record mutation
 * @error: (out) (optional): refusal
 *
 * Protects hosted control records through every repository writer, including
 * deletion and internal jobs. Dedicated service operations hold narrow scopes.
 * Returns: whether the record mutation is permitted
 */
gboolean venture_tenant_service_check_write(VentureTenantService *self, VentureEntity *entity, GError **error);
/**
 * venture_tenant_service_bootstrap_admin:
 * @self: initialized hosted service
 * @config: trusted password policy
 * @username: explicit local username, never an email match
 * @password: one-time password obtained privately by the operator
 * @recover: explicitly reset an existing identity and revoke its credentials
 * @reason: required bounded administrative justification
 * @error: (out) (optional): refusal
 *
 * Local operator recovery only: refuses a request principal. Creates an EDITOR
 * with separate tenant administration and organization ADMIN memberships.
 * Returns: whether the atomic administration change committed
 */
gboolean venture_tenant_service_bootstrap_admin(VentureTenantService *self, VentureConfig *config,
	const gchar *username, const gchar *password, gboolean recover, const gchar *reason, GError **error);
/**
 * venture_tenant_service_scope_allows:
 * @scopes: (nullable): an API token's comma-separated scopes
 * @path: the request path
 *
 * The hosted platform's service scopes confine the token that carries one:
 * "hosted:billing" to /api/v1/hosted/billing/, "hosted:provisioning" to every
 * other route under /api/v1/hosted/. A token with both may use either, and
 * any other scope beside them adds nothing. Scopes without one of the two
 * are not judged here.
 *
 * Returns: %FALSE when @scopes confines the token and @path is outside
 */
gboolean venture_tenant_service_scope_allows(const gchar *scopes, const gchar *path);
/**
 * venture_tenant_service_create_service_token:
 * @self: initialized hosted service
 * @username: an existing active workspace administrator
 * @scopes: comma-separated: hosted:provisioning, hosted:billing or both
 * @days: days until the token ends, 1 to 3650, or 0 for until it is revoked
 * @reason: required bounded administrative justification
 * @error: (out) (optional): refusal
 *
 * Mints the credential a trusted service (sign-up, billing) keeps. Local
 * operator only: refuses a request principal, so no session or token can
 * make a credential that outlives the ninety days a member is held to. The
 * token is the administrator's: it is listed with theirs, ends with their
 * authority, and may do only what @scopes names.
 *
 * Returns: (transfer full) (nullable): the secret, kept nowhere else
 */
gchar *venture_tenant_service_create_service_token(VentureTenantService *self,
	const gchar *username, const gchar *scopes, gint days, const gchar *reason, GError **error);
/**
 * venture_tenant_service_is_member:
 * @self: service
 * @user_id: explicit local identity
 * @administrator: require the independent tenant-admin role
 * Returns: whether current durable membership grants the requested authority
 */
gboolean venture_tenant_service_is_member(VentureTenantService *self, gint64 user_id, gboolean administrator);
/**
 * venture_tenant_service_check_principal:
 * @self: service
 * @actor: (nullable): authenticated identity
 * @error: (out) (optional): refusal
 * Returns: whether the principal has current tenant authority
 */
gboolean venture_tenant_service_check_principal(VentureTenantService *self, const VentureAuthPrincipal *actor, GError **error);
#define VENTURE_TYPE_TENANT_MAINTENANCE (venture_tenant_maintenance_get_type())
G_DECLARE_FINAL_TYPE(VentureTenantMaintenance, venture_tenant_maintenance, VENTURE, TENANT_MAINTENANCE, GObject)
/**
 * venture_tenant_service_enter_maintenance:
 * @self: verified service
 * @reason: bounded required operator justification
 * @error: (out) (optional): refusal or failed audit
 *
 * Local, synchronous operator scope. Refuses a request principal, records a
 * durable begin, and temporarily permits maintenance while suspended. Never
 * hold this scope across a main-loop dispatch or external asynchronous call.
 * Returns: (transfer full) (nullable): scope; explicitly finish before releasing
 */
VentureTenantMaintenance *venture_tenant_service_enter_maintenance(VentureTenantService *self,
	const gchar *reason, GError **error);
/**
 * venture_tenant_maintenance_finish:
 * @self: operator scope
 * @error: (out) (optional): audit failure
 *
 * Records completion and restores the prior scope. Releasing without finishing
 * records abandonment; it does not turn partial work into a success.
 * Returns: whether completion was recorded
 */
gboolean venture_tenant_maintenance_finish(VentureTenantMaintenance *self, GError **error);
/**
 * venture_tenant_service_check_resource:
 * @self: service
 * @resource: explicitly classified report, action or provider resource
 * @write: starts writes or external effects
 * @error: (out) (optional): refusal
 * Returns: whether lifecycle and explicit resource authority permit the operation
 */
gboolean venture_tenant_service_check_resource(VentureTenantService *self, GObject *resource,
	gboolean write, GError **error);
/**
 * venture_tenant_service_set_state:
 * @self: service
 * @state: active, read_only or suspended
 * @reason: bounded required justification
 * @error: (out) (optional): refusal
 * Returns: whether the interactive tenant administrator's transition committed
 */
gboolean venture_tenant_service_set_state(VentureTenantService *self, const gchar *state,
	const gchar *reason, GError **error);
/**
 * venture_tenant_service_set_membership:
 * @self: service
 * @user_id: existing workspace member
 * @role: admin or member
 * @active: whether membership is active
 * @reason: bounded required justification
 * @error: (out) (optional): refusal
 *
 * Rechecks interactive administration, preserves the last active administrator,
 * and invalidates sessions and API credentials atomically with role changes.
 * Returns: whether the membership transition committed
 */
gboolean venture_tenant_service_set_membership(VentureTenantService *self, gint64 user_id,
	const gchar *role, gboolean active, const gchar *reason, GError **error);
/**
 * venture_tenant_service_invite:
 * @self: service
 * @role: admin or member
 * @organization_id: initial legal organization
 * @organization_role: explicit initial organization role
 * @lifetime_seconds: 60 through 604800 seconds
 * @reason: required bounded justification
 * @error: (out) (optional): refusal
 * Returns: (transfer full) (nullable): persisted invitation with one-time transient capability
 */
VentureTenantInvitation *venture_tenant_service_invite(VentureTenantService *self, const gchar *role,
	gint64 organization_id, VentureOrganizationRole organization_role, guint lifetime_seconds,
	const gchar *reason, GError **error);
/**
 * venture_tenant_service_invite_recovery:
 * @self: service
 * @user_id: explicitly reviewed retained ordinary member identity
 * @lifetime_seconds: 60 through 604800 seconds
 * @reason: required bounded justification
 * @error: (out) (optional): refusal
 *
 * Issues one-time recovery only for an inactive ordinary member whose password
 * was cleared by restore quarantine. Preserves identity, roles and references;
 * changes to the reviewed membership revoke the capability. Available to an
 * interactive administrator during suspension without activating business work.
 * Returns: (transfer full) (nullable): invitation with transient recovery capability
 */
VentureTenantInvitation *venture_tenant_service_invite_recovery(VentureTenantService *self,
	gint64 user_id, guint lifetime_seconds, const gchar *reason, GError **error);
/**
 * venture_tenant_service_accept_invitation:
 * @self: service
 * @config: trusted password policy
 * @capability: privately delivered invitation capability
 * @new_username: (nullable): unused username, or exact retained username for targeted recovery
 * @new_password: (nullable): policy-compliant new password
 * @error: (out) (optional): refusal
 *
 * An authenticated interactive caller accepts for itself and supplies neither
 * new-identity argument. Otherwise creates a new identity; existing usernames
 * and email guesses never select an identity. A targeted recovery capability instead
 * selects only its reviewed retained identity, resets MFA and its password, and
 * can be consumed while suspended without activating business work. Consumption and memberships commit
 * together, and changes to the issuing administrator revoke pending invitations.
 * Returns: (transfer full) (nullable): explicitly accepted local identity
 */
VentureUser *venture_tenant_service_accept_invitation(VentureTenantService *self, VentureConfig *config,
	const gchar *capability, const gchar *new_username, const gchar *new_password, GError **error);
#define VENTURE_TYPE_TENANT_SUPPORT_SCOPE (venture_tenant_support_scope_get_type())
G_DECLARE_FINAL_TYPE(VentureTenantSupportScope, venture_tenant_support_scope, VENTURE, TENANT_SUPPORT_SCOPE, GObject)
/**
 * venture_tenant_service_create_support_grant:
 * @self: verified service
 * @operator_user_id: active explicit local operator identity, without tenant membership
 * @organization_id: one verified legal organization
 * @allow_write: permit explicit scoped record repairs
 * @include_private: explicitly include private records within that organization
 * @emergency: allow bounded direct record access while suspended
 * @lifetime_seconds: 60 through 3600; emergencies at most 900
 * @reason: required bounded operator justification
 * @error: (out) (optional): refusal
 * Returns: (transfer full) (nullable): grant with one-time transient capability
 */
VentureTenantSupportGrant *venture_tenant_service_create_support_grant(VentureTenantService *self,
	gint64 operator_user_id, gint64 organization_id, gboolean allow_write, gboolean include_private,
	gboolean emergency, guint lifetime_seconds, const gchar *reason, GError **error);
/**
 * venture_tenant_service_enter_request:
 * @self: service
 * @actor: (nullable): independently authenticated caller
 * @capability: (nullable): privately supplied support capability
 * @resource: bounded request path, without query or secrets
 * @error: (out) (optional): invalid support authority
 *
 * Always clears any enclosing support authority. A capability additionally
 * requires its named authenticated operator, unexpired grant and one legal
 * organization. Its request audit commits before business access starts.
 * Returns: (transfer full) (nullable): nested request scope
 */
VentureTenantSupportScope *venture_tenant_service_enter_request(VentureTenantService *self,
	const VentureAuthPrincipal *actor, const gchar *capability, const gchar *resource, GError **error);

/**
 * venture_tenant_service_exchange_request: (skip)
 * @self: tenant service
 * @support: (inout): a request scope to make current, or %NULL
 * @maintenance_depth: (inout): its maintenance depth
 *
 * Swaps the current request scope and maintenance depth with the values
 * given. A fiber keeps its own between turns: called once to put them in
 * place and once more to take them out again. Holds no reference.
 */
void venture_tenant_service_exchange_request(VentureTenantService *self,
	VentureTenantSupportScope **support, guint *maintenance_depth);
/**
 * venture_tenant_service_get_support_organization:
 * @self: service
 * Returns: current support organization, or zero when no support request exists
 */
gint64 venture_tenant_service_get_support_organization(VentureTenantService *self);
/**
 * venture_tenant_service_support_allows:
 * @self: service
 * @actor: (nullable): current independently authenticated principal
 * @entity: record being accessed
 * @write: whether access mutates the record
 * @require_emergency: require explicit emergency authority
 * @error: (out) (optional): refusal
 * Returns: whether the live grant authorizes this exact record and operation
 */
gboolean venture_tenant_service_support_allows(VentureTenantService *self, const VentureAuthPrincipal *actor,
	VentureEntity *entity, gboolean write, gboolean require_emergency, GError **error);
/**
 * venture_tenant_service_revoke_support:
 * @self: service
 * @grant_id: existing grant
 * @reason: required bounded reason
 * @error: (out) (optional): refusal
 * Returns: whether an interactive tenant administrator revoked the grant
 */
gboolean venture_tenant_service_revoke_support(VentureTenantService *self, gint64 grant_id,
	const gchar *reason, GError **error);
/**
 * venture_tenant_service_check_support_request:
 * @self: service
 * @actor: independently authenticated operator
 * @write: request writes records
 * @error: (out) (optional): refusal
 * Returns: whether live support authority permits admission; individual records still require exact checks
 */
gboolean venture_tenant_service_check_support_request(VentureTenantService *self,
	const VentureAuthPrincipal *actor, gboolean write, GError **error);
/**
 * venture_tenant_support_scope_set_control:
 * @self: current request scope
 * @control: verified route is an identity or workspace control surface
 *
 * Set from explicit route metadata before dispatch. Allows only identity
 * provider verification while business operations are suspended.
 */
void venture_tenant_support_scope_set_control(VentureTenantSupportScope *self, gboolean control);
/**
 * venture_tenant_service_check_provider:
 * @self: service
 * @provider: explicit provider kind
 * @error: (out) (optional): refusal
 * Returns: whether new provider work is allowed in the current lifecycle and request scope
 */
gboolean venture_tenant_service_check_provider(VentureTenantService *self, const gchar *provider, GError **error);
/**
 * venture_tenant_service_set_state_operator:
 * @self: verified hosted service
 * @state: active, read_only or suspended
 * @reason: bounded required local-operator reason
 * @error: (out) (optional): refusal
 * Returns: whether the audited offline lifecycle transition committed
 */
gboolean venture_tenant_service_set_state_operator(VentureTenantService *self, const gchar *state,
	const gchar *reason, GError **error);
/**
 * venture_tenant_service_status:
 * @self: verified hosted service
 * @error: (out) (optional): refusal
 * Returns: (transfer full) (nullable): non-secret identity and lifecycle JSON for authorized administration
 */
JsonNode *venture_tenant_service_status(VentureTenantService *self, GError **error);
/**
 * venture_tenant_service_verify_existing:
 * @self: configured service
 * @error: (out) (optional): identity mismatch or malformed existing schema
 *
 * Checks an existing binding before migrations or providers can write. An
 * absent table is permitted only as uninitialized startup awaiting migration.
 * Returns: whether existing database identity matches configured authority
 */
gboolean venture_tenant_service_verify_existing(VentureTenantService *self, GError **error);
/**
 * venture_tenant_service_enter_migration:
 * @self: configured service
 * @error: (out) (optional): refusal
 *
 * Explicit local startup scope: verifies existing identity first and permits
 * initial schema creation when no workspace table exists. Finish only after
 * initialization. The migration ledger covers failures before an audit table
 * exists; a completed initial migration also records its workspace event.
 * Returns: (transfer full) (nullable): synchronous startup migration scope
 */
VentureTenantMaintenance *venture_tenant_service_enter_migration(VentureTenantService *self, GError **error);
/**
 * venture_tenant_actions_register:
 * @database: service repository
 *
 * Registers classified lifecycle, membership, invitation and support-revocation
 * actions for the generic UI, REST API and command-line action surfaces.
 */
void venture_tenant_actions_register(VentureDatabase *database);
/**
 * venture_tenant_service_bootstrap_operator:
 * @self: verified hosted service
 * @config: trusted password policy
 * @username: explicit named operator identity
 * @password: one-time password supplied privately
 * @recover: explicitly reset existing credentials
 * @reason: bounded required local-operator justification
 * @error: (out) (optional): refusal
 *
 * Creates a VIEWER identity without tenant membership or business authority.
 * Refuses conversion of tenant members. Each support request additionally
 * requires a separately issued, scoped and expiring grant.
 * Returns: whether the audited local operation committed
 */
gboolean venture_tenant_service_bootstrap_operator(VentureTenantService *self, VentureConfig *config,
	const gchar *username, const gchar *password, gboolean recover, const gchar *reason, GError **error);
/**
 * venture_tenant_service_is_maintenance:
 * @self: service
 * Returns: whether a verified synchronous operator maintenance scope is active
 */
gboolean venture_tenant_service_is_maintenance(VentureTenantService *self);
/**
 * venture_tenant_service_revoke_credentials:
 * @self: verified hosted service
 * @reason: bounded required operator explanation
 * @error: (out) (optional): refusal or transactional failure
 *
 * Offline restore quarantine. Atomically suspends the workspace, disables all
 * user logins, clears local password verifiers, invalidates sessions and pending
 * invitations, revokes API/support capabilities and disables OIDC links. Retains
 * memberships and business data for explicit recovery review. Subsequent named
 * bootstrap recovery supplies fresh credentials; activation is a separate act.
 * Returns: whether durable quarantine committed and its maintenance audit finished
 */
gboolean venture_tenant_service_revoke_credentials(VentureTenantService *self,
	const gchar *reason, GError **error);
/**
 * venture_tenant_service_owner_invite:
 * @self: the hosted tenant service
 * @organization_id: the owner's business
 * @email: where the invitation is sent; never matched to an identity
 * @name: (nullable): the invitee's name, for the greeting
 * @role: the business role on acceptance: admin, editor, accountant or viewer
 * @idempotency_key: the owner's key, 1-128 of `[A-Za-z0-9._:-]`
 * @created: (out) (optional): %TRUE when this call made and sent the invitation
 * @error: return location for a #GError
 *
 * The business's owner (venture_tenant_service_check_organization_owner())
 * invites someone to it. The invitation is an ordinary workspace invitation
 * for an ordinary member, pinned to the owner's authority, and its link is
 * queued in the business's own outbox, so it goes out in the business's own
 * mail. The same key and request again answers the first invitation and
 * sends nothing; the same key for another request is a conflict, and so is
 * a second pending invitation for the same address.
 *
 * Returns: (transfer full) (nullable): the invitation and its delivery state, never its capability
 */
JsonNode *venture_tenant_service_owner_invite(VentureTenantService *self, gint64 organization_id, const gchar *email,
	const gchar *name, const gchar *role, const gchar *idempotency_key, gboolean *created, GError **error);
/**
 * venture_tenant_service_owner_invitations:
 * @self: the hosted tenant service
 * @organization_id: the owner's business
 * @error: return location for a #GError
 *
 * Every invitation the business's owners issued, newest first, with its
 * state (pending, accepted, revoked or expired) and the outbox's delivery
 * state. Refused past 200 rather than cut short.
 *
 * Returns: (transfer full) (nullable): {organization_id, invitations}
 */
JsonNode *venture_tenant_service_owner_invitations(VentureTenantService *self, gint64 organization_id, GError **error);
/**
 * venture_tenant_service_owner_resend:
 * @self: the hosted tenant service
 * @organization_id: the owner's business
 * @invitation_id: one of its owner invitations
 * @idempotency_key: the owner's key for this resend
 * @sent: (out) (optional): %TRUE when this call sent the invitation again
 * @error: return location for a #GError
 *
 * Sends a pending or expired invitation again with a new link and a new
 * expiry; the old link stops working. Repeating the key of the latest send
 * sends nothing. An accepted or revoked invitation is a conflict.
 *
 * Returns: (transfer full) (nullable): the invitation and its delivery state
 */
JsonNode *venture_tenant_service_owner_resend(VentureTenantService *self, gint64 organization_id, gint64 invitation_id,
	const gchar *idempotency_key, gboolean *sent, GError **error);
/**
 * venture_tenant_service_owner_revoke:
 * @self: the hosted tenant service
 * @organization_id: the owner's business
 * @invitation_id: one of its owner invitations
 * @error: return location for a #GError
 *
 * Revokes an invitation: its link is never accepted afterwards, and a
 * message the relay does not have yet is cancelled. Revoking twice is the
 * same answer; an accepted invitation is a conflict.
 *
 * Returns: (transfer full) (nullable): the invitation and its delivery state
 */
JsonNode *venture_tenant_service_owner_revoke(VentureTenantService *self, gint64 organization_id, gint64 invitation_id,
	GError **error);
G_END_DECLS
#endif
