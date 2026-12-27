/*
 * main.c - The VENTURE server
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Startup order matters and is deliberate:
 *
 *   configuration -> validation -> database -> migration -> context
 *   -> AI -> web server -> signal handlers -> main loop
 *
 * Validation runs before anything is opened, so a configuration mistake is
 * reported in a second rather than after a database has been created in the
 * wrong place. AI is optional and its absence is never fatal. Signal
 * handlers are installed last so an interrupt during startup exits promptly
 * instead of trying to unwind a half-built server.
 */

#include "venture.h"
#include "web/venture-http-limits-private.h"
#include "core/venture-fiber-private.h"

#include <glib-unix.h>
#include <locale.h>
#include <stdlib.h>
#include <glib/gstdio.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <openssl/crypto.h>
#include <sys/stat.h>

/* Credentials never enter argv or process listings. Descriptor validation also
 * prevents a symlink swap between checking permissions and reading the file. */
static gchar *
venture_read_tenant_password(const gchar *path, GError **error)
{
	g_autoptr(GString) input = g_string_new(NULL);
	struct stat status;
	gint fd;
	gchar buffer[512];
	ssize_t count;
	gboolean standard_input = g_strcmp0(path, "-") == 0;
	fd = standard_input ? STDIN_FILENO : open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
	if (fd < 0 || (!standard_input && (fstat(fd, &status) != 0 || !S_ISREG(status.st_mode) || status.st_nlink != 1 ||
	    status.st_uid != geteuid() || (status.st_mode & 0077) != 0))) {
		if (fd >= 0 && !standard_input) close(fd);
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED,
			"Tenant password must come from stdin or an owner-only regular file");
		return NULL;
	}
	while ((count = read(fd, buffer, sizeof(buffer))) != 0) {
		if (count < 0) {
			if (errno == EINTR) continue;
			break;
		}
		if (input->len + (gsize)count > 4097) break;
		g_string_append_len(input, buffer, count);
	}
	if (!standard_input) close(fd);
	if (count != 0 || memchr(input->str, '\0', input->len)) {
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION, "Cannot read bounded tenant password input");
		return NULL;
	}
	/* A terminal or secret-file writer commonly adds one final line ending. */
	if (input->len && input->str[input->len - 1] == '\n') g_string_truncate(input, input->len - 1);
	if (input->len && input->str[input->len - 1] == '\r') g_string_truncate(input, input->len - 1);
	return g_string_free(g_steal_pointer(&input), FALSE);
}

/* How long a stop waits for requests still waiting on Stripe: past the
 * provider's own thirty-second deadline, so a call that ends on time is
 * answered rather than cut off. */
#define VENTURE_SHUTDOWN_DRAIN_SECONDS (35)

/* How often the drain looks. */
#define VENTURE_SHUTDOWN_DRAIN_TICK_MS (50)

typedef struct
{
	GMainLoop		*loop;
	VentureWebServer	*server;
	VentureAutomation	*automation;
	VentureContext		*context;
	gint64			 drain_until;	/* monotonic; 0 when not draining */
	guint			 drain;		/* the drain's timeout source */
	gboolean		 stopping;
} VentureServerMain;

/*
 * Stops everything and the loop. Stopping the loop rather than exiting
 * outright lets the database close cleanly, which for SQLite means the
 * write-ahead log is checkpointed rather than left behind.
 */
static void
venture_server_stop(VentureServerMain *application)
{
	if (application->stopping)
		return;
	application->stopping = TRUE;
	if (0 != application->drain)
	{
		g_source_remove(application->drain);
		application->drain = 0;
	}

#ifdef VENTURE_HAVE_SQLITE
	/* First, while the loop runs and automation still listens: the last
	 * window of scheduled feed fetches is written as a run here, and
	 * would be lost at the context's dispose. */
	if (NULL != application->context)
		venture_feeds_stop(application->context);
#endif

	if (NULL != application->automation)
		venture_automation_stop(application->automation);

	if (NULL != application->server)
		venture_web_server_stop(application->server);

	g_main_loop_quit(application->loop);
}

/*
 * While a stop waits: a request suspended on Stripe is a fiber, and quitting
 * the loop now would abandon it mid-call, with its client unanswered and
 * whatever it was about to record unrecorded. Everything keeps running --
 * the server too, since the answers go out through it -- until none is
 * left or the deadline passes.
 */
static gboolean
venture_on_drain(gpointer user_data)
{
	VentureServerMain *application = user_data;
	guint waiting = venture_fiber_count();

	if (0 != waiting && g_get_monotonic_time() < application->drain_until)
		return G_SOURCE_CONTINUE;
	if (0 != waiting)
		g_warning("Stopping with %u request(s) still waiting on Stripe", waiting);
	application->drain = 0;
	venture_server_stop(application);
	return G_SOURCE_REMOVE;
}

/*
 * Handles SIGINT and SIGTERM. With no request waiting on Stripe it stops at
 * once; otherwise it waits for them (venture_on_drain()), and a second
 * signal stops without waiting.
 */
static gboolean
venture_on_signal(gpointer user_data)
{
	VentureServerMain *application = user_data;
	guint waiting;

	if (application->stopping)
		return G_SOURCE_REMOVE;
	if (0 != application->drain)
	{
		g_message("Shutting down without waiting");
		venture_server_stop(application);
		return G_SOURCE_REMOVE;
	}
	g_message("Shutting down");
	waiting = venture_fiber_count();
	if (0 == waiting)
	{
		venture_server_stop(application);
		return G_SOURCE_REMOVE;
	}
	g_message("Waiting up to %d s for %u request(s) waiting on Stripe; signal again to stop now",
		VENTURE_SHUTDOWN_DRAIN_SECONDS, waiting);
	application->drain_until = g_get_monotonic_time() + (gint64)VENTURE_SHUTDOWN_DRAIN_SECONDS * G_USEC_PER_SEC;
	application->drain = g_timeout_add(VENTURE_SHUTDOWN_DRAIN_TICK_MS, venture_on_drain, application);
	/* Kept, so a second signal reaches this handler instead of killing. */
	return G_SOURCE_CONTINUE;
}

/*
 * The levels the configured threshold admits. Held in a file-scope variable
 * because a GLogWriterFunc receives no user data of its own.
 */
static GLogLevelFlags venture_log_threshold = G_LOG_LEVEL_MASK;

/*
 * Drops anything below the configured level and hands the rest to GLib's
 * own writer, which already knows about journald and terminal colouring.
 */
static GLogWriterOutput
venture_log_writer(
	GLogLevelFlags	  log_level,
	const GLogField	 *fields,
	gsize		  n_fields,
	gpointer	  user_data
){
	if (0 == (log_level & venture_log_threshold))
		return G_LOG_WRITER_HANDLED;

	return g_log_writer_default(log_level, fields, n_fields, user_data);
}

/*
 * Routes GLib logging according to the configured level, so `logging.level`
 * actually does something rather than being advisory.
 */
static void
venture_configure_logging(VentureConfig *config)
{
	g_autofree gchar *level = NULL;

	g_object_get(config, "logging-level", &level, NULL);

	if (0 == g_strcmp0(level, "debug"))
		venture_log_threshold = G_LOG_LEVEL_MASK;
	else if (0 == g_strcmp0(level, "info"))
		venture_log_threshold = G_LOG_LEVEL_MASK & ~G_LOG_LEVEL_DEBUG;
	else if (0 == g_strcmp0(level, "warning"))
		venture_log_threshold = G_LOG_LEVEL_WARNING | G_LOG_LEVEL_CRITICAL |
		                        G_LOG_LEVEL_ERROR;
	else
		venture_log_threshold = G_LOG_LEVEL_CRITICAL | G_LOG_LEVEL_ERROR;

	g_log_set_writer_func(venture_log_writer, NULL, NULL);
	g_log_set_always_fatal(G_LOG_LEVEL_ERROR);
}

static void
venture_key_material_free(gpointer data)
{
	OPENSSL_cleanse(data, 32);
	g_free(data);
}

/* Read through one non-following descriptor: inspecting then reopening a key
 * by its path could read a different file. Never include contents in errors. */
static GBytes *
venture_read_rotation_key(const gchar *path, GError **error)
{
	gchar buffer[46];
	guchar *decoded = NULL;
	gchar *canonical = NULL;
	gsize used = 0, length = 0;
	GStatBuf metadata;
	GBytes *result = NULL;
	gint fd = g_open(path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC, 0);
	gboolean valid = fd >= 0;
	if (valid)
		valid = fstat(fd, &metadata) == 0 && S_ISREG(metadata.st_mode) &&
			metadata.st_uid == geteuid() && metadata.st_nlink == 1 &&
			((metadata.st_mode & 0777) == 0600 || (metadata.st_mode & 0777) == 0400) &&
			(metadata.st_size == 44 || metadata.st_size == 45);
	while (valid && used < sizeof(buffer))
	{
		ssize_t count = read(fd, buffer + used, sizeof(buffer) - used);
		if (count < 0 && errno == EINTR) continue;
		if (count < 0) { valid = FALSE; break; }
		if (count == 0) break;
		used += (gsize)count;
	}
	if (fd >= 0 && close(fd) != 0) valid = FALSE;
	valid = valid && (used == 44 || (used == 45 && buffer[44] == '\n'));
	if (valid)
	{
		buffer[44] = '\0';
		decoded = g_base64_decode(buffer, &length);
		canonical = g_base64_encode(decoded, length);
		valid = length == 32 && !strcmp(buffer, canonical);
	}
	if (valid)
	{
		result = g_bytes_new_with_free_func(decoded, 32, venture_key_material_free, decoded);
		decoded = NULL;
	}
	else
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG,
			"New key must be a current-user, single-link regular file, mode 600/400, containing canonical base64 for 32 random bytes");
	OPENSSL_cleanse(buffer, sizeof(buffer));
	if (canonical) { OPENSSL_cleanse(canonical, strlen(canonical)); g_free(canonical); }
	if (decoded) { OPENSSL_cleanse(decoded, length); g_free(decoded); }
	return result;
}

int
main(
	int	  argc,
	char	**argv
){
	g_autoptr(GOptionContext) options = NULL;
	g_autoptr(VentureConfig) config = NULL;
	g_autoptr(VentureDatabase) database = NULL;
	g_autoptr(VentureProcessLease) process_lease = NULL;
	g_autoptr(VentureTenantMaintenance) tenant_migration = NULL;
	g_autoptr(VentureContext) context = NULL;
	g_autoptr(VentureWebServer) server = NULL;
	g_autoptr(VentureAiService) ai = NULL;
	g_autoptr(VenturePluginManager) plugins = NULL;
	g_autoptr(VentureAutomation) automation = NULL;
	g_autoptr(GError) error = NULL;
	VentureServerMain application = { NULL, NULL, NULL, NULL, 0, 0, FALSE };
	g_autofree gchar *config_path = NULL;
	g_autofree gchar *database_uri = NULL;
	g_autofree gchar *state_dir = NULL;
	g_autofree gchar *owner_password = NULL;
	g_autofree gchar *rotation_key_file = NULL;
	g_autoptr(GBytes) rotation_key = NULL;
	g_autofree gchar *tenant_service_token = NULL, *tenant_service_scopes = NULL;
	gint tenant_service_days = 0;
	g_autofree gchar *tenant_admin = NULL, *tenant_password_file = NULL, *tenant_reason = NULL;
	gboolean tenant_recover = FALSE, tenant_status = FALSE, tenant_revoke_credentials = FALSE;
	g_autofree gchar *tenant_state = NULL, *tenant_operator = NULL, *tenant_support = NULL;
	gint64 tenant_support_organization = 0;
	gint tenant_support_seconds = 900;
	gboolean tenant_support_write = FALSE, tenant_support_private = FALSE, tenant_support_emergency = FALSE;
	gboolean show_version = FALSE;
	gboolean show_license = FALSE;
	gboolean generate_config = FALSE;
	gboolean generate_c_config = FALSE;
	gboolean migrate_only = FALSE;
	gboolean check_integration_key = FALSE;
	gboolean no_ai = FALSE;
	gboolean no_plugins = FALSE;
	gboolean no_automation = FALSE;
	gboolean list_modules = FALSE;
	g_auto(GStrv) disabled_modules = NULL;
	gint port = 0;

	const GOptionEntry entries[] = {
		{ "config", 'c', 0, G_OPTION_ARG_FILENAME, &config_path,
		  "Read configuration from FILE", "FILE" },
		{ "database", 'd', 0, G_OPTION_ARG_STRING, &database_uri,
		  "Connection URI, overriding the configuration", "URI" },
		{ "state-dir", 0, 0, G_OPTION_ARG_FILENAME, &state_dir,
		  "Directory for the database, caches and automation state", "DIR" },
		{ "port", 'p', 0, G_OPTION_ARG_INT, &port,
		  "Port to listen on", "PORT" },
		{ "owner-password", 0, 0, G_OPTION_ARG_STRING, &owner_password,
		  "Password for the owner account created on first run", "PASSWORD" },
		{ "rotate-integration-key", 0, 0, G_OPTION_ARG_FILENAME, &rotation_key_file,
		  "Offline only: re-encrypt retained integration credentials with private FILE", "FILE" },
		{ "check-integration-key", 0, 0, G_OPTION_ARG_NONE, &check_integration_key,
		  "Offline only: authenticate retained credentials without changing them", NULL },
		{ "tenant-revoke-credentials", 0, 0, G_OPTION_ARG_NONE, &tenant_revoke_credentials,
		  "Quarantine restored workspace: suspend and revoke every restored login/capability", NULL },
		{ "tenant-state", 0, 0, G_OPTION_ARG_STRING, &tenant_state,
		  "Set hosted lifecycle offline and exit; requires --tenant-reason", "STATE" },
		{ "tenant-status", 0, 0, G_OPTION_ARG_NONE, &tenant_status,
		  "Print verified hosted workspace identity and lifecycle JSON, then exit", NULL },
		{ "tenant-operator", 0, 0, G_OPTION_ARG_STRING, &tenant_operator,
		  "Provision a named support identity without tenant membership", "USERNAME" },
		{ "tenant-support", 0, 0, G_OPTION_ARG_STRING, &tenant_support,
		  "Issue an audited support capability for an existing named operator", "USERNAME" },
		{ "tenant-support-organization", 0, 0, G_OPTION_ARG_INT64, &tenant_support_organization,
		  "Restrict support to this legal organization", "ID" },
		{ "tenant-support-seconds", 0, 0, G_OPTION_ARG_INT, &tenant_support_seconds,
		  "Support lifetime (60-3600 seconds; emergency at most 900)", "SECONDS" },
		{ "tenant-support-write", 0, 0, G_OPTION_ARG_NONE, &tenant_support_write,
		  "Explicitly permit scoped support record repairs", NULL },
		{ "tenant-support-private", 0, 0, G_OPTION_ARG_NONE, &tenant_support_private,
		  "Explicitly include private records in the support organization", NULL },
		{ "tenant-support-emergency", 0, 0, G_OPTION_ARG_NONE, &tenant_support_emergency,
		  "Permit bounded emergency support during suspension", NULL },
		{ "tenant-service-token", 0, 0, G_OPTION_ARG_STRING, &tenant_service_token,
		  "Mint a trusted service's API token for a named workspace administrator and exit", "USERNAME" },
		{ "tenant-service-scopes", 0, 0, G_OPTION_ARG_STRING, &tenant_service_scopes,
		  "What it may do: hosted:provisioning, hosted:billing or both", "SCOPES" },
		{ "tenant-service-days", 0, 0, G_OPTION_ARG_INT, &tenant_service_days,
		  "Days until it ends (1-3650); without this it lasts until revoked", "DAYS" },
		{ "tenant-admin", 0, 0, G_OPTION_ARG_STRING, &tenant_admin,
		  "Bootstrap an explicitly named hosted administrator and exit", "USERNAME" },
		{ "tenant-password-file", 0, 0, G_OPTION_ARG_FILENAME, &tenant_password_file,
		  "Read the hosted administrator password privately; '-' reads stdin", "FILE" },
		{ "tenant-reason", 0, 0, G_OPTION_ARG_STRING, &tenant_reason,
		  "Required reason for a hosted operator change", "REASON" },
		{ "tenant-recover", 0, 0, G_OPTION_ARG_NONE, &tenant_recover,
		  "Explicitly reset an existing hosted identity and revoke credentials", NULL },
		{ "migrate", 0, 0, G_OPTION_ARG_NONE, &migrate_only,
		  "Apply schema migrations and exit", NULL },
		{ "no-ai", 0, 0, G_OPTION_ARG_NONE, &no_ai,
		  "Start without the AI service", NULL },
		{ "no-plugins", 0, 0, G_OPTION_ARG_NONE, &no_plugins,
		  "Start without loading plugins or venture types", NULL },
		{ "no-automation", 0, 0, G_OPTION_ARG_NONE, &no_automation,
		  "Start without the automation engine", NULL },
		{ "disable-module", 0, 0, G_OPTION_ARG_STRING_ARRAY, &disabled_modules,
		  "Turn a module off for this run (repeatable)", "NAME" },
		{ "list-modules", 0, 0, G_OPTION_ARG_NONE, &list_modules,
		  "Print every module with its resolved state and exit", NULL },
		{ "generate-config", 0, 0, G_OPTION_ARG_NONE, &generate_config,
		  "Print a commented default configuration and exit", NULL },
		{ "generate-c-config", 0, 0, G_OPTION_ARG_NONE, &generate_c_config,
		  "Print a compiled C configuration template and exit", NULL },
		{ "version", 'V', 0, G_OPTION_ARG_NONE, &show_version,
		  "Print the version and exit", NULL },
		{ "license", 0, 0, G_OPTION_ARG_NONE, &show_license,
		  "Print licensing information and exit", NULL },
		{ NULL }
	};

	/* GOption converts argv from the locale charset (LC_CTYPE), which is
	 * ASCII until this is set. Only LC_CTYPE: LC_NUMERIC must stay "C" so
	 * printf("%.2f") and strtod() keep a decimal point in every locale. */
	setlocale(LC_CTYPE, "");

	options = g_option_context_new("- ERP and CRM for a portfolio of ventures");
	g_option_context_add_main_entries(options, entries, NULL);
	g_option_context_set_description(options,
		"Examples:\n"
		"  venture                                  start with the default configuration\n"
		"  venture -c ~/.config/venture/config.yaml start with a specific configuration\n"
		"  venture -d sqlite:///srv/venture.db      use a particular database\n"
		"  venture -p 9000                          listen on another port\n"
		"  venture --migrate                        apply migrations and exit\n"
		"  venture --list-modules                   show which modules are on\n"
		"  venture --disable-module crm             run without a module\n"
		"  venture --generate-config > config.yaml  write a configuration to edit\n"
		"\n"
		"Configuration is layered: built-in defaults, then /etc/venture/config.yaml,\n"
		"then the user's config.yaml, then --config, then a compiled config.c beside\n"
		"it, then VENTURE_* environment variables, then these options.\n"
		"\n"
		"Secrets never live in the configuration file. Every secret setting names an\n"
		"environment variable to read instead.\n");

	if (!g_option_context_parse(options, &argc, &argv, &error))
	{
		g_printerr("%s\n", error->message);
		return venture_error_to_exit_code(VENTURE_ERROR_INVALID_ARGUMENT);
	}

	if (show_version)
	{
		g_print("venture %s\n", venture_get_version_string());
		return 0;
	}

	if (show_license)
	{
		g_print("VENTURE %s\n"
		        "Copyright (C) 2026 Zach Podbielniak\n\n"
		        "Licensed under the GNU Affero General Public License, "
		        "version 3 or later.\n"
		        "This is free software: you are free to change and "
		        "redistribute it.\n"
		        "There is NO WARRANTY, to the extent permitted by law.\n\n"
		        "Source: https://gitlab.com/zachpodbielniak/venture\n",
		        venture_get_version_string());
		return 0;
	}

	if (generate_config)
	{
		g_print("%s", venture_config_get_default_yaml());
		return 0;
	}

	if (generate_c_config)
	{
		g_print("%s", venture_config_get_default_c_config());
		return 0;
	}

	if (rotation_key_file != NULL || check_integration_key)
	{
		if (migrate_only || owner_password != NULL || list_modules ||
			tenant_admin || tenant_operator || tenant_support || tenant_password_file ||
			tenant_recover || tenant_state || tenant_status || tenant_revoke_credentials ||
			tenant_support_organization || tenant_support_seconds != 900 ||
			tenant_support_write || tenant_support_private || tenant_support_emergency ||
			tenant_service_token || tenant_service_scopes || tenant_service_days ||
			(rotation_key_file != NULL && check_integration_key))
		{
			g_printerr("Key rotation is a separate offline maintenance command\n");
			return venture_error_to_exit_code(VENTURE_ERROR_INVALID_ARGUMENT);
		}
		if (rotation_key_file != NULL)
			rotation_key = venture_read_rotation_key(rotation_key_file, &error);
		if (rotation_key_file != NULL && rotation_key == NULL)
		{
			g_printerr("Key rotation: %s\n", error->message);
			return venture_error_to_exit_code(VENTURE_ERROR_CONFIG);
		}
		no_plugins = TRUE;
		no_automation = TRUE;
		no_ai = TRUE;
	}

	config = venture_config_load(config_path, &error);

	if (NULL == config)
	{
		g_printerr("Configuration: %s\n", error->message);
		return venture_error_to_exit_code(VENTURE_ERROR_CONFIG);
	}

	/* Rotating an existing workspace is not an implicit schema upgrade. */
	if (rotation_key != NULL || check_integration_key)
		g_object_set(config, "database-auto-migrate", FALSE, NULL);

	/* Command-line options are the last word, applied after every file and
	 * environment variable. */
	if (NULL != database_uri)
		venture_config_set_database_uri(config, database_uri);

	if (NULL != state_dir)
		g_object_set(config, "state-dir", state_dir, NULL);

	if (0 != port)
		g_object_set(config, "server-port", (gint64)port, NULL);

	{
		gsize i;

		for (i = 0; (NULL != disabled_modules) &&
		            (NULL != disabled_modules[i]); i++)
			venture_config_set_module_enabled(config, disabled_modules[i],
			                                  FALSE);
	}

	if (!venture_config_validate(config, &error) || !venture_http_limits_validate(config, &error)
#ifdef VENTURE_HAVE_SQLITE
	    || !venture_feeds_validate_config(config, &error)
#endif
	    )
	{
		g_printerr("Configuration: %s\n", error->message);
		return venture_error_to_exit_code(VENTURE_ERROR_CONFIG);
	}

	/*
	 * Before the database, so the question "what would this
	 * configuration run" is answered without touching anything. Only the
	 * built-in modules are known here; a plugin's appears once the server
	 * is up, at /api/v1/modules and `venturectl modules`.
	 */
	if (list_modules)
	{
		g_autoptr(VentureModuleRegistry) modules = NULL;
		g_autoptr(GPtrArray) list = NULL;
		guint i;

		modules = venture_module_registry_new();
		venture_module_registry_register_builtins(modules);
		venture_module_registry_configure(modules, config, NULL);
		list = venture_module_registry_list(modules);

		g_print("%-12s %-9s %s\n", "MODULE", "STATE", "REQUIRES");

		for (i = 0; i < list->len; i++)
		{
			VentureModule *module;
			g_autofree gchar *requires = NULL;

			module = g_ptr_array_index(list, i);
			requires = g_strjoinv(", ",
				(gchar **)venture_module_get_requires(module));

			g_print("%-12s %-9s %s%s%s\n", venture_module_get_name(module),
			        venture_module_is_locked(module) ? "locked"
			        : venture_module_is_enabled(module) ? "enabled"
			                                             : "disabled",
			        requires,
			        venture_module_is_enabled(module) ? "" : "  -- ",
			        venture_module_is_enabled(module)
			                ? "" : venture_module_get_disabled_reason(module));
		}

		if (!venture_module_registry_check_configured(modules, config, &error))
		{
			g_printerr("\n%s\n(a plugin may provide it; this list knows "
			           "only the built-in modules)\n", error->message);
			g_clear_error(&error);
		}

		return 0;
	}

	venture_configure_logging(config);

	database = venture_database_new_for_config(config, &error);

	if (NULL == database)
	{
		g_printerr("Database: %s\n", error->message);
		return venture_error_to_exit_code(VENTURE_ERROR_DATABASE);
	}

	process_lease = venture_process_lease_acquire(database, venture_config_get_state_dir(config), &error);
	if (process_lease == NULL)
	{
		g_printerr("Workspace: %s\n", error->message);
		return venture_error_to_exit_code(VENTURE_ERROR_CONFLICT);
	}

	if (!venture_tenant_service_configure(venture_tenant_service_get(database), config, &error) ||
	    !venture_tenant_service_verify_existing(venture_tenant_service_get(database), &error)) {
		g_printerr("Hosted identity: %s\n", error->message);
		return venture_error_to_exit_code(VENTURE_ERROR_PERMISSION_DENIED);
	}
	if (owner_password && venture_tenant_service_is_enabled(venture_tenant_service_get(database))) {
		g_printerr("Hosted bootstrap requires --tenant-admin with private password input.\n"); return 2;
	}

	if (!tenant_support && (tenant_support_organization || tenant_support_seconds != 900 ||
	    tenant_support_write || tenant_support_private || tenant_support_emergency)) {
		g_printerr("Support options require an explicit --tenant-support identity.\n"); return 2;
	}
	if (rotation_key != NULL || check_integration_key)
	{
		g_autoptr(VentureTenantMaintenance) maintenance = NULL;
		VentureActor actor;
		if (venture_tenant_service_is_enabled(venture_tenant_service_get(database)))
		{
			maintenance = venture_tenant_service_enter_maintenance(venture_tenant_service_get(database), tenant_reason, &error);
			if (!maintenance)
			{
				g_printerr("Key maintenance: %s\n", error->message);
				return venture_error_to_exit_code(VENTURE_ERROR_PERMISSION_DENIED);
			}
		}
		venture_auth_to_actor(NULL, &actor);
		actor.name = g_get_user_name();
		if (!(check_integration_key
			? venture_integration_service_verify_key(venture_integration_service_get(database), &error)
			: venture_integration_service_rekey(venture_integration_service_get(database),
				rotation_key, &actor, &error)))
		{
			g_printerr("Key rotation: %s\n", error->message);
			return venture_error_to_exit_code(VENTURE_ERROR_CONFIG);
		}
		if (maintenance && !venture_tenant_maintenance_finish(maintenance, &error))
		{
			g_printerr("Key maintenance audit: %s\n", error->message);
			return venture_error_to_exit_code(VENTURE_ERROR_FAILED);
		}
		if (check_integration_key)
			g_print("All retained integration credentials authenticated; no envelopes changed. An empty repository cannot identify a previous key.\n");
		else g_print("Integration credentials re-encrypted. Set VENTURE_INTEGRATION_KEY from the new file before restarting. Retain the old key for older backups.\n");
		return 0;
	}

	if (tenant_service_token || tenant_service_scopes || tenant_service_days) {
		g_autofree gchar *secret = NULL;
		/* A given 0 is indistinguishable from no option, and means the
		 * same: until revoked. A negative one is refused by the service. */
		if (!tenant_service_token || !tenant_service_scopes || !tenant_reason || tenant_admin || tenant_operator ||
		    tenant_support || tenant_password_file || tenant_recover || tenant_state || tenant_status || tenant_revoke_credentials) {
			g_printerr("A service token requires only --tenant-service-token, --tenant-service-scopes and --tenant-reason, and optionally --tenant-service-days.\n");
			return 2;
		}
		secret = venture_tenant_service_create_service_token(venture_tenant_service_get(database),
			tenant_service_token, tenant_service_scopes, tenant_service_days, tenant_reason, &error);
		if (!secret) {
			g_printerr("Service token: %s\n", error->message);
			return venture_error_to_exit_code(VENTURE_ERROR_PERMISSION_DENIED);
		}
		/* The one time it is shown, alone on stdout so it can be redirected
		 * into a private file. */
		g_print("%s\n", secret);
		return 0;
	}

	if (tenant_revoke_credentials) {
		if (!tenant_reason || tenant_state || tenant_status || tenant_admin || tenant_operator || tenant_support || tenant_password_file || tenant_recover) {
			g_printerr("Restore quarantine requires only --tenant-revoke-credentials and --tenant-reason.\n"); return 2;
		}
		if (!venture_tenant_service_revoke_credentials(venture_tenant_service_get(database), tenant_reason, &error)) {
			g_printerr("Restore quarantine: %s\n", error->message); return 1;
		}
		g_print("Workspace quarantined: suspended; restored login authority revoked. Explicit credential recovery and activation required.\n");
		return 0;
	}

	if (tenant_state || tenant_status)
	{
		g_autoptr(JsonNode) status = NULL;
		g_autofree gchar *encoded = NULL;
		if (tenant_admin || tenant_operator || tenant_support || tenant_password_file || tenant_recover || (tenant_state && !tenant_reason)) {
			g_printerr("Hosted lifecycle commands are separate from identity bootstrap and require a reason for changes.\n");
			return 2;
		}
		if (tenant_state && !venture_tenant_service_set_state_operator(venture_tenant_service_get(database),
		        tenant_state, tenant_reason, &error)) {
			g_printerr("Hosted lifecycle: %s\n", error->message); return 1;
		}
		status = venture_tenant_service_status(venture_tenant_service_get(database), &error);
		if (!status) { g_printerr("Hosted status: %s\n", error->message); return 1; }
		encoded = venture_json_to_string(status, FALSE);
		g_print("%s\n", encoded);
		return 0;
	}

	if (tenant_support) {
		g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_USER);
		g_autoptr(GPtrArray) users = NULL;
		g_autoptr(VentureTenantSupportGrant) grant = NULL;
		g_autofree gchar *capability = NULL;
		if (tenant_admin || tenant_operator || tenant_password_file || tenant_recover || !tenant_reason || tenant_support_seconds < 60) {
			g_printerr("Support issuance requires an existing operator, organization, bounded lifetime and reason.\n"); return 2;
		}
		venture_query_add_filter_string(query, "username", VENTURE_FILTER_OP_EQ, tenant_support, NULL);
		users = venture_database_find(database, query, &error);
		if (!users || users->len != 1) { g_printerr("Named support identity is unavailable.\n"); return 1; }
		grant = venture_tenant_service_create_support_grant(venture_tenant_service_get(database),
			venture_entity_get_id(g_ptr_array_index(users, 0)), tenant_support_organization,
			tenant_support_write, tenant_support_private, tenant_support_emergency,
			(guint)tenant_support_seconds, tenant_reason, &error);
		if (!grant) { g_printerr("Support issuance: %s\n", error->message); return 1; }
		g_object_get(grant, "capability", &capability, NULL);
		/* Explicit one-time operator output. Redirect into a private file; no
		 * credential is accepted in argv or persisted in plaintext. */
		g_print("%s\n", capability);
		return 0;
	}

	if (tenant_admin || tenant_operator || tenant_password_file || tenant_reason || tenant_recover)
	{
		g_autofree gchar *credential = NULL;
		if ((!!tenant_admin == !!tenant_operator) || !tenant_password_file || !tenant_reason) {
			g_printerr("Hosted administration requires --tenant-admin, --tenant-password-file and --tenant-reason.\n");
			return 2;
		}
		credential = venture_read_tenant_password(tenant_password_file, &error);
		if (!credential || !(tenant_admin ? venture_tenant_service_bootstrap_admin : venture_tenant_service_bootstrap_operator)(venture_tenant_service_get(database),
		        config, tenant_admin ? tenant_admin : tenant_operator, credential, tenant_recover, tenant_reason, &error)) {
			g_printerr("Hosted administration: %s\n", error->message);
			return venture_error_to_exit_code(VENTURE_ERROR_PERMISSION_DENIED);
		}
		g_print("Hosted identity configured; no platform role was granted.\n");
		return 0;
	}

	{
		gboolean auto_migrate = FALSE;
		g_object_get(config, "database-auto-migrate", &auto_migrate, NULL);
		if (auto_migrate || migrate_only) {
			tenant_migration = venture_tenant_service_enter_migration(venture_tenant_service_get(database), &error);
			if (!tenant_migration) { g_printerr("Hosted migration: %s\n", error->message); return 1; }
		}
	}

	context = venture_context_new(config, database);

	/*
	 * Plugins load before everything else that reads a registry, because a
	 * plugin may register record types, reports or venture types that the
	 * AI tools and the web routes then need to see.
	 *
	 * Crucially this is also before the migration: a plugin's record type
	 * needs its table, and the migration is what creates it. Loading
	 * plugins afterwards would leave a registered type whose every query
	 * fails on a missing table.
	 */
	if (!no_plugins)
	{
		plugins = venture_plugin_manager_new(context);

		/*
		 * On the context before anything loads. A plugin reaches the
		 * manager through the context from inside its own registration
		 * -- to read its configuration, or to add a runtime -- and
		 * setting it afterwards handed every one of them NULL.
		 */
		venture_context_set_plugin_manager(context, plugins);

		if (!venture_plugin_manager_load_configured(plugins, &error))
		{
			/* Only a plugin listed in plugins.required gets here, and
			 * that list exists precisely so its absence is fatal. */
			g_printerr("Plugins: %s\n", error->message);
			return venture_error_to_exit_code(VENTURE_ERROR_PLUGIN);
		}

		if (venture_plugin_manager_get_count(plugins) > 0)
		{
			g_message("Loaded %u plugin%s",
			          venture_plugin_manager_get_count(plugins),
			          (1 == venture_plugin_manager_get_count(plugins))
			                  ? "" : "s");
		}
	}

	/*
	 * Every module that will ever exist in this process is registered
	 * now, so a configured name that matches none of them is a typo, and
	 * a typo that switches nothing is the failure this check exists for.
	 */
	if (!venture_module_registry_check_configured(
		venture_context_get_modules(context), config, &error))
	{
		g_printerr("Configuration: %s\n", error->message);
		return venture_error_to_exit_code(VENTURE_ERROR_CONFIG);
	}

	{
		g_autoptr(GPtrArray) modules = NULL;
		g_autoptr(GString) off = NULL;
		guint i;
		guint on;

		modules = venture_module_registry_list(
			venture_context_get_modules(context));
		off = g_string_new(NULL);
		on = 0;

		for (i = 0; i < modules->len; i++)
		{
			VentureModule *module;

			module = g_ptr_array_index(modules, i);

			if (venture_module_is_enabled(module))
			{
				on++;
				continue;
			}

			if (off->len > 0)
				g_string_append(off, ", ");

			g_string_append(off, venture_module_get_name(module));
		}

		if (0 == off->len)
			g_message("Modules: all %u enabled", on);
		else
			g_message("Modules: %u enabled; disabled: %s", on, off->str);
	}

	{
		gboolean auto_migrate;

		g_object_get(config, "database-auto-migrate", &auto_migrate, NULL);

		if (auto_migrate || migrate_only)
		{
			if (!venture_database_migrate(database,
				venture_context_get_entity_registry(context), &error))
			{
				g_printerr("Migration: %s\n", error->message);
				return venture_error_to_exit_code(VENTURE_ERROR_MIGRATION);
			}
		}
	}

	if (!venture_tenant_service_configure(venture_tenant_service_get(database), config, &error) ||
	    !venture_tenant_service_initialize(venture_tenant_service_get(database), &error))
	{
		g_printerr("Hosted workspace: %s\n", error->message);
		return venture_error_to_exit_code(VENTURE_ERROR_PERMISSION_DENIED);
	}

	if (tenant_migration) {
		if (!venture_tenant_maintenance_finish(tenant_migration, &error)) {
			g_printerr("Hosted migration audit: %s\n", error->message); return 1;
		}
		g_clear_object(&tenant_migration);
	}

	if (migrate_only)
	{
		g_print("Schema is up to date.\n");
		return 0;
	}

	if (!no_ai)
	{
		ai = venture_ai_service_new(context, &error);

		if (NULL == ai)
		{
			/*
			 * A missing provider or key is a normal state, not a
			 * failure: the server is useful without AI and the chat
			 * dock explains its absence.
			 */
			g_message("AI is unavailable: %s", error->message);
			g_clear_error(&error);
		}
		else
		{
			venture_context_set_ai_service(context, ai);
		}
	}

	/*
	 * Knowledge bases, built once and shared. Unavailable is a normal
	 * state -- kb.enabled off, or no embedding service reachable -- and
	 * the server is useful without them, so it is a message rather than a
	 * failure to start.
	 */
	{
		g_autoptr(VentureKbService) kb = NULL;

		kb = venture_kb_service_new(context, &error);

		if (NULL == kb)
		{
			g_message("Knowledge bases are unavailable: %s",
			          error->message);
			g_clear_error(&error);
		}
		else
		{
			venture_context_set_kb_service(context, kb);
		}
	}

	if (!no_automation)
	{
		automation = venture_automation_new(context, &error);

		if (NULL == automation)
		{
			/* Disabled in configuration is a normal state, like AI. */
			g_message("Automation is unavailable: %s", error->message);
			g_clear_error(&error);
		}
		else
		{
			venture_context_set_automation(context, automation);

			if (!venture_automation_start(automation, &error))
			{
				/*
				 * A broken rules file must not stop the server: the
				 * operator still needs their data, and a message they
				 * can act on beats a refusal to start.
				 */
				g_warning("Automations not running: %s", error->message);
				g_clear_error(&error);
			}
		}
	}

	{
		g_autoptr(VentureWorkService) work = NULL;

		work = venture_work_service_new(context, &error);

		if (NULL == work)
		{
			/*
			 * Turned off is the default and a normal state, like AI
			 * and automation. Everything else about the forge
			 * integration works without it; this is only the part
			 * that spends money unattended.
			 */
			g_message("Coding runs are unavailable: %s", error->message);
			g_clear_error(&error);
		}
		else
		{
			venture_context_set_work_service(context, work);
		}
	}

	server = venture_web_server_new(context, &error);

	if (NULL == server)
	{
		g_printerr("Server: %s\n", error->message);
		return venture_error_to_exit_code(VENTURE_ERROR_FAILED);
	}

	/* Creating the owner account before listening means a fresh install is
	 * reachable on its very first start. */
	{
		g_autoptr(VentureAuth) auth = NULL;
		g_autofree gchar *generated = NULL;

		auth = venture_auth_new(context);
		generated = venture_auth_ensure_owner(auth, owner_password, &error);

		if (NULL != error)
		{
			g_printerr("Cannot create the owner account: %s\n",
			           error->message);
			return venture_error_to_exit_code(VENTURE_ERROR_FAILED);
		}

		if (NULL != generated)
		{
			/* Printed once and never recoverable, which is the point:
			 * the alternative is an account with a known password. */
			g_print("\n  Created the owner account.\n"
			        "  Username: owner\n"
			        "  Password: %s\n\n"
			        "  This is shown once. Save it now.\n\n", generated);
		}
	}

	if (!venture_context_start_stripe(context, &error))
	{
		g_printerr("Stripe: %s\n", error->message);
		return venture_error_to_exit_code(VENTURE_ERROR_CONFIG);
	}
	if (!venture_context_start_bankfeed(context, &error))
	{
		g_printerr("Bank feed: %s\n", error->message);
		return venture_error_to_exit_code(VENTURE_ERROR_CONFIG);
	}
	if (!venture_context_start_commerce(context, &error))
	{
		g_printerr("Commerce: %s\n", error->message);
		return venture_error_to_exit_code(VENTURE_ERROR_CONFIG);
	}
	/* After the plugins, which may have registered providers. */
	if (!venture_context_start_feeds(context, &error))
	{
		g_printerr("Feeds: %s\n", error->message);
		return venture_error_to_exit_code(VENTURE_ERROR_CONFIG);
	}

	if (!venture_web_server_start(server, &error))
	{
		g_printerr("%s\n", error->message);
		return venture_error_to_exit_code(VENTURE_ERROR_NETWORK);
	}

	application.loop = g_main_loop_new(NULL, FALSE);
	application.server = server;
	application.automation = automation;
	application.context = context;

	g_unix_signal_add(SIGINT, venture_on_signal, &application);
	g_unix_signal_add(SIGTERM, venture_on_signal, &application);

	g_print("VENTURE %s listening on %s\n", venture_get_version_string(),
	        venture_web_server_get_base_url(server));

	g_main_loop_run(application.loop);
	g_main_loop_unref(application.loop);

	return 0;
}
