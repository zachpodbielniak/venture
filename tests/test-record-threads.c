/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * test-record-threads.c - Records built on several threads at once
 * (VENTURE #98 step 5 addendum)
 *
 * Since step 5 a record is built on the thread of the connection that read
 * its rows, so several threads build records at once while the main thread
 * goes on. What makes that safe is that construction reads only frozen
 * metadata. These tests hold it:
 *
 *   - every built-in record type is built on four threads at once while
 *     the main thread serialises records -- built with CFLAGS_SAN and
 *     LDFLAGS_SAN set to -fsanitize=thread it is run under ThreadSanitizer,
 *     which reports any unsynchronised access;
 *   - a write to a frozen type's metadata is a g_critical() and changes
 *     nothing; the same value again is not a write;
 *   - no record type overrides notify or dispatch_properties_changed, so
 *     the notifications construction raises run nothing on the thread that
 *     builds.
 */
#include <venture.h>
#include <string.h>

#include "db/venture-database-test-private.h"
#include "model/venture-entity-test-private.h"
#include "venture-test-ready-database.h"

#define BUILDERS (4)
#define ROUNDS (3)

/* --- Every type on four threads ----------------------------------------- */

typedef struct
{
	VentureDatabase	*database;
	GPtrArray	*types;		/* GType, as GSIZE_TO_POINTER */
	GPtrArray	*results;	/* OrmResult, one per type per round */
	gint		*go;		/* atomic: 1 once every builder exists */
	guint64		 built;
} Builder;

static gpointer
builder_run(gpointer data)
{
	Builder *b = data;
	guint i;

	while (0 == g_atomic_int_get(b->go))
		g_thread_yield();
	for (i = 0; i < b->results->len; i++)
	{
		GType type = GPOINTER_TO_SIZE(g_ptr_array_index(b->types, i % b->types->len));
		g_autoptr(GPtrArray) records = venture_database_test_build_records(b->database, type,
			g_ptr_array_index(b->results, i));

		b->built += records->len;
	}
	return NULL;
}

/*
 * The rows a type's records are built from: the real ones, and one row of
 * the table's columns with every value NULL (a LEFT JOIN that matches
 * nothing), so every type is built even with an empty table.
 */
static OrmResult *
rows_for(VentureDatabase *db, GType type)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) prototype = g_object_new(type, NULL);
	g_autofree gchar *sql = g_strdup_printf(
		"SELECT t.* FROM (SELECT 1 AS one) AS j LEFT JOIN \"%s\" AS t ON 0 = 1 "
		"UNION ALL SELECT * FROM \"%s\"",
		venture_entity_get_table_name(prototype), venture_entity_get_table_name(prototype));
	OrmResult *result = venture_database_query_raw(db, sql, NULL, &error);

	g_assert_no_error(error);
	g_assert_nonnull(result);
	return result;
}

static void
seed(VentureDatabase *db)
{
	g_autoptr(GError) error = NULL;
	guint i;

	for (i = 0; i < 20; i++)
	{
		g_autofree gchar *name = g_strdup_printf("Threaded %u", i);
		g_autoptr(VentureEntity) company = g_object_new(VENTURE_TYPE_COMPANY, "name", name, NULL);
		g_autoptr(VentureEntity) contact = g_object_new(VENTURE_TYPE_CONTACT, "name", name, NULL);

		g_assert_true(venture_database_save(db, company, NULL, &error));
		g_assert_no_error(error);
		g_assert_true(venture_database_save(db, contact, NULL, &error));
		g_assert_no_error(error);
	}
}

/*
 * Breaks -- under ThreadSanitizer, as a reported race; without it, only by
 * luck -- if building a record touches anything that is not frozen or
 * locked: four threads build every built-in type ROUNDS times from their
 * own buffered rows while the main thread serialises records of the same
 * types, which reads the same class metadata.
 */
static void
test_every_type_on_four_threads(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureDatabase) db = venture_database_new("sqlite://:memory:", &error);
	g_autoptr(GPtrArray) types = g_ptr_array_new();
	g_autofree GType *registered = NULL;
	Builder builders[BUILDERS];
	GThread *threads[BUILDERS];
	gint go = 0;
	guint n_types;
	guint i, r, t;
	guint64 built = 0;

	g_assert_no_error(error);
	g_assert_true(venture_test_database_make_ready(db, &error));
	g_assert_no_error(error);
	seed(db);
	venture_entity_types_freeze();

	registered = venture_entity_registry_list_types(venture_entity_registry_get_default(), &n_types);
	for (i = 0; i < n_types; i++)
		g_ptr_array_add(types, GSIZE_TO_POINTER(registered[i]));
	g_assert_cmpuint(types->len, >, 100);

	for (t = 0; t < BUILDERS; t++)
	{
		builders[t].database = db;
		builders[t].types = types;
		builders[t].results = g_ptr_array_new_with_free_func(g_object_unref);
		builders[t].go = &go;
		builders[t].built = 0;
		for (r = 0; r < ROUNDS; r++)
			for (i = 0; i < types->len; i++)
				g_ptr_array_add(builders[t].results,
					rows_for(db, GPOINTER_TO_SIZE(g_ptr_array_index(types, i))));
		threads[t] = g_thread_new("builder", builder_run, &builders[t]);
	}
	g_atomic_int_set(&go, 1);

	/* Meanwhile the main thread reads the same metadata. */
	for (r = 0; r < ROUNDS; r++)
		for (i = 0; i < types->len; i++)
		{
			g_autoptr(VentureEntity) record = g_object_new(GPOINTER_TO_SIZE(g_ptr_array_index(types, i)), NULL);
			g_autoptr(JsonNode) node = venture_serializable_to_json(VENTURE_SERIALIZABLE(record), FALSE);

			g_assert_nonnull(node);
		}

	for (t = 0; t < BUILDERS; t++)
	{
		g_thread_join(threads[t]);
		built += builders[t].built;
		g_ptr_array_unref(builders[t].results);
	}
	/* One all-NULL row per type per round per thread, plus the seed. */
	g_assert_cmpuint(built, >=, (guint64)BUILDERS * ROUNDS * types->len);
	g_test_message("%" G_GUINT64_FORMAT " records of %u types built on %d threads",
		built, types->len, BUILDERS);
}

/* --- The freeze ----------------------------------------------------------- */

/*
 * Breaks if a frozen type's metadata can still change: setting other
 * column flags or another data class is a g_critical() and leaves the old
 * value; the same value again is not a write and says nothing.
 */
static void
test_frozen_metadata_refuses_writes(void)
{
	g_autoptr(VentureEntityClass) klass = g_type_class_ref(VENTURE_TYPE_COMPANY);
	VentureColumnFlags flags;
	VentureDataClass data_class;

	venture_entity_types_freeze();
	g_assert_true(venture_entity_types_are_frozen());
	g_assert_true(venture_entity_type_is_frozen(VENTURE_TYPE_COMPANY));
	flags = venture_entity_class_get_column_flags(klass, "name");
	data_class = venture_data_class_for_type(VENTURE_TYPE_COMPANY);

	/* The same value: not a write. */
	venture_entity_class_set_column_flags(klass, "name", flags);
	venture_data_class_declare_type(VENTURE_TYPE_COMPANY, data_class);

	g_test_expect_message("Venture", G_LOG_LEVEL_CRITICAL,
		"venture_entity_class_set_column_flags(): VentureCompany is frozen*");
	venture_entity_class_set_column_flags(klass, "name", flags ^ VENTURE_COLUMN_FLAG_INDEXED);
	g_test_assert_expected_messages();
	g_assert_cmpuint(venture_entity_class_get_column_flags(klass, "name"), ==, flags);

	g_test_expect_message("Venture", G_LOG_LEVEL_CRITICAL,
		"venture_entity_class_set_labels(): VentureCompany is frozen*");
	venture_entity_class_set_labels(klass, "Firm", "Firms");
	g_test_assert_expected_messages();

	g_test_expect_message("Venture", G_LOG_LEVEL_CRITICAL,
		"venture_data_class_declare_type(): VentureCompany is frozen*");
	venture_data_class_declare_type(VENTURE_TYPE_COMPANY,
		(VENTURE_DATA_CLASS_TENANT == data_class) ? VENTURE_DATA_CLASS_REFERENCE : VENTURE_DATA_CLASS_TENANT);
	g_test_assert_expected_messages();
	g_assert_cmpint(venture_data_class_for_type(VENTURE_TYPE_COMPANY), ==, data_class);

	/* A thawed type (a test's own hook) takes the write again. */
	venture_entity_type_test_thaw(VENTURE_TYPE_COMPANY);
	venture_entity_class_set_column_flags(klass, "name", flags ^ VENTURE_COLUMN_FLAG_INDEXED);
	g_assert_cmpuint(venture_entity_class_get_column_flags(klass, "name"), !=, flags);
	venture_entity_class_set_column_flags(klass, "name", flags);
	venture_entity_type_ensure_frozen(VENTURE_TYPE_COMPANY);
	g_assert_true(venture_entity_type_is_frozen(VENTURE_TYPE_COMPANY));
}

/* What @type's metadata reads, as one comparable string: its persistent
 * properties in order, every property's column flags, and its names. */
static gchar *
metadata_text(GType type)
{
	g_autoptr(VentureEntityClass) klass = g_type_class_ref(type);
	g_autofree GParamSpec **persistent = NULL;
	g_autofree GParamSpec **all = NULL;
	GString *text = g_string_new(g_type_name(type));
	guint n_persistent;
	guint n_all;
	guint i;

	persistent = venture_entity_class_list_persistent_properties(klass, &n_persistent);
	g_assert_null(persistent[n_persistent]);
	for (i = 0; i < n_persistent; i++)
		g_string_append_printf(text, " %s", persistent[i]->name);
	all = g_object_class_list_properties(G_OBJECT_CLASS(klass), &n_all);
	for (i = 0; i < n_all; i++)
		g_string_append_printf(text, " %s=%u", all[i]->name,
			(guint)venture_entity_class_get_column_flags(klass, all[i]->name));
	g_string_append_printf(text, " unknown=%u",
		(guint)venture_entity_class_get_column_flags(klass, "no-such-property"));
	if (!G_TYPE_IS_ABSTRACT(type))
	{
		g_autoptr(VentureEntity) prototype = g_object_new(type, NULL);

		g_string_append_printf(text, " entity=%s table=%s",
			venture_entity_get_entity_name(prototype),
			venture_entity_get_table_name(prototype));
	}
	return g_string_free(text, FALSE);
}

/*
 * Breaks if a frozen type's snapshot -- what records built and rendered
 * off the main thread read without GLib's type lock (VENTURE #98 step 5,
 * round 2) -- answers anything the lookups it stands in for would not:
 * for every registered type, its persistent properties, every property's
 * column flags and its names read the same from the snapshot as thawed,
 * through the type's own metadata. A thaw drops the snapshot; the next
 * freeze makes it again, and reads a change made while thawed.
 */
static void
test_snapshot_matches_lookups(void)
{
	g_autoptr(VentureEntityClass) company = g_type_class_ref(VENTURE_TYPE_COMPANY);
	g_autofree GType *registered = NULL;
	VentureColumnFlags flags;
	guint n_types;
	guint i;

	venture_entity_types_freeze();
	registered = venture_entity_registry_list_types(venture_entity_registry_get_default(), &n_types);
	g_assert_cmpuint(n_types, >, 100);
	for (i = 0; i < n_types; i++)
	{
		g_autofree gchar *frozen = NULL;
		g_autofree gchar *thawed = NULL;

		g_assert_true(venture_entity_type_test_has_snapshot(registered[i]));
		frozen = metadata_text(registered[i]);
		venture_entity_type_test_thaw(registered[i]);
		g_assert_false(venture_entity_type_test_has_snapshot(registered[i]));
		thawed = metadata_text(registered[i]);
		g_assert_cmpstr(frozen, ==, thawed);
		venture_entity_type_ensure_frozen(registered[i]);
		g_assert_true(venture_entity_type_test_has_snapshot(registered[i]));
	}

	/* A change made while thawed is what the next snapshot reads. */
	flags = venture_entity_class_get_column_flags(company, "name");
	venture_entity_type_test_thaw(VENTURE_TYPE_COMPANY);
	venture_entity_class_set_column_flags(company, "name", flags ^ VENTURE_COLUMN_FLAG_INDEXED);
	venture_entity_type_ensure_frozen(VENTURE_TYPE_COMPANY);
	g_assert_true(venture_entity_type_test_has_snapshot(VENTURE_TYPE_COMPANY));
	g_assert_cmpuint(venture_entity_class_get_column_flags(company, "name"), ==,
		flags ^ VENTURE_COLUMN_FLAG_INDEXED);
	venture_entity_type_test_thaw(VENTURE_TYPE_COMPANY);
	venture_entity_class_set_column_flags(company, "name", flags);
	venture_entity_type_ensure_frozen(VENTURE_TYPE_COMPANY);
	g_assert_cmpuint(venture_entity_class_get_column_flags(company, "name"), ==, flags);
}

/*
 * Breaks if a record type ever runs code on notify: construction on a
 * connection's thread raises notifications, which must run nothing there.
 * No class may override notify or dispatch_properties_changed. (GLib has
 * no public way to list emission hooks; there are none in src/ or plugins/
 * at 71b44a91, and the freeze checks the class side on every type.)
 */
static void
check_tree(GType type, GObjectClass *base, guint *checked)
{
	g_autofree GType *children = NULL;
	GObjectClass *klass = g_type_class_ref(type);
	guint n;
	guint i;

	if (klass->notify != base->notify || klass->dispatch_properties_changed != base->dispatch_properties_changed)
		g_error("%s overrides notify or dispatch_properties_changed", g_type_name(type));
	(*checked)++;
	g_type_class_unref(klass);
	children = g_type_children(type, &n);
	for (i = 0; i < n; i++)
		check_tree(children[i], base, checked);
}

static void
test_no_notify_overrides(void)
{
	GObjectClass *base = g_type_class_ref(G_TYPE_OBJECT);
	guint checked = 0;

	(void)venture_entity_registry_get_default();
	check_tree(VENTURE_TYPE_ENTITY, base, &checked);
	g_type_class_unref(base);
	g_assert_cmpuint(checked, >, 100);
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/record-threads/no-notify-overrides", test_no_notify_overrides);
	g_test_add_func("/record-threads/every-type-on-four-threads", test_every_type_on_four_threads);
	g_test_add_func("/record-threads/frozen-metadata-refuses-writes", test_frozen_metadata_refuses_writes);
	g_test_add_func("/record-threads/snapshot-matches-lookups", test_snapshot_matches_lookups);
	return g_test_run();
}
