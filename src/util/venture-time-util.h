/*
 * venture-time-util.h - Timestamp parsing and formatting
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Timestamps enter VENTURE from marketplace CSV exports, web forms, REST
 * bodies, AI tool calls and the database, and no two of them agree on a
 * format. These helpers accept every shape that actually turns up and emit
 * exactly one, so what goes into storage is always the same.
 *
 * Everything is stored in UTC. Display and period boundaries convert to the
 * configured timezone at the edge; nothing in the middle of the system has
 * to think about it.
 */

#ifndef VENTURE_TIME_UTIL_H
#define VENTURE_TIME_UTIL_H

#if !defined(VENTURE_INSIDE) && !defined(VENTURE_COMPILATION)
#error "Only <venture.h> can be included directly."
#endif

#include <glib.h>

G_BEGIN_DECLS

/**
 * venture_time_now:
 *
 * Returns: (transfer full): the current instant in UTC; at exactly
 *   midnight UTC it is tagged as an instant (see venture_time_as_instant())
 */
GDateTime *
venture_time_now(void);

/**
 * venture_time_as_instant:
 * @when: a point in time
 *
 * Marks @when as an instant rather than a calendar date. Only exactly
 * midnight UTC is ambiguous -- it is also how a calendar date is stored --
 * so only then does the result differ: it is the same moment, held in an
 * offset-zero zone that venture_time_is_calendar_date() recognises and that
 * venture_time_to_string() writes as "YYYY-MM-DDT00:00:00.000000Z". Any
 * other value comes back as it was.
 *
 * Returns: (transfer full): @when as an instant
 */
GDateTime *
venture_time_as_instant(GDateTime *when);

/**
 * venture_time_from_string:
 * @text: the timestamp to parse
 * @error: (out) (optional): return location for a #GError
 *
 * Parses a timestamp. Accepted forms, in the order they are tried:
 *
 *   - ISO 8601 with an offset or a Z suffix
 *   - "YYYY-MM-DD HH:MM[:SS]" or with a "T" between, in UTC unless a Z or
 *     an offset ("+02", "-0500", "+05:30") follows
 *   - "YYYY-MM-DD", becoming midnight UTC on that day
 *   - "YYYY/MM/DD" and "MM/DD/YYYY", which is what a spreadsheet exports,
 *     with or without a time. The month comes first only where the text can
 *     be read no other way: "03/14/2026" is 14 March, and "03/04/2026",
 *     which is 3 April to half its readers, is refused
 *   - a bare integer, interpreted as seconds since the epoch, or as
 *     milliseconds if it is large enough that seconds would place it
 *     beyond the year 5000
 *   - "now", "today", "yesterday", "tomorrow"
 *
 * "today", "yesterday" and "tomorrow" are the business date: midnight UTC
 * on that day in the zone venture_settlement_service_today() reads, which
 * is the organization's configured calendar rather than the zone the
 * process runs in. With no business zone configured they are the
 * process-local date, as before. "now" is the current instant. A full
 * date or an instant with an offset is not read in that zone.
 *
 * A date without a time of day ("YYYY-MM-DD", "today" ...) is a calendar
 * date, midnight UTC on that day. So is exactly "YYYY-MM-DDT00:00:00Z",
 * which is how venture_time_to_string() writes a calendar date. Any other
 * text with a time of day is an instant, and one that lands on midnight UTC
 * ("2026-11-28T00:00:00.000Z", "...+00:00", an epoch, "now") is returned
 * tagged as one; see venture_time_as_instant().
 *
 * All of the text must be understood. A day not in the calendar
 * ("2026-02-30"), or anything left over after the time, is refused.
 *
 * Returns: (transfer full) (nullable): the parsed instant in UTC, or %NULL
 *   with @error set
 */
GDateTime *
venture_time_from_string(
	const gchar	 *text,
	GError		**error
);

/**
 * venture_time_to_string:
 * @when: (nullable): the instant to format
 *
 * Formats as ISO 8601 in UTC. This is the canonical stored and transmitted
 * form. A calendar date is "YYYY-MM-DDT00:00:00Z"; an instant tagged by
 * venture_time_as_instant() is "YYYY-MM-DDT00:00:00.000000Z", so reading it
 * back with venture_time_from_string() keeps it an instant.
 *
 * Returns: (transfer full) (nullable): the formatted timestamp, or %NULL
 */
gchar *
venture_time_to_string(GDateTime *when);

/**
 * venture_time_to_date_string:
 * @when: (nullable): the instant to format
 * @timezone: (nullable): the timezone to render in; %NULL means UTC
 *
 * Formats as "YYYY-MM-DD" in @timezone. Used wherever only the calendar day
 * matters, such as an expense date. A value at exactly midnight UTC is a
 * stored calendar date and is formatted as that date, whatever @timezone is.
 *
 * Returns: (transfer full) (nullable): the formatted date, or %NULL
 */
gchar *
venture_time_to_date_string(
	GDateTime	*when,
	GTimeZone	*timezone
);

/**
 * venture_time_to_display_string:
 * @when: (nullable): the instant to format
 * @timezone: (nullable): the timezone to render in
 *
 * Formats for a human, as "14 Mar 2026, 09:32".
 *
 * Returns: (transfer full) (nullable): the formatted timestamp
 */
gchar *
venture_time_to_display_string(
	GDateTime	*when,
	GTimeZone	*timezone
);

/**
 * venture_time_to_relative_string:
 * @when: (nullable): the instant to describe
 *
 * Describes an instant relative to now, as "3 minutes ago", "in 2 days" or
 * "just now". Used in activity feeds and list views where the exact time is
 * noise.
 *
 * Returns: (transfer full) (nullable): the description
 */
gchar *
venture_time_to_relative_string(GDateTime *when);

/**
 * venture_time_today:
 * @timezone: (nullable): the zone whose calendar date "today" means; %NULL
 *   means the process-local zone
 *
 * The calendar date current in @timezone, encoded as midnight UTC on that
 * date -- the same instant a date picker submits for it. A business date
 * must be read in the configured zone, not the zone the process happens to
 * run in, or an evening acceptance issues tomorrow's invoice.
 *
 * Returns: (transfer full): midnight UTC on today's date in @timezone
 */
GDateTime *
venture_time_today(GTimeZone *timezone);

/**
 * venture_time_get_timezone:
 * @name: (nullable): an IANA timezone name
 *
 * Resolves a timezone by name, falling back to local time with a warning if
 * the name is not recognised -- a mistyped timezone in configuration should
 * degrade rather than prevent startup.
 *
 * Returns: (transfer full): a #GTimeZone
 */
GTimeZone *
venture_time_get_timezone(const gchar *name);

/**
 * venture_time_equal:
 * @a: (nullable): the first instant
 * @b: (nullable): the second instant
 *
 * Returns: %TRUE if both are %NULL or both denote the same instant
 */
gboolean
venture_time_equal(
	GDateTime	*a,
	GDateTime	*b
);

/**
 * venture_time_is_calendar_date:
 * @date: an instant
 *
 * A calendar date is stored as midnight UTC on its day. An instant that
 * falls on that midnight is tagged as one when it is parsed from text with a
 * time of day, read from the clock, or passed through
 * venture_time_as_instant(), and is never a calendar date. An untagged
 * midnight -- every value stored before the tag existed, or a day built in
 * memory -- is still taken for a calendar date. Settlement's date rules and
 * the recurring sweep both need the distinction, so it lives in one place.
 *
 * Returns: %TRUE if @date is exactly midnight UTC and not tagged as an
 *   instant
 */
gboolean
venture_time_is_calendar_date(
	GDateTime	*date
);

/**
 * venture_time_on_calendar:
 * @when: a stored date or instant
 * @zone: the zone an instant is read in
 *
 * @when placed on the calendar its year, month and day are read from. A
 * calendar date names the same day everywhere, so it stays at midnight UTC;
 * converting it to a zone west of UTC would name the day before. An instant
 * is converted to @zone.
 *
 * Returns: (transfer full) (nullable): the date and time whose fields are
 *   the day meant, or %NULL when it is out of range
 */
GDateTime *
venture_time_on_calendar(
	GDateTime	*when,
	GTimeZone	*zone
);

/**
 * venture_time_precedes:
 * @date: the event being judged
 * @earliest: (nullable): the event it must not precede
 * @zone: (nullable): the business zone the days are read in
 *
 * A calendar date names a business day, stored as midnight UTC, not the
 * instant of that midnight. An event on that day does not precede it, which
 * is what makes a timestamp from earlier the same morning valid east of UTC,
 * where the day's encoded midnight is still ahead of the clock. A real
 * timestamp precedes another real timestamp only when it is earlier.
 * The rule holds the other way round: a @date that is a calendar date, or
 * midnight on @zone's clock (what a receipt form offers for today), names its
 * whole day and does not precede a timestamp later that day.
 * A calendar date is read as its UTC year-month-day; a real timestamp is
 * read as the year-month-day in @zone (the process zone when @zone is %NULL).
 *
 * Returns: %TRUE if @date is earlier than the day or instant @earliest names
 */
gboolean
venture_time_precedes(
	GDateTime	*date,
	GDateTime	*earliest,
	GTimeZone	*zone
);

G_END_DECLS

#endif /* VENTURE_TIME_UTIL_H */
