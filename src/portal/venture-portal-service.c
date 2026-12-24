/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "venture.h"
#include "portal/venture-portal-private.h"
#include "db/venture-database-context-private.h"
#include <sys/random.h>
#include <errno.h>
#include <string.h>

struct _VenturePortalService
{
	GObject parent_instance;
	VentureDatabase *database;
	VentureEntity *writing;
};
G_DEFINE_FINAL_TYPE(VenturePortalService, venture_portal_service, G_TYPE_OBJECT)

static gboolean
refuse(GError **error, const gchar *message)
{
	g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION, "VenturePortalService: %s", message);
	return FALSE;
}

static void
get_property(GObject *object, guint id, GValue *value, GParamSpec *spec)
{
	if (id == 1)
		g_value_set_object(value, VENTURE_PORTAL_SERVICE(object)->database);
	else
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, spec);
}

static void
set_property(GObject *object, guint id, const GValue *value, GParamSpec *spec)
{
	VenturePortalService *self = VENTURE_PORTAL_SERVICE(object);
	if (id == 1)
	{
		self->database = g_value_get_object(value);
		if (self->database != NULL)
			g_object_add_weak_pointer(G_OBJECT(self->database), (gpointer *)&self->database);
	}
	else
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, spec);
}

static void
finalize(GObject *object)
{
	VenturePortalService *self = VENTURE_PORTAL_SERVICE(object);
	if (self->database != NULL)
		g_object_remove_weak_pointer(G_OBJECT(self->database), (gpointer *)&self->database);
	G_OBJECT_CLASS(venture_portal_service_parent_class)->finalize(object);
}

static void
venture_portal_service_class_init(VenturePortalServiceClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);
	object_class->get_property = get_property;
	object_class->set_property = set_property;
	object_class->finalize = finalize;
	g_object_class_install_property(object_class, 1,
		g_param_spec_object("database", "Database", "Owning database", VENTURE_TYPE_DATABASE,
			G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS));
}

static void
venture_portal_service_init(VenturePortalService *self)
{
	(void)self;
}

VenturePortalService *
venture_portal_service_get(VentureDatabase *database)
{
	VenturePortalService *self;
	g_return_val_if_fail(VENTURE_IS_DATABASE(database), NULL);
	self = g_object_get_data(G_OBJECT(database), "venture-portal-service");
	if (self == NULL)
	{
		self = g_object_new(VENTURE_TYPE_PORTAL_SERVICE, "database", database, NULL);
		g_object_set_data_full(G_OBJECT(database), "venture-portal-service", self, g_object_unref);
	}
	return self;
}

gboolean
venture_portal_check_write(VentureDatabase *database, VentureEntity *record, gboolean removal, GError **error)
{
	VenturePortalService *self;
	(void)removal;
	if (record == NULL || database == NULL || !VENTURE_IS_CUSTOMER_PORTAL_ACCESS(record))
		return TRUE;
	self = venture_portal_service_get(database);
	if (self->writing == record)
		return TRUE;
	return refuse(error, "customer portal access is owned by VenturePortalService");
}

static gboolean
save_owned(VenturePortalService *self, VentureEntity *record, const VentureActor *actor, GError **error)
{
	gboolean ok;
	venture_database_turn_take(self->database);
	self->writing = record;
	ok = venture_database_save(self->database, record, actor, error);
	self->writing = NULL;
	venture_database_turn_give(self->database);
	return ok;
}

static gchar *
secret(GError **error)
{
	guchar bytes[32];
	gchar *result;
	gsize used = 0;
	guint i;
	while (used < sizeof(bytes))
	{
		ssize_t n = getrandom(bytes + used, sizeof(bytes) - used, 0);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
		{
			refuse(error, "cannot obtain secure random bytes");
			return NULL;
		}
		used += (gsize)n;
	}
	result = g_malloc(65);
	for (i = 0; i < sizeof(bytes); i++)
		g_snprintf(result + 2 * i, 3, "%02x", bytes[i]);
	return result;
}

VentureEntity *
venture_portal_invited_company(VentureDatabase *database, gint64 organization_id, gint64 company_id, GError **error)
{
	g_autoptr(VentureEntity) company = NULL;
	g_autoptr(GError) failure = NULL;
	if (company_id > 0)
		company = venture_database_get(database, VENTURE_TYPE_COMPANY, company_id, &failure);
	if (failure != NULL)
	{
		g_propagate_error(error, g_steal_pointer(&failure));
		return NULL;
	}
	/* Another organization's company and no company read the same. */
	if (company == NULL || venture_entity_is_deleted(company) ||
		venture_entity_get_organization_id(company) != organization_id)
	{
		refuse(error, "an invitation needs a company in this organization");
		return NULL;
	}
	return g_steal_pointer(&company);
}

VentureEntity *
venture_portal_service_invite(VenturePortalService *self, gint64 organization_id, gint64 company_id,
	const gchar *email, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureCustomerPortalAccess) access = NULL;
	g_autoptr(VentureEntity) company = NULL;
	g_autofree gchar *token = NULL;
	g_return_val_if_fail(VENTURE_IS_PORTAL_SERVICE(self), NULL);
	/* Company zero is every invoice and subscription with no company. */
	company = venture_portal_invited_company(self->database, organization_id, company_id, error);
	if (company == NULL)
		return NULL;
	token = secret(error);
	if (token == NULL)
		return NULL;
	access = venture_customer_portal_access_new();
	venture_entity_set_organization_id(VENTURE_ENTITY(access), organization_id);
	g_object_set(access, "company-id", company_id, "token", token, "email", email ? email : "",
		"revoked", FALSE, NULL);
	if (!save_owned(self, VENTURE_ENTITY(access), actor, error))
		return NULL;
	return VENTURE_ENTITY(g_steal_pointer(&access));
}

gboolean
venture_portal_service_revoke(VenturePortalService *self, VentureCustomerPortalAccess *access,
	const VentureActor *actor, GError **error)
{
	g_return_val_if_fail(VENTURE_IS_PORTAL_SERVICE(self), FALSE);
	g_object_set(access, "revoked", TRUE, NULL);
	return save_owned(self, VENTURE_ENTITY(access), actor, error);
}

/* The invitation mail for an access row, the bearer link in the private
 * body only. Sending and previewing both build it here. */
VentureMailMessage *
venture_portal_service_invitation_message(VentureEntity *access, const gchar *base_url)
{
	VentureMailMessage *message;
	gboolean supplier = g_strcmp0(venture_entity_get_entity_name(access), "supplier_portal_access") == 0;
	g_autofree gchar *token = NULL, *email = NULL, *body = NULL, *key = NULL;
	g_autofree gchar *base = g_strdup(base_url != NULL ? base_url : "");
	g_object_get(access, "token", &token, "email", &email, NULL);
	while (g_str_has_suffix(base, "/"))
		base[strlen(base) - 1] = '\0';
	body = g_strdup_printf("Your private Venture accounting portal invitation:\n%s/%s/%s\nKeep this link private.",
		base, supplier ? "supplier" : "portal", token);
	key = g_strdup_printf("portal-invitation:%s", venture_entity_get_uuid(access));
	message = venture_mail_message_new();
	g_object_set(message, "organization-id", venture_entity_get_organization_id(access), "to", email,
		"subject", supplier ? "Your supplier portal invitation" : "Your customer portal invitation",
		"text-body", "Private accounting portal invitation", "private-text-body", body,
		"idempotency-key", key, "related-type", venture_entity_get_entity_name(access),
		"related-id", venture_entity_get_id(access), NULL);
	return message;
}

static VentureMailMessage *
invitation_preview(VentureContext *context, gint64 org, gint64 id, GDateTime *now, GPtrArray *notes, GError **error)
{
	g_autoptr(VentureEntity) access = venture_database_get(venture_context_get_database(context),
		VENTURE_TYPE_CUSTOMER_PORTAL_ACCESS, id, NULL);
	g_autofree gchar *base = NULL;
	gboolean revoked = FALSE;
	(void)now;
	if (access == NULL || venture_entity_is_deleted(access) || venture_entity_get_organization_id(access) != org)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND, "Portal access not found");
		return NULL;
	}
	g_object_get(venture_context_get_config(context), "server-base-url", &base, NULL);
	if (venture_string_is_empty(base))
	{
		refuse(error, "Invitations require server.base_url with a public HTTPS URL");
		return NULL;
	}
	g_object_get(access, "revoked", &revoked, NULL);
	if (revoked && notes != NULL)
		g_ptr_array_add(notes, g_strdup("This access is revoked; its link no longer opens the portal."));
	return venture_portal_service_invitation_message(access, base);
}

static const VentureMailPreviewKind invitation_kind = {
	"portal-invitation", "Customer portal invitation", "receivables", "customer_portal_access",
	"customer_portal_access", FALSE, invitation_preview
};

void
venture_portal_preview_register(void)
{
	venture_mail_preview_register(&invitation_kind);
}

VentureEntity *
venture_portal_service_send_invitation(VenturePortalService *self, const gchar *base_url,
	gboolean supplier, gint64 organization_id, gint64 company_id, const gchar *email,
	const VentureActor *actor, GError **error)
{
	g_autoptr(GUri) uri = NULL;
	g_autoptr(VentureEntity) access = NULL;
	g_autoptr(VentureMailMessage) message = NULL;
	g_autoptr(VentureMailMessage) queued = NULL;
	g_return_val_if_fail(VENTURE_IS_PORTAL_SERVICE(self), NULL);
	/* Do not mint unusable credentials or send them over an insecure origin. */
	if (!venture_string_is_empty(base_url))
		uri = g_uri_parse(base_url, G_URI_FLAGS_NONE, NULL);
	if (uri == NULL || g_strcmp0(g_uri_get_scheme(uri), "https") != 0 ||
		venture_string_is_empty(g_uri_get_host(uri)) || g_uri_get_userinfo(uri) != NULL ||
		g_uri_get_query(uri) != NULL || g_uri_get_fragment(uri) != NULL)
	{
		refuse(error, "Invitations require server.base_url with a public HTTPS URL without credentials, query or fragment");
		return NULL;
	}
	if (venture_string_is_empty(email) || strchr(email, '@') == NULL ||
		strpbrk(email, "\r\n") != NULL)
	{
		refuse(error, "An invitation requires a valid email recipient");
		return NULL;
	}
	if (venture_entity_registry_lookup(venture_entity_registry_get_default(),
		supplier ? "supplier_portal_access" : "customer_portal_access") == G_TYPE_INVALID)
	{
		refuse(error, "The portal module is disabled");
		return NULL;
	}
	if (!venture_database_begin(self->database, error))
		return NULL;
	access = supplier ? venture_portal_service_invite_supplier(self, organization_id, company_id, email, actor, error) :
		venture_portal_service_invite(self, organization_id, company_id, email, actor, error);
	if (access == NULL)
		goto fail;
	message = venture_portal_service_invitation_message(access, base_url);
	queued = venture_mail_outbox_enqueue(venture_database_get_mail_outbox(self->database), message, actor, error);
	if (queued == NULL)
		goto fail;
	if (!venture_database_commit(self->database, error))
		return NULL;
	return g_steal_pointer(&access);
fail:
	venture_database_rollback(self->database);
	return NULL;
}

VentureEntity *
venture_portal_service_lookup(VenturePortalService *self, const gchar *token, GError **error)
{
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(VentureEntity) access = NULL;
	gint64 company = 0;
	gboolean revoked;
	g_return_val_if_fail(VENTURE_IS_PORTAL_SERVICE(self), NULL);
	/* A bearer URL must stop working when its owning module is disabled. */
	if (venture_entity_registry_lookup(venture_entity_registry_get_default(), "customer_portal_access") == G_TYPE_INVALID ||
		token == NULL || strlen(token) != 64)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND, "Not found");
		return NULL;
	}
	query = venture_query_new(VENTURE_TYPE_CUSTOMER_PORTAL_ACCESS);
	venture_query_add_filter_string(query, "token", VENTURE_FILTER_OP_EQ, token, NULL);
	access = venture_database_find_one(self->database, query, error);
	if (access == NULL)
	{
		g_clear_error(error);
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND, "Not found");
		return NULL;
	}
	g_object_get(access, "revoked", &revoked, "company-id", &company, NULL);
	/* An invitation once accepted no company at all; such a link names
	 * nobody and opens nothing. */
	if (revoked || company <= 0)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND, "Not found");
		return NULL;
	}
	return g_steal_pointer(&access);
}

gboolean
venture_portal_invoice_visible(VentureDatabase *database, VentureEntity *invoice)
{
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(VentureEntity) issued = NULL;
	gint status = VENTURE_INVOICE_STATUS_DRAFT;
	if (venture_entity_is_deleted(invoice))
		return FALSE;
	g_object_get(invoice, "status", &status, NULL);
	if (status != VENTURE_INVOICE_STATUS_VOID)
		return status != VENTURE_INVOICE_STATUS_DRAFT;
	query = venture_query_new(VENTURE_TYPE_INVOICE_EVENT);
	venture_query_set_organization(query, venture_entity_get_organization_id(invoice));
	venture_query_add_filter_int(query, "invoice-id", VENTURE_FILTER_OP_EQ, venture_entity_get_id(invoice), NULL);
	venture_query_add_filter_string(query, "kind", VENTURE_FILTER_OP_EQ, "issue", NULL);
	issued = venture_database_find_one(database, query, NULL);
	return issued != NULL;
}

GPtrArray *
venture_portal_service_invoices(VenturePortalService *self, VentureCustomerPortalAccess *access, GError **error)
{
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_INVOICE);
	g_autoptr(GPtrArray) rows = NULL;
	gint64 company, org;
	guint i;
	g_object_get(access, "company-id", &company, NULL);
	org = venture_entity_get_organization_id(VENTURE_ENTITY(access));
	venture_query_set_organization(query, org);
	venture_query_set_limit(query, 0);
	venture_query_add_filter_int(query, "company-id", VENTURE_FILTER_OP_EQ, company, NULL);
	rows = venture_database_find(self->database, query, error);
	if (rows == NULL)
		return NULL;
	for (i = 0; i < rows->len; )
	{
		if (venture_portal_invoice_visible(self->database, g_ptr_array_index(rows, i)))
			i++;
		else
			g_ptr_array_remove_index(rows, i);
	}
	return g_steal_pointer(&rows);
}

static gboolean
portal_invoice_allowed(VenturePortalService *self, VentureCustomerPortalAccess *access,
	gint64 invoice_id, GError **error)
{
	g_autoptr(VentureEntity) invoice = NULL;
	gint64 company, invoice_company, org;
	gint status;
	g_return_val_if_fail(VENTURE_IS_PORTAL_SERVICE(self), FALSE);
	g_object_get(access, "company-id", &company, NULL);
	org = venture_entity_get_organization_id(VENTURE_ENTITY(access));
	invoice = venture_database_get(self->database, VENTURE_TYPE_INVOICE, invoice_id, error);
	if (invoice == NULL)
		return FALSE;
	if (venture_entity_get_organization_id(invoice) != org)
		return refuse(error, "invoice is not in this organization");
	g_object_get(invoice, "company-id", &invoice_company, "status", &status, NULL);
	if (invoice_company != company)
		return refuse(error, "invoice does not belong to this customer");
	if (status != VENTURE_INVOICE_STATUS_SENT && status != VENTURE_INVOICE_STATUS_PARTIALLY_PAID)
		return refuse(error, "only issued open invoices can be paid");
	return TRUE;
}

gboolean
venture_portal_service_pay(VenturePortalService *self, VentureCustomerPortalAccess *access,
	gint64 invoice_id, const VentureMoney *amount, const VentureActor *actor, GError **error)
{
	(void)amount;
	(void)actor;
	if (!portal_invoice_allowed(self, access, invoice_id, error))
		return FALSE;
	return refuse(error,
		"the customer portal cannot record a receipt; pay through Checkout");
}

VentureStripeCheckout *
venture_portal_service_checkout(VenturePortalService *self, VentureStripeService *stripe,
	const gchar *token, gint64 invoice_id, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureEntity) access = NULL;
	g_autoptr(VentureStripeService) configured = NULL;

	access = venture_portal_service_lookup(self, token, error);
	if (access == NULL || !portal_invoice_allowed(self, VENTURE_CUSTOMER_PORTAL_ACCESS(access), invoice_id, error))
		return NULL;
	if (stripe == NULL)
	{
		configured = venture_stripe_service_for_organization(self->database,
			venture_entity_get_organization_id(access), NULL, error);
		if (!configured) return NULL;
		stripe = configured;
	}
	return venture_stripe_service_checkout(stripe, invoice_id, actor, error);
}

static gboolean
portal_allowed(VentureAction *action, VentureEntity *entity, const VentureActor *actor, GError **error)
{
	(void)action;
	(void)entity;
	(void)actor;
	(void)error;
	return TRUE;
}

static VentureEntity *
portal_invoke(VentureAction *action, VentureEntity *entity, GHashTable *params,
	const VentureActor *actor, GError **error)
{
	g_autofree gchar *name = NULL;
	g_object_get(action, "name", &name, NULL);
	(void)params;
	if (g_strcmp0(name, "revoke") == 0)
		return venture_portal_service_revoke(venture_action_get_data(action),
			VENTURE_CUSTOMER_PORTAL_ACCESS(entity), actor, error) ? g_object_ref(entity) : NULL;
	return NULL;
}

void
venture_portal_actions_register(VentureDatabase *database)
{
	g_autoptr(VentureAction) action = g_object_new(VENTURE_TYPE_ACTION, "data-class", VENTURE_DATA_CLASS_TENANT, "type-name", "customer_portal_access",
		"name", "revoke", "label", "Revoke", "description", "Revoke portal access without deleting history",
		"stageable", FALSE, "roles", VENTURE_USER_ROLE_EDITOR, NULL);
	g_autoptr(GError) error = NULL;
	venture_action_registry_register(venture_database_get_action_registry(database), action,
		portal_allowed, portal_invoke, venture_portal_service_get(database), NULL, &error);
}

/* --- Subscriptions ---------------------------------------------------------
 *
 * A customer manages their own plan here, and only through
 * venture_billing_service_execute(), so every rule an operator is held to
 * -- the plan's venture, the price being offered, the version the page was
 * read at -- holds for them too. What they may do is deliberately less
 * than an operator: switch to another price the same venture sells (at
 * renewal unless they ask for now) or cancel at renewal. Nothing here
 * pauses, cancels immediately or touches seats.
 */

static gboolean
not_found(GError **error)
{
	g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND, "Not found");
	return FALSE;
}

static gboolean
billing_available(void)
{
	return venture_entity_registry_lookup(venture_entity_registry_get_default(), "customer_subscription") != G_TYPE_INVALID;
}

/*
 * The subscription @id if the invited customer owns it. Another customer's
 * subscription, another organization's, a deleted one or one that does
 * not exist are all the same answer, NOT_FOUND, so a guessed id says
 * nothing about whether it exists.
 */
static VentureEntity *
own_subscription(VenturePortalService *self, VentureCustomerPortalAccess *access, gint64 id, GError **error)
{
	g_autoptr(VentureEntity) sub = NULL;
	gint64 company = 0, owner = 0;
	if (!billing_available() || id <= 0)
	{
		not_found(error);
		return NULL;
	}
	sub = venture_database_get(self->database, VENTURE_TYPE_CUSTOMER_SUBSCRIPTION, id, NULL);
	g_object_get(access, "company-id", &company, NULL);
	if (sub != NULL)
		g_object_get(sub, "company-id", &owner, NULL);
	if (sub == NULL || venture_entity_is_deleted(sub) || owner != company ||
		venture_entity_get_organization_id(sub) != venture_entity_get_organization_id(VENTURE_ENTITY(access)))
	{
		not_found(error);
		return NULL;
	}
	return g_steal_pointer(&sub);
}

GPtrArray *
venture_portal_service_subscriptions(VenturePortalService *self, VentureCustomerPortalAccess *access, GError **error)
{
	g_autoptr(VentureQuery) query = NULL;
	gint64 company = 0;
	g_return_val_if_fail(VENTURE_IS_PORTAL_SERVICE(self), NULL);
	if (!billing_available())
		return g_ptr_array_new_with_free_func(g_object_unref);
	g_object_get(access, "company-id", &company, NULL);
	query = venture_query_new(VENTURE_TYPE_CUSTOMER_SUBSCRIPTION);
	venture_query_set_organization(query, venture_entity_get_organization_id(VENTURE_ENTITY(access)));
	venture_query_set_limit(query, 0);
	if (!venture_query_add_filter_int(query, "company-id", VENTURE_FILTER_OP_EQ, company, error) ||
		!venture_query_add_order(query, "id", VENTURE_SORT_ASCENDING, error))
		return NULL;
	return venture_database_find(self->database, query, error);
}

GPtrArray *
venture_portal_service_offered_prices(VenturePortalService *self, VentureCustomerPortalAccess *access,
	gint64 subscription_id, GError **error)
{
	g_autoptr(VentureEntity) sub = NULL;
	g_autoptr(VentureEntity) current = NULL;
	g_autoptr(VentureEntity) current_plan = NULL;
	g_autoptr(VentureQuery) plans_query = NULL;
	g_autoptr(GPtrArray) plans = NULL;
	g_autofree gchar *currency = NULL;
	GPtrArray *offered;
	gint64 price_id = 0, plan_id = 0, venture = 0;
	guint i;
	g_return_val_if_fail(VENTURE_IS_PORTAL_SERVICE(self), NULL);
	sub = own_subscription(self, access, subscription_id, error);
	if (sub == NULL)
		return NULL;
	g_object_get(sub, "plan-price-id", &price_id, NULL);
	current = venture_database_get(self->database, VENTURE_TYPE_PLAN_PRICE, price_id, error);
	if (current == NULL)
		return NULL;
	g_object_get(current, "plan-id", &plan_id, "currency", &currency, NULL);
	current_plan = venture_database_get(self->database, VENTURE_TYPE_PLAN, plan_id, error);
	if (current_plan == NULL)
		return NULL;
	/* The venture that sells what they have now -- or, for a shared plan,
	 * the shared plans. A customer is never shown another venture's
	 * products; the billing service would refuse them anyway. */
	g_object_get(current_plan, "venture-id", &venture, NULL);
	plans_query = venture_query_new(VENTURE_TYPE_PLAN);
	venture_query_set_organization(plans_query, venture_entity_get_organization_id(sub));
	venture_query_set_limit(plans_query, 0);
	if (!venture_query_add_filter_int(plans_query, "venture-id", VENTURE_FILTER_OP_EQ, venture, error) ||
		!venture_query_add_order(plans_query, "id", VENTURE_SORT_ASCENDING, error))
		return NULL;
	plans = venture_database_find(self->database, plans_query, error);
	if (plans == NULL)
		return NULL;
	offered = g_ptr_array_new_with_free_func(g_object_unref);
	for (i = 0; i < plans->len; i++)
	{
		VentureEntity *plan = g_ptr_array_index(plans, i);
		g_autoptr(VentureQuery) q = NULL;
		g_autoptr(GPtrArray) prices = NULL;
		gboolean active = FALSE;
		guint j;
		g_object_get(plan, "active", &active, NULL);
		if (!active)
			continue;
		q = venture_query_new(VENTURE_TYPE_PLAN_PRICE);
		venture_query_set_organization(q, venture_entity_get_organization_id(sub));
		venture_query_set_limit(q, 0);
		venture_query_add_filter_int(q, "plan-id", VENTURE_FILTER_OP_EQ, venture_entity_get_id(plan), NULL);
		venture_query_add_order(q, "id", VENTURE_SORT_ASCENDING, NULL);
		prices = venture_database_find(self->database, q, NULL);
		for (j = 0; prices != NULL && j < prices->len; j++)
		{
			VentureEntity *price = g_ptr_array_index(prices, j);
			g_autofree gchar *price_currency = NULL;
			gboolean price_active = FALSE;
			g_object_get(price, "active", &price_active, "currency", &price_currency, NULL);
			/* A change of currency is refused by the service; do not offer it. */
			if (price_active && venture_entity_get_id(price) != price_id && g_strcmp0(price_currency, currency) == 0)
				g_ptr_array_add(offered, g_object_ref(price));
		}
	}
	return offered;
}

gboolean
venture_portal_service_manage_subscription(VenturePortalService *self, const gchar *token, gint64 subscription_id,
	const gchar *action, gint64 plan_price_id, gboolean now, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureEntity) access = NULL;
	g_autoptr(VentureEntity) sub = NULL;
	g_autoptr(VentureBillingRequest) request = NULL;
	g_autoptr(GDateTime) at = NULL;
	g_return_val_if_fail(VENTURE_IS_PORTAL_SERVICE(self), FALSE);
	/* The token is checked again on every request: a revoked link stops
	 * working at once, not when the page is next loaded. */
	access = venture_portal_service_lookup(self, token, error);
	if (access == NULL)
		return FALSE;
	sub = own_subscription(self, VENTURE_CUSTOMER_PORTAL_ACCESS(access), subscription_id, error);
	if (sub == NULL)
		return FALSE;
	request = venture_billing_request_new();
	venture_entity_set_organization_id(VENTURE_ENTITY(request), venture_entity_get_organization_id(sub));
	at = venture_time_now();
	g_object_set(request, "subscription-id", subscription_id, "at", at,
		"expected-version", venture_entity_get_version(sub), NULL);
	if (g_strcmp0(action, "change") == 0)
	{
		g_autoptr(GPtrArray) offered = venture_portal_service_offered_prices(self,
			VENTURE_CUSTOMER_PORTAL_ACCESS(access), subscription_id, error);
		gboolean listed = FALSE;
		guint i;
		if (offered == NULL)
			return FALSE;
		for (i = 0; i < offered->len; i++)
			if (venture_entity_get_id(g_ptr_array_index(offered, i)) == plan_price_id)
				listed = TRUE;
		if (!listed)
			return refuse(error, "that plan is not one you can switch to");
		g_object_set(request, "action", "change", "plan-price-id", plan_price_id, "at-period-end", !now, NULL);
	}
	else if (g_strcmp0(action, "cancel") == 0)
		g_object_set(request, "action", "cancel", "at-period-end", TRUE, NULL);
	else
		return refuse(error, "choose to switch plan or to cancel at renewal");
	return venture_billing_service_execute(venture_billing_service_get(self->database), request, actor, error);
}
