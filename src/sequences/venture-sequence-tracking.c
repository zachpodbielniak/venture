/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "venture.h"
#include "sequences/venture-sequence-tracking-private.h"
#include <sys/random.h>
#include <errno.h>
#include <string.h>

/* 256 bits from the operating system, hex encoded: 64 characters. */
gchar *
venture_sequence_tracking_token(GError **error)
{
	guchar bytes[32];
	gchar *result;
	gsize used = 0;
	guint i;
	while (used < sizeof(bytes))
	{
		ssize_t n = getrandom(bytes + used, sizeof(bytes) - used, 0);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
		{
			g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_FAILED,
				"VentureSequenceService: cannot obtain secure random bytes");
			return NULL;
		}
		used += (gsize)n;
	}
	result = g_malloc(2 * sizeof(bytes) + 1);
	for (i = 0; i < sizeof(bytes); i++)
		g_snprintf(result + 2 * i, 3, "%02x", bytes[i]);
	return result;
}

static gboolean
url_start(const gchar *cursor)
{
	return g_ascii_strncasecmp(cursor, "http://", 7) == 0 || g_ascii_strncasecmp(cursor, "https://", 8) == 0;
}

/* A link ends at whitespace or a delimiter; trailing prose punctuation
 * stays outside the link so "see https://x.example/a." keeps its period. */
static gsize
url_length(const gchar *cursor)
{
	gsize length = 0;
	while (cursor[length] != '\0' && !g_ascii_isspace(cursor[length]) &&
		strchr("\"'<>", cursor[length]) == NULL)
		length++;
	while (length > 0 && strchr(".,;)", cursor[length - 1]) != NULL)
		length--;
	return length;
}

/* The character references of an attribute value, decoded once. Only a
 * reference ended by its semicolon counts, as HTML reads "&copy=1" in an
 * address as an ampersand; one this does not know stays as written. */
static gchar *
decode_references(const gchar *value)
{
	static const struct { const gchar *name; gchar character; } named[] = {
		{ "&amp;", '&' }, { "&lt;", '<' }, { "&gt;", '>' }, { "&quot;", '"' }, { "&apos;", '\'' }
	};
	GString *out = g_string_new(NULL);
	while (*value != '\0')
	{
		gsize i;
		if (value[0] == '&' && value[1] == '#')
		{
			gboolean hex = value[2] == 'x' || value[2] == 'X';
			const gchar *digits = value + (hex ? 3 : 2);
			gchar *end = NULL;
			guint64 code = g_ascii_isxdigit(*digits) ? g_ascii_strtoull(digits, &end, hex ? 16 : 10) : 0;
			if (end != NULL && end > digits && *end == ';' && code > 0 && code <= 0x10ffff && g_unichar_validate((gunichar)code))
			{
				g_string_append_unichar(out, (gunichar)code);
				value = end + 1;
				continue;
			}
		}
		for (i = 0; i < G_N_ELEMENTS(named); i++)
			if (g_ascii_strncasecmp(value, named[i].name, strlen(named[i].name)) == 0)
				break;
		if (i < G_N_ELEMENTS(named))
		{
			g_string_append_c(out, named[i].character);
			value += strlen(named[i].name);
			continue;
		}
		g_string_append_c(out, *value);
		value++;
	}
	return g_string_free(out, FALSE);
}

/* An address that can go into a Location header: one line, no spaces. */
static gboolean
one_line(const gchar *url)
{
	for (; *url != '\0'; url++)
		if ((guchar)*url <= 0x20 || *url == 0x7f)
			return FALSE;
	return TRUE;
}

/* Records @url, a decoded address, and returns the link that goes to it.
 * venture_sequence_tracking_destination() decodes what is recorded, for the
 * links recorded still encoded; an address that spells a reference out has
 * its semicolons escaped so that it comes back as itself. */
gchar *
venture_sequence_tracking_link(const gchar *url, const gchar *base_url, const gchar *token, GPtrArray *urls)
{
	g_autofree gchar *address = g_strdup(url);
	g_autofree gchar *again = NULL;
	const gchar *base = base_url != NULL ? base_url : "";
	gsize length = strlen(base);
	gchar *cursor;
	/* The click endpoints compare the scheme in lower case. */
	for (cursor = address; *cursor != '\0' && *cursor != ':'; cursor++)
		*cursor = g_ascii_tolower(*cursor);
	again = decode_references(address);
	if (g_strcmp0(again, address) != 0)
	{
		g_auto(GStrv) parts = g_strsplit(address, ";", -1);
		g_ptr_array_add(urls, g_strjoinv("%3B", parts));
	}
	else
		g_ptr_array_add(urls, g_steal_pointer(&address));
	if (length > 0 && base[length - 1] == '/')
		length--;
	return g_strdup_printf("%.*s/t/c/%s/%u", (gint)length, base, token, urls->len);
}

/* The address in an anchor's href value, or NULL when it is not a web
 * address or cannot be sent as a redirect. */
static gchar *
href_address(const gchar *value, gsize length)
{
	g_autofree gchar *raw = g_strndup(value, length);
	g_autofree gchar *decoded = decode_references(raw);
	g_auto(GStrv) words = NULL;
	gchar *address;
	g_strstrip(decoded);
	if (!url_start(decoded))
		return NULL;
	/* What a browser does with a space inside an href. */
	words = g_strsplit(decoded, " ", -1);
	address = g_strjoinv("%20", words);
	if (!one_line(address))
	{
		g_free(address);
		return NULL;
	}
	return address;
}

/* Reads the tag at @tag. Returns the first byte after it, or NULL when it
 * never ends, and where its first href value is, without the quotes. */
static const gchar *
read_tag(const gchar *tag, const gchar **value, gsize *length)
{
	const gchar *cursor = tag + 2;
	*value = NULL;
	*length = 0;
	for (;;)
	{
		const gchar *name, *start, *end;
		gsize name_length;
		while (g_ascii_isspace(*cursor) || *cursor == '/')
			cursor++;
		if (*cursor == '\0')
			return NULL;
		if (*cursor == '>')
			return cursor + 1;
		name = cursor;
		/* HTML takes a leading '=' as part of the name; so does this, or
		 * it would never advance. */
		cursor++;
		while (*cursor != '\0' && !g_ascii_isspace(*cursor) && strchr("=/>", *cursor) == NULL)
			cursor++;
		name_length = (gsize)(cursor - name);
		while (g_ascii_isspace(*cursor))
			cursor++;
		if (*cursor != '=')
			continue;
		cursor++;
		while (g_ascii_isspace(*cursor))
			cursor++;
		if (*cursor == '"' || *cursor == '\'')
		{
			start = cursor + 1;
			end = strchr(start, *cursor);
			if (end == NULL)
				return NULL;
			cursor = end + 1;
		}
		else
		{
			start = cursor;
			while (*cursor != '\0' && !g_ascii_isspace(*cursor) && *cursor != '>')
				cursor++;
			end = cursor;
		}
		if (*value == NULL && name_length == 4 && g_ascii_strncasecmp(name, "href", 4) == 0)
		{
			*value = start;
			*length = (gsize)(end - start);
		}
	}
}

gchar *
venture_sequence_tracking_links(const gchar *html, const gchar *base_url, const gchar *token, GPtrArray *urls)
{
	GString *output = g_string_new(NULL);
	const gchar *cursor = html != NULL ? html : "";
	while (*cursor != '\0')
	{
		const gchar *end = NULL, *value = NULL;
		gsize length = 0;
		if (g_str_has_prefix(cursor, "<!--"))
		{
			/* A comment is copied whole, whatever it holds. */
			end = strstr(cursor + 4, "-->");
			end = end != NULL ? end + 3 : cursor + strlen(cursor);
		}
		else if (cursor[0] == '<' && (cursor[1] == 'a' || cursor[1] == 'A') &&
			(g_ascii_isspace(cursor[2]) || cursor[2] == '/'))
			end = read_tag(cursor, &value, &length);
		if (value != NULL && end != NULL)
		{
			g_autofree gchar *address = href_address(value, length);
			if (address != NULL)
			{
				g_autofree gchar *link = venture_sequence_tracking_link(address, base_url, token, urls);
				g_string_append_len(output, cursor, value - cursor);
				g_string_append(output, link);
				cursor = value + length;
			}
		}
		if (end == NULL)
			end = cursor + 1;
		g_string_append_len(output, cursor, end - cursor);
		cursor = end;
	}
	return g_string_free(output, FALSE);
}

gchar *
venture_sequence_text_to_html(const gchar *text, gboolean breaks, const gchar *base_url, const gchar *token, GPtrArray *urls)
{
	GString *output = g_string_new(NULL);
	const gchar *cursor = text != NULL ? text : "";
	while (*cursor != '\0')
	{
		gsize length = token != NULL && url_start(cursor) ? url_length(cursor) : 0;
		if (length > 0)
		{
			g_autofree gchar *address = g_strndup(cursor, length);
			g_autofree gchar *link = venture_sequence_tracking_link(address, base_url, token, urls);
			/* The tracked address is the one shown too: a link whose words
			 * name another site is what mail clients warn about. */
			g_string_append_printf(output, "<a href=\"%s\">%s</a>", link, link);
			cursor += length;
			continue;
		}
		switch (*cursor)
		{
		case '&': g_string_append(output, "&amp;"); break;
		case '<': g_string_append(output, "&lt;"); break;
		case '>': g_string_append(output, "&gt;"); break;
		case '"': g_string_append(output, "&quot;"); break;
		case '\r': break;
		case '\n': g_string_append(output, breaks ? "<br>\n" : "\n"); break;
		default: g_string_append_c(output, *cursor); break;
		}
		cursor++;
	}
	return g_string_free(output, FALSE);
}

void
venture_sequence_tracking_append_pixel(gchar **html, const gchar *base_url, const gchar *token)
{
	const gchar *base = base_url != NULL ? base_url : "";
	gsize length = strlen(base);
	gchar *joined;
	if (length > 0 && base[length - 1] == '/')
		length--;
	joined = g_strdup_printf("%s\n<img src=\"%.*s/t/o/%s.gif\" width=\"1\" height=\"1\" alt=\"\">",
		*html != NULL ? *html : "", (gint)length, base, token);
	g_free(*html);
	*html = joined;
}

gchar *
venture_sequence_tracking_destination(const gchar *stored)
{
	g_autofree gchar *decoded = NULL;
	if (stored == NULL)
		return NULL;
	decoded = decode_references(stored);
	return one_line(decoded) ? g_steal_pointer(&decoded) : g_strdup(stored);
}

/* One transparent pixel; the smallest valid GIF89a. */
const guint8 *
venture_sequence_tracking_pixel(gsize *length)
{
	static const guint8 pixel[] = {
		0x47, 0x49, 0x46, 0x38, 0x39, 0x61, 0x01, 0x00, 0x01, 0x00, 0x80, 0x00,
		0x00, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0x21, 0xf9, 0x04, 0x01, 0x00,
		0x00, 0x00, 0x00, 0x2c, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00,
		0x00, 0x02, 0x02, 0x44, 0x01, 0x00, 0x3b
	};
	*length = sizeof(pixel);
	return pixel;
}
