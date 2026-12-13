/*
 * venture-forge-call-private.h - A request's forge call, off the main loop
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The forge client is synchronous by design (venture-forge-client.h). Two
 * callers still need its answer before they can answer their own request:
 * the forge's Test button -- whoami, on the settings page, its API and the
 * verify routes -- and the factory's release publish, whose route answers
 * with the release as the forge left it. Both used to make the call on the
 * request's fiber, which runs on the main thread, so a slow or unreachable
 * forge held the whole server for up to forge.request_timeout.
 *
 * These run the call on a worker thread and wait for it the fiber's way
 * (venture_fiber_wait_begin()): the request's fiber yields, giving back the
 * writer turn it holds, and the loop serves everybody else meanwhile; a
 * plain stack -- a test, the command line, a caller inside a transaction --
 * waits on a private context that dispatches only this call. The answer
 * the caller builds afterwards is the one it built before.
 *
 * The worker touches only the client and copies of the arguments, never
 * the caller's stack: what it learns is handed back through the task.
 */

#ifndef VENTURE_FORGE_CALL_PRIVATE_H
#define VENTURE_FORGE_CALL_PRIVATE_H

#include "venture.h"

G_BEGIN_DECLS

/*
 * venture_forge_call_whoami:
 * @client: the forge's client
 * @database: (nullable): the database whose open transaction a fiber is
 *   never resumed inside
 * @error: (out) (optional): return location for a #GError
 *
 * venture_forge_client_whoami(), on a worker.
 *
 * Returns: (transfer full) (nullable): the login, or %NULL with @error set
 */
gchar *
venture_forge_call_whoami(
	VentureForgeClient	 *client,
	VentureDatabase		 *database,
	GError			**error
);

/*
 * venture_forge_call_create_release:
 * @client: the forge's client
 * @database: (nullable): as for venture_forge_call_whoami()
 * @repo_full_name: owner/name
 * @tag: the tag to cut
 * @target: (nullable): the commit or branch to cut it at
 * @name: the release's title
 * @body: (nullable): its notes
 * @draft: whether it is a draft
 * @prerelease: whether it is a pre-release
 * @out_id: (out) (optional): the forge's id for it
 * @out_url: (out) (optional) (transfer full): its page
 * @error: (out) (optional): return location for a #GError
 *
 * venture_forge_client_create_release(), on a worker. Called once per
 * attempt and never repeated here: a release is irreversible, so an answer
 * lost on the way back is reported as the failure it looks like, and the
 * caller decides -- the factory never retries it.
 *
 * Returns: %TRUE when the forge made the release
 */
gboolean
venture_forge_call_create_release(
	VentureForgeClient	 *client,
	VentureDatabase		 *database,
	const gchar		 *repo_full_name,
	const gchar		 *tag,
	const gchar		 *target,
	const gchar		 *name,
	const gchar		 *body,
	gboolean		  draft,
	gboolean		  prerelease,
	gint64			 *out_id,
	gchar			**out_url,
	GError			**error
);

G_END_DECLS

#endif /* VENTURE_FORGE_CALL_PRIVATE_H */
