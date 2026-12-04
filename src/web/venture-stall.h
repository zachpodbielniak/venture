/*
 * venture-stall.h - Main-loop stall watchdog
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A timeout on the default main context stamps a monotonic time, and a
 * thread beside the loop notices when that stamp is late. The HTTP
 * dispatch records which request is on the stack so both log lines can
 * name it. Counters are process-wide: one default main context, one
 * watcher, however many servers share the process.
 */

#ifndef VENTURE_STALL_H
#define VENTURE_STALL_H

#if !defined(VENTURE_INSIDE) && !defined(VENTURE_COMPILATION)
#error "Only <venture.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * VENTURE_STALL_HEARTBEAT_MS:
 *
 * How often the default main context stamps the watchdog, in milliseconds.
 * A healthy loop is late by about this much between stamps; server.stall_warn_ms
 * is how much later than that counts as a stall.
 */
#define VENTURE_STALL_HEARTBEAT_MS (250)

/**
 * VENTURE_STALL_WARN_MIN_MS:
 *
 * Smallest server.stall_warn_ms. Below one heartbeat of lateness a busy
 * loop looks stalled on ordinary timer jitter.
 */
#define VENTURE_STALL_WARN_MIN_MS (250)

/**
 * VENTURE_STALL_WARN_MAX_MS:
 *
 * Largest server.stall_warn_ms: ten minutes. Past that the warning is no
 * longer an operational signal.
 */
#define VENTURE_STALL_WARN_MAX_MS (600000)

/**
 * venture_stall_watch_start:
 * @config: (nullable): where server.stall_warn_ms is read; %NULL uses 1000
 *
 * Starts the heartbeat and the watcher, or adds a reference if they are
 * already running. The heartbeat is a timeout source on the default main
 * context. Call from the main thread.
 */
void
venture_stall_watch_start(VentureConfig *config);

/**
 * venture_stall_watch_stop:
 *
 * Drops one reference from venture_stall_watch_start(). The last one
 * destroys the heartbeat and joins the watcher. Call from the main thread.
 */
void
venture_stall_watch_stop(void);

/**
 * venture_stall_set_dispatch:
 * @name: (nullable): the request being dispatched, such as `GET /api/v1/health`;
 *   %NULL is the matching exit
 *
 * Pushes @name for the time a request dispatch is on the stack, and pops
 * it when @name is %NULL. The watcher copies the top of that stack when a
 * stall begins. Main thread. A depth of eight is the nest that is remembered;
 * a deeper enter is ignored rather than overwriting the one below it.
 */
void
venture_stall_set_dispatch(const gchar *name);

/**
 * venture_stall_stats:
 * @count: (out) (optional): stalls noticed since the watcher last started,
 *   including one that has not ended
 * @max_ms: (out) (optional): the longer of the lateness at detection and
 *   the final duration, in milliseconds
 *
 * The figures /metrics and the health route report. Any thread.
 */
void
venture_stall_stats(
	guint64	*count,
	gint64	*max_ms
);

/**
 * venture_stall_attach:
 * @metrics: the registry scraped by GET /metrics
 *
 * Registers the collector that writes the stall families. Replaces a
 * collector registered under the same name.
 */
void
venture_stall_attach(VentureMetrics *metrics);

/**
 * venture_stall_set_test_logging:
 * @enabled: %TRUE to emit the stall warning from inside the test suite
 *
 * The suite runs with fatal warnings, and a server under test spends long
 * stretches not iterating the main context. Those are not stalls of a
 * running server, so the warning is quiet while g_test_init() has been
 * called, unless a test turns it on. The counters still move either way.
 */
void
venture_stall_set_test_logging(gboolean enabled);

G_END_DECLS

#endif /* VENTURE_STALL_H */
