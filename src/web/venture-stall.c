/*
 * venture-stall.c - Main-loop stall watchdog
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The loop is late when the heartbeat source has not run. A nested loop
 * that keeps dispatching the default context is not late: the source runs.
 * A handler that blocks the thread (a synchronous query, a sleep) is.
 * The first warning is written when the lateness crosses the threshold,
 * while the loop is still stopped, and the stall is counted then. A
 * second line, when the loop runs again, carries the final duration.
 * The polls in between stay quiet. A stall that never ends has already
 * been logged and counted.
 */

#include "venture.h"

/* One missed heartbeat is the floor in venture_http_limits_validate().
 * The watcher sleeps this long between looks. Short enough that a stall
 * of a second is sampled several times; long enough that the thread is
 * idle the rest of the time. */
#define VENTURE_STALL_POLL_US ((gint64)50 * G_TIME_SPAN_MILLISECOND)
#define VENTURE_STALL_HEARTBEAT_US \
	((gint64)VENTURE_STALL_HEARTBEAT_MS * G_TIME_SPAN_MILLISECOND)
#define VENTURE_STALL_ROUTE_LEN (384)
#define VENTURE_STALL_ROUTE_DEPTH (8)

static GMutex		 life_lock;
static GCond		 life_cond;
static guint		 refs;
static gboolean		 stopping;
static GThread		*watcher;
static GSource		*heartbeat_source;

/* Written by the heartbeat source, read by the watcher. */
static gint64		 heartbeat_us;
static gint64		 threshold_us;
static guint64		 stall_count;
static gint64		 stall_max_ms;

static GMutex		 route_lock;
static guint		 route_depth;
static gchar		 routes[VENTURE_STALL_ROUTE_DEPTH][VENTURE_STALL_ROUTE_LEN];

/* Quiet under g_test unless a test asks. Production never sets it. */
static gint		 test_logging;

static gboolean
venture_stall_heartbeat(gpointer unused)
{
	(void)unused;

	__atomic_store_n(&heartbeat_us, g_get_monotonic_time(), __ATOMIC_RELEASE);
	return G_SOURCE_CONTINUE;
}

static void
venture_stall_route_copy(
	gchar	*out,
	gsize	 n
){
	g_mutex_lock(&route_lock);

	if (0 == route_depth)
		g_strlcpy(out, "(none)", n);
	else
		g_strlcpy(out, routes[route_depth - 1], n);

	g_mutex_unlock(&route_lock);
}

static void
venture_stall_raise_max(gint64 duration_ms)
{
	gint64 prev;

	prev = __atomic_load_n(&stall_max_ms, __ATOMIC_RELAXED);

	while (duration_ms > prev)
	{
		if (__atomic_compare_exchange_n(&stall_max_ms, &prev, duration_ms,
		                                TRUE, __ATOMIC_RELEASE, __ATOMIC_RELAXED))
			break;
	}
}

/* Detection counts the stall and logs it while the loop is still stopped.
 * The end line only raises the max: a reader that acquire-loads the count
 * has already synchronized with the detection warning. */
static void
venture_stall_notice(
	gint64		 duration_ms,
	const gchar	*route,
	gboolean	 ending
){
	const gchar *name;

	name = (NULL != route) ? route : "(none)";

	if (!g_test_initialized() || g_atomic_int_get(&test_logging))
	{
		if (ending)
		{
			g_warning("main loop stall during %s ended after %"
			          G_GINT64_FORMAT " ms",
			          name, duration_ms);
		}
		else
		{
			g_warning("main loop stalled for more than %"
			          G_GINT64_FORMAT " ms during %s",
			          duration_ms, name);
		}
	}

	venture_stall_raise_max(duration_ms);

	if (!ending)
		__atomic_fetch_add(&stall_count, (guint64)1, __ATOMIC_RELEASE);
}

static gpointer
venture_stall_thread(gpointer unused)
{
	gboolean in_stall = FALSE;
	gint64 stall_beat = 0;
	gchar stall_route[VENTURE_STALL_ROUTE_LEN];

	(void)unused;
	stall_route[0] = '\0';

	for (;;)
	{
		gint64 now;
		gint64 beat;
		gint64 late;
		gint64 threshold;
		gboolean stop;

		g_mutex_lock(&life_lock);

		if (!stopping)
		{
			g_cond_wait_until(&life_cond, &life_lock,
			                  g_get_monotonic_time() + VENTURE_STALL_POLL_US);
		}

		stop = stopping;
		g_mutex_unlock(&life_lock);

		if (stop)
			break;

		threshold = __atomic_load_n(&threshold_us, __ATOMIC_RELAXED);
		beat = __atomic_load_n(&heartbeat_us, __ATOMIC_ACQUIRE);

		/* No stamp yet: the default context has not run the source.
		 * That is startup, and a test that has not entered its loop,
		 * not a stall of a loop that was running. */
		if (0 == beat)
			continue;

		now = g_get_monotonic_time();
		late = now - beat - VENTURE_STALL_HEARTBEAT_US;

		if (!in_stall)
		{
			if (late > threshold)
			{
				gint64 late_ms;

				in_stall = TRUE;
				stall_beat = beat;
				venture_stall_route_copy(stall_route, sizeof(stall_route));
				late_ms = late / 1000;

				if (late_ms < 0)
					late_ms = 0;

				venture_stall_notice(late_ms, stall_route, FALSE);
			}

			continue;
		}

		/* Still the same stamp: the loop has not come back. The
		 * detection line was the one warning for this stall. */
		if (beat == stall_beat)
			continue;

		{
			gint64 duration_us;
			gint64 duration_ms;

			duration_us = beat - stall_beat - VENTURE_STALL_HEARTBEAT_US;

			if (duration_us < 0)
				duration_us = 0;

			duration_ms = duration_us / 1000;
			venture_stall_notice(duration_ms, stall_route, TRUE);
			in_stall = FALSE;
		}
	}

	return NULL;
}

void
venture_stall_watch_start(VentureConfig *config)
{
	gint64 warn_ms = 1000;

	if (NULL != config)
		g_object_get(config, "server-stall-warn-ms", &warn_ms, NULL);

	if (warn_ms < VENTURE_STALL_WARN_MIN_MS)
		warn_ms = VENTURE_STALL_WARN_MIN_MS;

	if (warn_ms > VENTURE_STALL_WARN_MAX_MS)
		warn_ms = VENTURE_STALL_WARN_MAX_MS;

	g_mutex_lock(&life_lock);

	if (0 == refs)
	{
		GSource *source;

		__atomic_store_n(&threshold_us,
		                 warn_ms * G_TIME_SPAN_MILLISECOND, __ATOMIC_RELAXED);
		__atomic_store_n(&heartbeat_us, (gint64)0, __ATOMIC_RELAXED);
		__atomic_store_n(&stall_count, (guint64)0, __ATOMIC_RELAXED);
		__atomic_store_n(&stall_max_ms, (gint64)0, __ATOMIC_RELAXED);
		stopping = FALSE;

		g_mutex_lock(&route_lock);
		route_depth = 0;
		g_mutex_unlock(&route_lock);

		source = g_timeout_source_new(VENTURE_STALL_HEARTBEAT_MS);
		g_source_set_callback(source, venture_stall_heartbeat, NULL, NULL);
		g_source_set_name(source, "venture-stall-heartbeat");
		g_source_attach(source, NULL);
		heartbeat_source = source;
		watcher = g_thread_new("venture-stall", venture_stall_thread, NULL);
	}

	refs++;
	g_mutex_unlock(&life_lock);
}

void
venture_stall_watch_stop(void)
{
	GThread *thread = NULL;
	GSource *source = NULL;

	g_mutex_lock(&life_lock);

	if (0 == refs)
	{
		g_mutex_unlock(&life_lock);
		return;
	}

	refs--;

	if (0 != refs)
	{
		g_mutex_unlock(&life_lock);
		return;
	}

	stopping = TRUE;
	g_cond_signal(&life_cond);
	thread = watcher;
	watcher = NULL;
	source = heartbeat_source;
	heartbeat_source = NULL;
	g_mutex_unlock(&life_lock);

	if (NULL != source)
	{
		g_source_destroy(source);
		g_source_unref(source);
	}

	if (NULL != thread)
		g_thread_join(thread);
}

void
venture_stall_set_dispatch(const gchar *name)
{
	g_mutex_lock(&route_lock);

	if (NULL == name)
	{
		if (route_depth > 0)
			route_depth--;
	}
	else if (route_depth < VENTURE_STALL_ROUTE_DEPTH)
	{
		g_strlcpy(routes[route_depth], name, VENTURE_STALL_ROUTE_LEN);
		route_depth++;
	}

	g_mutex_unlock(&route_lock);
}

void
venture_stall_stats(
	guint64	*count,
	gint64	*max_ms
){
	if (NULL != count)
		*count = __atomic_load_n(&stall_count, __ATOMIC_ACQUIRE);

	if (NULL != max_ms)
		*max_ms = __atomic_load_n(&stall_max_ms, __ATOMIC_ACQUIRE);
}

static void
venture_stall_collect(
	VentureMetrics	*metrics,
	GString		*out,
	gpointer	 unused
){
	guint64 count;
	gint64 max_ms;

	(void)metrics;
	(void)unused;

	venture_stall_stats(&count, &max_ms);
	venture_metrics_write_family(out, "venture_main_loop_stalls_total",
	                             VENTURE_METRICS_COUNTER,
	                             "Main-loop stalls since this watcher started");
	venture_metrics_write_sample(out, "venture_main_loop_stalls_total",
	                             NULL, (gdouble)count);
	venture_metrics_write_family(out, "venture_main_loop_stall_max_milliseconds",
	                             VENTURE_METRICS_GAUGE,
	                             "Longest main-loop stall since this watcher started, in milliseconds");
	venture_metrics_write_sample(out, "venture_main_loop_stall_max_milliseconds",
	                             NULL, (gdouble)max_ms);
}

void
venture_stall_attach(VentureMetrics *metrics)
{
	g_return_if_fail(VENTURE_IS_METRICS(metrics));

	venture_metrics_add_collector(metrics, "main-loop-stall",
	                              venture_stall_collect, NULL, NULL);
}

void
venture_stall_set_test_logging(gboolean enabled)
{
	g_atomic_int_set(&test_logging, enabled ? 1 : 0);
}
