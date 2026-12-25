/*
 * venture.h - Umbrella header for VENTURE
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This is the only header a consumer should include:
 *
 *   #include <venture/venture.h>
 *
 * Every other header refuses to be included on its own, which keeps the
 * public surface a single, versioned entry point.
 *
 * The header serves two audiences with slightly different needs:
 *
 *   - venturectl and anything else linking libventure-core.a sees the type
 *     system, the boxed types, the interfaces, the domain model, the config
 *     loader and the utilities. That is enough to build, validate and
 *     serialise records without a database.
 *
 *   - the server, its plugins and its podomation modules additionally see
 *     the database, reporting, AI, automation, plugin and web subsystems.
 *     Those are gated behind VENTURE_SERVER_BUILD, which the build system
 *     defines for the server object tree and for anything compiled against
 *     it.
 */

#ifndef VENTURE_H
#define VENTURE_H

/*
 * VENTURE_INSIDE tells the individual headers that they are being pulled in
 * through the umbrella rather than directly. It is undefined again at the
 * bottom so a later direct include still trips the guard.
 */
#define VENTURE_INSIDE

#include <glib.h>
#include <glib-object.h>
#include <gio/gio.h>

/* --- Foundation ---------------------------------------------------------- */

#include "venture-version.h"
#include "venture-types.h"
#include "venture-enums.h"
#include "venture-error.h"
#include "model/venture-data-class.h"

/* --- Boxed value types --------------------------------------------------- */

#include "boxed/venture-money.h"
#include "boxed/venture-date-range.h"
#include "boxed/venture-metric.h"
#include "boxed/venture-field-spec.h"

/* --- Interfaces ---------------------------------------------------------- */

#include "interfaces/venture-serializable.h"

/* --- Utilities ----------------------------------------------------------- */

#include "util/venture-string-util.h"
#include "util/venture-time-util.h"
#include "util/venture-json-util.h"
#include "util/venture-pdf.h"
#include "util/venture-markdown.h"

/* --- Domain model -------------------------------------------------------- */

#include "model/venture-entity.h"
#include "model/venture-entity-macros.h"
#include "model/venture-records.h"
#include "model/venture-federation-records.h"
#include "ledger/venture-journal.h"
#include "receivables/venture-receivable-records.h"
#include "stripe/venture-stripe-records.h"
#include "payables/venture-payable-records.h"
#include "close/venture-close-records.h"
#include "tax/venture-tax-records.h"
#include "capture/venture-capture-records.h"
#include "ocr/venture-ocr-records.h"
#include "claims/venture-claim-records.h"
#include "payroll/venture-payroll-records.h"
#include "banking/venture-bank-records.h"
#include "bankfeed/venture-bankfeed-records.h"
#include "cutover/venture-cutover-records.h"
#include "setup/venture-setup-records.h"
#include "progress/venture-progress-records.h"
#include "portal/venture-portal-records.h"
#include "portal/venture-supplier-portal-records.h"
#include "fields/venture-custom-fields-records.h"
#include "backup/venture-backup-records.h"
#include "report/venture-report-records.h"
#include "orgaccess/venture-accounting-approval.h"
#include "receivables/venture-invoice-state-machine.h"
#include "model/venture-venture-type.h"
#include "model/venture-entity-registry.h"
#include "model/venture-write-risk.h"
#include "model/venture-integration-connection.h"
#include "oidc/venture-oidc-records.h"
#include "ai/venture-ai-organization-records.h"
#include "sales/venture-sales-records.h"
#include "tenant/venture-tenant-records.h"
#include "model/venture-module.h"
#include "orgaccess/venture-access-records.h"
#include "periods/venture-period-records.h"
#include "assets/venture-asset-records.h"
#include "budgets/venture-budget-records.h"
#include "equity/venture-equity-records.h"
#include "group/venture-group-records.h"
#include "billing/venture-billing-records.h"
#include "projects/venture-project-records.h"
#include "mail/venture-mail-records.h"
#include "attribution/venture-attribution-records.h"
#include "marketing/venture-marketing-records.h"
#include "referrals/venture-referral-records.h"
#include "jobs/venture-job-records.h"
#include "mail/venture-mail-sync-records.h"
#include "emaildesign/venture-email-design-records.h"

#include "leads/venture-lead-records.h"
#include "activities/venture-activity-records.h"
#include "pipelines/venture-pipeline-records.h"
#include "sequences/venture-sequence-records.h"
#include "report/venture-headline-records.h"
#include "autojournal/venture-posting-profile.h"
#include "recurring/venture-recurring-records.h"
#include "dunning/venture-dunning-records.h"
#include "latefees/venture-late-fee-records.h"
#include "leads/venture-lead-routing-records.h"
#include "tax/venture-sales-tax-records.h"
#include "calendar/venture-calendar-records.h"
#include "crm-import/venture-crm-import-records.h"
#include "books-import/venture-books-import-records.h"
#include "dedupe/venture-dedupe-records.h"
#include "orgaccess/venture-mfa-records.h"
#include "market/venture-market-records.h"
#include "production/venture-production-records.h"
#include "sessions/venture-sessions-records.h"
#include "goals/venture-goals-records.h"
#include "feeds/venture-feeds-records.h"
#include "marketdata/venture-marketdata-records.h"
#include "arbitrage/venture-arbitrage-records.h"
#include "forms/venture-forms-records.h"
#include "planner/venture-planner-records.h"
#include "leads/venture-lead-ai-score-records.h"
#include "telephony/venture-telephony-records.h"
#include "inbox/venture-inbox-records.h"
#include "aimessages/venture-ai-messages-records.h"


/* --- Configuration ------------------------------------------------------- */

#include "config/venture-config.h"
#include "printing/venture-escpos.h"

/* --- MCP ----------------------------------------------------------------- */

/*
 * `venturectl mcp` serves the REST API to an AI agent, so this lives on the
 * core side rather than behind VENTURE_SERVER_BUILD: the subcommand has to
 * build on a machine that cannot build the server at all, and it needs
 * nothing the CLI does not already link.
 */

#include "mcp/venture-mcp-catalog.h"
#include "mcp/venture-mcp-server.h"

#include "quotes/venture-quote-records.h"
#include "goods/venture-goods-records.h"

/*
 * The documentation site generator is core: `venturectl docs build`
 * renders it on a machine that need not build the server.
 */
#include "docs/venture-org-html.h"
#include "docs/venture-docs-site.h"

#include "commerce/venture-commerce-records.h"

/* --- Server-only subsystems ---------------------------------------------- */

#ifdef VENTURE_SERVER_BUILD

#include "plugin/venture-crispy-host.h"

/* The database comes before the plugin manager, whose configuration API
 * names VentureActor in its signatures. */
#include "db/venture-schema.h"
#include "db/venture-query.h"
#include "db/venture-database.h"
#include "orgaccess/venture-accounting-approval-service.h"
#include "periods/venture-period-constraints.h"
#include "periods/venture-period-check.h"
#include "periods/venture-period-service.h"
#include "periods/venture-period-guard.h"

#include "plugin/venture-jsonl.h"
#include "plugin/venture-exec.h"
#include "plugin/venture-plugin-runtime.h"
#include "plugin/venture-plugin-manager.h"

#include "automation/venture-automation-registry.h"
#include "automation/venture-automation.h"

#include "report/venture-report.h"
#include "receivables/venture-settlement-service.h"
#include "receivables/venture-payment-plan.h"
#include "stripe/venture-stripe-service.h"
#include "mail/venture-mailer.h"
#include "mail/venture-mailer-registry.h"
#include "mail/venture-smtp-mailer.h"
#include "mail/venture-organization-mailer.h"
#include "mail/venture-mail-outbox.h"
#include "mail/venture-mail-template.h"
#include "mail/venture-imap-client.h"
#include "mail/venture-mail-sync-service.h"
#include "quotes/venture-quote-service.h"
#include "goods/venture-purchasing-service.h"
#include "goods/venture-inventory-service.h"
#include "goods/venture-sales-order-service.h"
#include "leads/venture-lead-service.h"
#include "payables/venture-payables-service.h"
#include "close/venture-close-service.h"
#include "tax/venture-tax-filing-adapter.h"
#include "tax/venture-tax-filing-service.h"
#include "capture/venture-capture-service.h"
#include "ocr/venture-ocr-engine.h"
#include "ocr/venture-ocr-service.h"
#include "claims/venture-claims-service.h"
#include "payroll/venture-payroll-service.h"
#include "accounting/venture-accounting-home.h"
#include "banking/venture-bank-match-service.h"
#include "bankfeed/venture-bankfeed.h"
#include "commerce/venture-commerce.h"
#include "cutover/venture-cutover-service.h"
#include "setup/venture-setup-service.h"
#include "documents/venture-document-service.h"
#include "documents/venture-financial-documents.h"
#include "progress/venture-progress-service.h"
#include "portal/venture-portal-service.h"
#include "portal/venture-supplier-portal-service.h"
#include "fields/venture-custom-fields-service.h"
#include "backup/venture-backup-service.h"
#include "report/venture-report-pack-service.h"
#include "sequences/venture-sequence-service.h"
#include "marketing/venture-marketing-service.h"
#include "attribution/venture-attribution-service.h"
#include "referrals/venture-referral-service.h"
#include "core/venture-company-roles.h"
#include "jobs/venture-job-service.h"
#include "periods/venture-period-report.h"

/* Who a token actor belongs to; a confirmation's JSON names its type. */
#include "core/venture-actor-names.h"

/* The confirmation store comes first: the context owns one and names its
 * type in an accessor. */
#include "core/venture-confirmation-store.h"

#include "core/venture-context.h"
#include "core/venture-metrics.h"
#include "web/venture-stall.h"
#include "core/venture-integration.h"
#include "core/venture-process-lease.h"
#include "core/venture-connector.h"
#include "oidc/venture-oidc-service.h"
#include "mail/venture-mail-consumers.h"
#include "core/venture-federation.h"
#include "ledger/venture-posting-rule.h"
#include "ledger/venture-posting-service.h"
#include "pipelines/venture-deal-service.h"
#include "pipelines/venture-pipeline-reports.h"
#include "autojournal/venture-autojournal-service.h"
#include "statements/venture-ledger-balances.h"
#include "core/venture-ticket-relation.h"
#include "core/venture-record-link.h"
#include "core/venture-dashboard.h"
#include "core/venture-factory.h"
#include "core/venture-notify.h"
#include "core/venture-sla.h"
#include "core/venture-write-rule.h"
#include "core/venture-desk.h"
#include "core/venture-webhook.h"
#include "core/venture-business-events.h"
#include "core/venture-routing.h"
#include "core/venture-assignee.h"
#include "core/venture-currency.h"
#include "core/venture-parallel.h"
#include "core/venture-category.h"
#include "core/venture-ticket-tree.h"
#include "core/venture-company-tree.h"
#include "core/venture-deal-contact.h"
#include "core/venture-competitor.h"
#include "core/venture-venture-type-check.h"
#include "billing/venture-billing-service.h"
#include "billing/venture-billing-usage.h"
#include "billing/venture-billing-reports.h"
#include "billing/venture-hosted-billing.h"
#include "projects/venture-project-service.h"
#include "activities/venture-activity-service.h"
#include "activities/venture-activity-reports.h"
#include "core/venture-action.h"
#include "ledger/venture-journal-actions.h"
#include "ledger/venture-holdings.h"
#include "recurring/venture-recurring-service.h"

/* Auth comes before the AI service, which names VentureAuthPrincipal in its
 * signatures, and before the web server, which uses both. */
#include "web/venture-auth.h"
#include "orgaccess/venture-access-policy.h"
/* Comments name VentureAuthPrincipal: who may read, write and mention. */
#include "core/venture-comment.h"
/* Profile pictures name VentureContext, VentureActor and VentureActorNames. */
#include "core/venture-avatar.h"
#include "orgaccess/venture-accountant-role.h"

#include "ai/venture-ai-service.h"
#include "ai/venture-ai-provider-service.h"
#include "sales/venture-sales-service.h"
#include "tenant/venture-tenant-service.h"
#include "tenant/venture-hosted-departure.h"
#include "ai/venture-ai-assist.h"
#include "ai/venture-ai-factory.h"
#include "ai/venture-ai-skills.h"
#include "ai/venture-ai-models.h"
#include "ai/venture-ai-harness.h"

/* --- Forge integration --------------------------------------------------- */

#include "kb/venture-embedding.h"
#include "kb/venture-kb-chunk.h"
#include "kb/venture-kb-service.h"
#include "kb/venture-kb-ingest.h"
#include "kb/venture-kb-crossref.h"
#include "forge/venture-forge-client.h"
#include "forge/venture-forge-credentials.h"
#include "forge/venture-forgejo-client.h"
#include "forge/venture-forge-rules.h"
#include "forge/venture-work-tools.h"
#include "forge/venture-external-runs.h"
#include "forge/venture-work-service.h"
#include "forge/venture-forge-push.h"

#include "web/venture-web-server.h"
#include "web/venture-web-chart.h"
#include "web/venture-web-query-chart.h"
#include "assets/venture-asset-service.h"
#include "budgets/venture-budget-service.h"
#include "equity/venture-equity-service.h"
#include "group/venture-group-service.h"

#include "reconciliation/venture-reconciliation-matcher.h"
#include "reconciliation/venture-reconciliation-service.h"
#include "report/venture-headline-home.h"
#include "dunning/venture-dunning-service.h"
#include "latefees/venture-late-fee-service.h"
#include "backup/venture-backup-schedule-service.h"
#include "leads/venture-lead-routing.h"
#include "tax/venture-sales-tax-service.h"
#include "report/venture-year-end-pack.h"
#include "report/venture-customer-health.h"
#include "calendar/venture-caldav-client.h"
#include "calendar/venture-icalendar.h"
#include "calendar/venture-calendar-sync-service.h"
#include "calendar/venture-booking-service.h"
#include "money-calendar/venture-money-calendar.h"
#include "report/venture-household-yearend.h"
#include "report/venture-household-dashboard.h"
#include "crm-import/venture-crm-import-service.h"
#include "books-import/venture-books-import-service.h"
#include "dedupe/venture-dedupe-service.h"
#include "report/venture-support-rollup.h"
#include "report/venture-report-pack-delivery.h"
#include "orgaccess/venture-totp.h"
#include "orgaccess/venture-qr-svg.h"
#include "orgaccess/venture-mfa-service.h"
#include "report/venture-cash-vs-booked.h"
#include "report/venture-aggregate-report.h"
#include "market/venture-market.h"
#include "production/venture-production.h"
#include "sessions/venture-sessions.h"
#include "goals/venture-goals.h"
#include "marketdata/venture-marketdata.h"
#include "marketdata/venture-marketdata-oracle.h"
#include "marketdata/venture-marketdata-alerts.h"
#include "marketdata/venture-marketdata-browse.h"
#include "marketdata/venture-marketdata-mirror.h"
#include "marketdata/venture-marketdata-accounts.h"
#include "arbitrage/venture-arbitrage.h"
#include "series/venture-series-math.h"
#ifdef VENTURE_HAVE_SQLITE
#include "series/venture-series-store.h"
#include "series/venture-series-accounts.h"
#include "feeds/venture-feed-batch.h"
#include "feeds/venture-data-source-provider.h"
#include "feeds/venture-series-worker.h"
#include "feeds/venture-feeds-service.h"
#endif
/* After the series store: the engine's scan API names its handle. */
#include "arbitrage/venture-arbitrage-math.h"
#include "arbitrage/venture-arbitrage-engine.h"
#include "arbitrage/venture-arbitrage-books.h"
#include "arbitrage/venture-arbitrage-crafting.h"
#include "forms/venture-forms.h"
#include "planner/venture-planner.h"
#include "planner/venture-calendar-view.h"
#include "planner/venture-planner-roadmap.h"
/* After the context: a preview kind's builder is handed one. */
#include "mail/venture-mail-preview.h"
/* After the context and the mail records: a design renders a mail_template. */
#include "emaildesign/venture-email-design.h"
/* After the marketing service, the integrations and the mail sync: the
 * provider feed, DSNs, domain check, warm-up and per-send report. */
#include "marketing/venture-deliverability.h"
/* Audiences and journeys: tags, segments, preferences, A/B, local time,
 * resends, branches and triggers (docs/journeys.org). */
#include "core/venture-tags.h"
#include "marketing/venture-marketing-audiences.h"
#include "sequences/venture-sequence-journeys.h"
/* Sales: AI lead score proposals, token mailbox sign-in and replying from
 * the timeline (docs/leads.org, docs/mail.org). */
#include "leads/venture-lead-ai-score.h"
#include "mail/venture-mail-oauth.h"
#include "mail/venture-mail-reply.h"
/* Phone and text: the provider interface, numbers, the service and the
 * text channel for campaigns (docs/telephony.org). */
#include "telephony/venture-phone.h"
#include "telephony/venture-telephony-connector.h"
#include "telephony/venture-telephony-service.h"
#include "marketing/venture-marketing-text.h"
/* One inbox: the channel interface and the conversation service
 * (docs/inbox.org). */
#include "inbox/venture-inbox-source.h"
#include "inbox/venture-inbox-service.h"
/* AI on inbound and outbound messages (docs/ai-messages.org). */
#include "aimessages/venture-ai-messages.h"
/* One settings API for the workflow settings (docs/settings.org). */
#include "settings/venture-settings.h"

#endif /* VENTURE_SERVER_BUILD */

#undef VENTURE_INSIDE

#endif /* VENTURE_H */
