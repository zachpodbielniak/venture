# Makefile - VENTURE
#
# VENTURE is an ERP/CRM hybrid for running a portfolio of business ventures:
# books, Etsy shops, blogs, newsletters and whatever comes next. It tracks
# ventures and their performance, inventory, contacts and deals, expenses,
# tax write-offs and P&L across multiple entities (businesses and personal),
# with AI as a first-class participant and scheduled automations driven by
# podomation.
#
# Usage:
#   make                   Build everything (libs, both binaries, plugins)
#   make venture           Build the server binary only
#   make venturectl        Build the CLI binary only (no server deps needed)
#   make lib               Build libventure.a and libventure-core.a
#   make shared            Build libventure.so (for GIR / embedding)
#   make plugins           Build the example native plugins
#   make pod-modules       Build the VENTURE podomation modules
#   make test              Build and run the GTest suite
#   make install           Install to PREFIX
#   make clean             Remove this build type's artifacts
#   make clean-all         Remove every build artifact
#
# Common options:
#   make DEBUG=1           Debug build (build/debug, -g3 -O0)
#   make ASAN=1 UBSAN=1    Sanitizers
#   make POSTGRES=0        Build without the PostgreSQL backend
#   make V=1               Verbose command echo
#
# See `make help` for the full list.

# `make -j clean all` updates every goal at once. clean's rm -rf then races
# the generators that redirect into that same directory, and the shell fails
# with "No such file or directory" on venture-assets.h and the other
# generated headers. A clean goal paired with anything else finishes in its
# own sub-make before the rest starts; the sub-make's command line has no
# clean goal, so this block does not apply again and the build keeps -j.
# Clean goals run first whichever order they were named in, matching the
# vendored libraries. `@:` is a recipe on purpose: an empty one makes make
# print "Nothing to be done" after the sub-make has already built everything.
ifneq ($(filter clean clean-all clean-deps,$(MAKECMDGOALS)),)
ifneq ($(filter-out clean clean-all clean-deps,$(MAKECMDGOALS)),)
.PHONY: $(MAKECMDGOALS) __serialize
$(MAKECMDGOALS): __serialize
	@:
__serialize:
	$(MAKE) --no-print-directory $(filter clean clean-all clean-deps,$(MAKECMDGOALS))
	$(MAKE) --no-print-directory $(filter-out clean clean-all clean-deps,$(MAKECMDGOALS))
__MIXED := 1
endif
endif

ifndef __MIXED

.DEFAULT_GOAL := all

.PHONY: all lib shared binaries plugins pod-modules deps test check-deps help

include config.mk

# Targets that must work without any dependency present.
SKIP_DEP_CHECK_TARGETS := install-deps list-deps help check-deps show-config \
                          clean clean-all clean-deps
ifeq ($(filter $(SKIP_DEP_CHECK_TARGETS),$(MAKECMDGOALS)),)
$(foreach dep,$(DEPS_CORE),$(call check_dep,$(dep)))
endif

# ---------------------------------------------------------------------------
# Source discovery
# ---------------------------------------------------------------------------
#
# CORE_SRCS is the subset that has no database, server, AI or automation
# dependency. It is compiled twice: once with CFLAGS_CORE into
# libventure-core.a (for venturectl) and once with CFLAGS into libventure.a
# (for the server). The duplication is deliberate -- it is what lets either
# binary be built in isolation.

CORE_SRCS := \
	src/ledger/venture-journal.c \
	src/venture-version.c \
	src/venture-enums.c \
	src/venture-error.c \
	$(wildcard src/boxed/*.c) \
	$(wildcard src/interfaces/*.c) \
	$(wildcard src/model/*.c) \
	src/receivables/venture-receivable-records.c \
	src/receivables/venture-invoice-state-machine.c \
	src/periods/venture-period-records.c \
	$(wildcard src/config/*.c) \
	$(wildcard src/util/*.c) \
	$(wildcard src/mcp/*.c)

CORE_SRCS += src/orgaccess/venture-access-records.c
CORE_SRCS += src/billing/venture-billing-records.c
CORE_SRCS += src/projects/venture-project-records.c
CORE_SRCS += src/leads/venture-lead-records.c
CORE_SRCS += src/tenant/venture-tenant-records.c
CORE_SRCS += src/sales/venture-sales-records.c
CORE_SRCS += src/activities/venture-activity-records.c
CORE_SRCS += src/payables/venture-payable-records.c
CORE_SRCS += src/close/venture-close-records.c
CORE_SRCS += src/tax/venture-tax-records.c
CORE_SRCS += src/capture/venture-capture-records.c
CORE_SRCS += src/claims/venture-claim-records.c
CORE_SRCS += src/payroll/venture-payroll-records.c
CORE_SRCS += src/banking/venture-bank-records.c
CORE_SRCS += src/bankfeed/venture-bankfeed-records.c
CORE_SRCS += src/cutover/venture-cutover-records.c
CORE_SRCS += src/setup/venture-setup-records.c
CORE_SRCS += src/progress/venture-progress-records.c
CORE_SRCS += src/portal/venture-portal-records.c
CORE_SRCS += src/portal/venture-supplier-portal-records.c
CORE_SRCS += src/fields/venture-custom-fields-records.c
CORE_SRCS += src/backup/venture-backup-records.c
CORE_SRCS += src/orgaccess/venture-accounting-approval-records.c
CORE_SRCS += src/report/venture-report-records.c
CORE_SRCS += src/budgets/venture-budget-records.c
CORE_SRCS += src/equity/venture-equity-records.c
CORE_SRCS += src/group/venture-group-records.c

# Server-only subsystems.
SERVER_ONLY_SRCS := \
	$(filter-out src/ledger/venture-journal.c,$(wildcard src/ledger/*.c)) \
	src/receivables/venture-settlement-service.c \
	src/receivables/venture-receivable-reports.c \
	src/receivables/venture-payment-plan.c \
	$(wildcard src/core/*.c) \
	$(wildcard src/db/*.c) \
	$(filter-out src/report/venture-report-records.c,$(wildcard src/report/*.c)) \
	$(wildcard src/ai/*.c) \
	$(wildcard src/automation/*.c) \
	$(wildcard src/plugin/*.c) \
	$(wildcard src/formula/*.c) \
	$(wildcard src/web/*.c) \
	$(wildcard src/forge/*.c) \
	$(wildcard src/kb/*.c)

SERVER_ONLY_SRCS += src/banking/venture-bank-match-service.c
SERVER_ONLY_SRCS += $(filter-out src/bankfeed/venture-bankfeed-records.c,$(wildcard src/bankfeed/*.c))
CORE_SRCS += src/commerce/venture-commerce-records.c
SERVER_ONLY_SRCS += $(filter-out src/commerce/venture-commerce-records.c,$(wildcard src/commerce/*.c))

SERVER_ONLY_SRCS += $(filter-out src/periods/venture-period-records.c,$(wildcard src/periods/*.c))

SERVER_ONLY_SRCS += $(wildcard src/reconciliation/*.c)
CORE_SRCS += src/stripe/venture-stripe-records.c
SERVER_ONLY_SRCS += $(filter-out src/stripe/venture-stripe-records.c,$(wildcard src/stripe/*.c))
CORE_SRCS += src/assets/venture-asset-records.c
SERVER_ONLY_SRCS += $(filter-out src/assets/venture-asset-records.c,$(wildcard src/assets/*.c))
SERVER_ONLY_SRCS += $(filter-out src/orgaccess/venture-access-records.c src/orgaccess/venture-accounting-approval-records.c,$(wildcard src/orgaccess/*.c))
SERVER_ONLY_SRCS += $(filter-out src/billing/venture-billing-records.c,$(wildcard src/billing/*.c))
SERVER_ONLY_SRCS += $(filter-out src/projects/venture-project-records.c,$(wildcard src/projects/*.c))
CORE_SRCS += src/mail/venture-mail-records.c src/mail/venture-mail-sync-records.c
SERVER_ONLY_SRCS += $(filter-out src/mail/venture-mail-records.c src/mail/venture-mail-sync-records.c,$(wildcard src/mail/*.c))
CORE_SRCS += src/quotes/venture-quote-records.c
SERVER_ONLY_SRCS += $(filter-out src/quotes/venture-quote-records.c,$(wildcard src/quotes/*.c))
CORE_SRCS += src/goods/venture-goods-records.c
SERVER_ONLY_SRCS += $(filter-out src/goods/venture-goods-records.c,$(wildcard src/goods/*.c))
SERVER_ONLY_SRCS += src/leads/venture-lead-service.c src/leads/venture-lead-reports.c
SERVER_ONLY_SRCS += $(filter-out src/tenant/venture-tenant-records.c,$(wildcard src/tenant/*.c))
SERVER_ONLY_SRCS += $(filter-out src/sales/venture-sales-records.c,$(wildcard src/sales/*.c))
SERVER_ONLY_SRCS += $(filter-out src/activities/venture-activity-records.c,$(wildcard src/activities/*.c))
SERVER_ONLY_SRCS += src/payables/venture-payables-service.c src/payables/venture-payable-reports.c
SERVER_ONLY_SRCS += $(filter-out src/close/venture-close-records.c,$(wildcard src/close/*.c))
SERVER_ONLY_SRCS += src/tax/venture-tax-filing-adapter.c src/tax/venture-tax-filing-service.c
SERVER_ONLY_SRCS += src/capture/venture-capture-service.c
CORE_SRCS += src/ocr/venture-ocr-records.c
SERVER_ONLY_SRCS += $(filter-out src/ocr/venture-ocr-records.c,$(wildcard src/ocr/*.c))
SERVER_ONLY_SRCS += src/claims/venture-claims-service.c
SERVER_ONLY_SRCS += src/payroll/venture-payroll-service.c
SERVER_ONLY_SRCS += src/accounting/venture-accounting-home.c

CORE_SRCS += src/pipelines/venture-pipeline-records.c
SERVER_ONLY_SRCS += $(filter-out src/pipelines/venture-pipeline-records.c,$(wildcard src/pipelines/*.c))
CORE_SRCS += src/sequences/venture-sequence-records.c
SERVER_ONLY_SRCS += $(filter-out src/sequences/venture-sequence-records.c,$(wildcard src/sequences/*.c))
CORE_SRCS += src/attribution/venture-attribution-records.c
SERVER_ONLY_SRCS += $(filter-out src/attribution/venture-attribution-records.c,$(wildcard src/attribution/*.c))
CORE_SRCS += src/marketing/venture-marketing-records.c
CORE_SRCS += src/referrals/venture-referral-records.c
SERVER_ONLY_SRCS += $(filter-out src/referrals/venture-referral-records.c,$(wildcard src/referrals/*.c))
CORE_SRCS += src/jobs/venture-job-records.c
SERVER_ONLY_SRCS += $(filter-out src/jobs/venture-job-records.c,$(wildcard src/jobs/*.c))
SERVER_ONLY_SRCS += $(filter-out src/marketing/venture-marketing-records.c,$(wildcard src/marketing/*.c))
CORE_SRCS += src/autojournal/venture-posting-profile.c
CORE_SRCS += src/recurring/venture-recurring-records.c
SERVER_ONLY_SRCS += $(filter-out src/autojournal/venture-posting-profile.c,$(wildcard src/autojournal/*.c))
SERVER_ONLY_SRCS += $(filter-out src/recurring/venture-recurring-records.c,$(wildcard src/recurring/*.c))
CORE_SRCS += src/dunning/venture-dunning-records.c
CORE_SRCS += src/latefees/venture-late-fee-records.c
SERVER_ONLY_SRCS += $(filter-out src/dunning/venture-dunning-records.c,$(wildcard src/dunning/*.c))
SERVER_ONLY_SRCS += $(filter-out src/latefees/venture-late-fee-records.c,$(wildcard src/latefees/*.c))
CORE_SRCS += src/tax/venture-sales-tax-records.c
SERVER_ONLY_SRCS += src/tax/venture-sales-tax-service.c
CORE_SRCS += src/dedupe/venture-dedupe-records.c
SERVER_ONLY_SRCS += $(filter-out src/dedupe/venture-dedupe-records.c,$(wildcard src/dedupe/*.c))
CORE_SRCS += src/market/venture-market-records.c
SERVER_ONLY_SRCS += $(filter-out src/market/venture-market-records.c,$(wildcard src/market/*.c))
CORE_SRCS += src/production/venture-production-records.c
SERVER_ONLY_SRCS += $(filter-out src/production/venture-production-records.c,$(wildcard src/production/*.c))
CORE_SRCS += src/sessions/venture-sessions-records.c
SERVER_ONLY_SRCS += $(filter-out src/sessions/venture-sessions-records.c,$(wildcard src/sessions/*.c))
CORE_SRCS += src/goals/venture-goals-records.c
SERVER_ONLY_SRCS += $(filter-out src/goals/venture-goals-records.c,$(wildcard src/goals/*.c))
# The series store is SQLite by design (one file per data source, outside
# the main database), so a SQLITE=0 build leaves it out; its arithmetic
# needs no database and is always built.
SERVER_ONLY_SRCS += src/series/venture-series-math.c
ifeq ($(SQLITE),1)
SERVER_ONLY_SRCS += src/series/venture-series-store.c
SERVER_ONLY_SRCS += src/series/venture-series-accounts.c
endif
# Market data feeds: the records are core (venturectl describes them);
# the providers, the worker thread and the service write into a series
# store, so they come and go with SQLite like the store does.
CORE_SRCS += src/feeds/venture-feeds-records.c
ifeq ($(SQLITE),1)
SERVER_ONLY_SRCS += $(filter-out src/feeds/venture-feeds-records.c,$(wildcard src/feeds/*.c))
endif
# Market data records and the price oracle. The oracle is built with or
# without SQLite: without a series store it answers from price
# observations only, so the module and its records still work.
CORE_SRCS += src/marketdata/venture-marketdata-records.c
SERVER_ONLY_SRCS += $(filter-out src/marketdata/venture-marketdata-records.c,$(wildcard src/marketdata/*.c))
# Arbitrage trades and their legs: the records are core (venturectl
# describes them); the rules, posting, actions and report are the server's.
CORE_SRCS += src/arbitrage/venture-arbitrage-records.c
SERVER_ONLY_SRCS += $(filter-out src/arbitrage/venture-arbitrage-records.c,$(wildcard src/arbitrage/*.c))
CORE_SRCS += src/forms/venture-forms-records.c
SERVER_ONLY_SRCS += $(filter-out src/forms/venture-forms-records.c,$(wildcard src/forms/*.c))
# Events and the unified calendar: the records are core (venturectl
# describes them); the rules, the sources and the calendar are the server's.
CORE_SRCS += src/planner/venture-planner-records.c
SERVER_ONLY_SRCS += $(filter-out src/planner/venture-planner-records.c,$(wildcard src/planner/*.c))

PUBLIC_HDRS_AUTOJOURNAL := $(wildcard src/autojournal/*.h)
SERVER_ONLY_SRCS += $(wildcard src/statements/*.c)
SERVER_ONLY_SRCS += src/cutover/venture-cutover-service.c
SERVER_ONLY_SRCS += src/setup/venture-setup-service.c
SERVER_ONLY_SRCS += src/documents/venture-document-service.c
SERVER_ONLY_SRCS += src/documents/venture-financial-documents.c
SERVER_ONLY_SRCS += src/progress/venture-progress-service.c
SERVER_ONLY_SRCS += src/portal/venture-portal-service.c
SERVER_ONLY_SRCS += src/portal/venture-supplier-portal-service.c
SERVER_ONLY_SRCS += src/fields/venture-custom-fields-service.c
SERVER_ONLY_SRCS += src/backup/venture-backup-service.c
SERVER_ONLY_SRCS += src/backup/venture-backup-schedule-service.c
SERVER_ONLY_SRCS += $(filter-out src/budgets/venture-budget-records.c,$(wildcard src/budgets/*.c))
SERVER_ONLY_SRCS += $(filter-out src/equity/venture-equity-records.c,$(wildcard src/equity/*.c))
SERVER_ONLY_SRCS += $(filter-out src/group/venture-group-records.c,$(wildcard src/group/*.c))
CORE_SRCS += src/report/venture-headline-records.c
CORE_SRCS += src/calendar/venture-calendar-records.c
SERVER_ONLY_SRCS += $(filter-out src/calendar/venture-calendar-records.c,$(wildcard src/calendar/*.c))
SERVER_ONLY_SRCS := $(filter-out src/report/venture-headline-records.c,$(SERVER_ONLY_SRCS))
CORE_SRCS += src/leads/venture-lead-routing-records.c
SERVER_ONLY_SRCS += src/leads/venture-lead-routing.c
CORE_SRCS += src/leads/venture-lead-ai-score-records.c
SERVER_ONLY_SRCS += src/leads/venture-lead-ai-score.c
SERVER_ONLY_SRCS += $(wildcard src/money-calendar/*.c)
CORE_SRCS += src/crm-import/venture-crm-import-records.c
SERVER_ONLY_SRCS += src/crm-import/venture-crm-import-service.c
CORE_SRCS += src/books-import/venture-books-import-records.c
SERVER_ONLY_SRCS += src/books-import/venture-books-import-service.c
SERVER_ONLY_SRCS += src/books-import/venture-books-import-quickbooks.c
# The documentation site generator is core: venturectl renders the site.
CORE_SRCS += src/docs/venture-org-html.c src/docs/venture-docs-site.c
CORE_SRCS += src/orgaccess/venture-mfa-records.c
SERVER_ONLY_SRCS := $(filter-out src/orgaccess/venture-mfa-records.c,$(SERVER_ONLY_SRCS))

CORE_SRCS += src/oidc/venture-oidc-records.c
CORE_SRCS += src/ai/venture-ai-organization-records.c
SERVER_ONLY_SRCS := $(filter-out src/ai/venture-ai-organization-records.c,$(SERVER_ONLY_SRCS))
SERVER_ONLY_SRCS += $(filter-out src/oidc/venture-oidc-records.c,$(wildcard src/oidc/*.c))
SERVER_ONLY_SRCS += $(wildcard src/printing/*.c)
CORE_SRCS += src/emaildesign/venture-email-design-records.c
SERVER_ONLY_SRCS += $(filter-out src/emaildesign/venture-email-design-records.c,$(wildcard src/emaildesign/*.c))
CORE_SRCS += src/telephony/venture-telephony-records.c
SERVER_ONLY_SRCS += $(filter-out src/telephony/venture-telephony-records.c,$(wildcard src/telephony/*.c))
CORE_SRCS += src/inbox/venture-inbox-records.c
SERVER_ONLY_SRCS += $(filter-out src/inbox/venture-inbox-records.c,$(wildcard src/inbox/*.c))
CORE_SRCS += src/aimessages/venture-ai-messages-records.c
SERVER_ONLY_SRCS += $(filter-out src/aimessages/venture-ai-messages-records.c,$(wildcard src/aimessages/*.c))
SERVER_ONLY_SRCS += $(wildcard src/settings/*.c)
# The LQL record source and functions (docs/lql.org): server only, since
# they read through the database's access policy and link liblql.
SERVER_ONLY_SRCS += $(wildcard src/lql/*.c)
SERVER_SRCS := $(CORE_SRCS) $(SERVER_ONLY_SRCS)

CLI_SRCS := $(wildcard src/cli/*.c)
MAIN_SRC := src/main.c

# Public headers: installed, and fed to the GIR scanner.
PUBLIC_HDRS := \
	$(PUBLIC_HDRS_AUTOJOURNAL) \
	$(filter-out %-private.h,$(wildcard src/ledger/*.h)) \
	src/venture.h \
	src/venture-types.h \
	src/venture-enums.h \
	src/venture-error.h \
	src/venture-version.h \
	$(wildcard src/boxed/*.h) \
	$(wildcard src/interfaces/*.h) \
	$(wildcard src/model/*.h) \
	$(filter-out %-private.h,$(wildcard src/receivables/*.h)) \
	$(wildcard src/stripe/*.h) \
	$(wildcard src/periods/*.h) \
	$(filter-out %-print-style.h,$(wildcard src/quotes/*.h)) \
	$(wildcard src/config/*.h) \
	$(filter-out %-private.h,$(wildcard src/core/*.h)) \
	$(filter-out %-private.h,$(wildcard src/db/*.h)) \
	$(wildcard src/report/*.h) \
	$(filter-out src/ai/venture-ai-fetch-private.h,$(wildcard src/ai/*.h)) \
	$(wildcard src/automation/*.h) \
	$(wildcard src/plugin/*.h) \
	$(wildcard src/web/*.h) \
	$(filter-out %-private.h,$(wildcard src/forge/*.h)) \
	$(wildcard src/kb/*.h) \
	$(wildcard src/util/*.h) \
	$(wildcard src/mcp/*.h)

PUBLIC_HDRS += $(filter-out %-private.h,$(wildcard src/reconciliation/*.h))
PUBLIC_HDRS += $(wildcard src/assets/*.h)
PUBLIC_HDRS += $(wildcard src/orgaccess/*.h)
PUBLIC_HDRS += $(filter-out %-private.h,$(wildcard src/tenant/*.h))
PUBLIC_HDRS += $(wildcard src/billing/*.h)
PUBLIC_HDRS += $(wildcard src/projects/*.h)
PUBLIC_HDRS += $(wildcard src/mail/*.h)

PUBLIC_HDRS += $(wildcard src/payables/*.h)
PUBLIC_HDRS += $(filter-out %-private.h src/goods/venture-stock-engine.h,$(wildcard src/goods/*.h))
PUBLIC_HDRS += $(wildcard src/close/*.h)
PUBLIC_HDRS += $(wildcard src/tax/*.h)
PUBLIC_HDRS += $(wildcard src/capture/*.h)
PUBLIC_HDRS += $(wildcard src/claims/*.h)
PUBLIC_HDRS += $(wildcard src/payroll/*.h)
PUBLIC_HDRS += $(wildcard src/accounting/*.h)
PUBLIC_HDRS += $(wildcard src/banking/*.h)
PUBLIC_HDRS += $(wildcard src/bankfeed/*.h)
PUBLIC_HDRS += $(wildcard src/commerce/*.h)
PUBLIC_HDRS += $(filter-out %-private.h,$(wildcard src/pipelines/*.h))
PUBLIC_HDRS += $(filter-out %-private.h,$(wildcard src/sales/*.h))
PUBLIC_HDRS += $(filter-out %-private.h,$(wildcard src/sequences/*.h))
PUBLIC_HDRS += $(wildcard src/marketing/*.h)
PUBLIC_HDRS += $(wildcard src/attribution/*.h)
PUBLIC_HDRS += $(wildcard src/referrals/*.h)
PUBLIC_HDRS += $(wildcard src/jobs/*.h)
PUBLIC_HDRS += $(filter-out %-private.h,$(wildcard src/statements/*.h))
PUBLIC_HDRS += $(wildcard src/cutover/*.h)
PUBLIC_HDRS += $(wildcard src/setup/*.h)
PUBLIC_HDRS += $(wildcard src/documents/*.h)
PUBLIC_HDRS += $(wildcard src/printing/*.h)
PUBLIC_HDRS += $(wildcard src/recurring/*.h)
PUBLIC_HDRS += $(wildcard src/progress/*.h)
PUBLIC_HDRS += $(wildcard src/portal/*.h)
PUBLIC_HDRS += $(wildcard src/fields/*.h)
PUBLIC_HDRS += $(wildcard src/dunning/*.h)
PUBLIC_HDRS += $(filter-out %-private.h,$(wildcard src/latefees/*.h))
PUBLIC_HDRS += $(filter-out %-private.h,$(wildcard src/backup/*.h))
PUBLIC_HDRS += $(wildcard src/budgets/*.h)
PUBLIC_HDRS += $(wildcard src/equity/*.h)
PUBLIC_HDRS += $(wildcard src/group/*.h)
PUBLIC_HDRS += $(wildcard src/money-calendar/*.h)
PUBLIC_HDRS += $(wildcard src/crm-import/*.h)
PUBLIC_HDRS += $(wildcard src/books-import/*.h)
PUBLIC_HDRS += $(wildcard src/dedupe/*.h)
PUBLIC_HDRS += $(wildcard src/market/*.h)
PUBLIC_HDRS += $(wildcard src/production/*.h)
PUBLIC_HDRS += $(wildcard src/sessions/*.h)
PUBLIC_HDRS += $(wildcard src/goals/*.h)
PUBLIC_HDRS += src/series/venture-series-math.h
PUBLIC_HDRS += src/feeds/venture-feeds-records.h
PUBLIC_HDRS += $(filter-out %-private.h,$(wildcard src/marketdata/*.h))
PUBLIC_HDRS += $(filter-out %-private.h,$(wildcard src/arbitrage/*.h))
ifeq ($(SQLITE),1)
PUBLIC_HDRS += src/series/venture-series-store.h
PUBLIC_HDRS += src/series/venture-series-accounts.h
PUBLIC_HDRS += $(filter-out src/feeds/venture-feeds-records.h %-private.h,$(wildcard src/feeds/*.h))
endif
PUBLIC_HDRS += $(wildcard src/forms/*.h)
PUBLIC_HDRS += $(wildcard src/planner/*.h)
PUBLIC_HDRS += $(wildcard src/docs/*.h)

# Private implementation fragments are included by their owning C source;
# they are neither installable headers nor introspection declarations.
PUBLIC_HDRS += $(wildcard src/oidc/*.h)
# venture.h includes these modules' record headers, so an installed
# <venture/venture.h> -- what a crispy plugin compiles against -- needs them.
PUBLIC_HDRS += $(wildcard src/ocr/*.h)
PUBLIC_HDRS += $(filter-out %-private.h,$(wildcard src/leads/*.h))
PUBLIC_HDRS += $(wildcard src/activities/*.h)
PUBLIC_HDRS += $(wildcard src/calendar/*.h)
PUBLIC_HDRS += $(wildcard src/emaildesign/*.h)
PUBLIC_HDRS += $(wildcard src/telephony/*.h)
PUBLIC_HDRS += $(wildcard src/inbox/*.h)
PUBLIC_HDRS += $(wildcard src/aimessages/*.h)
PUBLIC_HDRS += $(wildcard src/settings/*.h)
PUBLIC_HDRS := $(filter-out %-private.h,$(PUBLIC_HDRS))

TEST_SRCS := $(wildcard tests/test-*.c)

# ---------------------------------------------------------------------------
# Object lists
# ---------------------------------------------------------------------------

CORE_OBJS := $(patsubst src/%.c,$(OBJDIR)/core/%.o,$(CORE_SRCS))
SERVER_OBJS := $(patsubst src/%.c,$(OBJDIR)/server/%.o,$(SERVER_SRCS))
# The Tallow kernels: one generated object in both archives (rules.mk).
# Its prerequisites are added after rules.mk, so the order-only lines
# there that cover CORE_OBJS do not make it wait on itself.
KERNELS_OBJ := $(OBJDIR)/kernels/vk-kernels.o
KERNELS_HOST_OBJ := $(OBJDIR)/kernels/vk-host.o
CLI_OBJS := $(patsubst src/%.c,$(OBJDIR)/core/%.o,$(CLI_SRCS))
MAIN_OBJ := $(OBJDIR)/server/main.o
TEST_OBJS := $(patsubst tests/%.c,$(OBJDIR)/tests/%.o,$(TEST_SRCS))
TEST_BINS := $(patsubst tests/%.c,$(OUTDIR)/tests/%,$(TEST_SRCS))

# The settlement test drives the real CLI and its MCP tool against HTTP.
$(OUTDIR)/tests/test-cli-session: | $(OUTDIR)/venturectl $(OUTDIR)/venture
$(OUTDIR)/tests/test-stripe: | $(OUTDIR)/venturectl
$(OUTDIR)/tests/test-receivables: | $(OUTDIR)/venturectl
$(OUTDIR)/tests/test-assets: | $(OUTDIR)/venturectl
$(OUTDIR)/tests/test-auth: | $(OUTDIR)/venturectl
$(OUTDIR)/tests/test-billing-surfaces: | $(OUTDIR)/venturectl
$(OUTDIR)/tests/test-quotes: | $(OUTDIR)/venturectl
$(OUTDIR)/tests/test-leads: | $(OUTDIR)/venturectl
$(OUTDIR)/tests/test-payables: | $(OUTDIR)/venturectl
$(OUTDIR)/tests/test-close: | $(OUTDIR)/venturectl
$(OUTDIR)/tests/test-capture: | $(OUTDIR)/venturectl
$(OUTDIR)/tests/test-claims: | $(OUTDIR)/venturectl
$(OUTDIR)/tests/test-payroll: | $(OUTDIR)/venturectl
$(OUTDIR)/tests/test-accounting: | $(OUTDIR)/venturectl
$(OUTDIR)/tests/test-banking: | $(OUTDIR)/venturectl
$(OUTDIR)/tests/test-sequences: | $(OUTDIR)/venturectl
$(OUTDIR)/tests/test-recurring: | $(OUTDIR)/venturectl
$(OUTDIR)/tests/test-dunning: | $(OUTDIR)/venturectl
$(OUTDIR)/tests/test-late-fees: | $(OUTDIR)/venturectl
$(OUTDIR)/tests/test-sales-tax: | $(OUTDIR)/venturectl
$(OUTDIR)/tests/test-backup-schedule: | $(OUTDIR)/venturectl
$(OUTDIR)/tests/test-customer-health: | $(OUTDIR)/venturectl
$(OUTDIR)/tests/test-money-calendar: | $(OUTDIR)/venturectl
$(OUTDIR)/tests/test-planner: | $(OUTDIR)/venturectl
$(OUTDIR)/tests/test-deal-lines: | $(OUTDIR)/venturectl
$(OUTDIR)/tests/test-sequence-tracking: | $(OUTDIR)/venturectl
$(OUTDIR)/tests/test-dedupe: | $(OUTDIR)/venturectl
# The docs test drives `venturectl docs build` and the quickstart against
# a real server: both binaries, and the docs it renders are the real ones.
$(OUTDIR)/tests/test-docs: | $(OUTDIR)/venturectl $(OUTDIR)/venture
$(OUTDIR)/tests/test-mfa: | $(OUTDIR)/venturectl
# The trading verbs are driven as a person drives them: the real binary.
$(OUTDIR)/tests/test-trading-cli: | $(OUTDIR)/venturectl
# So are the comment verbs on a ticket.
$(OUTDIR)/tests/test-cli-comments: | $(OUTDIR)/venturectl
$(OUTDIR)/tests/test-cli-arguments: | $(OUTDIR)/venturectl
# The Blizzard test loads the optional plugin by path; it is built first so
# `make test-one T=test-plugin-blizzard` does not skip itself on a fresh tree.
$(OUTDIR)/tests/test-plugin-blizzard: | $(OUTDIR)/plugins-optional/blizzard-auctions.so

# ---------------------------------------------------------------------------
# Plugin and module discovery
# ---------------------------------------------------------------------------

#
# One subdirectory of plugins/ becomes one .so -- except three:
#
#   - plugins/scripts/ holds crispy sources. Those are deliberately never
#     built: the server compiles them on demand, and building them here
#     would both defeat the demonstration and link several independent
#     `venture_plugin_register` definitions into one object.
#   - plugins/exec/ holds exec plugins -- programs and their manifests --
#     with no C to compile at all.
#   - plugins/blizzard-auctions/ is a native plugin that must not land in
#     $(OUTDIR)/plugins, because VENTURE_PLUGIN_PATH loads everything there
#     into every test fixture. It is built into $(OUTDIR)/plugins-optional/
#     by its own rule (PLUGIN_OPTIONAL_DIRS below); an operator enables it
#     by naming that directory in plugins.paths, and the test that drives
#     it loads the .so by path.
PLUGIN_OPTIONAL_DIRS := plugins/blizzard-auctions
PLUGIN_EXCLUDED_DIRS := plugins/scripts plugins/exec plugins/tallow $(PLUGIN_OPTIONAL_DIRS)
PLUGIN_DIRS := $(filter-out $(PLUGIN_EXCLUDED_DIRS), \
                 $(patsubst %/,%,$(sort $(dir $(wildcard plugins/*/)))))
PLUGIN_SOS := $(patsubst plugins/%,$(OUTDIR)/plugins/%.so,$(PLUGIN_DIRS))
PLUGIN_OPTIONAL_SOS := $(patsubst plugins/%,$(OUTDIR)/plugins-optional/%.so,$(PLUGIN_OPTIONAL_DIRS))
$(OUTDIR)/plugins-optional/blizzard-auctions.so: $(wildcard plugins/blizzard-auctions/*.h)

#
# Only directories. `wildcard modules/*` also matches modules/README.org,
# and make would then dutifully try to build libpod-module-README.org.so.
POD_MODULE_DIRS := $(patsubst %/,%,$(sort $(dir $(wildcard modules/*/))))
POD_MODULE_SOS := $(patsubst modules/%,$(OUTDIR)/pod-modules/libpod-module-%.so,$(POD_MODULE_DIRS))

include rules.mk

# ---------------------------------------------------------------------------
# Top-level targets
# ---------------------------------------------------------------------------

all: binaries
ifeq ($(BUILD_PLUGINS),1)
all: plugins
endif
ifeq ($(BUILD_POD_MODULES),1)
all: pod-modules
endif
ifeq ($(BUILD_GIR),1)
all: gir
endif

# Build every vendored dependency. Not a prerequisite of `all` directly --
# the archives themselves are prerequisites of the link rules, and each has
# a dep-* rule in rules.mk -- but useful to run on its own.
deps: $(YAML_GLIB_LIB) $(HTMX_GLIB_LIB) $(AI_GLIB_LIB) $(CRISPY_LIB) \
      $(PODOMATION_LIB) $(ORM_GLIB_LIB)

binaries: venture venturectl

lib: $(OUTDIR)/$(LIB_STATIC) $(OUTDIR)/$(LIB_CORE_STATIC) \
     $(OUTDIR)/venture-$(API_VERSION).pc

shared: $(OUTDIR)/$(LIB_SHARED_FULL)

# The server. Depends on every vendored archive.
.PHONY: venture
venture: $(OUTDIR)/venture

# The CLI. Deliberately depends on nothing but core + yaml-glib, so this
# target works on a machine that cannot build the server at all.
.PHONY: venturectl
venturectl: $(OUTDIR)/venturectl

.PHONY: gir
gir: $(OUTDIR)/$(GIR_FILE) $(OUTDIR)/$(TYPELIB_FILE)

# Tallow plugins (plugins/tallow/*.tlw) are source: "building" one copies it
# beside the optional native plugins, where nothing loads it by default --
# a test or an operator points a plugin path at it. They run on the
# sandboxed VM (docs/tallow-plugins.org), never compiled.
PLUGIN_TALLOW_SRCS := $(wildcard plugins/tallow/*.tlw)
PLUGIN_TALLOW_OUT := $(patsubst plugins/tallow/%,$(OUTDIR)/plugins-optional/%,$(PLUGIN_TALLOW_SRCS))
$(OUTDIR)/plugins-optional/%.tlw: plugins/tallow/%.tlw | $(OUTDIR)/plugins-optional
	@echo "  CP      $@"
	$(Q)cp $< $@
$(OUTDIR)/tests/test-plugin-tallow: | $(PLUGIN_TALLOW_OUT)

plugins: $(OUTDIR)/$(LIB_STATIC) $(PLUGIN_SOS) $(PLUGIN_OPTIONAL_SOS) $(PLUGIN_TALLOW_OUT)

pod-modules: $(OUTDIR)/$(LIB_STATIC) $(POD_MODULE_SOS)

# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------
#
# Tests run against a throwaway SQLite database in a temp directory, so they
# need no external services. VENTURE_TEST_DB can point them at a PostgreSQL
# instance instead to exercise that dialect.

#
# The plugins are a prerequisite because the suite loads the example plugin
# for real. Without them that test skips itself rather than failing, which
# would quietly stop covering the thing plugins exist for.
#
# TMPDIR is private to the run, and the litter check is what reads it.
#
# g_get_tmp_dir() honours TMPDIR, so every fixture's g_dir_make_tmp() lands
# in a directory belonging to this run alone -- which is what lets the check
# compare before against after exactly. Sharing /tmp would make two worktrees
# building at once report each other's fixtures as this run's litter.
#
# The final rmdir is bare on purpose: it succeeds only if the directory is
# empty, so a run whose fixtures cleaned up leaves nothing, and one that
# somehow did not keeps its evidence where the check just named it.
#
# A failing run keeps everything and is *told where*: a g_assert aborts before
# any teardown, which is deliberate -- those directories are what somebody
# debugging the failure wants -- and moving them under a private TMPDIR would
# otherwise have hidden them.
#
# The suite is one make target per test binary, so `make -jN test` runs N
# binaries at once and a plain `make test` still runs them one by one. Every
# binary is independent: servers listen on port 0 and fixtures come from
# g_dir_make_tmp() under the run's TMPDIR. A test that breaks that rule breaks
# the parallel suite, so do not write one.
#
# test-prep makes the run's TMPDIR and records its path in the results
# directory, because every per-binary recipe is its own shell and must find
# the same one. In it, ready-databases/ holds the migrated databases that the
# binaries copy instead of migrating (tests/venture-test-ready-database.h):
# one directory for each run, so an image never meets a later build.
# Each binary writes pass or fail to its .result file and its
# TAP and stderr to its .log; FORCE reruns every binary on every `make test`
# and overwrites both. A failure does not stop make, so one red binary never
# hides the rest. The `test` recipe then reads the results, prints the log of
# every failure, and only on a green suite runs the litter check. The version
# check and the demo scripts need no server and no binary, so they are results
# like the others and run beside them.
#
# The PostgreSQL tests share one database, and some drop its public schema, so
# when one of the PostgreSQL variables is set they hold a flock while they run
# and never overlap each other. On SQLite there is nothing to share and no lock.
TEST_RESULTS_DIR := $(OUTDIR)/test-results
# name:parts, at most 8. A binary that alone would hold up the end of a
# parallel run is run as that many processes, each with every Nth case; the
# `test` recipe checks that together they ran each case once.
TEST_PARTS := test-arbitrage-scan:2 test-auth:3 test-backup-schedule:3 \
	test-books-import-qbo:2 test-external-books:2 test-headline-metrics:2 \
	test-hosted-billing:2 test-migrations:8 test-query-abandoned:2 \
	test-ready-database:2 test-receivables:2 test-stripe:4
SPLIT_TESTS := $(foreach p,$(TEST_PARTS),$(firstword $(subst :, ,$(p))))
part_count = $(patsubst $(1):%,%,$(filter $(1):%,$(TEST_PARTS)))
part_numbers = $(wordlist 1,$(call part_count,$(1)),1 2 3 4 5 6 7 8)
part_results = $(foreach k,$(call part_numbers,$(1)),$(TEST_RESULTS_DIR)/$(1).part-$(k)-of-$(call part_count,$(1)).result)
TEST_RESULTS := $(foreach t,$(patsubst tests/%.c,%,$(TEST_SRCS)),$(if $(filter $(t),$(SPLIT_TESTS)),$(call part_results,$(t)),$(TEST_RESULTS_DIR)/$(t).result))
TEST_SCRIPTS := demo-foreground demo-clock demo-market demo-accounts check-iso8601-allow
SCRIPT_RESULTS := $(patsubst %,$(TEST_RESULTS_DIR)/%.result,$(TEST_SCRIPTS) check-iso8601-allow-self-test check-versions)
# `env -u G_MESSAGES_DEBUG`: with it set in the caller's shell, every child
# a test spawns prints GLib and libdex debug lines into its stdout, and the
# tests that read venturectl's JSON from that stdout fail (VENTURE #650).
# The suite passes the same with or without it; `make test-one` keeps it,
# because that is the target for watching one binary's debug output.
TEST_ENV := env -u G_MESSAGES_DEBUG \
	VENTURE_PLUGIN_PATH="$(abspath $(OUTDIR)/plugins)" \
	VENTURE_POD_MODULE_PATH="$(abspath $(OUTDIR)/pod-modules)" \
	G_DEBUG=fatal-warnings
ifneq ($(VENTURE_TEST_DB)$(VENTURE_TEST_ACCOUNTING_POSTGRES_URI)$(VENTURE_TEST_MIGRATION_POSTGRES_URI)$(VENTURE_TEST_RESTART_POSTGRES_URI),)
TEST_SERIAL := $(basename $(notdir $(shell grep -lE 'VENTURE_TEST_DB|_POSTGRES_URI' $(TEST_SRCS))))
endif

.PHONY: test-prep FORCE
FORCE:

test-prep:
	@echo "Running test suite ($(BUILD_TYPE))..."
	@mkdir -p $(TEST_RESULTS_DIR)
	@TMPDIR=$$(mktemp -d /tmp/venture-run-XXXXXX); export TMPDIR; \
	mkdir "$$TMPDIR/ready-databases"; \
	echo "$$TMPDIR" > $(TEST_RESULTS_DIR)/tmpdir; \
	bash $(TOOLSDIR)/venture-test-litter.sh snapshot $(OUTDIR)/test-litter

# $(1): the test's name, $(2): the command that runs it
define RUN_TEST
	@TMPDIR=$$(cat $(TEST_RESULTS_DIR)/tmpdir); export TMPDIR; \
	lock=; \
	case " $(TEST_SERIAL) " in *" $(1) "*) lock="flock $(TEST_RESULTS_DIR)/postgres.lock";; esac; \
	if $(TEST_ENV) VENTURE_TEST_READY_DIRECTORY="$$TMPDIR/ready-databases" \
		$$lock $(2) > $(@:.result=.log) 2>&1; then \
		echo "  PASS $(basename $(notdir $@))"; echo pass > $@; \
	else \
		echo "  FAIL $(basename $(notdir $@))"; echo fail > $@; \
	fi
endef

$(TEST_RESULTS_DIR)/%.result: $(OUTDIR)/tests/% plugins test-prep FORCE
	$(call RUN_TEST,$*,$< --tap)

# $(1): the test's name, $(2): the part, $(3): how many parts it has
define TEST_PART_RULE
$(TEST_RESULTS_DIR)/$(1).part-$(2)-of-$(3).result: $(OUTDIR)/tests/$(1) plugins test-prep FORCE
	$$(call RUN_TEST,$(1),bash $(TOOLSDIR)/venture-test-part.sh run $$< $(2) $(3))
endef
$(foreach t,$(SPLIT_TESTS),$(foreach k,$(call part_numbers,$(t)),\
	$(eval $(call TEST_PART_RULE,$(t),$(k),$(call part_count,$(t))))))

$(TEST_RESULTS_DIR)/check-versions.result: $(TOOLSDIR)/check-versions.sh test-prep FORCE
	$(call RUN_TEST,check-versions,bash $<)

$(TEST_RESULTS_DIR)/check-iso8601-allow-self-test.result: tests/check-iso8601-allow.sh test-prep FORCE
	$(call RUN_TEST,check-iso8601-allow,bash $< --self-test)

$(patsubst %,$(TEST_RESULTS_DIR)/%.result,$(TEST_SCRIPTS)): $(TEST_RESULTS_DIR)/%.result: tests/%.sh test-prep FORCE
	$(call RUN_TEST,$*,bash $<)

test: $(TEST_RESULTS) $(SCRIPT_RESULTS)
	@TMPDIR=$$(cat $(TEST_RESULTS_DIR)/tmpdir); export TMPDIR; \
	rm -rf "$$TMPDIR/ready-databases"; \
	total=$$(cat $(TEST_RESULTS) $(SCRIPT_RESULTS) | wc -l); \
	failed=$$(grep -l '^fail$$' $(TEST_RESULTS) $(SCRIPT_RESULTS) || true); \
	echo ""; \
	if [ -n "$$failed" ]; then \
		for r in $$failed; do \
			echo "  --- $$(basename "$$r" .result)"; \
			sed 's/^/      /' "$${r%.result}.log"; \
		done; \
		echo ""; \
		echo "$$(echo "$$failed" | wc -l) of $$total test runs failed"; \
		echo "logs are under $(TEST_RESULTS_DIR)"; \
		echo "fixtures from this run are under $$TMPDIR"; \
		exit 1; \
	fi; \
	$(foreach t,$(SPLIT_TESTS),bash $(TOOLSDIR)/venture-test-part.sh check $(OUTDIR)/tests/$(t) $(patsubst %.result,%.log,$(call part_results,$(t))) || exit 1;) \
	bash $(TOOLSDIR)/venture-test-litter.sh check $(OUTDIR)/test-litter || exit 1; \
	rmdir "$$TMPDIR" 2>/dev/null || true; \
	echo "All $(words $(TEST_SRCS)) test binaries passed"

# ---------------------------------------------------------------------------
# Kernel checks: the Tallow kernels prove and test themselves
# ---------------------------------------------------------------------------
#
# kernels-test    the `test` blocks inside src/kernels/*.tlw
# kernels-fuzz    contracts as tests: inputs drawn from each function's
#                 `requires`, every `ensures` checked, failures shrunk to a
#                 minimal call (KERNELS_SEED makes a run reproducible)
# kernels-verify  `tallow verify` proves the integer kernels' contracts with
#                 an SMT solver (z3 or cvc5); fails without one, so a green
#                 run means the contracts were proved
# kernels-native-check  the kernels are compiled code, never the VM: the
#                 vk_* symbols are defined in both archives and the kernel
#                 object references nothing of libtallow-suet
#
# `make test` runs all four beside the GTest binaries.
KERNELS_SEED ?= 20261115
TALLOW_TOOL := $(TALLOWC) -I $(KERNELS_DIR)

.PHONY: kernels-check kernels-test kernels-fuzz kernels-verify kernels-native-check
kernels-check: kernels-test kernels-fuzz kernels-verify kernels-native-check

kernels-test: $(TALLOWC)
	@echo "  TLWTEST $(KERNELS_DIR)"
	$(Q)for f in $(KERNELS_SRCS); do \
		$(TALLOW_TOOL) test $$f > $(OUTDIR)/kernels-test.log 2>&1 || { cat $(OUTDIR)/kernels-test.log; exit 1; }; \
	done

kernels-fuzz: $(TALLOWC)
	@echo "  FUZZ    $(KERNELS_DIR) (seed $(KERNELS_SEED))"
	$(Q)for f in $(KERNELS_SRCS); do \
		grep -qE '^\s*(requires|ensures|decreases)' $$f || continue; \
		$(TALLOW_TOOL) fuzz --seed $(KERNELS_SEED) $$f > $(OUTDIR)/kernels-fuzz.log 2>&1 || { cat $(OUTDIR)/kernels-fuzz.log; exit 1; }; \
	done

kernels-verify: $(TALLOWC)
	$(Q)if ! command -v z3 >/dev/null 2>&1 && ! command -v cvc5 >/dev/null 2>&1; then \
		echo "  VERIFY  no z3 or cvc5 on PATH (Fedora: z3): the kernel contracts are not proved"; exit 1; \
	fi; \
	echo "  VERIFY  $(KERNELS_DIR)"; \
	for f in $(KERNELS_SRCS); do \
		$(TALLOW_TOOL) verify $$f > $(OUTDIR)/kernels-verify.log 2>&1 || { cat $(OUTDIR)/kernels-verify.log; exit 1; }; \
	done

kernels-native-check: $(OUTDIR)/$(LIB_CORE_STATIC) $(OUTDIR)/$(LIB_STATIC)
	@echo "  NATIVE  vk_* kernels"
	$(Q)for a in $(OUTDIR)/$(LIB_CORE_STATIC) $(OUTDIR)/$(LIB_STATIC); do \
		nm $$a 2>/dev/null | grep -q ' T vk_money_add$$' || { echo "kernels missing from $$a"; exit 1; }; \
	done
	$(Q)if nm -u $(KERNELS_OBJ) | grep -q 'tallow_suet_'; then \
		echo "the kernel object references the suet VM: kernels must be compiled code"; exit 1; \
	fi

test: kernels-check
test: gir-check
test: main-loop-check

# No request handler waits in place (ticket #98): every main loop run under
# src/ is in tools/main-loop-waits.allow with its reason, and the check
# proves on itself that a new one, or a stale entry, fails.
.PHONY: main-loop-check
main-loop-check:
	$(Q)bash $(TOOLSDIR)/check-main-loop-waits.sh --self-test
	$(Q)bash $(TOOLSDIR)/check-main-loop-waits.sh

# Strict database mode (ticket #98, conversion step 4): every main-loop entry
# point that can reach the database runs on a fiber. `make strict-check` runs
# every test binary with VENTURE_DB_STRICT=log, which records each database
# call a main-loop dispatch made on a plain stack (src/db/venture-database.c),
# and tools/db-strict-report.sh resolves and groups them: request routes
# (step 4a) and everything else -- timers and background completions (step
# 4b/4c), which must be none. It is not part of `make test` until step 8 makes
# strict mode the default. A binary's own pass or fail is not judged here;
# `make test` does that.
STRICT_RESULTS_DIR := $(OUTDIR)/strict-results
STRICT_RESULTS := $(patsubst tests/%.c,$(STRICT_RESULTS_DIR)/%.strict,$(TEST_SRCS))

.PHONY: strict-check
$(STRICT_RESULTS_DIR)/%.strict: $(OUTDIR)/tests/% plugins FORCE
	@mkdir -p $(STRICT_RESULTS_DIR)
	@rm -f $@
	@TMPDIR=$$(mktemp -d /tmp/venture-strict-XXXXXX); export TMPDIR; \
	VENTURE_DB_STRICT=log VENTURE_DB_STRICT_LOG="$(abspath $@)" \
	$(TEST_ENV) $< --tap > $(STRICT_RESULTS_DIR)/$*.log 2>&1 || true; \
	touch $@; rm -rf "$$TMPDIR"; \
	echo "  STRICT  $* $$(grep -c '^STRICT' $@ || true)"

strict-check: $(STRICT_RESULTS)
	$(Q)bash $(TOOLSDIR)/db-strict-report.sh $(STRICT_RESULTS_DIR)

# The GIR is not part of `all` unless BUILD_GIR=1, which is why a warning
# in a doc comment used to rot until somebody built introspection by hand.
# `make test` builds it when g-ir-scanner is installed. Without that
# package the check prints a SKIP line and succeeds; `make gir` itself
# still fails, because that target is the request to scan.
.PHONY: gir-check
ifeq ($(shell command -v g-ir-scanner >/dev/null 2>&1 && echo yes),yes)
gir-check: gir
else
gir-check:
	@echo "  SKIP    gir-check: gobject-introspection-devel (g-ir-scanner) not installed"
endif

# Run one test binary verbosely: make test-one T=test-money
.PHONY: test-one
# The shapes of the answers clawtilla's task mirror reads, recorded again
# (tests/fixtures/api-contract/). Only when the change is meant: the test
# fails on any difference, and clawtilla keeps a copy.
contract-fixtures:
	$(MAKE) --no-print-directory $(OUTDIR)/tests/test-auth
	@VENTURE_UPDATE_CONTRACT=1 \
	 VENTURE_PLUGIN_PATH="$(abspath $(OUTDIR)/plugins)" \
	 VENTURE_POD_MODULE_PATH="$(abspath $(OUTDIR)/pod-modules)" \
	 $(OUTDIR)/tests/test-auth -p /auth/clawtilla-contract

test-one:
	@if [ -z "$(T)" ]; then echo "Usage: make test-one T=test-money"; exit 1; fi
	$(MAKE) --no-print-directory $(OUTDIR)/tests/$(T)
	@VENTURE_PLUGIN_PATH="$(abspath $(OUTDIR)/plugins)" \
	 VENTURE_POD_MODULE_PATH="$(abspath $(OUTDIR)/pod-modules)" \
	 G_DEBUG=fatal-warnings $(OUTDIR)/tests/$(T) --verbose

# Memory-check the suite under valgrind, if it is installed.
.PHONY: test-valgrind
test-valgrind: $(TEST_BINS)
	@command -v valgrind >/dev/null 2>&1 || { echo "valgrind not found; skipping"; exit 0; }
	@for t in $(TEST_BINS); do \
		echo "  --- $$(basename $$t)"; \
		G_SLICE=always-malloc G_DEBUG=gc-friendly \
		valgrind --leak-check=full --error-exitcode=1 --quiet $$t || exit 1; \
	done

# ---------------------------------------------------------------------------
# Development helpers
# ---------------------------------------------------------------------------

check-deps:
	@echo "Checking system dependencies..."
	@for dep in $(DEPS_SERVER); do \
		if $(PKG_CONFIG) --exists $$dep; then \
			printf "  %-20s OK (%s)\n" "$$dep" "$$($(PKG_CONFIG) --modversion $$dep 2>/dev/null)"; \
		else \
			printf "  %-20s MISSING\n" "$$dep"; \
		fi \
	done
	@echo ""
	@echo "Checking vendored dependencies..."
	@for d in $(YAML_GLIB_DIR) $(HTMX_GLIB_DIR) $(AI_GLIB_DIR) \
	          $(CRISPY_DIR) $(PODOMATION_DIR) $(ORM_GLIB_DIR) $(TALLOW_DIR) $(LQL_DIR); do \
		if [ -f "$$d/Makefile" ]; then \
			printf "  %-20s OK\n" "$$(basename $$d)"; \
		else \
			printf "  %-20s MISSING (run: git submodule update --init --recursive)\n" "$$(basename $$d)"; \
		fi \
	done
	@echo ""
	@echo "Checking test tools (a missing one fails or skips tests, not the build)..."
	@if command -v node >/dev/null 2>&1; then \
		printf "  %-20s OK (%s)\n" "node" "$$(node --version 2>/dev/null)"; \
	else \
		printf "  %-20s WARNING: missing; /attribution/script fails (Fedora: nodejs)\n" "node"; \
	fi
	@if command -v jq >/dev/null 2>&1; then \
		printf "  %-20s OK (%s)\n" "jq" "$$(jq --version 2>/dev/null)"; \
	else \
		printf "  %-20s WARNING: missing; tenant recovery test and venture-tenant-backup need it (Fedora: jq)\n" "jq"; \
	fi
	@if iconv -l 2>/dev/null | grep -qi 'CP437\|IBM437'; then \
		printf "  %-20s OK\n" "iconv CP437"; \
	else \
		printf "  %-20s WARNING: missing; ESC/POS rendering errors and the printing goldens skip (Fedora: glibc-gconv-extra)\n" "iconv CP437"; \
	fi

# Generate compile_commands.json for clangd from the real build flags.
.PHONY: compile-commands
compile-commands:
	@printf '[\n' > compile_commands.json
	@first=1; \
	for src in $(SERVER_SRCS) $(MAIN_SRC); do \
		if [ $$first -eq 0 ]; then printf ',\n' >> compile_commands.json; fi; first=0; \
		printf '  {"directory": "%s", "file": "%s", "command": "%s %s -c %s"}' \
			"$(CURDIR)" "$(CURDIR)/$$src" "$(CC)" "$(CFLAGS)" "$$src" >> compile_commands.json; \
	done; \
	for src in $(CLI_SRCS); do \
		printf ',\n  {"directory": "%s", "file": "%s", "command": "%s %s -c %s"}' \
			"$(CURDIR)" "$(CURDIR)/$$src" "$(CC)" "$(CFLAGS_CORE)" "$$src" >> compile_commands.json; \
	done; \
	for src in $(TEST_SRCS); do \
		printf ',\n  {"directory": "%s", "file": "%s", "command": "%s %s -c %s"}' \
			"$(CURDIR)" "$(CURDIR)/$$src" "$(CC)" "$(TEST_CFLAGS)" "$$src" >> compile_commands.json; \
	done
	@printf '\n]\n' >> compile_commands.json
	@echo "Wrote compile_commands.json ($$(grep -c '\"file\"' compile_commands.json) entries)"

#
# Bring the local compose stack up on the current source.
#
# `down` first, deliberately: `podman-compose up --build` rebuilds the image
# and moves the tag, but leaves an already-running container on the old one,
# so the change appears not to have happened.
.PHONY: compose-up
compose-up:
	podman-compose down
	podman-compose up --build -d
	@echo "  http://127.0.0.1:8747  -- password: podman logs venture-dev | grep -A3 'owner account'"

.PHONY: compose-down
compose-down:
	podman-compose down

# Run the server straight out of the build tree against a scratch database.
.PHONY: run
run: venture plugins pod-modules dep-podomation-modules
	@$(MKDIR_P) $(BUILDDIR)/run
	VENTURE_PLUGIN_PATH="$(abspath $(OUTDIR)/plugins)" \
	VENTURE_VENTURE_TYPE_PATH="$(abspath data/venture-types)" \
	VENTURE_POD_MODULE_PATH="$(abspath $(OUTDIR)/pod-modules):$(abspath $(PODOMATION_DIR)/build/$(BUILD_TYPE)/modules)" \
	VENTURE_DOCS_SITE_DIR="$(abspath $(DOCS_SITE_DIR))" \
	$(OUTDIR)/venture --database "sqlite://$(abspath $(BUILDDIR)/run)/venture.db" \
	                  --state-dir "$(abspath $(BUILDDIR)/run)" $(RUNFLAGS)

# A throwaway instance with example data, for showing VENTURE off.
#
# Follows BUILD_TYPE like every other target, so `make demo` uses the
# release tree and `make DEBUG=1 demo` the debug one. The script owns
# build/demo and deletes it on every run, so the demo is the same demo
# every time and nothing anybody does to it matters.
#
# DEMOFLAGS reaches the script: `make DEMOFLAGS=-d demo` leaves it in the
# background, `make DEMOFLAGS="--port 9100" demo` puts it elsewhere.
.PHONY: demo
demo: venture venturectl plugins pod-modules dep-podomation-modules
	@BUILD_TYPE=$(BUILD_TYPE) tools/venture-demo.sh $(DEMOFLAGS)

# Stop a demo left running with --detach, and remove its data.
.PHONY: demo-stop
demo-stop:
	@BUILD_TYPE=$(BUILD_TYPE) tools/venture-demo.sh --stop

# Print any make variable: make print-CFLAGS
print-%:
	@echo '$($*)'

help:
	@echo "VENTURE $(VERSION) - ERP/CRM for a portfolio of ventures"
	@echo ""
	@echo "Build targets:"
	@echo "  all           Libraries, both binaries, plugins, pod modules (default)"
	@echo "  venture       The server binary only"
	@echo "  venturectl    The CLI binary only (needs no server dependencies)"
	@echo "  lib           libventure.a + libventure-core.a + pkg-config file"
	@echo "  shared        libventure.so (for embedding / GIR)"
	@echo "  deps          Build every vendored dependency under deps/"
	@echo "  plugins       Build the example native plugins"
	@echo "  pod-modules   Build the VENTURE podomation modules"
	@echo "  gir           Generate GObject Introspection data"
	@echo "  install       Install to PREFIX ($(PREFIX))"
	@echo "  uninstall     Remove installed files"
	@echo "  clean         Remove $(BUILD_TYPE) build artifacts"
	@echo "  clean-all     Remove all build artifacts"
	@echo "  clean-deps    Clean every vendored dependency"
	@echo ""
	@echo "Container targets:"
	@echo "  compose-up        Rebuild the image and recreate the local stack"
	@echo "  compose-down      Stop it"
	@echo ""
	@echo "Test targets:"
	@echo "  test              Build and run the whole GTest suite, and gir-check"
	@echo "  gir-check         Build the GIR; SKIP without gobject-introspection-devel"
	@echo "  main-loop-check   Fail on a main loop run in place outside tools/main-loop-waits.allow"
	@echo "  strict-check      Count database calls made outside a fiber from a main-loop dispatch (VENTURE #98)"
	@echo "  test-one T=name   Run one test binary verbosely"
	@echo "  test-valgrind     Run the suite under valgrind"
	@echo ""
	@echo "Options (set on the command line):"
	@echo "  DEBUG=1           Debug build into build/debug"
	@echo "  ASAN=1 UBSAN=1    Sanitizers"
	@echo "  SQLITE=0          Build without the SQLite backend"
	@echo "  POSTGRES=0        Build without the PostgreSQL backend"
	@echo "  BUILD_TESTS=0     Skip tests"
	@echo "  BUILD_PLUGINS=0   Skip plugins"
	@echo "  BUILD_GIR=1       Generate introspection data"
	@echo "  V=1               Verbose command echo"
	@echo "  PREFIX=path       Installation prefix"
	@echo ""
	@echo "Utility targets:"
	@echo "  install-deps      Install system build dependencies"
	@echo "  list-deps         List the Fedora package names to layer into an image"
	@echo "  check-deps        Report which dependencies are present"
	@echo "  show-config       Print the resolved build configuration"
	@echo "  compile-commands  Write compile_commands.json for clangd"
	@echo "  run               Run the server from the build tree"
	@echo "  demo              Throwaway instance seeded with example data"
	@echo "  demo-stop         Stop a detached demo and delete its data"
	@echo "  print-VAR         Print the value of any make variable"
	@echo "  docs-site         Render docs/*.org and README.org to build/docs-site"
	@echo ""
	@echo "Agent skill:"
	@echo "  install-skill     Symlink skills/venture into each agent's dir (drops an old venturectl link)"
	@echo "  uninstall-skill   Remove those symlinks"

# ---------------------------------------------------------------------------
# Header dependency tracking
# ---------------------------------------------------------------------------
#
# Only include .d files that already exist, so a fresh tree never tries to
# generate them before src/venture-version.h has been created.

ifeq ($(filter clean clean-all clean-deps,$(MAKECMDGOALS)),)
-include $(wildcard $(CORE_OBJS:.o=.d))
-include $(wildcard $(SERVER_OBJS:.o=.d))
-include $(wildcard $(CLI_OBJS:.o=.d))
-include $(wildcard $(MAIN_OBJ:.o=.d))
-include $(wildcard $(TEST_OBJS:.o=.d))
endif

deps: $(MAIL_GLIB_LIB) $(MAIL_OTEL_LIB)
deps: $(OIDC_GLIB_LIB)
deps: $(LIBREVENTORY_LIB)
deps: $(TALLOW_RT_LIB) $(TALLOW_SUET_LIB) $(TALLOWC)
deps: $(LQL_LIB)

$(OUTDIR)/tests/test-mail-surfaces: | $(OUTDIR)/venturectl
$(OUTDIR)/tests/test-lead-routing: | $(OUTDIR)/venturectl
$(OUTDIR)/tests/test-attribution $(OUTDIR)/tests/test-marketing: | $(OUTDIR)/venturectl

# ---------------------------------------------------------------------------
# The documentation site
# ---------------------------------------------------------------------------
#
# Rendered by venturectl rather than by a script, so an installed CLI can
# do it too (`venturectl docs build`), and so the checks -- no broken
# internal link, no document missing from docs/index.org -- are the same
# code whichever way it is invoked. Org's own exporter is used when Emacs
# is on PATH and the builtin renderer otherwise; the command says which.
#
# Not under $(OUTDIR): the site is the same whichever build type rendered
# it, and `venture` looks for it at $(VENTUREDATADIR)/docs-site once
# installed, or wherever VENTURE_DOCS_SITE_DIR points from the tree.
DOCS_SITE_DIR := $(BUILDDIR)/docs-site
DOCS_SOURCES := README.org $(wildcard docs/*.org)

.PHONY: docs-site
docs-site: $(OUTDIR)/venturectl $(DOCS_SOURCES)
	@echo "  DOCS    $(DOCS_SITE_DIR)"
	$(Q)$(OUTDIR)/venturectl docs build source=$(CURDIR) output=$(abspath $(DOCS_SITE_DIR)) $(if $(DOCS_RENDERER),renderer=$(DOCS_RENDERER))

.PHONY: install-docs-site
install-docs-site: docs-site
	$(MKDIR_P) $(DESTDIR)$(VENTUREDATADIR)/docs-site
	@for f in $(DOCS_SITE_DIR)/*; do \
		if [ -f "$$f" ]; then $(INSTALL_DATA) "$$f" $(DESTDIR)$(VENTUREDATADIR)/docs-site/; fi \
	done

install: install-docs-site

.PHONY: test-mail-relay
test-mail-relay: $(OUTDIR)/tests/test-mail-routing
	@test "$(BUILD_TYPE)" = debug || { echo 'Use make DEBUG=1 test-mail-relay' >&2; exit 1; }
	@tools/venture-test-smtp-relay.sh "$(OUTDIR)/tests/test-mail-routing"

# Session transport tests execute the independently linked generic CLI.
$(OUTDIR)/tests/test-cli-session: $(OUTDIR)/venturectl

# This regression invokes the actual offline command dispatcher.
$(OUTDIR)/tests/test-hosted-maintenance: | $(OUTDIR)/venture

endif # __MIXED
