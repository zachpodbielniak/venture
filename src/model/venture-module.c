/*
 * venture-module.c - Modules: the switchable pieces VENTURE is made of
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "venture.h"

#include <string.h>

/* --- VentureModuleOrigin -------------------------------------------------- */

GType
venture_module_origin_get_type(void)
{
	static gsize type_id = 0;

	if (g_once_init_enter(&type_id))
	{
		static const GEnumValue values[] = {
			{ VENTURE_MODULE_ORIGIN_BUILTIN, "VENTURE_MODULE_ORIGIN_BUILTIN",
			  "builtin" },
			{ VENTURE_MODULE_ORIGIN_PLUGIN, "VENTURE_MODULE_ORIGIN_PLUGIN",
			  "plugin" },
			{ 0, NULL, NULL }
		};
		GType id;

		id = g_enum_register_static("VentureModuleOrigin", values);
		g_once_init_leave(&type_id, id);
	}

	return type_id;
}

/* --- VentureModule -------------------------------------------------------- */

struct _VentureModule
{
	GObject parent_instance;

	const VentureModuleInfo	*info;
	VentureModuleOrigin	 origin;

	/* Resolved from the types at registration, so the table never
	 * spells a name the type already knows. */
	GStrv			 entity_names;

	/* Empty, never NULL, so callers can iterate without checking. */
	const gchar *const	*requires;
	const gchar *const	*suggests;
	const gchar *const	*reports;

	gboolean		 enabled;
	gchar			*disabled_reason;
};

G_DEFINE_FINAL_TYPE(VentureModule, venture_module, G_TYPE_OBJECT)

static const gchar *const venture_module_no_names[] = { NULL };

static void
venture_module_finalize(GObject *object)
{
	VentureModule *self;

	self = VENTURE_MODULE(object);

	g_clear_pointer(&self->entity_names, g_strfreev);
	g_clear_pointer(&self->disabled_reason, g_free);

	G_OBJECT_CLASS(venture_module_parent_class)->finalize(object);
}

static void
venture_module_class_init(VentureModuleClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = venture_module_finalize;
}

static void
venture_module_init(VentureModule *self)
{
	self->enabled = TRUE;
	self->requires = venture_module_no_names;
	self->suggests = venture_module_no_names;
	self->reports = venture_module_no_names;
}

/*
 * Builds a module from its description. The entity names are resolved
 * here, once: each type is instantiated for its name, which is a virtual
 * method and therefore needs an instance.
 */
static VentureModule *
venture_module_new(
	const VentureModuleInfo	*info,
	VentureModuleOrigin	 origin
){
	VentureModule *self;
	g_autoptr(GPtrArray) names = NULL;
	gsize i;

	self = g_object_new(VENTURE_TYPE_MODULE, NULL);
	self->info = info;
	self->origin = origin;

	if (NULL != info->requires)
		self->requires = info->requires;

	if (NULL != info->suggests)
		self->suggests = info->suggests;

	if (NULL != info->reports)
		self->reports = info->reports;

	names = g_ptr_array_new_with_free_func(g_free);

	for (i = 0; (NULL != info->entity_types) &&
	            (NULL != info->entity_types[i]); i++)
	{
		g_autoptr(VentureEntity) prototype = NULL;

		prototype = g_object_new(info->entity_types[i](), NULL);
		g_ptr_array_add(names,
		                g_strdup(venture_entity_get_entity_name(prototype)));
	}

	g_ptr_array_add(names, NULL);
	self->entity_names = (GStrv)g_ptr_array_free(g_steal_pointer(&names),
	                                             FALSE);

	return self;
}

const gchar *
venture_module_get_name(VentureModule *self)
{
	g_return_val_if_fail(VENTURE_IS_MODULE(self), NULL);

	return self->info->name;
}

const gchar *
venture_module_get_label(VentureModule *self)
{
	g_return_val_if_fail(VENTURE_IS_MODULE(self), NULL);

	return (NULL != self->info->label) ? self->info->label : self->info->name;
}

const gchar *
venture_module_get_description(VentureModule *self)
{
	g_return_val_if_fail(VENTURE_IS_MODULE(self), NULL);

	return (NULL != self->info->description) ? self->info->description : "";
}

const gchar *const *
venture_module_get_requires(VentureModule *self)
{
	g_return_val_if_fail(VENTURE_IS_MODULE(self), venture_module_no_names);

	return self->requires;
}

const gchar *const *
venture_module_get_suggests(VentureModule *self)
{
	g_return_val_if_fail(VENTURE_IS_MODULE(self), venture_module_no_names);

	return self->suggests;
}

const gchar *const *
venture_module_get_entity_names(VentureModule *self)
{
	g_return_val_if_fail(VENTURE_IS_MODULE(self), venture_module_no_names);

	return (const gchar *const *)self->entity_names;
}

const gchar *const *
venture_module_get_reports(VentureModule *self)
{
	g_return_val_if_fail(VENTURE_IS_MODULE(self), venture_module_no_names);

	return self->reports;
}

const gchar *
venture_module_get_legacy_switch(VentureModule *self)
{
	g_return_val_if_fail(VENTURE_IS_MODULE(self), NULL);

	return self->info->legacy_switch;
}

gboolean
venture_module_is_locked(VentureModule *self)
{
	g_return_val_if_fail(VENTURE_IS_MODULE(self), FALSE);

	return self->info->locked;
}

gboolean
venture_module_is_enabled(VentureModule *self)
{
	g_return_val_if_fail(VENTURE_IS_MODULE(self), FALSE);

	return self->enabled;
}

const gchar *
venture_module_get_disabled_reason(VentureModule *self)
{
	g_return_val_if_fail(VENTURE_IS_MODULE(self), NULL);

	return self->enabled ? NULL : self->disabled_reason;
}

VentureModuleOrigin
venture_module_get_origin(VentureModule *self)
{
	g_return_val_if_fail(VENTURE_IS_MODULE(self), VENTURE_MODULE_ORIGIN_BUILTIN);

	return self->origin;
}

static void
venture_module_set_state(
	VentureModule	*self,
	gboolean	 enabled,
	const gchar	*reason
){
	self->enabled = enabled;
	g_clear_pointer(&self->disabled_reason, g_free);

	if (!enabled)
		self->disabled_reason = g_strdup((NULL != reason) ? reason : "disabled");
}

static void
venture_module_json_add_strv(
	JsonBuilder		*builder,
	const gchar		*member,
	const gchar *const	*values
){
	gsize i;

	json_builder_set_member_name(builder, member);
	json_builder_begin_array(builder);

	for (i = 0; (NULL != values) && (NULL != values[i]); i++)
		json_builder_add_string_value(builder, values[i]);

	json_builder_end_array(builder);
}

JsonNode *
venture_module_to_json(VentureModule *self)
{
	g_autoptr(JsonBuilder) builder = NULL;

	g_return_val_if_fail(VENTURE_IS_MODULE(self), NULL);

	builder = json_builder_new();
	json_builder_begin_object(builder);

	json_builder_set_member_name(builder, "name");
	json_builder_add_string_value(builder, self->info->name);
	json_builder_set_member_name(builder, "label");
	json_builder_add_string_value(builder, venture_module_get_label(self));
	json_builder_set_member_name(builder, "description");
	json_builder_add_string_value(builder,
	                              venture_module_get_description(self));
	json_builder_set_member_name(builder, "origin");
	json_builder_add_string_value(builder,
		venture_enum_to_nick(VENTURE_TYPE_MODULE_ORIGIN, (gint)self->origin));
	json_builder_set_member_name(builder, "locked");
	json_builder_add_boolean_value(builder, self->info->locked);
	json_builder_set_member_name(builder, "enabled");
	json_builder_add_boolean_value(builder, self->enabled);

	json_builder_set_member_name(builder, "disabled_reason");

	if (self->enabled)
		json_builder_add_null_value(builder);
	else
		json_builder_add_string_value(builder, self->disabled_reason);

	json_builder_set_member_name(builder, "legacy_switch");

	if (NULL == self->info->legacy_switch)
		json_builder_add_null_value(builder);
	else
		json_builder_add_string_value(builder, self->info->legacy_switch);

	venture_module_json_add_strv(builder, "requires", self->requires);
	venture_module_json_add_strv(builder, "suggests", self->suggests);
	venture_module_json_add_strv(builder, "entity_types",
		(const gchar *const *)self->entity_names);
	venture_module_json_add_strv(builder, "reports", self->reports);

	json_builder_end_object(builder);

	return json_builder_get_root(builder);
}

/* --- The built-in table --------------------------------------------------- */

/*
 * Written bottom-up: a module may only require what precedes it. The
 * graph, read downwards:
 *
 *   core
 *   +-- sales ------ finance ------ invoicing (also needs crm)
 *   +-- crm
 *   +-- outreach (needs sales)
 *   +-- ideas
 *   +-- kb
 *   +-- tickets ---- forge -------- factory
 *   +-- ai --------- chat
 *   +-- automation
 *   +-- plugins
 *   +-- dashboards
 *
 * finance requires sales because a profit-and-loss without revenue is not
 * a report anybody wants; outreach requires sales because a campaign's
 * return is measured in the sales attributed to it. Both could have been
 * softer, and were not: a module that is on but whose reports all fail is
 * worse than one the configuration refuses.
 */

#define VENTURE_MODULE_NAMES(...) \
	((const gchar *const []){ __VA_ARGS__, NULL })

static GType (*const venture_module_core_types[]) (void) = {
	venture_business_event_get_type,
	venture_business_event_delivery_get_type,
	venture_tenant_workspace_get_type,
	venture_tenant_membership_get_type,
	venture_tenant_invitation_get_type,
	venture_tenant_support_grant_get_type,
	venture_tenant_event_get_type,
	venture_tenant_signup_get_type,
	venture_tenant_identity_get_type,
	venture_organization_get_type,
	venture_venture_get_type,
	venture_document_get_type,
	venture_record_link_get_type,
	venture_plugin_config_get_type,
	venture_user_get_type,
	venture_api_token_get_type,
	venture_audit_entry_get_type,
	/* Saved views, watches and the inbox belong to everybody, so they
	 * belong to the module that is always on. */
	venture_saved_view_get_type,
	venture_watch_get_type,
	venture_notification_get_type,
	/* A user-defined currency is a unit of account, and money is in
	 * every module: a sale, an expense and an invoice may all be in it. */
	venture_currency_get_type,
	/* Any record type may be grouped by a category tree -- a plugin's
	 * as much as a product -- so the tree belongs to every install. */
	venture_category_get_type,
	/* Every record takes comments, so the comment belongs to the module
	 * that is always on. */
	venture_comment_get_type,
	NULL
};

static GType (*const venture_module_sales_types[]) (void) = {
	venture_product_get_type,
	venture_inventory_item_get_type,
	venture_inventory_txn_get_type,
	venture_sale_get_type,
	venture_location_get_type,
	NULL
};

static GType (*const venture_module_finance_types[]) (void) = {
	venture_expense_get_type,
	venture_account_get_type,
	venture_ledger_entry_get_type,
	venture_tax_category_get_type,
	venture_tax_code_get_type,
	NULL
};

static GType (*const venture_module_crm_types[]) (void) = {
	venture_company_get_type,
	venture_contact_get_type,
	venture_interaction_get_type,
	venture_deal_get_type,
	venture_deal_contact_get_type,
	venture_competitor_get_type,
	venture_deal_competitor_get_type,
	NULL
};

static GType (*const venture_module_invoicing_types[]) (void) = {
	venture_invoice_get_type,
	venture_invoice_line_get_type,
	venture_invoice_event_get_type,
	NULL
};

static GType (*const venture_module_outreach_types[]) (void) = {
	venture_campaign_get_type,
	venture_newsletter_get_type,
	venture_subscriber_get_type,
	venture_post_get_type,
	NULL
};

static GType (*const venture_module_ideas_types[]) (void) = {
	venture_idea_get_type,
	venture_research_note_get_type,
	NULL
};

static GType (*const venture_module_kb_types[]) (void) = {
	venture_knowledge_base_get_type,
	venture_kb_article_get_type,
	venture_kb_chunk_get_type,
	venture_kb_link_get_type,
	NULL
};

static GType (*const venture_module_tickets_types[]) (void) = {
	venture_ticket_get_type,
	venture_ticket_comment_get_type,
	venture_ticket_relation_get_type,
	venture_sla_policy_get_type,
	venture_macro_get_type,
	venture_worklog_get_type,
	venture_sprint_get_type,
	venture_routing_rule_get_type,
	/* A planned increment is planning, not shipping: a milestone groups
	 * tickets whether or not a forge or a release pipeline exists. It
	 * was the factory's until a tickets-only install needed one. */
	venture_milestone_get_type,
	NULL
};

static GType (*const venture_module_federation_types[]) (void) = {
	venture_federation_replica_get_type,
	venture_federation_peer_get_type,
	venture_federation_grant_get_type,
	NULL
};

static GType (*const venture_module_webhooks_types[]) (void) = {
	venture_webhook_get_type,
	venture_webhook_delivery_get_type,
	NULL
};

static GType (*const venture_module_chat_types[]) (void) = {
	venture_chat_thread_get_type,
	venture_chat_message_get_type,
	venture_ai_skill_get_type,
	NULL
};

static GType (*const venture_module_forge_types[]) (void) = {
	venture_forge_get_type,
	venture_forge_repo_get_type,
	venture_forge_rule_get_type,
	venture_ticket_link_get_type,
	venture_ticket_commit_get_type,
	venture_forge_run_get_type,
	venture_agent_session_get_type,
	venture_agent_turn_get_type,
	venture_agent_budget_get_type,
	NULL
};

static GType (*const venture_module_factory_types[]) (void) = {
	venture_release_get_type,
	venture_build_get_type,
	venture_environment_get_type,
	venture_deployment_get_type,
	venture_incident_get_type,
	NULL
};

static GType (*const venture_module_dashboards_types[]) (void) = {
	venture_dashboard_get_type,
	venture_dashboard_widget_get_type,
	NULL
};

static const gchar *const venture_module_requires_core[] = { "core", NULL };

/* The aggregate report reads any type, so it belongs to the module that is
 * always on; the types it reads are hidden by their own modules. */
static const gchar *const venture_module_reports_core[] = { "aggregate", "household_warranties", NULL };
static const gchar *const venture_module_requires_sales[] = { "sales", NULL };
static const gchar *const venture_module_requires_invoicing[] = {
	"finance", "crm", "ledger", NULL
};
static const gchar *const venture_module_requires_ai[] = { "ai", NULL };
static const gchar *const forge_requires[] = { "tickets", "integrations", NULL };
static const gchar *const venture_module_requires_forge[] = { "forge", NULL };

static const gchar *const venture_module_suggests_crm[] = { "crm", NULL };
static const gchar *const venture_module_suggests_crm_sales[] = {
	"crm", "sales", NULL
};
static const gchar *const venture_module_suggests_tickets[] = {
	"crm", "ideas", "forge", NULL
};
static const gchar *const venture_module_suggests_forge[] = {
	"sales", "ai", NULL
};
static const gchar *const venture_module_suggests_ideas[] = {
	"kb", NULL
};
static const gchar *const venture_module_suggests_factory[] = {
	"sales", "automation", NULL
};

static const gchar *const venture_module_reports_sales[] = {
	"categories", "inventory", NULL
};
static const gchar *const venture_module_reports_finance[] = {
	"pnl", "ventures", "monthly", "tax", "tax_liability", "household_tax_year", "household_spending", "household_months", NULL
};
static const gchar *const venture_module_reports_crm[] = { "pipeline", "deals_without_decision_maker", "competitor_win_loss", "people", NULL };
static const gchar *const venture_module_reports_receivables[] = {
	"receivables", "open_invoices", "customer_statement", "cash_vs_booked", "transactions", NULL
};
static const gchar *const venture_module_requires_receivables[] = {
	"finance", "invoicing", NULL
};
static GType (*const venture_module_receivables_types[]) (void) = {
	venture_payment_get_type, venture_payment_allocation_get_type,
	venture_customer_credit_get_type, venture_refund_get_type,
	venture_customer_portal_access_get_type, venture_invoice_installment_get_type, NULL
};
static const gchar *const venture_module_reports_outreach[] = {
	"campaigns", NULL
};
static const gchar *const venture_module_reports_ideas[] = { "ideas", NULL };
static const gchar *const venture_module_reports_tickets[] = {
	"support", "support_rollup", "epic_progress", NULL
};
static const gchar *const venture_module_reports_factory[] = {
	"releases", "lead_time", "incidents", "delivery", NULL
};

static GType (*const venture_module_stripe_types[]) (void) = {
	venture_stripe_prepayment_get_type,
	venture_stripe_price_link_get_type, venture_stripe_customer_link_get_type,
	venture_stripe_payment_link_get_type, venture_stripe_checkout_get_type, venture_stripe_event_get_type,
	venture_stripe_authorization_get_type,
	venture_processor_payout_get_type, venture_processor_payout_item_get_type,
	venture_processor_dispute_get_type, venture_processor_exception_get_type, NULL
};
static const gchar *const venture_module_requires_stripe[] = { "receivables", "integrations", NULL };

static GType (*const venture_module_ledger_types[]) (void) = {
	venture_journal_get_type, venture_journal_line_get_type,
	venture_exchange_rate_get_type, venture_holding_txn_get_type, NULL
};
static const gchar *const venture_module_requires_finance[] = { "finance", NULL };
static const gchar *const venture_module_reports_ledger[] = { "trial_balance", "holdings", NULL };
static GType (*const venture_module_periods_types[]) (void) = {
	venture_fiscal_year_get_type, venture_fiscal_period_get_type,
	venture_report_snapshot_get_type, NULL
};
static const gchar *const venture_module_reports_periods[] = { "snapshot_vs_live", NULL };

static const gchar *const reconciliation_requires[] = { "ledger", NULL };
static const gchar *const reconciliation_suggests[] = { "banking", NULL };
static GType (*const venture_module_assets_types[]) (void) = { venture_fixed_asset_get_type, venture_depreciation_entry_get_type, venture_deferral_get_type, venture_deferral_entry_get_type, venture_tax_depreciation_entry_get_type, NULL };
static const gchar *const venture_module_requires_assets[] = { "ledger", "periods", NULL };
static const gchar *const venture_module_reports_assets[] = { "fixed_assets", "deferrals", NULL };
static GType (*const venture_module_orgaccess_types[]) (void) = {
	venture_organization_membership_get_type,
	venture_team_get_type,
	venture_team_membership_get_type,
	venture_accounting_approval_rule_get_type,
	venture_accounting_approval_get_type,
	NULL
};

static const gchar *const billing_requires[] = { "invoicing", "receivables", NULL };
static const gchar *const projects_requires[] = { "invoicing", "receivables", NULL };
static const gchar *const projects_reports[] = { "project_margin", NULL };
static GType (*const projects_types[]) (void) = {
	venture_client_project_get_type, venture_project_rate_get_type,
	venture_project_time_get_type, venture_project_cost_get_type,
	venture_project_billing_get_type, venture_project_scope_get_type,
	venture_project_deliverable_get_type, NULL
};
static const gchar *const billing_reports[] = { "mrr", "churn", "subscriptions_due", NULL };
static GType (*const billing_types[]) (void) = {
	venture_plan_get_type,
	venture_plan_price_get_type,
	venture_plan_discount_get_type,
	venture_customer_subscription_get_type,
	venture_subscription_event_get_type,
	venture_dunning_step_get_type,
	venture_billing_notice_get_type,
	venture_billing_request_get_type,
	venture_customer_payment_method_get_type,
	venture_usage_record_get_type,
	venture_lightsite_billing_receipt_get_type,
	NULL
};
static GType (*const venture_module_mail_types[]) (void) = {
	venture_mail_message_get_type, venture_mail_template_get_type,
	/* Designed email: brand, hosted images, shared sections, design history. */
	venture_email_brand_get_type, venture_hosted_image_get_type,
	venture_email_section_get_type, venture_email_design_version_get_type, NULL
};
static const gchar *const venture_module_mail_sync_requires[] = { "mail", "crm", "leads", NULL };
static const gchar *const attribution_requires[] = { "leads", "integrations", NULL };
static GType (*const attribution_types[]) (void) = {
	venture_attribution_site_get_type, venture_attribution_visitor_get_type,
	venture_attribution_touch_get_type, venture_attribution_submission_get_type,
	venture_attribution_binding_get_type, NULL
};
static const gchar *const attribution_reports[] = { "attribution", NULL };
static const gchar *const marketing_requires[] = { "mail", "sequences", "leads", NULL };
static GType (*const marketing_types[]) (void) = {
	venture_marketing_list_get_type, venture_marketing_member_get_type,
	venture_marketing_consent_get_type, venture_marketing_send_get_type,
	venture_marketing_recipient_get_type, venture_marketing_event_get_type,
	venture_marketing_sending_domain_get_type, venture_marketing_topic_get_type,
	venture_marketing_preference_get_type, NULL
};
static const gchar *const marketing_reports[] = { "marketing_performance", NULL };
static const gchar *const venture_module_mail_sync_suggests[] = { "capture", NULL };
static GType (*const venture_module_mail_sync_types[]) (void) = {
	venture_mail_account_get_type, venture_mail_inbound_get_type, venture_mail_unmatched_sender_get_type,
	venture_mail_oauth_provider_get_type, NULL
};
static const gchar *const quotes_requires[] = { "crm", "invoicing", NULL };
static const gchar *const quotes_reports[] = { "quotes", NULL };
static GType (*const quotes_types[]) (void) = {
	venture_price_list_get_type,
	venture_price_list_item_get_type,
	venture_quote_get_type,
	venture_quote_line_get_type,
	venture_quote_event_get_type,
	venture_quote_delivery_get_type,
	venture_quote_action_get_type,
	venture_progress_billing_get_type,
	venture_customer_retainer_get_type,
	venture_contract_retention_get_type,
	NULL
};

static GType (*const venture_module_leads_types[]) (void) = {
	venture_lead_get_type, venture_lead_form_get_type,
	venture_lead_assignment_rule_get_type,
	venture_lead_routing_rule_get_type, venture_lead_scoring_rule_get_type,
	venture_lead_score_history_get_type, venture_lead_score_proposal_get_type, NULL
};
static const gchar *const venture_module_reports_leads[] = { "lead_sources", "lead_response_time", "leads_recycled_due", "lead_routing", "lead_scoring", NULL };
static const gchar *const venture_module_requires_leads[] = { "crm", NULL };
static GType (*const venture_module_activities_types[]) (void) = {
	venture_activity_get_type, venture_activity_type_get_type, NULL
};
static const gchar *const venture_module_activities_requires[] = { "crm", NULL };
static const gchar *const venture_module_activities_reports[] = { "worklist", "calls", NULL };
static GType (*const venture_module_payables_types[]) (void) = {
	venture_vendor_bill_get_type, venture_vendor_bill_line_get_type,
	venture_bill_payment_get_type, venture_bill_payment_allocation_get_type,
	venture_vendor_credit_get_type, venture_vendor_bill_event_get_type,
	venture_bill_refund_get_type, NULL
};
static const gchar *const venture_module_requires_payables[] = { "finance", "ledger", "crm", NULL };
static const gchar *const venture_module_reports_payables[] = { "payables", "vendor_statement", NULL };

static const gchar *const banking_reports[] = { "bank_reconciliation", NULL };
static const gchar *const banking_requires[] = { "ledger", NULL };
static const gchar *const bankfeed_requires[] = { "banking", NULL };
/* Market data feeds need nothing but core: a source's data lands in its
 * own series store, and the records sink checks the module of every type
 * it writes as any writer does. */
static GType (*const feeds_types[]) (void) = {
	venture_data_source_get_type, venture_data_source_run_get_type, NULL
};
static GType (*const bankfeed_types[]) (void) = { venture_bank_connection_get_type, NULL };
/* Venues, instruments and watchlists, and the price oracle over them. It
 * requires market, whose observations the oracle falls back to and whose
 * listings name a venue; it suggests feeds, whose series stores are what
 * the oracle reads first. With feeds off the records still work and the
 * oracle answers from observations when it is allowed to. */
static const gchar *const marketdata_requires[] = { "market", NULL };
static const gchar *const marketdata_suggests[] = { "feeds", NULL };
static const gchar *const marketdata_reports[] = { "market_deals", "venue_index", "watchlist", "accounts", "account_holdings", "external_pnl", NULL };
static GType (*const marketdata_types[]) (void) = {
	venture_venue_get_type, venture_instrument_get_type,
	venture_watchlist_get_type, venture_watchlist_entry_get_type,
	venture_venue_group_get_type, venture_account_ignore_get_type,
	venture_alert_rule_get_type, venture_alert_hit_get_type, NULL
};
/* Arbitrage trades and their legs, posted to the books. It requires
 * marketdata, whose venues and instruments a leg names, and ledger, whose
 * journals a leg posts; it suggests production (a craft between a buy and
 * a sell) and goods (stock bought and sold by a leg carries its cost). */
static const gchar *const arbitrage_requires[] = { "marketdata", "ledger", NULL };
static const gchar *const arbitrage_suggests[] = { "production", "goods", NULL };
static const gchar *const arbitrage_reports[] = {
	"arbitrage_performance", "arbitrage_scan", "craft_arbitrage", "external_books", NULL
};
/* external_posting is here because posting an external ledger to the books
 * needs exactly what this module requires: market data's accounts and
 * the ledger's journals. Recipe lists are here because Crafting is: a
 * list names recipes (production's), which is a reference like any other
 * and refused with the switch named while production is off. */
static GType (*const arbitrage_types[]) (void) = {
	venture_arbitrage_trade_get_type, venture_arbitrage_leg_get_type,
	venture_arbitrage_strategy_get_type, venture_external_posting_get_type,
	venture_recipe_list_get_type, venture_recipe_list_entry_get_type, NULL
};
static const gchar *const commerce_requires[] = { "invoicing", "receivables", "integrations", NULL };
static GType (*const commerce_types[])(void) = { venture_commerce_import_link_get_type, NULL };

static GType (*const banking_types[]) (void) = {
	venture_bank_account_get_type, venture_bank_statement_get_type,
	venture_bank_transaction_get_type, venture_bank_match_get_type,
	venture_reconciliation_get_type, venture_bank_rule_get_type,
	venture_bank_transfer_get_type, venture_household_share_get_type, NULL
};
static GType (*const venture_module_pipelines_types[]) (void) = {
	venture_pipeline_get_type, venture_pipeline_stage_get_type,
	venture_deal_stage_entry_get_type, venture_loss_reason_get_type,
	venture_deal_line_get_type, NULL
};
static const gchar *const venture_module_requires_crm[] = { "crm", NULL };
static const gchar *const venture_module_reports_pipelines[] = {
	"stage_duration", "funnel", "forecast", "loss_reasons", "overdue_deals", NULL
};

static GType (*const sequence_types[]) (void) = {
	venture_sequence_get_type, venture_sequence_step_get_type,
	venture_sequence_enrollment_get_type, venture_sequence_delivery_get_type,
	venture_suppression_get_type, venture_sequence_link_get_type,
	venture_sequence_tracking_event_get_type, venture_sequence_trigger_get_type, NULL
};
static const gchar *const sequence_requires[] = { "crm", NULL };
static const gchar *const sequence_reports[] = { "sequence_performance", "sequence_failures", "sequence_engagement", NULL };
static GType (*const autojournal_types[]) (void) = { venture_posting_profile_get_type, NULL };
static const gchar *const autojournal_requires[] = { "ledger", NULL };
static const gchar *const autojournal_reports[] = { "unposted", NULL };
static GType (*const venture_module_close_types[]) (void) = {
	venture_close_workspace_get_type, venture_close_task_get_type,
	venture_close_workpaper_get_type, venture_close_discrepancy_get_type,
	venture_close_signoff_get_type, NULL
};
static const gchar *const venture_module_requires_close[] = {
	"periods", "ledger", "statements", NULL
};
static const gchar *const venture_module_suggests_close[] = {
	"banking", "receivables", "payables", "assets", NULL
};
static const gchar *const venture_module_reports_close[] = { "close_workspace", NULL };
static GType (*const venture_module_ocr_types[]) (void) = { venture_ocr_job_get_type, venture_ocr_batch_get_type, NULL };
static const gchar *const venture_module_requires_ocr[] = { "capture", NULL };
static GType (*const venture_module_capture_types[]) (void) = {
	venture_capture_item_get_type, NULL
};
static const gchar *const venture_module_requires_capture[] = { "finance", NULL };
static const gchar *const venture_module_suggests_capture[] = { "payables", NULL };
static GType (*const venture_module_claims_types[]) (void) = {
	venture_expense_claim_get_type, venture_expense_claim_line_get_type, NULL
};
static const gchar *const venture_module_requires_claims[] = { "finance", "ledger", NULL };
static const gchar *const venture_module_suggests_claims[] = { "capture", "payables", NULL };
static GType (*const venture_module_payroll_types[]) (void) = {
	venture_payroll_run_get_type, venture_payroll_line_get_type, NULL
};
static const gchar *const venture_module_requires_payroll[] = { "finance", "ledger", NULL };
static const gchar *const venture_module_reports_payroll[] = { "payroll_reconciliation", NULL };
static const gchar *const venture_module_requires_accounting[] = { "finance", NULL };
static const gchar *const venture_module_suggests_accounting[] = {
	"banking", "receivables", "payables", "periods", "close", "capture", NULL
};
static const gchar *const venture_module_requires_statements[] = { "ledger", "periods", NULL };
static const gchar *const venture_module_reports_statements[] = {
	"balance_sheet", "income_statement", "cash_flow", "general_ledger", "account_balances", "pnl_reconciliation",
	"year_end_pack", "net_worth", "debt_payoff", NULL
};
static const gchar *const cutover_requires[] = { "ledger", NULL };
static const gchar *const setup_requires[] = { "ledger", "periods", NULL };
static GType (*const setup_types[]) (void) = {
	venture_accounting_setup_get_type, venture_accounting_control_map_get_type, NULL
};
static GType (*const cutover_types[]) (void) = {
	venture_accounting_cutover_get_type, venture_accounting_cutover_row_get_type, NULL
};
static GType (*const statements_types[]) (void) = {
	venture_saved_report_get_type, venture_report_pack_get_type,
	venture_accounting_dimension_get_type, NULL
};
static GType (*const backup_types[]) (void) = { venture_accounting_backup_get_type, venture_backup_schedule_get_type, venture_backup_run_get_type, NULL };
static GType (*const venture_module_tax_filing_types[]) (void) = {
	venture_tax_filing_get_type, venture_contractor_tax_form_get_type,
	venture_contractor_tax_pack_get_type, NULL
};
static const gchar *const venture_module_requires_tax_filing[] = { "finance", "periods", NULL };
static const gchar *const venture_module_suggests_tax_filing[] = { "invoicing", "payables", NULL };
static GType (*const budgets_types[]) (void) = { venture_budget_get_type, venture_budget_line_get_type, NULL };
static const gchar *const budgets_requires[] = { "statements", NULL };
static const gchar *const budgets_reports[] = { "budget_vs_actual", "cash_forecast", "budget_envelopes", NULL };
static GType (*const equity_types[]) (void) = { venture_equity_transaction_get_type, NULL };
static const gchar *const equity_requires[] = { "ledger", "setup", NULL };
static GType (*const group_types[]) (void) = { venture_intercompany_link_get_type, venture_elimination_get_type, NULL };
static const gchar *const group_requires[] = { "statements", NULL };
static const gchar *const group_reports[] = {
	"consolidated_trial_balance", "consolidated_income_statement", "consolidated_balance_sheet", NULL
};


static const gchar *const recurring_requires[] = {
	"invoicing", "payables", "ledger", "periods", "receivables", "mail", NULL
};
static const gchar *const recurring_reports[] = { "collections_worklist", NULL };
static GType (*const recurring_types[]) (void) = {
	venture_recurring_schedule_get_type, venture_recurring_occurrence_get_type,
	venture_collection_policy_get_type, venture_collection_step_get_type,
	venture_collection_case_get_type, venture_collection_notice_get_type,
	venture_financial_batch_get_type, NULL
};
static GType (*const goods_types[]) (void) = {
	venture_purchase_order_get_type, venture_purchase_order_line_get_type,
	venture_goods_receipt_get_type, venture_goods_receipt_line_get_type,
	venture_inventory_cost_layer_get_type, venture_sales_order_get_type,
	venture_sales_order_line_get_type, venture_fulfillment_get_type, NULL
};
static const gchar *const goods_requires[] = { "payables", "ledger", "sales", NULL };
static const gchar *const goods_reports[] = {
	"committed_spend", "reorder_worklist", "inventory_valuation", NULL
};

static GType (*const venture_module_custom_fields_types[]) (void) = {
	venture_accounting_custom_field_get_type,
	venture_accounting_layout_get_type,
	venture_custom_field_value_get_type,
	NULL
};
static const gchar *const venture_module_requires_custom_fields[] = { "core", NULL };
static GType (*const venture_module_supplier_portal_types[]) (void) = {
	venture_supplier_portal_access_get_type, NULL
};
static const gchar *const venture_module_requires_supplier_portal[] = { "payables", NULL };

static GType (*const headline_types[]) (void) = { venture_headline_setting_get_type, NULL };
static const gchar *const headline_requires[] = { "receivables", "leads", NULL };
static const gchar *const headline_suggests[] = { "outreach", "recurring", "tickets", "banking", "payables", "billing", NULL };
static const gchar *const headline_reports[] = { "cac", "customer_churn", "ltv", "ltv_cac", "customer_cohorts", NULL };
static const gchar *const money_calendar_requires[] = { "receivables", "payables", NULL };
static const gchar *const money_calendar_suggests[] = { "recurring", "dunning", "payroll", "tax_filing", NULL };
static const gchar *const money_calendar_reports[] = { "money_calendar", "household_subscriptions", "household_cash_forecast", NULL };
static const gchar *const crm_import_requires[] = { "crm", "pipelines", "activities", "leads", NULL };
static GType (*const crm_import_types[]) (void) = { venture_crm_import_get_type, venture_crm_import_row_get_type, NULL };
static const gchar *const books_import_requires[] = { "cutover", "receivables", "payables", NULL };
static GType (*const books_import_types[]) (void) = { venture_books_import_get_type, venture_books_import_row_get_type, NULL };
static const gchar *const dunning_requires[] = { "receivables", "mail", NULL };
/* Escalation writes an activity, and a collection case on the same invoice
 * holds reminders back; the pay link needs only receivables, which is required. */
static const gchar *const dunning_suggests[] = { "activities", "recurring", NULL };
static GType (*const dunning_types[]) (void) = { venture_dunning_policy_get_type, venture_dunning_event_get_type, NULL };
static const gchar *const dunning_reports[] = { "collections", "dunning_worklist", NULL };
/* A fee is announced by a reminder and added by the settlement service. */
static const gchar *const late_fees_requires[] = { "dunning", "receivables", NULL };
static GType (*const late_fees_types[]) (void) = {
	venture_late_fee_setting_get_type, venture_late_fee_schedule_get_type, venture_late_fee_get_type, NULL
};
static const gchar *const late_fees_reports[] = { "late_fees", NULL };
static GType (*const sales_tax_types[]) (void) = { venture_tax_jurisdiction_get_type, venture_tax_rule_get_type, NULL };
static const gchar *const sales_tax_requires[] = { "receivables", NULL };
static const gchar *const sales_tax_reports[] = { "sales_tax_return", NULL };
static const gchar *const pnl_cuts_requires[] = { "receivables", "payables", NULL };
static const gchar *const pnl_cuts_suggests[] = { "leads", "recurring", "banking", "headline", NULL };
static const gchar *const pnl_cuts_reports[] = {
	"revenue_by_customer", "spend_by_vendor", "recurring_costs", "cash_outlook", NULL
};
static const gchar *const customer_health_requires[] = { "headline", "activities", NULL };
static const gchar *const customer_health_suggests[] = { "tickets", "dunning", "mail_sync", NULL };
static const gchar *const customer_health_reports[] = { "customer_health", NULL };
static const gchar *const calendar_requires[] = { "activities", "crm", "leads", NULL };
static GType (*const calendar_types[]) (void) = { venture_calendar_account_get_type, venture_calendar_event_get_type, venture_booking_page_get_type, venture_booking_reservation_get_type, NULL };
static const gchar *const dedupe_requires[] = { "crm", NULL };
static const gchar *const dedupe_suggests[] = { "leads", "invoicing", "payables", NULL };
static GType (*const dedupe_types[]) (void) = { venture_duplicate_candidate_get_type, NULL };

static GType (*const integration_types[]) (void) = { venture_integration_connection_get_type, NULL };
static GType (*const oidc_types[]) (void) = { venture_oidc_identity_get_type, NULL };
static const gchar *const oidc_requires[] = { "orgaccess", "mfa", "integrations", NULL };
static const gchar *const sales_requires[] = { "orgaccess", "leads", "pipelines", NULL };
static const gchar *const sales_reports[] = { "sales_attainment", NULL };
static GType (*const sales_types[]) (void) = { venture_sales_territory_get_type, venture_sales_quota_get_type,
	venture_sales_credit_get_type, venture_sales_assignment_get_type, NULL };
static const gchar *const ai_provider_requires[] = { "orgaccess", "integrations", NULL };
static GType (*const ai_provider_types[]) (void) = { venture_ai_configuration_get_type,
	venture_ai_platform_offer_get_type, venture_ai_grant_get_type, venture_ai_usage_period_get_type, venture_ai_usage_get_type, NULL };
static const gchar *const mfa_requires[] = { "orgaccess", NULL };
static GType (*const mfa_types[]) (void) = { venture_user_mfa_get_type, venture_mfa_recovery_code_get_type, venture_mfa_policy_get_type, NULL };

/* What things fetch and how offers end. It requires sales because every
 * observation and listing names a product; it could have suggested it,
 * and did not, because a listing with no product has nothing to report. */
static GType (*const market_types[]) (void) = {
	venture_price_observation_get_type, venture_listing_get_type, NULL
};
static const gchar *const market_reports[] = { "listing_performance", "price_history", NULL };
/* A listing may name the market data venue it is listed at; with
 * marketdata off that reference is refused when written, like any other
 * into a hidden module, and listings work as they always did. */
static const gchar *const market_suggests[] = { "marketdata", NULL };

/* Stock turned into other stock. It requires sales because a recipe names
 * products and crafting moves inventory, both of which sales owns; it
 * suggests market, whose observed prices are what recipe_margin reads
 * when it can, and goods, whose cost layers are what a made unit's cost
 * comes from. Without goods a craft moves quantities only. */
static const gchar *const production_suggests[] = { "market", "goods", NULL };
static GType (*const production_types[]) (void) = {
	venture_recipe_get_type, venture_recipe_component_get_type, NULL
};
static const gchar *const production_reports[] = { "recipe_margin", NULL };

/* Effort measured by its outcome. It requires only core: a study block or
 * a market day that yields money needs no product. It suggests sales,
 * whose products and stock a goods yield names and posting fills (the
 * references are refused while it is off, and so is the post), and
 * market, whose observed prices value goods with no recorded value. */
static const gchar *const sessions_suggests[] = { "sales", "market", NULL };
static GType (*const sessions_types[]) (void) = {
	venture_session_get_type, venture_session_yield_get_type, NULL
};
static const gchar *const sessions_reports[] = { "session_performance", NULL };

/* Targets and the steps toward them. It requires only core: a savings
 * target or a weight to lose names no product. It suggests production,
 * whose recipes a step may name and goal_materials multiplies out (the
 * reference is refused and the report refuses while it is off), and
 * market, whose observed prices that shopping list is priced at. */
static const gchar *const goals_suggests[] = { "production", "market", "ledger", "budgets", NULL };
static GType (*const goals_types[]) (void) = {
	venture_goal_get_type, venture_goal_step_get_type, NULL
};
static const gchar *const goals_reports[] = { "goal_progress", "goal_materials", "savings_goals", NULL };

/* Events and one calendar over every dated record. It requires only core:
 * a meeting names nothing else. It suggests the modules whose records the
 * calendar draws and an event may name -- goals, the tickets module's
 * milestones and sprints, crm's contacts and companies -- and the money
 * calendar;
 * each source is skipped while its type is hidden, so none is needed. */
static const gchar *const planner_suggests[] = {
	"goals", "tickets", "crm", "activities", "money_calendar", "calendar", NULL
};
static GType (*const planner_types[]) (void) = {
	venture_event_get_type, venture_event_agenda_item_get_type,
	venture_event_attendee_get_type, NULL
};

/* Embeddable forms and their responses. It requires only core: a survey
 * or a signup names nothing else. It suggests leads, which a form may turn
 * each response into (the mapping notes and skips it while leads is off),
 * and mail, which sends the optional confirmation the same way. */
static const gchar *const forms_suggests[] = { "leads", "mail", "marketing", "calendar", "stripe", NULL };
static GType (*const forms_types[]) (void) = {
	venture_form_get_type, venture_form_field_get_type, venture_form_rule_get_type, venture_form_group_get_type, venture_form_translation_get_type, venture_form_result_band_get_type, venture_form_price_get_type, venture_form_upload_get_type, venture_form_receipt_get_type, venture_form_payment_get_type, venture_form_pending_get_type,
	venture_form_submission_get_type, venture_form_version_get_type, venture_form_draft_get_type, NULL
};
static const gchar *const forms_reports[] = { "form_summary", NULL };

/* Who sent whom. It requires leads, whose status a referral follows to a
 * won customer. It suggests receivables and billing, which pay the two
 * kinds of reward (a reward that needs one while it is off is recorded
 * as not given, with the switch named), and forms and attribution, whose
 * captures carry a code in. */
static const gchar *const referrals_requires[] = { "crm", "leads", NULL };
static const gchar *const referrals_suggests[] = { "receivables", "billing", "forms", "attribution", NULL };
static GType (*const referrals_types[]) (void) = {
	venture_referral_program_get_type, venture_referral_code_get_type,
	venture_referral_get_type, venture_referral_reward_get_type, NULL
};
static const gchar *const referrals_reports[] = { "referrals", NULL };

/* Phone and text (docs/telephony.org): calls are logged as activities and
 * text consent is marketing evidence, so both come first. */
static const gchar *const telephony_requires[] = { "crm", "activities", "integrations", "marketing", NULL };
static GType (*const telephony_types[]) (void) = {
	venture_telephony_account_get_type, venture_telephony_extension_get_type,
	venture_text_message_get_type, NULL
};
/* One inbox (docs/inbox.org): conversations are kept per contact and a
 * call is an activity; mail and texts are channels it reads when they are
 * on, not requirements. */
static const gchar *const inbox_requires[] = { "crm", "activities", NULL };
static const gchar *const inbox_suggests[] = { "mail", "telephony", NULL };
static GType (*const inbox_types[]) (void) = {
	venture_inbox_conversation_get_type, venture_inbox_chat_widget_get_type,
	venture_inbox_chat_session_get_type, venture_inbox_chat_message_get_type, NULL
};
/* AI on messages (docs/ai-messages.org): drafts, rules and their log hang
 * off conversations; the AI itself is asked only when it is on and
 * configured, so it is a suggestion rather than a requirement. */
static const gchar *const ai_messages_requires[] = { "inbox", NULL };
static const gchar *const ai_messages_suggests[] = { "ai", NULL };
static GType (*const ai_messages_types[]) (void) = {
	venture_ai_message_get_type, venture_ai_message_rule_get_type, venture_ai_message_route_get_type, NULL
};
/* Work at a customer's address. It requires crm, whose customers and
 * contacts a job is for. It suggests quotes and invoicing: a job names the
 * estimate it carries out and the invoice that bills it, and with either
 * module off that link is refused with the switch named. */
static const gchar *const jobs_requires[] = { "crm", NULL };
static const gchar *const jobs_suggests[] = { "quotes", "invoicing", NULL };
static GType (*const jobs_types[]) (void) = {
	venture_job_get_type, venture_job_technician_get_type,
	venture_property_get_type, venture_equipment_get_type,
	venture_maintenance_plan_get_type, NULL
};

static const VentureModuleInfo venture_module_builtins[] = {
	{
		"core", "Core",
		"Entities, ventures, documents, accounts, the audit log, and the "
		"links between records. Always on.",
		NULL, NULL, venture_module_core_types, venture_module_reports_core, NULL, TRUE
	},
	{
		"custom_fields", "Custom fields",
		"Operator-defined fields, layouts and required values without writing C.",
		venture_module_requires_custom_fields, NULL, venture_module_custom_fields_types, NULL, NULL, FALSE
	},
	{
		"sales", "Sales",
		"Products, inventory and sales: what you sell and what it sold for.",
		venture_module_requires_core, venture_module_suggests_crm,
		venture_module_sales_types, venture_module_reports_sales, NULL, FALSE
	},
	{
		"finance", "Finance",
		"Expenses, accounts, the ledger, tax categories, tax codes, and the profit-and-"
		"loss reports built on them.",
		venture_module_requires_sales, NULL,
		venture_module_finance_types, venture_module_reports_finance, NULL,
		FALSE
	},
	{
		"ledger", "General journal", "Immutable double-entry journals, account balances, and "
		"holdings: what each wallet, till or character holds in every currency.",
		venture_module_requires_finance, NULL, venture_module_ledger_types,
		venture_module_reports_ledger, NULL, FALSE
	},
	{
		"crm", "CRM",
		"Companies, contacts, interactions and deals.",
		venture_module_requires_core, NULL,
		venture_module_crm_types, venture_module_reports_crm, NULL, FALSE
	},
	{
		"invoicing", "Invoicing",
		"Invoices and their lines, billed to a company and recorded as a "
		"sale when paid.",
		venture_module_requires_invoicing, NULL,
		venture_module_invoicing_types, NULL, NULL,
		FALSE
	},
	{
		"receivables", "Receivables",
		"Customer receipts, allocations, credits, refunds and historical balances.",
		venture_module_requires_receivables, NULL,
		venture_module_receivables_types, venture_module_reports_receivables, NULL,
		FALSE
	},
	{
		"outreach", "Outreach",
		"Campaigns, newsletters, subscribers and posts, with revenue "
		"attributed back to the campaign that earned it.",
		venture_module_requires_sales, venture_module_suggests_crm_sales,
		venture_module_outreach_types, venture_module_reports_outreach, NULL,
		FALSE
	},
	{
		"ideas", "Ideas",
		"Ideas and research notes: what might become a venture, and what "
		"you found out about it.",
		venture_module_requires_core, venture_module_suggests_ideas,
		venture_module_ideas_types, venture_module_reports_ideas, NULL, FALSE
	},
	{
		"kb", "Knowledge bases",
		"Documents the assistant can read, indexed by meaning.",
		venture_module_requires_core, NULL,
		venture_module_kb_types, NULL, "kb-enabled", FALSE
	},
	{
		"tickets", "Tickets",
		"Internal tasks and external support requests, one shape, on a "
		"kanban board; epics broken into stories and tasks, and the "
		"milestones they are planned into.",
		venture_module_requires_core, venture_module_suggests_tickets,
		venture_module_tickets_types, venture_module_reports_tickets, NULL,
		FALSE
	},
	{
		"federation", "Federation",
		"Explicit object sharing between authenticated servers.",
		venture_module_requires_core, NULL,
		venture_module_federation_types, NULL, "federation-enabled", FALSE
	},
	{
		"webhooks", "Webhooks",
		"Telling something outside that a record changed: a URL, the "
		"events it wants, a signing secret, and the log of what went out.",
		venture_module_requires_core, NULL,
		venture_module_webhooks_types, NULL, NULL, FALSE
	},
	{
		"ai", "AI",
		"The in-process assistant, its tools and the write-confirmation "
		"policy.",
		venture_module_requires_core, NULL, NULL, NULL, "ai-enabled", FALSE
	},
	{
		"chat", "Chat",
		"Persistent, per-user conversations with the assistant.",
		venture_module_requires_ai, NULL,
		venture_module_chat_types, NULL, NULL, FALSE
	},
	{
		"automation", "Automation",
		"Scheduled and event-driven rules, run by the embedded podomation "
		"engine.",
		venture_module_requires_core, NULL, NULL, NULL, "automation-enabled",
		FALSE
	},
	{
		"plugins", "Plugins",
		"Native and crispy plugins, and declarative venture types.",
		venture_module_requires_core, NULL, NULL, NULL, "plugins-enabled",
		FALSE
	},
	{
		"orgaccess", "Organization access", "Membership, organization roles and team ownership.",
		venture_module_requires_core, NULL,
		venture_module_orgaccess_types, NULL, NULL, FALSE
	},
	{
		"integrations", "Organization integrations",
		"Organization-owned provider accounts and protected credential rotation.",
		mfa_requires, NULL, integration_types, NULL, NULL, FALSE
	},
	{
		"forge", "Git forges",
		"Repositories, issues, branches, pull requests, and AI coding runs "
		"against a Forgejo or Gitea instance.",
		forge_requires, venture_module_suggests_forge,
		venture_module_forge_types, NULL, "forge-enabled", FALSE
	},
	{
		"factory", "Software factory",
		"Releases, builds, environments, deployments and incidents: the "
		"loop from a ticket to a running release and back. Milestones are "
		"the tickets module's.",
		venture_module_requires_forge, venture_module_suggests_factory,
		venture_module_factory_types, venture_module_reports_factory, NULL,
		FALSE
	},
	{
		"dashboards", "Dashboards",
		"Custom pages of widgets: any report, any record type, any count "
		"or queue, arranged as you like, and more than one of them.",
		venture_module_requires_core, NULL,
		venture_module_dashboards_types, NULL, NULL, FALSE
	},

	{
		"periods", "Fiscal periods", "Fiscal calendars, closing controls and historical reports.",
		venture_module_requires_finance, NULL,
		venture_module_periods_types, venture_module_reports_periods, NULL, FALSE
	},
	{ "reconciliation", "Reconciliation", "Staged bank matching suggestions.",
		reconciliation_requires, reconciliation_suggests, NULL, NULL, NULL, FALSE
	},
	{ "assets", "Fixed assets and deferrals", "Book depreciation and recurring journals.",
		venture_module_requires_assets, NULL, venture_module_assets_types,
		venture_module_reports_assets, NULL, FALSE },
	{ "quotes", "Quotes", "Versioned commercial proposals and acceptance.",
		quotes_requires, NULL, quotes_types, quotes_reports, NULL, FALSE },
	{
		"billing", "SaaS billing", "Customer subscriptions and recurring revenue.",
		billing_requires, NULL, billing_types, billing_reports, NULL, FALSE
	},
	{
		"projects", "Client projects", "Approved time and billable costs invoiced through settlement.",
		projects_requires, NULL, projects_types, projects_reports, NULL, FALSE
	},

	{
		"mail", "Transactional mail", "Durable outbound messages and templates.",
		venture_module_requires_core, NULL, venture_module_mail_types, NULL, NULL, FALSE
	},
	{
		"leads", "Leads", "Capture, qualify, assign and convert inquiries.",
		venture_module_requires_leads, NULL, venture_module_leads_types,
		venture_module_reports_leads, NULL, FALSE
	},
	{
		"activities", "Planned activities", "Tasks, calls, meetings and the daily worklist.",
		venture_module_activities_requires, NULL, venture_module_activities_types,
		venture_module_activities_reports, NULL, FALSE
	},
	{
		"payables", "Payables", "Supplier bills, payments and dated vendor balances.",
		venture_module_requires_payables, NULL, venture_module_payables_types,
		venture_module_reports_payables, NULL, FALSE
	},
	{
		"supplier_portal", "Supplier portal",
		"Tokenized vendor access to isolated bills, payment status and print.",
		venture_module_requires_supplier_portal, NULL, venture_module_supplier_portal_types, NULL, NULL, FALSE
	},

	{
		"banking", "Banking", "Statement import, matching and reconciliation.",
		banking_requires, NULL, banking_types, banking_reports, NULL, FALSE
	},
	{
		"bankfeed", "Bank feeds", "Pluggable statement feeds into bank_transaction.",
		bankfeed_requires, NULL, bankfeed_types, NULL, "bankfeed-enabled", FALSE
	},
	{
		"pipelines", "Sales pipelines", "Configurable stages, history and forecasts.",
		venture_module_requires_crm, NULL, venture_module_pipelines_types,
		venture_module_reports_pipelines, NULL, FALSE
	},
	{
		"sequences", "Follow-up sequences", "Durable timed follow-ups and suppression.",
		sequence_requires, NULL, sequence_types, sequence_reports, NULL, FALSE
	},
	{
		"marketing", "Marketing", "Approved audiences, consent and durable bulk mail.",
		marketing_requires, NULL, marketing_types, marketing_reports, NULL, FALSE
	},
	{ "autojournal", "Automatic journals", "Configurable source accounting.",
		autojournal_requires, NULL, autojournal_types, autojournal_reports, NULL, FALSE
	},
	{
		"statements", "Statements", "Financial statements from posted ledger evidence.",
		venture_module_requires_statements, NULL, statements_types,
		venture_module_reports_statements, NULL, FALSE
	},
	{
		"cutover", "Accounting cutover", "Guided opening-balance migration from Zoho Books, QuickBooks, Xero or any mapped ledger.",
		cutover_requires, NULL, cutover_types, NULL, NULL, FALSE
	},
	{
		"setup", "Accounting setup", "Guided books setup, control-account mappings and first-posting checks.",
		setup_requires, NULL, setup_types, NULL, NULL, FALSE
	},
	{
		"recurring", "Recurring documents and collections",
		"Reusable schedules, invoice reminders and batch financial entry.",
		recurring_requires, NULL, recurring_types, recurring_reports, NULL, FALSE
	},
	{
		"close", "Period close", "Accountant close workspace, signoff and subledger tie-outs.",
		venture_module_requires_close, venture_module_suggests_close,
		venture_module_close_types, venture_module_reports_close, NULL, FALSE
	},
	{
		"capture", "Document capture", "Receipt and supplier-invoice inbox that becomes expenses or bills.",
		venture_module_requires_capture, venture_module_suggests_capture,
		venture_module_capture_types, NULL, NULL, FALSE
	},
	{
		"ocr", "Local OCR", "Bounded local extraction and durable capture review jobs.",
		venture_module_requires_ocr, NULL, venture_module_ocr_types, NULL, "ocr-enabled", FALSE
	},
	{
		"claims", "Expense claims", "Employee reimbursements, mileage and receipt-backed expense claims.",
		venture_module_requires_claims, venture_module_suggests_claims,
		venture_module_claims_types, NULL, NULL, FALSE
	},
	{
		"payroll", "Payroll", "Imported pay runs, liability disbursement and reconciliation.",
		venture_module_requires_payroll, NULL,
		venture_module_payroll_types, venture_module_reports_payroll, "payroll-enabled", FALSE
	},
	{
		"accounting", "Daily accounting", "Guided next actions for the books.",
		venture_module_requires_accounting, venture_module_suggests_accounting,
		NULL, NULL, NULL, FALSE
	},
	{
		"backup", "Accounting backup", "Export and restore an organization accounting pack.",
		cutover_requires, NULL, backup_types, NULL, NULL, FALSE
	},
	{
		"tax_filing", "Tax filing",
		"Jurisdiction sales-tax returns and contractor 1099-NEC packs.",
		venture_module_requires_tax_filing, venture_module_suggests_tax_filing,
		venture_module_tax_filing_types, NULL, NULL, FALSE
	},
	{
		"goods", "Purchasing, inventory and sales orders",
		"Purchase orders, receiving, FIFO inventory to the general ledger, and sales-order fulfillment.",
		goods_requires, NULL, goods_types, goods_reports, NULL, FALSE
	},
	{
		"budgets", "Budgets", "Plans, vs-actual and cash forecasting from unpaid AR/AP.",
		budgets_requires, NULL, budgets_types, budgets_reports, NULL, FALSE
	},
	{
		"equity", "Owner equity", "Guided contributions, draws, loans and transfers.",
		equity_requires, NULL, equity_types, NULL, NULL, FALSE
	},
	{
		"group", "Intercompany group", "Optional consolidation, eliminations and FX.",
		group_requires, NULL, group_types, group_reports, "group-enabled", FALSE
	},
	{
		"mail_sync", "Inbound mail", "IMAP mailboxes onto contact timelines and the capture inbox.",
		venture_module_mail_sync_requires, venture_module_mail_sync_suggests,
		venture_module_mail_sync_types, NULL, NULL, FALSE
	},
	{
		"dunning", "Overdue reminders", "Per-organization reminder policies, escalation and collection effectiveness.",
		dunning_requires, dunning_suggests, dunning_types, dunning_reports, NULL, FALSE
	},
	{
		"late_fees", "Late fees", "Tiered, pausable late-fee schedules: announced by reminders, approved by the owner, added and waived through settlement.",
		late_fees_requires, NULL, late_fees_types, late_fees_reports, NULL, FALSE
	},
	{
		"headline", "Headline metrics",
		"CAC, churn, LTV, LTV:CAC and cohort reports, and the headline home page.",
		headline_requires, headline_suggests, headline_types, headline_reports, NULL, FALSE
	},
	{
		"sales_tax", "Sales tax",
		"Jurisdiction rates picked by customer address, frozen on invoice lines, and the sales tax return.",
		sales_tax_requires, NULL, sales_tax_types, sales_tax_reports, NULL, FALSE
	},
	{
		"pnl_cuts", "P&L cuts",
		"Revenue by customer and source, spend by vendor and category, the "
		"recurring-cost run-rate and the weekly cash outlook.",
		pnl_cuts_requires, pnl_cuts_suggests, NULL, pnl_cuts_reports, NULL, FALSE
	},
	{
		"customer_health", "Customer health",
		"Per-customer health bands from touch, receivables and support, the "
		"at-risk sweep and the churn card's at-risk count.",
		customer_health_requires, customer_health_suggests, NULL, customer_health_reports, NULL, FALSE
	},
	{
		"calendar", "Calendar sync",
		"Two-way CalDAV sync of calls and meetings, and public scheduling links.",
		calendar_requires, NULL, calendar_types, NULL, NULL, FALSE
	},
	{
		"money_calendar", "Money calendar",
		"Every dated money event on one grid: recurring, bills, invoices, dunning, payroll and tax, with daily and weekly nets.",
		money_calendar_requires, money_calendar_suggests, NULL, money_calendar_reports, NULL, FALSE
	},
	{
		"crm_import", "CRM migration",
		"HubSpot, Zoho CRM and Salesforce exports into companies, contacts, deals, history and next actions.",
		crm_import_requires, NULL, crm_import_types, NULL, NULL, FALSE
	},
	{
		"books_import", "Books migration",
		"A whole Zoho Books backup with its history: contacts, invoices, payments, bills, expenses and transfers, replayed and reconciled.",
		books_import_requires, NULL, books_import_types, NULL, NULL, FALSE
	},
	{
		"dedupe", "Duplicates",
		"Find and merge duplicate companies and contacts; a scan proposes, a person merges.",
		dedupe_requires, dedupe_suggests, dedupe_types, NULL, NULL, FALSE
	},
	{
		"docs", "Documentation",
		"The rendered documentation site, served read-only at /docs.",
		venture_module_requires_core, NULL, NULL, NULL, NULL, FALSE
	},
	{
		"mfa", "Second factor",
		"TOTP enrolment, verification at sign-in, recovery codes and the require-MFA organization setting.",
		mfa_requires, NULL, mfa_types, NULL, NULL, FALSE
	},

	{
		"attribution", "Attribution", "Consent-bound first-party analytics and verified form capture.",
		attribution_requires, NULL, attribution_types, attribution_reports, NULL, FALSE
	},
	{
		"commerce", "Commerce connectors", "Import orders as invoices through document compose.",
		commerce_requires, NULL, commerce_types, NULL, "commerce-enabled", FALSE
	},
	{
		"stripe", "Stripe", "Hosted Checkout and verified payment settlement.",
		venture_module_requires_stripe, NULL, venture_module_stripe_types,
		NULL, "stripe-enabled", FALSE
	},
	{
		"oidc", "Organization sign-in", "Explicit OIDC identity links with local roles, MFA and recovery.",
		oidc_requires, NULL, oidc_types, NULL, "oidc-enabled", FALSE
	},
	{
		"ai_providers", "Organization AI", "Explicit provider ownership, platform grants and durable usage quotas.",
		ai_provider_requires, NULL, ai_provider_types, NULL, NULL, FALSE
	},
	{
		"sales_performance", "Territories and quotas", "Deterministic ownership, immutable booked credit and period attainment.",
		sales_requires, NULL, sales_types, sales_reports, NULL, FALSE
	},
	{
		"market", "Market",
		"Prices seen from named sources over time, and listings that end sold, "
		"partly sold, expired or cancelled: sale rate, time to sell and price history.",
		venture_module_requires_sales, market_suggests, market_types, market_reports, NULL, FALSE
	},
	{
		"production", "Production",
		"Recipes -- bills of materials -- and crafting them: components "
		"consumed and output made in one transaction, carrying FIFO cost, "
		"with each recipe's margin at a chosen price source.",
		venture_module_requires_sales, production_suggests, production_types,
		production_reports, NULL, FALSE
	},
	{
		"sessions", "Sessions",
		"Time-boxed runs of effort -- a farming route, a market day, a "
		"study block, a shift -- with what each yielded, goods put into "
		"stock once, and what an hour of each kind is worth.",
		venture_module_requires_core, sessions_suggests, sessions_types,
		sessions_reports, NULL, FALSE
	},
	{
		"goals", "Goals",
		"Measurable targets -- a skill to level, a sum to save, a weight to "
		"lose, titles to ship -- with ordered steps, progress and a "
		"forecast, and the shopping list for recipe steps still ahead.",
		venture_module_requires_core, goals_suggests, goals_types,
		goals_reports, NULL, FALSE
	},
	{
		"feeds", "Market data feeds",
		"Pull prices, listings, odds and news from outside sources on a "
		"schedule into a series store per source, on a worker thread: "
		"providers for JSON, CSV and JSON-lines files, and plugins.",
		venture_module_requires_core, NULL, feeds_types, NULL,
		"feeds-enabled", FALSE
	},
	{
		"marketdata", "Market data",
		"Venues and instruments promoted from market data, watchlists, "
		"alert rules and their hits, and the price oracle every valuing "
		"report can ask through a series: price source: min, market, 14-day "
		"and 60-day averages, region figures, sale rate and quantity.",
		marketdata_requires, marketdata_suggests, marketdata_types, marketdata_reports,
		NULL, FALSE
	},
	{
		"arbitrage", "Arbitrage",
		"Arbitrage trades and their legs -- a flip between realms, a "
		"drop-shipped order, a surebet across bookmakers -- each leg posted "
		"through the venue's cash, the position closed to gains per "
		"currency, and how each strategy performed; the scan that finds "
		"them, with its fee models, presets and calculators; and an "
		"external ledger's days or flips posted to the books.",
		arbitrage_requires, arbitrage_suggests, arbitrage_types, arbitrage_reports,
		NULL, FALSE
	},
	{
		"forms", "Forms",
		"Contact forms, surveys, signups and intake, built here and embedded "
		"on any site in that site's own styles, with every response a "
		"searchable, audited record.",
		venture_module_requires_core, forms_suggests, forms_types,
		forms_reports, NULL, FALSE
	},
	{
		"referrals", "Referrals",
		"Which customer sent which: shareable codes, referrals that follow "
		"the lead to a won customer, and the reward the referrer is given.",
		referrals_requires, referrals_suggests, referrals_types,
		referrals_reports, NULL, FALSE
	},
	{
		"planner", "Planner",
		"Events with their run-sheets and attendees, and one calendar over "
		"every dated record -- events, tickets, activities, milestones, "
		"goals, sprints, deals, money due and synced calendars -- as a "
		"month, week or agenda, as JSON and as a subscribable feed.",
		venture_module_requires_core, planner_suggests, planner_types,
		NULL, NULL, FALSE
	},
	{
		"telephony", "Phone and text",
		"Click-to-call through the phone system, every call logged on the "
		"contact, and two-way texts with consent and quiet hours.",
		telephony_requires, NULL, telephony_types, NULL, NULL, FALSE
	},
	{
		"inbox", "Conversations",
		"One inbox: every customer's email, texts, calls and web chat in one "
		"thread per contact, with an owner, a status and replies.",
		inbox_requires, inbox_suggests, inbox_types, NULL, NULL, FALSE
	},
	{
		"ai_messages", "AI on messages",
		"Drafted replies, routing, auto-reply rules, call summaries and "
		"follow-ups, each approved by a person unless its rule sends on its own.",
		ai_messages_requires, ai_messages_suggests, ai_messages_types, NULL, NULL, FALSE
	},
	{
		"jobs", "Jobs",
		"Work at a customer's address: the problem, the technicians sent, "
		"the arrival window promised, where the job has got to through the "
		"day, and the estimate and invoice it belongs with; and each "
		"customer's properties, how to get in, and the equipment at each; "
		"and maintenance plans, whose visits come due and are booked as jobs.",
		jobs_requires, jobs_suggests, jobs_types,
		NULL, NULL, FALSE
	}
};

const VentureModuleInfo *
venture_module_registry_get_builtin_infos(gsize *n_infos)
{
	g_return_val_if_fail(NULL != n_infos, NULL);

	*n_infos = G_N_ELEMENTS(venture_module_builtins);

	return venture_module_builtins;
}

/* --- VentureModuleRegistry ------------------------------------------------ */

struct _VentureModuleRegistry
{
	GObject parent_instance;

	/* Registration order, which is dependency order by construction. */
	GPtrArray	*modules;

	/* name -> VentureModule, borrowed from @modules. */
	GHashTable	*by_name;

	/* The configuration the registry was last resolved against, so a
	 * module added afterwards -- by a plugin -- resolves the same way. */
	VentureConfig	*config;
};

enum
{
	SIGNAL_CHANGED,
	N_REGISTRY_SIGNALS
};

static guint venture_module_registry_signals[N_REGISTRY_SIGNALS] = { 0 };

G_DEFINE_FINAL_TYPE(VentureModuleRegistry, venture_module_registry, G_TYPE_OBJECT)

static void
venture_module_registry_on_config_changed(
	VentureModuleRegistry	*self
);

static void
venture_module_registry_finalize(GObject *object)
{
	VentureModuleRegistry *self;

	self = VENTURE_MODULE_REGISTRY(object);

	if (NULL != self->config)
	{
		g_signal_handlers_disconnect_by_data(self->config, self);
		g_clear_object(&self->config);
	}

	g_clear_pointer(&self->by_name, g_hash_table_unref);
	g_clear_pointer(&self->modules, g_ptr_array_unref);

	G_OBJECT_CLASS(venture_module_registry_parent_class)->finalize(object);
}

static void
venture_module_registry_class_init(VentureModuleRegistryClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = venture_module_registry_finalize;

	/**
	 * VentureModuleRegistry::changed:
	 * @self: the registry
	 *
	 * Emitted after the resolved states change -- because the
	 * configuration the registry was configured against changed a
	 * switch, or because a module was added. The context listens and
	 * re-applies the states to the entity and report registries.
	 */
	venture_module_registry_signals[SIGNAL_CHANGED] =
		g_signal_new("changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
		             0, NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
venture_module_registry_init(VentureModuleRegistry *self)
{
	self->modules = g_ptr_array_new_with_free_func(g_object_unref);
	self->by_name = g_hash_table_new(g_str_hash, g_str_equal);
}

VentureModuleRegistry *
venture_module_registry_new(void)
{
	return g_object_new(VENTURE_TYPE_MODULE_REGISTRY, NULL);
}

/*
 * A module name is a configuration key and a URL segment, so it is held
 * to the same alphabet an entity name is.
 */
static gboolean
venture_module_name_is_valid(const gchar *name)
{
	const gchar *cursor;

	if (venture_string_is_empty(name))
		return FALSE;

	for (cursor = name; '\0' != *cursor; cursor++)
	{
		if (!g_ascii_islower(*cursor) && !g_ascii_isdigit(*cursor) &&
		    ('_' != *cursor) && ('-' != *cursor))
			return FALSE;
	}

	return TRUE;
}

/*
 * Resolves one module against the configuration it was given, in the
 * order that decides precedence: the `modules` section, then the legacy
 * switch, then its requirements. Earlier modules are already resolved,
 * which is what makes the requirement check a lookup rather than a
 * search.
 *
 * Returns: %NULL if the module has what it needs, otherwise a message
 *   naming the requirement that is off
 */
static gchar *
venture_module_registry_resolve_one(
	VentureModuleRegistry	*self,
	VentureModule		*module
){
	const gchar *const *requires;
	gboolean enabled;
	gboolean quiet;
	gsize i;

	enabled = TRUE;
	quiet = FALSE;
	venture_module_set_state(module, TRUE, NULL);

	if (module->info->locked)
		return NULL;

	if (NULL != self->config)
	{
		gboolean configured;

		if (venture_config_get_module_switch(self->config, module->info->name,
		                                     &configured) && !configured)
		{
			g_autofree gchar *reason = NULL;

			reason = g_strdup_printf("modules.%s.enabled is false",
			                         module->info->name);
			venture_module_set_state(module, FALSE, reason);
			enabled = FALSE;
		}

		if (enabled && (NULL != module->info->legacy_switch))
		{
			GParamSpec *pspec;
			gboolean legacy;

			pspec = g_object_class_find_property(
				G_OBJECT_GET_CLASS(self->config),
				module->info->legacy_switch);

			if ((NULL != pspec) && (G_TYPE_BOOLEAN == pspec->value_type))
			{
				g_object_get(self->config, module->info->legacy_switch,
				             &legacy, NULL);

				/* A switch that is on only because it follows
				 * another setting (bankfeed follows hosted) and
				 * that nobody wrote down: a missing requirement
				 * then turns the module off rather than refusing
				 * to start. A switch that is on by its own
				 * default, or written down as true, still makes
				 * a missing requirement an error. */
				if (legacy && venture_config_is_following(self->config,
				                                           module->info->legacy_switch))
					quiet = TRUE;

				if (!legacy)
				{
					g_autofree gchar *reason = NULL;
					g_autofree gchar *key = NULL;

					/* Spelled the way it is written in the file,
					 * because that is where the operator will go
					 * to change it. */
					key = g_strdup(module->info->legacy_switch);
					g_strdelimit(key, "-", '.');
					reason = g_strdup_printf("%s is false", key);
					venture_module_set_state(module, FALSE, reason);
					enabled = FALSE;
				}
			}
		}
	}

	if (!enabled)
		return NULL;

	requires = module->requires;

	for (i = 0; NULL != requires[i]; i++)
	{
		VentureModule *dependency;

		dependency = g_hash_table_lookup(self->by_name, requires[i]);

		if ((NULL != dependency) && dependency->enabled)
			continue;

		{
			g_autofree gchar *reason = NULL;

			reason = g_strdup_printf("requires %s, which is disabled (%s)",
			                         requires[i],
			                         (NULL != dependency)
			                                 ? dependency->disabled_reason
			                                 : "not registered");
			venture_module_set_state(module, FALSE, reason);
		}

		if (quiet)
			return NULL;

		return g_strdup_printf("Module \"%s\" requires \"%s\", which is "
		                       "disabled. Enable %s, or disable %s as well.",
		                       module->info->name, requires[i], requires[i],
		                       module->info->name);
	}

	return NULL;
}

gboolean
venture_module_registry_add(
	VentureModuleRegistry		 *self,
	const VentureModuleInfo		 *info,
	VentureModuleOrigin		  origin,
	GError				**error
){
	VentureModule *module;
	gsize i;

	g_return_val_if_fail(VENTURE_IS_MODULE_REGISTRY(self), FALSE);
	g_return_val_if_fail(NULL != info, FALSE);

	if (!venture_module_name_is_valid(info->name))
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		            "\"%s\" is not a module name: use lowercase letters, "
		            "digits, - and _",
		            (NULL != info->name) ? info->name : "");
		return FALSE;
	}

	if (g_hash_table_contains(self->by_name, info->name))
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_ALREADY_EXISTS,
		            "A module named \"%s\" is already registered",
		            info->name);
		return FALSE;
	}

	/*
	 * Requirements must precede the module. This is the rule that makes
	 * a cycle impossible: nothing can require a module that has not been
	 * added yet, so nothing can require something that requires it.
	 */
	for (i = 0; (NULL != info->requires) && (NULL != info->requires[i]); i++)
	{
		if (0 == g_strcmp0(info->requires[i], info->name))
		{
			g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
			            "Module \"%s\" cannot require itself", info->name);
			return FALSE;
		}

		if (!g_hash_table_contains(self->by_name, info->requires[i]))
		{
			g_auto(GStrv) known = NULL;
			g_autofree gchar *list = NULL;

			known = venture_module_registry_list_names(self);
			list = g_strjoinv(", ", known);

			g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND,
			            "Module \"%s\" requires \"%s\", which is not "
			            "registered. Dependencies must be registered "
			            "first. Known modules: %s",
			            info->name, info->requires[i],
			            (NULL != list) ? list : "");
			return FALSE;
		}
	}

	for (i = 0; (NULL != info->entity_types) &&
	            (NULL != info->entity_types[i]); i++)
	{
		if (!g_type_is_a(info->entity_types[i](), VENTURE_TYPE_ENTITY) ||
		    G_TYPE_IS_ABSTRACT(info->entity_types[i]()))
		{
			g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
			            "Module \"%s\" claims %s, which is not a concrete "
			            "record type",
			            info->name, g_type_name(info->entity_types[i]()));
			return FALSE;
		}
	}

	venture_access_records_tag_module(self, info);

	module = venture_module_new(info, origin);

	/* A type can belong to one module only, or two switches would fight
	 * over it. */
	for (i = 0; NULL != module->entity_names[i]; i++)
	{
		VentureModule *owner;

		owner = venture_module_registry_get_module_for_type(
			self, module->entity_names[i]);

		if (NULL != owner)
		{
			g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_ALREADY_EXISTS,
			            "Module \"%s\" claims the record type \"%s\", "
			            "which module \"%s\" already owns",
			            info->name, module->entity_names[i],
			            owner->info->name);
			g_object_unref(module);
			return FALSE;
		}
	}

	g_ptr_array_add(self->modules, module);
	g_hash_table_insert(self->by_name, (gpointer)info->name, module);

	/* Registered after the registry was configured -- a plugin's module
	 * -- so it resolves now, against the same configuration. */
	if (NULL != self->config)
	{
		g_autofree gchar *problem = NULL;

		problem = venture_module_registry_resolve_one(self, module);
		g_signal_emit(self, venture_module_registry_signals[SIGNAL_CHANGED],
		              0);

		if (NULL != problem)
		{
			g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG,
			                    problem);
			return FALSE;
		}
	}

	return TRUE;
}

void
venture_module_registry_register_builtins(VentureModuleRegistry *self)
{
	gsize i;

	g_return_if_fail(VENTURE_IS_MODULE_REGISTRY(self));

	for (i = 0; i < G_N_ELEMENTS(venture_module_builtins); i++)
	{
		g_autoptr(GError) local_error = NULL;

		if (g_hash_table_contains(self->by_name,
		                          venture_module_builtins[i].name))
			continue;

		if (!venture_module_registry_add(self, &venture_module_builtins[i],
		                                 VENTURE_MODULE_ORIGIN_BUILTIN,
		                                 &local_error))
		{
			/* The built-in table is written by hand and checked here
			 * on every start; a mistake in it is a programming error,
			 * and a registry missing a core module would fail in a
			 * hundred quieter ways later. */
			g_error("Cannot register built-in module: %s",
			        local_error->message);
		}
	}
}

/*
 * Resolves every module against the held configuration, collecting the
 * conflicts. Shared by the explicit configure and the live re-resolution.
 */
static gchar *
venture_module_registry_resolve_all(VentureModuleRegistry *self)
{
	g_autoptr(GPtrArray) problems = NULL;
	guint i;

	problems = g_ptr_array_new_with_free_func(g_free);

	for (i = 0; i < self->modules->len; i++)
	{
		gchar *problem;

		problem = venture_module_registry_resolve_one(
			self, g_ptr_array_index(self->modules, i));

		if (NULL != problem)
			g_ptr_array_add(problems, problem);
	}

	if (0 == problems->len)
		return NULL;

	g_ptr_array_add(problems, NULL);

	return g_strjoinv(" ", (gchar **)problems->pdata);
}

/*
 * A switch or a legacy setting changed after the registry was configured.
 * Re-resolve and say so; a conflict is a debug line here rather than an
 * error, because there is nobody to hand the error to -- and the state is
 * still consistent, with the dependent off.
 */
static void
venture_module_registry_on_config_changed(VentureModuleRegistry *self)
{
	g_autofree gchar *problem = NULL;

	problem = venture_module_registry_resolve_all(self);

	if (NULL != problem)
		g_debug("Modules after a configuration change: %s", problem);

	g_signal_emit(self, venture_module_registry_signals[SIGNAL_CHANGED], 0);
}

static void
venture_module_registry_on_notify(
	GObject		*config,
	GParamSpec	*pspec,
	gpointer	 user_data
){
	(void)config;
	(void)pspec;

	venture_module_registry_on_config_changed(user_data);
}

static void
venture_module_registry_on_switch(
	VentureConfig	*config,
	const gchar	*module_name,
	gpointer	 user_data
){
	(void)config;
	(void)module_name;

	venture_module_registry_on_config_changed(user_data);
}

gboolean
venture_module_registry_configure(
	VentureModuleRegistry	 *self,
	VentureConfig		 *config,
	GError			**error
){
	g_autofree gchar *problem = NULL;

	g_return_val_if_fail(VENTURE_IS_MODULE_REGISTRY(self), FALSE);
	g_return_val_if_fail(VENTURE_IS_CONFIG(config), FALSE);

	if (config != self->config)
	{
		if (NULL != self->config)
		{
			g_signal_handlers_disconnect_by_data(self->config, self);
			g_clear_object(&self->config);
		}

		self->config = g_object_ref(config);

		/*
		 * Kept live. A switch flipped after startup -- by a compiled
		 * configuration, or a test -- would otherwise leave the
		 * registry describing a configuration that no longer exists.
		 */
		g_signal_connect(config, "notify",
		                 G_CALLBACK(venture_module_registry_on_notify), self);
		g_signal_connect(config, "module-switch-changed",
		                 G_CALLBACK(venture_module_registry_on_switch), self);
	}

	problem = venture_module_registry_resolve_all(self);
	g_signal_emit(self, venture_module_registry_signals[SIGNAL_CHANGED], 0);

	if (NULL != problem)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG,
		                    problem);
		return FALSE;
	}

	return TRUE;
}

gboolean
venture_module_registry_check_configured(
	VentureModuleRegistry	 *self,
	VentureConfig		 *config,
	GError			**error
){
	g_auto(GStrv) configured = NULL;
	g_autoptr(GPtrArray) unknown = NULL;
	gsize i;

	g_return_val_if_fail(VENTURE_IS_MODULE_REGISTRY(self), FALSE);
	g_return_val_if_fail(VENTURE_IS_CONFIG(config), FALSE);

	configured = venture_config_list_module_switches(config);
	unknown = g_ptr_array_new();

	for (i = 0; (NULL != configured) && (NULL != configured[i]); i++)
	{
		if (!g_hash_table_contains(self->by_name, configured[i]))
			g_ptr_array_add(unknown, configured[i]);
	}

	if (unknown->len > 0)
	{
		g_auto(GStrv) known = NULL;
		g_autofree gchar *known_list = NULL;
		g_autofree gchar *unknown_list = NULL;

		g_ptr_array_add(unknown, NULL);
		unknown_list = g_strjoinv(", ", (gchar **)unknown->pdata);
		known = venture_module_registry_list_names(self);
		known_list = g_strjoinv(", ", known);

		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG,
		            "The modules section names %s, which %s not a module. "
		            "Known modules: %s",
		            unknown_list,
		            (unknown->len > 2) ? "are" : "is", known_list);
		return FALSE;
	}

	return TRUE;
}

void
venture_module_registry_apply(
	VentureModuleRegistry	*self,
	VentureEntityRegistry	*entities
){
	guint i;

	g_return_if_fail(VENTURE_IS_MODULE_REGISTRY(self));
	g_return_if_fail(VENTURE_IS_ENTITY_REGISTRY(entities));

	for (i = 0; i < self->modules->len; i++)
	{
		VentureModule *module;
		gsize j;

		module = g_ptr_array_index(self->modules, i);

		for (j = 0; NULL != module->entity_names[j]; j++)
		{
			venture_entity_registry_set_type_module(
				entities, module->entity_names[j], module->info->name,
				module->enabled);
		}
	}
}

VentureModule *
venture_module_registry_lookup(
	VentureModuleRegistry	*self,
	const gchar		*name
){
	g_return_val_if_fail(VENTURE_IS_MODULE_REGISTRY(self), NULL);

	if (NULL == name)
		return NULL;

	return g_hash_table_lookup(self->by_name, name);
}

gboolean
venture_module_registry_is_enabled(
	VentureModuleRegistry	*self,
	const gchar		*name
){
	VentureModule *module;

	g_return_val_if_fail(VENTURE_IS_MODULE_REGISTRY(self), FALSE);

	module = venture_module_registry_lookup(self, name);

	return (NULL != module) && module->enabled;
}

GPtrArray *
venture_module_registry_list(VentureModuleRegistry *self)
{
	GPtrArray *list;
	guint i;

	g_return_val_if_fail(VENTURE_IS_MODULE_REGISTRY(self), NULL);

	list = g_ptr_array_new();

	for (i = 0; i < self->modules->len; i++)
		g_ptr_array_add(list, g_ptr_array_index(self->modules, i));

	return list;
}

gchar **
venture_module_registry_list_names(VentureModuleRegistry *self)
{
	g_autoptr(GPtrArray) names = NULL;
	guint i;

	g_return_val_if_fail(VENTURE_IS_MODULE_REGISTRY(self), NULL);

	names = g_ptr_array_new();

	for (i = 0; i < self->modules->len; i++)
	{
		VentureModule *module;

		module = g_ptr_array_index(self->modules, i);
		g_ptr_array_add(names, g_strdup(module->info->name));
	}

	g_ptr_array_add(names, NULL);

	return (gchar **)g_ptr_array_free(g_steal_pointer(&names), FALSE);
}

gchar **
venture_module_registry_get_dependents(
	VentureModuleRegistry	*self,
	const gchar		*name
){
	g_autoptr(GPtrArray) names = NULL;
	guint i;

	g_return_val_if_fail(VENTURE_IS_MODULE_REGISTRY(self), NULL);
	g_return_val_if_fail(NULL != name, NULL);

	names = g_ptr_array_new();

	for (i = 0; i < self->modules->len; i++)
	{
		VentureModule *module;

		module = g_ptr_array_index(self->modules, i);

		if (g_strv_contains(module->requires, name))
			g_ptr_array_add(names, g_strdup(module->info->name));
	}

	g_ptr_array_add(names, NULL);

	return (gchar **)g_ptr_array_free(g_steal_pointer(&names), FALSE);
}

VentureModule *
venture_module_registry_get_module_for_type(
	VentureModuleRegistry	*self,
	const gchar		*entity_name
){
	guint i;

	g_return_val_if_fail(VENTURE_IS_MODULE_REGISTRY(self), NULL);

	if (NULL == entity_name)
		return NULL;

	for (i = 0; i < self->modules->len; i++)
	{
		VentureModule *module;

		module = g_ptr_array_index(self->modules, i);

		if (g_strv_contains((const gchar *const *)module->entity_names,
		                    entity_name))
			return module;
	}

	return NULL;
}

JsonNode *
venture_module_registry_describe(VentureModuleRegistry *self)
{
	g_autoptr(JsonBuilder) builder = NULL;
	guint i;

	g_return_val_if_fail(VENTURE_IS_MODULE_REGISTRY(self), NULL);

	builder = json_builder_new();
	json_builder_begin_array(builder);

	for (i = 0; i < self->modules->len; i++)
	{
		g_autoptr(JsonNode) node = NULL;
		g_auto(GStrv) dependents = NULL;
		VentureModule *module;
		JsonObject *object;
		JsonArray *array;
		gsize j;

		module = g_ptr_array_index(self->modules, i);
		node = venture_module_to_json(module);

		/* Who needs it, which the module itself cannot know. */
		dependents = venture_module_registry_get_dependents(
			self, module->info->name);
		object = json_node_get_object(node);
		array = json_array_new();

		for (j = 0; NULL != dependents[j]; j++)
			json_array_add_string_element(array, dependents[j]);

		json_object_set_array_member(object, "required_by", array);

		json_builder_add_value(builder, g_steal_pointer(&node));
	}

	json_builder_end_array(builder);

	return json_builder_get_root(builder);
}
