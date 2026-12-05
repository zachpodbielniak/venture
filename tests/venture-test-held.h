/*
 * venture-test-held.h - A request held waiting, and a record read beside it
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Ticket #98: no request handler waits in place. The proof, for every
 * route that waits on something -- a bank, a shop, a federation peer, a
 * printer, a scanner, a resolver, a plugin -- is the same: hold its wait
 * open, and while it is held a record GET by another client on the same
 * server must be answered within a second. A handler that waits in a
 * nested run of the main loop (or blocks the main thread on a private
 * one) holds that GET until the wait ends, and the GET's time says so.
 *
 * The test makes the far end hold (a fake transport that keeps its task, a
 * printer that does not answer, a scanner that sleeps), and calls
 * venture_test_held_reached() once the wait is under way -- from any
 * thread. The harness then sends the record GET, and releases the hold
 * (the test's @release) when the GET is answered or after a second,
 * whichever comes first, so that a server which does hold the GET still
 * finishes and the test reports the time rather than hanging.
 *
 * Include <venture.h> and <libsoup/soup.h> first.
 */

#ifndef VENTURE_TEST_HELD_H
#define VENTURE_TEST_HELD_H

#include <glib.h>
#include <libsoup/soup.h>
#include <string.h>

typedef void (*VentureTestHeldRelease)(gpointer data);

typedef struct
{
	/* Set by the test before venture_test_held_run(). */
	const gchar		*base_url;	/* "http://127.0.0.1:N" without a trailing slash, or with */
	const gchar		*authorization;	/* (nullable): sent with both requests */
	const gchar		*cookie;	/* (nullable): sent with both requests */
	const gchar		*host;		/* (nullable): Host of both, for a hosted origin */
	const gchar		*read_path;	/* the record GET */
	GTlsDatabase		*tls_database;	/* (nullable): trust for an https server */
	gboolean		 held_anonymous;	/* the held request goes without the credentials */
	VentureTestHeldRelease	 release;
	gpointer		 release_data;

	/* The harness's own. */
	GMutex			 lock;
	gboolean		 reached;
	gint64			 reached_at;	/* monotonic, when the wait was held */
	gboolean		 released;
	SoupSession		*held_session;
	SoupSession		*read_session;
	SoupMessage		*held;
	GBytes			*held_body;
	gboolean		 held_done;
	SoupMessage		*read;
	gint64			 read_started;
	gint64			 read_took;	/* -1 until answered */
	GThread			*watcher;	/* venture_test_held_watch_file()'s */
	gchar			*watched;
	guint			 read_status;
	guint			 read_deadline;
} VentureTestHeld;

static inline gchar *
venture_test_held_url(VentureTestHeld *held, const gchar *path)
{
	gsize length = strlen(held->base_url);

	if (length > 0 && '/' == held->base_url[length - 1] && '/' == path[0])
		return g_strconcat(held->base_url, path + 1, NULL);
	return g_strconcat(held->base_url, path, NULL);
}

static inline void
venture_test_held_headers(VentureTestHeld *held, SoupMessage *message)
{
	SoupMessageHeaders *headers = soup_message_get_request_headers(message);

	if (NULL != held->authorization)
		soup_message_headers_replace(headers, "Authorization", held->authorization);
	if (NULL != held->cookie)
		soup_message_headers_replace(headers, "Cookie", held->cookie);
	if (NULL != held->host)
		soup_message_headers_replace(headers, "Host", held->host);
}

/* Once: the hold is let go, on the main thread. */
static inline void
venture_test_held_let_go(VentureTestHeld *held)
{
	if (held->released)
		return;
	held->released = TRUE;
	if (NULL != held->release)
		held->release(held->release_data);
}

static inline void
venture_test_held_read_done(GObject *source, GAsyncResult *result, gpointer data)
{
	VentureTestHeld *held = data;
	g_autoptr(GBytes) body = soup_session_send_and_read_finish(SOUP_SESSION(source), result, NULL);

	/* Counted from the moment the wait was held, not from when the GET
	 * was sent: a main thread blocked in place sends the GET late, and
	 * that lateness is exactly what is being measured. */
	held->read_took = g_get_monotonic_time() - MIN(held->read_started, held->reached_at);
	held->read_status = soup_message_get_status(held->read);
	venture_test_held_let_go(held);
}

static inline gboolean
venture_test_held_read_deadline(gpointer data)
{
	VentureTestHeld *held = data;

	held->read_deadline = 0;
	venture_test_held_let_go(held);
	return G_SOURCE_REMOVE;
}

/* On the main loop once the wait is held: the record GET, timed. */
static inline gboolean
venture_test_held_start_read(gpointer data)
{
	VentureTestHeld *held = data;
	g_autofree gchar *url = venture_test_held_url(held, held->read_path);

	held->read = soup_message_new("GET", url);
	venture_test_held_headers(held, held->read);
	held->read_started = g_get_monotonic_time();
	soup_session_send_and_read_async(held->read_session, held->read, G_PRIORITY_DEFAULT, NULL,
		venture_test_held_read_done, held);
	held->read_deadline = g_timeout_add(1000, venture_test_held_read_deadline, held);
	return G_SOURCE_REMOVE;
}

/*
 * venture_test_held_reached:
 * @held: the harness
 *
 * Says the wait under test is held open. Any thread; once is enough, and
 * later calls change nothing.
 */
static inline void
venture_test_held_reached(VentureTestHeld *held)
{
	GSource *later;

	g_mutex_lock(&held->lock);
	if (held->reached)
	{
		g_mutex_unlock(&held->lock);
		return;
	}
	held->reached = TRUE;
	held->reached_at = g_get_monotonic_time();
	g_mutex_unlock(&held->lock);

	later = g_idle_source_new();
	g_source_set_callback(later, venture_test_held_start_read, held, NULL);
	g_source_attach(later, g_main_context_default());
	g_source_unref(later);
}

static inline gpointer
venture_test_held_watch(gpointer data)
{
	VentureTestHeld *held = data;
	gint64 end = g_get_monotonic_time() + 60 * G_TIME_SPAN_SECOND;

	while (!g_file_test(held->watched, G_FILE_TEST_EXISTS) && g_get_monotonic_time() < end)
		g_usleep(5000);
	if (g_file_test(held->watched, G_FILE_TEST_EXISTS))
		venture_test_held_reached(held);
	return NULL;
}

/*
 * venture_test_held_watch_file:
 * @held: the harness
 * @path: a file the far end creates once it is holding (a scanner script
 *   touches it)
 *
 * Says the wait is held once @path exists, watched from a thread of its
 * own: a server that blocks its main thread in place cannot run a main
 * loop poll, and the hold must be seen -- and timed -- all the same.
 */
static inline void
venture_test_held_watch_file(VentureTestHeld *held, const gchar *path)
{
	held->watched = g_strdup(path);
	held->watcher = g_thread_new("held-watch", venture_test_held_watch, held);
}

static inline void
venture_test_held_done(GObject *source, GAsyncResult *result, gpointer data)
{
	VentureTestHeld *held = data;

	held->held_body = soup_session_send_and_read_finish(SOUP_SESSION(source), result, NULL);
	held->held_done = TRUE;
}

/*
 * venture_test_held_run:
 * @held: the harness, its first fields set
 * @method: of the held request
 * @path: of the held request
 * @content_type: (nullable): of @body
 * @body: (nullable): of the held request
 * @what: what is held, for the failure message
 *
 * Sends the held request, waits (at most a minute) for it and the record
 * GET to be answered, and fails the test if the hold was never reached or
 * the GET took a second or more.
 *
 * Returns: (transfer none): the held request, answered; its body is
 *   @held->held_body
 */
static inline SoupMessage *
venture_test_held_run(VentureTestHeld *held, const gchar *method, const gchar *path,
	const gchar *content_type, const gchar *body, const gchar *what)
{
	g_autofree gchar *url = (NULL != method) ? venture_test_held_url(held, path) : NULL;
	gint64 deadline;

	g_mutex_init(&held->lock);
	held->reached = FALSE;
	held->released = FALSE;
	held->held_done = FALSE;
	held->read_took = -1;
	held->held_session = soup_session_new_with_options("timeout", 60, NULL);
	held->read_session = soup_session_new_with_options("timeout", 60, NULL);
	if (NULL != held->tls_database)
	{
		soup_session_set_tls_database(held->held_session, held->tls_database);
		soup_session_set_tls_database(held->read_session, held->tls_database);
	}
	/* No method: what waits is not a request (a timer's work, say), and
	 * the test has started it already. */
	if (NULL == method)
		held->held_done = TRUE;
	else
	{
		held->held = soup_message_new(method, url);
		if (!held->held_anonymous)
			venture_test_held_headers(held, held->held);
		else if (NULL != held->host)
			soup_message_headers_replace(soup_message_get_request_headers(held->held), "Host", held->host);
		if (NULL != body)
		{
			g_autoptr(GBytes) bytes = g_bytes_new(body, strlen(body));

			soup_message_set_request_body_from_bytes(held->held, content_type, bytes);
		}
		soup_session_send_and_read_async(held->held_session, held->held, G_PRIORITY_DEFAULT, NULL,
			venture_test_held_done, held);
	}

	deadline = g_get_monotonic_time() + 60 * G_TIME_SPAN_SECOND;
	while ((!held->held_done || !held->reached || held->read_took < 0) &&
	       g_get_monotonic_time() < deadline)
	{
		/* A request answered without ever reaching the hold: say so. */
		if (held->held_done && !held->reached && NULL != held->held)
			break;
		g_main_context_iteration(NULL, TRUE);
	}

	if (!held->reached)
	{
		g_autofree gchar *text = NULL;

		text = (NULL != held->held_body)
			? g_strndup(g_bytes_get_data(held->held_body, NULL), MIN(g_bytes_get_size(held->held_body), 65536))
			: g_strdup("");
		g_test_message("%s: the answer: %s", what, text);
		g_error("%s: the wait was never held (the request answered %u first)", what,
		        NULL != held->held ? soup_message_get_status(held->held) : 0);
	}
	g_assert_true(held->held_done);
	g_assert_cmpint(held->read_took, >=, 0);
	g_test_message("%s: record GET answered %" G_GINT64_FORMAT " ms after the wait was held (status %u)",
	               what, held->read_took / 1000, held->read_status);
	if (held->read_took >= G_USEC_PER_SEC)
		g_error("%s: a record GET was answered %" G_GINT64_FORMAT " ms after the wait was held: "
		        "the wait is holding the server", what, held->read_took / 1000);
	g_assert_cmpuint(held->read_status, ==, 200);
	return held->held;
}

/* Lets go of everything venture_test_held_run() made. */
static inline void
venture_test_held_clear(VentureTestHeld *held)
{
	if (NULL != held->watcher)
		g_thread_join(g_steal_pointer(&held->watcher));
	g_clear_pointer(&held->watched, g_free);
	g_clear_handle_id(&held->read_deadline, g_source_remove);
	g_clear_object(&held->read);
	g_clear_object(&held->held);
	g_clear_pointer(&held->held_body, g_bytes_unref);
	g_clear_object(&held->held_session);
	g_clear_object(&held->read_session);
	g_mutex_clear(&held->lock);
}

/* The held request's answer, as text (for asserts). */
static inline gchar *
venture_test_held_text(VentureTestHeld *held)
{
	if (NULL == held->held_body)
		return g_strdup("");
	return g_strndup(g_bytes_get_data(held->held_body, NULL), g_bytes_get_size(held->held_body));
}

/*
 * venture_test_held_bearer:
 * @database: the server's database
 * @name: a user name not yet taken
 *
 * Returns: (transfer full): "Bearer SECRET" for a new owner user's API token
 */
static inline gchar *
venture_test_held_bearer(VentureDatabase *database, const gchar *name)
{
	g_autoptr(VentureEntity) user = g_object_new(VENTURE_TYPE_USER, "username", name, "active", TRUE,
		"role", VENTURE_USER_ROLE_OWNER, NULL);
	g_autoptr(VentureApiToken) token = venture_api_token_new();
	g_autofree gchar *secret = NULL;

	g_assert_true(venture_database_save(database, user, NULL, NULL));
	g_object_set(token, "name", name, "user-id", venture_entity_get_id(user), "role", VENTURE_USER_ROLE_OWNER, NULL);
	secret = venture_api_token_generate(token);
	g_assert_true(venture_database_save(database, VENTURE_ENTITY(token), NULL, NULL));
	return g_strconcat("Bearer ", secret, NULL);
}

/* A GAsyncReadyCallback that keeps the result in the GAsyncResult ** given. */
static inline void
venture_test_held_store_result(GObject *source, GAsyncResult *result, gpointer data)
{
	(void)source;
	*(GAsyncResult **)data = g_object_ref(result);
}

#endif /* VENTURE_TEST_HELD_H */
