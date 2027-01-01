/*
 * test-business-date.c - "today" is the business date, under a fixed clock
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Between 00:00 and the business zone's midnight, the UTC date is already
 * the next day. A payment dated "today" used to take that UTC date and
 * settlement then refused it as future. These cases freeze the clock with
 * libfaketime (Fedora package libfaketime) so they do not wait for evening.
 */

#include <venture.h>

#include "venture-test-ready-database.h"

#include <sys/wait.h>

/* libfaketime's preload. Fedora installs it on lib64. */
static const gchar *
faketime_library(void)
{
	if (g_file_test("/usr/lib64/libfaketime.so.1", G_FILE_TEST_EXISTS))
		return "/usr/lib64/libfaketime.so.1";

	if (g_file_test("/usr/lib/libfaketime.so.1", G_FILE_TEST_EXISTS))
		return "/usr/lib/libfaketime.so.1";

	return NULL;
}

/* What set_field_from_string("date", @word) stored on a payment. */
static GDateTime *
payment_date(const gchar *word)
{
	g_autoptr(VentureEntity) payment = g_object_new(VENTURE_TYPE_PAYMENT, NULL);
	g_autoptr(GError) error = NULL;
	g_autoptr(GDateTime) parsed = NULL;

	g_assert_true(venture_entity_set_field_from_string(payment, "date", word, &error));
	g_assert_no_error(error);
	g_object_get(payment, "date", &parsed, NULL);
	g_assert_nonnull(parsed);

	return g_steal_pointer(&parsed);
}

/*
 * One frozen clock. The parent sets the zone, the expected business day
 * and libfaketime; this process is that clock.
 */
static gint
child_main(void)
{
	const gchar *zone_name;
	const gchar *expect;
	g_autoptr(VentureConfig) config = NULL;
	g_autoptr(VentureDatabase) db = NULL;
	g_autoptr(VentureContext) context = NULL;
	g_autoptr(GDateTime) business = NULL;
	g_autoptr(GDateTime) today = NULL;
	g_autoptr(GDateTime) yesterday = NULL;
	g_autoptr(GDateTime) tomorrow = NULL;
	g_autoptr(GDateTime) day_before = NULL;
	g_autoptr(GDateTime) day_after = NULL;
	g_autoptr(GDateTime) absolute = NULL;
	g_autoptr(GDateTime) shifted = NULL;
	g_autoptr(GTimeZone) utc = NULL;
	g_autoptr(GDateTime) expected_instant = NULL;
	g_autoptr(GDateTime) now = NULL;
	g_autoptr(VentureDateRange) range = NULL;
	g_autoptr(VentureDateRange) year = NULL;
	g_autoptr(VentureDateRange) march = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;

	zone_name = g_getenv("VENTURE_BUSINESS_ZONE");
	expect = g_getenv("VENTURE_BUSINESS_EXPECT");
	g_assert_nonnull(zone_name);
	g_assert_nonnull(expect);

	venture_entity_registry_get_default();
	config = venture_config_new();
	g_object_set(config, "locale-timezone", zone_name, NULL);
	db = venture_database_new("sqlite://:memory:", &error);
	g_assert_no_error(error);
	g_assert_true(venture_test_database_make_ready(db, &error));
	g_assert_no_error(error);
	context = venture_context_new(config, db);
	g_assert_nonnull(context);

	business = venture_settlement_service_today(venture_settlement_service_get(db));
	g_assert_nonnull(business);
	today = payment_date("today");
	text = venture_time_to_date_string(today, NULL);

	if (0 != g_strcmp0(text, expect) || !venture_time_equal(today, business))
		g_error("today is %s; business date is %s; wanted %s",
		        text, venture_time_to_date_string(business, NULL), expect);

	day_before = g_date_time_add_days(business, -1);
	day_after = g_date_time_add_days(business, 1);
	yesterday = payment_date("yesterday");
	tomorrow = payment_date("tomorrow");
	g_assert_true(venture_time_equal(yesterday, day_before));
	g_assert_true(venture_time_equal(tomorrow, day_after));

	/* A full date and an offset instant do not move with the zone. */
	absolute = payment_date("2026-06-15");
	g_assert_cmpstr(venture_time_to_date_string(absolute, NULL), ==, "2026-06-15");
	g_assert_true(venture_time_is_calendar_date(absolute));

	shifted = payment_date("2026-06-15T15:04:05-05:00");
	utc = g_time_zone_new_utc();
	expected_instant = g_date_time_new_from_iso8601("2026-06-15T20:04:05Z", utc);
	g_assert_true(venture_time_equal(shifted, expected_instant));
	g_assert_false(venture_time_is_calendar_date(shifted));

	now = payment_date("now");
	g_assert_false(venture_time_is_calendar_date(now));

	/* A period with no zone is the same business calendar. */
	range = venture_date_range_parse("today", NULL, 1, &error);
	g_assert_no_error(error);
	g_assert_nonnull(range);
	g_assert_true(venture_time_equal(venture_date_range_get_start(range), business));

	year = venture_date_range_parse("this_year", NULL, 1, &error);
	g_assert_no_error(error);
	g_assert_cmpint(g_date_time_get_year(venture_date_range_get_start(year)),
	                ==, g_date_time_get_year(business));

	/* An absolute span does not ask what day it is. */
	march = venture_date_range_parse("2026-03", NULL, 1, &error);
	g_assert_no_error(error);
	g_assert_cmpint(g_date_time_get_year(venture_date_range_get_start(march)), ==, 2026);
	g_assert_cmpint(g_date_time_get_month(venture_date_range_get_start(march)), ==, 3);
	g_assert_cmpint(g_date_time_get_day_of_month(venture_date_range_get_start(march)), ==, 1);

	return 0;
}

/* Re-exec this binary with the clock frozen at @stamp, TZ=UTC. */
static void
run_frozen(const gchar *stamp, const gchar *zone, const gchar *expect)
{
	const gchar *library;
	g_autofree gchar *exe = NULL;
	g_autofree gchar *output = NULL;
	g_autofree gchar *failure = NULL;
	g_autoptr(GError) error = NULL;
	gchar *argv[2];
	gchar **envp;
	gint status = -1;

	library = faketime_library();

	if (NULL == library)
	{
		g_test_skip("libfaketime is not installed (Fedora package libfaketime)");
		return;
	}

	exe = g_file_read_link("/proc/self/exe", &error);
	g_assert_no_error(error);
	argv[0] = exe;
	argv[1] = NULL;
	envp = g_get_environ();
	envp = g_environ_setenv(envp, "LD_PRELOAD", library, TRUE);
	envp = g_environ_setenv(envp, "FAKETIME", stamp, TRUE);
	envp = g_environ_setenv(envp, "FAKETIME_DONT_FAKE_MONOTONIC", "1", TRUE);
	envp = g_environ_setenv(envp, "TZ", "UTC", TRUE);
	envp = g_environ_setenv(envp, "VENTURE_BUSINESS_DATE_CHILD", "1", TRUE);
	envp = g_environ_setenv(envp, "VENTURE_BUSINESS_ZONE", zone, TRUE);
	envp = g_environ_setenv(envp, "VENTURE_BUSINESS_EXPECT", expect, TRUE);

	g_assert_true(g_spawn_sync(NULL, argv, envp, G_SPAWN_DEFAULT,
	                           NULL, NULL, &output, &failure, &status, &error));
	g_assert_no_error(error);
	g_strfreev(envp);

	if (!WIFEXITED(status) || (0 != WEXITSTATUS(status)))
		g_error("%s %s wanted %s\nstatus %d\n%s%s",
		        stamp, zone, expect, status,
		        (NULL != output) ? output : "",
		        (NULL != failure) ? failure : "");
}

static void
test_new_york_after_utc_midnight(void)
{
	/* 01:00 UTC on 1 January is still 31 December in New York, and
	 * the year has already turned on the UTC calendar. */
	run_frozen("2027-01-01 01:00:00", "America/New_York", "2026-12-31");
}

static void
test_new_york_afternoon(void)
{
	run_frozen("2027-01-01 12:00:00", "America/New_York", "2027-01-01");
}

static void
test_kiritimati_before_utc_midnight(void)
{
	/* 15:00 UTC on 31 December is already 1 January in UTC+14. */
	run_frozen("2026-12-31 15:00:00", "Pacific/Kiritimati", "2027-01-01");
}

/* One thread replaces the zone name while another parses. The watcher
 * keeps its own copy, so the setter freeing the service's string must
 * not be a use after free. */
static gpointer
zone_parse_loop(gpointer data)
{
	gint *stop;

	stop = data;

	while (0 == g_atomic_int_get(stop))
	{
		g_autoptr(GDateTime) today = NULL;
		g_autoptr(VentureDateRange) month = NULL;
		g_autoptr(GError) error = NULL;

		today = venture_time_from_string("today", &error);
		g_assert_no_error(error);
		g_assert_nonnull(today);

		month = venture_date_range_parse("this_month", NULL, 1, &error);
		g_assert_no_error(error);
		g_assert_nonnull(month);
	}

	return NULL;
}

static void
test_zone_races_the_parser(void)
{
	static const gchar *zones[] = {
		"America/New_York",
		"Europe/Berlin",
		"Pacific/Kiritimati",
		""
	};
	g_autoptr(VentureConfig) config = NULL;
	g_autoptr(VentureDatabase) db = NULL;
	g_autoptr(VentureContext) context = NULL;
	g_autoptr(GError) error = NULL;
	VentureSettlementService *service;
	GThread *parser;
	gint stop;
	guint i;

	venture_entity_registry_get_default();
	config = venture_config_new();
	g_object_set(config, "locale-timezone", "America/New_York", NULL);
	db = venture_database_new("sqlite://:memory:", &error);
	g_assert_no_error(error);
	g_assert_true(venture_test_database_make_ready(db, &error));
	g_assert_no_error(error);
	context = venture_context_new(config, db);
	g_assert_nonnull(context);
	service = venture_settlement_service_get(db);
	g_assert_nonnull(service);

	stop = 0;
	parser = g_thread_new("zone-parse", zone_parse_loop, &stop);

	for (i = 0; i < 4000; i++)
		g_object_set(service, "timezone", zones[i % G_N_ELEMENTS(zones)], NULL);

	g_atomic_int_set(&stop, 1);
	g_thread_join(parser);
}

int
main(int argc, char **argv)
{
	if (NULL != g_getenv("VENTURE_BUSINESS_DATE_CHILD"))
		return child_main();

	g_test_init(&argc, &argv, NULL);
	venture_entity_registry_get_default();
	g_test_add_func("/business-date/new-york/after-utc-midnight",
	                test_new_york_after_utc_midnight);
	g_test_add_func("/business-date/new-york/afternoon",
	                test_new_york_afternoon);
	g_test_add_func("/business-date/kiritimati/before-utc-midnight",
	                test_kiritimati_before_utc_midnight);
	g_test_add_func("/business-date/zone-races-the-parser",
	                test_zone_races_the_parser);

	return g_test_run();
}
