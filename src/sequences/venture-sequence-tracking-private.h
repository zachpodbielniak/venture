/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef VENTURE_SEQUENCE_TRACKING_PRIVATE_H
#define VENTURE_SEQUENCE_TRACKING_PRIVATE_H
#include "venture.h"

/* Pure helpers behind VentureSequenceService's open and click tracking. */
gchar *venture_sequence_tracking_token(GError **error);
/* @html with the href of every web link in an anchor pointed at the click
 * endpoint under @base_url. The destinations are added to @urls, and a
 * link's number is its place there, counted from one. Nothing else that
 * looks like an address is touched: not an image, not text. */
gchar *venture_sequence_tracking_links(const gchar *html, const gchar *base_url,
	const gchar *token, GPtrArray *urls);
/* Records @url, already decoded, and returns the tracked link to it. */
gchar *venture_sequence_tracking_link(const gchar *url, const gchar *base_url,
	const gchar *token, GPtrArray *urls);
/* Plain words as HTML, escaped, with each newline a line break when @breaks
 * (not inside a pre). With a @token the web addresses in it become tracked
 * links as well. */
gchar *venture_sequence_text_to_html(const gchar *text, gboolean breaks, const gchar *base_url,
	const gchar *token, GPtrArray *urls);
void venture_sequence_tracking_append_pixel(gchar **html, const gchar *base_url, const gchar *token);
/* Where a recorded link goes. Links recorded before the references in an
 * href were decoded still hold them, so they are decoded here. */
gchar *venture_sequence_tracking_destination(const gchar *stored);
const guint8 *venture_sequence_tracking_pixel(gsize *length);

#endif
