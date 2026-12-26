/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <venture.h>
#include <string.h>
#include "venture-test-util.h"
#include "venture-test-accounting.h"
#include "venture-test-ready-database.h"

typedef struct {
	VentureDatabase *db;
	VentureConfig *config;
	VentureFakeCalDavClient *caldav;
	VentureCalendarSyncService *service;
	VentureBookingService *booking;
	gint64 org;
	gint64 contact;
} Fixture;

static void save(Fixture *f, VentureEntity *e)
{
	g_autoptr(GError) error = NULL;
	g_assert_true(venture_database_save(f->db, e, NULL, &error));
	g_assert_no_error(error);
}
static gint64 count_type(Fixture *f, const gchar *name)
{
	g_autoptr(VentureQuery) q = venture_query_new(venture_entity_registry_lookup(venture_entity_registry_get_default(), name));
	venture_query_set_organization(q, f->org);
	return venture_database_count(f->db, q, NULL);
}
static void setup(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) contact = NULL;
	(void)data;
	f->config = venture_config_new();
	g_object_set(f->config, "calendar-allowed-origins", "https://dav.venture.test", NULL);
	f->db = venture_test_accounting_database(&error);
	g_assert_no_error(error);
	g_assert_true(venture_test_database_make_ready(f->db, &error));
	g_assert_no_error(error);
	{
		g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_ORGANIZATION);
		g_autoptr(VentureEntity) org = venture_database_find_one(f->db, query, &error);
		f->org = venture_entity_get_id(org);
	}
	contact = g_object_new(VENTURE_TYPE_CONTACT, "organization-id", f->org, "name", "Ada", "email", "Ada@Example.test", NULL);
	save(f, contact);
	f->contact = venture_entity_get_id(contact);
	f->caldav = venture_fake_caldav_client_new();
	f->service = venture_calendar_sync_service_new(f->db, VENTURE_CALDAV_CLIENT(f->caldav));
	g_object_set(f->service, "config", f->config, NULL);
	f->booking = venture_booking_service_new(f->db);

}
static void teardown(Fixture *f, gconstpointer data)
{
	(void)data;
	g_clear_object(&f->booking);
	g_clear_object(&f->service);
	g_clear_object(&f->config);
	g_clear_object(&f->caldav);
	venture_test_accounting_database_cleanup(f->db);
	g_clear_object(&f->db);
}
static VentureEntity *account(Fixture *f, const gchar *secret_env)
{
	VentureEntity *a = g_object_new(VENTURE_TYPE_CALENDAR_ACCOUNT, "organization-id", f->org, "url", "https://dav.venture.test/",
		"owner", "ben", "username", "ben@venture.test", "secret-env", secret_env, "calendar-path", "/calendars/ben/default/", "active", TRUE, NULL);
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) key = g_bytes_new_static("01234567890123456789012345678901", 32);
	g_autoptr(JsonObject) values = json_object_new();
	g_autoptr(VentureIntegrationConnection) binding = NULL;
	save(f, a);
	if (!g_strcmp0(secret_env, "VENTURE_CALDAV_SECRET")) {
		g_assert_true(venture_integration_service_set_key(venture_integration_service_get(f->db), key, &error));
		json_object_set_string_member(values, "password", "app-password");
		binding = venture_connector_configure(f->db, f->config, a, values, 0, 0, NULL, &error);
		g_assert_no_error(error);
		g_assert_nonnull(binding);
	}
	return a;
}
static VentureEntity *meeting(Fixture *f, const gchar *owner, const gchar *subject, const gchar *starts, const gchar *ends)
{
	g_autoptr(GDateTime) s = venture_time_from_string(starts, NULL);
	g_autoptr(GDateTime) e = ends ? venture_time_from_string(ends, NULL) : NULL;
	VentureEntity *m = g_object_new(VENTURE_TYPE_ACTIVITY, "organization-id", f->org, "kind", VENTURE_ACTIVITY_KIND_MEETING, "owner", owner,
		"subject", subject, "starts-at", s, "ends-at", e, "due-at", s, "status", VENTURE_ACTIVITY_STATUS_PLANNED, NULL);
	save(f, m);
	return m;
}
static gint run_sync(Fixture *f, VentureEntity *a)
{
	g_autoptr(GError) error = NULL;
	gint n = venture_calendar_sync_service_sync(f->service, a, NULL, &error);
	g_assert_no_error(error);
	return n;
}
static VentureEntity *activity_by_subject(Fixture *f, const gchar *subject)
{
	g_autoptr(VentureQuery) q = venture_query_new(VENTURE_TYPE_ACTIVITY);
	venture_query_set_organization(q, f->org);
	venture_query_add_filter_string(q, "subject", VENTURE_FILTER_OP_EQ, subject, NULL);
	return venture_database_find_one(f->db, q, NULL);
}
static gchar *remote_ics(const gchar *uid, const gchar *summary, const gchar *start, const gchar *end, const gchar *modified, const gchar *extra)
{
	return g_strdup_printf("BEGIN:VCALENDAR\r\nVERSION:2.0\r\nPRODID:-//Other//EN\r\nBEGIN:VEVENT\r\nUID:%s\r\nDTSTAMP:20260917T100000Z\r\n"
		"DTSTART:%s\r\nDTEND:%s\r\nSUMMARY:%s\r\nLAST-MODIFIED:%s\r\n%sEND:VEVENT\r\nEND:VCALENDAR\r\n", uid, start, end, summary, modified, extra ? extra : "");
}
/* The audit notes the sync leaves on an activity's timeline. */
static GPtrArray *timeline_notes(Fixture *f, VentureEntity *activity)
{
	g_autoptr(VentureQuery) q = venture_query_new(VENTURE_TYPE_AUDIT_ENTRY);
	venture_query_add_filter_string(q, "target-type", VENTURE_FILTER_OP_EQ, "activity", NULL);
	venture_query_add_filter_int(q, "target-id", VENTURE_FILTER_OP_EQ, venture_entity_get_id(activity), NULL);
	venture_query_add_filter_string(q, "source", VENTURE_FILTER_OP_EQ, "calendar", NULL);
	venture_query_add_order(q, "id", VENTURE_SORT_ASCENDING, NULL);
	return venture_database_find(f->db, q, NULL);
}

/* Rule 1: the record types exist, the module exists, and a missing secret is a named refusal. */
static void test_records(void)
{
	VentureEntityRegistry *r = venture_entity_registry_get_default();
	g_assert_cmpuint(venture_entity_registry_lookup(r, "calendar_account"), !=, G_TYPE_INVALID);
	g_assert_cmpuint(venture_entity_registry_lookup(r, "calendar_event"), !=, G_TYPE_INVALID);
	g_assert_cmpuint(venture_entity_registry_lookup(r, "booking_page"), !=, G_TYPE_INVALID);
	{
		g_autoptr(VentureModuleRegistry) modules = venture_module_registry_new();
		VentureModule *module;
		venture_module_registry_register_builtins(modules);
		module = venture_module_registry_lookup(modules, "calendar");
		g_assert_nonnull(module);
		g_assert_true(g_strv_contains(venture_module_get_requires(module), "activities"));
	}
}
static void test_missing_secret(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) a = account(f, "VENTURE_CALDAV_MISSING");
	g_autoptr(GError) error = NULL;
	(void)data;
	g_assert_cmpint(venture_calendar_sync_service_sync(f->service, a, NULL, &error), ==, -1);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_NOT_CONFIGURED);
	g_assert_nonnull(strstr(error->message, "unconfigured"));
	g_assert_cmpint(venture_fake_caldav_client_get_connects(f->caldav), ==, 0);
	{
		g_autofree gchar *last_error = NULL;
		g_object_get(a, "last-error", &last_error, NULL);
		g_assert_null(last_error);
	}
}
/* A row must not be able to name VENTURE_SMTP_PASSWORD or the session secret. */
static void test_secret_env_prefix(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) a = account(f, "VENTURE_SMTP_PASSWORD");
	g_autoptr(GError) error = NULL;
	(void)data;
	g_assert_cmpint(venture_calendar_sync_service_sync(f->service, a, NULL, &error), ==, -1);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_NOT_CONFIGURED);
	g_assert_nonnull(strstr(error->message, "unconfigured"));
	g_assert_null(strstr(error->message, "not-for-caldav"));
	g_assert_cmpint(venture_fake_caldav_client_get_connects(f->caldav), ==, 0);
}

/* Rule 2a: dated calls and meetings of the owner are pushed with a stable UID; a rerun is a no-op. */
static void test_push(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) a = account(f, "VENTURE_CALDAV_SECRET");
	g_autoptr(VentureEntity) m = meeting(f, "ben", "Kickoff, phase 1", "2026-09-21T14:00:00Z", "2026-09-21T15:00:00Z");
	g_autoptr(VentureEntity) call = NULL, task = NULL, other = NULL;
	g_autofree gchar *uid = venture_calendar_sync_event_uid(m);
	g_autofree gchar *href = g_strdup_printf("/calendars/ben/default/%s.ics", uid);
	g_auto(GStrv) hrefs = NULL;
	g_autoptr(VentureICalEvent) event = NULL;
	g_autoptr(GError) error = NULL;
	(void)data;
	{
		g_autoptr(GDateTime) due = venture_time_from_string("2026-09-22T09:00:00Z", NULL);
		call = g_object_new(VENTURE_TYPE_ACTIVITY, "organization-id", f->org, "kind", VENTURE_ACTIVITY_KIND_CALL, "owner", "ben", "subject", "Call Ada", "due-at", due, NULL);
		save(f, call);
		task = g_object_new(VENTURE_TYPE_ACTIVITY, "organization-id", f->org, "kind", VENTURE_ACTIVITY_KIND_TASK, "owner", "ben", "subject", "Write proposal", "due-at", due, NULL);
		save(f, task);
	}
	other = meeting(f, "someone-else", "Not Ben's", "2026-09-21T16:00:00Z", NULL);
	g_assert_cmpint(run_sync(f, a), ==, 2);
	g_assert_cmpint(venture_fake_caldav_client_get_puts(f->caldav), ==, 2);
	hrefs = venture_fake_caldav_client_get_hrefs(f->caldav);
	g_assert_cmpuint(g_strv_length(hrefs), ==, 2);
	g_assert_true(g_strv_contains((const gchar *const *)hrefs, href));
	event = venture_ical_event_parse(venture_fake_caldav_client_get_remote(f->caldav, href), &error);
	g_assert_no_error(error);
	g_assert_cmpstr(event->uid, ==, uid);
	g_assert_cmpstr(event->summary, ==, "Kickoff, phase 1");
	g_assert_cmpstr(event->status, ==, "CONFIRMED");
	g_assert_nonnull(strstr(venture_fake_caldav_client_get_remote(f->caldav, href), "SUMMARY:Kickoff\\, phase 1"));
	{
		g_autoptr(GDateTime) starts = venture_time_from_string("2026-09-21T14:00:00Z", NULL);
		g_assert_true(g_date_time_equal(event->starts, starts));
	}
	g_assert_cmpint(count_type(f, "calendar_event"), ==, 2);
	{
		g_autofree gchar *token = NULL;
		g_autoptr(GDateTime) synced = NULL;
		g_object_get(a, "sync-token", &token, "last-synced-at", &synced, NULL);
		g_assert_nonnull(token);
		g_assert_nonnull(synced);
	}
	/* Nothing changed anywhere: no fetch, no put, no write. */
	g_assert_cmpint(run_sync(f, a), ==, 0);
	g_assert_cmpint(venture_fake_caldav_client_get_puts(f->caldav), ==, 2);
	g_assert_cmpint(venture_fake_caldav_client_get_fetches(f->caldav), ==, 0);
	g_assert_cmpint(count_type(f, "calendar_event"), ==, 2);
	/* A local edit is pushed once, with the server's precondition. */
	g_object_set(m, "subject", "Kickoff, phase 2", NULL);
	save(f, m);
	g_assert_cmpint(run_sync(f, a), ==, 1);
	g_assert_cmpint(venture_fake_caldav_client_get_puts(f->caldav), ==, 3);
	g_assert_nonnull(strstr(venture_fake_caldav_client_get_remote(f->caldav, href), "phase 2"));
	g_assert_cmpint(run_sync(f, a), ==, 0);
}

/*
 * Planner events the account's owner organizes are pushed one way. What
 * breaks without each check: an event in the planner that never reaches
 * the phone calendar; an all-day offsite that lands a day short (DTEND is
 * exclusive); a weekly meeting pushed as a single one; a pushed copy read
 * back as a brand-new activity, doubling every meeting; a copy removed on
 * the phone that the next pass puts straight back; and a cancelled event
 * left standing on the calendar.
 */
static void test_push_planner_events(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) a = account(f, "VENTURE_CALDAV_SECRET");
	g_autoptr(VentureEntity) ben = NULL, carol = NULL, weekly = NULL, offsite = NULL, theirs = NULL;
	g_autofree gchar *uid = NULL, *href = NULL, *offsite_href = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *remote;
	(void)data;
	ben = g_object_new(VENTURE_TYPE_USER, "username", "ben", "role", VENTURE_USER_ROLE_OWNER, "active", TRUE, NULL);
	save(f, ben);
	carol = g_object_new(VENTURE_TYPE_USER, "username", "carol", "role", VENTURE_USER_ROLE_OWNER, "active", TRUE, NULL);
	save(f, carol);
	{
		g_autoptr(GDateTime) s = venture_time_from_string("2026-09-23T10:00:00Z", NULL);
		g_autoptr(GDateTime) e = venture_time_from_string("2026-09-23T11:00:00Z", NULL);
		g_autoptr(GDateTime) until = venture_time_from_string("2026-10-14", NULL);
		weekly = g_object_new(VENTURE_TYPE_EVENT, "organization-id", f->org, "name", "Stand-up, weekly", "starts-at", s, "ends-at", e,
			"location", "Room 4", "remind-minutes", (gint64)15, "recurrence", VENTURE_EVENT_RECURRENCE_WEEKLY, "recurs-until", until,
			"organizer-user-id", venture_entity_get_id(ben), NULL);
		save(f, weekly);
	}
	{
		g_autoptr(GDateTime) s = venture_time_from_string("2026-09-25", NULL);
		g_autoptr(GDateTime) e = venture_time_from_string("2026-09-26", NULL);
		offsite = g_object_new(VENTURE_TYPE_EVENT, "organization-id", f->org, "name", "Offsite", "starts-at", s, "ends-at", e,
			"all-day", TRUE, "organizer-user-id", venture_entity_get_id(ben), NULL);
		save(f, offsite);
		theirs = g_object_new(VENTURE_TYPE_EVENT, "organization-id", f->org, "name", "Carol's review", "starts-at", s,
			"organizer-user-id", venture_entity_get_id(carol), NULL);
		save(f, theirs);
	}
	uid = venture_calendar_sync_planner_uid(weekly);
	href = g_strdup_printf("/calendars/ben/default/%s.ics", uid);
	{
		g_autofree gchar *other = venture_calendar_sync_planner_uid(offsite);
		offsite_href = g_strdup_printf("/calendars/ben/default/%s.ics", other);
	}

	/* Ben's two, not Carol's; written as what they are. */
	g_assert_cmpint(run_sync(f, a), ==, 2);
	g_assert_cmpint(venture_fake_caldav_client_get_puts(f->caldav), ==, 2);
	remote = venture_fake_caldav_client_get_remote(f->caldav, href);
	g_assert_nonnull(remote);
	g_assert_nonnull(strstr(remote, "SUMMARY:Stand-up\\, weekly"));
	g_assert_nonnull(strstr(remote, "LOCATION:Room 4"));
	g_assert_nonnull(strstr(remote, "RRULE:FREQ=WEEKLY;UNTIL=20261014T235959Z"));
	g_assert_nonnull(strstr(remote, "BEGIN:VALARM"));
	g_assert_nonnull(strstr(remote, "TRIGGER:-PT15M"));
	remote = venture_fake_caldav_client_get_remote(f->caldav, offsite_href);
	g_assert_nonnull(strstr(remote, "DTSTART;VALUE=DATE:20260925"));
	g_assert_nonnull(strstr(remote, "DTEND;VALUE=DATE:20260927"));
	g_assert_cmpint(count_type(f, "activity"), ==, 0);

	/* Nothing changed: nothing sent, nothing read back. */
	g_assert_cmpint(run_sync(f, a), ==, 0);
	g_assert_cmpint(venture_fake_caldav_client_get_puts(f->caldav), ==, 2);
	g_assert_cmpint(venture_fake_caldav_client_get_fetches(f->caldav), ==, 0);

	/* Edited on the phone: not read back, never an activity; the next
	 * change here replaces it under the server's new etag. */
	venture_fake_caldav_client_set_remote(f->caldav, href, "BEGIN:VCALENDAR\r\nBEGIN:VEVENT\r\nUID:x\r\nDTSTART:20260923T100000Z\r\nSUMMARY:Renamed on the phone\r\nEND:VEVENT\r\nEND:VCALENDAR\r\n");
	run_sync(f, a);
	g_assert_cmpint(count_type(f, "activity"), ==, 0);
	g_object_set(weekly, "name", "Stand-up", NULL);
	save(f, weekly);
	g_assert_cmpint(run_sync(f, a), ==, 1);
	g_assert_nonnull(strstr(venture_fake_caldav_client_get_remote(f->caldav, href), "SUMMARY:Stand-up\r\n"));

	/* Removed on the phone: it stays removed... */
	venture_fake_caldav_client_remove_remote(f->caldav, offsite_href);
	run_sync(f, a);
	run_sync(f, a);
	g_assert_null(venture_fake_caldav_client_get_remote(f->caldav, offsite_href));
	/* ...until the event changes here, when it comes back. */
	g_object_set(offsite, "location", "The lake", NULL);
	save(f, offsite);
	g_assert_cmpint(run_sync(f, a), ==, 1);
	g_assert_nonnull(strstr(venture_fake_caldav_client_get_remote(f->caldav, offsite_href), "LOCATION:The lake"));

	/* Cancelled here: the copy is cancelled there. */
	g_object_set(weekly, "status", VENTURE_EVENT_STATUS_CANCELLED, NULL);
	save(f, weekly);
	g_assert_cmpint(run_sync(f, a), ==, 1);
	g_assert_nonnull(strstr(venture_fake_caldav_client_get_remote(f->caldav, href), "STATUS:CANCELLED"));
	g_assert_cmpint(count_type(f, "activity"), ==, 0);
	(void)error;
}

/* Rule 2b: new and changed VEVENTs become meetings, idempotently by UID. */
static void test_pull(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) a = account(f, "VENTURE_CALDAV_SECRET");
	g_autoptr(VentureEntity) activity = NULL, again = NULL;
	g_autofree gchar *ics = remote_ics("abc-123@phone", "Dentist", "20260922T130000Z", "20260922T140000Z", "20260917T090000Z",
		"DESCRIPTION:Bring the\\, forms\\nSecond line\r\nRRULE:FREQ=WEEKLY\r\nBEGIN:VALARM\r\nTRIGGER:-PT10M\r\nEND:VALARM\r\n");
	g_autofree gchar *changed = NULL;
	g_autoptr(GError) error = NULL;
	(void)data;
	venture_fake_caldav_client_set_remote(f->caldav, "/calendars/ben/default/abc-123.ics", ics);
	g_assert_cmpint(run_sync(f, a), ==, 1);
	g_assert_cmpint(count_type(f, "activity"), ==, 1);
	activity = activity_by_subject(f, "Dentist");
	g_assert_nonnull(activity);
	{
		g_autoptr(GDateTime) starts = NULL, ends = NULL, due = NULL, expected = venture_time_from_string("2026-09-22T13:00:00Z", NULL);
		g_autofree gchar *owner = NULL, *body = NULL;
		gint kind, status, recurrence;
		g_object_get(activity, "kind", &kind, "owner", &owner, "starts-at", &starts, "ends-at", &ends, "due-at", &due, "status", &status, "body", &body, "recurrence", &recurrence, NULL);
		g_assert_cmpint(kind, ==, VENTURE_ACTIVITY_KIND_MEETING);
		g_assert_cmpstr(owner, ==, "ben");
		g_assert_true(g_date_time_equal(starts, expected));
		g_assert_true(g_date_time_equal(due, expected));
		g_assert_cmpint(g_date_time_difference(ends, starts), ==, G_TIME_SPAN_HOUR);
		g_assert_cmpint(status, ==, VENTURE_ACTIVITY_STATUS_PLANNED);
		g_assert_cmpstr(body, ==, "Bring the, forms\nSecond line");
		/* The RRULE is the calendar's to expand: it does not become a local recurrence, which completion would duplicate. */
		g_assert_cmpint(recurrence, ==, VENTURE_ACTIVITY_RECURRENCE_NONE);
	}
	/* The pulled event is not pushed back, and a rerun creates nothing. */
	g_assert_cmpint(venture_fake_caldav_client_get_puts(f->caldav), ==, 0);
	g_assert_cmpint(run_sync(f, a), ==, 0);
	g_assert_cmpint(count_type(f, "activity"), ==, 1);
	g_assert_cmpint(venture_fake_caldav_client_get_fetches(f->caldav), ==, 1);
	/* The same UID changed on the server updates the one activity. */
	changed = remote_ics("abc-123@phone", "Dentist (moved)", "20260923T130000Z", "20260923T140000Z", "20260917T100000Z", NULL);
	venture_fake_caldav_client_set_remote(f->caldav, "/calendars/ben/default/abc-123.ics", changed);
	g_assert_cmpint(run_sync(f, a), ==, 1);
	g_assert_cmpint(count_type(f, "activity"), ==, 1);
	again = activity_by_subject(f, "Dentist (moved)");
	g_assert_nonnull(again);
	g_assert_cmpint(venture_entity_get_id(again), ==, venture_entity_get_id(activity));
	g_assert_cmpint(venture_fake_caldav_client_get_puts(f->caldav), ==, 0);
	g_assert_cmpint(run_sync(f, a), ==, 0);
	/* Moved on the server (same UID, new path): the same activity follows it; nothing is cancelled or duplicated. */
	venture_fake_caldav_client_remove_remote(f->caldav, "/calendars/ben/default/abc-123.ics");
	g_free(changed);
	changed = remote_ics("abc-123@phone", "Dentist (moved again)", "20260924T130000Z", "20260924T140000Z", "20260917T110000Z", NULL);
	venture_fake_caldav_client_set_remote(f->caldav, "/calendars/ben/default/renamed.ics", changed);
	g_assert_cmpint(run_sync(f, a), ==, 1);
	g_assert_cmpint(count_type(f, "activity"), ==, 1);
	g_assert_cmpint(count_type(f, "calendar_event"), ==, 1);
	g_clear_object(&again);
	again = activity_by_subject(f, "Dentist (moved again)");
	g_assert_nonnull(again);
	{
		gint status;
		g_object_get(again, "status", &status, NULL);
		g_assert_cmpint(status, ==, VENTURE_ACTIVITY_STATUS_PLANNED);
	}
	g_assert_cmpint(run_sync(f, a), ==, 0);
	/* Done here: a later calendar change neither reopens it nor rewrites it, and leaves no note. */
	{
		g_autoptr(VentureEntity) acted = venture_activity_service_act(venture_database_get_activity_service(f->db), again, "complete", NULL, NULL, &error);
		g_autoptr(VentureEntity) kept = NULL;
		g_autoptr(GPtrArray) notes = NULL;
		g_autofree gchar *subject = NULL;
		gint status;
		g_assert_no_error(error);
		g_assert_nonnull(acted);
		g_free(changed);
		changed = remote_ics("abc-123@phone", "Dentist (after done)", "20260925T130000Z", "20260925T140000Z", "20991231T000000Z", NULL);
		venture_fake_caldav_client_set_remote(f->caldav, "/calendars/ben/default/renamed.ics", changed);
		g_assert_cmpint(run_sync(f, a), ==, 1);
		kept = venture_database_get(f->db, VENTURE_TYPE_ACTIVITY, venture_entity_get_id(again), NULL);
		g_object_get(kept, "subject", &subject, "status", &status, NULL);
		g_assert_cmpstr(subject, ==, "Dentist (moved again)");
		g_assert_cmpint(status, ==, VENTURE_ACTIVITY_STATUS_DONE);
		notes = timeline_notes(f, kept);
		g_assert_cmpuint(notes->len, ==, 0);
		g_assert_cmpint(run_sync(f, a), ==, 0);
	}
}

/* Rule 2c: a deletion on either side cancels the other side; nothing is deleted. */
static void test_deletions_cancel(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) a = account(f, "VENTURE_CALDAV_SECRET");
	g_autoptr(VentureEntity) pulled = NULL, pushed = NULL, dropped = NULL;
	g_autofree gchar *ics = remote_ics("gone@phone", "Vanishing", "20260922T130000Z", "20260922T140000Z", "20260917T090000Z", NULL);
	g_autofree gchar *href = NULL;
	g_autoptr(GError) error = NULL;
	gint status;
	(void)data;
	venture_fake_caldav_client_set_remote(f->caldav, "/calendars/ben/default/gone.ics", ics);
	pushed = meeting(f, "ben", "Ours", "2026-09-24T14:00:00Z", "2026-09-24T15:00:00Z");
	dropped = meeting(f, "ben", "Deleted here", "2026-09-25T14:00:00Z", "2026-09-25T15:00:00Z");
	g_assert_cmpint(run_sync(f, a), ==, 3);
	pulled = activity_by_subject(f, "Vanishing");
	g_assert_nonnull(pulled);
	/* Removed on the server: the activity is cancelled, still there, with a note. */
	venture_fake_caldav_client_remove_remote(f->caldav, "/calendars/ben/default/gone.ics");
	g_assert_cmpint(run_sync(f, a), ==, 1);
	g_clear_object(&pulled);
	pulled = activity_by_subject(f, "Vanishing");
	g_assert_nonnull(pulled);
	g_assert_false(venture_entity_is_deleted(pulled));
	g_object_get(pulled, "status", &status, NULL);
	g_assert_cmpint(status, ==, VENTURE_ACTIVITY_STATUS_CANCELLED);
	{
		g_autoptr(GPtrArray) notes = timeline_notes(f, pulled);
		g_assert_cmpuint(notes->len, ==, 1);
	}
	g_assert_cmpint(run_sync(f, a), ==, 0);
	/* Cancelled here: the calendar copy becomes STATUS:CANCELLED rather than disappearing. */
	{
		g_autoptr(VentureEntity) acted = venture_activity_service_act(venture_database_get_activity_service(f->db), pushed, "cancel", NULL, NULL, &error);
		g_assert_no_error(error);
		g_assert_nonnull(acted);
	}
	href = g_strdup_printf("/calendars/ben/default/%s@venture.ics", venture_entity_get_uuid(pushed));
	g_assert_cmpint(run_sync(f, a), ==, 1);
	g_assert_nonnull(venture_fake_caldav_client_get_remote(f->caldav, href));
	g_assert_nonnull(strstr(venture_fake_caldav_client_get_remote(f->caldav, href), "STATUS:CANCELLED"));
	/* Deleted here (soft): the same, once. */
	g_assert_true(venture_database_delete(f->db, dropped, NULL, &error));
	g_assert_no_error(error);
	g_free(href);
	href = g_strdup_printf("/calendars/ben/default/%s@venture.ics", venture_entity_get_uuid(dropped));
	g_assert_cmpint(run_sync(f, a), ==, 1);
	g_assert_nonnull(strstr(venture_fake_caldav_client_get_remote(f->caldav, href), "STATUS:CANCELLED"));
	g_assert_cmpint(run_sync(f, a), ==, 0);
}

/* Rule 3: changed on both sides, the later modification wins and the loser is noted. */
static void test_conflict_last_modified_wins(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) a = account(f, "VENTURE_CALDAV_SECRET");
	g_autoptr(VentureEntity) m = meeting(f, "ben", "Local title", "2026-09-21T14:00:00Z", "2026-09-21T15:00:00Z");
	g_autofree gchar *uid = venture_calendar_sync_event_uid(m);
	g_autofree gchar *href = g_strdup_printf("/calendars/ben/default/%s.ics", uid);
	g_autofree gchar *newer = NULL, *older = NULL;
	(void)data;
	g_assert_cmpint(run_sync(f, a), ==, 1);
	/* Both move; the calendar's LAST-MODIFIED is far later than the local edit. */
	g_object_set(m, "subject", "Local edit", NULL);
	save(f, m);
	newer = remote_ics(uid, "Remote edit", "20260921T140000Z", "20260921T150000Z", "20991231T000000Z", NULL);
	venture_fake_caldav_client_set_remote(f->caldav, href, newer);
	g_assert_cmpint(run_sync(f, a), ==, 1);
	{
		g_autoptr(VentureEntity) now = venture_database_get(f->db, VENTURE_TYPE_ACTIVITY, venture_entity_get_id(m), NULL);
		g_autoptr(GPtrArray) notes = timeline_notes(f, m);
		g_autofree gchar *subject = NULL, *diff = NULL;
		g_object_get(now, "subject", &subject, NULL);
		g_assert_cmpstr(subject, ==, "Remote edit");
		g_assert_cmpuint(notes->len, ==, 1);
		g_object_get(g_ptr_array_index(notes, 0), "diff", &diff, NULL);
		g_assert_nonnull(strstr(diff, "Local edit"));
		g_assert_nonnull(strstr(diff, "\"note\""));
	}
	g_assert_cmpint(venture_fake_caldav_client_get_puts(f->caldav), ==, 1);
	g_assert_cmpint(run_sync(f, a), ==, 0);
	/* Both move again; this time the calendar copy is older than the local edit, so ours wins and is pushed. */
	{
		g_autoptr(VentureEntity) fresh = venture_database_get(f->db, VENTURE_TYPE_ACTIVITY, venture_entity_get_id(m), NULL);
		g_object_set(fresh, "subject", "Local wins", NULL);
		save(f, fresh);
	}
	older = remote_ics(uid, "Stale remote", "20260921T140000Z", "20260921T150000Z", "20000101T000000Z", NULL);
	venture_fake_caldav_client_set_remote(f->caldav, href, older);
	g_assert_cmpint(run_sync(f, a), ==, 1);
	g_assert_nonnull(strstr(venture_fake_caldav_client_get_remote(f->caldav, href), "SUMMARY:Local wins"));
	{
		g_autoptr(VentureEntity) now = venture_database_get(f->db, VENTURE_TYPE_ACTIVITY, venture_entity_get_id(m), NULL);
		g_autoptr(GPtrArray) notes = timeline_notes(f, m);
		g_autofree gchar *subject = NULL, *diff = NULL;
		g_object_get(now, "subject", &subject, NULL);
		g_assert_cmpstr(subject, ==, "Local wins");
		g_assert_cmpuint(notes->len, ==, 2);
		g_object_get(g_ptr_array_index(notes, 1), "diff", &diff, NULL);
		g_assert_nonnull(strstr(diff, "Stale remote"));
	}
	g_assert_cmpint(run_sync(f, a), ==, 0);
}

/* The iCalendar reader and writer: folding, TZID, escapes, all-day dates. */
static void test_icalendar(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureICalEvent) event = venture_ical_event_parse(
		"BEGIN:VCALENDAR\r\nBEGIN:VTIMEZONE\r\nTZID:America/Chicago\r\nEND:VTIMEZONE\r\nBEGIN:VEVENT\r\nUID:x1\r\n"
		"DTSTART;TZID=America/Chicago:20260921T090000\r\nDTEND;TZID=America/Chicago:20260921T093000\r\n"
		"SUMMARY:A very long summary that the writer will certainly have to fold across more than one\r\n  line of seventy-five octets\r\n"
		"END:VEVENT\r\nEND:VCALENDAR\r\n", &error);
	g_autoptr(VentureICalEvent) day = NULL, none = NULL, back = NULL;
	g_autofree gchar *text = NULL;
	g_autoptr(GDateTime) expected = venture_time_from_string("2026-09-21T14:00:00Z", NULL);
	g_assert_no_error(error);
	g_assert_nonnull(event);
	g_assert_true(g_date_time_equal(event->starts, expected));
	g_assert_cmpstr(event->summary, ==, "A very long summary that the writer will certainly have to fold across more than one line of seventy-five octets");
	day = venture_ical_event_parse("BEGIN:VCALENDAR\nBEGIN:VEVENT\nUID:d1\nDTSTART;VALUE=DATE:20260922\nSUMMARY:Holiday\nEND:VEVENT\nEND:VCALENDAR\n", &error);
	g_assert_no_error(error);
	g_assert_true(day->all_day);
	g_assert_cmpint(g_date_time_difference(day->ends, day->starts), ==, G_TIME_SPAN_DAY);
	none = venture_ical_event_parse("BEGIN:VCALENDAR\r\nBEGIN:VTODO\r\nUID:t\r\nEND:VTODO\r\nEND:VCALENDAR\r\n", &error);
	g_assert_null(none);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND);
	g_clear_error(&error);
	text = venture_ical_event_format(event, expected);
	back = venture_ical_event_parse(text, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(back->summary, ==, event->summary);
	g_assert_true(g_date_time_equal(back->starts, event->starts));
	g_assert_nonnull(strstr(text, "DTSTART:20260921T140000Z\r\n"));
	g_assert_nonnull(strstr(text, "\r\n "));
}

/* A lone 0xEE is a 3-byte lead. g_utf8_next_char() would step past the
 * NUL and copy whatever follows into the folded line. The writer has to
 * turn that into U+FFFD and stop at the property. */
static void
test_icalendar_invalid_utf8(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureICalEvent) event = NULL;
	g_autofree gchar *text = NULL;
	const gchar *uid_line;
	const gchar *crlf;
	const gchar *end;
	static const gchar replacement[] = "UID:\xef\xbf\xbd";

	event = venture_ical_event_parse("BEGIN:VEVENT\nUID:\xee\nDTSTART:20260924", &error);
	g_assert_no_error(error);
	g_assert_nonnull(event);
	text = venture_ical_event_format(event, event->starts);
	g_assert_nonnull(text);
	g_assert_true(g_utf8_validate(text, -1, NULL));
	g_assert_true(g_str_has_suffix(text, "\r\n"));
	uid_line = strstr(text, "UID:");
	g_assert_nonnull(uid_line);
	crlf = strstr(uid_line, "\r\n");
	g_assert_nonnull(crlf);
	g_assert_cmpuint((guint)(crlf - uid_line), ==, (guint)strlen(replacement));
	g_assert_cmpint(memcmp(uid_line, replacement, strlen(replacement)), ==, 0);
	end = strstr(text, "END:VCALENDAR\r\n");
	g_assert_nonnull(end);
	g_assert_cmpuint((guint)(end - text) + (guint)strlen("END:VCALENDAR\r\n"), ==, (guint)strlen(text));
}

/* The invalid lead is octet 75 of SUMMARY (the name, the colon, 66 ASCII
 * bytes, then 0xEE). That is the fold boundary, and it is also the last
 * byte of the value, so an unclamped step reads past the line. */
static void
test_icalendar_invalid_utf8_at_fold(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureICalEvent) event = NULL;
	g_autoptr(GString) input = NULL;
	g_autofree gchar *text = NULL;
	const gchar *summary;
	const gchar *crlf;
	const gchar *end;
	guint i;

	input = g_string_new("BEGIN:VEVENT\nUID:fold-boundary\nSUMMARY:");
	for (i = 0; i < 66; i++)
		g_string_append_c(input, 'A');
	g_string_append_c(input, '\xee');
	g_string_append(input, "\nDTSTART:20260924");
	event = venture_ical_event_parse(input->str, &error);
	g_assert_no_error(error);
	g_assert_nonnull(event);
	text = venture_ical_event_format(event, event->starts);
	g_assert_nonnull(text);
	g_assert_true(g_utf8_validate(text, -1, NULL));
	g_assert_true(g_str_has_suffix(text, "\r\n"));
	summary = strstr(text, "SUMMARY:");
	g_assert_nonnull(summary);
	crlf = strstr(summary, "\r\n");
	g_assert_nonnull(crlf);
	g_assert_null(memchr(summary, '\xee', (gsize)(crlf - summary)));
	g_assert_nonnull(strstr(text, "\r\n \xef\xbf\xbd\r\n"));
	end = strstr(text, "END:VCALENDAR\r\n");
	g_assert_nonnull(end);
	g_assert_cmpuint((guint)(end - text) + (guint)strlen("END:VCALENDAR\r\n"), ==, (guint)strlen(text));
}

/* A DATE whose year is below 1000 must come back as the same day.
 * g_date_time_format()'s %Y does not zero-pad, so 03130603 was written
 * 3130603 and the parser refused it. */
static void
assert_date_roundtrip(const gchar *text, gint year, gint month, gint day)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureICalEvent) event = NULL;
	g_autoptr(VentureICalEvent) back = NULL;
	g_autofree gchar *written = NULL;
	gchar padded[9];

	event = venture_ical_event_parse(text, &error);
	g_assert_no_error(error);
	g_assert_nonnull(event);
	g_assert_cmpint(g_date_time_get_year(event->starts), ==, year);
	g_assert_cmpint(g_date_time_get_month(event->starts), ==, month);
	g_assert_cmpint(g_date_time_get_day_of_month(event->starts), ==, day);
	written = venture_ical_event_format_dates(event, event->starts);
	g_assert_nonnull(written);
	back = venture_ical_event_parse(written, &error);
	g_assert_no_error(error);
	g_assert_nonnull(back);
	g_assert_true(g_date_time_equal(back->starts, event->starts));
	g_assert_cmpint(g_date_time_get_year(back->starts), ==, year);
	g_assert_cmpint(g_date_time_get_month(back->starts), ==, month);
	g_assert_cmpint(g_date_time_get_day_of_month(back->starts), ==, day);
	g_snprintf(padded, sizeof(padded), "%04d%02d%02d", year, month, day);
	g_assert_nonnull(strstr(written, padded));
}

static void test_icalendar_year_pad(void)
{
	assert_date_roundtrip("BEGIN:VEVENT\nUID:S\nDTSTART:03130603", 313, 6, 3);
	assert_date_roundtrip("BEGIN:VEVENT\nUID:x\nDTSTART:02260923", 226, 9, 23);
}

/* Year 9 is four digits in both a DATE and a UTC DATE-TIME. */
static void test_icalendar_year_nine(void)
{
	g_autoptr(VentureICalEvent) event = venture_ical_event_new();
	g_autoptr(GDateTime) when = g_date_time_new_utc(9, 1, 1, 0, 0, 0.0);
	g_autofree gchar *dates = NULL;
	g_autofree gchar *timed = NULL;
	g_autofree gchar *plain = NULL;
	g_autofree gchar *utc = NULL;

	g_assert_nonnull(when);
	plain = venture_icalendar_format_date(when);
	utc = venture_icalendar_format_utc(when);
	g_assert_cmpstr(plain, ==, "00090101");
	g_assert_cmpstr(utc, ==, "00090101T000000Z");
	event->uid = g_strdup("y9");
	event->starts = g_date_time_ref(when);
	event->all_day = TRUE;
	dates = venture_ical_event_format_dates(event, when);
	timed = venture_ical_event_format(event, when);
	g_assert_nonnull(dates);
	g_assert_nonnull(timed);
	g_assert_nonnull(strstr(dates, "DTSTART;VALUE=DATE:00090101"));
	g_assert_nonnull(strstr(timed, "DTSTART:00090101T000000Z"));
	g_assert_nonnull(strstr(timed, "DTSTAMP:00090101T000000Z"));
}

/* The activity export writes DTSTART through calendar_date(). An hour
 * past midnight stays an instant, so the stored year is the ISO form. */
static void test_activity_year_pad(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) row = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *ics = NULL;

	(void)data;
	row = meeting(f, "ben", "Year nine", "0009-01-01T01:00:00Z", "0009-01-01T02:00:00Z");
	ics = venture_activity_service_calendar(venture_database_get_activity_service(f->db), f->org, "ben", &error);
	g_assert_no_error(error);
	g_assert_nonnull(ics);
	g_assert_nonnull(strstr(ics, "DTSTART:00090101T010000Z\r\n"));
	g_assert_nonnull(strstr(ics, "DTEND:00090101T020000Z\r\n"));
}

/* Planner RRULE UNTIL is a DATE plus T235959Z. Year 313 must stay four digits. */
static void test_planner_until_year_pad(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) account_row = NULL;
	g_autoptr(VentureEntity) ben = NULL;
	g_autoptr(VentureEntity) weekly = NULL;
	g_autoptr(GDateTime) starts = NULL;
	g_autoptr(GDateTime) until = NULL;
	g_autofree gchar *uid = NULL;
	g_autofree gchar *href = NULL;
	const gchar *remote;

	(void)data;
	account_row = account(f, "VENTURE_CALDAV_SECRET");
	ben = g_object_new(VENTURE_TYPE_USER, "username", "ben", "role", VENTURE_USER_ROLE_OWNER, "active", TRUE, NULL);
	save(f, ben);
	starts = g_date_time_new_utc(313, 6, 3, 1, 0, 0.0);
	until = g_date_time_new_utc(313, 6, 10, 0, 0, 0.0);
	g_assert_nonnull(starts);
	g_assert_nonnull(until);
	weekly = g_object_new(VENTURE_TYPE_EVENT, "organization-id", f->org, "name", "Old",
		"starts-at", starts, "recurrence", VENTURE_EVENT_RECURRENCE_WEEKLY, "recurs-until", until,
		"organizer-user-id", venture_entity_get_id(ben), NULL);
	save(f, weekly);
	uid = venture_calendar_sync_planner_uid(weekly);
	href = g_strdup_printf("/calendars/ben/default/%s.ics", uid);
	g_assert_cmpint(run_sync(f, account_row), ==, 1);
	remote = venture_fake_caldav_client_get_remote(f->caldav, href);
	g_assert_nonnull(remote);
	g_assert_nonnull(strstr(remote, "RRULE:FREQ=WEEKLY;UNTIL=03130610T235959Z"));
}

/* Rule 4: the scheduling link offers free slots in the owner's zone and refuses a double booking. */
static VentureEntity *page(Fixture *f)
{
	VentureEntity *p = g_object_new(VENTURE_TYPE_BOOKING_PAGE, "organization-id", f->org, "title", "Intro call", "slug", "ben-intro", "owner", "ben",
		"duration-minutes", (gint64)30, "buffer-minutes", (gint64)0, "timezone", "America/Chicago",
		"availability", "{\"mon\":\"09:00-10:00\",\"tue\":\"09:00-09:30\"}", "horizon-days", (gint64)2, "active", TRUE, NULL);
	save(f, p);
	return p;
}
static void test_booking_slots(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) p = page(f);
	g_autoptr(VentureEntity) busy = NULL;
	g_autoptr(GDateTime) now = venture_time_from_string("2026-09-21T12:00:00Z", NULL); /* Monday 07:00 in Chicago */
	g_autoptr(JsonNode) slots = NULL;
	g_autoptr(GError) error = NULL;
	JsonArray *array;
	(void)data;
	slots = venture_booking_service_slots(f->booking, p, now, &error);
	g_assert_no_error(error);
	array = json_node_get_array(slots);
	/* Monday 09:00 and 09:30 CDT, Tuesday 09:00 CDT. */
	g_assert_cmpuint(json_array_get_length(array), ==, 3);
	g_assert_cmpstr(venture_json_object_get_string(json_array_get_object_element(array, 0), "start", ""), ==, "2026-09-21T14:00:00Z");
	g_assert_cmpstr(venture_json_object_get_string(json_array_get_object_element(array, 1), "start", ""), ==, "2026-09-21T14:30:00Z");
	g_assert_cmpstr(venture_json_object_get_string(json_array_get_object_element(array, 2), "start", ""), ==, "2026-09-22T14:00:00Z");
	g_assert_nonnull(strstr(venture_json_object_get_string(json_array_get_object_element(array, 0), "label", ""), "09:00"));
	/* A synced or planned meeting of the owner blocks its slot; a buffer widens it. */
	busy = meeting(f, "ben", "Blocked", "2026-09-21T14:00:00Z", "2026-09-21T14:30:00Z");
	g_clear_pointer(&slots, json_node_unref);
	slots = venture_booking_service_slots(f->booking, p, now, &error);
	g_assert_cmpuint(json_array_get_length(json_node_get_array(slots)), ==, 2);
	g_assert_cmpstr(venture_json_object_get_string(json_array_get_object_element(json_node_get_array(slots), 0), "start", ""), ==, "2026-09-21T14:30:00Z");
	g_object_set(p, "buffer-minutes", (gint64)15, NULL);
	save(f, p);
	g_clear_pointer(&slots, json_node_unref);
	slots = venture_booking_service_slots(f->booking, p, now, &error);
	g_assert_cmpuint(json_array_get_length(json_node_get_array(slots)), ==, 1);
	g_assert_cmpstr(venture_json_object_get_string(json_array_get_object_element(json_node_get_array(slots), 0), "start", ""), ==, "2026-09-22T14:00:00Z");
	/* Someone else's meeting does not block Ben. */
	g_object_set(p, "buffer-minutes", (gint64)0, NULL);
	save(f, p);
	{
		g_autoptr(VentureEntity) theirs = meeting(f, "someone-else", "Theirs", "2026-09-22T14:00:00Z", "2026-09-22T14:30:00Z");
		g_clear_pointer(&slots, json_node_unref);
		slots = venture_booking_service_slots(f->booking, p, now, &error);
		g_assert_cmpuint(json_array_get_length(json_node_get_array(slots)), ==, 2);
	}
}
static void test_booking_bound_ignores_tasks(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) booking_page = page(f);
	g_autoptr(GDateTime) now = venture_time_from_string("2026-09-21T12:00:00Z", NULL);
	g_autoptr(JsonNode) slots = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *sql = NULL;
	(void)data;
	/* These valid task rows must be narrowed out before the 10,000-row
	 * availability bound, rather than refused and then ignored in C. */
	sql = g_strdup_printf("WITH RECURSIVE numbers(n) AS (SELECT 1 UNION ALL SELECT n+1 FROM numbers WHERE n<10001) INSERT INTO activities(uuid, subject, owner, organization_id, kind, status, version) SELECT 'bounded-task-' || CAST(n AS TEXT), 'Unscheduled task', 'ben', %" G_GINT64_FORMAT ", 'task', 'planned', 1 FROM numbers", f->org);
	g_assert_true(venture_database_execute(f->db, sql, NULL, &error)); g_assert_no_error(error);
	slots = venture_booking_service_slots(f->booking, booking_page, now, &error); g_assert_no_error(error); g_assert_nonnull(slots);
	g_assert_cmpuint(json_array_get_length(json_node_get_array(slots)), ==, 3);
}

static void test_booking_invoiced_job_overlap(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) p = page(f), job = NULL, booked = NULL;
	g_autoptr(VentureCompany) company = venture_company_new();
	g_autoptr(VentureInvoice) invoice = venture_invoice_new();
	g_autoptr(GDateTime) now = venture_time_from_string("2026-09-21T12:00:00Z", NULL);
	g_autoptr(GDateTime) start = venture_time_from_string("2026-09-21T14:00:00Z", NULL);
	g_autoptr(GDateTime) end = venture_time_from_string("2026-09-21T15:00:00Z", NULL);
	g_autoptr(JsonNode) slots = NULL;
	g_autoptr(GError) error = NULL;
	(void)data;
	slots = venture_booking_service_slots(f->booking, p, now, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(json_array_get_length(json_node_get_array(slots)), ==, 3);
	g_object_set(company, "name", "Example Daycare", NULL);
	venture_entity_set_organization_id(VENTURE_ENTITY(company), f->org);
	save(f, VENTURE_ENTITY(company));
	venture_entity_set_organization_id(VENTURE_ENTITY(invoice), f->org);
	g_object_set(invoice, "number", "INV-MISO", "company-id",
		venture_entity_get_id(VENTURE_ENTITY(company)), NULL);
	save(f, VENTURE_ENTITY(invoice));
	job = g_object_new(VENTURE_TYPE_JOB, "organization-id", f->org,
		"title", "Miso daycare", "company-id", venture_entity_get_id(VENTURE_ENTITY(company)),
		"window-start", start, "window-end", end, "status", VENTURE_JOB_BOOKED,
		"invoice-id", venture_entity_get_id(VENTURE_ENTITY(invoice)), NULL);
	save(f, job);
	g_clear_pointer(&slots, json_node_unref);
	slots = venture_booking_service_slots(f->booking, p, now, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(json_array_get_length(json_node_get_array(slots)), ==, 1);
	g_assert_cmpstr(venture_json_object_get_string(json_array_get_object_element(json_node_get_array(slots), 0), "start", ""), ==, "2026-09-22T14:00:00Z");
	booked = venture_booking_service_book(f->booking, p, "2026-09-21T14:00:00Z",
		"Visitor", "visitor@example.test", NULL, now, NULL, &error);
	g_assert_null(booked);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT);
	g_clear_error(&error);
	booked = venture_booking_service_book(f->booking, p, "2026-09-21T14:30:00Z",
		"Visitor", "visitor@example.test", NULL, now, NULL, &error);
	g_assert_null(booked);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT);
	g_assert_cmpint(count_type(f, "contact"), ==, 1);
	g_assert_cmpint(count_type(f, "activity"), ==, 0);
	g_clear_error(&error);
	/* Invoicing the same scheduled work must not reopen its sold hours. */
	g_object_set(job, "status", VENTURE_JOB_INVOICED, NULL);
	save(f, job);
	g_clear_pointer(&slots, json_node_unref);
	slots = venture_booking_service_slots(f->booking, p, now, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(json_array_get_length(json_node_get_array(slots)), ==, 1);
	/* Cancelling releases the window. An open-ended scheduled job blocks the
	 * first slot for one booking duration, without any technician row. */
	g_object_set(job, "status", VENTURE_JOB_CANCELLED, NULL);
	save(f, job);
	g_clear_pointer(&slots, json_node_unref);
	slots = venture_booking_service_slots(f->booking, p, now, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(json_array_get_length(json_node_get_array(slots)), ==, 3);
	g_object_set(job, "status", VENTURE_JOB_BOOKED, "window-end", NULL, NULL);
	save(f, job);
	g_clear_pointer(&slots, json_node_unref);
	slots = venture_booking_service_slots(f->booking, p, now, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(json_array_get_length(json_node_get_array(slots)), ==, 2);
	g_assert_cmpstr(venture_json_object_get_string(json_array_get_object_element(json_node_get_array(slots), 0), "start", ""), ==, "2026-09-21T14:30:00Z");
}


static void test_booking_job_without_reservation(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) p = page(f), job = NULL, refused = NULL;
	g_autoptr(VentureCompany) company = venture_company_new();
	g_autoptr(GDateTime) now = venture_time_from_string("2026-09-21T12:00:00Z", NULL);
	g_autoptr(GDateTime) start = venture_time_from_string("2026-09-21T14:00:00Z", NULL);
	g_autoptr(GDateTime) end = venture_time_from_string("2026-09-21T14:30:00Z", NULL);
	g_autoptr(JsonNode) slots = NULL;
	g_autoptr(GError) error = NULL;
	(void)data;
	g_object_set(company, "name", "Example Company", NULL);
	venture_entity_set_organization_id(VENTURE_ENTITY(company), f->org);
	save(f, VENTURE_ENTITY(company));
	job = g_object_new(VENTURE_TYPE_JOB, "organization-id", f->org, "title", "Scheduled work",
		"company-id", venture_entity_get_id(VENTURE_ENTITY(company)),
		"window-start", start, "window-end", end, NULL);
	save(f, job);
	g_assert_cmpint(count_type(f, "booking_reservation"), ==, 0);
	slots = venture_booking_service_slots(f->booking, p, now, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(json_array_get_length(json_node_get_array(slots)), ==, 2);
	g_assert_cmpstr(venture_json_object_get_string(json_array_get_object_element(json_node_get_array(slots), 0), "start", ""), ==, "2026-09-21T14:30:00Z");
	refused = venture_booking_service_book(f->booking, p, "2026-09-21T14:00:00Z", "Guest", "guest@example.test", NULL, now, NULL, &error);
	g_assert_null(refused);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT);
	g_clear_error(&error);
	g_assert_cmpint(count_type(f, "booking_reservation"), ==, 0);
	g_object_set(job, "status", VENTURE_JOB_CANCELLED, NULL);
	save(f, job);
	g_clear_pointer(&slots, json_node_unref);
	slots = venture_booking_service_slots(f->booking, p, now, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(json_array_get_length(json_node_get_array(slots)), ==, 3);
}


static void test_booking_books_and_refuses_double(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) p = page(f);
	g_autoptr(VentureEntity) booked = NULL, dup = NULL, second = NULL, off = NULL;
	g_autoptr(GDateTime) now = venture_time_from_string("2026-09-21T12:00:00Z", NULL);
	g_autoptr(GError) error = NULL;
	(void)data;
	booked = venture_booking_service_book(f->booking, p, "2026-09-21T14:00:00Z", "Grace", "Grace+x@Hopper.test", "Talk about billing", now, NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(booked);
	{
		g_autoptr(GDateTime) starts = NULL, ends = NULL, expected = venture_time_from_string("2026-09-21T14:00:00Z", NULL);
		g_autoptr(VentureEntity) contact = NULL;
		g_autofree gchar *owner = NULL, *subject = NULL, *email = NULL, *body = NULL;
		gint kind, status;
		gint64 contact_id = 0;
		g_object_get(booked, "kind", &kind, "status", &status, "owner", &owner, "subject", &subject, "starts-at", &starts, "ends-at", &ends, "contact-id", &contact_id, "body", &body, NULL);
		g_assert_cmpint(kind, ==, VENTURE_ACTIVITY_KIND_MEETING);
		g_assert_cmpint(status, ==, VENTURE_ACTIVITY_STATUS_PLANNED);
		g_assert_cmpstr(owner, ==, "ben");
		g_assert_cmpstr(subject, ==, "Intro call with Grace");
		g_assert_true(g_date_time_equal(starts, expected));
		g_assert_cmpint(g_date_time_difference(ends, starts), ==, 30 * G_TIME_SPAN_MINUTE);
		g_assert_nonnull(strstr(body, "Talk about billing"));
		g_assert_cmpint(contact_id, >, 0);
		contact = venture_database_get(f->db, VENTURE_TYPE_CONTACT, contact_id, NULL);
		g_object_get(contact, "email", &email, NULL);
		g_assert_cmpstr(email, ==, "grace+x@hopper.test");
		g_assert_cmpint(count_type(f, "contact"), ==, 2);
	}
	/* The same slot again is refused, and nothing is written. */
	dup = venture_booking_service_book(f->booking, p, "2026-09-21T14:00:00Z", "Linus", "linus@example.test", NULL, now, NULL, &error);
	g_assert_null(dup);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT);
	g_clear_error(&error);
	g_assert_cmpint(count_type(f, "contact"), ==, 2);
	g_assert_cmpint(count_type(f, "activity"), ==, 1);
	/* A time that was never offered is refused too. */
	off = venture_booking_service_book(f->booking, p, "2026-09-21T14:10:00Z", "Linus", "linus@example.test", NULL, now, NULL, &error);
	g_assert_null(off);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT);
	g_clear_error(&error);
	/* An existing contact is found by normalised email, the way leads deduplicate. */
	second = venture_booking_service_book(f->booking, p, "2026-09-21T14:30:00Z", "Ada L", "ada@example.test", NULL, now, NULL, &error);
	g_assert_no_error(error);
	{
		gint64 contact_id = 0;
		g_object_get(second, "contact-id", &contact_id, NULL);
		g_assert_cmpint(contact_id, ==, f->contact);
	}
	g_assert_cmpint(count_type(f, "contact"), ==, 2);
	g_assert_cmpint(count_type(f, "activity"), ==, 2);
	/* Missing name or email is a validation refusal. */
	g_clear_object(&off);
	off = venture_booking_service_book(f->booking, p, "2026-09-22T14:00:00Z", "", "x@example.test", NULL, now, NULL, &error);
	g_assert_null(off);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
	g_clear_error(&error);
	off = venture_booking_service_book(f->booking, p, "2026-09-22T14:00:00Z", "X", "not-an-address", NULL, now, NULL, &error);
	g_assert_null(off);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
	g_clear_error(&error);
	/* Public input is bounded: an oversized name or notes is refused before anything is written. */
	{
		g_autofree gchar *huge = g_strnfill(4001, 'n');
		off = venture_booking_service_book(f->booking, p, "2026-09-22T14:00:00Z", huge, "x@example.test", NULL, now, NULL, &error);
		g_assert_null(off);
		g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
		g_clear_error(&error);
		off = venture_booking_service_book(f->booking, p, "2026-09-22T14:00:00Z", "X", "x@example.test", huge, now, NULL, &error);
		g_assert_null(off);
		g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
		g_clear_error(&error);
		g_assert_cmpint(count_type(f, "activity"), ==, 2);
		g_assert_cmpint(count_type(f, "contact"), ==, 2);
	}
	/* An inactive page is not found by its slug. */
	g_object_set(p, "active", FALSE, NULL);
	save(f, p);
	g_assert_null(venture_booking_service_find_page(f->booking, "ben-intro", &error));
	g_assert_no_error(error);
}

/* Capacity belongs to the target and is re-read at the booking boundary:
 * two stale callers cannot consume the same last seat. */
static void test_booking_capacity(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) p = page(f), first = NULL, second = NULL, refused = NULL, changed = NULL;
	g_autoptr(GDateTime) now = venture_time_from_string("2026-09-21T12:00:00Z", NULL);
	g_autoptr(GError) error = NULL;
	(void)data;
	g_assert_nonnull(g_object_class_find_property(G_OBJECT_GET_CLASS(p), "capacity"));
	g_object_set(p, "capacity", (gint64)2, NULL); save(f, p);
	first = venture_booking_service_book(f->booking, p, "2026-09-21T14:00:00Z", "First", "first@example.test", NULL, now, NULL, &error);
	g_assert_no_error(error); g_assert_nonnull(first);
	second = venture_booking_service_book(f->booking, p, "2026-09-21T14:00:00Z", "Second", "second@example.test", NULL, now, NULL, &error);
	g_assert_no_error(error); g_assert_nonnull(second);
	refused = venture_booking_service_book(f->booking, p, "2026-09-21T14:00:00Z", "Third", "third@example.test", NULL, now, NULL, &error);
	g_assert_null(refused); g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT); g_clear_error(&error);
	g_assert_cmpint(count_type(f, "activity"), ==, 2);
	g_assert_cmpint(count_type(f, "contact"), ==, 3);
	changed = venture_database_get(f->db, VENTURE_TYPE_BOOKING_PAGE, venture_entity_get_id(p), NULL);
	g_object_set(changed, "active", FALSE, NULL); save(f, changed);
	refused = venture_booking_service_book(f->booking, p, "2026-09-21T14:30:00Z", "Third", "third@example.test", NULL, now, NULL, &error);
	g_assert_null(refused); g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND);
}

static void test_booking_named_resources(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) p = page(f);
	g_autoptr(VentureEntity) first = NULL, second = NULL, refused = NULL, chosen = NULL;
	g_autoptr(GDateTime) now = venture_time_from_string("2026-09-21T12:00:00Z", NULL);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *names = NULL;
	(void)data;
	g_assert_nonnull(g_object_class_find_property(G_OBJECT_GET_CLASS(p), "resources"));
	g_assert_nonnull(g_object_class_find_property(G_OBJECT_GET_CLASS(p), "resource-selection"));
	g_assert_nonnull(g_object_class_find_property(G_OBJECT_GET_CLASS(p), "group-overflow"));
	g_object_set(p, "resources", "[{\"name\":\"Lane 1\",\"max_group_size\":4},{\"name\":\"Lane 2\",\"max_group_size\":4}]", NULL);
	save(f, p);
	first = venture_booking_service_book_selected(f->booking, p, "2026-09-21T14:00:00Z", NULL, 2,
		"First", "first@example.test", NULL, now, NULL, &error);
	g_assert_no_error(error); g_assert_nonnull(first);
	g_object_get(first, "booking-resources", &names, NULL);
	g_assert_cmpstr(names, ==, "[\"Lane 1\"]"); g_clear_pointer(&names, g_free);
	second = venture_booking_service_book_selected(f->booking, p, "2026-09-21T14:00:00Z", NULL, 2,
		"Second", "second@example.test", NULL, now, NULL, &error);
	g_assert_no_error(error); g_assert_nonnull(second);
	g_object_get(second, "booking-resources", &names, NULL);
	g_assert_cmpstr(names, ==, "[\"Lane 2\"]"); g_clear_pointer(&names, g_free);
	refused = venture_booking_service_book_selected(f->booking, p, "2026-09-21T14:00:00Z", NULL, 2,
		"Third", "third@example.test", NULL, now, NULL, &error);
	g_assert_null(refused); g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT); g_clear_error(&error);
	g_object_set(p, "resource-selection", "pick", NULL); save(f, p);
	chosen = venture_booking_service_book_selected(f->booking, p, "2026-09-21T14:30:00Z", "Lane 2", 3,
		"Chosen", "chosen@example.test", NULL, now, NULL, &error);
	g_assert_no_error(error); g_assert_nonnull(chosen);
	g_object_get(chosen, "booking-resources", &names, NULL);
	g_assert_cmpstr(names, ==, "[\"Lane 2\"]");
}

static void test_booking_group_and_reschedule(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) p = page(f), too_large = NULL, group = NULL, conflict = NULL, moved = NULL, reservation = NULL;
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_BOOKING_RESERVATION);
	g_autoptr(GDateTime) now = venture_time_from_string("2026-09-21T12:00:00Z", NULL);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *names = NULL, *url = NULL;
	(void)data;
	g_object_set(p, "resources", "[{\"name\":\"Lane 1\",\"max_group_size\":4},{\"name\":\"Lane 2\",\"min_group_size\":2,\"max_group_size\":4}]",
		"resource-selection", "pick", NULL); save(f, p);
	too_large = venture_booking_service_book_selected(f->booking, p, "2026-09-21T14:00:00Z", "Lane 1", 5,
		"Large", "large@example.test", NULL, now, NULL, &error);
	g_assert_null(too_large); g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT); g_clear_error(&error);
	g_object_set(p, "group-overflow", "multiple", NULL); save(f, p);
	group = venture_booking_service_book_selected(f->booking, p, "2026-09-21T14:00:00Z", "Lane 1", 5,
		"Group", "group@example.test", NULL, now, NULL, &error);
	g_assert_no_error(error); g_assert_nonnull(group);
	g_object_get(group, "booking-resources", &names, NULL);
	g_assert_cmpstr(names, ==, "[\"Lane 1\",\"Lane 2\"]");
	conflict = venture_booking_service_book_selected(f->booking, p, "2026-09-21T14:00:00Z", "Lane 2", 2,
		"Conflict", "conflict@example.test", NULL, now, NULL, &error);
	g_assert_null(conflict); g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT); g_clear_error(&error);
	venture_query_set_organization(query, f->org);
	venture_query_add_filter_int(query, "activity-id", VENTURE_FILTER_OP_EQ, venture_entity_get_id(group), NULL);
	reservation = venture_database_find_one(f->db, query, &error);
	g_assert_no_error(error); g_assert_nonnull(reservation);
	url = venture_booking_service_manage_url(f->booking, reservation, "https://book.example.test", &error);
	g_assert_no_error(error);
	moved = venture_booking_service_manage_selected(f->booking, p, strrchr(url, '/') + 1,
		"2026-09-21T14:30:00Z", "Lane 1", now, NULL, &error);
	g_assert_no_error(error); g_assert_nonnull(moved);
	g_clear_object(&conflict);
	conflict = venture_booking_service_book_selected(f->booking, p, "2026-09-21T14:00:00Z", "Lane 2", 2,
		"Available", "available@example.test", NULL, now, NULL, &error);
	g_assert_no_error(error); g_assert_nonnull(conflict);
}

static void test_booking_job_named_resource(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) p = page(f), job = NULL, booked = NULL, refused = NULL, other = NULL;
	g_autoptr(VentureCompany) company = venture_company_new();
	g_autoptr(GDateTime) now = venture_time_from_string("2026-09-21T12:00:00Z", NULL);
	g_autoptr(GDateTime) start = venture_time_from_string("2026-09-21T14:00:00Z", NULL);
	g_autoptr(GDateTime) end = venture_time_from_string("2026-09-21T14:30:00Z", NULL);
	g_autoptr(GError) error = NULL;
	(void)data;
	g_object_set(p, "resources", "[{\"name\":\"Lane 1\",\"max_group_size\":4},{\"name\":\"Lane 2\",\"max_group_size\":4}]",
		"resource-selection", "pick", NULL); save(f, p);
	g_object_set(company, "name", "Example Lanes", NULL);
	venture_entity_set_organization_id(VENTURE_ENTITY(company), f->org);
	save(f, VENTURE_ENTITY(company));
	job = g_object_new(VENTURE_TYPE_JOB, "organization-id", f->org, "title", "Lane maintenance",
		"company-id", venture_entity_get_id(VENTURE_ENTITY(company)), "window-start", start,
		"window-end", end, "status", VENTURE_JOB_BOOKED, "booking-resource", "Lane 1", NULL);
	save(f, job);
	refused = venture_booking_service_book_selected(f->booking, p, "2026-09-21T14:00:00Z", "Lane 1", 2,
		"Visitor", "visitor@example.test", NULL, now, NULL, &error);
	g_assert_null(refused); g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT); g_clear_error(&error);
	booked = venture_booking_service_book_selected(f->booking, p, "2026-09-21T14:00:00Z", "Lane 2", 2,
		"Visitor", "visitor@example.test", NULL, now, NULL, &error);
	g_assert_no_error(error); g_assert_nonnull(booked);
	other = meeting(f, "other-owner", "Lane setup", "2026-09-21T14:30:00Z", "2026-09-21T15:00:00Z");
	g_object_set(other, "booking-resources", "[\"Lane 2\"]", NULL); save(f, other);
	g_clear_object(&refused);
	refused = venture_booking_service_book_selected(f->booking, p, "2026-09-21T14:30:00Z", "Lane 2", 2,
		"Another", "another@example.test", NULL, now, NULL, &error);
	g_assert_null(refused); g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT); g_clear_error(&error);
	g_clear_object(&booked);
	booked = venture_booking_service_book_selected(f->booking, p, "2026-09-21T14:30:00Z", "Lane 1", 2,
		"Another", "another@example.test", NULL, now, NULL, &error);
	g_assert_no_error(error); g_assert_nonnull(booked);
}

static void test_booking_auto_reschedule_reassigns(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) p = page(f), first = NULL, second = NULL, moved = NULL, reservation = NULL;
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_BOOKING_RESERVATION);
	g_autoptr(GDateTime) now = venture_time_from_string("2026-09-21T12:00:00Z", NULL);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *url = NULL, *names = NULL;
	(void)data;
	g_object_set(p, "resources", "[{\"name\":\"Lane 1\"},{\"name\":\"Lane 2\"}]", NULL); save(f, p);
	first = venture_booking_service_book_selected(f->booking, p, "2026-09-21T14:00:00Z", NULL, 1,
		"First", "first@example.test", NULL, now, NULL, &error);
	g_assert_no_error(error); g_assert_nonnull(first);
	second = venture_booking_service_book_selected(f->booking, p, "2026-09-21T14:30:00Z", NULL, 1,
		"Second", "second@example.test", NULL, now, NULL, &error);
	g_assert_no_error(error); g_assert_nonnull(second);
	venture_query_set_organization(query, f->org);
	venture_query_add_filter_int(query, "activity-id", VENTURE_FILTER_OP_EQ, venture_entity_get_id(first), NULL);
	reservation = venture_database_find_one(f->db, query, &error);
	g_assert_no_error(error); g_assert_nonnull(reservation);
	url = venture_booking_service_manage_url(f->booking, reservation, "https://book.example.test", &error);
	g_assert_no_error(error);
	moved = venture_booking_service_manage_selected(f->booking, p, strrchr(url, '/') + 1,
		"2026-09-21T14:30:00Z", NULL, now, NULL, &error);
	g_assert_no_error(error); g_assert_nonnull(moved);
	g_object_get(moved, "booking-resources", &names, NULL);
	g_assert_cmpstr(names, ==, "[\"Lane 2\"]");
	g_clear_pointer(&names, g_free);
	g_object_get(moved, "body", &names, NULL);
	g_assert_nonnull(strstr(names, "Resources: Lane 2"));
	g_assert_null(strstr(names, "Resources: Lane 1"));
}

/* A meeting booked before the page had lanes stores "[]". Adding lanes
 * must not offer that time again. A blank job resource is the same hole. */
static void test_booking_unnamed_still_blocks(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) p = page(f), booked = NULL, refused = NULL, job = NULL;
	g_autoptr(VentureCompany) company = venture_company_new();
	g_autoptr(GDateTime) now = venture_time_from_string("2026-09-21T12:00:00Z", NULL);
	g_autoptr(GDateTime) start = venture_time_from_string("2026-09-21T14:30:00Z", NULL);
	g_autoptr(GDateTime) end = venture_time_from_string("2026-09-21T15:00:00Z", NULL);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *stored = NULL;
	(void)data;
	booked = venture_booking_service_book_selected(f->booking, p, "2026-09-21T14:00:00Z", NULL, 1,
		"Early", "early@example.test", NULL, now, NULL, &error);
	g_assert_no_error(error); g_assert_nonnull(booked);
	g_object_get(booked, "booking-resources", &stored, NULL);
	g_assert_cmpstr(stored, ==, "[]");
	g_object_set(p, "resources", "[{\"name\":\"Lane 1\"},{\"name\":\"Lane 2\"}]", "resource-selection", "pick", NULL);
	save(f, p);
	refused = venture_booking_service_book_selected(f->booking, p, "2026-09-21T14:00:00Z", "Lane 1", 1,
		"Later", "later@example.test", NULL, now, NULL, &error);
	g_assert_null(refused); g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT); g_clear_error(&error);
	g_object_set(company, "name", "Example Lanes", NULL);
	venture_entity_set_organization_id(VENTURE_ENTITY(company), f->org);
	save(f, VENTURE_ENTITY(company));
	job = g_object_new(VENTURE_TYPE_JOB, "organization-id", f->org, "title", "Unassigned",
		"company-id", venture_entity_get_id(VENTURE_ENTITY(company)), "window-start", start,
		"window-end", end, "status", VENTURE_JOB_BOOKED, "booking-resource", "", NULL);
	save(f, job);
	g_clear_object(&refused);
	refused = venture_booking_service_book_selected(f->booking, p, "2026-09-21T14:30:00Z", "Lane 2", 1,
		"Lane", "lane@example.test", NULL, now, NULL, &error);
	g_assert_null(refused); g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT);
}

static void test_booking_other_page_blocks_resources(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) p = page(f), other_page = NULL, booked = NULL, refused = NULL;
	g_autoptr(GDateTime) now = venture_time_from_string("2026-09-21T12:00:00Z", NULL);
	g_autoptr(GError) error = NULL;
	(void)data;
	g_object_set(p, "resources", "[{\"name\":\"Lane 1\"},{\"name\":\"Lane 2\"}]", NULL); save(f, p);
	other_page = g_object_new(VENTURE_TYPE_BOOKING_PAGE, "organization-id", f->org, "title", "Another service",
		"slug", "other-page", "owner", "ben", "duration-minutes", (gint64)30,
		"timezone", "America/Chicago", "horizon-days", (gint64)2, "active", TRUE,
		"availability", "{\"mon\":\"09:00-10:00\",\"tue\":\"09:00-09:30\"}",
		"resources", "[{\"name\":\"Lane 1\"},{\"name\":\"Lane 2\"}]", NULL);
	save(f, other_page);
	booked = venture_booking_service_book_selected(f->booking, other_page, "2026-09-21T14:00:00Z", NULL, 1,
		"Other", "other@example.test", NULL, now, NULL, &error);
	g_assert_no_error(error); g_assert_nonnull(booked);
	refused = venture_booking_service_book_selected(f->booking, p, "2026-09-21T14:00:00Z", "Lane 2", 1,
		"Visitor", "visitor@example.test", NULL, now, NULL, &error);
	g_assert_null(refused); g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT);
}

/* The owner action uses ordinary organization access, without a capability. */
static void test_booking_owner_cancel(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) p = page(f), booked = NULL, cancelled = NULL, reservation = NULL, refused = NULL;
	g_autoptr(GDateTime) now = venture_time_from_string("2026-09-21T12:00:00Z", NULL);
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_BOOKING_RESERVATION);
	g_autoptr(GHashTable) params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)json_node_unref);
	g_autofree gchar *url = NULL, *state = NULL, *secret = NULL;
	VentureActionRegistry *registry = venture_database_get_action_registry(f->db);
	gint64 cancelled_version;
	gint status;
	(void)data;
	booked = venture_booking_service_book(f->booking, p, "2026-09-21T14:00:00Z", "Synthetic Owner Test", "owner-test@example.test", NULL, now, NULL, &error);
	g_assert_no_error(error); g_assert_nonnull(booked);
	venture_query_set_organization(query, f->org);
	venture_query_add_filter_int(query, "activity-id", VENTURE_FILTER_OP_EQ, venture_entity_get_id(booked), NULL);
	reservation = venture_database_find_one(f->db, query, &error);
	g_assert_no_error(error); g_assert_nonnull(reservation);
	url = venture_booking_service_manage_url(f->booking, reservation, "https://book.example.test", &error);
	g_assert_no_error(error); g_assert_nonnull(url);
	refused = venture_action_registry_perform(registry, "activity", venture_entity_get_id(booked), "cancel_booking", params, NULL, VENTURE_USER_ROLE_VIEWER, &error);
	g_assert_null(refused); g_assert_nonnull(error); g_clear_error(&error);
	{
		g_autoptr(VentureEntity) user = g_object_new(VENTURE_TYPE_USER, "username", "booking-editor", "active", TRUE, "role", VENTURE_USER_ROLE_EDITOR, NULL);
		g_autoptr(VentureEntity) member = NULL;
		g_autoptr(VentureAccessScope) scope = NULL;
		VentureAuthPrincipal principal;
		save(f, user);
		principal.authenticated = TRUE; principal.user_id = venture_entity_get_id(user); principal.token_id = 0;
		principal.role = VENTURE_USER_ROLE_EDITOR; principal.name = NULL; principal.provider_token = FALSE;
		scope = venture_access_policy_enter(venture_database_get_access_policy(f->db), &principal);
		refused = venture_action_registry_perform(registry, "activity", venture_entity_get_id(booked), "cancel_booking", params, NULL, VENTURE_USER_ROLE_EDITOR, &error);
		g_assert_null(refused); g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND); g_clear_error(&error);
		g_clear_object(&scope);
		member = g_object_new(VENTURE_TYPE_ORGANIZATION_MEMBERSHIP, "user-id", venture_entity_get_id(user),
			"organization-id", f->org, "active", TRUE, "role", VENTURE_ORGANIZATION_ROLE_EDITOR, NULL);
		save(f, member);
		scope = venture_access_policy_enter(venture_database_get_access_policy(f->db), &principal);
		cancelled = venture_action_registry_perform(registry, "activity", venture_entity_get_id(booked), "cancel_booking", params, NULL, VENTURE_USER_ROLE_EDITOR, &error);
	}
	g_assert_no_error(error); g_assert_nonnull(cancelled);
	cancelled_version = venture_entity_get_version(cancelled);
	g_object_get(cancelled, "status", &status, NULL);
	g_assert_cmpint(status, ==, VENTURE_ACTIVITY_STATUS_CANCELLED);
	g_clear_object(&reservation);
	reservation = venture_database_find_one(f->db, query, &error);
	g_assert_no_error(error);
	g_object_get(reservation, "state", &state, "secret", &secret, NULL);
	g_assert_cmpstr(state, ==, "cancelled"); g_assert_true(venture_string_is_empty(secret));
	refused = venture_booking_service_lookup_capability(f->booking, p, strrchr(url, '/') + 1, now, &error);
	g_assert_null(refused); g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND); g_clear_error(&error);
	g_clear_object(&cancelled);
	cancelled = venture_action_registry_perform(registry, "activity", venture_entity_get_id(booked), "cancel_booking", params, NULL, VENTURE_USER_ROLE_EDITOR, &error);
	g_assert_no_error(error); g_assert_nonnull(cancelled);
	g_assert_cmpint(venture_entity_get_version(cancelled), ==, cancelled_version);
	g_clear_object(&booked);
	booked = venture_booking_service_book(f->booking, p, "2026-09-21T14:00:00Z", "Replacement", "replacement@example.test", NULL, now, NULL, &error);
	g_assert_no_error(error); g_assert_nonnull(booked);
}

static gboolean reject_booking_cancel(VentureDatabase *db, VentureEntity *row, VentureEntity *previous, gpointer data, GError **error)
{
	gint status;
	(void)db; (void)previous; (void)data;
	g_object_get(row, "status", &status, NULL);
	if (status != VENTURE_ACTIVITY_STATUS_CANCELLED) return TRUE;
	g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_DATABASE, "Injected meeting write failure");
	return FALSE;
}

static void test_booking_cancel_rollback(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) p = page(f), booked = NULL, refused = NULL, reservation = NULL, fresh = NULL;
	g_autoptr(GDateTime) now = venture_time_from_string("2026-09-21T12:00:00Z", NULL);
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_BOOKING_RESERVATION);
	g_autoptr(GHashTable) params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)json_node_unref);
	g_autofree gchar *state = NULL, *secret = NULL;
	gint status;
	(void)data;
	booked = venture_booking_service_book(f->booking, p, "2026-09-21T14:00:00Z", "Synthetic Rollback", "rollback@example.test", NULL, now, NULL, &error);
	g_assert_no_error(error); g_assert_nonnull(booked);
	venture_database_add_save_validator(f->db, VENTURE_TYPE_ACTIVITY, reject_booking_cancel, NULL, NULL);
	refused = venture_action_registry_perform(venture_database_get_action_registry(f->db), "activity", venture_entity_get_id(booked), "cancel_booking", params, NULL, VENTURE_USER_ROLE_EDITOR, &error);
	g_assert_null(refused); g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_DATABASE); g_clear_error(&error);
	venture_query_set_organization(query, f->org);
	venture_query_add_filter_int(query, "activity-id", VENTURE_FILTER_OP_EQ, venture_entity_get_id(booked), NULL);
	reservation = venture_database_find_one(f->db, query, &error); g_assert_no_error(error);
	g_object_get(reservation, "state", &state, "secret", &secret, NULL);
	g_assert_cmpstr(state, ==, "confirmed"); g_assert_false(venture_string_is_empty(secret));
	fresh = venture_database_get(f->db, VENTURE_TYPE_ACTIVITY, venture_entity_get_id(booked), &error); g_assert_no_error(error);
	g_object_get(fresh, "status", &status, NULL); g_assert_cmpint(status, ==, VENTURE_ACTIVITY_STATUS_PLANNED);
}

/* A hold has no business side effects and expires independently of cleanup.
 * Only a current signed capability may move or cancel the confirmed meeting. */
static void test_booking_holds_and_capabilities(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) p = page(f), hold = NULL, refused = NULL, booked = NULL, current = NULL, changed = NULL;
	g_autoptr(GDateTime) now = venture_time_from_string("2026-09-21T12:00:00Z", NULL), later = g_date_time_add_seconds(now, 31);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *url = NULL, *token = NULL, *bad = NULL;
	gint64 audits = count_type(f, "audit_entry");
	(void)data;
	hold = venture_booking_service_reserve(f->booking, p, "2026-09-21T14:00:00Z", 30, now, &error);
	g_assert_no_error(error); g_assert_nonnull(hold);
	g_assert_cmpint(count_type(f, "activity"), ==, 0); g_assert_cmpint(count_type(f, "contact"), ==, 1);
	g_assert_cmpint(count_type(f, "audit_entry"), ==, audits);
	refused = venture_booking_service_reserve(f->booking, p, "2026-09-21T14:00:00Z", 30, now, &error);
	g_assert_null(refused); g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT); g_clear_error(&error);
	current = venture_booking_service_reserve(f->booking, p, "2026-09-21T14:00:00Z", 30, later, &error);
	g_assert_no_error(error); g_assert_nonnull(current);
	refused = venture_booking_service_confirm(f->booking, hold, "Old", "old@example.test", NULL, NULL, later, NULL, &error);
	g_assert_null(refused); g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT); g_clear_error(&error);
	booked = venture_booking_service_confirm(f->booking, current, "Person", "person@example.test", NULL, "https://book.example.test", later, NULL, &error);
	g_assert_no_error(error); g_assert_nonnull(booked);
	g_clear_object(&hold); hold = venture_database_get(f->db, VENTURE_TYPE_BOOKING_RESERVATION, venture_entity_get_id(current), NULL);
	url = venture_booking_service_manage_url(f->booking, hold, "https://book.example.test", &error); g_assert_no_error(error);
	token = g_strdup(strrchr(url, '/') + 1); bad = g_strdup(token); bad[strlen(bad) - 1] = bad[strlen(bad) - 1] == 'a' ? 'b' : 'a';
	refused = venture_booking_service_manage(f->booking, p, bad, NULL, later, NULL, &error);
	g_assert_null(refused); g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND); g_clear_error(&error);
	changed = venture_booking_service_manage(f->booking, p, token, "2026-09-21T14:30:00Z", later, NULL, &error);
	g_assert_no_error(error); g_assert_cmpint(venture_entity_get_id(changed), ==, venture_entity_get_id(booked));
	refused = venture_booking_service_manage(f->booking, p, token, NULL, later, NULL, &error);
	g_assert_null(refused); g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND); g_clear_error(&error);
	g_clear_object(&hold); hold = venture_database_get(f->db, VENTURE_TYPE_BOOKING_RESERVATION, venture_entity_get_id(current), NULL);
	g_clear_pointer(&url, g_free); url = venture_booking_service_manage_url(f->booking, hold, "https://book.example.test", &error);
	g_clear_object(&changed); changed = venture_booking_service_manage(f->booking, p, strrchr(url, '/') + 1, NULL, later, NULL, &error);
	g_assert_no_error(error);
	{
		gint status; g_object_get(changed, "status", &status, NULL); g_assert_cmpint(status, ==, VENTURE_ACTIVITY_STATUS_CANCELLED);
		g_autoptr(JsonNode) slots = venture_booking_service_slots(f->booking, p, later, &error);
		g_assert_no_error(error); g_assert_cmpuint(json_array_get_length(json_node_get_array(slots)), ==, 3);
	}
	g_clear_object(&hold); hold = venture_booking_service_reserve(f->booking, p, "2026-09-21T14:00:00Z", 900, later, &error);
	g_assert_no_error(error); g_assert_true(venture_booking_service_release(f->booking, hold, &error)); g_assert_no_error(error);
	g_clear_object(&current); current = venture_booking_service_reserve(f->booking, p, "2026-09-21T14:00:00Z", 900, later, &error);
	g_assert_no_error(error); g_assert_nonnull(current);
}

/* One event with no length -- a reminder on the phone -- was refused as a
 * meeting whose end does not follow its start, and that ended every pass
 * there: nothing after it synced, in either direction. */
static void test_zero_length(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) a = account(f, "VENTURE_CALDAV_SECRET");
	g_autoptr(VentureEntity) m = meeting(f, "ben", "Push me", "2026-09-21T14:00:00Z", NULL), moment = NULL, after = NULL;
	g_autofree gchar *zero = remote_ics("a-zero@phone", "Take the pill", "20260922T130000Z", "20260922T130000Z", "20260917T090000Z", NULL);
	g_autofree gchar *normal = remote_ics("b-normal@phone", "Dentist", "20260923T130000Z", "20260923T140000Z", "20260917T090000Z", NULL);
	g_autoptr(GDateTime) starts = NULL, ends = NULL;
	(void)data;
	venture_fake_caldav_client_set_remote(f->caldav, "/calendars/ben/default/a-zero.ics", zero);
	venture_fake_caldav_client_set_remote(f->caldav, "/calendars/ben/default/b-normal.ics", normal);
	g_assert_cmpint(run_sync(f, a), ==, 3);
	moment = activity_by_subject(f, "Take the pill");
	g_assert_nonnull(moment);
	g_object_get(moment, "starts-at", &starts, "ends-at", &ends, NULL);
	g_assert_nonnull(starts);
	g_assert_null(ends);
	after = activity_by_subject(f, "Dentist");
	g_assert_nonnull(after);
	g_assert_cmpint(run_sync(f, a), ==, 0);
}

static gboolean refuse_subject(VentureDatabase *database, VentureEntity *row, VentureEntity *previous, gpointer data, GError **error)
{
	g_autofree gchar *subject = NULL;
	(void)database; (void)previous; (void)data;
	g_object_get(row, "subject", &subject, NULL);
	if (g_strcmp0(subject, "Refused")) return TRUE;
	venture_set_error_validation(error, "subject", "%s", "This activity is refused");
	return FALSE;
}
/* Whatever is wrong with one event, the others sync, and the account and
 * the sweep's report say which one did not. */
static void test_bad_event(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) a = account(f, "VENTURE_CALDAV_SECRET"), after = NULL, noted = NULL;
	g_autoptr(VentureEntity) m = meeting(f, "ben", "Push me", "2026-09-21T14:00:00Z", NULL);
	g_autofree gchar *bad = remote_ics("a-bad@phone", "Refused", "20260922T130000Z", "20260922T140000Z", "20260917T090000Z", NULL);
	g_autofree gchar *normal = remote_ics("b-normal@phone", "Dentist", "20260923T130000Z", "20260923T140000Z", "20260917T090000Z", NULL);
	g_autofree gchar *fixed = remote_ics("a-bad@phone", "Accepted", "20260922T130000Z", "20260922T140000Z", "20260917T100000Z", NULL);
	g_autofree gchar *why = NULL, *cleared = NULL;
	g_autoptr(JsonNode) report = NULL;
	g_autoptr(GError) error = NULL;
	JsonArray *errors;
	(void)data;
	venture_database_add_save_validator(f->db, VENTURE_TYPE_ACTIVITY, refuse_subject, NULL, NULL);
	venture_fake_caldav_client_set_remote(f->caldav, "/calendars/ben/default/a-bad.ics", bad);
	venture_fake_caldav_client_set_remote(f->caldav, "/calendars/ben/default/b-normal.ics", normal);
	report = venture_calendar_sync_service_sweep(f->service, f->org, 100, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpint(venture_json_object_get_int(json_node_get_object(report), "changes", 0), ==, 2);
	errors = json_object_get_array_member(json_node_get_object(report), "errors");
	g_assert_cmpuint(json_array_get_length(errors), ==, 1);
	g_assert_nonnull(strstr(venture_json_object_get_string(json_array_get_object_element(errors, 0), "error", ""), "a-bad.ics"));
	after = activity_by_subject(f, "Dentist");
	g_assert_nonnull(after);
	g_assert_cmpint(venture_fake_caldav_client_get_puts(f->caldav), ==, 1);
	noted = venture_database_get(f->db, VENTURE_TYPE_CALENDAR_ACCOUNT, venture_entity_get_id(a), NULL);
	g_object_get(noted, "last-error", &why, NULL);
	g_assert_nonnull(strstr(why, "1 calendar item could not be synced"));
	g_assert_nonnull(strstr(why, "This activity is refused"));
	/* Corrected on the phone, it syncs and the account is clean again. */
	venture_fake_caldav_client_set_remote(f->caldav, "/calendars/ben/default/a-bad.ics", fixed);
	g_assert_cmpint(run_sync(f, noted), ==, 1);
	g_object_get(noted, "last-error", &cleared, NULL);
	g_assert_null(cleared);
}

/* Rule 5: the organization sweep, and its report of a failing account. */
static void test_sweep(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) a = account(f, "VENTURE_CALDAV_SECRET");
	g_autoptr(VentureEntity) broken = account(f, "VENTURE_CALDAV_MISSING");
	g_autoptr(VentureEntity) off = account(f, "VENTURE_CALDAV_MISSING");
	g_autoptr(VentureEntity) m = meeting(f, "ben", "Sweep me", "2026-09-21T14:00:00Z", NULL);
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) report = NULL;
	JsonArray *errors;
	(void)data;
	g_object_set(off, "active", FALSE, NULL);
	save(f, off);
	report = venture_calendar_sync_service_sweep(f->service, f->org, 100, NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(report);
	g_assert_cmpint(venture_json_object_get_int(json_node_get_object(report), "accounts", 0), ==, 2);
	g_assert_cmpint(venture_json_object_get_int(json_node_get_object(report), "changes", 0), ==, 1);
	errors = json_object_get_array_member(json_node_get_object(report), "errors");
	g_assert_cmpuint(json_array_get_length(errors), ==, 1);
	g_assert_nonnull(strstr(venture_json_object_get_string(json_array_get_object_element(errors, 0), "error", ""), "unconfigured"));
	{
		g_autoptr(VentureEntity) noted = venture_database_get(f->db, VENTURE_TYPE_CALENDAR_ACCOUNT, venture_entity_get_id(broken), NULL);
		g_autofree gchar *last_error = NULL;
		g_object_get(noted, "last-error", &last_error, NULL);
		g_assert_null(last_error); /* the refusal happened before any sweep state was written */
	}
	g_assert_null(venture_calendar_sync_service_sweep(f->service, 0, 100, NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
}

/* Migration 000380 is recorded on a fresh database and sees the three tables
 * and the two unique keys it guards; run against a half-present schema the
 * guard refuses; with the module off it succeeds and creates nothing. */
static gint64 scalar(Fixture *f, const gchar *sql)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(OrmResult) result = venture_database_query_raw(f->db, sql, NULL, &error);
	g_assert_no_error(error);
	g_assert_true(orm_result_next(result));
	return orm_row_get_integer(orm_result_get_row(result), 0);
}
static void test_migration(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureDatabase) partial = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *guard = NULL;
	(void)data;
	g_assert_cmpint(scalar(f, "SELECT CAST(COUNT(*) AS BIGINT) FROM schema_migrations WHERE version = 380"), ==, 1);
	g_assert_cmpint(scalar(f, venture_database_get_backend(f->db) == VENTURE_DATABASE_BACKEND_POSTGRES ? "SELECT CAST(COUNT(*) AS BIGINT) FROM information_schema.tables WHERE table_schema=current_schema() AND table_name IN ('calendar_accounts', 'calendar_events', 'booking_pages')" : "SELECT CAST(COUNT(*) AS BIGINT) FROM sqlite_master WHERE type = 'table' AND name IN ('calendar_accounts', 'calendar_events', 'booking_pages')"), ==, 3);
	g_assert_cmpint(scalar(f, venture_database_get_backend(f->db) == VENTURE_DATABASE_BACKEND_POSTGRES ? "SELECT CAST(COUNT(*) AS BIGINT) FROM pg_indexes WHERE schemaname=current_schema() AND indexname IN ('uq_calendar_events_organization_uid_key', 'uq_booking_pages_organization_slug')" : "SELECT CAST(COUNT(*) AS BIGINT) FROM sqlite_master WHERE type = 'index' AND name IN ('uq_calendar_events_organization_uid_key', 'uq_booking_pages_organization_slug')"), ==, 2);
	g_assert_true(g_file_get_contents("migrations/sqlite/000380_calendar.sql", &guard, NULL, &error));
	g_assert_no_error(error);
	partial = venture_database_new("sqlite://:memory:", &error);
	g_assert_no_error(error);
	g_assert_true(venture_database_execute(partial, guard, NULL, &error)); /* absent: the module is off */
	g_assert_no_error(error);
	g_assert_true(venture_database_execute(partial, "CREATE TABLE calendar_events (id INTEGER, uid_key TEXT)", NULL, &error));
	g_assert_no_error(error);
	g_assert_false(venture_database_execute(partial, guard, NULL, &error)); /* one table, no key */
	g_assert_nonnull(error);
}
static void test_migrate_disabled(void)
{
	g_autoptr(VentureConfig) config = venture_config_new();
	g_autoptr(VentureDatabase) db = NULL;
	g_autoptr(VentureContext) context = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(OrmResult) result = NULL;
	g_autoptr(VentureConfig) everything = NULL;
	g_autoptr(VentureModuleRegistry) registry = NULL;
	venture_config_set_module_enabled(config, "calendar", FALSE);
	db = venture_database_new("sqlite://:memory:", &error);
	g_assert_no_error(error);
	context = venture_context_new(config, db);
	g_assert_true(venture_database_migrate(db, venture_entity_registry_get_default(), &error));
	g_assert_no_error(error);
	result = venture_database_query_raw(db, "SELECT CAST(COUNT(*) AS BIGINT) FROM sqlite_master WHERE type = 'table' AND name IN ('calendar_accounts', 'calendar_events', 'booking_pages')", NULL, &error);
	g_assert_no_error(error);
	g_assert_true(orm_result_next(result));
	g_assert_cmpint(orm_row_get_integer(orm_result_get_row(result), 0), ==, 0);
	g_clear_object(&result);
	result = venture_database_query_raw(db, "SELECT CAST(COUNT(*) AS BIGINT) FROM schema_migrations WHERE version = 380", NULL, &error);
	g_assert_no_error(error);
	g_assert_true(orm_result_next(result));
	g_assert_cmpint(orm_row_get_integer(orm_result_get_row(result), 0), ==, 1);
	g_clear_object(&context);
	g_clear_object(&db);
	everything = venture_config_new();
	registry = venture_module_registry_new();
	venture_module_registry_register_builtins(registry);
	g_assert_true(venture_module_registry_configure(registry, everything, NULL));
	venture_module_registry_apply(registry, venture_entity_registry_get_default());
}

/* A private calendar neither publishes its events as CRM activities nor
 * exports the user's shared activities back into that personal collection. */
static void test_private_import(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) user = g_object_new(VENTURE_TYPE_USER, "organization-id", f->org,
		"username", "private-calendar-owner", "active", TRUE, NULL);
	g_autoptr(VentureEntity) member = NULL, private = NULL, shared = NULL, event = NULL;
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_CALENDAR_EVENT);
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) key = g_bytes_new_static("01234567890123456789012345678901", 32);
	g_autoptr(JsonObject) values = json_object_new();
	g_autoptr(VentureIntegrationConnection) binding = NULL;
	g_autofree gchar *ics = remote_ics("personal@phone", "Private appointment", "20260922T130000Z", "20260922T140000Z", "20260917T090000Z", NULL);
	g_autofree gchar *snapshot = NULL;
	gint64 owner, activity_id = -1;
	(void)data;
	save(f, user); owner = venture_entity_get_id(user);
	member = g_object_new(VENTURE_TYPE_ORGANIZATION_MEMBERSHIP, "organization-id", f->org,
		"user-id", owner, "role", VENTURE_ORGANIZATION_ROLE_EDITOR, "active", TRUE, NULL);
	save(f, member);
	private = g_object_new(VENTURE_TYPE_CALENDAR_ACCOUNT, "organization-id", f->org, "private-owner-id", owner,
		"url", "https://dav.venture.test/", "owner", "private-calendar-owner", "username", "private",
		"calendar-path", "/calendars/private/default/", NULL);
	save(f, private);
	g_assert_true(venture_integration_service_set_key(venture_integration_service_get(f->db), key, &error));
	json_object_set_string_member(values, "password", "synthetic-private-password");
	binding = venture_connector_configure(f->db, f->config, private, values, 0, 0, NULL, &error);
	g_assert_no_error(error); g_assert_nonnull(binding);
	shared = meeting(f, "private-calendar-owner", "Shared sales meeting", "2026-09-22T10:00:00Z", "2026-09-22T11:00:00Z");
	venture_fake_caldav_client_set_remote(f->caldav, "/calendars/private/default/personal.ics", ics);
	g_assert_cmpint(run_sync(f, private), ==, 1);
	g_assert_cmpint(count_type(f, "activity"), ==, 1);
	g_assert_cmpint(venture_fake_caldav_client_get_puts(f->caldav), ==, 0);
	venture_query_set_organization(query, f->org);
	venture_query_add_filter_int(query, "account-id", VENTURE_FILTER_OP_EQ, venture_entity_get_id(private), NULL);
	event = venture_database_find_one(f->db, query, &error);
	g_assert_no_error(error); g_assert_nonnull(event);
	g_object_get(event, "activity-id", &activity_id, "subject", &snapshot, NULL);
	g_assert_cmpint(activity_id, ==, 0);
	g_assert_cmpstr(snapshot, ==, "Private appointment");
	g_assert_cmpint(venture_access_policy_get_personal_owner(venture_database_get_access_policy(f->db), event), ==, owner);
	g_assert_cmpint(run_sync(f, private), ==, 0);
	venture_fake_caldav_client_remove_remote(f->caldav, "/calendars/private/default/personal.ics");
	g_assert_cmpint(run_sync(f, private), ==, 1);
	g_assert_cmpint(count_type(f, "calendar_event"), ==, 0);
	g_assert_cmpint(count_type(f, "activity"), ==, 1);
	/* A provider can restore the same UID. Preserve the private event's
	 * identity rather than conflicting with its retained tombstone. */
	venture_fake_caldav_client_set_remote(f->caldav, "/calendars/private/default/personal.ics", ics);
	g_assert_cmpint(run_sync(f, private), ==, 1);
	{
		g_autoptr(VentureEntity) restored = venture_database_find_one(f->db, query, &error);
		g_assert_no_error(error); g_assert_nonnull(restored);
		g_assert_cmpint(venture_entity_get_id(restored), ==, venture_entity_get_id(event));
	}

	g_assert_cmpint(venture_fake_caldav_client_get_puts(f->caldav), ==, 0);
}

typedef struct { Fixture *fixture; VentureEntity *account; } PendingRevoke;
static void revoke_pending_connector(GObject *client, gpointer data)
{
	PendingRevoke *pending = data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *key = venture_connector_binding_key(pending->account);
	g_autoptr(VentureIntegrationConnection) binding = venture_integration_service_find(
		venture_integration_service_get(pending->fixture->db), pending->fixture->org, key, &error);
	(void)client;
	g_assert_no_error(error); g_assert_nonnull(binding);
	g_assert_true(venture_connector_disconnect(pending->fixture->db, pending->account,
		venture_entity_get_id(VENTURE_ENTITY(binding)), venture_entity_get_version(VENTURE_ENTITY(binding)), NULL, &error));
	g_assert_no_error(error);
}
/* A provider response arriving after disconnect must not produce imported
 * content, even though the request began with valid credentials. */
static void test_inflight_revocation(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) a = account(f, "VENTURE_CALDAV_SECRET");
	g_autoptr(GError) error = NULL;
	PendingRevoke pending;
	gulong handler;
	g_autofree gchar *ics = remote_ics("pending@phone", "Pending response", "20260922T130000Z", "20260922T140000Z", "20260917T090000Z", NULL);
	venture_fake_caldav_client_set_remote(f->caldav, "/calendars/ben/default/pending.ics", ics);
	(void)data;
	pending.fixture = f; pending.account = a;
	handler = g_signal_connect(f->caldav, "response-ready", G_CALLBACK(revoke_pending_connector), &pending);
	g_assert_cmpint(venture_calendar_sync_service_sync(f->service, a, NULL, &error), ==, -1);
	g_assert_nonnull(error);
	g_assert_cmpint(venture_fake_caldav_client_get_fetches(f->caldav), ==, 1);
	g_assert_cmpint(count_type(f, "calendar_event"), ==, 0);
	g_assert_cmpint(count_type(f, "activity"), ==, 0);
	g_signal_handler_disconnect(f->caldav, handler);
}

int main(int argc, char **argv)
{
	g_setenv("VENTURE_SMTP_PASSWORD", "not-for-caldav", TRUE);
	g_test_init(&argc, &argv, NULL);
	g_test_add("/calendar/inflight-revocation", Fixture, NULL, setup, test_inflight_revocation, teardown);
	g_test_add("/calendar/private-import", Fixture, NULL, setup, test_private_import, teardown);
	g_test_add_func("/calendar/records", test_records);
	g_test_add_func("/calendar/icalendar", test_icalendar);
	g_test_add_func("/calendar/icalendar-invalid-utf8", test_icalendar_invalid_utf8);
	g_test_add_func("/calendar/icalendar-invalid-utf8-at-fold", test_icalendar_invalid_utf8_at_fold);
	g_test_add_func("/calendar/icalendar-year-pad", test_icalendar_year_pad);
	g_test_add_func("/calendar/icalendar-year-nine", test_icalendar_year_nine);
	g_test_add("/calendar/activity-year-pad", Fixture, NULL, setup, test_activity_year_pad, teardown);
	g_test_add("/calendar/planner-until-year-pad", Fixture, NULL, setup, test_planner_until_year_pad, teardown);
	g_test_add("/calendar/missing-secret", Fixture, NULL, setup, test_missing_secret, teardown);
	g_test_add("/calendar/secret-env-prefix", Fixture, NULL, setup, test_secret_env_prefix, teardown);
	g_test_add("/calendar/push", Fixture, NULL, setup, test_push, teardown);
	g_test_add("/calendar/push-planner-events", Fixture, NULL, setup, test_push_planner_events, teardown);
	g_test_add("/calendar/pull", Fixture, NULL, setup, test_pull, teardown);
	g_test_add("/calendar/deletions-cancel", Fixture, NULL, setup, test_deletions_cancel, teardown);
	g_test_add("/calendar/conflict-last-modified-wins", Fixture, NULL, setup, test_conflict_last_modified_wins, teardown);
	g_test_add("/calendar/booking-holds-capabilities", Fixture, NULL, setup, test_booking_holds_and_capabilities, teardown);
	g_test_add("/calendar/booking-owner-cancel", Fixture, NULL, setup, test_booking_owner_cancel, teardown);
	g_test_add("/calendar/booking-cancel-rollback", Fixture, NULL, setup, test_booking_cancel_rollback, teardown);
	g_test_add("/calendar/booking-capacity", Fixture, NULL, setup, test_booking_capacity, teardown);
	g_test_add("/calendar/booking-named-resources", Fixture, NULL, setup, test_booking_named_resources, teardown);
	g_test_add("/calendar/booking-group-reschedule", Fixture, NULL, setup, test_booking_group_and_reschedule, teardown);
	g_test_add("/calendar/booking-job-named-resource", Fixture, NULL, setup, test_booking_job_named_resource, teardown);
	g_test_add("/calendar/booking-auto-reschedule-reassigns", Fixture, NULL, setup, test_booking_auto_reschedule_reassigns, teardown);
	g_test_add("/calendar/booking-unnamed-still-blocks", Fixture, NULL, setup, test_booking_unnamed_still_blocks, teardown);
	g_test_add("/calendar/booking-other-page-blocks-resources", Fixture, NULL, setup, test_booking_other_page_blocks_resources, teardown);
	g_test_add("/calendar/booking-slots", Fixture, NULL, setup, test_booking_slots, teardown);
	g_test_add("/calendar/booking-job-without-reservation", Fixture, NULL, setup, test_booking_job_without_reservation, teardown);
	g_test_add("/calendar/booking-books-and-refuses-double", Fixture, NULL, setup, test_booking_books_and_refuses_double, teardown);
	g_test_add("/calendar/sweep", Fixture, NULL, setup, test_sweep, teardown);
	g_test_add("/calendar/zero-length", Fixture, NULL, setup, test_zero_length, teardown);
	g_test_add("/calendar/bad-event", Fixture, NULL, setup, test_bad_event, teardown);
	g_test_add("/calendar/migration", Fixture, NULL, setup, test_migration, teardown);
	g_test_add_func("/calendar/migrate-disabled", test_migrate_disabled);
	g_test_add("/calendar/booking-bound-ignores-tasks", Fixture, NULL, setup, test_booking_bound_ignores_tasks, teardown);
	g_test_add("/calendar/booking-invoiced-job-overlap", Fixture, NULL, setup, test_booking_invoiced_job_overlap, teardown);
	return g_test_run();
}
