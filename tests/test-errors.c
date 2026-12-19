/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * test-errors.c - the VENTURE error domain as clients see it
 *
 * The slug, the HTTP status and venturectl's exit code are what callers
 * branch on, so they are pinned here rather than inferred from wherever an
 * error happens to be raised.
 */
#include <venture.h>

/*
 * Every code has a slug, and the slug reads back as that code. The slug
 * table is indexed by the code, so a code appended to the enum without a
 * slug -- or a slug inserted in the middle -- shifts every name after it,
 * and a client would read "busy" for what the server meant as "timeout".
 */
static void
test_slugs_round_trip(void)
{
	GEnumClass *klass = g_type_class_ref(VENTURE_TYPE_ERROR);
	guint i;

	for (i = 0; i < klass->n_values; i++)
	{
		VentureError code = (VentureError)klass->values[i].value;
		VentureError back = VENTURE_ERROR_FAILED;
		const gchar *slug = venture_error_get_slug(code);

		g_assert_nonnull(slug);
		g_assert_cmpstr(slug, ==, klass->values[i].value_nick);
		g_assert_true(venture_error_from_slug(slug, &back));
		g_assert_cmpint(back, ==, code);
	}

	g_type_class_unref(klass);
}

/*
 * A refusal the business can fix is not a server fault (VENTURE #646).
 * Paying an invoice with no payment processor connected, or binding a mail
 * server the operator does not allow, used to answer 500 "config": a caller
 * could not tell "connect a payment processor" from an outage, and retried
 * it as one. The operator's own configuration stays a 500.
 */
static void
test_setup_refusals_are_4xx(void)
{
	g_assert_cmpstr(venture_error_get_slug(VENTURE_ERROR_NOT_CONFIGURED), ==, "not_configured");
	g_assert_cmpuint(venture_error_to_http_status(VENTURE_ERROR_NOT_CONFIGURED), ==, 409);
	g_assert_cmpint(venture_error_to_exit_code(VENTURE_ERROR_NOT_CONFIGURED), ==, 4);

	g_assert_cmpstr(venture_error_get_slug(VENTURE_ERROR_ENDPOINT_NOT_ALLOWED), ==, "endpoint_not_allowed");
	g_assert_cmpuint(venture_error_to_http_status(VENTURE_ERROR_ENDPOINT_NOT_ALLOWED), ==, 422);
	g_assert_cmpint(venture_error_to_exit_code(VENTURE_ERROR_ENDPOINT_NOT_ALLOWED), ==, 8);

	g_assert_cmpuint(venture_error_to_http_status(VENTURE_ERROR_CONFIG), ==, 500);
}

/*
 * Callers that read "nothing set up" as "nothing to do" accept both kinds:
 * the integration lookup now says not_configured where it said config, and
 * a webhook, a feed or the mailer that quietly skipped an unconfigured
 * organization must go on skipping it rather than failing.
 */
static void
test_unconfigured_accepts_both(void)
{
	g_autoptr(GError) config = g_error_new_literal(VENTURE_ERROR, VENTURE_ERROR_CONFIG, "operator");
	g_autoptr(GError) setup = g_error_new_literal(VENTURE_ERROR, VENTURE_ERROR_NOT_CONFIGURED, "business");
	g_autoptr(GError) other = g_error_new_literal(VENTURE_ERROR, VENTURE_ERROR_ENDPOINT_NOT_ALLOWED, "address");
	g_autoptr(GError) foreign = g_error_new_literal(G_IO_ERROR, VENTURE_ERROR_CONFIG, "same number");

	g_assert_true(venture_error_is_unconfigured(config));
	g_assert_true(venture_error_is_unconfigured(setup));
	g_assert_false(venture_error_is_unconfigured(other));
	g_assert_false(venture_error_is_unconfigured(foreign));
	g_assert_false(venture_error_is_unconfigured(NULL));
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/errors/slugs-round-trip", test_slugs_round_trip);
	g_test_add_func("/errors/setup-refusals-are-4xx", test_setup_refusals_are_4xx);
	g_test_add_func("/errors/unconfigured-accepts-both", test_unconfigured_accepts_both);
	return g_test_run();
}
