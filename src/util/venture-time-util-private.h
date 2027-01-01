/*
 * venture-time-util-private.h - Business-calendar watch for relative dates
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Not installed. venture_time_from_string() and venture_date_range_parse()
 * read "today" from the settlement service, which is the one place the
 * business date is answered. A public setter would be a second clock.
 */

#ifndef VENTURE_TIME_UTIL_PRIVATE_H
#define VENTURE_TIME_UTIL_PRIVATE_H

#include <glib.h>

G_BEGIN_DECLS

/*
 * VentureBusinessTodayFunc:
 * @service: one watched service
 *
 * Returns: (transfer full) (nullable): midnight UTC on that service's
 * business date. The settlement service registers
 * venture_settlement_service_today(); the parser never names that type,
 * because the core library is built without it.
 */
typedef GDateTime *(*VentureBusinessTodayFunc)(gpointer service);

/*
 * venture_time_set_business_today:
 * @func: (scope forever): reads one watched service's business date
 *
 * Registered once, from the settlement service's class init. With no
 * reader a relative word stays the process-local date, which is what a
 * process without a settlement service (venturectl) already did.
 */
void
venture_time_set_business_today(VentureBusinessTodayFunc func);

/*
 * venture_time_watch_business_service:
 * @service: a settlement service
 * @watch: TRUE to follow its timezone, FALSE to stop
 *
 * @service stays referenced only by a weak ref: when its timezone property
 * is a real IANA name it is the business calendar, and when that name is
 * cleared or the service is destroyed it drops out. Call it from the
 * property setter, not from a reader.
 */
void
venture_time_watch_business_service(
	gpointer	 service,
	gboolean	 watch
);

/*
 * venture_time_business_zone:
 *
 * The zone every watched service currently names, when they all name the
 * same one. NULL when none is configured, or when two live services name
 * different zones -- a reader must not pick one.
 *
 * Returns: (transfer full) (nullable): that zone
 */
GTimeZone *
venture_time_business_zone(void);

G_END_DECLS

#endif /* VENTURE_TIME_UTIL_PRIVATE_H */
