/*
 * venture-forge-git-private.h - Running git where somebody else writes
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Git runs programs its configuration names: a file-system monitor, a
 * hook, a content filter, a signature checker, an ssh command. The server
 * runs git with its own uid and environment, so a repository it did not
 * write must not get to name one. Every server-side git goes through these.
 */

#ifndef VENTURE_FORGE_GIT_PRIVATE_H
#define VENTURE_FORGE_GIT_PRIVATE_H

#include <glib.h>

G_BEGIN_DECLS

/*
 * venture_forge_git_append_config:
 * @argv: (element-type utf8): arguments under construction, after the git
 *   executable and before the command; the strings are static
 *
 * Appends the `-c` settings that switch off everything git would run for a
 * repository. A command-line setting beats the repository's own
 * configuration, and whatever that includes.
 */
void
venture_forge_git_append_config(GPtrArray *argv);

/*
 * venture_forge_git_environ:
 *
 * The server's environment without the variables that would point git at
 * another repository, another configuration or a program to run.
 *
 * Returns: (transfer full): an environment, for g_strfreev()
 */
gchar **
venture_forge_git_environ(void);

/*
 * venture_forge_git_find_nested:
 * @worktree: a checkout
 *
 * Looks for a `.git`, in any case, anywhere below the top of @worktree.
 * Git refuses to check one out, so one that is there was put there
 * afterwards -- and git, meeting it, reads its configuration as a
 * submodule's.
 *
 * Returns: (transfer full) (nullable): the first one's path, or %NULL
 */
gchar *
venture_forge_git_find_nested(const gchar *worktree);

G_END_DECLS

#endif /* VENTURE_FORGE_GIT_PRIVATE_H */
