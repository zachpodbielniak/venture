/*
 * venture-avatar-test-private.h - Test hooks for the profile picture store
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Not installed and not introspected: for the test suite only.
 */

#ifndef VENTURE_AVATAR_TEST_PRIVATE_H
#define VENTURE_AVATAR_TEST_PRIVATE_H

#include <glib.h>

G_BEGIN_DECLS

/*
 * VentureAvatarRenderHook:
 * @user_data: what venture_avatar_set_render_hook() was given
 *
 * Called on the thread that decodes a picture -- a render worker, or the
 * caller's own for venture_avatar_render() -- once it holds the decode
 * slot and before it decodes. It may block, to hold a decode open.
 */
typedef void (*VentureAvatarRenderHook)(gpointer user_data);

/*
 * venture_avatar_set_render_hook:
 * @hook: (nullable): called at the start of every decode
 * @user_data: data for @hook
 *
 * Lets a test hold a decode open, to see what the server does meanwhile
 * (VENTURE #146). Set it while no decode is running.
 */
void
venture_avatar_set_render_hook(
	VentureAvatarRenderHook	 hook,
	gpointer		 user_data
);

G_END_DECLS

#endif /* VENTURE_AVATAR_TEST_PRIVATE_H */
