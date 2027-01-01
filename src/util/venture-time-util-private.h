/*
 * venture-time-util-private.h - Business-calendar watch for relative dates
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Not installed. venture_time_from_string() and venture_date_range_parse()
 * read "today" from the zone name the settlement service last stored.
 * The parser keeps that copy and never touches the service object: the
 * service frees its own string on the thread that sets the property.
 */

#ifndef VENTURE_TIME_UTIL_PRIVATE_H
#define VENTURE_TIME_UTIL_PRIVATE_H

#include <glib.h>

G_BEGIN_DECLS

/*
 * venture_time_watch_business_service:
 * @service: a settlement service, used only as a key
 * @name: (nullable): the IANA zone it names, or %NULL to stop watching
 *
 * Stores a copy of @name. The pointer is never dereferenced. A later set
 * replaces the copy. An empty @name drops the entry. The service's own
 * timezone string may be freed on another thread the moment this returns.
 */
void
venture_time_watch_business_service(
	gpointer	 service,
	const gchar	*name
);

/*
 * venture_time_business_zone:
 *
 * The zone every watched service currently names, when they all name the
 * same one. NULL when none is configured, or when two live services name
 * different zones -- a reader must not pick one. One process has one
 * context, so a disagreement falls back to the process zone.
 *
 * Returns: (transfer full) (nullable): that zone
 */
GTimeZone *
venture_time_business_zone(void);

G_END_DECLS

#endif /* VENTURE_TIME_UTIL_PRIVATE_H */
