/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <venture.h>
#include <string.h>

G_DEFINE_BOXED_TYPE(VentureICalEvent, venture_ical_event, venture_ical_event_copy, venture_ical_event_free)
VentureICalEvent *venture_ical_event_new(void) { return g_new0(VentureICalEvent, 1); }
VentureICalEvent *venture_ical_event_copy(const VentureICalEvent *event)
{
	VentureICalEvent *copy;
	g_return_val_if_fail(event != NULL, NULL);
	copy = venture_ical_event_new();
	copy->uid = g_strdup(event->uid);
	copy->summary = g_strdup(event->summary);
	copy->description = g_strdup(event->description);
	copy->status = g_strdup(event->status);
	copy->rrule = g_strdup(event->rrule);
	copy->starts = event->starts ? g_date_time_ref(event->starts) : NULL;
	copy->ends = event->ends ? g_date_time_ref(event->ends) : NULL;
	copy->last_modified = event->last_modified ? g_date_time_ref(event->last_modified) : NULL;
	copy->sequence = event->sequence;
	copy->all_day = event->all_day;
	copy->location = g_strdup(event->location);
	copy->alarm_minutes = event->alarm_minutes;
	return copy;
}
void venture_ical_event_free(VentureICalEvent *event)
{
	if (!event) return;
	g_free(event->uid); g_free(event->summary); g_free(event->description); g_free(event->status); g_free(event->rrule);
	g_free(event->location);
	g_clear_pointer(&event->starts, g_date_time_unref);
	g_clear_pointer(&event->ends, g_date_time_unref);
	g_clear_pointer(&event->last_modified, g_date_time_unref);
	g_free(event);
}

/* RFC 5545 3.3.11: backslash escapes in TEXT values. */
static gchar *unescape(const gchar *value)
{
	GString *out = g_string_new(NULL);
	const gchar *p;
	for (p = value ? value : ""; *p; p++) {
		if (*p == '\\' && p[1]) {
			p++;
			if (*p == 'n' || *p == 'N') g_string_append_c(out, '\n');
			else g_string_append_c(out, *p);
		} else g_string_append_c(out, *p);
	}
	return g_string_free(out, FALSE);
}
/* Unfold: a CRLF or LF followed by a space or tab continues the line. */
static gchar *unfold(const gchar *text)
{
	GString *out = g_string_new(NULL);
	const gchar *p;
	for (p = text; *p; p++) {
		if (*p == '\r') continue;
		if (*p == '\n' && (p[1] == ' ' || p[1] == '\t')) { p++; continue; }
		g_string_append_c(out, *p);
	}
	return g_string_free(out, FALSE);
}
static gint digits(const gchar *s, guint n)
{
	gint value = 0;
	guint i;
	for (i = 0; i < n; i++) {
		if (!g_ascii_isdigit(s[i])) return -1;
		value = value * 10 + (s[i] - '0');
	}
	return value;
}
/* DATE (YYYYMMDD) or DATE-TIME (YYYYMMDDTHHMMSS[Z]); a TZID parameter names
 * the zone, a trailing Z is UTC, and a floating time is read as UTC. */
static GDateTime *parse_date(const gchar *value, const gchar *tzid, gboolean *all_day)
{
	g_autoptr(GTimeZone) zone = NULL;
	g_autoptr(GDateTime) local = NULL;
	gint y, m, d, hh = 0, mm = 0, ss = 0;
	gsize length = strlen(value);
	if (length != 8 && length != 15 && length != 16) return NULL;
	y = digits(value, 4); m = digits(value + 4, 2); d = digits(value + 6, 2);
	if (y < 0 || m < 1 || d < 1) return NULL;
	if (length == 8) { if (all_day) *all_day = TRUE; }
	else {
		if (value[8] != 'T') return NULL;
		hh = digits(value + 9, 2); mm = digits(value + 11, 2); ss = digits(value + 13, 2);
		if (hh < 0 || mm < 0 || ss < 0) return NULL;
		if (length == 16 && value[15] != 'Z') return NULL;
	}
	if (length == 16) zone = g_time_zone_new_utc();
	else if (tzid && *tzid) zone = g_time_zone_new_identifier(tzid);
	if (!zone) zone = g_time_zone_new_utc();
	local = g_date_time_new(zone, y, m, d, hh, mm, (gdouble)ss);
	return local ? g_date_time_to_utc(local) : NULL;
}
/* NAME;PARAM=value;PARAM="quoted:value":VALUE */
static gboolean split_line(const gchar *line, gchar **name, gchar **tzid, gboolean *is_date, gchar **value)
{
	const gchar *p = line, *colon = NULL, *name_end = NULL;
	gboolean quoted = FALSE;
	for (; *p; p++) {
		if (*p == '"') quoted = !quoted;
		else if (!quoted && (*p == ';' || *p == ':') && !name_end) name_end = p;
		if (!quoted && *p == ':') { colon = p; break; }
	}
	if (!colon || !name_end || name_end == line) return FALSE;
	*name = g_ascii_strup(line, name_end - line);
	*value = g_strdup(colon + 1);
	*tzid = NULL;
	*is_date = FALSE;
	if (*name_end == ';') {
		g_autofree gchar *params = g_strndup(name_end + 1, colon - name_end - 1);
		g_auto(GStrv) parts = g_strsplit(params, ";", -1);
		guint i;
		for (i = 0; parts[i]; i++) {
			gchar *eq = strchr(parts[i], '=');
			if (!eq) continue;
			*eq = '\0';
			if (!g_ascii_strcasecmp(parts[i], "TZID")) {
				g_autofree gchar *raw = g_strdup(eq + 1);
				g_free(*tzid);
				*tzid = g_strdup(g_strstrip(g_strdelimit(raw, "\"", ' ')));
			} else if (!g_ascii_strcasecmp(parts[i], "VALUE") && !g_ascii_strcasecmp(eq + 1, "DATE")) *is_date = TRUE;
		}
	}
	return TRUE;
}
VentureICalEvent *venture_ical_event_parse(const gchar *text, GError **error)
{
	g_autofree gchar *flat = NULL;
	g_auto(GStrv) lines = NULL;
	VentureICalEvent *event = NULL;
	gboolean inside = FALSE, ended = FALSE;
	guint i;
	g_return_val_if_fail(text != NULL, NULL);
	flat = unfold(text);
	lines = g_strsplit(flat, "\n", -1);
	for (i = 0; lines[i] && !ended; i++) {
		g_autofree gchar *name = NULL, *tzid = NULL, *value = NULL;
		gboolean is_date = FALSE;
		if (!*lines[i] || !split_line(lines[i], &name, &tzid, &is_date, &value)) continue;
		if (!inside) {
			if (!g_strcmp0(name, "BEGIN") && !g_ascii_strcasecmp(value, "VEVENT")) { inside = TRUE; event = venture_ical_event_new(); }
			continue;
		}
		if (!g_strcmp0(name, "END") && !g_ascii_strcasecmp(value, "VEVENT")) { ended = TRUE; break; }
		if (!g_strcmp0(name, "BEGIN")) {
			/* Skip nested components such as VALARM. */
			for (i++; lines[i]; i++) if (g_str_has_prefix(lines[i], "END:")) break;
			if (!lines[i]) break;
			continue;
		}
		if (!g_strcmp0(name, "UID")) { g_free(event->uid); event->uid = g_strstrip(unescape(value)); }
		else if (!g_strcmp0(name, "SUMMARY")) { g_free(event->summary); event->summary = unescape(value); }
		else if (!g_strcmp0(name, "DESCRIPTION")) { g_free(event->description); event->description = unescape(value); }
		else if (!g_strcmp0(name, "LOCATION")) { g_free(event->location); event->location = unescape(value); }
		else if (!g_strcmp0(name, "STATUS")) { g_free(event->status); event->status = g_ascii_strup(g_strstrip(value), -1); }
		else if (!g_strcmp0(name, "RRULE")) { g_free(event->rrule); event->rrule = g_strdup(g_strstrip(value)); }
		else if (!g_strcmp0(name, "SEQUENCE")) event->sequence = g_ascii_strtoll(value, NULL, 10);
		else if (!g_strcmp0(name, "DTSTART")) { g_clear_pointer(&event->starts, g_date_time_unref); event->starts = parse_date(g_strstrip(value), tzid, &event->all_day); }
		else if (!g_strcmp0(name, "DTEND")) { g_clear_pointer(&event->ends, g_date_time_unref); event->ends = parse_date(g_strstrip(value), tzid, NULL); }
		else if (!g_strcmp0(name, "LAST-MODIFIED")) { g_clear_pointer(&event->last_modified, g_date_time_unref); event->last_modified = parse_date(g_strstrip(value), NULL, NULL); }
	}
	if (!event) { g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND, "The calendar holds no VEVENT"); return NULL; }
	if (venture_string_is_empty(event->uid) || !event->starts) {
		venture_ical_event_free(event);
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION, "A VEVENT needs a UID and a DTSTART");
		return NULL;
	}
	/* An all-day event is exclusive of its DTEND date; a bare date lasts the day. */
	if (event->all_day && !event->ends) event->ends = g_date_time_add_days(event->starts, 1);
	return event;
}
/* RFC 5545 DATE. The year is printed with %04d because GDateTime's range
 * is 1..9999 (always four digits) and g_date_time_format()'s %Y is not
 * padded: year 313 became "3130603", which this file's parser rejects. */
gchar *
venture_icalendar_format_date(GDateTime *date)
{
	g_return_val_if_fail(NULL != date, NULL);

	return g_strdup_printf("%04d%02d%02d",
		g_date_time_get_year(date),
		g_date_time_get_month(date),
		g_date_time_get_day_of_month(date));
}

/* UTC DATE-TIME with a Z suffix. Same four-digit year as
 * venture_icalendar_format_date(). */
gchar *
venture_icalendar_format_utc(GDateTime *date)
{
	g_autoptr(GDateTime) utc = NULL;

	g_return_val_if_fail(NULL != date, NULL);

	utc = g_date_time_to_utc(date);

	if (NULL == utc)
		return NULL;

	return g_strdup_printf("%04d%02d%02dT%02d%02d%02dZ",
		g_date_time_get_year(utc),
		g_date_time_get_month(utc),
		g_date_time_get_day_of_month(utc),
		g_date_time_get_hour(utc),
		g_date_time_get_minute(utc),
		g_date_time_get_second(utc));
}

/* Writes one VEVENT. @dates says whether an all-day event is written with
 * DATE values: the unified calendar's feed does, while the CalDAV push
 * keeps writing DATE-TIMEs as it always has, because changing what it
 * sends would rewrite every all-day event on the operator's server. */
static void
append_vevent(GString *calendar, const VentureICalEvent *event, GDateTime *stamp, gboolean dates)
{
	g_autoptr(GDateTime) now = NULL;
	now = stamp ? g_date_time_ref(stamp) : venture_time_now();
	g_string_append(calendar, "BEGIN:VEVENT\r\n");
	venture_activity_calendar_append_line(calendar, "UID", event->uid, FALSE);
	venture_activity_calendar_append_date(calendar, "DTSTAMP", now);
	if (dates && event->all_day)
	{
		g_autoptr(GDateTime) start = g_date_time_to_utc(event->starts);
		g_autofree gchar *first = venture_icalendar_format_date(start);
		venture_activity_calendar_append_line(calendar, "DTSTART;VALUE=DATE", first, FALSE);
		if (event->ends)
		{
			g_autoptr(GDateTime) end = g_date_time_to_utc(event->ends);
			g_autofree gchar *last = venture_icalendar_format_date(end);
			venture_activity_calendar_append_line(calendar, "DTEND;VALUE=DATE", last, FALSE);
		}
	}
	else
	{
		venture_activity_calendar_append_date(calendar, "DTSTART", event->starts);
		if (event->ends) venture_activity_calendar_append_date(calendar, "DTEND", event->ends);
	}
	venture_activity_calendar_append_line(calendar, "SUMMARY", event->summary ? event->summary : "", TRUE);
	if (event->description && *event->description) venture_activity_calendar_append_line(calendar, "DESCRIPTION", event->description, TRUE);
	if (event->location && *event->location) venture_activity_calendar_append_line(calendar, "LOCATION", event->location, TRUE);
	venture_activity_calendar_append_line(calendar, "STATUS", event->status && *event->status ? event->status : "CONFIRMED", FALSE);
	if (event->rrule && *event->rrule) venture_activity_calendar_append_line(calendar, "RRULE", event->rrule, FALSE);
	if (event->last_modified) venture_activity_calendar_append_date(calendar, "LAST-MODIFIED", event->last_modified);
	{
		g_autofree gchar *sequence = g_strdup_printf("%" G_GINT64_FORMAT, event->sequence);
		venture_activity_calendar_append_line(calendar, "SEQUENCE", sequence, FALSE);
	}
	if (event->alarm_minutes > 0)
	{
		g_autofree gchar *trigger = g_strdup_printf("-PT%" G_GINT64_FORMAT "M", event->alarm_minutes);
		g_string_append(calendar, "BEGIN:VALARM\r\n");
		venture_activity_calendar_append_line(calendar, "ACTION", "DISPLAY", FALSE);
		venture_activity_calendar_append_line(calendar, "TRIGGER", trigger, FALSE);
		venture_activity_calendar_append_line(calendar, "DESCRIPTION", event->summary ? event->summary : "Reminder", TRUE);
		g_string_append(calendar, "END:VALARM\r\n");
	}
	g_string_append(calendar, "END:VEVENT\r\n");
}

static gchar *format_calendar(const VentureICalEvent *event, GDateTime *stamp, gboolean dates)
{
	g_autoptr(GString) calendar = NULL;
	calendar = g_string_new("BEGIN:VCALENDAR\r\nVERSION:2.0\r\nPRODID:-//VENTURE//Calendar sync//EN\r\nCALSCALE:GREGORIAN\r\n");
	append_vevent(calendar, event, stamp, dates);
	g_string_append(calendar, "END:VCALENDAR\r\n");
	return g_string_free(g_steal_pointer(&calendar), FALSE);
}

gchar *venture_ical_event_format(const VentureICalEvent *event, GDateTime *stamp)
{
	g_return_val_if_fail(event != NULL && event->uid != NULL && event->starts != NULL, NULL);
	return format_calendar(event, stamp, FALSE);
}

gchar *venture_ical_event_format_dates(const VentureICalEvent *event, GDateTime *stamp)
{
	g_return_val_if_fail(event != NULL && event->uid != NULL && event->starts != NULL, NULL);
	return format_calendar(event, stamp, TRUE);
}

void venture_ical_event_append(GString *calendar, const VentureICalEvent *event, GDateTime *stamp)
{
	g_return_if_fail(calendar != NULL && event != NULL && event->uid != NULL && event->starts != NULL);
	append_vevent(calendar, event, stamp, TRUE);
}
