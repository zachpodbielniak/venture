/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef VENTURE_AI_FETCH_PRIVATE_H
#define VENTURE_AI_FETCH_PRIVATE_H

#include "venture.h"

#include <libsoup/soup.h>

G_BEGIN_DECLS

/* Whether @url may be requested; sets @error when it may not. */
typedef gboolean (*VentureAiFetchUrlFunc) (const gchar *url, GError **error);

/* Whether a connection to @address must be refused. */
typedef gboolean (*VentureAiFetchAddressFunc) (GInetAddress *address);

/*
 * venture_ai_fetch_page:
 * @url: the address to fetch
 * @allowed: (nullable): judges each URL; %NULL for venture_ai_url_is_fetchable()
 * @refused: (nullable): judges each address connected to; %NULL for the
 *   private ranges venture_ai_url_is_fetchable() refuses
 * @cancellable: (nullable): a #GCancellable
 * @out_message: (out) (transfer full): the last request, for its status and
 *   headers
 * @error: (out) (optional): return location for a #GError
 *
 * GETs @url, following a few redirects, and holds every hop to the same
 * rules twice: its URL before the request, and the address the connection
 * is made to, which a name that resolves differently the second time would
 * otherwise choose. The two functions are parameters so that a test can
 * let its own loopback server through one of them; the server passes %NULL.
 *
 * Returns: (transfer full) (nullable): the last response's body whatever its
 *   status, or %NULL with @error set
 */
GBytes *
venture_ai_fetch_page(
	const gchar			 *url,
	VentureAiFetchUrlFunc		  allowed,
	VentureAiFetchAddressFunc	  refused,
	GCancellable			 *cancellable,
	SoupMessage			**out_message,
	GError				**error
);

G_END_DECLS

#endif
