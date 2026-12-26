/*
 * test-ready-database.c - What a test finds in a database made ready for it
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of VENTURE.
 */

#include <venture.h>
#include <sqlite3.h>
#include <string.h>

#include "venture-test-ready-database.h"
#include "venture-test-util.h"

typedef struct
{
	VentureDatabase	*first;
	VentureDatabase	*second;
	gchar		*directory;
} Fixture;

static VentureDatabase *
open_database(
	Fixture		*f,
	const gchar	*kind,
	const gchar	*name
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *uri = NULL;
	VentureDatabase *database;

	uri = (0 == g_strcmp0(kind, "memory"))
		? g_strdup("sqlite://:memory:")
		: g_strdup_printf("sqlite://%s/%s.db", f->directory, name);
	database = venture_database_new(uri, &error);
	g_assert_no_error(error);
	return database;
}

static void
migrate(VentureDatabase *database)
{
	g_autoptr(GError) error = NULL;
	gboolean ok;

	ok = venture_database_migrate(database,
		venture_entity_registry_get_default(), &error);
	g_assert_no_error(error);
	g_assert_true(ok);
}

static void
make_ready(VentureDatabase *database)
{
	g_autoptr(GError) error = NULL;
	gboolean ok;

	ok = venture_test_database_make_ready(database, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
}

static void
set_up(
	Fixture		*f,
	gconstpointer	 kind
){
	g_autoptr(GError) error = NULL;

	f->directory = g_dir_make_tmp("venture-ready-database-XXXXXX", &error);
	g_assert_no_error(error);
	f->first = open_database(f, kind, "first");
	f->second = open_database(f, kind, "second");
	make_ready(f->first);
	make_ready(f->second);
}

static void
tear_down(
	Fixture		*f,
	gconstpointer	 kind
){
	(void)kind;
	g_clear_object(&f->first);
	g_clear_object(&f->second);
	venture_test_remove_tree(f->directory);
	g_clear_pointer(&f->directory, g_free);
}

static gint64
add_company(
	VentureDatabase	*database,
	const gchar	*name
){
	g_autoptr(VentureCompany) company = venture_company_new();
	g_autoptr(GError) error = NULL;

	g_object_set(company, "name", name, NULL);
	venture_entity_set_organization_id(VENTURE_ENTITY(company), 1);
	venture_database_save(database, VENTURE_ENTITY(company), NULL, &error);
	g_assert_no_error(error);
	return venture_entity_get_id(VENTURE_ENTITY(company));
}

static gint64
count_companies(VentureDatabase *database)
{
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_COMPANY);
	g_autoptr(GError) error = NULL;
	gint64 count;

	count = venture_database_count(database, query, &error);
	g_assert_no_error(error);
	return count;
}

static gchar *
read_setting(
	VentureDatabase	*database,
	const gchar	*setting
){
	g_autoptr(OrmResult) result = NULL;
	g_autoptr(OrmValue) value = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *sql = g_strconcat("PRAGMA ", setting, NULL);

	result = venture_database_query_raw(database, sql, NULL, &error);
	g_assert_no_error(error);
	value = orm_result_get_scalar(result);
	g_assert_nonnull(value);
	if (ORM_VALUE_STRING == orm_value_get_value_type(value))
		return g_strdup(orm_value_get_string(value));
	return g_strdup_printf("%" G_GINT64_FORMAT, orm_value_get_integer(value));
}

static void
test_settings(
	Fixture		*f,
	gconstpointer	 kind
){
	gboolean memory = (0 == g_strcmp0(kind, "memory"));
	const gchar *expected[][2] = {
		{ "journal_mode", memory ? "memory" : "wal" },
		{ "foreign_keys", "1" },
		{ "synchronous", "1" },
		{ "page_size", "4096" },
		{ "auto_vacuum", "0" },
		{ "encoding", "UTF-8" },
		{ "user_version", "0" },
		{ "application_id", "0" },
		{ "integrity_check", "ok" }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(expected); i++)
	{
		g_autofree gchar *actual = read_setting(f->first, expected[i][0]);

		g_test_message("%s = %s", expected[i][0], actual);
		g_assert_cmpstr(actual, ==, expected[i][1]);
	}
}

static void
test_a_write_stays_in_its_own_database(
	Fixture		*f,
	gconstpointer	 kind
){
	g_autoptr(VentureDatabase) later = NULL;
	gint64 first_id;

	first_id = add_company(f->first, "Written by the first case");
	g_assert_cmpint(count_companies(f->first), ==, 1);
	g_assert_cmpint(count_companies(f->second), ==, 0);

	later = open_database(f, kind, "later");
	make_ready(later);
	g_assert_cmpint(count_companies(later), ==, 0);
	g_assert_cmpint(add_company(later, "Written by the next case"), ==, first_id);
	g_assert_cmpint(count_companies(f->first), ==, 1);
	g_assert_cmpint(count_companies(f->second), ==, 0);
}

/* A time or a generated id: the only values that two migrations of the same
 * tables do not share. */
static gboolean
differs_in_every_migration(const gchar *column)
{
	const gchar *columns[] = {
		"uuid", "created_at", "updated_at", "occurred_at", "applied_at", "applied"
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(columns); i++)
		if (0 == g_strcmp0(column, columns[i]))
			return TRUE;
	return FALSE;
}

static sqlite3_stmt *
prepare(
	sqlite3		*handle,
	const gchar	*sql
){
	sqlite3_stmt *statement = NULL;

	g_assert_cmpint(sqlite3_prepare_v2(handle, sql, -1, &statement, NULL), ==, SQLITE_OK);
	return statement;
}

static guint
describe_rows(
	sqlite3		*handle,
	const gchar	*name,
	const gchar	*sql,
	GString		*description
){
	sqlite3_stmt *statement = prepare(handle, sql);
	guint n_rows = 0;
	gint i;

	while (SQLITE_ROW == sqlite3_step(statement))
	{
		g_string_append_printf(description, "%s:", name);
		for (i = 0; i < sqlite3_column_count(statement); i++)
		{
			const gchar *column = sqlite3_column_name(statement, i);
			const gchar *value = (const gchar *)sqlite3_column_text(statement, i);

			g_string_append_printf(description, " %s=%s", column,
				NULL == value ? "NULL" :
				differs_in_every_migration(column) ? "(set)" : value);
		}
		g_string_append_c(description, '\n');
		n_rows++;
	}
	g_assert_cmpint(sqlite3_finalize(statement), ==, SQLITE_OK);
	return n_rows;
}

/* The schema and every row of every table, as text. */
static gchar *
describe_database(VentureDatabase *database)
{
	g_autoptr(GString) description = g_string_new(NULL);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;
	sqlite3_stmt *tables;
	sqlite3 *handle = NULL;
	guint n_objects;
	guint n_rows = 0;

	path = venture_test_database_get_path(database, &error);
	g_assert_no_error(error);
	g_assert_cmpint(sqlite3_open_v2(path, &handle,
		SQLITE_OPEN_READWRITE | SQLITE_OPEN_URI, NULL), ==, SQLITE_OK);
	n_objects = describe_rows(handle, "schema",
		"SELECT type, name, tbl_name, sql FROM sqlite_master ORDER BY type, name",
		description);
	tables = prepare(handle,
		"SELECT name FROM sqlite_master WHERE type = 'table' ORDER BY name");
	while (SQLITE_ROW == sqlite3_step(tables))
	{
		const gchar *table = (const gchar *)sqlite3_column_text(tables, 0);
		g_autofree gchar *sql = g_strdup_printf("SELECT * FROM \"%s\" ORDER BY 1", table);

		n_rows += describe_rows(handle, table, sql, description);
	}
	g_assert_cmpint(sqlite3_finalize(tables), ==, SQLITE_OK);
	g_assert_cmpint(sqlite3_close(handle), ==, SQLITE_OK);
	g_test_message("compared %u tables and indexes and %u rows", n_objects, n_rows);
	g_assert_cmpuint(n_objects, >, 1000);
	g_assert_cmpuint(n_rows, >, 100);
	return g_string_free(g_steal_pointer(&description), FALSE);
}

static void
assert_same_text(
	const gchar	*actual,
	const gchar	*expected
){
	g_auto(GStrv) actual_lines = g_strsplit(actual, "\n", -1);
	g_auto(GStrv) expected_lines = g_strsplit(expected, "\n", -1);
	guint i;

	for (i = 0; NULL != actual_lines[i] && NULL != expected_lines[i]; i++)
		g_assert_cmpstr(actual_lines[i], ==, expected_lines[i]);
	g_assert_cmpstr(actual_lines[i], ==, expected_lines[i]);
}

static void
assert_a_copy_equals_a_migration(
	Fixture		*f,
	const gchar	*kind
){
	g_autoptr(VentureDatabase) copied = open_database(f, kind, "copied");
	g_autoptr(VentureDatabase) migrated = open_database(f, kind, "migrated");
	g_autofree gchar *actual = NULL;
	g_autofree gchar *expected = NULL;

	make_ready(copied);
	migrate(migrated);
	actual = describe_database(copied);
	expected = describe_database(migrated);
	assert_same_text(actual, expected);
}

static void
test_a_copy_equals_a_migration(
	Fixture		*f,
	gconstpointer	 kind
){
	assert_a_copy_equals_a_migration(f, kind);
}

static void
test_the_default_currency_is_part_of_the_name(
	Fixture		*f,
	gconstpointer	 kind
){
	g_autofree gchar *currency = g_strdup(venture_money_get_default_currency());
	g_autofree gchar *before = venture_test_ready_image_name();
	g_autofree gchar *after = NULL;

	venture_money_set_default_currency("EUR");
	after = venture_test_ready_image_name();
	g_assert_cmpstr(after, !=, before);
	assert_a_copy_equals_a_migration(f, kind);
	venture_money_set_default_currency(currency);
}

static void
enable_every_module_except(const gchar *switched_off)
{
	g_autoptr(VentureModuleRegistry) modules = venture_module_registry_new();
	g_autoptr(VentureConfig) config = venture_config_new();
	g_autoptr(GError) error = NULL;

	if (NULL != switched_off)
		venture_config_set_module_enabled(config, switched_off, FALSE);
	venture_module_registry_register_builtins(modules);
	venture_module_registry_configure(modules, config, &error);
	g_assert_no_error(error);
	venture_module_registry_apply(modules, venture_entity_registry_get_default());
}

static void
test_the_enabled_modules_are_part_of_the_name(
	Fixture		*f,
	gconstpointer	 kind
){
	g_autofree gchar *before = NULL;
	g_autofree gchar *after = NULL;

	enable_every_module_except(NULL);
	before = venture_test_ready_image_name();
	enable_every_module_except("ai_messages");
	after = venture_test_ready_image_name();
	g_assert_cmpstr(after, !=, before);
	assert_a_copy_equals_a_migration(f, kind);
	enable_every_module_except(NULL);
}

static void
test_a_database_with_tables_is_refused(
	Fixture		*f,
	gconstpointer	 kind
){
	g_autoptr(GError) error = NULL;

	(void)kind;
	add_company(f->first, "Kept");
	g_assert_false(venture_test_database_make_ready(f->first, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT);
	g_assert_cmpint(count_companies(f->first), ==, 1);
}

static void
test_an_image_that_cannot_be_made_is_an_error(
	Fixture		*f,
	gconstpointer	 kind
){
	g_autoptr(VentureDatabase) database = open_database(f, kind, "empty");
	g_autofree gchar *shared = g_strdup(g_getenv(VENTURE_TEST_READY_DIRECTORY_VARIABLE));
	g_autofree gchar *missing = g_build_filename(f->directory, "missing", NULL);
	g_autofree gchar *path = NULL;
	g_autoptr(GError) error = NULL;
	sqlite3 *handle = NULL;

	g_setenv(VENTURE_TEST_READY_DIRECTORY_VARIABLE, missing, TRUE);
	g_assert_false(venture_test_database_make_ready(database, &error));
	g_assert_error(error, G_FILE_ERROR, G_FILE_ERROR_NOENT);
	g_assert_nonnull(strstr(error->message, missing));
	if (NULL != shared)
		g_setenv(VENTURE_TEST_READY_DIRECTORY_VARIABLE, shared, TRUE);
	else
		g_unsetenv(VENTURE_TEST_READY_DIRECTORY_VARIABLE);

	g_clear_error(&error);
	path = venture_test_database_get_path(database, &error);
	g_assert_no_error(error);
	g_assert_cmpint(sqlite3_open_v2(path, &handle,
		SQLITE_OPEN_READWRITE | SQLITE_OPEN_URI, NULL), ==, SQLITE_OK);
	g_assert_true(venture_test_sqlite_is_empty(handle, path, &error));
	g_assert_no_error(error);
	g_assert_cmpint(sqlite3_close(handle), ==, SQLITE_OK);
}

static void
add_for_both_kinds(
	const gchar	*name,
	void		(*test)(Fixture *, gconstpointer)
){
	const gchar *kinds[] = { "memory", "file" };
	guint i;

	for (i = 0; i < G_N_ELEMENTS(kinds); i++)
	{
		g_autofree gchar *path = g_strdup_printf("/ready-database/%s/%s", name, kinds[i]);

		g_test_add(path, Fixture, kinds[i], set_up, test, tear_down);
	}
}

int
main(
	int	  argc,
	char	**argv
){
	g_test_init(&argc, &argv, NULL);

	add_for_both_kinds("settings", test_settings);
	add_for_both_kinds("a-write-stays-in-its-own-database",
		test_a_write_stays_in_its_own_database);
	add_for_both_kinds("a-copy-equals-a-migration", test_a_copy_equals_a_migration);
	add_for_both_kinds("the-default-currency-is-part-of-the-name",
		test_the_default_currency_is_part_of_the_name);
	add_for_both_kinds("the-enabled-modules-are-part-of-the-name",
		test_the_enabled_modules_are_part_of_the_name);
	add_for_both_kinds("a-database-with-tables-is-refused",
		test_a_database_with_tables_is_refused);
	add_for_both_kinds("an-image-that-cannot-be-made-is-an-error",
		test_an_image_that_cannot_be_made_is_an_error);

	return g_test_run();
}
