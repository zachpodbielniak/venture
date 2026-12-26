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
set_up(
	Fixture		*f,
	gconstpointer	 kind
){
	g_autoptr(GError) error = NULL;

	f->directory = g_dir_make_tmp("venture-ready-database-XXXXXX", &error);
	g_assert_no_error(error);
	f->first = open_database(f, kind, "first");
	f->second = open_database(f, kind, "second");
	migrate(f->first);
	migrate(f->second);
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
	migrate(later);
	g_assert_cmpint(count_companies(later), ==, 0);
	g_assert_cmpint(add_company(later, "Written by the next case"), ==, first_id);
	g_assert_cmpint(count_companies(f->first), ==, 1);
	g_assert_cmpint(count_companies(f->second), ==, 0);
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

	return g_test_run();
}
