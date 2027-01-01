---
name: venture
description: >
  REQUIRED for any work with VENTURE, the ERP/CRM in C/GLib for running a
  portfolio of ventures: reading or changing its records (sales, expenses,
  invoices, payments, bills, journals, tickets, companies, contacts, deals,
  leads, products, inventory, subscriptions), running reports and dashboards,
  driving venturectl or the raw REST API (/api/v1), staging and approving
  writes, configuring forges, feeds, plugins, automations and webhooks, or
  explaining how the system works and why it refused something. Triggers:
  venture, VENTURE, venturectl, VENTURE_TOKEN, VENTURE_SERVER, /api/v1,
  describe, stage, confirmation, organization_id, book currency, holdings,
  ledger, trial balance, period close, dunning, billing, MRR, quote,
  pipeline, sequence, marketing send, ticket, SLA, factory, release, forge
  rule, coding run, data source, feeds push, market quote, alert rule,
  arbitrage scan, tsmctl, accounts attention, recipe craft, session post,
  goal, dashboard widget, podomation, webhook, venturectl mcp.
---

# VENTURE

<!-- Structure notes (agent-skills standard): this skill lives in the
VENTURE repository as skills/venture, named `venture` so it is invoked as
/venture, not as skills/skill-<name>. Its description is long on purpose
(a trigger list, as the immutablue skill does) because one skill covers a
whole system. SKILL.md stays under 500 lines and every reference under
~200; the maintenance rule is in AGENTS.md ("The CLI, and its skill"). -->

VENTURE is an ERP and CRM in one, written in C on GLib/GObject, for one
operator (or a small team) running a *portfolio* of ventures -- a book
imprint, an Etsy shop, a newsletter, a household, a trade inside a game's
economy -- rather than one company. It keeps double-entry books, receivables
and payables, FIFO inventory, a CRM, a support desk, a software factory,
market data and arbitrage, dashboards and reports, with an AI assistant that
reads freely and writes only through approval. This skill is for using it
(through `venturectl`, the REST API or MCP) and for explaining it.

Five things make it different, and almost every mistake comes from
forgetting one of them:

1. **Everything derives from a record type's field table.** The table,
   REST routes, forms, CLI verbs, AI tools and webhook events are generated
   -- the type is an argument (`venturectl list sale`), never a subcommand,
   and `describe` is the truth about field names. Guessing one is a silent
   no-op.
2. **One writer, many doors.** The web UI, REST, `venturectl`, MCP, the
   assistant and automations all end in the same save: same validators,
   reference checks, period guards, access policy and audit trail. Nothing
   bypasses it, and the CLI never opens the database.
3. **Organizations scope everything.** Every record belongs to one
   organization; a token answers for the *default* one unless told
   `organization_id=N`.
4. **Money is never a double.** Integer minor units plus a currency, which
   may be user-defined (`GOLD`, `POINTS`); currencies are never added or
   converted without a recorded rate, and reports keep one figure per
   currency.
5. **Writes can wait, and state belongs to services.** Any write can be
   staged for approval (`?stage=1`, `--stage`; MCP and the assistant stage
   by default); posting, settlement, billing and the like own their state
   fields and are reached through actions or verbs, not field edits.

## When to Use

- Anything that reads or changes data in a VENTURE instance, from the shell
  (`venturectl`), over HTTP (`/api/v1`) or through `venturectl mcp`.
- Questions about how VENTURE works: its modules, record types, books,
  billing, CRM, desk, factory, market data, plugins, access rules.
- Diagnosing a refusal, an empty report, a write that "did nothing", a stuck
  mail or a feed that stores nothing.
- Working on VENTURE's own code also needs `AGENTS.md` in the repository;
  this skill is about using the system, and its traps are a subset of those.

## Before doing anything else

Read what this server is. Ports differ by purpose (8747 config default and
container, 8748 `just start`, 8749 `make demo`), and talking to the wrong
one is the most expensive mistake there is.

```bash
export VENTURE_SERVER=http://127.0.0.1:8747  VENTURE_TOKEN=vk_...
venturectl health                      # version, database, ai, staged_writes, account_logins
venturectl modules                     # what is on; -f json says why a module is off
venturectl list organization           # which organizations exist; is_default marks the token's
venturectl describe TYPE               # every field you may type, enums, references
curl -s -H "Authorization: Bearer $VENTURE_TOKEN" "$VENTURE_SERVER/api/v1/schema/TYPE" | jq .actions
```

If `health` fails, every other command fails the same way and less
clearly, so do not go on calling VENTURE until it answers. Then sort the
failure. If it is yours to fix -- the wrong `VENTURE_SERVER`, a token
refused with 401 -- fix that. If VENTURE itself is not answering (no
connection, a timeout, a 5xx), it is not yours to fix, and stopping the
whole task waits on it with no record of what waits. Mark the part that
needs VENTURE as blocked and go on with the other parts: under clawtilla,
`clawtilla_task_progress` with `waiting_on: "external:venture"` and the
error line as the note. The task shows as blocked on VENTURE, and is
released when VENTURE is back (`clawtilla task unblock --on
external:venture`). A token is minted at `/account/tokens` or `POST
/api/v1/tokens` with a browser session ([api.md](references/api.md)).
Below global `owner`/`admin` it expires within 90 days and the page lists
only that user's tokens. A bearer token cannot mint another unless it is
an admin's. An admin mints *for* another account with `venturectl token
mint name=N user=USERNAME` (or `user_id`/`username` in the POST body, or
*For user* on the page): the token carries that account's role and
memberships, which is how an agent is confined to one organization.

## Skill baseline -- maintained

`venturectl` refuses what it does not read (exit 2, nothing sent): stray
words, arguments that are not `name=value`, `update` with no field, a flag
on the wrong verb. `--delete`, `--apply`, `--kb`, `--force`, `--all`,
`--state`, `kb export --format` and `assets run-period --dry-run` work as
written, with no `--` before them (cli.md "Global flags").

0.17.9: Move and Assign on a ticket board card no longer reload the page
(desk.md). No verb, route or answer changed.

0.17.7: the built-in TLS listener waits for a client's first byte, runs at
most 6 unfinished handshakes (3 per address) and gives each step at most 10
seconds (operations.md, VENTURE #1135). No verb, route or answer changed.

A complete feed snapshot no longer calls an item sold out when its row was
refused, a snapshot dated in the future is filed under its fetch, and one
snapshot holds one currency (`docs/plugins.org`). No route or answer shape
changed.

Opening an external run (`POST /runs/external`) honours `Idempotency-Key`,
as record, link and worklog creates do: a retry after a lost answer gets
the first run back (api.md "Errors", api-routes.md). No verb, route or
answer shape changed.

0.17.1: after a PostgreSQL restart VENTURE connects again by itself. Meanwhile
every request is 503, never 401, and `GET /api/v1/ready` is 503 while
`health` stays 200 (api.md, VENTURE #1057). An operator mints a hosted
service token that outlives 90 days with `venture --tenant-service-token`
(operations.md, #1052). `GET /api/v1/schema` answers 304 to a matching
`If-None-Match` (api.md, #1059).

0.16.3 (2026-12-23): resuming a paused subscription moves its billing day
and bills nothing for the pause, `bill_paused` bills it (billing.md); a
customer keeping to a payment plan is not dunned or charged a late fee; an
accepted quote is invoiced at the total accepted, its tax kept on the
quote lines (receivables.md); a token's routine use is one audit entry a
UTC day; `POST /api/v1/query` holds up nobody's writes and stops reading
when its client leaves or its deadline passes (`docs/lql.org` "Where a
query runs"). No verb or route changed.

Board repository chips (VENTURE #722): a ticket card shows its
`forge_repo` as a chip, the list view a Repository column (0.16.2), and
`/tickets` filters by `repo_id` from a Repository menu (desk.md, `docs/data-model.org` "The board"). No verb,
route or answer shape changed.

QuickBooks Online history (VENTURE #655): `books_import` takes
`source: quickbooks_online`; the owner's path is the Connect button at
`/books-import/quickbooks` (one read, token revoked and never stored), and
the batch reconciles against QuickBooks' trial balance and aging too
(ledger-operations.md, `docs/books-import.org`). Config `quickbooks.*`.

The trusted hosted platform (VENTURE #700): its routes are
`/api/v1/hosted/...`, `/hooks/hosted/...` and
`/organizations/:id/hosted-areas`, configured by
`hosted.billing_organization_id`. 0.16.0 removed the `/api/v1/lightsite/...`
spellings and the `lightsite.billing_organization_id` fallback: an old
path is an unknown route (operations.md, `docs/hosted-workspaces.org`).

0.14.0 (2026-12-19): every record carries `recorded_by`, `changed_by`
and `assigned_to`, filterable with `me` (records.md); invoice payment
plans are paid online part by part; `transactions` covers payouts, fees,
transfers and the owner's money (Money > Transactions); a sent invoice's
edit form sends the update, an accepted quote can be revised back to the
customer (receivables.md); `reconcile auto` and the `decisions` matcher
(payables.md).

0.13.0 (2026-12-18): setup refusals answer 409 `not_configured` / 422
`endpoint_not_allowed` instead of 500 (api.md, cli.md); pushed commits
close tickets (`close_tickets_on_push`, `ticket_commit`; factory.md);
sequence step and enrollment `attachments` (outreach.md); MCP gains
every schema action, `venture_booking`, `venture_quote`,
`venture_invoice`, `venture_bill` and the finance report selectors
(cli.md); invoice payment plans (`invoice_installment`, `payment_plan`,
`remind_due`) and the `transactions` report (receivables.md,
reports.md).

Forge calls off the loop (2026-12-13, branch fix/forge-async on 5fe16229):
`release publish` and the forge Test (`forge verify`, `forge settings`
test/configure) answer as before but no longer stall the server; a second
publish of a release while one is out is refused 409 "being published
already", and a publish is never retried (factory.md, troubleshooting.md).
No verb, flag or route changed.

The 2026-11-26 fixes epic (checked 2026-11-27 against daaa5a4a): the invoice email's Pay
now button `GET /pay/:token/checkout` (billing.md, api-routes.md); the
owner's tax filing preview `/tax-filings/preview` then `/tax-filings/prepare`
(payables.md); closed issues closing tickets, and a repo's venture on its
tickets (factory.md, data-model-work.md); All with one readable business
(reports.md). No verb or flag changed.

Forges are readable by every member of their organization (2026-11-15):
an editor or agent lists and gets `forge` and picks one for a
`forge_repo`; creating, changing, deleting or restoring a forge and every
credential route stay owner-only (system.md, factory.md, troubleshooting.md).

`booking_page.owner_user_id` (data-model-crm.md, mail.md, docs/calendar.org)
added 2026-11-14: an organization owner's token names the page owner by
account, because it cannot read `/api/v1/user/:id`. No verb or route changed.

The token mint form posts natively (`data-no-inline`, 2026-11-13), so the
one-time secret is shown again; troubleshooting.md has the symptom of an
older server. No verb, route or answer changed.

Remote MCP at `POST /mcp` (cli.md, api-routes.md; config `mcp.enabled`,
`mcp.apply_writes`) added 2026-11-12: the `venturectl mcp` tools over
Streamable HTTP, bearer only, run as the caller through the API.

Request-body wiping (operations.md, "HTTP transport limits") checked
against the change that added it (2026-11-12): no verb, route or answer
changed.

Parallel record reads (`server.read_workers`, operations.md) checked against
the commit that introduced them (2026-11-08): list and get answers are
unchanged, only their concurrency.

Household children 1–7 checked against `aebfac60` plus the private accounts,
owner-controlled sharing and settlement changes (2026-10-21). See
[household.md](references/household.md) for scope, selector, reports and
forecast limits. Children 8–10 remain open; this delivery does not close #201.
The broader catalogue baseline follows.

This skill was reviewed against VENTURE commit
`9c97a87a02ecc0fce669040557997f0e7d22e87f` (2026-10-18, server version
0.6.0): every verb, route, record type, module and report it names was read
from that source or checked against a running server built from it. The rule
that keeps it current is in `AGENTS.md` ("The CLI, and its skill"): a change
to a command, flag, exit code, route, type or trap updates the skill in the
same commit and moves this baseline.

Hosted browser sign-in for an enrolled owner is in the platform guide and
the route index. Trusted sign-up requires `first_name` and `last_name`;
the old five-member body is refused (operations.md).
`GET /api/v1/hosted/owner?issuer=&subject=` reads that sign-up back for
the same trusted token (operations.md, api-routes.md). Events and the
unified calendar are the planner guide. Durable business outcomes and
their replay route are in the automation guide. A lead email keeps its
plus tag; matching uses a separate key (crm.md). Sequence email steps
enqueue in the mail outbox; `mail deliver` submits them (outreach.md).
`act invoice ID remind` and `quote remind` send one customer a reminder
today without moving the dunning schedule or the quote's validity
(billing.md, receivables.md). The full review above remains the last complete
inventory; the comparison baseline below includes these incremental updates.
Late fees (module `late_fees`, report `late_fees`, `/late-fees`) and
home-services jobs are both in this baseline. Marketing, sales, phone and
text (mail preview, designed email, deliverability, journeys, telephony,
the one inbox, AI on messages, workflow settings) are in it too, against
`e549807a`. The full inventory remains `9c97a87a`.

Competitor records and win/loss reporting were added on the remaining-gaps
epic after `27c34e4a` (2026-10-25); see the CRM and CRM data-model guides.

Stock runs on the Libreventory engine (`deps/libreventory`): movement rows
are its mirror, a person's `inventory_txn` is a count, and deleting one is
refused (data-model-revenue.md; `docs/inventory.org` "The stock engine").

The owner's plan switch (billing.md) and owner invitations sent in the
business's own mail (operations.md, data-model.md, api-routes.md) were added
after `7fc9fd69` (2026-10-30). API composition files an explicit
`organization_id` (receivables.md). A hosted card-save webhook answers
before the Setup read; the return page and the Stripe timer confirm the
card (billing.md).

The card on file (brand, last four, expiry in the hosted billing view) and
the owner's card change (`POST /hosted/billing/change-card`, a second
Setup that replaces the card only once Stripe confirms it) were added after
`ec60e31b` (2026-11-07, server version 0.9.0); see billing.md,
api-routes.md and data-model-revenue.md.

A hosted list of an ordinary business type reads only the reader's
memberships (`system.md`, `docs/orgaccess.org`): an empty membership set
is an empty list, and a membership of organization zero keeps the full
walk. `dunning sweep` takes `scan` and `cursor` so a large book is read a
page at a time; omitting both is still one whole pass, which is what the
schedule runs (`billing.md`). Stripe Connect GET answers
`not_connected` when the module is off, and POST accepts an optional
`prefill` (`billing.md`). A new invoice body may say `"send": true`;
compose and sequence pause/resume/exit/goal take `?stage=1`; an approve
reply names the record it wrote (`api.md`, `receivables.md`, `outreach.md`).

<!-- skill-baseline:start -- incrementally updated 2026-12-04 against 45ffad76 -->
```bash
# From a checkout: what changed since this skill was written?
base=45ffad76
git log --oneline "$base"..HEAD -- src docs migrations data plugins AGENTS.md
git diff --stat "$base" HEAD -- src/cli docs src/web/venture-web-server.c
# Without a checkout: compare the live ground truths with what this skill says
venturectl --help ; venturectl types | wc -l ; venturectl modules ; venturectl report
```
<!-- skill-baseline:end -->

When the server and this skill disagree, the generated ground truths win
(`--help`, `describe`, `/api/v1/schema`, `/api/v1/reports`, `modules`):
answer from them, and say the skill is behind. A newer server may have
types, verbs or reports this skill has never heard of; an older one may lack
some it describes.

Home-services coverage was updated against `1be4e0c0` (2026-10-23): jobs
types, actions, day and visit routes, atomic refusals, datetime editing,
draft-only posting approval, business-midnight receipt dates, and the
saved-bank confirmation pin. Marketing, sales, phone and text were updated
against `e549807a` (2026-10-23): `mail preview`, designed email, the signed
deliverability feed, journeys, telephony, `/conversations`, AI message
drafts, and `venturectl settings`. Hosted deferred enrollment is a thirty-day
setup window with no charge before go-live (`billing.md`, `api-routes.md`).
An owner snaps a receipt at `/capture/file` and files it as an expense or a
supplier bill (`payables.md`).
A Stripe connection stores an optional statement-descriptor suffix; card
charges send it as a suffix, and an invoice uses it as the full descriptor
only at 5 characters or more (`billing.md`).
An early `setup_intent` that no saved-card permission names yet is answered
200 and stored `ignored`; the Checkout event saves the card. A refused
Stripe webhook logs its status, route and reason (`billing.md`). A queued
message's Message-ID uses the organization's sender domain
(`mail.md`).
Public booking limits use a relay's last `X-Forwarded-For` hop only when
that socket is listed in `security.booking_trusted_relays` (`mail.md`).
`POST /api/v1/mail/connect` turns a business's mail on from one address;
the relay is the operator's single plaintext endpoint, and the sender name
is the business (`mail.md`). A stored tool default of Venture is replaced
at delivery by the organization's name; any other explicit name is kept. A hosted workspace visits only businesses with work (mail the outbox would send or mark uncertain now, a due sequence step, or a feed event) every five seconds; an idle tick is one statement (`mail.md`).
An owner or admin connects a business to Stripe without pasting keys:
`POST /api/v1/organizations/ID/stripe/connect` (test or live; `sk_` or `rk_`
with `pk_` of that mode) and `POST /webhooks/stripe/connect` (`billing.md`).
A business connected in the other mode is 409 until it is disconnected.
A sent quote's `POST /api/v1/quotes/compose` reply includes
`acceptance_url` (`/q/<token>` against `server-base-url`) and still omits
the acceptance token (`receivables.md`).
Named booking resources, a published price, job windows that block public
slots, sequence one-click stop (`/sequences/u/:token`), a per-business
hosted schedule token, `until_at` on tickets, and the `people` and
`open_invoices` reports (both refuse past the row bound) are in this
baseline (`mail.md`, `outreach.md`, `operations.md`, `reports.md`,
`planner.md`).
A company can be a customer and a supplier (`crm.md`). Browser reports
follow the sidebar business when that business is readable (`reports.md`).
CRM import keeps attachment bytes and dated commercial history (`crm.md`).
The staff billing overview reads each kind once for every hosted
customer, including Stripe bindings and past-due balances
(`docs/hosted-platform-billing.org`).
`GET /api/v1/organizations/ID/hosted-areas?types=` names which asked
area types this caller may open. A referral program's
`refund_window_days` revokes a reward after a refund inside that window
and leaves the credit note in the books (`crm.md`).
The full-system baseline above remains
the last complete inventory review.

## Topic guides

- [`references/household.md`](references/household.md) -- household view, accounts, envelopes, bills, wealth, savings; partial epic scope

The guides live in `references/` beside this file; read only the one the
task needs. They link to each other by bare filename. If your harness has
not told you this skill's directory, it is `skills/venture/` in the VENTURE
repository, linked as `~/.claude/skills/venture`, `~/.grok/skills/venture`
and `~/.agents/skills/venture` by `make install-skill`.

- [`references/troubleshooting.md`](references/troubleshooting.md) -- **start here when something is wrong**: symptom -> first check -> guide
- [`references/system.md`](references/system.md) -- the system as a whole: doors, threads, modules, organizations, roles, staging, audit, what lives outside the database
- [`references/records.md`](references/records.md) -- the record spine, field kinds, references, soft delete, versions, service-owned fields, sensitive fields, actions, links
- [`references/data-model.md`](references/data-model.md) -- every module, what it requires, where its types are described; core and platform types
- [`references/data-model-books.md`](references/data-model-books.md), [`data-model-revenue.md`](references/data-model-revenue.md), [`data-model-crm.md`](references/data-model-crm.md), [`data-model-work.md`](references/data-model-work.md), [`data-model-trading.md`](references/data-model-trading.md) -- every record type by module: purpose, key fields, references, actions, reports
- [`references/api.md`](references/api.md) -- the raw REST API: auth, CRUD, filters, bodies, errors, staging and approval, actions, reports
- [`references/api-routes.md`](references/api-routes.md) -- every module route, with the `venturectl` verb that calls it
- [`references/cli.md`](references/cli.md) -- venturectl setup, session files, flags, `--stage`, output, exit codes, `venturectl mcp`
- [`references/cli-verbs.md`](references/cli-verbs.md) -- every verb, grouped by subsystem, with its guide
- [`references/reports.md`](references/reports.md) -- periods, `as_of`, the report catalogue, one figure per currency, `report aggregate`
- [`references/dashboards.md`](references/dashboards.md) -- dashboards, the 26 widget kinds, templates, scope, the grid
- [`references/automation.md`](references/automation.md) -- what must be called on a schedule, podomation rules, the inbox and watches, webhooks out
- [`references/ledger.md`](references/ledger.md) -- journals, posting, reversals, statements, fiscal periods, the close, second-person consent, backfill
- [`references/ledger-operations.md`](references/ledger-operations.md) -- fixed assets and deferrals, setup and control accounts, cutover, custom values and packs, budgets, equity, consolidation
- [`references/currencies.md`](references/currencies.md) -- money, user-defined currencies, book treatment, exchange rates, holdings
- [`references/taxonomy.md`](references/taxonomy.md) -- categories, locations, tags, custom fields, declarative venture types
- [`references/receivables.md`](references/receivables.md) -- invoices, receipts, credits, refunds, quotes, client projects, retainers, sales tax, commerce, the portal
- [`references/billing.md`](references/billing.md) -- SaaS subscriptions, usage, MRR/churn, dunning, recurring documents, batch entry, Stripe
- [`references/payables.md`](references/payables.md) -- bills, purchasing and sales orders, capture and OCR, claims, payroll, banking, tax filings
- [`references/jobs.md`](references/jobs.md) -- customer properties, equipment, job actions, technician day and maintenance visits
- [`references/crm.md`](references/crm.md) -- companies, contacts, leads, routing and scoring, deals, activities and calls, customer health, duplicates, territories, CRM import
- [`references/forms.md`](references/forms.md) -- forms: questions, publishing, embeds, results, languages, quizzes, bookings, payments, uploads, hosted forms
- [`references/outreach.md`](references/outreach.md) -- sequences, marketing sends and consent, attribution, campaigns
- [`references/mail.md`](references/mail.md) -- the outbox, SMTP accounts, inbound IMAP, CalDAV, booking pages
- [`references/desk.md`](references/desk.md) -- tickets, epics and their hierarchy, milestones, SLAs, macros, sprints, AI triage, comments on any record, knowledge bases, the assistant
- [`references/factory.md`](references/factory.md) -- releases to incidents, forges and rules, coding runs, budgets, the harness
- [`references/market-production.md`](references/market-production.md) -- price observations, listings, recipes and crafting
- [`references/sessions-goals.md`](references/sessions-goals.md) -- sessions of effort and their yields, goals and their shopping list
- [`references/planner.md`](references/planner.md) -- events, run-sheets, attendees, preparation tickets, reminders, budgets, the one calendar over every dated record (page, JSON, .ics, org-agenda), the roadmap, the `agenda` widget and the CalDAV push of events
- [`references/feeds.md`](references/feeds.md) -- data sources, sync and push, the series store and its upkeep, the position mirror, cross-cutting market traps
- [`references/market-data.md`](references/market-data.md) -- venues, instruments, the price oracle, the Trading pages, alert rules
- [`references/accounts.md`](references/accounts.md) -- the operator's accounts: where to log in, inventory, trading P&L, posting to the books
- [`references/arbitrage-scan.md`](references/arbitrage-scan.md) -- the scan, presets, fee models, calculators, exports
- [`references/arbitrage.md`](references/arbitrage.md) -- trades, legs, execution, close/reopen/abandon, performance
- [`references/plugins.md`](references/plugins.md) -- what is loaded, the five ways to extend, manifests, exec plugins, adding a type
- [`references/platform.md`](references/platform.md) -- users, tokens, membership, MFA, OIDC, AI providers, the server and its configuration, docs, printers
- [`references/operations.md`](references/operations.md) -- backups and drills, retention, federation, hosted workspaces, key maintenance, HTTP limits, `/metrics`

## Critical rules

**Never guess a field name, enum value or option.** Read `describe TYPE`
(fields), `/api/v1/schema/TYPE` (actions) or `GET /api/v1/reports`
(options). Wire names use underscores (`invoice_id`); a dashed or misspelt
key in a body is dropped silently and the save still succeeds.

**Never bypass the API.** Do not open `venture.db`, write SQL, or edit a
series store: there is no other door that runs the validators, period
guards and audit. Service-owned fields (invoice status, journal state,
subscription status, deal stage, posting stamps) change only through their
verbs and actions.

**Say what actually happened.** A staged write is *not done*: report the
confirmation id and that it awaits approval. A second-actor "permission
denied after a proposal" is not done either. A dry run wrote nothing. A
draft (AI ticket reply, release notes, postmortem) was never posted.

**Name the organization.** Pass `organization_id=N` for anything outside
the default organization -- lists, reports, sweeps, market verbs, dashboards
-- or the answer is about the wrong books.

**Money names its currency.** Write `"250.00 USD"`, `"12g 34s 56c GOLD"`;
read `.formatted` for display and `.amount` (minor units) for arithmetic;
money filters compare minor units; never add amounts of two currencies.

**Secrets never go in argv, fields or logs.** Sensitive fields are ignored
on write and omitted on read; each credential has its own door (`forge
settings` on stdin, `webhook secret`, settings pages). Tokens act as `API
token #N`.

**Destructive and irreversible operations need a person.** Deletes are soft
but still deletes; `release publish`, `purge_history`, `bulk --delete`,
`dedupe merge`, a cutover activation, a marketing approval and a printer
send cannot be undone -- confirm with the operator first, and prefer
`--stage`, `dry_run=true` or `--dry-run` where they exist. Never retry an
`uncertain` mail or a write whose response was lost without reading first.

## Where things live

| Path | What it is |
|---|---|
| `venture` (`build/debug/venture`, installed `$(BINDIR)/venture`) | the server: REST API, HTMX UI, reports, AI, automation |
| `venturectl` | the client and `venturectl mcp`; builds alone (`make venturectl`) |
| `/etc/venture/config.yaml`, `~/.config/venture/config.yaml`, `--config FILE`, `config.c` beside it, `VENTURE_*` env, CLI flags | configuration, layered in that order; secrets only via `*_env` variables |
| state directory (`--state-dir`; default `~/.local/share/venture`) | `venture.db` (SQLite default; relative paths resolve here), `automations.pod`, `backups/`, `series/<source-uuid>/store.db`, KB sources, caches |
| `postgres://...` + `database.password_env` | PostgreSQL instead of SQLite |
| `plugins.paths`, `VENTURE_PLUGIN_PATH`; `build/debug/plugins`, `plugins-optional` | native, crispy and exec plugins; optional ones load only when named |
| `data/venture-types/*.yaml`, `plugins.venture_type_paths` | declarative venture types |
| `/docs` on every instance; `docs/*.org` in the repository | the documentation (`docs/index.org` first) |
| `AGENTS.md`, `README.org` | the repository's rules and traps; the one-page overview |
| `skills/venture/` (linked from `.claude/skills/venture`, `make install-skill`) | this skill |
| `GET /api/v1/settings` | the resolved configuration, secrets redacted |

## The command surface

`venturectl` is generic over types; domain verbs exist only where a service
operation is not a field write. Every verb is in
[`references/cli-verbs.md`](references/cli-verbs.md); its HTTP route in
[`references/api-routes.md`](references/api-routes.md).

| venturectl | Raw API | Does |
|---|---|---|
| `types`, `describe TYPE` | `GET /api/v1/schema[/:type]` | types and fields (schema adds actions) |
| `list TYPE k=v` | `GET /api/v1/:type?k=v` | `{total,count,records}`; filters `field__op=value` |
| `get TYPE ID` | `GET /api/v1/:type/:id` | one record |
| `create TYPE f=v` | `POST /api/v1/:type` | 201; `?stage=1` -> 202 |
| `update TYPE ID f=v` | `PATCH /api/v1/:type/:id` | named fields; `version` makes it conditional |
| `delete` / `restore TYPE ID` | `DELETE /api/v1/:type/:id`, `POST .../restore` | soft delete / undo |
| `act TYPE ID ACTION k=v` | `POST /api/v1/:type/:id/actions/:action` | a declared action; ID 0 = type-level |
| `bulk TYPE 1,2 f=v` | `POST /api/v1/:type/bulk` | one transaction |
| `report NAME PERIOD k=v` | `GET /api/v1/reports/:name?period=` | a report; `-f csv` / `?format=csv` |
| `--stage ...` | `?stage=1`, then `POST /api/v1/confirmations/:id/approve` | propose, then decide |
| `links`, `link` | `GET /api/v1/links/:type/:id`, `POST /api/v1/links` | record links |
| `health`, `modules` | `GET /api/v1/health`, `/modules` | what this server is |

Output is a table on a terminal and JSON when piped. Exit codes: 0 fine
(staged too), 2 usage, 3 not found, 4 conflict, 5 auth, 6 unsupported, 7
network/timeout, 8 validation, 1 anything else -- branch on these, never on
message text.

## Diagnosis first

```bash
venturectl health && venturectl modules     # right server? module on?
venturectl describe TYPE                    # right field names and enum values?
venturectl activity TYPE ID                 # what happened to this record, by whom
venturectl list audit_entry target_type=TYPE target_id=ID approved_by__not_null=1
curl -s -H "Authorization: Bearer $VENTURE_TOKEN" "$VENTURE_SERVER/api/v1/confirmations"   # waiting for approval?
venturectl accounting ; venturectl factory actions ; venturectl inbox   # what needs somebody
```

Read the error: the message names the field, the id, the service or the
switch. Then go to [`references/troubleshooting.md`](references/troubleshooting.md).

## Instructions

Deciding what kind of task this is:

1. **A question about how VENTURE works or why it behaved so?** ->
   [`system.md`](references/system.md), then the subsystem's guide; cite the
   rule, and check it against the live server when it matters.
2. **Read or report data?** -> `list`/`get` with filters for records,
   `report` for figures (never total `list` output by hand -- use `report
   aggregate`). Name the organization and the period.
   [`reports.md`](references/reports.md).
3. **Create or change ordinary records?** -> `describe`, look up reference
   ids, then `create`/`update` (`--stage` when a person should approve).
   [`records.md`](references/records.md).
4. **A business operation (post, pay, send, convert, craft, close, sweep)?**
   -> its verb or action, never a status field. Find it in
   [`cli-verbs.md`](references/cli-verbs.md) or the type's schema actions.
5. **Money moving in the books?** -> [`ledger.md`](references/ledger.md)
   (and [`currencies.md`](references/currencies.md) for anything not in the
   book currency). Use explicit dates; mind closed periods and consent.
6. **Something should happen on a schedule or on a change?** -> an explicit
   sweep from a podomation rule or cron; nothing heavy runs on its own.
   [`automation.md`](references/automation.md).
7. **Calling over HTTP instead of the CLI?** -> [`api.md`](references/api.md)
   for the conventions, [`api-routes.md`](references/api-routes.md) for the
   route.
8. **Configuring the install (modules, plugins, providers, users, backups)?**
   -> [`platform.md`](references/platform.md),
   [`operations.md`](references/operations.md),
   [`plugins.md`](references/plugins.md). Many settings are the operator's
   file, not an API write -- say so rather than inventing an endpoint.
9. **Something is refused or empty?** ->
   [`troubleshooting.md`](references/troubleshooting.md).

Then: confirm destructive steps with the operator, prefer a dry run or a
staged write, run it, and report what the server answered (ids, confirmation
ids, notes) in words.

## Common requests

| Request | Answer | Guide |
|---|---|---|
| "Change the text quiet hours" (or any workflow default) | `venturectl settings set telephony.quiet-hours 20:00-07:00`; `settings list` names every key; one audit entry | [platform.md](references/platform.md) |
| "Provision a hosted owner" | `POST /api/v1/hosted/signups`: seven strings, including `first_name` and `last_name`, plus optional `timezone`; the old five-member body is 422 | [operations.md](references/operations.md) |
| "Move a hosted business's leaving state" | `GET`/`POST /api/v1/hosted/departure/:organization_id[/:action]` with the trusted sign-up token; `leave`, `close`, `return`, `purge`; do not edit the four organization fields | [operations.md](references/operations.md) |
| "Which business did this hosted sign-in get?" | `GET /api/v1/hosted/owner?issuer=&subject=` with the trusted sign-up token; earliest receipt; no-store | [operations.md](references/operations.md) |
| "Use an owner's provider token" | link and verify issuer/subject; check current authority | [platform.md](references/platform.md) |
| "Sign an enrolled owner into the browser" | `hosted.identity_browser_client`, then Continue with your hosted account; never creates an account | [platform.md](references/platform.md) |
| "Bill a hosted business" | bind its plan through the operator's billing organization | [billing.md](references/billing.md) |
| "Enroll a hosted business or credit the guarantee" | trusted `/api/v1/hosted/billing/enroll` (thirty-day setup window, no charge before go-live), `prepay`, `setup`, `publish` (`published_at` optional; publication is what first invoices), `first-charge`, `cancel` (unpublished and uninvoiced is free), `money-back` (thirty days from go-live), `guarantee`; `made-back` and `notifications` are reads | [billing.md](references/billing.md) |
| "Let an owner switch their hosted plan" | `POST /api/v1/hosted/billing/switch-preview` then `switch` with `accepted: true`; owner's own credential; from the next bill, no charge or proration today | [billing.md](references/billing.md) |
| "Let an owner invite their staff" | `POST /api/v1/organizations/ID/invitations` (`email`, `role`, `idempotency_key`, `confirmed: true`); sent in the business's own mail; `resend`, `revoke`, `GET` list | [operations.md](references/operations.md) |
| "Is the server up / what version / which modules?" | `health`, `modules` | [system.md](references/system.md) |
| "What fields does X have?" | `describe X`; actions from `/api/v1/schema/X` | [records.md](references/records.md) |
| "List / find records" | `list TYPE field__op=value search=... order=-field limit=N` | [api.md](references/api.md) |
| "Records of the other organization" | add `organization_id=N` | [system.md](references/system.md) |
| "Record a sale / an expense" | `create sale ...` / `create expense ...` (posts a journal) | [records.md](references/records.md) |
| "Invoice a customer" | draft + lines + `update invoice ID status=sent`, or `compose invoice JSON` with `organization_id` when it is not the token's default | [receivables.md](references/receivables.md) |
| "Record a payment / credit / refund" | `create payment ...`; `customer_credit`; `refund` | [receivables.md](references/receivables.md) |
| "What does this customer owe?" | `report receivables`, `report customer_statement ... customer_id=` | [receivables.md](references/receivables.md) |
| "Send / accept / remind a quote" | `quote send\|accept\|decline\|revise\|remind ID` | [receivables.md](references/receivables.md) |
| "Give the customer their quote link" | a sent quote's `POST /api/v1/quotes/compose` reply has `acceptance_url` when `server-base-url` is set; the token stays out | [receivables.md](references/receivables.md) |
| "Start / change / cancel a subscription" | `billing start\|change\|change-seats\|cancel ...` | [billing.md](references/billing.md) |
| "What is MRR / churn?" | `report mrr`, `report churn` (billing) or `customer_churn` | [billing.md](references/billing.md) |
| "Chase overdue invoices" | `dunning sweep ... dry_run=true`, then for real, then `mail deliver`; a large book passes `scan=N` and the answer's `cursor`; one customer today is `act invoice ID remind` | [billing.md](references/billing.md) |
| "Pause late fees for this customer" / "waive this fee" | `act company N pause_late_fees`, `act late_fee N waive reason=...` (stageable) | [billing.md](references/billing.md) |
| "Set up a recurring invoice / bill" | a `recurring_schedule`, then `recurring run` | [billing.md](references/billing.md) |
| "Take a card payment" | `invoice checkout ID`; `act invoice ID payment_link` (Stripe on) | [billing.md](references/billing.md) |
| "Connect a business to Stripe" | `POST /api/v1/organizations/ID/stripe/connect` with four HTTPS URLs and optional `prefill`; owner or admin; test or live keys (`sk_` or `rk_` with `pk_`); GET is `not_connected` when the module is off; a missing business is 404; the other mode is 409 | [billing.md](references/billing.md) |
| "Enter and pay a supplier bill" | `create vendor_bill` + lines, `bill approve`, `bill pay` | [payables.md](references/payables.md) |
| "Order and receive stock" | `purchase_order` + lines, `purchase approve\|send\|receive` | [payables.md](references/payables.md) |
| "Import a bank statement and match it" | `bank import`, `bank match AUTO`, `reconcile suggest` | [payables.md](references/payables.md) |
| "File a receipt" | `capture ingest`, `capture convert ... as=expense` | [payables.md](references/payables.md) |
| "Post / reverse a journal" | `journal post ID`; `act journal ID reverse`; `act journal 0 create_and_post` | [ledger.md](references/ledger.md) |
| "Trial balance / balance sheet / P&L" | `report trial_balance\|balance_sheet\|income_statement\|pnl PERIOD` | [ledger.md](references/ledger.md) |
| "Close the month" | `close open\|run\|sign\|complete`, close tasks | [ledger.md](references/ledger.md) |
| "Post missing journals" | `post backfill --dry-run`, then without | [ledger.md](references/ledger.md) |
| "Depreciate assets / opening balances" | `assets run-period`; `cutover csv ...` | [ledger-operations.md](references/ledger-operations.md) |
| "Define a currency / value it / who holds what" | `create currency`, `exchange_rate`, `report holdings` | [currencies.md](references/currencies.md) |
| "Move money between wallets/characters" | `act location ID transfer to_location_id= amount=` | [currencies.md](references/currencies.md) |
| "Put products in a category tree / add a custom field" | `category` + `category_id`; `fields define` | [taxonomy.md](references/taxonomy.md) |
| "Create a venture of a declared type" | `create venture venture_type=... attributes.NAME=...` | [taxonomy.md](references/taxonomy.md) |
| "Manage household money or savings" | Select the entity, then Household view; `report savings_goals this_month` | [household.md](references/household.md) |
| "Total anything by anything" | `report aggregate PERIOD type= measure= group_by= date_field=` | [reports.md](references/reports.md) |
| "Build / read / export a dashboard" | `dashboard create TEMPLATE`, `dashboard SLUG`, `dashboard export` | [dashboards.md](references/dashboards.md) |
| "Book a service visit / send a technician" | `describe job`, `act job ID assign`, `act maintenance_plan ID book` | [jobs.md](references/jobs.md) |
| "Convert / route / score a lead" | `lead convert`, `leads reroute\|rescore` | [crm.md](references/crm.md) |
| "Refer a customer" | `act company ID referral_code`; reward `none`, `credit`, `free_period`, or `free_month` (one month of the referrer's plan). A hand-recorded customer is referred once | [crm.md](references/crm.md) |
| "Move a deal / log a call / plan a follow-up" | `deal move ID STAGE`, `act contact ID log_call`, `activity complete` | [crm.md](references/crm.md) |
| "Which customers are at risk? / merge duplicates" | `report customer_health`, `customers health-sweep`; `dedupe scan\|merge` | [crm.md](references/crm.md) |
| "Migrate from HubSpot/Salesforce/Zoho" | `crm preview\|import\|activate` | [crm.md](references/crm.md) |
| "Bring in our QuickBooks history" | the Connect button at `/books-import/quickbooks` (needs `quickbooks.client_id`), then the batch's import, reconcile, activate | [ledger-operations.md](references/ledger-operations.md) |
| "Build / publish / embed a form, read its answers" | `create form`, `form_field`, `act form ID publish`, `report form_summary` | [forms.md](references/forms.md) |
| "Enroll in a sequence / send a newsletter" | `sequence enroll`, then `mail deliver` for queued email steps; `marketing_send` preview -> approve -> run | [outreach.md](references/outreach.md) |
| "Send / retry / sync mail" | `mail send\|deliver\|retry\|sync` | [mail.md](references/mail.md) |
| "Turn a business's mail on from one address" | `POST /api/v1/mail/connect` with `organization_id` and `from`; the relay is the operator's one plaintext endpoint | [mail.md](references/mail.md) |
| "Open / triage / answer a ticket" | `create ticket`, `ticket ID triage\|draft\|macro\|worklog` | [desk.md](references/desk.md) |
| "Break an epic into stories / how far along is it?" | `create ticket issue_type=story parent_id=EPIC`, `report epic_progress milestone_id=N` | [desk.md](references/desk.md) |
| "Plan work toward a goal / milestone" | `create milestone ... goal_id=N`, `update ticket ID goal_id=N`, `report goal_progress` | [desk.md](references/desk.md), [sessions-goals.md](references/sessions-goals.md) |
| "Comment on a record / mention someone" | `comments add TYPE ID BODY` (`-` for stdin); on a ticket this writes a `ticket_comment` the requester sees, `--internal` for a note | [desk.md](references/desk.md) |
| "What have I been told?" | `inbox`, `watch TYPE ID` | [automation.md](references/automation.md) |
| "Search the knowledge base" | `kb search QUERY` (meaning), `list kb_article search=` (words) | [desk.md](references/desk.md) |
| "What should I do next (software)?" | `factory actions`; `release readiness ID` | [factory.md](references/factory.md) |
| "Ship / deploy / roll back a release" | `release changelog\|publish\|deploy`, `environment ID rollback` | [factory.md](references/factory.md) |
| "Close tickets from commit messages" | `update forge_repo ID close_tickets_on_push=true`, Push trigger on the forge webhook; `Closes T-12` on the default branch; `list ticket_commit ticket_id=12` | [factory.md](references/factory.md) |
| "Connect a forge / let an agent work bugs" | `create forge` + `forge settings` + `forge_repo` + `forge_rule` | [factory.md](references/factory.md) |
| "What are the coding runs costing?" | `runs`, `budgets` | [factory.md](references/factory.md) |
| "Set up a price feed / push account data" | `create data_source`, `feeds sync\|push --wait` | [feeds.md](references/feeds.md) |
| "What is X worth / where is it cheapest?" | `market quote`, `market deals\|browse\|instrument` | [market-data.md](references/market-data.md) |
| "Alert me when a price drops" | `create alert_rule ...`, `market alerts evaluate --dry-run` | [market-data.md](references/market-data.md) |
| "Push my price/deal alerts to my phone (gotify)" | `create alert_rule kind=deal ...`; `create webhook format=gotify events=alert_hit.created ...`, `webhook token ID < file` | [market-data.md](references/market-data.md), [automation.md](references/automation.md) |
| "How many X do I have, and on whom / in which bank?" | `--format json market instrument SOURCE_ID KEY` → `.holdings` | [market-data.md](references/market-data.md) |
| "What does X cost on every realm?" | `--format json market instrument SOURCE_ID KEY` → `.venues` (every source's realms, cheapest first) | [market-data.md](references/market-data.md) |
| "Where do I log in next / what do my accounts hold?" | `accounts attention`, `accounts inventory`, `accounts pnl` | [accounts.md](references/accounts.md) |
| "Find and record an arbitrage" | `arbitrage scan`, `arbitrage record N ...`, `arbitrage close` | [arbitrage-scan.md](references/arbitrage-scan.md) |
| "What do my crafts make? / plan my flips" | `arbitrage crafting buy_realm=... sell_realm=...`; `arbitrage plan [reprice=1]`, `arbitrage plan export tsm` | [arbitrage-scan.md](references/arbitrage-scan.md) |
| "Import my professions' recipes" (WoW) | `act data_source ID import_recipes professions="..." skill_tier="..." max_recipes=500 create_products=true venture_id=N`; `act data_source ID set_venue_fees` | [feeds.md](references/feeds.md) |
| "Keep a list of items / bag flips and check them" | `POST /api/v1/market/watchlists/add {"data_source_id":N,"key":"...","list":"Bag flips"}`; `market deals watchlist=ID`; `market watchlist ID` | [market-data.md](references/market-data.md) |
| "Keep favourite recipes and price just those" | `POST /api/v1/arbitrage/recipe-lists/add {"recipe_id":N,"list":"Favourites"}`; `arbitrage crafting recipe_list=ID` | [arbitrage-scan.md](references/arbitrage-scan.md) |
| "What can this character craft for profit?" (WoW) | `arbitrage crafting character="Name-Realm" profession=Tailoring expansion="Khaz Algar" min_profit=100` | [arbitrage-scan.md](references/arbitrage-scan.md) |
| "Import the recipes my characters know" (WoW, TSM) | `tsmctl venture recipes`, or `act data_source ID import_recipes recipes="$(cat recipes.json)" create_products=true venture_id=N` | [feeds.md](references/feeds.md) |
| "Craft from a recipe / what is a recipe's margin?" | `act recipe ID craft times=N`; `report recipe_margin` | [market-production.md](references/market-production.md) |
| "Log a farming session / track a goal" | `session` + `session_yield`, `act session ID post`; `goal`, `report goal_progress` | [sessions-goals.md](references/sessions-goals.md) |
| "What is on this week / put a meeting in the diary" | `calendar show view=week`; `create event ...`, `event_agenda_item`, `event_attendee`; read `notes` | [planner.md](references/planner.md) |
| "Remind me before the meeting / what did the offsite cost" | `update event ID remind_minutes=30`; `budget=`, expenses with `event_id`; `calendar remind` | [planner.md](references/planner.md) |
| "My calendar in org-agenda" | `calendar org from=… to=… > file.org`, or GET `/calendar.org` with a token | [planner.md](references/planner.md) |
| "Where do the goals stand / the roadmap" | `roadmap` (or `goal_id=N`); `/roadmap` page | [planner.md](references/planner.md) |
| "Run X every day / when Y changes" | a pod in `automations.pod` or cron calling the sweep | [automation.md](references/automation.md) |
| "Tell another system when records change" | `create webhook`, `webhook secret`, `webhook test` | [automation.md](references/automation.md) |
| "Replay retained business outcomes" | `update webhook ID business_events=true`; `GET /api/v1/business-events?organization_id=N&after=CURSOR` (owner/admin) | [automation.md](references/automation.md) |
| "Approve what an agent proposed" | `GET /api/v1/confirmations`, `POST .../approve\|reject` | [api.md](references/api.md) |
| "Give an AI agent access" | a token + `venturectl mcp` (writes staged) | [cli.md](references/cli.md) |
| "Connect grok / a claude.ai connector (Remote HTTPS MCP)" | URL `https://HOST/mcp`, header `Authorization: Bearer vk_...`, Client ID empty; writes staged unless `mcp.apply_writes` | [cli.md](references/cli.md) |
| "Add a user / token / membership" | `create user ... password=`, `/account/tokens`, `organization_membership` | [platform.md](references/platform.md) |
| "Turn a module on/off / what is configured?" | `modules:` in config; `GET /api/v1/settings` | [platform.md](references/platform.md) |
| "Back up / verify a restore" | `backup run\|verify\|restore-drill` | [operations.md](references/operations.md) |
| "Why is the market store so big / shrink it" | `feeds upkeep-status ID`, `feeds upkeep ID [rebuild=1] --wait` | [feeds.md](references/feeds.md) |
| "Scrape it with Prometheus" | `metrics.access`, a token with `scopes=metrics`, `GET /metrics` | [operations.md](references/operations.md) |
| "Share records with another server" | `federation '{"action":...}'` | [operations.md](references/operations.md) |
| "Add a venture type / provider / plugin" | YAML type, `*.plugin.yaml`, `plugins list` | [plugins.md](references/plugins.md) |
| "Print a receipt" | `print payment\|invoice ID [PRINTER]` | [platform.md](references/platform.md) |
| "Show me this email before it goes" | `mail preview KIND ID` or `/mail/preview/KIND/ID`; *Send me a test* mails only you | [mail.md](references/mail.md) |
| "Call or text this contact" | `POST /api/v1/telephony/call` with `contact_id` (rings the extension first); `POST /api/v1/contacts/ID/texts` needs recorded text consent; STOP holds until START | [data-model-crm.md](references/data-model-crm.md) |
| "One thread for this customer's mail, texts and calls" | `/conversations`; a reply stays in the channel it arrived on | [data-model-crm.md](references/data-model-crm.md) |
| "Why did this campaign bounce, and who opened it?" | `GET /api/v1/marketing/sends/ID/report`; provider feed is `POST /hooks/deliverability/ORG/generic` with the organization's signing secret | [outreach.md](references/outreach.md) |

## Output Format

- Answers to questions: say what VENTURE does and why, naming the module,
  record type, verb or route, and the guide or `docs/*.org` file it comes
  from. Distinguish what the live server showed from what the docs say.
- Changes: show the exact commands or requests run, then what the server
  answered -- the record id, the confirmation id for a staged write, the
  notes of a sweep or run, the exit code of a refusal -- in plain words.
- Figures: quote `.formatted` money with its currency, one figure per
  currency, and the period and organization they cover.

## Examples

### Example: "How did each venture do last quarter, and record the $40 the Bellhaven customer just paid on INV-5?"

```bash
venturectl health                                    # {"status":"ok","version":"0.6.0",... "staged_writes":true}
venturectl report ventures last_quarter organization_id=1
venturectl -f json list invoice number=INV-5 | jq '.records[0] | {id, status, company_id}'
#   {"id": 5, "status": "sent", "company_id": 8}
venturectl describe payment                          # customer_id, invoice_id, amount, date, method ...
venturectl create payment customer_id=8 invoice_id=5 'amount=40 USD' date=2026-09-25 \
    method=transfer external_id=bank-2026-09-25-01
venturectl get invoice 5 -f json | jq -r .status     # partially_paid
```

Reply: the per-venture revenue, expenses and profit for the quarter (one
row per venture per currency), then "Recorded payment #2 of 40.00 USD
against INV-5; the invoice is now partially paid." A direct `update invoice
5 status=paid` would have been refused (exit 8): paid states come from
settlement.

### Example: the same receipt proposed for approval over raw HTTP

```bash
curl -s -X POST -H "Authorization: Bearer $VENTURE_TOKEN" -H 'Content-Type: application/json' \
  -d '{"customer_id":8,"invoice_id":5,"amount":"40 USD","date":"2026-09-25","method":"transfer"}' \
  "$VENTURE_SERVER/api/v1/payment?stage=1"
# 202 {"status":"awaiting_approval","staged":true,"confirmation":{"id":"6eb8c494...",...}}
```

Reply: "Nothing is recorded yet: it is waiting for approval as 6eb8c494
(approve with POST /api/v1/confirmations/6eb8c494.../approve)."

### Example: "Why did my expense not get the vendor I set?"

`venturectl describe expense` shows the field is `vendor`; the command used
`vendor-name=...`, which the API dropped silently. Re-run `update expense ID
vendor="Hosting Co"` and check `get expense ID`.

## Constraints

- Never open the database, a series store or `automations.pod` behind the
  server's back; every business write goes through the API.
- Never guess field names, enum values, report options or action
  parameters; never present a staged, proposed, dry-run or drafted result as
  done.
- Never put tokens, passwords or secrets in argv, record fields, logs or
  replies; never ask the operator to paste one into chat.
- Never run irreversible operations (publish, purge, bulk delete, merge,
  activation, approval of a marketing send, printing) without the operator's
  explicit go-ahead; prefer `--stage` and dry runs.
- Never retry an `uncertain` mail, a lost-response write or a failed
  approval blindly; read the current state first.
- Configuration (modules, allowlists, `plugins.allow_exec`,
  `forge.runs_enabled`) is the operator's file and restart, not an API call;
  say so instead of inventing an endpoint.
- This skill includes late fees, home services, and marketing, sales,
  phone and text through `e549807a`; the full-system inventory remains
  `9c97a87a`. When the live server disagrees, trust the server's generated
  answers and say the skill is behind.
