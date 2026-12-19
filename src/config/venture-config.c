/*
 * venture-config.c - Layered configuration
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The properties are installed from a table rather than written out, for the
 * same reason the record types are: one declaration drives the property, the
 * YAML mapping, the environment variable name and the generated
 * documentation, so they cannot drift apart.
 */

#include "venture.h"

#include <yaml-glib.h>

#include <string.h>

#ifdef VENTURE_SERVER_BUILD
#include "plugin/venture-crispy-host.h"
#endif

#include "venture-default-config.h"

/* The largest query.max_rows and query.timeout_ms accepted (docs/lql.org):
 * a million rows and ten minutes, past which a "bound" bounds nothing. */
#define VENTURE_CONFIG_QUERY_MAX_ROWS_CEILING (1000000)
#define VENTURE_CONFIG_QUERY_TIMEOUT_CEILING (600000)

/* The range of query.max_bytes (docs/lql.org, "Bounds"): one query's
 * memory budget, from a mebibyte to a gibibyte. Below the floor an
 * ordinary bounded fetch could not be held; above the ceiling the budget
 * no longer protects a server from one query. */
#define VENTURE_CONFIG_QUERY_MAX_BYTES_FLOOR (1048576)
#define VENTURE_CONFIG_QUERY_MAX_BYTES_CEILING (1073741824)

/*
 * One configuration setting.
 *
 * @section and @key together give the YAML path; @name is the GObject
 * property, always "<section>-<key>" with underscores turned into hyphens.
 * Keeping the two forms in one row is what stops a rename in the YAML from
 * quietly losing a setting.
 *
 * @follows names a boolean setting whose value this one takes until it is
 * set itself -- from a file, the environment or code. It is how a hosted
 * workspace gets what every hosted plan includes without the operator
 * writing it down, while an explicit false still wins.
 */
typedef struct
{
	const gchar	*name;
	const gchar	*section;
	const gchar	*key;
	GType		 value_type;
	GType		(*enum_type_func) (void);
	const gchar	*default_string;
	gint64		 default_int;
	gboolean	 default_bool;
	const gchar	*blurb;
	const gchar	*follows;
} VentureConfigSetting;

#define VC_STR(name, section, key, fallback, blurb) \
	{ name, section, key, G_TYPE_STRING, NULL, fallback, 0, FALSE, blurb, NULL }
#define VC_INT(name, section, key, fallback, blurb) \
	{ name, section, key, G_TYPE_INT64, NULL, NULL, fallback, FALSE, blurb, NULL }
#define VC_BOOL(name, section, key, fallback, blurb) \
	{ name, section, key, G_TYPE_BOOLEAN, NULL, NULL, 0, fallback, blurb, NULL }
#define VC_BOOL_FOLLOWS(name, section, key, follows, blurb) \
	{ name, section, key, G_TYPE_BOOLEAN, NULL, NULL, 0, FALSE, blurb, follows }
#define VC_ENUM(name, section, key, type_func, blurb) \
	{ name, section, key, G_TYPE_INVALID, type_func, NULL, 0, FALSE, blurb, NULL }
/*
 * G_TYPE_STRV is a function call rather than a constant, so it cannot appear
 * in a static initialiser. G_TYPE_BOXED is a constant and no setting is a
 * plain boxed value, which makes it an unambiguous marker for "string list";
 * the real G_TYPE_STRV is used when the property is actually installed.
 */
#define VC_STRV(name, section, key, blurb) \
	{ name, section, key, G_TYPE_BOXED, NULL, NULL, 0, FALSE, blurb, NULL }

static const VentureConfigSetting venture_config_settings[] = {
	VC_STR("forms-scanner-executable", "forms", "scanner_executable", "", "Optional trusted upload scanner executable; receives bytes on stdin"),
	VC_INT("forms-scanner-timeout-ms", "forms", "scanner_timeout_ms", 10000, "Total upload scanning budget in milliseconds, 1..30000"),
	VC_BOOL("ocr-enabled", "ocr", "enabled", FALSE, "Enable bounded local OCR explicitly"),
	VC_STR("ocr-executable", "ocr", "executable", "tesseract", "Local OCR executable, chosen by the operator"),
	/* The typed-decision model behind the decisions matcher (VENTURE #664):
	 * a Laya-compatible endpoint (TypeSafe Jev, or a local decision
	 * model). Empty: no decisions matcher. The key comes from the named
	 * environment variable, never the file. */
	VC_STR("reconciliation-decider-url", "reconciliation", "decider_url", "", "Typed-decision service the decisions matcher asks; empty for none"),
	VC_STR("reconciliation-decider-model", "reconciliation", "decider_model", "typed-decisions", "Decision model name sent to it"),
	VC_STR("reconciliation-decider-key-env", "reconciliation", "decider_key_env", "", "Environment variable holding its API key"),
	VC_INT("reconciliation-auto-apply", "reconciliation", "auto_apply", 95, "Confidence at or above which an automatic sweep applies a match (0 is never)"),
	VC_INT("reconciliation-review", "reconciliation", "review", 70, "Confidence at or above which a suggestion is put on the check-these list"),
	VC_STR("ocr-language", "ocr", "language", "eng", "Installed OCR languages joined with +"),
	VC_BOOL("federation-enabled", "federation", "enabled", FALSE,
	        "Opt in to federation; records remain private without grants"),
	VC_INT("federation-sync-interval", "federation", "sync_interval", 60,
	       "Seconds between automatic replica sync attempts; zero disables automatic sync"),
	VC_STR("federation-mode", "federation", "mode", "allowlist",
	       "allowlist or global; global grants never permit remote writes"),
	VC_STR("federation-origin", "federation", "origin", "",
	       "Canonical public HTTPS origin without a trailing slash"),
	VC_STR("federation-ca-file", "federation", "ca_file", "",
	       "Optional PEM trust anchors for a private federation CA; empty uses system trust"),
	VC_STR("federation-key-file", "federation", "key_file", "",
	       "Owner-only Ed25519 PEM private key file"),

	VC_STR ("server-bind-address", "server", "bind_address", "127.0.0.1",
	        "Address to listen on"),
	VC_INT ("server-port", "server", "port", 8747, "Port to listen on"),
	VC_STR ("server-base-url", "server", "base_url", "",
	        "Externally visible base URL"),
	VC_STR ("server-tls-certificate", "server", "tls_certificate", "",
	        "PEM certificate; enables HTTPS when set with a key"),
	VC_STR ("server-tls-private-key", "server", "tls_private_key", "",
	        "PEM private key"),
	VC_INT ("server-max-request-size-mb", "server", "max_request_size_mb", 32,
	        "Largest request body accepted, in megabytes"),
	VC_INT ("server-request-timeout", "server", "request_timeout", 60,
	        "Absolute seconds to receive a request, or keep an idle connection"),
	VC_INT ("server-max-connections", "server", "max_connections", 128,
	        "Maximum accepted HTTP connections per workspace process"),
	VC_INT ("server-max-buffered-request-mb", "server", "max_buffered_request_mb", 64,
	        "Aggregate body bytes awaiting request dispatch, in MiB"),
	VC_INT ("server-read-workers", "server", "read_workers", 4,
	        "Threads answering record reads in parallel; 0 answers every request on the main thread"),
	VC_INT ("server-stall-warn-ms", "server", "stall_warn_ms", 1000,
	        "Milliseconds the main-loop heartbeat may be late before one stall is logged, 250..600000"),
	VC_INT ("server-max-request-fibers", "server", "max_request_fibers", 256,
	        "Requests answered at once, each on a fiber of its own; past it the server answers 503 with Retry-After: 1, 1..65536"),

	VC_BOOL("mcp-enabled", "mcp", "enabled", TRUE,
	        "Answer the Model Context Protocol at POST /mcp for callers holding an API token"),
	VC_BOOL("mcp-apply-writes", "mcp", "apply_writes", FALSE,
	        "Let /mcp write tools apply changes instead of staging them for approval"),
	VC_BOOL("mcp-apply-low-risk", "mcp", "apply_low_risk", FALSE,
	        "With apply_writes off: apply low-risk /mcp writes directly and stage only the high-risk ones (money, people, access, deletes)"),

	VC_STR ("database-uri", "database", "uri", "sqlite://venture.db",
	        "Connection URI"),
	VC_STR ("database-password-env", "database", "password_env",
	        "VENTURE_DB_PASSWORD", "Environment variable holding the password"),
	VC_INT ("database-pool-size", "database", "pool_size", 4,
	        "Connections held open"),
	VC_BOOL("database-auto-migrate", "database", "auto_migrate", TRUE,
	        "Apply pending migrations at startup"),
	VC_INT ("database-busy-timeout", "database", "busy_timeout", 5,
	        "Seconds to wait for a lock"),

	VC_BOOL("hosted-enabled", "hosted", "enabled", FALSE, "Pin this database to one hosted workspace"),
	VC_STR("hosted-workspace-id", "hosted", "workspace_id", "", "Immutable hosted workspace UUID"),
	VC_STR("hosted-origin", "hosted", "origin", "", "Immutable public HTTPS tenant origin"),
	VC_STR("hosted-identity-issuer", "hosted", "identity_issuer", "", "Identity provider whose access tokens act as their linked user; empty trusts none"),
	VC_STR("hosted-identity-audience", "hosted", "identity_audience", "", "Audience such a token must carry"),
	VC_STR("hosted-identity-browser-client", "hosted", "identity_browser_client", "", "Public PKCE browser client; empty disables hosted browser sign-in"),
	VC_STR("hosted-identity-jwks-uri", "hosted", "identity_jwks_uri", "", "The provider's signing keys (HTTPS, or HTTP on loopback)"),
	VC_INT("hosted-http-requests-per-minute", "hosted", "http_requests_per_minute", 600,
	       "Workspace dynamic HTTP requests per minute, 1 through 1000000"),
	VC_INT("hosted-http-burst", "hosted", "http_burst", 120,
	       "Workspace dynamic HTTP burst capacity, 1 through 1000000"),
	VC_INT("hosted-http-concurrency", "hosted", "http_concurrency", 8,
	       "Maximum nested dynamic HTTP handlers, 1 through 256"),

	VC_INT("hosted-billing-organization-id", "hosted", "billing_organization_id", 0,
	       "Organization that bills the hosted platform's businesses (the operator's own); 0 turns the hosted billing routes off"),
	VC_INT("lightsite-billing-organization-id", "lightsite", "billing_organization_id", 0,
	       "Deprecated spelling of hosted.billing_organization_id, read only when that is 0"),

	VC_STR("quickbooks-client-id", "quickbooks", "client_id", "",
	       "Intuit app client id for the one-time QuickBooks Online import; empty turns Connect off"),
	VC_STR("quickbooks-client-secret-env", "quickbooks", "client_secret_env", "VENTURE_QUICKBOOKS_CLIENT_SECRET",
	       "Environment variable holding the Intuit app's client secret"),
	VC_STR("quickbooks-environment", "quickbooks", "environment", "production",
	       "production or sandbox: which QuickBooks API the import reads"),
	VC_STR("quickbooks-endpoint-override", "quickbooks", "endpoint_override", "",
	       "Test/dev only: a loopback http origin standing in for every Intuit address; anything else is refused"),

	VC_BOOL("security-require-auth", "security", "require_auth", TRUE,
	        "Require authentication for every request"),
	VC_STR ("security-session-secret-env", "security", "session_secret_env",
	        "VENTURE_SESSION_SECRET",
	        "Environment variable holding the session signing secret"),
	VC_INT ("security-session-lifetime", "security", "session_lifetime",
	        1209600, "Seconds a browser session stays valid"),
	VC_BOOL("security-cookie-secure", "security", "cookie_secure", FALSE,
	        "Mark the session cookie Secure"),
	VC_INT ("security-password-iterations", "security", "password_iterations",
	        210000, "PBKDF2 iterations"),
	VC_INT ("security-password-min-length", "security", "password_min_length",
	        8, "Shortest password accepted when one is set or changed"),
	VC_INT ("security-login-rate-limit", "security", "login_rate_limit", 10,
	        "Sign-in attempts allowed per address per minute; 0 disables"),
	VC_STRV("security-booking-trusted-relays", "security", "booking_trusted_relays",
	        "Socket addresses allowed to supply the visitor for public booking limits; empty trusts none"),

	/* Preserve legacy embedding settings for migration; explicit encrypted
	 * organization bindings authorize every actual embedding request. */
	VC_BOOL("kb-enabled", "kb", "enabled", TRUE,
	        "Whether knowledge bases and retrieval are available"),
	VC_STR ("kb-embedding-provider", "kb", "embedding_provider", "ollama",
	        "Legacy migration hint; configure the organization embedding binding"),
	VC_STR ("kb-embedding-url", "kb", "embedding_url",
	        "http://127.0.0.1:11434",
	        "Legacy embedding URL; not used for provider requests"),
	VC_STR ("kb-embedding-model", "kb", "embedding_model",
	        "nomic-embed-text:v1.5", "Legacy embedding model; select it explicitly in organization settings"),
	VC_STR ("kb-embedding-key-env", "kb", "embedding_key_env", "",
	        "Legacy embedding key reference; ambient credentials are not used"),
	/*
	 * Chunk size is in characters rather than tokens because the tokeniser
	 * is the model's and we do not have it. 1200 is roughly 300 tokens,
	 * comfortably inside every embedding context worth using, and short
	 * enough that a hit points at a paragraph rather than a chapter.
	 */
	VC_INT ("kb-chunk-chars", "kb", "chunk_chars", 1200,
	        "Target passage length, in characters"),
	/*
	 * Overlap exists so a sentence spanning a boundary is still findable.
	 * Without it the one paragraph that answers the question is the one
	 * split down the middle.
	 */
	VC_INT ("kb-chunk-overlap", "kb", "chunk_overlap", 200,
	        "Characters each passage repeats from the previous one"),
	VC_INT ("kb-search-limit", "kb", "search_limit", 8,
	        "Passages returned by a search, and given to the assistant"),
	/*
	 * Percent rather than a fraction: the config vocabulary has no double,
	 * and a threshold nobody can express is a threshold nobody sets.
	 */
	VC_INT ("kb-crossref-min-score", "kb", "crossref_min_score", 60,
	        "Cosine similarity, as a percentage, below which a "
	        "cross-reference is not recorded"),
	VC_INT ("kb-crossref-max-links", "kb", "crossref_max_links", 5,
	        "Most cross-references recorded for one record"),
	VC_INT ("kb-max-upload-mb", "kb", "max_upload_mb", 64,
	        "Largest file accepted by an import"),
	VC_INT ("kb-max-archive-entries", "kb", "max_archive_entries", 2000,
	        "Most files taken from a single uploaded archive"),

	/*
	 * Market data series stores (docs/market-data.org). Read on the main
	 * thread and handed to the store as plain numbers: the store's writer
	 * runs on a worker and must never read the configuration itself.
	 * Hourly history is what fills a disk -- one blob per venue,
	 * instrument and day -- so it is the one with a finite default; daily
	 * history is the one that cannot be fetched again.
	 */
	VC_INT ("series-hourly-days", "series", "hourly_days", 14,
	        "Days of hourly market history kept; 0 keeps it forever"),
	VC_INT ("series-daily-days", "series", "daily_days", 0,
	        "Days of daily market history kept; 0 keeps it forever"),
	/*
	 * How long a venue may go without listing an instrument before its
	 * row there goes, and an instrument nothing else refers to before it
	 * does. Off by default: an absent instrument's row is what says "out
	 * of stock", and the stock alerts read it.
	 */
	VC_INT ("series-idle-days", "series", "idle_days", 0,
	        "Days an instrument a venue stopped listing keeps its row there; 0 keeps it forever"),
	/* The UTC hour the daily upkeep waits for; -1 runs it a day after the
	 * last, whenever that falls. */
	VC_INT ("series-upkeep-hour", "series", "upkeep_hour", -1,
	        "UTC hour (0-23) of each store's daily upkeep; -1 for a day after the last"),
	VC_INT ("series-max-store-mb", "series", "max_store_mb", 0,
	        "Size in MiB past which a store refuses new instruments; "
	        "0 for no cap"),
	/*
	 * A price older than this is drawn as stale on the Trading pages.
	 * Two hours is a little over Blizzard's hourly auction dump plus the
	 * plugin's round of realms: past it a realm has missed an update,
	 * and the "cheapest realm" may only be the one nobody has looked at
	 * since its prices moved. A feed that updates daily wants it longer.
	 */
	VC_INT ("series-stale-minutes", "series", "stale_minutes", 120,
	        "Minutes after which a price on the Trading pages is marked stale"),
	/* On by default: a source serves only its current snapshot, so a
	 * store's history exists nowhere else and cannot be fetched again. */
	VC_BOOL("series-include-in-backup", "series", "include_in_backup", TRUE,
	        "Copy every series store with each installation backup"),

	/*
	 * Who may read GET /metrics. Off by default: it says what the install
	 * is doing -- request rates, every feed's runs, every venue's age --
	 * and a port behind a public tunnel must not say that to anyone.
	 */
	VC_STR ("metrics-access", "metrics", "access", "off",
	        "Who may scrape /metrics: off, loopback, token or loopback_or_token"),

	VC_STR ("locale-default-currency", "locale", "default_currency", "USD",
	        "Currency assumed when an amount does not name one"),
	VC_STR ("locale-timezone", "locale", "timezone", "America/New_York",
	        "IANA timezone used for dates and report buckets"),
	VC_INT ("locale-fiscal-year-start-month", "locale",
	        "fiscal_year_start_month", 1, "Month the fiscal year begins"),

	VC_BOOL("ai-enabled", "ai", "enabled", TRUE, "Enable AI features"),
	VC_STRV("ai-allowed-base-urls", "ai", "allowed_base_urls", "Exact platform-approved alternate provider base URLs; HTTPS unless explicit loopback testing is enabled"),
	VC_BOOL("ai-allow-loopback", "ai", "allow_loopback", FALSE, "Permit literal HTTP loopback endpoints from the exact AI base URL allowlist for isolated tests"),
	VC_INT ("ai-provider-deadline-seconds", "ai", "provider_deadline_seconds", 60, "Total provider deadline, 1 through 60 seconds, below the durable reservation lease"),
	VC_STR ("ai-provider", "ai", "provider", "claude", "Legacy provider hint; configure each organization explicitly"),
	VC_STR ("ai-model", "ai", "model", "claude-sonnet-5", "Legacy model hint; organization bindings choose the model"),
	VC_STR ("ai-api-key-env", "ai", "api_key_env", "",
	        "Legacy key reference; ambient credentials are not used"),
	VC_ENUM("ai-policy", "ai", "policy", venture_ai_policy_get_type,
	        "How much authority AI tool calls have"),
	VC_STRV("ai-auto-approve-tools", "ai", "auto_approve_tools",
	        "Tools that may run without confirmation"),
	VC_INT ("ai-confirmation-ttl", "ai", "confirmation_ttl", 3600,
	        "Seconds a staged change waits for a decision before it is "
	        "dropped"),
	VC_INT ("ai-confirmation-limit", "ai", "confirmation_limit", 200,
	        "Most staged changes that may wait at once; further staging is "
	        "refused"),
	VC_INT ("ai-max-tokens", "ai", "max_tokens", 4096, "Response token limit"),
	VC_INT ("ai-tool-timeout", "ai", "tool_timeout", 30,
	        "Seconds a single tool call may run"),
	VC_INT ("ai-max-turns", "ai", "max_turns", 12,
	        "Turns the tool-use loop may take"),
	VC_STR ("ai-system-prompt-extra", "ai", "system_prompt_extra", "",
	        "Appended to the built-in system prompt"),
	VC_BOOL("ai-log-conversations", "ai", "log_conversations", TRUE,
	        "Record every AI request and response"),

	VC_BOOL("automation-enabled", "automation", "enabled", TRUE,
	        "Enable scheduled automations"),
	VC_STR ("automation-pods-file", "automation", "pods_file",
	        "automations.pod", "The podomation DSL file"),
	VC_STRV("automation-module-paths", "automation", "module_paths",
	        "Extra podomation module directories"),
	VC_INT ("automation-graceful-shutdown-timeout", "automation",
	        "graceful_shutdown_timeout", 10,
	        "Seconds to let automations finish during shutdown"),
	VC_BOOL("automation-persist-state", "automation", "persist_state", TRUE,
	        "Persist engine state across restarts"),

	VC_BOOL("stripe-enabled", "stripe", "enabled", FALSE,
	        "Enable hosted Stripe payments; requires deployment credentials"),
	/* Connect with Stripe: the platform's own keys, a mapping inside the
	 * stripe section. All empty turns Connect off. */
	VC_STR("stripe-connect-secret-key", "stripe.connect", "secret_key", "",
	       "Connect platform secret or restricted key (sk_ or rk_, of the environment's mode); never shown, empty turns Connect off"),
	VC_STR("stripe-connect-publishable-key", "stripe.connect", "publishable_key", "",
	       "Connect platform publishable key (pk_, of the environment's mode)"),
	VC_STR("stripe-connect-webhook-secret", "stripe.connect", "webhook_secret", "",
	       "Signing secret of the platform's Connect webhook endpoint; never shown"),
	VC_STR("stripe-connect-environment", "stripe.connect", "environment", "",
	       "test or live; every Connect key must be of this mode"),
	VC_STR("stripe-connect-api-version", "stripe.connect", "api_version", "",
	       "Pinned Stripe v1 API version for connected-account calls"),
	VC_BOOL("oidc-enabled", "oidc", "enabled", FALSE,
	        "Enable explicitly linked organization OpenID Connect sign-in"),
	VC_BOOL("oidc-allow-loopback", "oidc", "allow_loopback", FALSE,
	        "Permit HTTP loopback issuers only for isolated test deployments"),
	VC_STRV("oidc-allowed-issuers", "oidc", "allowed_issuers",
	        "Exact platform-approved issuer URLs; empty refuses all providers"),
	VC_BOOL("payroll-enabled", "payroll", "enabled", FALSE,
	        "Enable imported payroll runs; native tax calculation is out of scope"),
	/* Every hosted plan includes bank feeds, and a hosted owner can neither
	 * edit this file nor restart the service. Self-hosted stays opt-in. */
	VC_BOOL_FOLLOWS("bankfeed-enabled", "bankfeed", "enabled", "hosted-enabled",
	        "Enable pluggable bank feeds; each organization binds its own provider credentials in settings. "
	        "Unset, it follows hosted.enabled"),
	VC_BOOL("commerce-enabled", "commerce", "enabled", FALSE,
	        "Enable commerce connectors with explicit organization account settings"),
	VC_BOOL("group-enabled", "group", "enabled", FALSE,
	        "Enable intercompany links, eliminations and consolidated statements"),

	/*
	 * Market data feeds (docs/market-data.org). Off unless asked for: a
	 * source makes this server call outside hosts on a schedule. Every
	 * limit here is read on the main thread and frozen into the source
	 * before the worker thread sees it.
	 */
	VC_BOOL("feeds-enabled", "feeds", "enabled", FALSE,
	        "Enable market data feeds: scheduled fetches into per-source series stores"),
	VC_STR ("feeds-allowed-origins", "feeds", "allowed_origins", "",
	        "Origins a data source may fetch from, comma-separated, such as "
	        "https://api.example.com; empty denies every HTTP source"),
	/*
	 * Off by default, and for test and development only. A provider's
	 * endpoint override (Blizzard's api_base and oauth_base, the odds
	 * API's api_base) decides where its credential is sent; with this off
	 * a source naming one is refused, so whoever may edit a source cannot
	 * point the secret at another allowlisted origin and read it there.
	 */
	VC_BOOL("feeds-allow-endpoint-overrides", "feeds", "allow_endpoint_overrides", FALSE,
	        "Honour a provider's endpoint override settings (test and development only)"),
	VC_STR ("feeds-file-roots", "feeds", "file_roots", "",
	        "Directories a data source may read files from, comma-separated; "
	        "empty denies every file source"),
	VC_INT ("feeds-max-response-mb", "feeds", "max_response_mb", 64,
	        "Largest answer or file a fetch reads, in MiB"),
	/*
	 * A push is a body somebody sent rather than one this server fetched,
	 * so it has a cap of its own; the transport's
	 * server.max_request_size_mb still applies first.
	 */
	VC_INT ("feeds-max-push-mb", "feeds", "max_push_mb", 32,
	        "Largest JSON-lines body POST /api/v1/feeds/:id/push accepts, in MiB"),
	VC_INT ("feeds-request-timeout", "feeds", "request_timeout", 60,
	        "Seconds one fetch may take, start to finish"),
	VC_INT ("feeds-max-records-per-run", "feeds", "max_records_per_run", 500,
	        "Most main-database records one run may create or update"),
	VC_INT ("feeds-run-window-minutes", "feeds", "run_window_minutes", 15,
	        "Minutes of scheduled fetches gathered into one recorded run; "
	        "0 records every pass"),

	VC_BOOL("forge-enabled", "forge", "enabled", TRUE,
	        "Enable git forge integration"),
	VC_INT ("forge-request-timeout", "forge", "request_timeout", 30,
	        "Seconds an outbound forge call may take"),
	VC_BOOL("forge-webhooks-enabled", "forge", "webhooks_enabled", TRUE,
	        "Accept inbound webhooks at /hooks/forge/:id"),
	VC_BOOL("forge-runs-enabled", "forge", "runs_enabled", FALSE,
	        "Let rules start AI coding runs"),
	VC_INT ("forge-run-concurrency", "forge", "run_concurrency", 1,
	        "Coding runs in flight at once"),
	VC_INT ("forge-run-timeout", "forge", "run_timeout", 1800,
	        "Seconds a coding run may take before it is abandoned"),
	VC_INT ("forge-run-max-turns", "forge", "run_max_turns", 40,
	        "Turns a coding run may take before it is cut off"),
	VC_STR ("forge-workspace-dir", "forge", "workspace_dir", "forge",
	        "Directory under the state directory holding checkouts"),
	VC_INT ("forge-workspace-retention-hours", "forge",
	        "workspace_retention_hours", 168,
	        "Hours a finished run's checkout is kept"),
	VC_BOOL("forge-keep-failed-workspaces", "forge", "keep_failed_workspaces",
	        TRUE, "Keep the checkout of a run that failed, to look at"),
	VC_STR ("forge-git-path", "forge", "git_path", "git",
	        "The git executable"),
	VC_INT ("forge-git-timeout", "forge", "git_timeout", 600,
	        "Seconds a single git invocation may take"),
	VC_STR ("forge-git-author-name", "forge", "git_author_name", "VENTURE",
	        "Author recorded on commits a run makes"),
	VC_STR ("forge-git-author-email", "forge", "git_author_email",
	        "venture@localhost", "Author email recorded on those commits"),
	VC_STRV("forge-cli-allowed-commands", "forge", "cli_allowed_commands",
	        "Commands the CLI runner may spawn; anything else is refused"),
	/*
	 * Directories an agent-harness session may be pointed at.
	 *
	 * Empty -- the default -- means a session may only work in a
	 * checkout it cloned itself, under the workspace directory. A path
	 * listed here lets a session work directly in a tree on this
	 * machine, which is what somebody running VENTURE beside their own
	 * code wants and is also write access for a coding agent, so it is
	 * something an operator turns on deliberately rather than a default.
	 */
	VC_STRV("forge-workspace-roots", "forge", "workspace_roots",
	        "Directories a harness session may work in directly; empty "
	        "means cloned checkouts only"),
	VC_INT ("forge-poll-interval", "forge", "poll_interval", 3,
	        "Seconds between run-status refreshes in the browser"),

	VC_BOOL("plugins-enabled", "plugins", "enabled", TRUE, "Enable plugins"),
	VC_STRV("plugins-paths", "plugins", "paths", "Native plugin directories"),
	VC_BOOL("plugins-allow-crispy", "plugins", "allow_crispy", TRUE,
	        "Compile and load .c plugins on demand"),
	/*
	 * Off by default. An exec plugin is a program in a plugin directory
	 * run as the server's user; an install where anyone but the operator
	 * can write a plugin directory must not have that happen because a
	 * manifest appeared.
	 */
	VC_BOOL("plugins-allow-exec", "plugins", "allow_exec", FALSE,
	        "Run exec plugins: programs named by a *.plugin.yaml manifest"),
	/*
	 * On by default, unlike crispy and exec: a .tlw plugin runs on the
	 * suet bytecode VM inside the server, sandboxed -- no files, network,
	 * processes or environment unless tallow_capabilities grants them,
	 * an instruction budget per call and a memory cap -- so a plugin
	 * appearing in a plugin directory cannot do more than compute.
	 */
	VC_BOOL("plugins-allow-tallow", "plugins", "allow_tallow", TRUE,
	        "Load .tlw plugins on the sandboxed Tallow VM"),
	VC_INT ("plugins-tallow-max-steps", "plugins", "tallow_max_steps", 10000000,
	        "VM instructions one call into a .tlw plugin may run"),
	VC_INT ("plugins-tallow-max-memory", "plugins", "tallow_max_memory", 67108864,
	        "Bytes a .tlw plugin's heap may grow to"),
	VC_STRV("plugins-tallow-capabilities", "plugins", "tallow_capabilities",
	        "Grants to .tlw plugins as NAME=CAPABILITY, e.g. "
	        "fees=net.connect:443; none by default"),
	VC_STR ("plugins-tallow-std-dir", "plugins", "tallow_std_dir", "",
	        "Tallow standard library for .tlw plugins; empty means the "
	        "one installed with VENTURE"),
	/*
	 * User formulas: one Tallow expression stored in a form rule, an
	 * alert rule or a lead scoring rule, run on the suet VM with the
	 * sandbox on and nothing granted. On by default for the same reason
	 * as allow_tallow; the limits are per evaluation, far below a
	 * plugin's, because a formula runs once per record it judges.
	 */
	VC_BOOL("formulas-allow", "formulas", "allow", TRUE,
	        "Accept and evaluate Tallow formulas on form, alert and lead scoring rules"),
	VC_INT ("formulas-max-steps", "formulas", "max_steps", 100000,
	        "VM instructions one evaluation of a formula may run"),
	VC_INT ("formulas-max-memory", "formulas", "max_memory", 8388608,
	        "Bytes a formula's heap may grow to"),
	VC_INT ("formulas-cache-size", "formulas", "cache_size", 256,
	        "Compiled formulas kept in memory, least recently used dropped first"),
	VC_STRV("plugins-venture-type-paths", "plugins", "venture_type_paths",
	        "Directories of declarative venture-type definitions"),
	VC_STRV("plugins-required", "plugins", "required",
	        "Plugins that must load or startup fails"),

	VC_STR ("ui-theme", "ui", "theme", "system",
	        "system, light, dark or mocha"),
	VC_STR ("ui-look", "ui", "look", "industrial",
	        "classic or industrial"),
	VC_STR ("ui-accent", "ui", "accent", "",
	        "Accent colour; empty means the look's own"),
	VC_INT ("ui-page-size", "ui", "page_size", 50, "Rows per page"),

	/* LQL queries (docs/lql.org): how many rows one fetch may read, and
	 * how long one query may run, so a page load cannot scan a table. */
	VC_INT ("query-max-rows", "query", "max_rows", 10000,
	        "Most rows one LQL fetch may read, 1..1000000; more is an error"),
	VC_INT ("query-timeout-ms", "query", "timeout_ms", 5000,
	        "Longest an LQL query may run in milliseconds, 1..600000"),
	/* One query's memory budget (VENTURE #44), LQL_LIMIT_MAX_BYTES:
	 * set on every environment by venture_lql_environment_new(). */
	VC_INT ("query-max-bytes", "query", "max_bytes", 67108864,
	        "Most bytes one LQL query may allocate, 1048576..1073741824"),
	VC_BOOL("ui-chat-dock", "ui", "chat_dock", TRUE, "Show the AI chat dock"),
	VC_BOOL("ui-chat-dock-expanded", "ui", "chat_dock_expanded", FALSE,
	        "Start the chat dock expanded"),
	VC_STR ("ui-title", "ui", "title", "VENTURE", "Title shown in the header"),

	VC_STR ("logging-level", "logging", "level", "info",
	        "error, warning, info or debug"),
	VC_STR ("logging-file", "logging", "file", "",
	        "Log file; empty means stderr"),
	VC_STR ("logging-format", "logging", "format", "text", "text or json"),
	VC_BOOL("logging-access-log", "logging", "access_log", TRUE,
	        "Log every request line"),

	/* Not part of the YAML document: set from --state-dir or derived. */
	VC_STR ("state-dir", NULL, NULL, "", "Directory holding runtime state"),
	VC_STR("imap-allowed-endpoints", "imap", "allowed_endpoints", "", "Operator-allowed IMAP host:port pairs, comma-separated; empty denies all"),
	VC_STR("calendar-allowed-origins", "calendar", "allowed_origins", "", "Operator-allowed CalDAV HTTPS origins, comma-separated; empty denies all"),
	/*
	 * Where a push webhook (gotify, ntfy) may post. A push carries a
	 * token, so it goes only to an origin the operator named, deny by
	 * default; the signed VENTURE envelope carries none and is not held
	 * to this list.
	 */
	VC_STR("webhooks-allowed-origins", "webhooks", "allowed_origins", "",
	       "Origins a gotify or ntfy webhook may post to, comma-separated, such as "
	       "http://host.containers.internal:8280; empty denies every push"),
	VC_BOOL("connectors-allow-plaintext-loopback", "connectors", "allow_plaintext_loopback", FALSE, "Allow explicitly configured loopback IMAP fixtures without TLS; never permits remote plaintext"),
	VC_STR("mail-plaintext-endpoints", "mail", "plaintext_endpoints", "", "Operator-owned SMTP relay host:port exceptions; also require allowed_endpoints and auth none"),
	VC_STR("mail-allowed-endpoints", "mail", "allowed_endpoints", "", "Operator-allowed organization SMTP host:port pairs, comma-separated; empty denies all"),
	VC_STR("mail-tls-ca-file", "mail", "tls_ca_file", "", "Operator-owned SMTP CA bundle; empty uses system trust"),
	VC_STR("mail-host", "mail", "host", "", "SMTP relay host"),
	VC_INT("mail-port", "mail", "port", 587, "SMTP relay port"),
	VC_STR("mail-security", "mail", "security", "starttls", "starttls, tls or none"),
	VC_STR("mail-username", "mail", "username", "", "SMTP username; empty disables authentication"),
	VC_STR("mail-password-env", "mail", "password_env", "VENTURE_SMTP_PASSWORD", "Environment variable NAME holding the SMTP password"),
	VC_STR("mail-from-address", "mail", "from_address", "", "Sender address"),
	VC_STR("mail-from-name", "mail", "from_name", "Venture", "Sender display name"),
	VC_STR("mail-reply-to", "mail", "reply_to", "", "Default reply address"),
	VC_BOOL("mail-receipts", "mail", "receipts", TRUE, "Email the customer a receipt, with its PDF, when a payment is recorded"),
	VC_INT("billing-trial-reminder-days", "billing", "trial_reminder_days", 3,
	       "Days before a subscription's free trial ends that the renewal sweep mails the customer; zero sends none"),
	VC_BOOL("billing-price-change-notices", "billing", "price_change_notices", TRUE,
	        "Mail the customer when a subscription's price or seats change: what changed, when, and the next invoice"),
	VC_STR("backup-directory", "backup", "directory", "backups", "Where scheduled backups are written when a schedule names no destination; relative to the state directory"),
	VC_INT("backup-retention", "backup", "retention", 7, "Successful backups kept per schedule when the schedule says zero"),
	VC_STR("security-mfa-key-env", "security", "mfa_key_env", "VENTURE_MFA_KEY",
	        "Environment variable holding the key that encrypts stored second-factor secrets; falls back to session_secret_env"),

	/*
	 * Where /docs reads the rendered documentation from. `make install`
	 * puts the site here; a tree run sets VENTURE_DOCS_SITE_DIR to its
	 * build/docs-site instead.
	 */
	VC_STR("docs-site-dir", "docs", "site_dir", VENTURE_DATADIR "/docs-site",
	       "Directory holding the rendered documentation site served at /docs"),
};

#define VENTURE_CONFIG_N_SETTINGS G_N_ELEMENTS(venture_config_settings)
#define VENTURE_CONFIG_PROP_BASE (1)

struct _VentureConfig
{
	GObject parent_instance;
	GPtrArray	*printers;
	gchar		*default_printer;

	/* property name -> GValue, in the same generic style the record
	 * types use. */
	GHashTable	*values;

	gchar		*resolved_state_dir;
	gchar		*loaded_from;

	/*
	 * module name -> GINT_TO_POINTER(enabled). The `modules` section is
	 * not a flat setting like the rest: its keys are module names, which
	 * a plugin can add to, so they cannot be enumerated in the static
	 * table above. Held apart and resolved by #VentureModuleRegistry.
	 */
	GHashTable	*module_switches;

	/* Names of settings set by a file, the environment or code, as
	 * opposed to seeded with their default. Only a setting that
	 * follows another asks. */
	GHashTable	*explicit;
};

static GParamSpec *venture_config_properties[VENTURE_CONFIG_N_SETTINGS + 1];

enum
{
	SIGNAL_MODULE_SWITCH_CHANGED,
	N_SIGNALS
};

static guint venture_config_signals[N_SIGNALS] = { 0 };

G_DEFINE_FINAL_TYPE(VentureConfig, venture_config, G_TYPE_OBJECT)

/* --- Property plumbing --------------------------------------------------- */

static void
venture_config_free_value(gpointer data)
{
	GValue *value;

	value = data;

	g_value_unset(value);
	g_free(value);
}

static void
venture_config_get_property(
	GObject		*object,
	guint		 prop_id,
	GValue		*value,
	GParamSpec	*pspec
){
	VentureConfig *self;
	const GValue *stored;

	self = VENTURE_CONFIG(object);
	stored = g_hash_table_lookup(self->values, pspec->name);

	if ((prop_id >= VENTURE_CONFIG_PROP_BASE) &&
	    (prop_id < VENTURE_CONFIG_PROP_BASE + VENTURE_CONFIG_N_SETTINGS))
	{
		const VentureConfigSetting *setting;

		setting = &venture_config_settings[prop_id - VENTURE_CONFIG_PROP_BASE];

		if ((NULL != setting->follows) &&
		    !g_hash_table_contains(self->explicit, pspec->name))
			stored = g_hash_table_lookup(self->values, setting->follows);
	}

	if (NULL != stored)
	{
		g_value_copy(stored, value);
		return;
	}

	(void)prop_id;
}

static void
venture_config_set_property(
	GObject		*object,
	guint		 prop_id,
	const GValue	*value,
	GParamSpec	*pspec
){
	VentureConfig *self;
	GValue *stored;

	self = VENTURE_CONFIG(object);

	stored = g_new0(GValue, 1);
	g_value_init(stored, pspec->value_type);
	g_value_copy(value, stored);

	g_hash_table_insert(self->values, g_strdup(pspec->name), stored);
	g_hash_table_add(self->explicit, g_strdup(pspec->name));

	(void)prop_id;
}

static void
venture_config_finalize(GObject *object)
{
	VentureConfig *self;

	self = VENTURE_CONFIG(object);

	g_clear_pointer(&self->printers, g_ptr_array_unref);
	g_free(self->default_printer);
	g_clear_pointer(&self->values, g_hash_table_unref);
	g_clear_pointer(&self->module_switches, g_hash_table_unref);
	g_clear_pointer(&self->explicit, g_hash_table_unref);
	g_clear_pointer(&self->resolved_state_dir, g_free);
	g_clear_pointer(&self->loaded_from, g_free);

	G_OBJECT_CLASS(venture_config_parent_class)->finalize(object);
}

static void
venture_config_class_init(VentureConfigClass *klass)
{
	GObjectClass *object_class;
	gsize i;

	object_class = G_OBJECT_CLASS(klass);
	object_class->get_property = venture_config_get_property;
	object_class->set_property = venture_config_set_property;
	object_class->finalize = venture_config_finalize;

	/**
	 * VentureConfig::module-switch-changed:
	 * @self: the configuration
	 * @module_name: the module whose switch changed
	 *
	 * Emitted when a module switch is set or cleared. The module
	 * registry listens, alongside the ordinary property notifications,
	 * so a switch flipped after the registry was configured is still
	 * honoured.
	 */
	venture_config_signals[SIGNAL_MODULE_SWITCH_CHANGED] =
		g_signal_new("module-switch-changed", G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1,
		             G_TYPE_STRING);

	for (i = 0; i < VENTURE_CONFIG_N_SETTINGS; i++)
	{
		const VentureConfigSetting *setting;
		GParamSpec *pspec;

		setting = &venture_config_settings[i];

		if (NULL != setting->enum_type_func)
		{
			pspec = g_param_spec_enum(setting->name, setting->name,
			                          setting->blurb,
			                          setting->enum_type_func(), 0,
			                          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
		}
		else if (G_TYPE_STRING == setting->value_type)
		{
			pspec = g_param_spec_string(setting->name, setting->name,
			                            setting->blurb,
			                            setting->default_string,
			                            G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
		}
		else if (G_TYPE_INT64 == setting->value_type)
		{
			pspec = g_param_spec_int64(setting->name, setting->name,
			                           setting->blurb,
			                           G_MININT64, G_MAXINT64,
			                           setting->default_int,
			                           G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
		}
		else if (G_TYPE_BOOLEAN == setting->value_type)
		{
			pspec = g_param_spec_boolean(setting->name, setting->name,
			                             setting->blurb,
			                             setting->default_bool,
			                             G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
		}
		else
		{
			pspec = g_param_spec_boxed(setting->name, setting->name,
			                           setting->blurb, G_TYPE_STRV,
			                           G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
		}

		venture_config_properties[i] = pspec;
		g_object_class_install_property(object_class,
		                                (guint)(VENTURE_CONFIG_PROP_BASE + i),
		                                pspec);
	}
}

/* Release a whole configured destination when an atomic config replacement retires it. */
static void
printer_free(
	gpointer	data
){
	VenturePrinter	*printer = data;

	g_free(printer->name);
	g_free(printer->host);
	g_free(printer->font);
	g_free(printer->codepage);
	g_free(printer->alignment);
	g_free(printer);
}

const GPtrArray *
venture_config_get_printers(
	VentureConfig	*self
){
	return self->printers;
}

const gchar *
venture_config_get_default_printer(
	VentureConfig	*self
){
	return self->default_printer;
}

const VenturePrinter *
venture_config_find_printer(
	VentureConfig	*self,
	const gchar		*name,
	GError			**error
){
	guint	i;

	if (venture_string_is_empty(name))
	{
		name = self->default_printer;
	}
	for (i = 0; i < self->printers->len; i++)
	{
		const VenturePrinter	*printer = g_ptr_array_index(self->printers, i);

		if (g_strcmp0(name, printer->name) == 0)
		{
			return printer;
		}
	}
	g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND,
						self->printers->len ? "Unknown configured printer"
											: "No printers configured");
	return NULL;
}

/* Validate the entire replacement before publishing it: a bad reload must
 * never leave half of the printer destinations changed. */
static gboolean
venture_config_apply_printing(
	VentureConfig	*self,
	JsonNode		*node,
	GError			**error
){
	g_autoptr(GPtrArray)	printers = g_ptr_array_new_with_free_func(printer_free);
	g_autoptr(GHashTable)	names = g_hash_table_new(g_str_hash, g_str_equal);

	JsonObject	*section;
	JsonNode	*list;
	JsonNode	*default_node;
	const gchar	*default_name;
	guint		i;

	if (!JSON_NODE_HOLDS_OBJECT(node))
	{
		goto invalid;
	}
	section = json_node_get_object(node);
	{
		g_autoptr(GList)	keys = json_object_get_members(section);
		GList				*key;

		for (key = keys; key; key = key->next)
		{
			if (g_strcmp0(key->data, "default") && g_strcmp0(key->data, "printers"))
			{
				goto invalid;
			}
		}
	}
	list = json_object_get_member(section, "printers");
	default_node = json_object_get_member(section, "default");
	if (!list || !JSON_NODE_HOLDS_ARRAY(list) || !default_node ||
	   (!JSON_NODE_HOLDS_NULL(default_node) &&
		json_node_get_value_type(default_node) != G_TYPE_STRING))
	{
		goto invalid;
	}
	/* yaml-glib represents even a quoted empty scalar as null. */
	default_name = JSON_NODE_HOLDS_NULL(default_node) ? "" : json_node_get_string(default_node);
	for (i = 0; i < json_array_get_length(json_node_get_array(list)); i++)
	{
		JsonNode	   *entry = json_array_get_element(json_node_get_array(list), i);
		JsonObject	   *object;
		VenturePrinter		*printer;
		g_autoptr(GList)	keys = NULL;
		GList				*key;
		const gchar			*cursor;

		if (!JSON_NODE_HOLDS_OBJECT(entry))
		{
			goto invalid;
		}
		object = json_node_get_object(entry);
		printer = g_new0(VenturePrinter, 1);
		g_ptr_array_add(printers, printer);
		printer->font = g_strdup("b");
		printer->codepage = g_strdup("cp1252");
		printer->alignment = g_strdup("left");
		printer->port = 9100;
		printer->timeout = 10;
		printer->feed = VENTURE_ESCPOS_DEFAULT_FEED;
		printer->cut = TRUE;
		keys = json_object_get_members(object);
		for (key = keys; key; key = key->next)
		{
			const gchar	*field = key->data;

			JsonNode *value = json_object_get_member(object, field);
			gchar	**string = NULL;
			guint	*integer = NULL;
			guint	min = 0;
			guint	max = 255;

			if (!strcmp(field, "name"))
			{
				string = &printer->name;
			}
			else if (!strcmp(field, "host"))
			{
				string = &printer->host;
			}
			else if (!strcmp(field, "font"))
			{
				string = &printer->font;
			}
			else if (!strcmp(field, "codepage"))
			{
				string = &printer->codepage;
			}
			else if (!strcmp(field, "alignment"))
			{
				string = &printer->alignment;
			}
			else if (!strcmp(field, "port"))
			{
				integer = &printer->port;
				min = 1;
				max = 65535;
			}
			else if (!strcmp(field, "timeout"))
			{
				integer = &printer->timeout;
				min = 1;
				max = 3600;
			}
			else if (!strcmp(field, "width"))
			{
				integer = &printer->width;
				min = 8;
			}
			else if (!strcmp(field, "feed"))
			{
				integer = &printer->feed;
			}
			else if (!strcmp(field, "cut"))
			{
				if (json_node_get_value_type(value) != G_TYPE_BOOLEAN)
				{
					goto invalid;
				}
				printer->cut = json_node_get_boolean(value);
				continue;
			}
			else
			{
				goto invalid;
			}
			if (string)
			{
				if (json_node_get_value_type(value) != G_TYPE_STRING)
				{
					goto invalid;
				}
				g_free(*string);
				*string = g_strdup(json_node_get_string(value));
			}
			else
			{
				gint64	number;

				if (json_node_get_value_type(value) != G_TYPE_INT64)
				{
					goto invalid;
				}
				number = json_node_get_int(value);
				if (number < min || number > max)
				{
					goto invalid;
				}
				*integer = (guint)number;
			}
		}
		if (venture_string_is_empty(printer->name) || venture_string_is_empty(printer->host))
		{
			goto invalid;
		}
		for (cursor = printer->name; *cursor; cursor++)
		{
			if (!g_ascii_isalnum(*cursor) && *cursor != '-' && *cursor != '_')
			{
				goto invalid;
			}
		}
		/* A host is never a URI: credentials and embedded ports have no place here. */
		if (strpbrk(printer->host, "/@ \t\r\n?#"))
		{
			goto invalid;
		}
		if (strchr(printer->host, ':'))
		{
			g_autoptr(GInetAddress)	address = g_inet_address_new_from_string(printer->host);

			if (!address)
			{
				goto invalid;
			}
		}
		if (strcmp(printer->font, "a") && strcmp(printer->font, "b") &&
		   strcmp(printer->font, "auto"))
		{
			goto invalid;
		}
		if (strcmp(printer->codepage, "cp1252") && strcmp(printer->codepage, "cp437") &&
		   strcmp(printer->codepage, "cp858"))
		{
			goto invalid;
		}
		if (strcmp(printer->alignment, "left") && strcmp(printer->alignment, "center") &&
		   strcmp(printer->alignment, "right"))
		{
			goto invalid;
		}
		if (g_hash_table_contains(names, printer->name))
		{
			g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG,
						"Duplicate printing.printers name: %s", printer->name);
			return FALSE;
		}
		g_hash_table_add(names, printer->name);
	}
	if ((*default_name || printers->len) && !g_hash_table_contains(names, default_name))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG,
							"printing.default must name a declared printer");
		return FALSE;
	}
	g_ptr_array_unref(self->printers);
	self->printers = g_steal_pointer(&printers);
	g_free(self->default_printer);
	self->default_printer = g_strdup(default_name);
	return TRUE;
invalid:
	g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG,
						"Invalid printing configuration: require default and printers list; each "
						"printer needs name/host, font a|b|auto, codepage cp1252|cp437|cp858, "
						"alignment left|center|right, bounded integers and boolean cut");
	return FALSE;
}

static void
venture_config_init(VentureConfig *self)
{
	gsize i;

	self->printers = g_ptr_array_new_with_free_func(printer_free);
	self->default_printer = g_strdup("");

	self->module_switches = g_hash_table_new_full(g_str_hash, g_str_equal,
	                                              g_free, NULL);
	self->values = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                                     venture_config_free_value);
	self->explicit = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

	/* Seed every setting with its declared default, so a getter never has
	 * to distinguish "unset" from "default" and the YAML writer can emit a
	 * complete document. */
	for (i = 0; i < VENTURE_CONFIG_N_SETTINGS; i++)
	{
		const VentureConfigSetting *setting;
		GValue value = G_VALUE_INIT;

		setting = &venture_config_settings[i];

		if (NULL != setting->enum_type_func)
		{
			g_value_init(&value, setting->enum_type_func());
			/* The zero value of every configuration enum is its
			 * intended default, which for the AI policy is the
			 * most restrictive one. */
			g_value_set_enum(&value, 0);
		}
		else if (G_TYPE_STRING == setting->value_type)
		{
			g_value_init(&value, G_TYPE_STRING);
			g_value_set_string(&value, setting->default_string);
		}
		else if (G_TYPE_INT64 == setting->value_type)
		{
			g_value_init(&value, G_TYPE_INT64);
			g_value_set_int64(&value, setting->default_int);
		}
		else if (G_TYPE_BOOLEAN == setting->value_type)
		{
			g_value_init(&value, G_TYPE_BOOLEAN);
			g_value_set_boolean(&value, setting->default_bool);
		}
		else
		{
			g_value_init(&value, G_TYPE_STRV);
			g_value_set_boxed(&value, NULL);
		}

		g_object_set_property(G_OBJECT(self), setting->name, &value);
		g_value_unset(&value);
	}

	/* The AI policy defaults to staging writes for approval rather than
	 * to the zero value, which would be read-only and make the assistant
	 * useless for anything but questions. */
	g_object_set(self, "ai-policy", VENTURE_AI_POLICY_CONFIRM_WRITES, NULL);

	/* Seeding went through the setter; none of it was set by anybody. */
	g_hash_table_remove_all(self->explicit);
}

VentureConfig *
venture_config_new(void)
{
	return g_object_new(VENTURE_TYPE_CONFIG, NULL);
}

/* --- YAML --------------------------------------------------------------- */

static const VentureConfigSetting *
venture_config_find_setting(
	const gchar	*section,
	const gchar	*key
){
	gsize i;

	for (i = 0; i < VENTURE_CONFIG_N_SETTINGS; i++)
	{
		const VentureConfigSetting *setting;

		setting = &venture_config_settings[i];

		if (NULL == setting->section)
			continue;

		if ((0 == g_strcmp0(setting->section, section)) &&
		    (0 == g_strcmp0(setting->key, key)))
			return setting;
	}

	return NULL;
}

static gboolean
venture_config_section_exists(const gchar *section)
{
	gsize i;

	for (i = 0; i < VENTURE_CONFIG_N_SETTINGS; i++)
	{
		if (0 == g_strcmp0(venture_config_settings[i].section, section))
			return TRUE;
	}

	return FALSE;
}

/*
 * A setting whose value is itself a credential. The describe answer says
 * only whether it is set, the way it does for the *_env settings.
 */
static gboolean
venture_config_setting_is_secret(const VentureConfigSetting *setting)
{
	return (0 == g_strcmp0(setting->name, "stripe-connect-secret-key")) ||
	       (0 == g_strcmp0(setting->name, "stripe-connect-webhook-secret"));
}

/*
 * Applies one section of the parsed document. Unknown keys are collected
 * rather than ignored: a setting that silently does nothing because of a
 * typo is the most confusing configuration failure there is, and the whole
 * point of enumerating settings is to be able to catch it.
 */
static void
venture_config_apply_section(
	VentureConfig	*self,
	const gchar	*section,
	JsonObject	*object,
	GPtrArray	*unknown
){
	g_autoptr(GList) members = NULL;
	GList *iter;

	members = json_object_get_members(object);

	for (iter = members; NULL != iter; iter = iter->next)
	{
		const VentureConfigSetting *setting;
		g_auto(GValue) value = G_VALUE_INIT;
		g_autoptr(GError) local_error = NULL;
		GParamSpec *pspec;
		JsonNode *node;

		node = json_object_get_member(object, iter->data);

		/* A mapping is a nested section such as stripe.connect, when a
		 * setting lives there; otherwise it is an unknown key as before. */
		if (JSON_NODE_HOLDS_OBJECT(node))
		{
			g_autofree gchar *nested = g_strdup_printf("%s.%s", section, (const gchar *)iter->data);
			if (venture_config_section_exists(nested))
			{
				venture_config_apply_section(self, nested, json_node_get_object(node), unknown);
				continue;
			}
		}

		setting = venture_config_find_setting(section, iter->data);

		if (NULL == setting)
		{
			g_ptr_array_add(unknown,
			                g_strdup_printf("%s.%s", section,
			                                (const gchar *)iter->data));
			continue;
		}

		pspec = g_object_class_find_property(
			G_OBJECT_GET_CLASS(self), setting->name);

		if (!venture_json_value_from_node(node, pspec->value_type,
		                                  &value, &local_error))
		{
			g_warning("Ignoring %s.%s: %s", section,
			          (const gchar *)iter->data, local_error->message);
			continue;
		}

		g_object_set_property(G_OBJECT(self), setting->name, &value);
	}
}

/*
 * Whether a module name may appear as a configuration key. The same
 * alphabet venture_module_registry_add() enforces, checked here too so a
 * malformed key is reported where it was written.
 */
static gboolean
venture_config_module_name_is_valid(const gchar *name)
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
 * Applies the `modules` section. Each key is a module name and its value
 * is either a bare boolean or a mapping with an `enabled` key:
 *
 *   modules:
 *     crm: false
 *     factory:
 *       enabled: true
 *
 * Both spellings are accepted because the short one is what a person
 * writes and the long one is what leaves room for per-module settings
 * later. Anything else under a module is reported as unknown, the same
 * way a misspelt setting anywhere else is.
 *
 * Whether a name is a real module is not known here -- a plugin can add
 * one -- so that check lives in venture_module_registry_check_configured()
 * and runs once plugins have loaded.
 */
static void
venture_config_apply_modules_section(
	VentureConfig	*self,
	JsonObject	*object,
	GPtrArray	*unknown
){
	g_autoptr(GList) members = NULL;
	GList *iter;

	members = json_object_get_members(object);

	for (iter = members; NULL != iter; iter = iter->next)
	{
		const gchar *name;
		JsonNode *node;

		name = iter->data;
		node = json_object_get_member(object, name);

		if (!venture_config_module_name_is_valid(name))
		{
			g_warning("Ignoring modules.%s: not a module name (use "
			          "lowercase letters, digits, - and _)", name);
			continue;
		}

		if (JSON_NODE_HOLDS_VALUE(node) &&
		    (G_TYPE_BOOLEAN == json_node_get_value_type(node)))
		{
			venture_config_set_module_enabled(self, name,
			                                  json_node_get_boolean(node));
			continue;
		}

		if (JSON_NODE_HOLDS_OBJECT(node))
		{
			g_autoptr(GList) keys = NULL;
			JsonObject *settings;
			JsonNode *enabled;
			GList *key;

			settings = json_node_get_object(node);
			enabled = json_object_get_member(settings, "enabled");

			if ((NULL != enabled) && JSON_NODE_HOLDS_VALUE(enabled) &&
			    (G_TYPE_BOOLEAN == json_node_get_value_type(enabled)))
			{
				venture_config_set_module_enabled(
					self, name, json_node_get_boolean(enabled));
			}
			else if (NULL != enabled)
			{
				g_warning("Ignoring modules.%s.enabled: expected "
				          "true or false", name);
			}

			keys = json_object_get_members(settings);

			for (key = keys; NULL != key; key = key->next)
			{
				if (0 != g_strcmp0(key->data, "enabled"))
				{
					g_ptr_array_add(unknown,
					                g_strdup_printf("modules.%s.%s", name,
					                                (const gchar *)key->data));
				}
			}

			continue;
		}

		g_warning("Ignoring modules.%s: expected true, false, or a "
		          "mapping with an enabled key", name);
	}
}

void
venture_config_set_module_enabled(
	VentureConfig	*self,
	const gchar	*module_name,
	gboolean	 enabled
){
	g_return_if_fail(VENTURE_IS_CONFIG(self));
	g_return_if_fail(NULL != module_name);

	g_hash_table_insert(self->module_switches, g_strdup(module_name),
	                    GINT_TO_POINTER(enabled ? 1 : 0));

	g_signal_emit(self, venture_config_signals[SIGNAL_MODULE_SWITCH_CHANGED],
	              0, module_name);
}

void
venture_config_clear_module_switch(
	VentureConfig	*self,
	const gchar	*module_name
){
	g_return_if_fail(VENTURE_IS_CONFIG(self));
	g_return_if_fail(NULL != module_name);

	g_hash_table_remove(self->module_switches, module_name);

	g_signal_emit(self, venture_config_signals[SIGNAL_MODULE_SWITCH_CHANGED],
	              0, module_name);
}

gboolean
venture_config_get_module_switch(
	VentureConfig	*self,
	const gchar	*module_name,
	gboolean	*out_enabled
){
	gpointer value;

	g_return_val_if_fail(VENTURE_IS_CONFIG(self), FALSE);
	g_return_val_if_fail(NULL != module_name, FALSE);

	if (!g_hash_table_lookup_extended(self->module_switches, module_name,
	                                  NULL, &value))
		return FALSE;

	if (NULL != out_enabled)
		*out_enabled = (0 != GPOINTER_TO_INT(value));

	return TRUE;
}

gchar **
venture_config_list_module_switches(VentureConfig *self)
{
	g_autoptr(GPtrArray) names = NULL;
	g_autoptr(GList) keys = NULL;
	GList *iter;

	g_return_val_if_fail(VENTURE_IS_CONFIG(self), NULL);

	keys = g_hash_table_get_keys(self->module_switches);
	keys = g_list_sort(keys, (GCompareFunc)g_strcmp0);
	names = g_ptr_array_new();

	for (iter = keys; NULL != iter; iter = iter->next)
		g_ptr_array_add(names, g_strdup(iter->data));

	g_ptr_array_add(names, NULL);

	return (gchar **)g_ptr_array_free(g_steal_pointer(&names), FALSE);
}

gboolean
venture_config_theme_is_valid(const gchar *theme)
{
	static const gchar *const themes[] = {
		"system", "light", "dark", "mocha", NULL
	};

	return (NULL != theme) && g_strv_contains(themes, theme);
}

gboolean
venture_config_look_is_valid(const gchar *look)
{
	static const gchar *const looks[] = { "classic", "industrial", NULL };

	return (NULL != look) && g_strv_contains(looks, look);
}

gboolean
venture_config_apply_yaml_string(
	VentureConfig	 *self,
	const gchar	 *yaml,
	GError		**error
){
	g_autoptr(YamlParser) parser = NULL;
	g_autoptr(JsonNode) root = NULL;
	g_autoptr(GError) local_error = NULL;
	g_autoptr(GPtrArray) unknown = NULL;
	g_autoptr(GList) sections = NULL;
	YamlNode *yaml_root;
	JsonObject *object;
	GList *iter;

	g_return_val_if_fail(VENTURE_IS_CONFIG(self), FALSE);
	g_return_val_if_fail(NULL != yaml, FALSE);

	parser = yaml_parser_new();

	if (!yaml_parser_load_from_data(parser, yaml, -1, &local_error))
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG,
		            "Invalid YAML: %s", local_error->message);
		return FALSE;
	}

	yaml_root = yaml_parser_get_root(parser);

	/* An empty document is valid and simply changes nothing. */
	if ((NULL == yaml_root) || yaml_node_is_null(yaml_root))
		return TRUE;

	/* Converting to JSON lets the same tolerant value decoder handle both
	 * formats, so "8747" and 8747 mean the same thing in either. */
	root = yaml_node_to_json_node(yaml_root);

	if ((NULL == root) || !JSON_NODE_HOLDS_OBJECT(root))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG,
		                    "The configuration must be a mapping of sections");
		return FALSE;
	}

	object = json_node_get_object(root);
	sections = json_object_get_members(object);
	unknown = g_ptr_array_new_with_free_func(g_free);

	for (iter = sections; NULL != iter; iter = iter->next)
	{
		JsonNode *section_node;

		section_node = json_object_get_member(object, iter->data);

		if (0 == g_strcmp0(iter->data, "printing"))
		{
			if (!venture_config_apply_printing(self, section_node, error))
			{
				return FALSE;
			}
			continue;
		}

		if (!JSON_NODE_HOLDS_OBJECT(section_node))
		{
			g_ptr_array_add(unknown, g_strdup(iter->data));
			continue;
		}

		if (0 == g_strcmp0(iter->data, "modules"))
		{
			venture_config_apply_modules_section(
				self, json_node_get_object(section_node), unknown);
			continue;
		}

		venture_config_apply_section(self, iter->data,
		                             json_node_get_object(section_node),
		                             unknown);
	}

	if (unknown->len > 0)
	{
		g_autofree gchar *list = NULL;

		g_ptr_array_add(unknown, NULL);
		list = g_strjoinv(", ", (gchar **)unknown->pdata);

		/* A warning rather than an error: an unknown key is usually a
		 * setting from a newer or older version, and refusing to start
		 * over one would be worse than carrying on without it. */
		g_warning("Ignoring unknown configuration settings: %s", list);
	}

	return TRUE;
}

gboolean
venture_config_apply_yaml_file(
	VentureConfig	 *self,
	const gchar	 *path,
	GError		**error
){
	g_autofree gchar *contents = NULL;
	g_autoptr(GError) local_error = NULL;

	g_return_val_if_fail(VENTURE_IS_CONFIG(self), FALSE);
	g_return_val_if_fail(NULL != path, FALSE);

	if (!g_file_get_contents(path, &contents, NULL, &local_error))
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG,
		            "Cannot read %s: %s", path, local_error->message);
		return FALSE;
	}

	if (!venture_config_apply_yaml_string(self, contents, error))
	{
		g_prefix_error(error, "%s: ", path);
		return FALSE;
	}

	g_free(self->loaded_from);
	self->loaded_from = g_strdup(path);

	return TRUE;
}

/* --- Environment --------------------------------------------------------- */

void
venture_config_apply_environment(VentureConfig *self)
{
	gsize i;

	g_return_if_fail(VENTURE_IS_CONFIG(self));

	for (i = 0; i < VENTURE_CONFIG_N_SETTINGS; i++)
	{
		const VentureConfigSetting *setting;
		g_autofree gchar *variable = NULL;
		g_autofree gchar *upper = NULL;
		g_auto(GValue) value = G_VALUE_INIT;
		g_autoptr(GError) local_error = NULL;
		g_autoptr(JsonNode) node = NULL;
		GParamSpec *pspec;
		const gchar *text;

		setting = &venture_config_settings[i];

		upper = g_ascii_strup(setting->name, -1);
		g_strdelimit(upper, "-", '_');
		variable = g_strdup_printf("VENTURE_%s", upper);

		text = g_getenv(variable);

		if (NULL == text)
			continue;

		pspec = g_object_class_find_property(G_OBJECT_GET_CLASS(self),
		                                     setting->name);

		/* A list-valued setting takes a comma-separated environment
		 * value, which is the only sane encoding for one variable. */
		if (G_TYPE_STRV == pspec->value_type)
		{
			g_auto(GStrv) parts = NULL;

			parts = g_strsplit(text, ",", -1);
			g_object_set(self, setting->name, parts, NULL);
			continue;
		}

		node = json_node_init_string(json_node_alloc(), text);

		if (!venture_json_value_from_node(node, pspec->value_type,
		                                  &value, &local_error))
		{
			g_warning("Ignoring %s: %s", variable, local_error->message);
			continue;
		}

		g_object_set_property(G_OBJECT(self), setting->name, &value);
	}

	/*
	 * VENTURE_MODULE_<NAME>=true|false switches a module, the way
	 * VENTURE_<SECTION>_<KEY> sets a setting. The whole environment is
	 * scanned rather than a known list looked up, because the module
	 * names are not a known list: a plugin's module is switched the same
	 * way. The name is lowercased back, so VENTURE_MODULE_CRM is
	 * modules.crm.
	 */
	{
		g_auto(GStrv) names = NULL;
		gsize n;

		names = g_listenv();

		for (n = 0; (NULL != names) && (NULL != names[n]); n++)
		{
			g_autofree gchar *module_name = NULL;
			g_autoptr(JsonNode) node = NULL;
			g_auto(GValue) value = G_VALUE_INIT;
			g_autoptr(GError) local_error = NULL;
			const gchar *text;

			if (!g_str_has_prefix(names[n], "VENTURE_MODULE_"))
				continue;

			module_name = g_ascii_strdown(
				names[n] + strlen("VENTURE_MODULE_"), -1);

			if (!venture_config_module_name_is_valid(module_name))
			{
				g_warning("Ignoring %s: not a module name", names[n]);
				continue;
			}

			text = g_getenv(names[n]);

			if (NULL == text)
				continue;

			node = json_node_init_string(json_node_alloc(), text);

			if (!venture_json_value_from_node(node, G_TYPE_BOOLEAN, &value,
			                                  &local_error))
			{
				g_warning("Ignoring %s: %s", names[n],
				          local_error->message);
				continue;
			}

			venture_config_set_module_enabled(self, module_name,
			                                  g_value_get_boolean(&value));
		}
	}
}

/* --- Compiled C configuration -------------------------------------------- */

gboolean
venture_config_apply_c_config(
	VentureConfig	 *self,
	const gchar	 *path,
	GError		**error
){
#ifdef VENTURE_SERVER_BUILD
	g_autoptr(VentureCrispyHost) host = NULL;
	g_autofree gchar *cache_dir = NULL;
	VentureConfigureFunc configure = NULL;
	gpointer symbol = NULL;

	g_return_val_if_fail(VENTURE_IS_CONFIG(self), FALSE);
	g_return_val_if_fail(NULL != path, FALSE);

	if (!g_file_test(path, G_FILE_TEST_EXISTS))
		return TRUE;

	cache_dir = g_build_filename(venture_config_get_state_dir(self),
	                             "crispy-cache", NULL);
	host = venture_crispy_host_new(cache_dir, error);

	if (NULL == host)
		return FALSE;

	if (!venture_crispy_host_lookup(host, path, "venture_configure",
	                                &symbol, NULL, error))
		return FALSE;

	configure = (VentureConfigureFunc)symbol;

	if (!configure(self, error))
	{
		if ((NULL != error) && (NULL == *error))
		{
			g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG,
			            "%s: venture_configure() refused to continue "
			            "without saying why", path);
		}

		return FALSE;
	}

	return TRUE;
#else
	g_return_val_if_fail(VENTURE_IS_CONFIG(self), FALSE);

	/* libventure-core.a has no compiler dependency; a CLI-only build
	 * simply has no compiled configuration. */
	g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_UNSUPPORTED,
	                    "This build has no support for compiled C configuration");
	(void)path;

	return FALSE;
#endif
}

/* --- Loading ------------------------------------------------------------- */

VentureConfig *
venture_config_load(
	const gchar	 *explicit_path,
	GError		**error
){
	g_autoptr(VentureConfig) self = NULL;
	g_autofree gchar *user_path = NULL;
	g_autofree gchar *user_c_path = NULL;
	const gchar *system_path = VENTURE_SYSCONFDIR "/venture/config.yaml";

	self = venture_config_new();

	/* The compiled defaults are applied as YAML rather than assumed, so
	 * the shipped document is exercised on every single startup and
	 * cannot rot into something that no longer parses. */
	if (!venture_config_apply_yaml_string(self, venture_default_yaml_config,
	                                      error))
	{
		g_prefix_error(error, "built-in defaults: ");
		return NULL;
	}

	if (g_file_test(system_path, G_FILE_TEST_EXISTS))
	{
		if (!venture_config_apply_yaml_file(self, system_path, error))
			return NULL;
	}

	user_path = g_build_filename(g_get_user_config_dir(), "venture",
	                             "config.yaml", NULL);

	if (g_file_test(user_path, G_FILE_TEST_EXISTS))
	{
		if (!venture_config_apply_yaml_file(self, user_path, error))
			return NULL;
	}

	if (NULL != explicit_path)
	{
		/* A file named explicitly must exist. Silently carrying on with
		 * defaults because of a mistyped path is exactly the failure
		 * that wastes an afternoon. */
		if (!venture_config_apply_yaml_file(self, explicit_path, error))
			return NULL;
	}

	/* The compiled configuration sits beside whichever YAML file was
	 * loaded last, so the pair travels together. */
	{
		g_autofree gchar *directory = NULL;

		directory = (NULL != self->loaded_from)
			? g_path_get_dirname(self->loaded_from)
			: g_build_filename(g_get_user_config_dir(), "venture", NULL);

		user_c_path = g_build_filename(directory, "config.c", NULL);
	}

	if (g_file_test(user_c_path, G_FILE_TEST_EXISTS))
	{
		if (!venture_config_apply_c_config(self, user_c_path, error))
			return NULL;
	}

	venture_config_apply_environment(self);

	/* Apply the currency now so that every VentureMoney created from here
	 * on defaults correctly, including during migration and seeding. */
	{
		g_autofree gchar *currency = NULL;

		g_object_get(self, "locale-default-currency", &currency, NULL);

		if (venture_currency_is_valid(currency))
			venture_money_set_default_currency(currency);
	}

	return g_steal_pointer(&self);
}

/* --- Validation ---------------------------------------------------------- */

gboolean
venture_config_is_set(
	VentureConfig	*self,
	const gchar	*name
){
	g_return_val_if_fail(VENTURE_IS_CONFIG(self), FALSE);
	g_return_val_if_fail(NULL != name, FALSE);

	/* The table holds every property written by a file, the
	 * environment, compiled config or code, so a value that only
	 * follows another setting is not in it. */
	return g_hash_table_contains(self->explicit, name);
}

gboolean
venture_config_is_following(
	VentureConfig	*self,
	const gchar	*name
){
	guint i;

	g_return_val_if_fail(VENTURE_IS_CONFIG(self), FALSE);
	g_return_val_if_fail(NULL != name, FALSE);

	/* Only a setting declared to follow another one can be following,
	 * and only while nobody has written it down. */
	if (g_hash_table_contains(self->explicit, name))
		return FALSE;
	for (i = 0; i < VENTURE_CONFIG_N_SETTINGS; i++)
	{
		const VentureConfigSetting *setting = &venture_config_settings[i];

		if (0 == g_strcmp0(setting->name, name))
			return NULL != setting->follows;
	}
	return FALSE;
}

gboolean
venture_config_validate(
	VentureConfig	 *self,
	GError		**error
){
	g_autofree gchar *bind_address = NULL;
	g_autofree gchar *uri = NULL;
	g_autofree gchar *certificate = NULL;
	g_autofree gchar *key = NULL;
	g_autofree gchar *currency = NULL;
	gint64 port;
	gint64 fiscal_month;
	gboolean require_auth;

	g_return_val_if_fail(VENTURE_IS_CONFIG(self), FALSE);

	g_object_get(self,
	             "server-bind-address", &bind_address,
	             "server-port", &port,
	             "server-tls-certificate", &certificate,
	             "server-tls-private-key", &key,
	             "database-uri", &uri,
	             "security-require-auth", &require_auth,
	             "locale-default-currency", &currency,
	             "locale-fiscal-year-start-month", &fiscal_month,
	             NULL);

	{
		g_autofree gchar *theme = NULL;

		g_object_get(self, "ui-theme", &theme, NULL);

		if (!venture_config_theme_is_valid(theme))
		{
			g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG,
			            "ui.theme must be system, light, dark or mocha, "
			            "not \"%s\"", (NULL != theme) ? theme : "");
			return FALSE;
		}
	}

	{
		g_autofree gchar *look = NULL;

		g_object_get(self, "ui-look", &look, NULL);

		if (!venture_config_look_is_valid(look))
		{
			g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG,
			            "ui.look must be classic or industrial, not \"%s\"",
			            (NULL != look) ? look : "");
			return FALSE;
		}
	}

	/*
	 * The LQL bounds are what stop a query from scanning a whole table or
	 * holding the server, so neither may be switched off: zero would mean
	 * "no limit" to LQL itself.
	 */
	{
		gint64 max_rows;
		gint64 timeout_ms;
		gint64 max_bytes;

		g_object_get(self, "query-max-rows", &max_rows,
		             "query-timeout-ms", &timeout_ms,
		             "query-max-bytes", &max_bytes, NULL);

		if ((max_rows < 1) || (max_rows > VENTURE_CONFIG_QUERY_MAX_ROWS_CEILING))
		{
			g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG,
			            "query.max_rows must be between 1 and %d, not %"
			            G_GINT64_FORMAT, VENTURE_CONFIG_QUERY_MAX_ROWS_CEILING,
			            max_rows);
			return FALSE;
		}

		if ((timeout_ms < 1) || (timeout_ms > VENTURE_CONFIG_QUERY_TIMEOUT_CEILING))
		{
			g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG,
			            "query.timeout_ms must be between 1 and %d, not %"
			            G_GINT64_FORMAT, VENTURE_CONFIG_QUERY_TIMEOUT_CEILING,
			            timeout_ms);
			return FALSE;
		}

		/* The memory budget cannot be switched off either: one query
		 * that concatenates large strings must not take the process. */
		if ((max_bytes < VENTURE_CONFIG_QUERY_MAX_BYTES_FLOOR) ||
		    (max_bytes > VENTURE_CONFIG_QUERY_MAX_BYTES_CEILING))
		{
			g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG,
			            "query.max_bytes must be between %d and %d, not %"
			            G_GINT64_FORMAT, VENTURE_CONFIG_QUERY_MAX_BYTES_FLOOR,
			            VENTURE_CONFIG_QUERY_MAX_BYTES_CEILING, max_bytes);
			return FALSE;
		}
	}

	if ((port < 1) || (port > 65535))
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG,
		            "server.port must be between 1 and 65535, not %"
		            G_GINT64_FORMAT, port);
		return FALSE;
	}

	/*
	 * Refusing to serve unauthenticated on a non-loopback address is the
	 * one hard rule here. This API can read and rewrite financial records
	 * and drive an AI that can do the same; exposing it to a network with
	 * no authentication is not a configuration choice, it is an accident.
	 */
	if (!require_auth &&
	    (0 != g_strcmp0(bind_address, "127.0.0.1")) &&
	    (0 != g_strcmp0(bind_address, "::1")) &&
	    (0 != g_strcmp0(bind_address, "localhost")))
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG,
		            "security.require_auth is off while server.bind_address "
		            "is \"%s\". Anything that can reach that address could "
		            "read and change your records. Either bind to 127.0.0.1 "
		            "or turn authentication on.",
		            bind_address);
		return FALSE;
	}

	/* Half-configured TLS would silently fall back to plain HTTP, which
	 * is the opposite of what someone setting one of these two wanted. */
	if (venture_string_is_empty(certificate) != venture_string_is_empty(key))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG,
		                    "server.tls_certificate and server.tls_private_key "
		                    "must be set together");
		return FALSE;
	}

	if (venture_string_is_empty(uri))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG,
		                    "database.uri is required");
		return FALSE;
	}

	if (!g_str_has_prefix(uri, "sqlite://") &&
	    !g_str_has_prefix(uri, "postgres://") &&
	    !g_str_has_prefix(uri, "postgresql://"))
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG,
		            "database.uri must begin with sqlite:// or postgres://, "
		            "not \"%s\"", uri);
		return FALSE;
	}

#ifndef VENTURE_HAVE_POSTGRES
	if (g_str_has_prefix(uri, "postgres"))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_UNSUPPORTED,
		                    "This build has no PostgreSQL support. Rebuild "
		                    "with libpq installed, or use a sqlite:// URI.");
		return FALSE;
	}
#endif

	if (!venture_currency_is_valid(currency))
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG,
		            "locale.default_currency must be a currency code (a letter "
		            "followed by 1 to 14 letters, digits or underscores, such as "
		            "USD or GOLD), not \"%s\"", currency);
		return FALSE;
	}

	{
		gint64 hourly_days;
		gint64 daily_days;
		gint64 max_store_mb;
		gint64 stale_minutes;
		gint64 idle_days;
		gint64 upkeep_hour;
		g_autofree gchar *metrics_access = NULL;

		g_object_get(self,
		             "series-hourly-days", &hourly_days,
		             "series-daily-days", &daily_days,
		             "series-max-store-mb", &max_store_mb,
		             "series-stale-minutes", &stale_minutes,
		             "series-idle-days", &idle_days,
		             "series-upkeep-hour", &upkeep_hour,
		             "metrics-access", &metrics_access,
		             NULL);

		if ((idle_days < 0) || (idle_days > G_MAXINT32))
		{
			g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG,
			                    "series.idle_days must be zero or more");
			return FALSE;
		}

		if ((upkeep_hour < -1) || (upkeep_hour > 23))
		{
			g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG,
			                    "series.upkeep_hour must be -1 or an hour from 0 to 23 (UTC)");
			return FALSE;
		}

		/* A misspelt value must not quietly mean "off" -- nor "on". The
		 * YAML reader turns an unquoted, and even a quoted, off into
		 * false; both mean off, which is the safe reading of either. */
		if ((0 != g_strcmp0(metrics_access, "off")) &&
		    (0 != g_strcmp0(metrics_access, "false")) &&
		    (0 != g_strcmp0(metrics_access, "loopback")) &&
		    (0 != g_strcmp0(metrics_access, "token")) &&
		    (0 != g_strcmp0(metrics_access, "loopback_or_token")))
		{
			g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG,
			            "metrics.access must be off, loopback, token or "
			            "loopback_or_token, not \"%s\"", metrics_access);
			return FALSE;
		}

		/*
		 * The store takes these as unsigned counts; a negative one would
		 * arrive as a retention of four billion days, which is "forever"
		 * spelt in a way nobody meant.
		 */
		if ((hourly_days < 0) || (daily_days < 0) || (max_store_mb < 0) ||
		    (hourly_days > G_MAXINT32) || (daily_days > G_MAXINT32))
		{
			g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG,
			                    "series.hourly_days, series.daily_days and "
			                    "series.max_store_mb must be zero or more");
			return FALSE;
		}

		/* Zero would mark every price stale the moment it arrived. */
		if ((stale_minutes < 1) || (stale_minutes > 10080))
		{
			g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG,
			                    "series.stale_minutes must be 1 to 10080 (a week)");
			return FALSE;
		}
	}

	{
		gint64 max_response_mb;
		gint64 max_push_mb;
		gint64 request_timeout;
		gint64 max_records;
		gint64 run_window;

		g_object_get(self,
		             "feeds-max-response-mb", &max_response_mb,
		             "feeds-max-push-mb", &max_push_mb,
		             "feeds-request-timeout", &request_timeout,
		             "feeds-max-records-per-run", &max_records,
		             "feeds-run-window-minutes", &run_window,
		             NULL);

		/*
		 * The worker takes these frozen into each source; a zero cap or
		 * deadline would make every fetch fail in a way that looks like
		 * the far end's fault, so it is refused here, at startup.
		 */
		if ((max_response_mb < 1) || (max_response_mb > 4096) ||
		    (max_push_mb < 1) || (max_push_mb > 4096) ||
		    (request_timeout < 1) || (request_timeout > 3600))
		{
			g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG,
			                    "feeds.max_response_mb and feeds.max_push_mb must be "
			                    "1 to 4096 and feeds.request_timeout 1 to 3600 seconds");
			return FALSE;
		}

		if ((max_records < 0) || (max_records > 100000) ||
		    (run_window < 0) || (run_window > 1440))
		{
			g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG,
			                    "feeds.max_records_per_run must be 0 to 100000 "
			                    "and feeds.run_window_minutes 0 to 1440");
			return FALSE;
		}
	}

	if ((fiscal_month < 1) || (fiscal_month > 12))
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG,
		            "locale.fiscal_year_start_month must be 1 to 12, not %"
		            G_GINT64_FORMAT, fiscal_month);
		return FALSE;
	}

	/*
	 * Modules last, once every plain setting has passed: the built-in
	 * modules and the legacy switches are known here, so "invoicing is
	 * on but the CRM is off" is caught before a database is opened. A
	 * plugin's module is checked again once plugins have loaded, in
	 * venture_module_registry_check_configured().
	 */
	{
		g_autoptr(VentureModuleRegistry) modules = NULL;
		g_autoptr(GError) local_error = NULL;

		modules = venture_module_registry_new();
		venture_module_registry_register_builtins(modules);

		if (!venture_module_registry_configure(modules, self, &local_error))
		{
			g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG,
			            "modules: %s", local_error->message);
			return FALSE;
		}
#ifdef VENTURE_SERVER_BUILD
		if (venture_module_registry_is_enabled(modules, "ocr")) {
			g_autofree gchar *executable = NULL;
			g_object_get(self, "ocr-executable", &executable, NULL);
			if (!venture_ocr_local_check(executable, error)) return FALSE;
		}
#endif

	}

	return TRUE;
}

/* --- Serialisation ------------------------------------------------------- */

gchar *
venture_config_to_yaml(
	VentureConfig	*self,
	gboolean	 include_defaults
){
	g_autoptr(GString) yaml = NULL;
	const gchar *current_section = NULL;
	g_autofree gchar *current_top = NULL;
	gsize i;

	g_return_val_if_fail(VENTURE_IS_CONFIG(self), NULL);

	yaml = g_string_new("# VENTURE configuration\n");

	for (i = 0; i < VENTURE_CONFIG_N_SETTINGS; i++)
	{
		const VentureConfigSetting *setting;
		g_auto(GValue) value = G_VALUE_INIT;
		GParamSpec *pspec;
		const gchar *indent;

		setting = &venture_config_settings[i];

		if (NULL == setting->section)
			continue;

		/* Unset, it is the setting it follows. Writing the derived
		 * value down would pin it, and a default false would turn the
		 * hosted default off on the next load. */
		if ((NULL != setting->follows) &&
		    !g_hash_table_contains(self->explicit, setting->name))
			continue;

		pspec = g_object_class_find_property(G_OBJECT_GET_CLASS(self),
		                                     setting->name);

		g_value_init(&value, pspec->value_type);
		g_object_get_property(G_OBJECT(self), setting->name, &value);

		/* An explicit value of a follower is never a default: a false
		 * left out would read back as the setting it follows. */
		if (!include_defaults && (NULL == setting->follows) &&
		    g_param_value_defaults(pspec, &value))
			continue;

		/* A dotted section such as stripe.connect is written as a
		 * mapping inside its parent, so the file reads back the same. */
		if (0 != g_strcmp0(current_section, setting->section))
		{
			const gchar *dot = strchr(setting->section, '.');
			g_autofree gchar *top = (NULL != dot)
				? g_strndup(setting->section, (gsize)(dot - setting->section))
				: g_strdup(setting->section);

			if (0 != g_strcmp0(current_top, top))
			{
				g_string_append_printf(yaml, "\n%s:\n", top);
				g_free(current_top);
				current_top = g_steal_pointer(&top);
			}

			if (NULL != dot)
				g_string_append_printf(yaml, "  %s:\n", dot + 1);

			current_section = setting->section;
		}

		indent = (NULL != strchr(setting->section, '.')) ? "    " : "  ";

		if (G_TYPE_STRV == pspec->value_type)
		{
			const gchar * const *items;
			gsize item;

			items = g_value_get_boxed(&value);

			if ((NULL == items) || (NULL == items[0]))
			{
				g_string_append_printf(yaml, "%s%s: []\n", indent, setting->key);
				continue;
			}

			g_string_append_printf(yaml, "%s%s:\n", indent, setting->key);

			for (item = 0; NULL != items[item]; item++)
			{
				g_string_append_printf(yaml, "%s  - \"%s\"\n",
				                       indent, items[item]);
			}

			continue;
		}

		if (G_TYPE_BOOLEAN == pspec->value_type)
		{
			g_string_append_printf(yaml, "%s%s: %s\n", indent, setting->key,
			                       g_value_get_boolean(&value)
			                               ? "true" : "false");
			continue;
		}

		if (G_TYPE_INT64 == pspec->value_type)
		{
			g_string_append_printf(yaml, "%s%s: %" G_GINT64_FORMAT "\n",
			                       indent, setting->key, g_value_get_int64(&value));
			continue;
		}

		if (G_TYPE_IS_ENUM(pspec->value_type))
		{
			g_string_append_printf(yaml, "%s%s: \"%s\"\n", indent, setting->key,
			                       venture_enum_to_nick(pspec->value_type,
			                                            g_value_get_enum(&value)));
			continue;
		}

		g_string_append_printf(yaml, "%s%s: \"%s\"\n", indent, setting->key,
		                       (NULL != g_value_get_string(&value))
		                               ? g_value_get_string(&value) : "");
	}

	if (include_defaults || self->printers->len)
	{
		g_string_append_printf(yaml,
							   "\nprinting:\n  default: \"%s\"\n  printers:", self->default_printer);
		if (!self->printers->len)
		{
			g_string_append(yaml, " []\n");
		}
		else
		{
			g_string_append_c(yaml, '\n');
		}
		for (i = 0; i < self->printers->len; i++)
		{
			const VenturePrinter	*printer = g_ptr_array_index(self->printers, i);
			g_autoptr(JsonNode)		host_node = json_node_new(JSON_NODE_VALUE);
			g_autofree gchar		*host_json = NULL;

			json_node_set_string(host_node, printer->host);
			host_json = json_to_string(host_node, FALSE);
			g_string_append_printf(
				yaml,
				"    - name: \"%s\"\n      host: %s\n      port: %u\n      timeout: %u\n"
				"      font: %s\n      codepage: %s\n      alignment: %s\n      cut: %s\n      feed: "
				"%u\n",
				printer->name, host_json, printer->port, printer->timeout, printer->font,
				printer->codepage, printer->alignment, printer->cut ? "true" : "false", printer->feed);
			if (printer->width)
			{
				g_string_append_printf(yaml, "      width: %u\n", printer->width);
			}
		}
	}

	/* The module switches, only those actually set: an absent module is
	 * on by default, and writing every module out would turn a document
	 * that says what was decided into one that says everything. */
	{
		g_auto(GStrv) names = NULL;
		gsize n;

		names = venture_config_list_module_switches(self);

		if ((NULL != names) && (NULL != names[0]))
		{
			g_string_append(yaml, "\nmodules:\n");

			for (n = 0; NULL != names[n]; n++)
			{
				gboolean enabled = TRUE;

				venture_config_get_module_switch(self, names[n], &enabled);
				g_string_append_printf(yaml, "  %s:\n    enabled: %s\n",
				                       names[n], enabled ? "true" : "false");
			}
		}
	}

	return g_string_free(g_steal_pointer(&yaml), FALSE);
}

JsonNode *
venture_config_describe(VentureConfig *self)
{
	g_autoptr(JsonBuilder) builder = NULL;
	gsize i;

	g_return_val_if_fail(VENTURE_IS_CONFIG(self), NULL);

	builder = json_builder_new();
	json_builder_begin_array(builder);

	for (i = 0; i < VENTURE_CONFIG_N_SETTINGS; i++)
	{
		const VentureConfigSetting *setting;
		g_auto(GValue) value = G_VALUE_INIT;
		GParamSpec *pspec;

		setting = &venture_config_settings[i];

		pspec = g_object_class_find_property(G_OBJECT_GET_CLASS(self),
		                                     setting->name);

		if (NULL == pspec)
			continue;

		json_builder_begin_object(builder);

		json_builder_set_member_name(builder, "name");
		json_builder_add_string_value(builder, setting->name);

		json_builder_set_member_name(builder, "section");
		json_builder_add_string_value(builder,
			(NULL != setting->section) ? setting->section : "");

		json_builder_set_member_name(builder, "key");
		json_builder_add_string_value(builder,
			(NULL != setting->key) ? setting->key : setting->name);

		json_builder_set_member_name(builder, "help");
		json_builder_add_string_value(builder,
			(NULL != setting->blurb) ? setting->blurb : "");

		/*
		 * The environment variable that would override this one. Shown
		 * because the commonest configuration question on a running
		 * server is "which knob do I turn from a compose file".
		 */
		{
			g_autofree gchar *upper = NULL;
			g_autofree gchar *variable = NULL;

			upper = g_ascii_strup(setting->name, -1);
			g_strdelimit(upper, "-", '_');
			variable = g_strdup_printf("VENTURE_%s", upper);

			json_builder_set_member_name(builder, "env");
			json_builder_add_string_value(builder, variable);
		}

		g_value_init(&value, pspec->value_type);
		g_object_get_property(G_OBJECT(self), setting->name, &value);

		json_builder_set_member_name(builder, "value");

		if (G_TYPE_STRING == pspec->value_type)
		{
			const gchar *text;

			text = g_value_get_string(&value);

			if (venture_config_setting_is_secret(setting))
			{
				json_builder_add_string_value(builder, "");
				json_builder_set_member_name(builder, "secret_present");
				json_builder_add_boolean_value(builder, !venture_string_is_empty(text));
			}
			else 			if (0 == g_strcmp0(setting->name, "database-uri"))
			{
				g_autofree gchar *redacted = NULL;

				redacted = venture_string_redact_uri(text);
				json_builder_add_string_value(builder, redacted);
			}
			else
			{
				json_builder_add_string_value(builder,
					(NULL != text) ? text : "");
			}

			json_builder_set_member_name(builder, "type");
			json_builder_add_string_value(builder, "string");
		}
		else if (G_TYPE_INT64 == pspec->value_type)
		{
			json_builder_add_int_value(builder, g_value_get_int64(&value));
			json_builder_set_member_name(builder, "type");
			json_builder_add_string_value(builder, "integer");
		}
		else if (G_TYPE_BOOLEAN == pspec->value_type)
		{
			json_builder_add_boolean_value(builder,
			                               g_value_get_boolean(&value));
			json_builder_set_member_name(builder, "type");
			json_builder_add_string_value(builder, "boolean");
		}
		else if (G_TYPE_STRV == pspec->value_type)
		{
			g_auto(GStrv) items = NULL;
			gsize j;

			items = g_value_dup_boxed(&value);

			json_builder_begin_array(builder);

			for (j = 0; (NULL != items) && (NULL != items[j]); j++)
				json_builder_add_string_value(builder, items[j]);

			json_builder_end_array(builder);

			json_builder_set_member_name(builder, "type");
			json_builder_add_string_value(builder, "list");
		}
		else if (G_TYPE_IS_ENUM(pspec->value_type))
		{
			json_builder_add_string_value(builder,
				venture_enum_to_nick(pspec->value_type,
				                     g_value_get_enum(&value)));

			json_builder_set_member_name(builder, "type");
			json_builder_add_string_value(builder, "enum");
		}
		else
		{
			json_builder_add_null_value(builder);
			json_builder_set_member_name(builder, "type");
			json_builder_add_string_value(builder, "unknown");
		}

		/*
		 * A setting whose name ends in _env holds the NAME of an
		 * environment variable. Reporting whether that variable is
		 * actually set -- never its value -- answers "is the secret
		 * present" without disclosing anything.
		 */
		if (g_str_has_suffix(setting->name, "-env") &&
		    (G_TYPE_STRING == pspec->value_type))
		{
			const gchar *variable;

			variable = g_value_get_string(&value);

			json_builder_set_member_name(builder, "secret_present");
			json_builder_add_boolean_value(builder,
				(!venture_string_is_empty(variable)) &&
				(NULL != g_getenv(variable)));
		}

		json_builder_end_object(builder);
	}

	/* The module switches, in the same shape, so a client reading the
	 * settings sees them beside everything else. */
	{
		g_auto(GStrv) names = NULL;
		gsize n;

		names = venture_config_list_module_switches(self);

		for (n = 0; (NULL != names) && (NULL != names[n]); n++)
		{
			g_autofree gchar *upper = NULL;
			g_autofree gchar *variable = NULL;
			g_autofree gchar *key = NULL;
			g_autofree gchar *name = NULL;
			gboolean enabled = TRUE;

			venture_config_get_module_switch(self, names[n], &enabled);

			upper = g_ascii_strup(names[n], -1);
			g_strdelimit(upper, "-", '_');
			variable = g_strdup_printf("VENTURE_MODULE_%s", upper);
			key = g_strdup_printf("%s.enabled", names[n]);
			name = g_strdup_printf("modules-%s-enabled", names[n]);

			json_builder_begin_object(builder);
			json_builder_set_member_name(builder, "name");
			json_builder_add_string_value(builder, name);
			json_builder_set_member_name(builder, "section");
			json_builder_add_string_value(builder, "modules");
			json_builder_set_member_name(builder, "key");
			json_builder_add_string_value(builder, key);
			json_builder_set_member_name(builder, "description");
			json_builder_add_string_value(builder,
				"Whether the module is enabled");
			json_builder_set_member_name(builder, "env");
			json_builder_add_string_value(builder, variable);
			json_builder_set_member_name(builder, "value");
			json_builder_add_boolean_value(builder, enabled);
			json_builder_set_member_name(builder, "type");
			json_builder_add_string_value(builder, "boolean");
			json_builder_end_object(builder);
		}
	}

	json_builder_end_array(builder);

	return json_builder_get_root(builder);
}

const gchar *
venture_config_get_loaded_from(VentureConfig *self)
{
	g_return_val_if_fail(VENTURE_IS_CONFIG(self), NULL);

	return self->loaded_from;
}

const gchar *
venture_config_get_default_yaml(void)
{
	return venture_default_yaml_config;
}

const gchar *
venture_config_get_default_c_config(void)
{
	return venture_default_c_config;
}

/* --- Accessors ----------------------------------------------------------- */

const gchar *
venture_config_get_secret(
	VentureConfig	*self,
	const gchar	*env_property
){
	g_autofree gchar *variable = NULL;

	g_return_val_if_fail(VENTURE_IS_CONFIG(self), NULL);
	g_return_val_if_fail(NULL != env_property, NULL);

	g_object_get(self, env_property, &variable, NULL);

	if (venture_string_is_empty(variable))
		return NULL;

	return g_getenv(variable);
}

const gchar *
venture_config_get_state_dir(VentureConfig *self)
{
	g_return_val_if_fail(VENTURE_IS_CONFIG(self), NULL);

	if (NULL != self->resolved_state_dir)
		return self->resolved_state_dir;

	{
		g_autofree gchar *configured = NULL;

		g_object_get(self, "state-dir", &configured, NULL);

		self->resolved_state_dir = venture_string_is_empty(configured)
			? g_build_filename(g_get_user_data_dir(), "venture", NULL)
			: g_strdup(configured);
	}

	/* Created on first use rather than at startup, so a command that
	 * never touches state -- `venture --version` -- leaves no trace. */
	if (0 != g_mkdir_with_parents(self->resolved_state_dir, 0700))
	{
		g_warning("Cannot create the state directory %s",
		          self->resolved_state_dir);
	}

	return self->resolved_state_dir;
}

gchar *
venture_config_resolve_path(
	VentureConfig	*self,
	const gchar	*path
){
	g_return_val_if_fail(VENTURE_IS_CONFIG(self), NULL);
	g_return_val_if_fail(NULL != path, NULL);

	if (g_path_is_absolute(path))
		return g_strdup(path);

	return g_build_filename(venture_config_get_state_dir(self), path, NULL);
}

const gchar *
venture_config_get_database_uri(VentureConfig *self)
{
	const GValue *stored;

	g_return_val_if_fail(VENTURE_IS_CONFIG(self), NULL);

	/* Returned without copying, which is safe because the value lives in
	 * the configuration's own table for as long as the object does. */
	stored = g_hash_table_lookup(self->values, "database-uri");

	return (NULL != stored) ? g_value_get_string(stored) : NULL;
}

void
venture_config_set_database_uri(
	VentureConfig	*self,
	const gchar	*uri
){
	g_return_if_fail(VENTURE_IS_CONFIG(self));

	g_object_set(self, "database-uri", uri, NULL);
}

VentureDatabaseBackend
venture_config_get_database_backend(VentureConfig *self)
{
	const gchar *uri;

	g_return_val_if_fail(VENTURE_IS_CONFIG(self),
	                     VENTURE_DATABASE_BACKEND_SQLITE);

	uri = venture_config_get_database_uri(self);

	if ((NULL != uri) && g_str_has_prefix(uri, "postgres"))
		return VENTURE_DATABASE_BACKEND_POSTGRES;

	return VENTURE_DATABASE_BACKEND_SQLITE;
}

VentureAiPolicy
venture_config_get_ai_policy(VentureConfig *self)
{
	VentureAiPolicy policy;

	g_return_val_if_fail(VENTURE_IS_CONFIG(self),
	                     VENTURE_AI_POLICY_READ_ONLY);

	g_object_get(self, "ai-policy", &policy, NULL);

	return policy;
}

void
venture_config_set_ai_policy(
	VentureConfig	*self,
	VentureAiPolicy	 policy
){
	g_return_if_fail(VENTURE_IS_CONFIG(self));

	g_object_set(self, "ai-policy", policy, NULL);
}

void
venture_config_set_ai_system_prompt_extra(
	VentureConfig	*self,
	const gchar	*text
){
	g_return_if_fail(VENTURE_IS_CONFIG(self));

	g_object_set(self, "ai-system-prompt-extra", text, NULL);
}

gboolean
venture_config_is_tool_auto_approved(
	VentureConfig	*self,
	const gchar	*tool_name
){
	g_auto(GStrv) tools = NULL;

	g_return_val_if_fail(VENTURE_IS_CONFIG(self), FALSE);
	g_return_val_if_fail(NULL != tool_name, FALSE);

	g_object_get(self, "ai-auto-approve-tools", &tools, NULL);

	if (NULL == tools)
		return FALSE;

	return g_strv_contains((const gchar * const *)tools, tool_name);
}

GTimeZone *
venture_config_get_timezone(VentureConfig *self)
{
	g_autofree gchar *name = NULL;

	g_return_val_if_fail(VENTURE_IS_CONFIG(self), NULL);

	g_object_get(self, "locale-timezone", &name, NULL);

	return venture_time_get_timezone(name);
}
