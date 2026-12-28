/*
 * venture-test-ready-database.h - A migrated database, copied for each case
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of VENTURE.
 */

#pragma once

#include <venture.h>
#include <sqlite3.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/file.h>
#include <unistd.h>

#include "core/venture-currency.h"
#include "goods/venture-stock-engine.h"
#include "venture-test-util.h"

#define VENTURE_TEST_READY_DIRECTORY_VARIABLE "VENTURE_TEST_READY_DIRECTORY"

static gchar *venture_test_ready_private_directory;

static inline void
venture_test_ready_private_directory_remove(void)
{
	venture_test_remove_tree(venture_test_ready_private_directory);
	g_clear_pointer(&venture_test_ready_private_directory, g_free);
}

/* `make test` names one directory for its whole run; a program started by
 * hand makes one of its own, so no image outlives the build it came from. */
static inline const gchar *
venture_test_ready_directory(GError **error)
{
	const gchar *shared = g_getenv(VENTURE_TEST_READY_DIRECTORY_VARIABLE);

	if (NULL != shared && '\0' != *shared)
		return shared;
	if (NULL == venture_test_ready_private_directory)
	{
		venture_test_ready_private_directory =
			g_dir_make_tmp("venture-ready-databases-XXXXXX", error);
		if (NULL != venture_test_ready_private_directory)
			atexit(venture_test_ready_private_directory_remove);
	}
	return venture_test_ready_private_directory;
}

static inline void
venture_test_checksum_add(
	GChecksum	*checksum,
	const gchar	*text
){
	g_checksum_update(checksum, (const guchar *)text, (gssize)strlen(text) + 1);
}

/* Everything a migration's result depends on, apart from the program's own
 * code: the enabled types with their tables and indexes, and the currency
 * that the first organization is given. */
static inline gchar *
venture_test_ready_image_name(void)
{
	g_autoptr(GChecksum) checksum = g_checksum_new(G_CHECKSUM_SHA256);
	g_autofree GType *types = NULL;
	guint n_types;
	guint i;

	venture_test_checksum_add(checksum, venture_money_get_default_currency());
	types = venture_entity_registry_list_types(
		venture_entity_registry_get_default(), &n_types);
	for (i = 0; i < n_types; i++)
	{
		g_autofree gchar *table = NULL;
		g_auto(GStrv) indexes = NULL;
		guint j;

		table = venture_schema_get_create_table_sql(types[i], ORM_DIALECT_SQLITE);
		indexes = venture_schema_get_create_index_sql(types[i], ORM_DIALECT_SQLITE);
		venture_test_checksum_add(checksum, g_type_name(types[i]));
		venture_test_checksum_add(checksum, table);
		for (j = 0; NULL != indexes[j]; j++)
			venture_test_checksum_add(checksum, indexes[j]);
	}
	return g_strconcat(g_checksum_get_string(checksum), ".db", NULL);
}

static inline gboolean
venture_test_sqlite_fail(
	sqlite3		 *handle,
	const gchar	 *what,
	const gchar	 *path,
	GError		**error
){
	g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_DATABASE, "%s %s: %s",
		what, path, (NULL != handle) ? sqlite3_errmsg(handle) : "out of memory");
	return FALSE;
}

static inline gboolean
venture_test_sqlite_is_empty(
	sqlite3		 *handle,
	const gchar	 *path,
	GError		**error
){
	sqlite3_stmt *statement = NULL;
	gint objects = -1;

	if (SQLITE_OK == sqlite3_prepare_v2(handle,
			"SELECT count(*) FROM sqlite_master", -1, &statement, NULL) &&
		SQLITE_ROW == sqlite3_step(statement))
		objects = sqlite3_column_int(statement, 0);
	sqlite3_finalize(statement);
	if (objects < 0)
		return venture_test_sqlite_fail(handle, "Cannot read", path, error);
	if (objects > 0)
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT,
			"%s already holds %d tables and indexes; only an empty database is made ready",
			path, objects);
		return FALSE;
	}
	return TRUE;
}

static inline gboolean
venture_test_sqlite_copy_into_empty(
	const gchar	 *from_path,
	const gchar	 *to_path,
	GError		**error
){
	sqlite3 *from = NULL;
	sqlite3 *to = NULL;
	sqlite3_backup *backup;
	gboolean ok = FALSE;

	if (SQLITE_OK != sqlite3_open_v2(from_path, &from,
			SQLITE_OPEN_READWRITE | SQLITE_OPEN_URI, NULL))
		venture_test_sqlite_fail(from, "Cannot open", from_path, error);
	else if (SQLITE_OK != sqlite3_open_v2(to_path, &to,
			SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_URI, NULL))
		venture_test_sqlite_fail(to, "Cannot open", to_path, error);
	else if (venture_test_sqlite_is_empty(to, to_path, error))
	{
		backup = sqlite3_backup_init(to, "main", from, "main");
		if (NULL != backup)
		{
			sqlite3_backup_step(backup, -1);
			ok = (SQLITE_OK == sqlite3_backup_finish(backup));
		}
		if (!ok)
			venture_test_sqlite_fail(to, "Cannot copy into", to_path, error);
	}
	sqlite3_close(from);
	sqlite3_close(to);
	return ok;
}

static inline gboolean
venture_test_database_read_url(
	VentureDatabase	 *database,
	OrmConnection	 *connection,
	gpointer	  user_data,
	GError		**error
){
	gchar **url = user_data;

	(void)database;
	(void)error;
	*url = g_strdup(orm_engine_get_url(orm_connection_get_engine(connection)));
	return TRUE;
}

/* The name under which a second SQLite connection opens the same database.
 * orm-glib puts a slash before the "file:" name of an in-memory one. */
static inline gchar *
venture_test_database_get_path(
	VentureDatabase	 *database,
	GError		**error
){
	g_autofree gchar *url = NULL;
	const gchar *path;

	if (!venture_database_run_on_writer(database,
			venture_test_database_read_url, &url, error))
		return NULL;
	path = url + strlen("sqlite://");
	return g_strdup(g_str_has_prefix(path, "/file:") ? path + 1 : path);
}

static inline gboolean
venture_test_ready_image_build(
	const gchar	 *image,
	GError		**error
){
	g_autoptr(VentureDatabase) database = NULL;
	g_autofree gchar *source = NULL;
	g_autofree gchar *unfinished = g_strconcat(image, ".unfinished", NULL);

	database = venture_database_new("sqlite://:memory:", error);
	if (NULL == database ||
		!venture_database_migrate(database,
			venture_entity_registry_get_default(), error))
		return FALSE;
	source = venture_test_database_get_path(database, error);
	if (NULL == source)
		return FALSE;
	g_unlink(unfinished);
	if (!venture_test_sqlite_copy_into_empty(source, unfinished, error))
		return FALSE;
	if (0 != g_rename(unfinished, image))
	{
		g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(errno),
			"Cannot rename %s: %s", unfinished, g_strerror(errno));
		return FALSE;
	}
	return TRUE;
}

/* Programs that want the same image at once wait for the one that builds
 * it. The lock ends with its holder, so a crash leaves nobody waiting. */
static inline gboolean
venture_test_ready_image_ensure(
	const gchar	 *image,
	GError		**error
){
	g_autofree gchar *lock_path = NULL;
	gboolean ok;
	gint lock;

	if (g_file_test(image, G_FILE_TEST_EXISTS))
		return TRUE;
	lock_path = g_strconcat(image, ".lock", NULL);
	lock = g_open(lock_path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
	if (lock < 0 || 0 != flock(lock, LOCK_EX))
	{
		g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(errno),
			"Cannot lock %s: %s", lock_path, g_strerror(errno));
		if (lock >= 0)
			close(lock);
		return FALSE;
	}
	ok = g_file_test(image, G_FILE_TEST_EXISTS) ||
		venture_test_ready_image_build(image, error);
	close(lock);
	return ok;
}

/*
 * venture_test_database_make_ready:
 * @database: an empty database
 * @error: return location for a #GError
 *
 * Leaves @database as venture_database_migrate() with the default registry
 * would. A SQLite database is given a copy of an image that was migrated
 * once; a PostgreSQL one is migrated.
 *
 * Returns: %TRUE on success; there is no second way when the copy fails
 */
static inline gboolean
venture_test_database_make_ready(
	VentureDatabase	 *database,
	GError		**error
){
	g_autofree gchar *image = NULL;
	g_autofree gchar *name = NULL;
	g_autofree gchar *path = NULL;
	const gchar *directory;

	if (VENTURE_DATABASE_BACKEND_SQLITE != venture_database_get_backend(database))
		return venture_database_migrate(database,
			venture_entity_registry_get_default(), error);
	directory = venture_test_ready_directory(error);
	if (NULL == directory)
		return FALSE;
	name = venture_test_ready_image_name();
	image = g_build_filename(directory, name, NULL);
	path = venture_test_database_get_path(database, error);
	return NULL != path &&
		venture_test_ready_image_ensure(image, error) &&
		venture_test_sqlite_copy_into_empty(image, path, error) &&
		venture_currency_database_migrated(database, error) &&
		venture_stock_engine_migrate(database, error);
}
