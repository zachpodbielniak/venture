/*
 * venture-forge-git.c - Running git where somebody else writes
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "venture.h"
#include "forge/venture-forge-git-private.h"

/*
 * What a repository may not decide. The settings that name a program come
 * first; the rest keep git from reaching a transport or another repository
 * that nobody asked for. A content filter or a diff driver has a name of
 * the repository's choosing and so cannot be listed here: a run's
 * configuration is kept out of the agent's reach instead (see
 * venture_work_git()), and no command below asks for a diff's text.
 */
static const gchar *const git_config[] = {
	"core.fsmonitor=false",
	"core.hooksPath=/dev/null",
	"core.attributesFile=/dev/null",
	"core.sshCommand=ssh",
	"core.pager=cat",
	"core.editor=false",
	"sequence.editor=false",
	"credential.helper=",
	"commit.gpgSign=false",
	"tag.gpgSign=false",
	"push.gpgSign=false",
	"log.showSignature=false",
	"gpg.program=false",
	"gpg.openpgp.program=false",
	"gpg.x509.program=false",
	"gpg.ssh.program=false",
	"gc.auto=0",
	"maintenance.auto=false",
	"http.followRedirects=false",
	"http.sslVerify=true",
	"http.extraHeader=",
	"diff.ignoreSubmodules=all",
	"submodule.recurse=false",
	"fetch.recurseSubmodules=false",
	"push.recurseSubmodules=no",
	"protocol.allow=never",
	"protocol.https.allow=always",
	"protocol.ssh.allow=always"
};

void
venture_forge_git_append_config(GPtrArray *argv)
{
	guint i;

	g_return_if_fail(NULL != argv);

	for (i = 0; i < G_N_ELEMENTS(git_config); i++)
	{
		g_ptr_array_add(argv, (gpointer)"-c");
		g_ptr_array_add(argv, (gpointer)git_config[i]);
	}
}

gchar **
venture_forge_git_environ(void)
{
	/* What `git rev-parse --local-env-vars` lists, and what names a
	 * program. GIT_SSH_COMMAND stays: the server's own environment is the
	 * operator's, and it is how they choose a key. */
	static const gchar *const dropped[] = {
		"GIT_ALTERNATE_OBJECT_DIRECTORIES", "GIT_COMMON_DIR", "GIT_CONFIG",
		"GIT_CONFIG_COUNT", "GIT_CONFIG_PARAMETERS", "GIT_DIR", "GIT_EDITOR",
		"GIT_EXTERNAL_DIFF", "GIT_GRAFT_FILE", "GIT_IMPLICIT_WORK_TREE",
		"GIT_INDEX_FILE", "GIT_NAMESPACE", "GIT_NO_REPLACE_OBJECTS",
		"GIT_OBJECT_DIRECTORY", "GIT_PAGER", "GIT_PREFIX",
		"GIT_PROXY_COMMAND", "GIT_REPLACE_REF_BASE", "GIT_SEQUENCE_EDITOR",
		"GIT_SHALLOW_FILE", "GIT_TEMPLATE_DIR", "GIT_WORK_TREE",
		"VENTURE_FORGE_TOKEN"
	};
	gchar **env = g_get_environ();
	guint i;

	for (i = 0; i < G_N_ELEMENTS(dropped); i++)
		env = g_environ_unsetenv(env, dropped[i]);

	/* A git that cannot find a credential must fail rather than block
	 * forever on a terminal read. */
	env = g_environ_setenv(env, "GIT_TERMINAL_PROMPT", "0", TRUE);
	env = g_environ_setenv(env, "GIT_ATTR_NOSYSTEM", "1", TRUE);
	/* An object missing from a partial clone is fetched on the spot, over
	 * a transport the repository's configuration describes. */
	env = g_environ_setenv(env, "GIT_NO_LAZY_FETCH", "1", TRUE);
	return env;
}

static gchar *
find_nested(
	const gchar	*directory,
	gboolean	 top
){
	g_autoptr(GDir) dir = g_dir_open(directory, 0, NULL);
	const gchar *name;

	if (NULL == dir)
		return NULL;

	while (NULL != (name = g_dir_read_name(dir)))
	{
		g_autofree gchar *full = g_build_filename(directory, name, NULL);
		gchar *found;

		if (0 == g_ascii_strcasecmp(name, ".git"))
		{
			/* The checkout's own, at the top. */
			if (top && 0 == g_strcmp0(name, ".git"))
				continue;
			return g_steal_pointer(&full);
		}
		if (g_file_test(full, G_FILE_TEST_IS_SYMLINK) ||
		    !g_file_test(full, G_FILE_TEST_IS_DIR))
			continue;
		found = find_nested(full, FALSE);
		if (NULL != found)
			return found;
	}
	return NULL;
}

gchar *
venture_forge_git_find_nested(const gchar *worktree)
{
	g_return_val_if_fail(NULL != worktree, NULL);

	return find_nested(worktree, TRUE);
}
