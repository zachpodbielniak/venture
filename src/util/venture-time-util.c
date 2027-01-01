/*
 * venture-time-util.c - Timestamp parsing and formatting
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "venture.h"
#include "util/venture-time-util-private.h"

#include <errno.h>
#include <string.h>

/*
 * Timestamps beyond this second count cannot plausibly be seconds -- that
 * would be the year 5138 -- so a value above it is milliseconds. Marketplace
 * exports and JavaScript both emit milliseconds, and guessing wrong puts a
 * sale in the wrong millennium.
 */
#define VENTURE_TIME_MILLISECOND_THRESHOLD (100000000000LL)

/*
 * Calendar dates and instants (VENTURE #80).
 *
 * A calendar date is stored as midnight UTC on its day, written
 * "2026-11-28T00:00:00Z". An instant that happens to fall on that same
 * midnight -- a client stamping "now" in the first second of a UTC day --
 * used to be indistinguishable from it, so a payment made at 00:00:00Z was
 * read as tomorrow's date west of UTC and refused as future-dated.
 *
 * The distinction now travels with the value:
 *
 * - In memory, an instant at exactly midnight UTC is held in a zone of its
 *   own: UTC offset zero, but created with g_time_zone_new_offset(), whose
 *   identifier ("+00:00:00") nothing else produces -- GLib's ISO 8601 parser
 *   names its zones "UTC" or "+00:00", and venture_time_from_string()
 *   converts everything else to UTC. GDateTime is immutable and the boxed
 *   copy is a ref, so the tag survives a GObject property round trip and
 *   g_date_time_add_*(); only an explicit zone conversion drops it.
 * - In text, the instant is written with its fraction spelled out,
 *   "2026-11-28T00:00:00.000000Z": still RFC 3339, and it sorts exactly where
 *   venture_query_bind_time() puts range operands, which are padded the same
 *   way. A calendar date keeps the spelling it always had, so storage and
 *   API output for every value that already exists are unchanged.
 * - Reading text back, the exact spelling "YYYY-MM-DDT00:00:00Z" is a
 *   calendar date, because that is how VENTURE itself writes one: archive
 *   restore, federation and a client echoing a field it read all hand it
 *   back in that form. Any other spelling with a time of day -- a fraction,
 *   an offset, "YYYY-MM-DD HH:MM:SS", an epoch number, "now" -- that lands on
 *   midnight UTC is the instant it says.
 *
 * Only an untagged midnight is still judged by the old rule: a stored value
 * from before this change, or one built in memory by truncating to a day.
 */
#define VENTURE_TIME_CALENDAR_SPELLING "%Y-%m-%dT00:00:00Z"

/* The zone that tags an instant at midnight UTC. Created once and never
 * freed: GTimeZone is immutable and safe to share between threads. */
static GTimeZone *
venture_time_instant_zone(void)
{
	static GTimeZone *zone = NULL;

	if (g_once_init_enter_pointer(&zone))
		g_once_init_leave_pointer(&zone, g_time_zone_new_offset(0));

	return zone;
}

/* Whether @when carries the instant tag described above. */
static gboolean
venture_time_has_instant_tag(GDateTime *when)
{
	return 0 == g_strcmp0(
		g_time_zone_get_identifier(g_date_time_get_timezone(when)),
		g_time_zone_get_identifier(venture_time_instant_zone()));
}

/* Exactly midnight UTC, to the microsecond. */
static gboolean
venture_time_is_utc_midnight(GDateTime *when)
{
	g_autoptr(GDateTime) utc = NULL;

	utc = g_date_time_to_utc(when);

	return (NULL != utc) &&
	       (0 == g_date_time_get_hour(utc)) &&
	       (0 == g_date_time_get_minute(utc)) &&
	       (0 == g_date_time_get_second(utc)) &&
	       (0 == g_date_time_get_microsecond(utc));
}

/*
 * Takes @when (transfer full) and returns it as an instant: tagged when it
 * is exactly midnight UTC, untouched otherwise, since only midnight is
 * ambiguous. Returns NULL for NULL.
 */
static GDateTime *
venture_time_take_instant(GDateTime *when)
{
	g_autoptr(GDateTime) owned = when;

	if (NULL == owned)
		return NULL;

	if (!venture_time_is_utc_midnight(owned) || venture_time_has_instant_tag(owned))
		return g_steal_pointer(&owned);

	return g_date_time_to_timezone(owned, venture_time_instant_zone());
}

GDateTime *
venture_time_now(void)
{
	/* The clock is an instant even in the microsecond it reads midnight. */
	return venture_time_take_instant(g_date_time_new_now_utc());
}

GDateTime *
venture_time_as_instant(GDateTime *when)
{
	g_return_val_if_fail(NULL != when, NULL);

	return venture_time_take_instant(g_date_time_ref(when));
}

/*
 * Reads @min to @max ASCII digits at @at into @out and moves past them.
 * A longer run of digits is refused rather than split: "03/04/2026" must
 * never be read as the year 3 with a day of 20.
 */
static gboolean
venture_time_scan_number(
	const gchar	**at,
	gint		  min,
	gint		  max,
	gint		 *out
){
	gint count = 0;
	gint value = 0;

	while (g_ascii_isdigit((*at)[count]))
	{
		if (count == max)
			return FALSE;

		value = (value * 10) + ((*at)[count] - '0');
		count++;
	}

	if (count < min)
		return FALSE;

	*at += count;
	*out = value;

	return TRUE;
}

/*
 * What follows the date: a time of day, HH:MM with optional seconds and
 * fraction, then an optional zone -- Z, or an offset as +HH, +HHMM or
 * +HH:MM. No zone means UTC. All of the text has to be read: a trailing
 * offset or "PM" that is skipped is a time several hours from the one
 * written. @seconds receives the time of day and @offset the zone, both
 * in seconds.
 */
static gboolean
venture_time_scan_time(
	const gchar	*at,
	gdouble		*seconds,
	gint		*offset
){
	gint hour;
	gint minute;
	gint second = 0;
	gdouble fraction = 0.0;

	*offset = 0;

	if (!venture_time_scan_number(&at, 1, 2, &hour) || (':' != *at++) ||
	    !venture_time_scan_number(&at, 2, 2, &minute))
		return FALSE;

	if (':' == *at)
	{
		at++;

		if (!venture_time_scan_number(&at, 2, 2, &second))
			return FALSE;

		if (('.' == *at) || (',' == *at))
		{
			gdouble place = 0.1;

			at++;

			if (!g_ascii_isdigit(*at))
				return FALSE;

			for (; g_ascii_isdigit(*at); at++)
			{
				fraction += place * (gdouble)(*at - '0');
				place /= 10.0;
			}
		}
	}

	if ((hour > 23) || (minute > 59) || (second > 59))
		return FALSE;

	while (' ' == *at)
		at++;

	if (('Z' == *at) || ('z' == *at))
		at++;
	else if (('+' == *at) || ('-' == *at))
	{
		gint sign = ('-' == *at) ? -1 : 1;
		gint zone_hour;
		gint zone_minute = 0;

		at++;

		if (!g_ascii_isdigit(at[0]) || !g_ascii_isdigit(at[1]))
			return FALSE;

		zone_hour = ((at[0] - '0') * 10) + (at[1] - '0');
		at += 2;

		if (':' == *at)
		{
			at++;

			if (!venture_time_scan_number(&at, 2, 2, &zone_minute))
				return FALSE;
		}
		else if (('\0' != *at) &&
		         !venture_time_scan_number(&at, 2, 2, &zone_minute))
			return FALSE;

		if ((zone_hour > 23) || (zone_minute > 59))
			return FALSE;

		*offset = sign * ((zone_hour * 3600) + (zone_minute * 60));
	}

	*seconds = (gdouble)((hour * 3600) + (minute * 60) + second) + fraction;

	return '\0' == *at;
}

/*
 * "YYYY-MM-DD", "YYYY/MM/DD" or "MM/DD/YYYY", alone or followed by a time
 * of day. Returns NULL for anything else, and for a day that is not in the
 * calendar. @ambiguous is set when the slashes leave open which number is
 * the month.
 */
static GDateTime *
venture_time_scan_date(
	const gchar	*text,
	gboolean	*ambiguous
){
	g_autoptr(GTimeZone) utc = NULL;
	g_autoptr(GDateTime) midnight = NULL;
	const gchar *at = text;
	gdouble seconds;
	gint offset;
	gint year;
	gint month;
	gint day;

	if (venture_time_scan_number(&at, 4, 4, &year))
	{
		gchar separator = *at;

		if (('-' != separator) && ('/' != separator))
			return NULL;

		at++;

		if (!venture_time_scan_number(&at, 1, 2, &month) || (separator != *at++) ||
		    !venture_time_scan_number(&at, 1, 2, &day))
			return NULL;
	}
	else
	{
		at = text;

		if (!venture_time_scan_number(&at, 1, 2, &month) || ('/' != *at++) ||
		    !venture_time_scan_number(&at, 1, 2, &day) || ('/' != *at++) ||
		    !venture_time_scan_number(&at, 4, 4, &year))
			return NULL;

		/* Half the world writes the day first. Where both readings are
		 * days, neither is safe to choose for somebody else's file. */
		if ((month >= 1) && (month <= 12) && (day >= 1) && (day <= 12) &&
		    (month != day))
		{
			*ambiguous = TRUE;
			return NULL;
		}
	}

	utc = g_time_zone_new_utc();
	midnight = g_date_time_new(utc, year, month, day, 0, 0, 0.0);

	/* Not a day in the calendar: 30 February, month 13. */
	if (NULL == midnight)
		return NULL;

	/* A bare calendar day becomes midnight UTC. An expense dated
	 * "2026-03-14" happened on that day; pinning it to midnight keeps it
	 * inside the month it belongs to. */
	if ('\0' == *at)
		return g_steal_pointer(&midnight);

	if (('T' == *at) || ('t' == *at))
		at++;
	else if (' ' == *at)
	{
		while (' ' == *at)
			at++;
	}
	else
		return NULL;

	if (!venture_time_scan_time(at, &seconds, &offset))
		return NULL;

	/* A time of day was written, so this is an instant even at 00:00. */
	return venture_time_take_instant(g_date_time_add(midnight,
		(GTimeSpan)((seconds * G_TIME_SPAN_SECOND) + 0.5) -
		((GTimeSpan)offset * G_TIME_SPAN_SECOND)));
}

/* Settlement services whose timezone is the business calendar. A weak
 * ref, not an owning one: the database already owns the service, and an
 * extra ref would keep it after the database was gone.
 *
 * business_today_func is set once from the settlement class init. This
 * file is also built into the core library, which has no settlement
 * type, so the reader is a pointer rather than a direct call. */
static GMutex	 business_mu;
static GSList	*business_services;
static gpointer	 business_today_func;

void
venture_time_set_business_today(VentureBusinessTodayFunc func)
{
	g_atomic_pointer_set(&business_today_func, (gpointer)func);
}

static void
business_service_gone(
	gpointer	 data,
	GObject		*object
){
	(void)data;

	g_mutex_lock(&business_mu);
	business_services = g_slist_remove(business_services, object);
	g_mutex_unlock(&business_mu);
}

void
venture_time_watch_business_service(
	gpointer	 service,
	gboolean	 watch
){
	gboolean listed;

	g_return_if_fail(G_IS_OBJECT(service));

	g_mutex_lock(&business_mu);
	listed = (NULL != g_slist_find(business_services, service));

	if (watch && !listed)
		business_services = g_slist_prepend(business_services, service);
	else if (!watch && listed)
		business_services = g_slist_remove(business_services, service);

	g_mutex_unlock(&business_mu);

	/* The weak call takes the object's lock. The notify takes this
	 * mutex. Doing it while the mutex is held deadlocks a service
	 * destroyed on another thread. The caller of the property setter
	 * holds a ref, so the service cannot finish finalizing here. */
	if (watch && !listed)
		g_object_weak_ref(G_OBJECT(service), business_service_gone, NULL);
	else if (!watch && listed)
		g_object_weak_unref(G_OBJECT(service), business_service_gone, NULL);
}

/* Services held for the length of one read, so a database torn down on
 * another thread cannot free one under us. */
static GPtrArray *
business_services_held(void)
{
	GPtrArray *held;
	GSList *link;

	held = g_ptr_array_new_with_free_func(g_object_unref);
	g_mutex_lock(&business_mu);

	for (link = business_services; NULL != link; link = link->next)
		g_ptr_array_add(held, g_object_ref(link->data));

	g_mutex_unlock(&business_mu);

	return held;
}

GTimeZone *
venture_time_business_zone(void)
{
	g_autoptr(GPtrArray) held = NULL;
	g_autofree gchar *agreed = NULL;
	guint i;

	held = business_services_held();

	for (i = 0; i < held->len; i++)
	{
		g_autofree gchar *name = NULL;

		g_object_get(g_ptr_array_index(held, i), "timezone", &name, NULL);

		if ((NULL == name) || ('\0' == name[0]))
			continue;

		if (NULL == agreed)
		{
			agreed = g_steal_pointer(&name);
			continue;
		}

		/* Two installs in one process, two calendars. Guessing
		 * would date one of them on the other's day. */
		if (0 != g_strcmp0(agreed, name))
			return NULL;
	}

	if (NULL == agreed)
		return NULL;

	return venture_time_get_timezone(agreed);
}

/*
 * Midnight UTC on the business date, plus @offset days. The date itself
 * comes from the reader the settlement service registered, which is
 * venture_settlement_service_today(), so a word and a generated invoice
 * cannot disagree about which day it is. No reader, no configured zone,
 * or two dates that disagree, keeps the process-local date.
 */
static GDateTime *
business_relative_day(gint offset)
{
	g_autoptr(GPtrArray) held = NULL;
	g_autoptr(GDateTime) today = NULL;
	VentureBusinessTodayFunc read_today;
	gboolean disagree;
	guint i;

	read_today = (VentureBusinessTodayFunc)g_atomic_pointer_get(&business_today_func);
	held = business_services_held();
	disagree = FALSE;

	for (i = 0; (NULL != read_today) && (i < held->len); i++)
	{
		gpointer service;
		g_autofree gchar *name = NULL;
		g_autoptr(GDateTime) day = NULL;

		service = g_ptr_array_index(held, i);
		g_object_get(service, "timezone", &name, NULL);

		if ((NULL == name) || ('\0' == name[0]))
			continue;

		day = read_today(service);

		if (NULL == day)
			continue;

		if (NULL == today)
		{
			today = g_steal_pointer(&day);
			continue;
		}

		if (!venture_time_equal(today, day))
		{
			disagree = TRUE;
			break;
		}
	}

	if ((NULL == today) || disagree)
	{
		g_clear_pointer(&today, g_date_time_unref);
		today = venture_time_today(NULL);
	}

	if (0 == offset)
		return g_steal_pointer(&today);

	return g_date_time_add_days(today, offset);
}

GDateTime *
venture_time_from_string(
	const gchar	 *text,
	GError		**error
){
	g_autofree gchar *trimmed = NULL;
	g_autoptr(GTimeZone) utc = NULL;
	g_autoptr(GDateTime) parsed = NULL;
	gboolean ambiguous = FALSE;

	g_return_val_if_fail(NULL != text, NULL);

	trimmed = g_strstrip(g_strdup(text));

	if ('\0' == trimmed[0])
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		                    "Cannot parse an empty string as a timestamp");
		return NULL;
	}

	utc = g_time_zone_new_utc();

	/* Relative words first: they are unambiguous and common in AI tool
	 * arguments, where "today" is far more likely than a literal date. */
	if (0 == g_ascii_strcasecmp(trimmed, "now"))
		return venture_time_now();

	if (0 == g_ascii_strcasecmp(trimmed, "today"))
		return business_relative_day(0);

	if ((0 == g_ascii_strcasecmp(trimmed, "yesterday")) ||
	    (0 == g_ascii_strcasecmp(trimmed, "tomorrow")))
	{
		GDateTime *day;

		day = business_relative_day(
			(0 == g_ascii_strcasecmp(trimmed, "yesterday")) ? -1 : 1);

		if (NULL == day)
			g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
			            "\"%s\" is not a date in this calendar", text);

		return day;
	}

	/* A full ISO 8601 timestamp: let GLib do it, since it handles offsets,
	 * fractional seconds, week dates and the Z suffix correctly. */
	if ((NULL != strchr(trimmed, 'T')) ||
	    (NULL != strchr(trimmed, 'Z')) ||
	    (NULL != strchr(trimmed, '+')))
		parsed = g_date_time_new_from_iso8601(trimmed, utc);

	if (NULL != parsed)
	{
		g_autoptr(GDateTime) in_utc = g_date_time_to_utc(parsed);

		if (NULL != in_utc)
		{
			g_autofree gchar *calendar = NULL;

			/* VENTURE's own spelling of a calendar date stays one;
			 * every other spelling of a time of day is an instant.
			 * See the comment at the top of this file. */
			calendar = g_date_time_format(in_utc, VENTURE_TIME_CALENDAR_SPELLING);

			if (0 == g_strcmp0(calendar, trimmed))
				return g_steal_pointer(&in_utc);

			return venture_time_take_instant(g_steal_pointer(&in_utc));
		}
	}

	/* The spellings GLib does not take: a date alone, a space before the
	 * time, a time without seconds (what an HTML datetime box submits),
	 * and slashes. */
	{
		g_autoptr(GDateTime) when = venture_time_scan_date(trimmed, &ambiguous);

		if (NULL != when)
			return g_steal_pointer(&when);
	}

	/* A bare integer is an epoch timestamp in seconds or milliseconds. */
	{
		gchar *end = NULL;
		gint64 epoch;

		errno = 0;
		epoch = g_ascii_strtoll(trimmed, &end, 10);

		if ((0 == errno) && (NULL != end) && ('\0' == *end) &&
		    (trimmed != end))
		{
			g_autoptr(GDateTime) when = NULL;

			when = g_date_time_new_from_unix_utc(
				(epoch > VENTURE_TIME_MILLISECOND_THRESHOLD) ? epoch / 1000 : epoch);

			/* An epoch number is always an instant. One outside the
			 * calendar GLib keeps falls through to the refusal. */
			if (NULL != when)
				return venture_time_take_instant(g_steal_pointer(&when));
		}
	}

	/* Every caller may read error->message on NULL, so no path above
	 * returns NULL on its own. */
	if (ambiguous)
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		            "\"%s\" could be month first or day first. Write the "
		            "date as YYYY-MM-DD", text);
	else
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		            "\"%s\" is not a timestamp I recognise. Use an ISO 8601 "
		            "timestamp, YYYY-MM-DD, or one of: now, today, yesterday, "
		            "tomorrow", text);

	return NULL;
}

gchar *
venture_time_to_string(GDateTime *when)
{
	g_autoptr(GDateTime) utc = NULL;

	if (NULL == when)
		return NULL;

	/* Normalising to UTC before formatting means a value read back is
	 * byte-identical regardless of the zone it was created in, which
	 * matters for comparing exports and for database indexes. */
	utc = g_date_time_to_utc(when);

	if (NULL == utc)
		return NULL;

	/* An instant at midnight UTC spells its fraction out, so it is not
	 * read back as the calendar date "...T00:00:00Z" names. */
	if (venture_time_has_instant_tag(when))
		return g_date_time_format(utc, "%Y-%m-%dT%H:%M:%S.%fZ");

	return g_date_time_format_iso8601(utc);
}

gchar *
venture_time_to_date_string(
	GDateTime	*when,
	GTimeZone	*timezone
){
	g_autoptr(GTimeZone) tz = NULL;
	g_autoptr(GDateTime) local = NULL;

	g_autoptr(GDateTime) utc = NULL;

	if (NULL == when)
		return NULL;

	/* Midnight UTC to the microsecond is how a calendar date is stored
	 * (venture_time_from_string() on "2026-03-01", or on "today"), and a
	 * calendar date has no zone to convert: rendered in New York, 1 March
	 * became 28 February on every list while the record page, which reads
	 * the stored value, still said 1 March. An instant that falls on that
	 * midnight is tagged as one and keeps the caller's zone like any other. */
	utc = g_date_time_to_utc(when);

	if ((NULL != utc) && venture_time_is_calendar_date(when))
		return g_date_time_format(utc, "%Y-%m-%d");

	tz = (NULL != timezone) ? g_time_zone_ref(timezone) : g_time_zone_new_utc();
	local = g_date_time_to_timezone(when, tz);

	if (NULL == local)
		return NULL;

	return g_date_time_format(local, "%Y-%m-%d");
}

gchar *
venture_time_to_display_string(
	GDateTime	*when,
	GTimeZone	*timezone
){
	g_autoptr(GTimeZone) tz = NULL;
	g_autoptr(GDateTime) local = NULL;

	if (NULL == when)
		return NULL;

	tz = (NULL != timezone) ? g_time_zone_ref(timezone) : g_time_zone_new_utc();
	local = g_date_time_to_timezone(when, tz);

	if (NULL == local)
		return NULL;

	return g_date_time_format(local, "%-d %b %Y, %H:%M");
}

gchar *
venture_time_to_relative_string(GDateTime *when)
{
	g_autoptr(GDateTime) now = NULL;
	GTimeSpan span;
	gboolean future;
	gint64 seconds;
	gint64 magnitude;
	const gchar *unit;

	if (NULL == when)
		return NULL;

	now = venture_time_now();
	span = g_date_time_difference(now, when);
	future = (span < 0);
	seconds = ABS(span) / G_TIME_SPAN_SECOND;

	if (seconds < 45)
		return g_strdup("just now");

	/* Step down through the units and stop at the first that gives a
	 * number a person would actually say. */
	if (seconds < 3600)
	{
		magnitude = seconds / 60;
		unit = "minute";
	}
	else if (seconds < 86400)
	{
		magnitude = seconds / 3600;
		unit = "hour";
	}
	else if (seconds < 2592000)
	{
		magnitude = seconds / 86400;
		unit = "day";
	}
	else if (seconds < 31536000)
	{
		magnitude = seconds / 2592000;
		unit = "month";
	}
	else
	{
		magnitude = seconds / 31536000;
		unit = "year";
	}

	if (future)
	{
		return g_strdup_printf("in %" G_GINT64_FORMAT " %s%s",
		                       magnitude, unit, (1 == magnitude) ? "" : "s");
	}

	return g_strdup_printf("%" G_GINT64_FORMAT " %s%s ago",
	                       magnitude, unit, (1 == magnitude) ? "" : "s");
}

GDateTime *
venture_time_today(GTimeZone *timezone)
{
	g_autoptr(GTimeZone) utc = g_time_zone_new_utc();
	g_autoptr(GTimeZone) local = NULL;
	g_autoptr(GDateTime) now = NULL;

	if (NULL == timezone)
		timezone = local = g_time_zone_new_local();

	/* The calendar date is read in @timezone; the instant that names it is
	 * midnight UTC, the same encoding a date picker submits. */
	now = g_date_time_new_now(timezone);

	return g_date_time_new(utc, g_date_time_get_year(now),
	                       g_date_time_get_month(now),
	                       g_date_time_get_day_of_month(now),
	                       0, 0, 0.0);
}

GTimeZone *
venture_time_get_timezone(const gchar *name)
{
	GTimeZone *tz;

	if ((NULL == name) || ('\0' == name[0]))
		return g_time_zone_new_local();

	tz = g_time_zone_new_identifier(name);

	if (NULL == tz)
	{
		/* A bad timezone in configuration should not stop the server
		 * from starting; falling back to local time is wrong by at most
		 * a few hours and the warning says so. */
		g_warning("Unknown timezone \"%s\"; falling back to local time",
		          name);
		return g_time_zone_new_local();
	}

	return tz;
}

gboolean
venture_time_equal(
	GDateTime	*a,
	GDateTime	*b
){
	if (a == b)
		return TRUE;

	if ((NULL == a) || (NULL == b))
		return FALSE;

	return (0 == g_date_time_compare(a, b));
}

gboolean
venture_time_is_calendar_date(
	GDateTime	*date
){
	g_return_val_if_fail(NULL != date, FALSE);

	/* A value that says it is an instant is one. An untagged midnight UTC
	 * is still taken for a calendar date: that is how every date has always
	 * been stored, and a stored instant from before the tag existed cannot
	 * be told apart from one. */
	if (venture_time_has_instant_tag(date))
		return FALSE;

	return venture_time_is_utc_midnight(date);
}

static gint
calendar_day_cmp(
	GDateTime	*day,
	GDateTime	*other
){
	gint year;
	gint month;
	gint day_of_month;
	gint other_year;
	gint other_month;
	gint other_day;

	year = g_date_time_get_year(day);
	month = g_date_time_get_month(day);
	day_of_month = g_date_time_get_day_of_month(day);
	other_year = g_date_time_get_year(other);
	other_month = g_date_time_get_month(other);
	other_day = g_date_time_get_day_of_month(other);

	if (year != other_year)
		return (year < other_year) ? -1 : 1;
	if (month != other_month)
		return (month < other_month) ? -1 : 1;
	if (day_of_month != other_day)
		return (day_of_month < other_day) ? -1 : 1;
	return 0;
}

GDateTime *
venture_time_on_calendar(
	GDateTime	*when,
	GTimeZone	*zone
){
	g_return_val_if_fail(NULL != when, NULL);
	g_return_val_if_fail(NULL != zone, NULL);

	return venture_time_is_calendar_date(when)
		? g_date_time_to_utc(when) : g_date_time_to_timezone(when, zone);
}

/*
 * The day @date names in @zone, or %NULL when it is a time of day. A calendar
 * date names its UTC day. So does midnight on the zone's own clock: that is
 * what a receipt form offers for "today", and nobody means the instant.
 */
static GDateTime *
named_day(
	GDateTime	*date,
	GTimeZone	*zone
){
	g_autoptr(GDateTime) local = NULL;

	if (venture_time_is_calendar_date(date))
		return g_date_time_to_utc(date);
	local = g_date_time_to_timezone(date, zone);
	if ((NULL == local) || (0 != g_date_time_get_hour(local)) ||
	    (0 != g_date_time_get_minute(local)) || (0 != g_date_time_get_second(local)) ||
	    (0 != g_date_time_get_microsecond(local)))
		return NULL;
	return g_steal_pointer(&local);
}

gboolean
venture_time_precedes(
	GDateTime	*date,
	GDateTime	*earliest,
	GTimeZone	*zone
){
	g_autoptr(GTimeZone) local = NULL;
	g_autoptr(GDateTime) earliest_utc = NULL;
	g_autoptr(GDateTime) on_day = NULL;

	if ((NULL == date) || (NULL == earliest))
		return FALSE;

	if (NULL == zone)
		zone = local = g_time_zone_new_local();

	if (!venture_time_is_calendar_date(earliest))
	{
		g_autoptr(GDateTime) named = named_day(date, zone);
		g_autoptr(GDateTime) earliest_local = NULL;

		/* Two real timestamps keep instant order, so 10:00 still precedes
		 * an approval stored at 15:00 the same day. */
		if (NULL == named)
			return g_date_time_compare(date, earliest) < 0;
		/* A date without a time of day is the whole day: a receipt dated
		 * today does not precede an invoice sent at ten this morning. */
		earliest_local = g_date_time_to_timezone(earliest, zone);
		if (NULL == earliest_local)
			return g_date_time_compare(date, earliest) < 0;
		return calendar_day_cmp(named, earliest_local) < 0;
	}

	earliest_utc = g_date_time_to_utc(earliest);
	/* A calendar date's day is the UTC day it encodes. Converting that
	 * midnight into the business zone would name the day before. */
	if (venture_time_is_calendar_date(date))
		on_day = g_date_time_to_utc(date);
	else
		on_day = g_date_time_to_timezone(date, zone);

	if ((NULL == earliest_utc) || (NULL == on_day))
		return g_date_time_compare(date, earliest) < 0;

	return calendar_day_cmp(on_day, earliest_utc) < 0;
}
