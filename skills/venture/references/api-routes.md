# API route index

Read this to find the HTTP route for a module operation or a `venturectl`
verb. Every route below is under `/api/v1` unless it starts with another
path, takes the auth in [api.md](api.md), and answers the error shape there.
`:type` routes work for every record type; everything else is a service
operation the generic routes cannot express. Extracted from the source at
the skill baseline -- `grep -rhoE 'HTMX_METHOD_[A-Z]+, *"/api/v1/[^"]*"' src`
in the repository lists today's.

## Platform and generic

| Route | Purpose | venturectl |
|---|---|---|
| `GET /health` (no auth) | build capabilities | `health` |
| `GET /ready` (no auth) | 200, or 503 while the database is away | -- |
| `GET /metrics` -- at the root, not under `/api/v1` | Prometheus text: process, HTTP, feeds, stores, upkeep, alert hits. Off by default (404); `metrics.access` = `loopback` (no forwarding headers), `token` (API token with scope `metrics`, or owner) or `loopback_or_token` | -- |
| `POST /mcp` -- at the root, not under `/api/v1` | MCP (Streamable HTTP, JSON replies, stateless) for remote agents: the `venturectl mcp` tools, run as the caller. `Authorization: Bearer` only (a session cookie is refused; 401 + `WWW-Authenticate`); writes staged unless `mcp.apply_writes`; `mcp.enabled: false` makes it 404. `GET`/`DELETE /mcp` are 405 | -- |
| `GET /schema`, `/schema/:type` | types, fields, actions | `types`, `describe` |
| `GET /modules` | modules, state, reasons | `modules` |
| `GET /settings` | resolved configuration, secrets redacted | -- |
| `GET /plugins` | loaded plugins (owner) | `plugins list` |
| `GET /venture-types`, `/venture-types/:name` | declarative types and fields | -- |
| `GET /automations` | engine state and pods | -- |
| `POST /tokens` | mint a token (session) | -- |
| `GET /palette?q=` | command-palette search | -- |
| `GET\|POST\|PATCH\|PUT\|DELETE /:type[/:id]`, `POST /:type/:id/restore`, `POST /:type/bulk`, `POST /:type/:id/actions/:action` | generic records | `list get create update delete restore bulk act` |
| `GET /confirmations`, `POST /confirmations/:id/approve\|reject` | the staging queue | -- (approve over HTTP) |
| `GET /links/:type/:id`, `POST /links` | record links | `links`, `link` |
| `GET /activity/:type/:id` | a record's timeline | `activity TYPE ID` |
| `GET /inbox`, `POST /inbox/read` | notifications | `inbox`, `inbox read` |
| `POST /watch`, `GET /watching/:type/:id` | follow a record | `watch`, `unwatch` |
| `GET /comments?subject_type=&subject_id=`, `GET /comments/:id`, `POST /comments`, `PATCH\|PUT\|DELETE /comments/:id`, `GET /comments/mentions`, `POST /comments/preview` | discussions | `comments ...` |
| `GET /reports`, `GET /reports/:name` (`?format=csv`) | reports | `report` |
| `GET /dashboards`, `/dashboards/:slug`, `/dashboards/:slug/export`, `POST /dashboards/import`, `POST /dashboards/from-template`, `GET /widget-kinds`, `GET /dashboard-templates` | dashboards | `dashboards`, `dashboard ...` |
| `GET /webhooks`, `POST /webhooks/:id/test`, `POST /webhooks/:id/secret`, `POST /webhooks/:id/token` (`{"token"}`, gotify/ntfy) | webhooks out (owner; hosted: that business's owner) | `webhooks`, `webhook ...` |
| `GET /business-events?organization_id=N&after=0&limit=100` | retained business outcomes (organization owner/admin); saves no acknowledgement | -- |
| `GET /printers`, `GET /printers/:name/status`, `POST /printers/:name/test`, `POST /print/:type/:id` | receipt printers | `printers`, `print` |
| `POST /federation` | federation operations (owner) | `federation JSON` |
| `GET /account-identity/:id` | hosted organization identity check | -- |
| `PUT`/`DELETE /account/avatar`, `PUT`/`DELETE /users/:id/avatar` (owner for another account); body is the raw image or multipart `file`; PNG/JPEG/WebP, 5 MB, 4096 px a side; 422 names the refusal, 501 without image support. `GET /avatar/:id/:size` at the root (32, 64, 96, 192): 404 unless the reader may see that person's name. Comment rows carry `avatar_url` (null = draw `author_initials`) | profile pictures (docs/avatars.org) | -- |

## Desk, KB, factory, forge

| Route | venturectl |
|---|---|
| `GET /tickets/:id/sla`, `POST /tickets/:id/macro`, `POST /tickets/:id/worklog` | `ticket ID sla\|macro\|worklog` |
| `POST /tickets/:id/triage` (`{"apply":true}`), `GET /tickets/:id/summary`, `POST /tickets/:id/draft` | `ticket ID triage\|summary\|draft` |
| `POST /sla/sweep`, `GET /sprints`, `GET /sprints/:id` | `sprints`, `sprint ID` |
| `POST /incidents/:id/ticket`, `POST /incidents/:id/postmortem` | `incident ID ticket\|postmortem` |
| `GET /runs?state=`, `GET /budgets` | `runs`, `budgets` |
| `POST /runs/external` (`ticket_id`, `provider`, `model`, `branch`, `prompt`; honours `Idempotency-Key`; 409 when a hard-stop budget is spent), `PATCH /runs/external/:id` (`state`, `cost` with its currency, tokens, `summary`; 409 once finished): work done by an outside runner | -- |
| `GET /kb/search?q=`, `POST /kb/:id/sync\|reindex\|import`, `GET /kb/:id/export`, `POST /kb/crossref/:type/:id`, `POST /kb/from/:type/:id` | `kb ...` |
| `GET /factory`, `GET /factory/actions`, `GET /factory/briefing` | `factory [actions\|briefing]` |
| `GET /releases/:id/readiness`, `POST /releases/:id/changelog\|publish\|deploy\|notes` | `release ...` |
| `GET /milestones/:id/forecast`, `POST /environments/:id/rollback`, `POST /builds/:id/ticket\|triage` | `milestone`, `environment`, `build` |
| `POST /forge/:id/settings` (JSON operation), `POST /forge/:id/verify`; retired `token`, `webhook-secret` | `forge settings\|verify` |
| `/hooks/forge/:id` (no session; HMAC) | -- |

## Money in, money out

| Route | venturectl |
|---|---|
| `POST /invoices/compose`, `POST /quotes/compose` | `compose invoice\|quote JSON`; API `organization_id` selects the business; a sent quote's reply has `acceptance_url` when `server-base-url` is set |
| `POST /invoices/:id/send`, `POST /invoices/:id/resend`, `POST /invoices/:id/checkout` | (mail) `invoice checkout ID`; resend is the changed-invoice email |
| `POST /quotes/:id/:action` (send, accept, decline, revise, remind, start-subscription) | `quote ACTION ID` |
| `POST /invoice/:id/actions/remind` (editor, stageable) | `act invoice ID remind` |
| `POST /deals/:id/move`, `POST /deals/:id/quote` | `deal move\|quote` |
| `POST /deals/:id/move` also takes `version` (the board's drag; stale is 409); `GET /deals/board.js` | -- |
| `POST /leads/:id/:action` (convert, reassign, reroute, rescore, ai_score) | `lead ...`, `leads ...` |
| `POST /lead_score_proposals/:id/accept\|dismiss` (AI score proposal; docs/leads.org) | -- |
| `GET /mail_accounts/:id/oauth/start`, `GET /mail/oauth/callback`, `POST /mail_oauth_providers/:id/client` (token mailbox sign-in) | -- |
| `POST /interactions/:id/reply` (`{"body"}`; threaded reply through the outbox) | -- |
| `POST /telephony/call` (`contact_id`, `deal_id` or `ticket_id`; rings the caller's extension first; docs/telephony.org) | -- |
| `POST /contacts/:id/texts` (`body`, optional `hosted_image_id`), `POST /contacts/:id/text-consent` (`granted`, `evidence`) | -- |
| `GET`/`POST /organizations/:id/settings/telephony` (owner/admin: lines, webhook address shown once, extensions, quiet hours, recording links) | -- |
| `GET`/`POST /hooks/telephony/:token` (provider webhook; no session; token, allowed senders, signature where offered; idempotent) | -- |
| `POST /api/v1/telephony/call`, `GET`/`POST /api/v1/contacts/:id/texts`, `POST /api/v1/contacts/:id/text-consent`, `POST /api/v1/telephony/run?organization_id=` | -- |
| `GET /conversations` (`view` mine/unassigned/all, `status`, `channel`), `GET /conversations/:id`, `POST /conversations/:id/assign\|status\|reply`, `GET /contacts/:id/conversation` (one inbox; docs/inbox.org) | -- |
| `GET /api/v1/conversations`, `GET /api/v1/conversations/:id` (conversation, `items`, `reply_channel`), `POST /api/v1/conversations/:id/assign` (`{"owner_id"}`), `/status` (`{"status"}`), `/reply` (`{"body","channel"}`), `GET /api/v1/contacts/:id/conversation` | -- |
| `GET`/`POST /organizations/:id/settings/webchat` (owner/admin), public `GET`/`POST /webchat/:token`, `GET`/`POST /webchat/c/:token`, `GET /webchat/c/:token/messages?after=`, `GET /webchat.js` (no session, no cookie; rate-limited) | -- |
| `GET`/`POST /organizations/:id/settings/workflows` (owner/admin: every workflow setting from the registry, `action=set\|reset`, `key`, `value`), `GET /api/v1/workflow-settings?organization_id=`, `GET`/`PUT /api/v1/workflow-settings/:key` (`{"value"}` or `{"reset": true}`; 422 refused value, 404 unknown key; docs/settings.org). Not `/api/v1/settings`, which is the install configuration | `settings list\|get\|set\|reset` |
| `POST /billing/start`, `POST /billing/renew-sweep\|dunning-sweep`, `POST /customer_subscriptions/:id/:action` (renew, change, change-seats, cancel, pause, resume, mark-payment-failed, recover); metered use is `POST /usage_record` | `billing ...` |
| `POST /vendor_bill/:id/:action` (approve, pay, void), `POST /payables/pay` | `bill ...`, `bill pay-bulk` |
| `POST /purchase_order/:id/:action`, `POST /sales_order/:id/:action` | `purchase ...`, `sales-order ...` |
| `POST /supplier_portal/invite`, `POST /customer_portal/invite` | `supplier invite` |
| `POST /customers/health/sweep`, `GET /headline` (`?format=csv`) | `customers health-sweep` |
| `POST /commerce/import` | `commerce import` |
| `GET /sales-tax/export` | `sales-tax export` |
| `/webhooks/stripe/:connection_id` (no session; signature) | -- |
| `GET`/`POST /organizations/:id/stripe/connect` (owner/admin; POST body is the four HTTPS URLs `return_url`, `refresh_url`, `success_url`, `cancel_url`, plus optional `prefill`) | Connect with Stripe in test or live (`sk_` or `rk_` with `pk_`): state `not_connected`/`needs_more`/`ready`, mode `connect`, `keys` or null; module off: GET is `not_connected`, POST is 404; a missing business is 404; the other mode is 409 |
| `POST /webhooks/stripe/connect` (no session; platform Connect signature; before `/:connection_id`) | -- |

## The books

| Route | venturectl |
|---|---|
| `POST /journals/post` (header + lines), `POST /journals/:id/post` | `act journal 0 create_and_post`, `journal post ID` |
| `POST /post/backfill` | `post backfill` |
| `POST /fixed_assets/:id/:operation` (place-in-service, dispose, write-off), `POST /assets/run-period`, `/assets/run-tax-period` | `asset ...`, `assets run-period` |
| `POST /close/open`, `POST /close/:id/:action`, `GET /close/:id/pack` | `close ...` |
| `POST /accounting_cutovers/preview\|csv`, `POST /accounting_cutovers/:id/:action`, `GET /accounting_cutovers/template/:section` | `cutover ...`, `act accounting_cutover` |
| `POST /books_imports/preview` (`zoho_books` CSVs or a `quickbooks_online` manifest), `POST /books_imports/:id/import\|reconcile\|activate\|rollback_preflight\|rollback`; pages `/books-import/quickbooks` (Connect) and its `/connect`, `/callback` | `books preview\|import\|reconcile\|activate\|rollback` |
| `POST /accounting_setups/preview`, `POST /accounting_setups/:id/:action` | -- |
| `GET /accounting/home` | `accounting` |
| `POST /bank_accounts\|bank_statements\|bank_transactions\|bank_rules/:id/:action`, `POST /reconciliation/suggest`, `POST /reconciliation/auto` (the automatic sweep: apply >= auto band, check list >= review band) | `bank ...`, `reconcile suggest`, `reconcile auto` |
| `POST /bankfeed/:id/sync` | `bankfeed sync ID` |
| `POST /capture`, `POST /capture/:id/:action` | `capture ...` |
| `GET /capture`, `GET`/`POST /capture/file`, `GET /capture/items/:id`, `GET /capture/items/:id/photo`, `POST /capture/items/:id/file-as` (site root, session) | owner snap, preview and file-as |
| `POST /expense_claim/:id/:action` | `claim ...` |
| `POST /payroll/import`, `POST /payroll_run/:id/:action` | `payroll ...` |
| `POST /tax-filings/prepare`, `POST /tax-filings/:id/:action` | `tax-filing ...` |
| `GET /tax-filings/preview`, `POST /tax-filings/prepare` (site root, session): the owner's page picks named choices, previews without saving, then prepares | -- |
| `POST /contractor-tax/prepare`, `POST /contractor-tax/:id/:action`, `GET /contractor-tax/:id/export` | `contractor-tax ...` |
| `GET /budget_reports?period=&kind=` | `budget vs-actual\|forecast` |
| `POST /equity/post` | `equity KIND AMOUNT` |
| `GET /group/reports?period=&report=` | `group income\|balance\|trial` |
| `POST /accounting_backups/export`, `POST /report_pack/:id/deliver` | `report packs deliver ID` |

## CRM, mail, calendar

| Route | venturectl |
|---|---|
| `GET /activities` (`.ics`), `POST /activities/:id/:action`, `POST /activities/sweep` | `activity complete\|list` |
| `POST /sequence/:id/enroll`, `POST /sequence_enrollment/:id/:action` (pause, resume, exit, goal), `POST /sequences/run` | `sequence ...` |
| `POST /crm_imports/preview`, `POST /crm_imports/:id/:action` | `crm preview\|import\|activate\|rollback` |
| `GET /api/v1/marketing/domain-health?organization_id=&domain=&selector=` (owner/admin: SPF, DKIM, DMARC), `POST /api/v1/marketing/feedback-secret` (owner/admin: seal the feed's signing secret, shown once), `GET /api/v1/marketing/sends/:id/report` (counts and click map); pages `/marketing/deliverability`, `/marketing/sends/:id/report`; public `POST /hooks/deliverability/:org/:provider` (no session: the signed bounce and complaint feed, refused without the organization's secret) | -- |
| `POST /mail/:action` (send, test, deliver, connect), `POST /mail_messages/:id/retry`, `POST /mail/sync`, `POST /mail_accounts/:id/sync`, `POST /mail_unmatched_senders/:id/create_contact\|dismiss`, `GET /mail/preview/:kind/:id` (owner/admin: the email a sender would queue, with its checks; `kind=message` for a queued row). `connect` body is exactly `{"organization_id","from"}` (owner/admin; the relay is the operator's one plaintext endpoint; 409 when it is missing, not unique, or a different transport is already bound; 404 for an unknown business) | `mail ...`, `mail preview KIND ID` |
| `GET /email-design`, `GET /email-design/:id` (builder, owner/admin), `POST /email-design/new\|images\|logo-ask/dismiss`, `POST /email-design/:id/blocks\|brief\|edit\|undo`, public `GET /i/:org/:file` (hosted image, no cookie) | `act mail_template design_email\|edit_design\|undo_design\|rebuild_designs` |
| `POST /calendar/sync` | `calendar sync` |
| `GET /calendar` (`view`, `date`, `from`, `to`, `kind`, `venture_id`, `assignee=me`, `done`, `organization_id`; API also `on=YYYY-MM-DD` with `time_zone`, together); the same answer as the page `/calendar`, the feed `/calendar.ics` and the org-agenda file `/calendar.org`, all three at the site root, not under `/api/v1` | `calendar show [k=v ...]`, `calendar org [k=v ...]` |
| `POST /mail_accounts/:id/connector` | rotate a booking reply mailbox's sealed password |
| `POST /calendar/reminders` (editor): the event reminder sweep, `{"reminded": N}` | `calendar remind` |
| `GET /roadmap` (`goal_id`, `venture_id`, `from`, `to`, `done`, `organization_id`): goals, milestones and epics with progress; the page is `/roadmap` | `roadmap [k=v ...]` |

## Market data, accounts, arbitrage (answer for `organization_id`)

| Route | venturectl |
|---|---|
| `GET /feeds`, `GET /feeds/due`, `GET /feeds/:id/runs`, `GET /feeds/:id/venues` (`?stale_after=`), `POST /feeds/:id/sync`, `POST /feeds/:id/push` (`application/x-ndjson`, `?wait=1`), `GET /feeds/:id/upkeep` (running, last result, sizes), `POST /feeds/:id/upkeep` (`?rebuild=1`; admin; 202) | `feeds ...` |
| `GET /market/quote`, `POST /market/promote`, `GET /market/browse\|find\|deals\|venues`, `GET /market/i/:source/*`, `GET /market/history/:source/*` (`?venue=&range=24h\|7d\|14d\|90d\|all&compare=region\|VENUE`; the instrument page's price history alone), `GET /market/watchlists[/:id]`, `POST /market/watchlists/add` (`{"data_source_id", "key", "list": NAME \| "list_id"}`: promotes, finds or makes the list, adds once; 201/200 `{list_id, entry, created_list, created_entry}`), `POST /market/watchlists/remove` (`{"entry_id"}`), `GET /market/alerts`, `POST /market/alerts/:id/evaluate` | `market ...`; lists also `create watchlist_entry` |
| `GET /accounts`, `GET /accounts/inventory`, `GET /accounts/pnl`, `GET /accounts/:source/*` (each takes `show_ignored`) | `accounts ...` |
| `GET /arbitrage/scan\|registries\|export\|calc`, `POST /arbitrage/record` | `arbitrage ...` |
| `GET /arbitrage/crafting` (crafting question: `recipe_category_id`, `buy_realm`, `sell_realm`, `venue_group`, `units`, `recipe_list`, ...) | `arbitrage crafting` |
| `GET /arbitrage/recipe-lists` (`{recipe_lists: [{id, name, entries}]}`), `GET /arbitrage/recipe-lists/:id` (the crafting answer for that list), `POST /arbitrage/recipe-lists/add` (`{"recipe_id", "list": NAME \| "list_id"}`), `POST /arbitrage/recipe-lists/remove` (`{"entry_id"}`) | `arbitrage crafting recipe_list=ID`; `list\|create recipe_list\|recipe_list_entry` |
| `GET /arbitrage/plan` (`?reprice=1`), `GET /arbitrage/plan/export?format=csv\|tsm`, `POST /arbitrage/plan/remove` (`{"trade_id": N}`) | `arbitrage plan [export\|remove]` |

## Public routes (no session; their own guard)

`/login` (+ `/login/mfa`), `/f/:token` (lead capture), `/q/:token` and
`/q/:token/accept` (quote acceptance), `/portal/:token` (customer portal,
own subscriptions only), `/supplier/:token` (supplier portal), `/pay/:token` (the customer's
invoice page; POST pays) and `GET /pay/:token/checkout` (the invoice
email's Pay now button, straight to Stripe Checkout; a paid or voided
invoice says so, anything else unknown is 404),
`/book/:slug` (booking page), `/t/o/:token.gif`, `/t/c/:token/:n`,
`/sequences/u/:token` (sequence one-click stop; GET is the form) and
`/marketing/t|u/...` (tracking and unsubscribe), `/attribution.js` and
`/attribution/:site/:operation`, `/hooks/hosted/:site/:connection`,
`/federation/v1/identity|request` (signed), `/docs`. The web UI's own pages
(`/e/TYPE`, `/e/TYPE/ID`, `/e/TYPE/import`, `/e/TYPE/export`, `/tickets`,
`/books`, `/market/...`) need a session and are not an API.

## Hosted provisioning

| Route | Purpose | venturectl |
|---|---|---|
| `POST /hosted/signups` | trusted workspace service creates or links a business owner idempotently | -- |
| `GET /hosted/owner?issuer=&subject=` | trusted workspace service reads the business that sign-up made for that provider subject (earliest receipt; names from the receipt; business name and email live; no-store) | -- |
| `POST /account/identity-link` | signed-in local member links provider identity | -- |
| `GET /account-authority` | explicit active memberships and bounded site permissions | -- |
| `POST /hosted/billing/subscriptions` | trusted idempotent business-to-plan binding | -- |
| `POST /hosted/billing/enroll` | thirty-day setup window, no invoice and no charge before go-live | -- |
| `POST /hosted/billing/switch-preview` | owner (or trusted service) previews a plan switch from the next bill; writes nothing | -- |
| `POST /hosted/billing/switch` | owner confirms (`accepted: true`); change at period end, no charge, no proration | -- |
| `GET /organizations/:id/invitations` | the owner's invitations with state and delivery | -- |
| `GET /organizations/:id/members?q=&limit=&offset=` | who a ticket there may be assigned to: `{total, count, limit, offset, records: [{username, display_name}]}`, `q` case-insensitive in either name, `limit` 1-500 (20); 404 unless the caller may read that organization | -- |
| `GET /organizations/:organization_id/hosted-areas?types=` | the asked area types this caller may open; a missing or oversized list is 422; a type whose list is 403 or 404 is left out; a type that was not asked is absent. `unpaid` follows `invoice`. `receivables` and `dunning_worklist` follow that report existing. `calendar` follows `event` | -- |
| `POST /organizations/:id/invitations` | owner invites to their business; sent in the business's own mail | -- |
| `POST /organizations/:id/invitations/:invitation/resend` | new link, old one dies; same key sends nothing | -- |
| `POST /organizations/:id/invitations/:invitation/revoke` | link never accepts; unsent mail cancelled | -- |
| `POST /hosted/billing/prepay` | frozen 24-month prepaid terms, no invoice until publication | -- |
| `POST /hosted/billing/setup` | hosted saved-method setup, no charge | -- |
| `POST /hosted/billing/change-card` | hosted Setup for a new card; the old card is charged until Stripe confirms the new one | -- |
| `POST /hosted/billing/publish` | record first go-live (`published_at` optional, stored once as `go_live_at`); may start the first charge | -- |
| `POST /hosted/billing/first-charge` | first collection only at publication; unpublished and past `expires_at` is `expired` with no invoice | -- |
| `POST /hosted/billing/cancel` | unpublished and uninvoiced cancels free immediately; otherwise period end | -- |
| `POST /hosted/billing/money-back` | within 30 days of go-live, cancel now and refund settled card payments | -- |
| `POST /hosted/billing/guarantee` | one-time capped account credit from a retained measurement | -- |
| `GET /hosted/billing/:organization_id/made-back` | won, invoiced and overlap since go-live | -- |
| `GET /hosted/billing/:organization_id/notifications` | owner notification facts, no payment credentials | -- |
| `GET /hosted/billing/:organization_id` | business plan, balance, own Stripe status and card on file (brand, last four, expiry) | -- |
| `GET /hosted/billing` | staff billing overview | -- |
| `POST /hosted/schedule-tokens/:id/rotate` | replace that business's `lightsite:schedule` token; secret once | -- |
| `POST /hosted/schedule-tokens/:id/revoke` | deactivate that business's schedule tokens | -- |
| `POST /hosted/bookings/:id/move` | trusted workspace service moves a confirmed booking (`:id` is its meeting) for the business owner: body `{"organization_id", "starts_at"}`, an offered start; keeps the booked length and queues no mail (the caller sends the letter); 200 `{"starts_at", "ends_at"}`, 404 not that business's booking, 409 slot taken or not confirmed, 422 bad body or time; the 200 also carries `booking`, the signed booking hook object at the new time | -- |
| `POST /hosted/bookings/:id/cancel` | trusted workspace service cancels a confirmed booking (`:id` is its meeting) for the business owner: body `{"organization_id"}`; the customer cancel's records, no mail queued (the caller sends the letter); 200 `{"booking"}` (state `cancelled`), also for a booking already cancelled (a safe retry), 404 not that business's booking, 409 neither confirmed nor cancelled, 422 bad body | -- |
| `GET /hosted/departure/:organization_id` | trusted service reads leaving state: `state` `active`/`closing`/`closed`/`purged` and `left_at`, `returned_at`, `purged_at` (ISO 8601 or null); 401 anonymous, 403 any other token, 404 unknown organization | -- |
| `POST /hosted/departure/:organization_id/:action` | trusted service, no body: `leave`, `close`, `return`, `purge`. 200 the same object (a repeat writes nothing); 409 the wrong state; 410 purged or past six calendar months from `left_at`; 404 any other action. A generic organization update cannot change these four fields | -- |
| `GET /marketing_consent/current` | current marketing permission for one address (viewer, no-store) | -- |

Hosted browser authentication (not bearer API routes): `GET /auth/hosted/start`
accepts a local `return_to` path; `GET /auth/hosted/callback` consumes the
browser-bound authorization response. These routes are opt-in through
`hosted.identity_browser_client`, use the signup identity link and never
create accounts. Owners follow record links or **Continue with your hosted account**.

## Home-services visits

| Route | Purpose | venturectl |
|---|---|---|
| `POST /job/:id/actions/assign` | assign technician (`user_id`, `lead`) | `act job ID assign` |
| `POST /job/:id/actions/on_the_way` / `arrive` / `complete` / `invoiced` / `cancel` | job transitions; invoiced accepts optional `invoice_id` | `act job ID ACTION` |
| `POST /maintenance_plan/:id/actions/book` | book visit and advance due date | `act maintenance_plan ID book` |
| `GET /jobs/day?date=YYYY-MM-DD&tech=ID` (root web route) | ordered technician day; `tech=all` or current user by default | generic job queries |
| `GET /jobs/visits` (root web route) | visits due within thirty days or overdue | generic maintenance-plan queries |

All five jobs types use generic CRUD and schemas; no separate CLI verbs.
See [jobs.md](jobs.md).

## Late fees

| Route | Auth | Notes |
|-------|------|-------|
| `GET /late-fees` | admin page | settings, schedules, pauses |
| `GET /late-fees/queue` | admin page | proposed and awaiting-notice fees, bulk approve/skip |
| `POST /late-fees/decide` | admin form | `ids` (repeated), `decision`, `reason` |
| `POST /late-fees/:id/:verb` | admin form | `approve`, `skip`, `skip-notice`, `waive` (`reason`, `note`) |
| `POST /late-fees/pause` | admin form | `scope`, `id`, `until`, `reason`, `resume=1` |
| `GET /invoices/:id/late-fees` | admin page | the preview timeline |
| `POST /api/v1/late_fee/:id/actions/{approve,skip,skip_notice,waive}` | editor | stageable |
| `POST /api/v1/late_fee/0/actions/decide` | editor | type-level, `organization_id`, `ids` |
| `POST /api/v1/{invoice,company,late_fee_setting}/:id/actions/pause_late_fees` | editor | stageable; `resume_late_fees` too |
| `POST /api/v1/invoice/:id/actions/late_fee_preview` | editor | writes nothing |

## Household browser view and reports

`GET /view/venture/:id` and `GET /view/venture/all` are authenticated browser
routes outside `/api/v1`. They change navigation, not accounting/access scope.
The existing `/api/v1/reports/:name` API serves `budget_envelopes`,
`household_subscriptions`, `net_worth`, `debt_payoff`, and `savings_goals`.
`GET /api/v1/budget_reports?kind=envelopes&period=YYYY-MM` also serves envelopes.
See [household.md](household.md) for supported periods and forecast assumptions.
