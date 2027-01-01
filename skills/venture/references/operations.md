# Operating an install: backups, federation, hosted workspaces, maintenance

Read this for scheduled backups, verification and restore drills,
federation and offline working copies, hosted (tenant) workspace
administration, operator-only server commands, HTTP transport limits and
`/metrics`.
Users, configuration and providers are in [platform.md](platform.md).
Sources: `docs/backup.org`, `docs/backup-retention.org`,
`docs/federation.org`, `docs/hosted-workspaces.org`,
`docs/tenant-operations.org`, `docs/tenant-recovery.org`,
`docs/integration-key-maintenance.org`, `docs/configuration.org`.

## Backups (module `backup`)

A `backup_schedule` is an ordinary record: `scope` (`organization` -- a
version 4 accounting snapshot of its own organization -- or `installation`
-- the whole database), `schedule` (`daily` or five UTC cron fields; empty
for manual), `retention` (0 = `backup.retention`, 7), `destination` (empty
= `backup.directory` under the state directory), `verify`. There is no
background thread: something must call the sweep -- a rule
(`venture->backups_run("ORG")`, 0 for all) or cron.

```bash
venturectl create backup_schedule name=Nightly scope=installation schedule=daily verify=true
venturectl backup run 1 [as_of=DATE]          # write it now
venturectl backup verify 7                    # restore into an empty database and tie it out
venturectl backup restore-drill [run_id=7] [organization_id=1] [name="Q3 drill"]
venturectl list backup_run scope=series       # the series-store copies of an installation run
```

Every attempt is a `backup_run` (`status` running/succeeded/failed/pruned,
`sha256`, `size`, `path`). A drill is a `backup_run` of kind `drill` naming
its `source_run_id`, keeping the verdict and report; drills never count
toward retention and are never pruned. An installation backup also copies
every series store as its own `backup_run` (scope `series`) unless
`series.include_in_backup` is false ([feeds.md](feeds.md)). Accounting
packs (version 4) are in [ledger-operations.md](ledger-operations.md).

**Operator backup retention** is `tools/venture-tenantctl` (not
`venturectl` or an HTTP action): `backup-list`, authenticated
`backup-enroll --archive FILE --key-file FILE`, `retention-plan --days 30`,
`retention-execute --plan UUID`, `retention-recover`, `backup-retire --copy
COPY-UUID`. Each takes the tenant slug; writes require `--reason`; use
`--root` before the command. Review the plan's exact registered copy ids
before execution. Holds block expiry; offboarding starts an additional
retention period. A pending journal requires recovery, which records
missing files and preserves survivors without another unlink. A retained
file that left its registered path (moved offsite) makes plan and execute
refuse with exit 2 naming its copy id and path; `backup-retire` tombstones
that entry as `retired` and refuses while the file is still present. Never
remove the catalog to bypass a refusal. No offsite or erasure claim follows
from local archive deletion. Read `docs/backup-retention.org`, including
the original-ledger transfer gap for restoration to a new host.

## Federation and offline working copies (module `federation`, opt-in)

Federation is opt-in. `federation_peer` and `federation_grant` are
owner-only generic records; use `describe` first. Peer keys are public
Ed25519 base64 pins verified out of band, never private keys. Federation
uses its own `federation.origin`, which may differ from the web URL.
Requests and responses are signed and bound (TLS termination alone is not
identity). The assistant cannot administer federation trust. Grants
enumerate exact record UUIDs and fields -- sharing is never inferred from an
organization, a parent or a reference; sensitive fields are excluded.

```sh
venturectl federation '{"action":"identity"}'
venturectl federation '{"action":"remote","peer_id":1,"operation":{"action":"list"}}'
venturectl federation '{"action":"pull_collection","peer_id":1,"collection":"joint_business","offset":0}'
venturectl federation '{"action":"pull","peer_id":1,"type":"venture","uuid":"UUID"}'
venturectl federation '{"action":"edit","id":1,"version":1,"fields":{"description":"Offline work"}}'
venturectl federation '{"action":"sync","id":1}'
venturectl federation '{"action":"resolve","id":1,"version":5,"field":"description","keep_local":false}'
```

Collection pulls return at most ten results, `next_offset` and `more`;
continue while `more` is true and inspect per-record errors. Pull
imports/merges without pushing; sync pushes conflict-free changes with an
expected remote version. Edits require the local replica version. A
conflict blocks that record until resolved; choosing remote can accept a
removed/revoked field. Never update `federation_replica` through generic
CRUD (refused). Copies stay usable during outages but are not
authoritative local accounting rows; new source objects and attachments are
not created offline. Federation is platform-only in hosted mode: tenant
CLI/API calls are refused and retained replicas never reconnect
automatically; explicit local operator maintenance may invoke the service,
but that lends no authority to timers. See `docs/federation.org`.

## Hosted workspaces

Hosted administration uses declared actions on control records -- inspect
parameters through the schema and never create or update these rows
directly: `tenant_workspace.set_state`, `tenant_membership.set_membership`,
`tenant_invitation.invite` (type-level), `tenant_membership.invite_recovery`
and `tenant_support_grant.revoke`. They need an interactive session
(`--session-file`, [cli.md](cli.md)). `invite_recovery` is a privately
delivered one-time recovery for an explicitly reviewed, quarantined
ordinary member: it preserves the user id and member role, and does not
activate a suspended workspace or grant platform authority. In hosted mode
record types classified as platform are refused to tenants.

**Owner invitations** need no administrator: the business's owner calls
`POST /api/v1/organizations/ID/invitations` with `email`, `role`
(`admin`, `editor`, `accountant` or `viewer`; never `owner`),
`idempotency_key`, `confirmed: true` and an optional `name`; `GET` lists them
with `state` and `delivery`; `.../invitations/INV/resend` takes exactly
`idempotency_key` and `.../revoke` takes `{}`. Owner means an active owner
membership now and in the credential's snapshot -- an administrator's service
token, another business's owner and the business's own editors get 403. The
link goes in the business's own outbox and mail, as
`/account/invitation#code=...` in the private body; acceptance is the
ordinary `/account/invitation` exchange and re-checks that the issuer is
still the owner at the version pinned. A retry with the same key sends
nothing; a second pending invitation for one address is 409; resend kills the
old link. `delivery.mail_ready` false means the business has no mail account,
so the message waits in its outbox. `docs/hosted-workspaces.org`.

**Operator maintenance is the server binary, not `venturectl`**:
`venture --tenant-admin USER --tenant-password-file FILE|-` requires
`--tenant-reason`, and an existing identity additionally `--tenant-recover`.
Use stopped-workspace `--tenant-revoke-credentials --tenant-reason REASON`
before restored authority is activated (it suspends and quarantines every
restored login capability). `--tenant-status` and `--tenant-state` expose
the lifecycle; `--tenant-support USER` (with `--tenant-support-organization`,
`--tenant-support-seconds`, `--tenant-support-write`,
`--tenant-support-private`, `--tenant-support-emergency`) issues an audited,
scoped support capability. `--tenant-service-token ADMIN
--tenant-service-scopes hosted:provisioning,hosted:billing` (optional
`--tenant-service-days N`) mints the sign-up or billing program's token:
only `/api/v1/hosted/...`, until revoked, secret once on stdout. The
server is stopped while any of these run. Never pass passwords in argv. See
`docs/hosted-workspaces.org`.

**Platform workspace lifecycle** is `tools/venture-tenantctl`, a local
trusted-operator tool: it provisions isolated stopped workspaces and
supports status, stop/start, offline state changes, encrypted
export/restore, bounded maintenance upgrades and retained offboarding. It
never provisions the hosted platform. Success exits 0; refusals and failures exit 2.
Read `docs/tenant-operations.org` for private password/key files,
immutable identity, maintenance locks, restore quarantine, explicit
administrator recovery, and offboarding versus erasure.

## Integration master key (offline)

Server-binary operator commands, not `venturectl` actions. Stop the
workspace, then `venture --config FILE --check-integration-key` with its
current private environment key. Rotate with `venture --config FILE
--rotate-integration-key PRIVATE_FILE` (owned, mode 600/400, single-link,
canonical base64 of 32 bytes); update the environment secret, check again,
restart. Retain old keys for old backups. A lost commit response requires
checking both candidates separately while stopped; never blindly retry. For
hosted workspaces supply `--tenant-reason`; maintenance takes its process
lease first, does not migrate or start providers, and cannot be combined
with other tenant flags. See `docs/integration-key-maintenance.org`.

## HTTP transport limits

Every route, generic record writes included, gets the same early limits.
413: body over `server.max_request_size_mb` (32). 503 with Retry-After: the
aggregate receive budget (`server.max_buffered_request_mb`, 64) is full.
408: a parsed but incomplete request past `server.request_timeout` (60 s;
it bounds reception and idle keep-alive, not business execution). An
incomplete TLS/header or a saturated listener
(`server.max_connections`, 128) can close without an HTTP response.
With `server.tls_certificate` set, an unfinished TLS handshake has its own
bounds: 6 at once, 3 per address, at most 10 s each step
(`docs/configuration.org`, "The TLS listener").
Rejected partial bodies never reach a handler. Do not blindly retry a write
whose response was lost after dispatch: read its retained identity first.
Request bodies (where passwords arrive) are wiped from memory once the
request finishes or is refused -- libsoup's chunks, htmx-glib's copy and
the form values -- not merely freed; a core dump taken after a sign-in no
longer holds the password (`docs/security.org`, "Passwords in request
bodies"). Network, TLS and kernel buffers are out of reach.
Changes need a restart; HTTP/2 must terminate at the gateway.

## Parallel reads

`GET /api/v1/:type` and `GET /api/v1/:type/:id` are answered on
`server.read_workers` threads (4; `VENTURE_SERVER_READ_WORKERS`; 0 answers
everything on the main thread), each on a read-only connection, while the
main thread is idle. Writes and every other route stay on the main thread.
A client wanting throughput should send reads concurrently (several
connections); they come back in parallel. A worker sees committed data only,
so a read sent while a write is still in flight may not see it yet: read
after the write's response. Hosted installs and `sqlite://:memory:` never
use the workers. The log says "Answering record reads on N worker threads"
at startup when they are on.

## Metrics

`GET /metrics` (root, not `/api/v1`) is Prometheus text: the process
(start time, uptime, RSS, open fds, `venture_build_info{version}`), HTTP
requests by `class` (page, api, health, metrics, hooks, static, public) and
status with a latency histogram, and per data source: runs by status,
units, rows, bytes, the newest run and success, the hourly budget, the
store's file/log/free bytes and vacuum mode, each venue's newest snapshot
and its age, the last upkeep, and alert hits by kind. Never labelled by
instrument. `metrics.access` (`VENTURE_METRICS_ACCESS`): `off` (default,
404), `loopback` (127.0.0.1/::1 with no `X-Forwarded-For`/`Forwarded`/
`CF-Connecting-IP`/`X-Real-IP` -- a tunnel on the same host is not
loopback), `token` (bearer API token whose comma-separated `scopes` include
`metrics`, any role; or the owner) or `loopback_or_token`.

```bash
# mint on /account/tokens (shown once, carries your role), then narrow it:
venturectl update api_token 12 role=viewer scopes=metrics
curl -H "Authorization: Bearer vk_..." http://venture:8747/metrics
```

Series store upkeep (retention in batches, vacuum, the one-time
`rebuild=1`) is in [feeds.md](feeds.md).

## Trusted hosted self sign-up

`POST /api/v1/hosted/signups` accepts a trusted workspace administrator's
write token, not a browser session or an anonymous caller. The body is a
closed object of seven strings: `idempotency_key`, `email`,
`issuer`, `subject`, `business_name`, `first_name` and `last_name`, plus an
optional `timezone` (an IANA name GLib resolves; it is not part of the
idempotency hash). Eight members is the most. The old five-member body is 422. Surrounding ASCII whitespace is trimmed from the
two names before they are validated or hashed; a new owner's display name
is those trimmed names joined by one space. Linking an existing member does
not change their saved name, password or authority. The same key and trimmed
request replays; a different name under that key is 409 and writes nothing.
Preserve the idempotency key and the full seven-member body on retry. The
new owner has no local password.
`GET /api/v1/hosted/owner?issuer=&subject=` is the same trusted token
reading that receipt back: exact issuer and subject, the earliest if they
signed up twice, `first_name` and `last_name` as stored (empty on an older
receipt), and `business_name` and `email` from the business and the owner
now. A missing receipt, or a business or owner removed since, is 404; a bad
issuer or subject is 422. Every answer is `Cache-Control: no-store`. See
`docs/hosted-accounts.org` for bounds and authority. A per-business schedule token (`lightsite:schedule`,
editor, `vk_`) is minted at hosted sign-up and may call only
`POST /api/v1/dunning_policy/0/actions/sweep` and `POST /api/v1/mail/deliver`.
`POST /api/v1/hosted/schedule-tokens/:id/rotate|revoke` needs the trusted
admin bearer, returns a new secret once on rotate, and deactivates the
previous tokens of that scope. See `docs/hosted-schedule-token.org`.
`POST /api/v1/hosted/bookings/:id/move` is the same trusted admin bearer
moving a confirmed booking when the business owner reschedules it: `:id` is
the booking's meeting, the body exactly `{"organization_id": N, "starts_at":
"<ISO 8601>"}`. The start must be one the booking page offers; the booking
keeps its booked length and its private link is renewed. Venture queues no
customer mail: the caller sends the letter, with the owner as the reply
address. 200 answers `{"starts_at", "ends_at"}`; a booking of another business
is 404, a taken slot or a booking that is not confirmed 409, a bad body or
time 422. The 200 answer also carries `booking`, the object the signed booking
hook carries, at the new time. `POST /api/v1/hosted/bookings/:id/cancel`
is the owner's cancel, built the same way: body exactly
`{"organization_id": N}`, the same records as the customer's cancel, no mail
queued; 200 `{"booking"}` with `state` `cancelled`, also for a booking
already cancelled (a retry changes nothing), 404 not that business's booking,
409 neither confirmed nor cancelled, 422 bad body.
`GET /api/v1/hosted/departure/:organization_id` and
`POST .../:action` (`leave`, `close`, `return`, `purge`, no body) are the
same trusted token reading and moving a business's leaving state. 200 is
`organization_id`, `state` (`active`, `closing`, `closed`, `purged`) and
`left_at`, `returned_at`, `purged_at`. A repeat is 200 and writes nothing.
The wrong state is 409; purged, or a return later than `left_at` plus six
calendar months, is 410 (the error code stays conflict; read the status).
Anonymous is 401, any other token 403, an unknown organization or action
404. Do not `update organization` those four fields: the save refuses and
names the field. `docs/api.org`.
