/*
 * venture-test-util.h - Shared helpers for the test suite
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of VENTURE.
 *
 * Header-only on purpose: rules.mk compiles one tests/test-*.c into one
 * binary, so a shared .o would mean teaching it about a second one.
 */

#pragma once

#include <glib.h>
#include <glib/gstdio.h>
#include <gio/gio.h>

#include <stdlib.h>
#include <string.h>

#ifdef VENTURE_HAVE_GDK_PIXBUF
#include <gdk-pixbuf/gdk-pixbuf.h>
#endif

/*
 * Whether @path is @root, or something under it.
 *
 * The trailing separator is what makes this a containment test rather
 * than a string prefix test: without it a root of
 * "/tmp/venture-routes-ab12cd" accepts "/tmp/venture-routes-ab12cd-evil",
 * which is the classic version of this bug. The same rule, for the same
 * reason, as venture_work_tools_resolve().
 */
static inline gboolean
venture_test_path_is_within(
	const gchar	*path,
	const gchar	*root
){
	g_autofree gchar *bounded = NULL;

	if (NULL == path || NULL == root)
		return FALSE;

	if (0 == g_strcmp0(path, root))
		return TRUE;

	bounded = g_strconcat(root, G_DIR_SEPARATOR_S, NULL);

	return g_str_has_prefix(path, bounded);
}

/*
 * One entry, checked against the root it must stay inside.
 *
 * @real_root is already canonical, resolved once by the caller: doing it
 * per entry would be the same answer for every one of them, and a root
 * reached through a symlink -- /tmp is one on some installs -- would then
 * refuse everything and remove nothing.
 */
static inline void
venture_test_remove_within(
	const gchar	*path,
	const gchar	*real_root
){
	g_autofree gchar *real_path = NULL;

	if (NULL == path)
		return;

	/*
	 * A symlink is unlinked, never followed -- and it is the link's own
	 * *location* that is checked, not where it points.
	 *
	 * realpath() on a link answers with its target, so a link pointing
	 * outside the fixture's directory would be refused here: neither
	 * removed nor followed, leaving the directory non-empty and the
	 * litter this exists to clear.
	 */
	if (g_file_test(path, G_FILE_TEST_IS_SYMLINK))
	{
		g_autofree gchar *parent = g_path_get_dirname(path);
		g_autofree gchar *base = g_path_get_basename(path);
		g_autofree gchar *real_parent = realpath(parent, NULL);
		g_autofree gchar *link = NULL;

		if (NULL == real_parent ||
		    !venture_test_path_is_within(real_parent, real_root))
			return;

		link = g_build_filename(real_parent, base, NULL);
		g_unlink(link);
		return;
	}

	real_path = realpath(path, NULL);

	/*
	 * Refused rather than removed, on the canonical path. A ".." in a
	 * name, or a directory reached through a link, would otherwise carry
	 * this outside the one the fixture made -- and a teardown that
	 * deletes somebody's files is a far worse outcome than a directory
	 * left behind in /tmp.
	 */
	if (NULL == real_path ||
	    !venture_test_path_is_within(real_path, real_root))
		return;

	if (!g_file_test(real_path, G_FILE_TEST_IS_DIR))
	{
		g_unlink(real_path);
		return;
	}

	{
		g_autoptr(GDir) directory = NULL;
		const gchar *entry;

		directory = g_dir_open(real_path, 0, NULL);

		while (NULL != directory &&
		       NULL != (entry = g_dir_read_name(directory)))
		{
			g_autofree gchar *child = NULL;

			child = g_build_filename(real_path, entry, NULL);
			venture_test_remove_within(child, real_root);
		}
	}

	g_rmdir(real_path);
}

/*
 * Removes a temporary directory and everything in it.
 *
 * g_rmdir() does nothing at all to a directory that is not empty, and
 * g_file_delete() on one fails the same way with an error nobody read --
 * so a fixture that wrote a file inside the directory it made leaves that
 * directory behind, silently, once per test per run, for ever. Five
 * fixtures here did; a full green suite left seventeen, and 44 had piled
 * up in /tmp over a few hours of ordinary runs before anybody counted.
 *
 * Deleting the tree is what every one of those fixtures always meant.
 *
 * Note what does *not* call this: a failing test. A g_assert failure
 * aborts the process, so no teardown runs on that path -- which is
 * correct and should stay that way, because a failing run's directory is
 * the evidence somebody needs to read.
 */
static inline void
venture_test_remove_tree(
	const gchar	*root
){
	g_autofree gchar *real_root = NULL;

	if (NULL == root)
		return;

	real_root = realpath(root, NULL);

	if (NULL == real_root)
		return;

	venture_test_remove_within(real_root, real_root);
}

/*
 * How many fresh ports a test tries before it gives up on starting a
 * server it had to name a port for in advance. Bounded, because a test
 * that can hang is worse than one that fails.
 */
#define VENTURE_TEST_PORT_ATTEMPTS (5)

/*
 * A loopback TCP port nothing was listening on a moment ago.
 *
 * Only for a server that has to be *told* its port before it starts -- a
 * subprocess given --port or $PORT. An in-process VentureWebServer never
 * needs this: configure it with port 0 and read the kernel's choice back
 * with venture_web_server_get_port(), which leaves no window at all.
 *
 * This one has a window. The socket is closed before the caller's server
 * binds, and anything may take the port in between, so the caller must
 * retry with a fresh port when the start fails because the port was taken
 * -- up to VENTURE_TEST_PORT_ATTEMPTS times.
 *
 * It is still far better than what it replaced. Ports used to be derived
 * from the pid, which collided with other suites running in other
 * worktrees or PID namespaces (equal pids, equal ports), with every other
 * listener on the machine, with sockets in TIME_WAIT and with a second
 * server started by the same process; the kernel's choice avoids all of
 * those, and SO_REUSEADDR is left off so a port with a lingering
 * connection is not the one handed back.
 */
static inline guint16
venture_test_free_port(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GSocket) socket = NULL;
	g_autoptr(GInetAddress) loopback = NULL;
	g_autoptr(GSocketAddress) any = NULL;
	g_autoptr(GSocketAddress) bound = NULL;
	guint16 port;

	socket = g_socket_new(G_SOCKET_FAMILY_IPV4, G_SOCKET_TYPE_STREAM,
		G_SOCKET_PROTOCOL_TCP, &error);
	g_assert_no_error(error);

	loopback = g_inet_address_new_loopback(G_SOCKET_FAMILY_IPV4);
	any = g_inet_socket_address_new(loopback, 0);
	g_assert_true(g_socket_bind(socket, any, FALSE, &error));
	g_assert_no_error(error);

	bound = g_socket_get_local_address(socket, &error);
	g_assert_no_error(error);
	port = g_inet_socket_address_get_port(G_INET_SOCKET_ADDRESS(bound));
	g_assert_cmpuint(port, >, 0);

	g_socket_close(socket, NULL);

	return port;
}

/*
 * @page with the interface files it links put back inline, read from
 * data/static/ (tests run from the top of the tree).
 *
 * A page links its look's stylesheet and the scripts at
 * /pub/ui/<version>/<name> rather than carrying them. A test asking
 * whether a class is styled in the look a page was drawn in, or what the
 * script does on it, reads the page through this: which file comes back
 * still depends on what the page linked.
 */
static inline gchar *
venture_test_page_with_ui(
	const gchar	*page
){
	GString *out = g_string_new(NULL);
	const gchar *at = page;
	const gchar *hit;

	while (NULL != (hit = strstr(at, "/pub/ui/")))
	{
		const gchar *end = strchr(hit, '"');
		const gchar *slash;
		g_autofree gchar *name = NULL;
		g_autofree gchar *path = NULL;
		g_autofree gchar *contents = NULL;

		if (NULL == end)
			break;
		slash = g_strrstr_len(hit, end - hit, "/");
		name = g_strndup(slash + 1, end - slash - 1);
		path = g_build_filename("data", "static", name, NULL);
		g_string_append_len(out, at, end - at);
		g_string_append_c(out, '"');
		at = end + 1;
		if (g_file_get_contents(path, &contents, NULL, NULL))
		{
			/* After the tag, as the browser would apply it. */
			const gchar *close = strchr(at, '>');

			if (NULL != close)
			{
				g_string_append_len(out, at, close + 1 - at);
				at = close + 1;
			}
			g_string_append(out, g_str_has_suffix(name, ".css") ? "<style>" : "<script>");
			g_string_append(out, contents);
			g_string_append(out, g_str_has_suffix(name, ".css") ? "</style>" : "</script>");
		}
	}
	g_string_append(out, at);
	return g_string_free(out, FALSE);
}

/*
 * Whether this machine can decode an image at all.
 *
 * TRUE when GdkPixbuf here decodes a PNG. FALSE in a build without it, and
 * where its decoder cannot run -- glycin loads images in a bwrap sandbox
 * that mounts /dev, which some containers refuse ("Loader process exited
 * early"). *@why then says which, for a skip message; it stays owned by
 * this function. The probe runs once and is cached.
 */
static inline gboolean
venture_test_can_decode(
	const gchar	**why
){
#ifdef VENTURE_HAVE_GDK_PIXBUF
	/* A 1x1 PNG, so the probe needs no encoder of its own. */
	static const gchar	png_base64[] =
		"iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNkYPhfDwAChwGA60e6kgAAAABJRU5ErkJggg==";
	static gint			known = -1;
	static gchar		*reason = NULL;

	if (known < 0)
	{
		g_autoptr(GdkPixbufLoader)	loader = NULL;
		g_autoptr(GBytes)			png = NULL;
		g_autoptr(GError)			error = NULL;
		g_autofree guchar			*raw = NULL;
		gsize						length = 0;
		gboolean					ok;

		raw = g_base64_decode(png_base64, &length);
		png = g_bytes_new(raw, length);
		loader = gdk_pixbuf_loader_new_with_mime_type("image/png", &error);
		ok = (NULL != loader) && gdk_pixbuf_loader_write_bytes(loader, png, &error);

		if (NULL != loader)
			ok = gdk_pixbuf_loader_close(loader, ok ? &error : NULL) && ok;

		known = ok ? 1 : 0;

		if (!ok)
		{
			const gchar	*message = (NULL != error) ? error->message : "no reason";

			reason = g_strdup_printf("image decode unavailable: %s%s", message,
				(NULL != strstr(message, "Loader process"))
					? " (glycin's bwrap sandbox cannot mount /dev here)"
					: "");
		}
	}

	*why = reason;

	return 1 == known;
#else
	*why = "image decode unavailable: built without GdkPixbuf";

	return FALSE;
#endif
}

/* Skips the current test unless images can be decoded; TRUE to go on. */
static inline gboolean
venture_test_need_decoder(void)
{
	const gchar	*why = NULL;

	if (venture_test_can_decode(&why))
		return TRUE;

	g_test_skip(why);

	return FALSE;
}

#if defined(VENTURE_TYPE_FEEDS_SERVICE)
/* What venture_test_wait_push() waits on. */
typedef struct
{
	GAsyncResult	*result;
} VentureTestPushWait;

static inline void
venture_test_wait_push_done(
	GObject		*source,
	GAsyncResult	*result,
	gpointer	 data
){
	(void)source;
	((VentureTestPushWait *)data)->result = g_object_ref(result);
}

/*
 * Waits for a push's run, at most @timeout_seconds, by driving the default
 * main context: the worker hands runs back there and the service writes
 * them there. A test may run the loop so; src/ may not (ticket #98, which
 * took the synchronous wait out of the service).
 */
static inline gboolean
venture_test_wait_push(
	VentureFeedsService	*service,
	const gchar		*push_id,
	guint			 timeout_seconds,
	gint64			*out_run_id
){
	VentureTestPushWait wait = { NULL };
	gboolean written;

	venture_feeds_service_wait_push_async(service, push_id, timeout_seconds, NULL,
	                                      venture_test_wait_push_done, &wait);

	while (NULL == wait.result)
		g_main_context_iteration(NULL, TRUE);

	written = venture_feeds_service_wait_push_finish(service, wait.result, out_run_id, NULL);
	g_object_unref(wait.result);

	return written;
}
#endif
