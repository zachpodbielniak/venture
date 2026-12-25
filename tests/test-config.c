/*
 * test-config.c - Layered configuration
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The most important case here is that the YAML document compiled into the
 * binary actually parses and maps onto every property. If it did not, the
 * shipped defaults would silently be whatever the C table said instead, and
 * nobody would notice until a setting failed to take effect.
 */

#include <venture.h>
#include <string.h>

#include "venture-test-util.h"

static gboolean
config_bool(VentureConfig *config, const gchar *name)
{
	gboolean value = FALSE;

	g_object_get(config, name, &value, NULL);
	return value;
}

/*
 * Every hosted plan includes bank feeds, and a hosted owner cannot edit the
 * configuration or restart anything. So a hosted workspace has bank feeds
 * unless the operator said otherwise; self-hosted stays opt-in. If this
 * regresses, an owner's Bank feeds page says the module is off and asks
 * them to restart the service.
 */
static void
test_config_hosted_includes_bankfeed(void)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *yaml = NULL;

	{
		g_autoptr(VentureConfig) plain = venture_config_new();

		g_assert_false(config_bool(plain, "hosted-enabled"));
		g_assert_false(config_bool(plain, "bankfeed-enabled"));
	}
	{
		g_autoptr(VentureConfig) hosted = venture_config_new();

		g_object_set(hosted, "hosted-enabled", TRUE, NULL);
		g_assert_true(config_bool(hosted, "bankfeed-enabled"));
		/* Derived, not written: the exported file still follows hosted. */
		yaml = venture_config_to_yaml(hosted, FALSE);
		g_assert_null(strstr(yaml, "bankfeed"));
		g_clear_pointer(&yaml, g_free);
		yaml = venture_config_to_yaml(hosted, TRUE);
		g_assert_null(strstr(yaml, "\nbankfeed:\n  enabled: false"));
		g_clear_pointer(&yaml, g_free);
	}
	{
		/* An explicit false wins, in either order. */
		g_autoptr(VentureConfig) before = venture_config_new();
		g_autoptr(VentureConfig) after = venture_config_new();

		g_object_set(before, "bankfeed-enabled", FALSE, "hosted-enabled", TRUE, NULL);
		g_object_set(after, "hosted-enabled", TRUE, "bankfeed-enabled", FALSE, NULL);
		g_assert_false(config_bool(before, "bankfeed-enabled"));
		g_assert_false(config_bool(after, "bankfeed-enabled"));
		yaml = venture_config_to_yaml(after, FALSE);
		g_assert_nonnull(strstr(yaml, "bankfeed:"));

		/* The written file, loaded into a fresh config, is still hosted
		 * with bank feeds off. */
		{
			g_autoptr(VentureConfig) reloaded = venture_config_new();

			g_assert_true(venture_config_apply_yaml_string(reloaded, yaml, &error));
			g_assert_no_error(error);
			g_assert_true(config_bool(reloaded, "hosted-enabled"));
			g_assert_false(config_bool(reloaded, "bankfeed-enabled"));
			g_assert_true(venture_config_is_set(reloaded, "bankfeed-enabled"));
		}
		g_clear_pointer(&yaml, g_free);
	}
	{
		/* The environment wins over what hosted would give. */
		g_autoptr(VentureConfig) env = venture_config_new();

		g_setenv("VENTURE_BANKFEED_ENABLED", "false", TRUE);
		g_object_set(env, "hosted-enabled", TRUE, NULL);
		venture_config_apply_environment(env);
		g_unsetenv("VENTURE_BANKFEED_ENABLED");
		g_assert_true(config_bool(env, "hosted-enabled"));
		g_assert_false(config_bool(env, "bankfeed-enabled"));
		g_assert_true(venture_config_is_set(env, "bankfeed-enabled"));
	}
	{
		g_autoptr(VentureConfig) file = venture_config_new();

		g_assert_true(venture_config_apply_yaml_string(file,
			"hosted:\n  enabled: true\nbankfeed:\n  enabled: false\n", &error));
		g_assert_no_error(error);
		g_assert_true(config_bool(file, "hosted-enabled"));
		g_assert_false(config_bool(file, "bankfeed-enabled"));
	}
	{
		/* A switch the registry sees: hosted alone resolves the module on. */
		g_autoptr(VentureConfig) hosted = venture_config_new();
		g_autoptr(VentureModuleRegistry) modules = venture_module_registry_new();

		venture_module_registry_register_builtins(modules);
		g_object_set(hosted, "hosted-enabled", TRUE, NULL);
		g_assert_true(venture_module_registry_configure(modules, hosted, &error));
		g_assert_no_error(error);
		g_assert_true(venture_module_registry_is_enabled(modules, "bankfeed"));
	}
}

/*
 * A hosted install that turned banking (or the ledger) off worked before
 * bank feeds followed hosted. The follower switching on must not make it
 * refuse to start: the unset bankfeed goes off quietly. Only a bankfeed
 * somebody wrote down as true is still an error.
 */
static void
test_config_hosted_without_banking_still_validates(void)
{
	{
		g_autoptr(GError) error = NULL;
		g_autoptr(VentureConfig) config = venture_config_new();
		g_autoptr(VentureModuleRegistry) modules = venture_module_registry_new();

		g_assert_true(venture_config_apply_yaml_string(config,
			"hosted:\n  enabled: true\nmodules:\n  banking:\n    enabled: false\n",
			&error));
		g_assert_no_error(error);
		g_assert_true(venture_config_validate(config, &error));
		g_assert_no_error(error);

		venture_module_registry_register_builtins(modules);
		g_assert_true(venture_module_registry_configure(modules, config, &error));
		g_assert_no_error(error);
		g_assert_false(venture_module_registry_is_enabled(modules, "bankfeed"));
		g_assert_false(venture_module_registry_is_enabled(modules, "banking"));
	}
	{
		g_autoptr(GError) error = NULL;
		g_autoptr(VentureConfig) config = venture_config_new();

		g_assert_true(venture_config_apply_yaml_string(config,
			"hosted:\n  enabled: true\nbankfeed:\n  enabled: true\n"
			"modules:\n  banking:\n    enabled: false\n", &error));
		g_assert_no_error(error);
		g_assert_false(venture_config_validate(config, &error));
		g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG);
		g_assert_nonnull(strstr(error->message, "requires \"banking\""));
	}
}

static void
test_config_defaults(void)
{
	g_autoptr(VentureConfig) config = NULL;
	g_autofree gchar *bind_address = NULL;
	g_autofree gchar *currency = NULL;
	g_auto(GStrv) relays = NULL;
	gint64 port;
	gboolean require_auth;

	config = venture_config_new();

	g_object_get(config,
	             "server-bind-address", &bind_address,
	             "server-port", &port,
	             "security-require-auth", &require_auth,
	             "locale-default-currency", &currency,
	             "security-booking-trusted-relays", &relays,
	             NULL);

	g_assert_cmpstr(bind_address, ==, "127.0.0.1");
	g_assert_cmpint(port, ==, 8747);
	g_assert_true(require_auth);
	g_assert_cmpstr(currency, ==, "USD");
	/* Nobody is a booking relay until the operator names their address. */
	g_assert_true((relays == NULL) || (relays[0] == NULL));
}

/*
 * ui.theme is a closed set because the web layer writes it into an inline
 * script. A theme name that is not one of the four is refused at
 * validation, not rendered.
 */
static void
test_config_theme_is_a_closed_set(void)
{
	g_autoptr(VentureConfig) config = NULL;
	g_autoptr(GError) error = NULL;

	config = venture_config_new();

	g_assert_true(venture_config_theme_is_valid("mocha"));
	g_assert_true(venture_config_theme_is_valid("system"));
	g_assert_false(venture_config_theme_is_valid("latte"));
	g_assert_false(venture_config_theme_is_valid(NULL));

	g_object_set(config, "ui-theme", "mocha", NULL);
	g_assert_true(venture_config_validate(config, &error));
	g_assert_no_error(error);

	g_object_set(config, "ui-theme", "');alert(1);//", NULL);
	g_assert_false(venture_config_validate(config, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG);
}

/*
 * ui.look is a closed set for the same reason: the web layer picks a whole
 * embedded stylesheet from it.
 */
static void
test_config_look_is_a_closed_set(void)
{
	g_autoptr(VentureConfig) config = NULL;
	g_autoptr(GError) error = NULL;

	config = venture_config_new();

	g_assert_true(venture_config_look_is_valid("classic"));
	g_assert_true(venture_config_look_is_valid("industrial"));
	g_assert_false(venture_config_look_is_valid("brutalist"));
	g_assert_false(venture_config_look_is_valid(NULL));

	g_object_set(config, "ui-look", "classic", NULL);
	g_assert_true(venture_config_validate(config, &error));
	g_assert_no_error(error);

	g_object_set(config, "ui-look", "../venture.css", NULL);
	g_assert_false(venture_config_validate(config, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG);
}

static void
test_config_ai_policy_defaults_to_confirm(void)
{
	g_autoptr(VentureConfig) config = NULL;

	config = venture_config_new();

	/* Not the enum's zero value, which is read-only. Staging writes for
	 * approval is the intended default and the whole security posture. */
	g_assert_cmpint(venture_config_get_ai_policy(config), ==,
	                VENTURE_AI_POLICY_CONFIRM_WRITES);
}

static void
test_config_embedded_yaml_parses(void)
{
	g_autoptr(VentureConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *provider = NULL;
	g_auto(GStrv) auto_approve = NULL;
	gint64 confirmation_ttl;

	config = venture_config_new();

	/* The shipped document is applied on every startup, so a change that
	 * broke it would break the product. This test is that guarantee. */
	g_assert_true(venture_config_apply_yaml_string(
		config, venture_config_get_default_yaml(), &error));
	g_assert_no_error(error);

	g_object_get(config,
	             "ai-provider", &provider,
	             "ai-confirmation-ttl", &confirmation_ttl,
	             "ai-auto-approve-tools", &auto_approve,
	             NULL);

	g_assert_cmpstr(provider, ==, "claude");
	g_assert_cmpint(confirmation_ttl, ==, 3600);
	g_assert_nonnull(auto_approve);
	g_assert_true(g_strv_contains((const gchar * const *)auto_approve,
	                              "venture_query"));
}

static void
test_config_yaml_overrides(void)
{
	g_autoptr(VentureConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *bind_address = NULL;
	gint64 port;

	config = venture_config_new();

	g_assert_true(venture_config_apply_yaml_string(config,
		"server:\n"
		"  port: 9000\n"
		"  bind_address: \"0.0.0.0\"\n", &error));
	g_assert_no_error(error);

	g_object_get(config,
	             "server-port", &port,
	             "server-bind-address", &bind_address,
	             NULL);

	g_assert_cmpint(port, ==, 9000);
	g_assert_cmpstr(bind_address, ==, "0.0.0.0");
}

static void
test_config_yaml_partial_leaves_rest(void)
{
	g_autoptr(VentureConfig) config = NULL;
	gint64 port;
	gboolean require_auth;

	config = venture_config_new();

	g_assert_true(venture_config_apply_yaml_string(config,
		"security:\n  require_auth: false\n", NULL));

	g_object_get(config, "server-port", &port,
	             "security-require-auth", &require_auth, NULL);

	/* Applying one section must not reset the others. */
	g_assert_cmpint(port, ==, 8747);
	g_assert_false(require_auth);
}

static void
test_config_yaml_empty_document(void)
{
	g_autoptr(VentureConfig) config = NULL;
	g_autoptr(GError) error = NULL;

	config = venture_config_new();

	/* An empty file is valid and changes nothing. */
	g_assert_true(venture_config_apply_yaml_string(config, "", &error));
	g_assert_no_error(error);
	g_assert_true(venture_config_apply_yaml_string(config, "# only a comment\n",
	                                               &error));
	g_assert_no_error(error);
}

static void
test_config_yaml_invalid_rejected(void)
{
	g_autoptr(VentureConfig) config = NULL;
	g_autoptr(GError) error = NULL;

	config = venture_config_new();

	/* A scalar at the top level is not a mapping of sections. */
	g_assert_false(venture_config_apply_yaml_string(config, "just a string\n",
	                                                &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG);
}

static void
test_config_unknown_keys_warn_but_continue(void)
{
	g_autoptr(VentureConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	gint64 port;

	config = venture_config_new();

	g_test_expect_message("Venture", G_LOG_LEVEL_WARNING,
	                      "*unknown configuration settings*");

	/* An unknown key is usually a setting from another version. Refusing
	 * to start over one would be worse than carrying on without it. */
	g_assert_true(venture_config_apply_yaml_string(config,
		"server:\n"
		"  port: 9100\n"
		"  nonsense_key: 1\n", &error));
	g_assert_no_error(error);

	g_test_assert_expected_messages();

	g_object_get(config, "server-port", &port, NULL);
	g_assert_cmpint(port, ==, 9100);
}

static void
test_config_enum_from_yaml(void)
{
	g_autoptr(VentureConfig) config = NULL;

	config = venture_config_new();

	g_assert_true(venture_config_apply_yaml_string(config,
		"ai:\n  policy: \"autonomous\"\n", NULL));
	g_assert_cmpint(venture_config_get_ai_policy(config), ==,
	                VENTURE_AI_POLICY_AUTONOMOUS);

	g_assert_true(venture_config_apply_yaml_string(config,
		"ai:\n  policy: \"read_only\"\n", NULL));
	g_assert_cmpint(venture_config_get_ai_policy(config), ==,
	                VENTURE_AI_POLICY_READ_ONLY);
}

static void
test_config_environment_overrides(void)
{
	g_autoptr(VentureConfig) config = NULL;
	gint64 port;
	g_autofree gchar *model = NULL;

	config = venture_config_new();

	g_setenv("VENTURE_SERVER_PORT", "9999", TRUE);
	g_setenv("VENTURE_AI_MODEL", "claude-opus-5", TRUE);

	venture_config_apply_environment(config);

	g_object_get(config, "server-port", &port, "ai-model", &model, NULL);

	g_assert_cmpint(port, ==, 9999);
	g_assert_cmpstr(model, ==, "claude-opus-5");

	g_unsetenv("VENTURE_SERVER_PORT");
	g_unsetenv("VENTURE_AI_MODEL");
}

static void
test_config_environment_list_is_comma_separated(void)
{
	g_autoptr(VentureConfig) config = NULL;
	g_auto(GStrv) paths = NULL;

	config = venture_config_new();

	g_setenv("VENTURE_PLUGINS_PATHS", "/one,/two,/three", TRUE);
	venture_config_apply_environment(config);

	g_object_get(config, "plugins-paths", &paths, NULL);

	g_assert_nonnull(paths);
	g_assert_cmpuint(g_strv_length(paths), ==, 3);
	g_assert_cmpstr(paths[1], ==, "/two");

	g_unsetenv("VENTURE_PLUGINS_PATHS");
}

/* --- Validation ---------------------------------------------------------- */

static void
test_config_validate_accepts_defaults(void)
{
	g_autoptr(VentureConfig) config = NULL;
	g_autoptr(GError) error = NULL;

	config = venture_config_new();

	g_assert_true(venture_config_validate(config, &error));
	g_assert_no_error(error);
}

static void
test_config_validate_rejects_open_unauthenticated(void)
{
	g_autoptr(VentureConfig) config = NULL;
	g_autoptr(GError) error = NULL;

	config = venture_config_new();

	/*
	 * The single hard rule: this API reads and rewrites financial records
	 * and drives an AI that can do the same. Serving it to a network with
	 * authentication off is not a configuration choice.
	 */
	g_object_set(config,
	             "server-bind-address", "0.0.0.0",
	             "security-require-auth", FALSE,
	             NULL);

	g_assert_false(venture_config_validate(config, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG);
	g_assert_nonnull(g_strstr_len(error->message, -1, "require_auth"));
}

static void
test_config_validate_allows_loopback_unauthenticated(void)
{
	g_autoptr(VentureConfig) config = NULL;
	g_autoptr(GError) error = NULL;

	config = venture_config_new();

	g_object_set(config,
	             "server-bind-address", "127.0.0.1",
	             "security-require-auth", FALSE,
	             NULL);

	g_assert_true(venture_config_validate(config, &error));
	g_assert_no_error(error);
}

static void
test_config_validate_rejects_half_configured_tls(void)
{
	g_autoptr(VentureConfig) config = NULL;
	g_autoptr(GError) error = NULL;

	config = venture_config_new();
	g_object_set(config, "server-tls-certificate", "/etc/cert.pem", NULL);

	/* Half-configured TLS would silently serve plain HTTP, which is the
	 * opposite of what setting a certificate meant. */
	g_assert_false(venture_config_validate(config, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG);
}

static void
test_config_validate_rejects_bad_port(void)
{
	g_autoptr(VentureConfig) config = NULL;
	g_autoptr(GError) error = NULL;

	config = venture_config_new();
	g_object_set(config, "server-port", (gint64)70000, NULL);

	g_assert_false(venture_config_validate(config, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG);
}

static void
test_config_validate_rejects_unknown_database_scheme(void)
{
	g_autoptr(VentureConfig) config = NULL;
	g_autoptr(GError) error = NULL;

	config = venture_config_new();
	venture_config_set_database_uri(config, "mysql://localhost/venture");

	g_assert_false(venture_config_validate(config, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG);
}

static void
test_config_validate_rejects_bad_currency(void)
{
	g_autoptr(VentureConfig) config = NULL;
	g_autoptr(GError) error = NULL;

	/* The grammar is a letter then 1 to 14 letters, digits or
	 * underscores: a user-defined code such as GOLD is a valid default,
	 * a symbol or a phrase is not. */
	config = venture_config_new();
	g_object_set(config, "locale-default-currency", "US$", NULL);

	g_assert_false(venture_config_validate(config, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG);
	g_clear_error(&error);

	g_object_set(config, "locale-default-currency", "5USD", NULL);
	g_assert_false(venture_config_validate(config, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG);
	g_clear_error(&error);

	g_object_set(config, "locale-default-currency", "GOLD", NULL);
	g_assert_true(venture_config_validate(config, &error));
	g_assert_no_error(error);
}

static void
test_config_validate_rejects_bad_fiscal_month(void)
{
	g_autoptr(VentureConfig) config = NULL;
	g_autoptr(GError) error = NULL;

	config = venture_config_new();
	g_object_set(config, "locale-fiscal-year-start-month", (gint64)13, NULL);

	g_assert_false(venture_config_validate(config, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG);
}

/*
 * The series store's retention: 14 days of hourly history, daily kept
 * forever, no size cap, stores copied with every installation backup --
 * the same in the compiled table and the shipped YAML, because the store
 * reads neither and is handed whatever these say. A store's history cannot
 * be fetched again, so an install whose YAML lost include_in_backup would
 * quietly stop keeping the only copy.
 * A negative value would reach the store as an unsigned count of billions
 * of days, so it is refused here.
 */
static void
test_config_series_retention(void)
{
	g_autoptr(VentureConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	gint64 hourly_days;
	gint64 daily_days;
	gint64 max_store_mb;
	gboolean include_in_backup;
	guint pass;

	for (pass = 0; pass < 2; pass++)
	{
		g_clear_object(&config);
		config = venture_config_new();

		if (1 == pass)
		{
			g_assert_true(venture_config_apply_yaml_string(
				config, venture_config_get_default_yaml(), &error));
			g_assert_no_error(error);
		}

		g_object_get(config,
		             "series-hourly-days", &hourly_days,
		             "series-daily-days", &daily_days,
		             "series-max-store-mb", &max_store_mb,
		             "series-include-in-backup", &include_in_backup,
		             NULL);

		g_assert_cmpint(hourly_days, ==, 14);
		g_assert_cmpint(daily_days, ==, 0);
		g_assert_cmpint(max_store_mb, ==, 0);
		g_assert_true(include_in_backup);
	}

	g_object_set(config, "series-hourly-days", (gint64)-1, NULL);
	g_assert_false(venture_config_validate(config, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG);
	g_clear_error(&error);

	g_object_set(config, "series-hourly-days", (gint64)0,
	             "series-max-store-mb", (gint64)-5, NULL);
	g_assert_false(venture_config_validate(config, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFIG);
}

/* --- Derived behaviour --------------------------------------------------- */

static void
test_config_database_backend_from_uri(void)
{
	g_autoptr(VentureConfig) config = NULL;

	config = venture_config_new();

	g_assert_cmpint(venture_config_get_database_backend(config), ==,
	                VENTURE_DATABASE_BACKEND_SQLITE);

	venture_config_set_database_uri(config, "postgres://localhost/venture");
	g_assert_cmpint(venture_config_get_database_backend(config), ==,
	                VENTURE_DATABASE_BACKEND_POSTGRES);

	venture_config_set_database_uri(config, "postgresql://localhost/venture");
	g_assert_cmpint(venture_config_get_database_backend(config), ==,
	                VENTURE_DATABASE_BACKEND_POSTGRES);
}

static void
test_config_secret_from_environment(void)
{
	g_autoptr(VentureConfig) config = NULL;

	config = venture_config_new();
	g_object_set(config, "ai-api-key-env", "VENTURE_TEST_SECRET", NULL);

	/* Unset variable and unset setting must be distinguishable from a
	 * configured-but-empty one. */
	g_assert_null(venture_config_get_secret(config, "ai-api-key-env"));

	g_setenv("VENTURE_TEST_SECRET", "sk-test", TRUE);
	g_assert_cmpstr(venture_config_get_secret(config, "ai-api-key-env"),
	                ==, "sk-test");
	g_unsetenv("VENTURE_TEST_SECRET");

	g_object_set(config, "ai-api-key-env", "", NULL);
	g_assert_null(venture_config_get_secret(config, "ai-api-key-env"));
}

static void
test_config_auto_approved_tools(void)
{
	g_autoptr(VentureConfig) config = NULL;

	config = venture_config_new();

	g_assert_true(venture_config_apply_yaml_string(config,
		venture_config_get_default_yaml(), NULL));

	/* Read-only tools run unattended; anything that writes does not. */
	g_assert_true(venture_config_is_tool_auto_approved(config, "venture_query"));
	g_assert_true(venture_config_is_tool_auto_approved(config, "venture_report"));
	g_assert_false(venture_config_is_tool_auto_approved(config, "venture_create"));
	g_assert_false(venture_config_is_tool_auto_approved(config, "venture_delete"));
}

static void
test_config_resolve_path(void)
{
	g_autoptr(VentureConfig) config = NULL;
	g_autofree gchar *absolute = NULL;
	g_autofree gchar *relative = NULL;
	g_autofree gchar *state_dir = NULL;

	config = venture_config_new();

	/*
	 * A real temporary directory rather than a fixed name under
	 * g_get_tmp_dir(): setting state-dir creates it, so the fixed name
	 * was left behind by every run -- and being fixed, it was invisible
	 * to the litter check, whose prefixes come from g_dir_make_tmp()
	 * literals.
	 */
	state_dir = g_dir_make_tmp("venture-config-XXXXXX", NULL);
	g_assert_nonnull(state_dir);
	g_object_set(config, "state-dir", state_dir, NULL);

	absolute = venture_config_resolve_path(config, "/etc/venture/x.pod");
	g_assert_cmpstr(absolute, ==, "/etc/venture/x.pod");

	relative = venture_config_resolve_path(config, "automations.pod");
	g_assert_true(g_str_has_prefix(relative, state_dir));
	g_assert_true(g_str_has_suffix(relative, "automations.pod"));

	venture_test_remove_tree(state_dir);
}

static void
test_config_to_yaml_round_trips(void)
{
	g_autoptr(VentureConfig) original = NULL;
	g_autoptr(VentureConfig) restored = NULL;
	g_autofree gchar *yaml = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *model = NULL;
	gint64 port;

	original = venture_config_new();
	g_object_set(original,
	             "server-port", (gint64)9123,
	             "ai-model", "claude-opus-5",
	             NULL);

	yaml = venture_config_to_yaml(original, TRUE);
	g_assert_nonnull(yaml);

	restored = venture_config_new();
	g_assert_true(venture_config_apply_yaml_string(restored, yaml, &error));
	g_assert_no_error(error);

	g_object_get(restored, "server-port", &port, "ai-model", &model, NULL);
	g_assert_cmpint(port, ==, 9123);
	g_assert_cmpstr(model, ==, "claude-opus-5");
}

static void
test_config_hosted_and_billing_round_trip(void)
{
	guint include_defaults;

	for (include_defaults = 0; include_defaults < 2; include_defaults++)
	{
		g_autoptr(VentureConfig) original = venture_config_new();
		g_autoptr(VentureConfig) restored = venture_config_new();
		g_autoptr(GError) error = NULL;
		g_autofree gchar *yaml = NULL, *origin = NULL;
		gint64 billing, rate, burst, concurrency;
		gboolean hosted;

		/* Export must preserve a refused admission setting, not silently
		 * replace it with a permissive default when billing is configured. */
		g_object_set(original, "hosted-enabled", TRUE,
		             "hosted-origin", "https://roundtrip.example.test",
		             "hosted-billing-organization-id", (gint64)42,
		             "hosted-http-requests-per-minute", (gint64)0,
		             "hosted-http-burst", (gint64)7,
		             "hosted-http-concurrency", (gint64)3, NULL);
		yaml = venture_config_to_yaml(original, include_defaults);
		g_assert_true(venture_config_apply_yaml_string(restored, yaml, &error));
		g_assert_no_error(error);
		g_object_get(restored, "hosted-enabled", &hosted, "hosted-origin", &origin,
		             "hosted-billing-organization-id", &billing,
		             "hosted-http-requests-per-minute", &rate,
		             "hosted-http-burst", &burst,
		             "hosted-http-concurrency", &concurrency, NULL);
		g_assert_true(hosted);
		g_assert_cmpstr(origin, ==, "https://roundtrip.example.test");
		g_assert_cmpint(billing, ==, 42);
		g_assert_cmpint(rate, ==, 0);
		g_assert_cmpint(burst, ==, 7);
		g_assert_cmpint(concurrency, ==, 3);
	}
}

static void
test_config_to_yaml_omits_defaults(void)
{
	g_autoptr(VentureConfig) config = NULL;
	g_autofree gchar *yaml = NULL;

	config = venture_config_new();
	g_object_set(config, "server-port", (gint64)9123, NULL);

	yaml = venture_config_to_yaml(config, FALSE);

	g_assert_nonnull(g_strstr_len(yaml, -1, "9123"));
	/* A setting still at its default is not worth writing out. */
	g_assert_null(g_strstr_len(yaml, -1, "chat_dock"));
}

/*
 * A URI reaches a human in three places -- a log line when a connection
 * fails, the settings page, and an API response. In none of them may it
 * carry a password. The connection failure is the one that matters most:
 * that message is what somebody pastes into a bug report.
 */
static void
test_config_redacts_a_uri_password(void)
{
	g_autofree gchar *redacted = NULL;

	redacted = venture_string_redact_uri(
		"postgres://venture:sup3rs3cret@db.internal:5432/venture");

	g_assert_null(g_strstr_len(redacted, -1, "sup3rs3cret"));

	/* Everything that is not the password survives, because a redacted
	 * URI you cannot recognise is no use for diagnosing anything. */
	g_assert_nonnull(g_strstr_len(redacted, -1, "postgres://venture:"));
	g_assert_nonnull(g_strstr_len(redacted, -1, "@db.internal:5432/venture"));
}

static void
test_config_redaction_leaves_other_uris_alone(void)
{
	g_autofree gchar *no_userinfo = NULL;
	g_autofree gchar *no_password = NULL;
	g_autofree gchar *sqlite = NULL;

	no_userinfo = venture_string_redact_uri("postgres://db.internal/venture");
	g_assert_cmpstr(no_userinfo, ==, "postgres://db.internal/venture");

	no_password = venture_string_redact_uri("postgres://venture@db/venture");
	g_assert_cmpstr(no_password, ==, "postgres://venture@db/venture");

	/* A SQLite path has no authority, and a path containing an @ or a
	 * colon must not be mangled into something that will not open. */
	sqlite = venture_string_redact_uri("sqlite:///srv/venture/venture.db");
	g_assert_cmpstr(sqlite, ==, "sqlite:///srv/venture/venture.db");

	g_assert_null(venture_string_redact_uri(NULL));
}

static void
test_config_describe_covers_every_setting(void)
{
	g_autoptr(VentureConfig) config = NULL;
	g_autoptr(JsonNode) described = NULL;
	JsonArray *settings;
	guint i;

	config = venture_config_new();
	described = venture_config_describe(config);

	g_assert_nonnull(described);
	settings = json_node_get_array(described);

	/*
	 * Every setting is described, and each carries what the settings page
	 * renders: a section to group under, a key, the environment variable
	 * that overrides it, and a sentence saying what it does. A setting
	 * added later without a blurb would show up as a blank row.
	 */
	g_assert_cmpuint(json_array_get_length(settings), >, 40);

	for (i = 0; i < json_array_get_length(settings); i++)
	{
		JsonObject *setting;

		setting = json_array_get_object_element(settings, i);

		g_assert_true(json_object_has_member(setting, "name"));
		g_assert_true(json_object_has_member(setting, "section"));
		g_assert_true(json_object_has_member(setting, "key"));
		g_assert_true(json_object_has_member(setting, "type"));
		g_assert_true(json_object_has_member(setting, "value"));

		g_assert_cmpstr(json_object_get_string_member(setting, "help"), !=, "");

		g_assert_true(g_str_has_prefix(
			json_object_get_string_member(setting, "env"), "VENTURE_"));
	}
}

static void
test_config_describe_redacts_the_database_password(void)
{
	g_autoptr(VentureConfig) config = NULL;
	g_autoptr(JsonNode) described = NULL;
	JsonArray *settings;
	guint i;
	gboolean seen;

	config = venture_config_new();
	g_object_set(config, "database-uri",
	             "postgres://venture:sup3rs3cret@db/venture", NULL);

	described = venture_config_describe(config);
	settings = json_node_get_array(described);
	seen = FALSE;

	for (i = 0; i < json_array_get_length(settings); i++)
	{
		JsonObject *setting;

		setting = json_array_get_object_element(settings, i);

		if (0 != g_strcmp0(json_object_get_string_member(setting, "name"),
		                   "database-uri"))
			continue;

		seen = TRUE;
		g_assert_null(g_strstr_len(
			json_object_get_string_member(setting, "value"), -1,
			"sup3rs3cret"));
	}

	g_assert_true(seen);
}

static void
test_config_describe_reports_secret_presence_not_value(void)
{
	g_autoptr(VentureConfig) config = NULL;
	g_autoptr(JsonNode) described = NULL;
	JsonArray *settings;
	guint i;
	gboolean checked;

	g_setenv("VENTURE_TEST_SECRET_PRESENT", "the-actual-secret", TRUE);

	config = venture_config_new();
	g_object_set(config, "security-session-secret-env",
	             "VENTURE_TEST_SECRET_PRESENT", NULL);

	described = venture_config_describe(config);
	settings = json_node_get_array(described);
	checked = FALSE;

	for (i = 0; i < json_array_get_length(settings); i++)
	{
		JsonObject *setting;

		setting = json_array_get_object_element(settings, i);

		if (0 != g_strcmp0(json_object_get_string_member(setting, "name"),
		                   "security-session-secret-env"))
			continue;

		checked = TRUE;

		/*
		 * "Is the secret present" is the useful question and a safe one
		 * to answer. The value itself must never appear -- the setting
		 * holds only the variable's name.
		 */
		g_assert_true(json_object_get_boolean_member(setting,
		                                             "secret_present"));
		g_assert_cmpstr(json_object_get_string_member(setting, "value"), ==,
		                "VENTURE_TEST_SECRET_PRESENT");
	}

	g_assert_true(checked);

	g_unsetenv("VENTURE_TEST_SECRET_PRESENT");
}

/*
 * stripe.connect.* is a mapping inside the stripe section. The platform
 * keys come from YAML or from VENTURE_STRIPE_CONNECT_*, and the describe
 * answer never carries the secret key or the webhook secret: it says only
 * whether each is set. What breaks if this regresses: Connect stays off on
 * a configured installation, or /api/v1/settings shows a platform key.
 */
static void
test_config_stripe_connect(void)
{
	static const gchar yaml[] =
		"stripe:\n"
		"  enabled: true\n"
		"  connect:\n"
		"    secret_key: sk_test_yaml_fixture\n"
		"    publishable_key: pk_test_yaml_fixture\n"
		"    webhook_secret: whsec_yaml_fixture\n"
		"    environment: test\n"
		"    api_version: 2025-08-27.basil\n";
	g_autoptr(VentureConfig) config = venture_config_new();
	g_autoptr(VentureConfig) restored = venture_config_new();
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) described = NULL;
	g_autofree gchar *secret = NULL, *publishable = NULL, *webhook = NULL;
	g_autofree gchar *environment = NULL, *version = NULL, *dumped = NULL;
	g_autofree gchar *text = NULL, *round = NULL;
	JsonArray *settings;
	guint i, seen = 0;

	g_assert_true(venture_config_apply_yaml_string(config, yaml, &error));
	g_assert_no_error(error);
	g_object_get(config, "stripe-connect-secret-key", &secret,
	             "stripe-connect-publishable-key", &publishable,
	             "stripe-connect-webhook-secret", &webhook,
	             "stripe-connect-environment", &environment,
	             "stripe-connect-api-version", &version, NULL);
	g_assert_cmpstr(secret, ==, "sk_test_yaml_fixture");
	g_assert_cmpstr(publishable, ==, "pk_test_yaml_fixture");
	g_assert_cmpstr(webhook, ==, "whsec_yaml_fixture");
	g_assert_cmpstr(environment, ==, "test");
	g_assert_cmpstr(version, ==, "2025-08-27.basil");

	g_setenv("VENTURE_STRIPE_CONNECT_SECRET_KEY", "sk_test_env_fixture", TRUE);
	venture_config_apply_environment(config);
	g_unsetenv("VENTURE_STRIPE_CONNECT_SECRET_KEY");
	g_clear_pointer(&secret, g_free);
	g_object_get(config, "stripe-connect-secret-key", &secret, NULL);
	g_assert_cmpstr(secret, ==, "sk_test_env_fixture");

	described = venture_config_describe(config);
	text = json_to_string(described, FALSE);
	g_assert_null(strstr(text, "sk_test_env_fixture"));
	g_assert_null(strstr(text, "whsec_yaml_fixture"));
	settings = json_node_get_array(described);
	for (i = 0; i < json_array_get_length(settings); i++)
	{
		JsonObject *setting = json_array_get_object_element(settings, i);
		const gchar *name = json_object_get_string_member(setting, "name");
		if (g_strcmp0(name, "stripe-connect-secret-key") && g_strcmp0(name, "stripe-connect-webhook-secret"))
			continue;
		seen++;
		g_assert_true(json_object_get_boolean_member(setting, "secret_present"));
		g_assert_cmpstr(json_object_get_string_member(setting, "env"), ==,
		                !g_strcmp0(name, "stripe-connect-secret-key") ?
		                "VENTURE_STRIPE_CONNECT_SECRET_KEY" : "VENTURE_STRIPE_CONNECT_WEBHOOK_SECRET");
	}
	g_assert_cmpuint(seen, ==, 2);

	/* The written file nests connect under stripe and reads back. */
	dumped = venture_config_to_yaml(config, FALSE);
	g_assert_nonnull(strstr(dumped, "\nstripe:\n  enabled: true\n  connect:\n"));
	g_assert_true(venture_config_apply_yaml_string(restored, dumped, &error));
	g_assert_no_error(error);
	g_object_get(restored, "stripe-connect-api-version", &round, NULL);
	g_assert_cmpstr(round, ==, "2025-08-27.basil");
}


/*
 * A date is read exactly or refused. "03/04/2026" used to become the year
 * 3, an offset after a space and a "10:30Z" were dropped, and a day that is
 * not in the calendar came back NULL with no error, which crashed every
 * caller that reports error->message.
 */
static void
test_time_parse_exact(void)
{
	static const struct
	{
		const gchar	*text;
		const gchar	*expected;
	} accepted[] = {
		{ "2026-03-14", "2026-03-14T00:00:00Z" },
		{ "2026-3-4", "2026-03-04T00:00:00Z" },
		{ "2026/03/14", "2026-03-14T00:00:00Z" },
		{ "03/14/2026", "2026-03-14T00:00:00Z" },
		{ "3/31/2026", "2026-03-31T00:00:00Z" },
		/* The same day whichever number is the month. */
		{ "04/04/2026", "2026-04-04T00:00:00Z" },
		{ "03/14/2026 10:30", "2026-03-14T10:30:00Z" },
		{ "2024-02-29", "2024-02-29T00:00:00Z" },
		{ "2026-03-14 10:30", "2026-03-14T10:30:00Z" },
		{ "2026-03-14T10:30", "2026-03-14T10:30:00Z" },
		{ "2026-03-14T10:30Z", "2026-03-14T10:30:00Z" },
		{ "2026-03-14T10:30+02:00", "2026-03-14T08:30:00Z" },
		{ "2026-03-14T10:30-05:00", "2026-03-14T15:30:00Z" },
		{ "2026-03-14T10:30:15-05:00", "2026-03-14T15:30:15Z" },
		{ "2026-03-14 10:30:15-05:00", "2026-03-14T15:30:15Z" },
		{ "2026-03-14 10:30:15 -0500", "2026-03-14T15:30:15Z" },
		{ "2026-03-14 10:30:15-05", "2026-03-14T15:30:15Z" },
		{ "2026-03-14 10:30:15 +05:30", "2026-03-14T05:00:15Z" },
		{ "2026-03-14 10:30:15.25", "2026-03-14T10:30:15.250000Z" },
		{ "2026-03-14 00:30+01:00", "2026-03-13T23:30:00Z" },
		{ "2026-03-14 00:00", "2026-03-14T00:00:00.000000Z" }
	};
	static const gchar *const refused[] = {
		/* Two readings, 3 April and March 4: neither is chosen. */
		"03/04/2026", "3/4/2026", "03/04/2026 10:30",
		/* No such day, and no month 14 or 25. */
		"2026-02-30", "2026-02-30T10:00:00Z", "2026-02-30 10:00", "02/30/2026",
		"2026-13-01", "2026-14-03", "25/12/2026", "2025-02-29", "0000-00-00",
		/* Not a four-digit year. */
		"03/14/26", "26-03-14", "03/14/20261", "14-03-2026",
		/* Something is left over, so the time is not the one written. */
		"2026-03-14 10:30 PM", "2026-03-14 10:30 EST", "2026-03-14junk",
		"2026-03-14T10", "2026-03-14 10:30:15+", "2026-03-14 25:00",
		"2026-03-14 10:30:15 +05:99", "2026-03-14/2026",
		/* An epoch outside the calendar. */
		"-99999999999999", "9223372036854775807000", ""
	};
	gsize i;

	for (i = 0; i < G_N_ELEMENTS(accepted); i++)
	{
		g_autoptr(GDateTime) when = NULL;
		g_autoptr(GError) error = NULL;
		g_autofree gchar *text = NULL;

		when = venture_time_from_string(accepted[i].text, &error);
		g_assert_no_error(error);
		g_assert_nonnull(when);
		text = venture_time_to_string(when);
		g_assert_cmpstr(text, ==, accepted[i].expected);
	}

	for (i = 0; i < G_N_ELEMENTS(refused); i++)
	{
		g_autoptr(GDateTime) when = NULL;
		g_autoptr(GError) error = NULL;

		when = venture_time_from_string(refused[i], &error);

		if (NULL != when)
		{
			g_autofree gchar *text = venture_time_to_string(when);

			g_error("\"%s\" was read as %s", refused[i], text);
		}

		g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT);
	}
}

int
main(
	int	  argc,
	char	**argv
){
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/config/defaults", test_config_defaults);
	g_test_add_func("/config/ai-policy-defaults-to-confirm",
	                test_config_ai_policy_defaults_to_confirm);
	g_test_add_func("/config/theme-is-a-closed-set",
	                test_config_theme_is_a_closed_set);
	g_test_add_func("/config/look-is-a-closed-set",
	                test_config_look_is_a_closed_set);
	g_test_add_func("/config/embedded-yaml-parses", test_config_embedded_yaml_parses);
	g_test_add_func("/config/yaml-overrides", test_config_yaml_overrides);
	g_test_add_func("/config/yaml-partial-leaves-rest",
	                test_config_yaml_partial_leaves_rest);
	g_test_add_func("/config/yaml-empty-document", test_config_yaml_empty_document);
	g_test_add_func("/config/yaml-invalid-rejected", test_config_yaml_invalid_rejected);
	g_test_add_func("/config/unknown-keys-warn-but-continue",
	                test_config_unknown_keys_warn_but_continue);
	g_test_add_func("/config/enum-from-yaml", test_config_enum_from_yaml);

	g_test_add_func("/config/environment-overrides", test_config_environment_overrides);
	g_test_add_func("/config/environment-list-is-comma-separated",
	                test_config_environment_list_is_comma_separated);

	g_test_add_func("/config/validate-accepts-defaults",
	                test_config_validate_accepts_defaults);
	g_test_add_func("/config/validate-rejects-open-unauthenticated",
	                test_config_validate_rejects_open_unauthenticated);
	g_test_add_func("/config/validate-allows-loopback-unauthenticated",
	                test_config_validate_allows_loopback_unauthenticated);
	g_test_add_func("/config/validate-rejects-half-configured-tls",
	                test_config_validate_rejects_half_configured_tls);
	g_test_add_func("/config/validate-rejects-bad-port",
	                test_config_validate_rejects_bad_port);
	g_test_add_func("/config/validate-rejects-unknown-database-scheme",
	                test_config_validate_rejects_unknown_database_scheme);
	g_test_add_func("/config/validate-rejects-bad-currency",
	                test_config_validate_rejects_bad_currency);
	g_test_add_func("/config/validate-rejects-bad-fiscal-month",
	                test_config_validate_rejects_bad_fiscal_month);
	g_test_add_func("/config/series-retention", test_config_series_retention);

	g_test_add_func("/config/database-backend-from-uri",
	                test_config_database_backend_from_uri);
	g_test_add_func("/config/secret-from-environment",
	                test_config_secret_from_environment);
	g_test_add_func("/config/auto-approved-tools", test_config_auto_approved_tools);
	g_test_add_func("/config/resolve-path", test_config_resolve_path);
	g_test_add_func("/config/to-yaml-round-trips", test_config_to_yaml_round_trips);
	g_test_add_func("/config/hosted-and-billing-round-trip", test_config_hosted_and_billing_round_trip);
	g_test_add_func("/config/hosted-includes-bankfeed", test_config_hosted_includes_bankfeed);
	g_test_add_func("/config/hosted-without-banking-validates",
	                test_config_hosted_without_banking_still_validates);
	g_test_add_func("/config/to-yaml-omits-defaults", test_config_to_yaml_omits_defaults);

	g_test_add_func("/config/redacts-a-uri-password",
	                test_config_redacts_a_uri_password);
	g_test_add_func("/config/redaction-leaves-other-uris-alone",
	                test_config_redaction_leaves_other_uris_alone);
	g_test_add_func("/config/describe-covers-every-setting",
	                test_config_describe_covers_every_setting);
	g_test_add_func("/config/describe-redacts-the-database-password",
	                test_config_describe_redacts_the_database_password);
	g_test_add_func("/config/describe-reports-secret-presence-not-value",
	                test_config_describe_reports_secret_presence_not_value);
	g_test_add_func("/config/stripe-connect", test_config_stripe_connect);
	g_test_add_func("/config/time-parse-exact", test_time_parse_exact);

	return g_test_run();
}
