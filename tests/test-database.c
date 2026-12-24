/*
 * test-database.c - Storage, querying and persistence
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Every test runs against a private in-memory SQLite database, so the suite
 * needs no external service and cannot leave state behind between cases.
 * Set VENTURE_TEST_DB to a postgres:// URI to run the same tests against
 * PostgreSQL instead.
 */

#include <venture.h>
#include <string.h>
#include "db/venture-database-test-private.h"
#include "core/venture-fiber-private.h"
#include <glib/gstdio.h>

typedef struct
{
	VentureDatabase		*database;
	VentureEntityRegistry	*registry;
	gint64			 organization_id;
} Fixture;

static void
fixture_set_up(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(VentureEntity) organization = NULL;
	const gchar *uri;

	uri = g_getenv("VENTURE_TEST_DB");

	fixture->database = venture_database_new(
		(NULL != uri) ? uri : "sqlite://:memory:", &error);
	g_assert_no_error(error);
	g_assert_nonnull(fixture->database);

	/*
	 * Every test starts from an empty database.
	 *
	 * With the default sqlite://:memory: that is free -- each connection
	 * is its own database. An external VENTURE_TEST_DB is one shared
	 * database for the whole run, so without this the tests interfere:
	 * several of them create a venture with the slug "books", the column
	 * is UNIQUE, and the second one to run fails a save for reasons that
	 * have nothing to do with what it is testing. The suite passed on
	 * SQLite and died on PostgreSQL at the ninth test.
	 */
	if (NULL != uri)
	{
		{
			g_autoptr(VentureDatabaseTurn) writer_turn = venture_database_lock_scope(fixture->database);
			g_assert_nonnull(writer_turn);
			g_assert_true(orm_connection_execute(
				venture_database_get_connection(fixture->database),
				"DROP SCHEMA public CASCADE; CREATE SCHEMA public;",
				&error));
		}
		g_assert_no_error(error);
	}

	fixture->registry = venture_entity_registry_get_default();

	g_assert_true(venture_database_migrate(fixture->database,
	                                       fixture->registry, &error));
	g_assert_no_error(error);

	query = venture_query_new(VENTURE_TYPE_ORGANIZATION);
	organization = venture_database_find_one(fixture->database, query, NULL);
	g_assert_nonnull(organization);
	fixture->organization_id = venture_entity_get_id(organization);
}

static void
fixture_tear_down(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_clear_object(&fixture->database);
}

/* --- Migration ----------------------------------------------------------- */

static void
test_database_migrate_creates_tables(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(GHashTable) columns = NULL;
	g_autoptr(GError) error = NULL;

	{
		g_autoptr(VentureDatabaseTurn) writer_turn = venture_database_lock_scope(fixture->database);
		g_assert_nonnull(writer_turn);
		columns = venture_schema_get_existing_columns(
			venture_database_get_connection(fixture->database), "sales", &error);
	}

	g_assert_no_error(error);
	g_assert_nonnull(columns);

	g_assert_true(g_hash_table_contains(columns, "id"));
	g_assert_true(g_hash_table_contains(columns, "uuid"));
	g_assert_true(g_hash_table_contains(columns, "occurred_at"));

	/* Money expands to three columns so the database can total it. */
	g_assert_true(g_hash_table_contains(columns, "gross_amount"));
	g_assert_true(g_hash_table_contains(columns, "gross_currency"));
	g_assert_true(g_hash_table_contains(columns, "gross_exponent"));
}

static void
test_database_migrate_is_idempotent(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureQuery) query = NULL;
	gint64 before;
	gint64 after;

	query = venture_query_new(VENTURE_TYPE_ACCOUNT);
	before = venture_database_count(fixture->database, query, NULL);

	/* Running again must not duplicate the seeded rows. */
	g_assert_true(venture_database_migrate(fixture->database,
	                                       fixture->registry, &error));
	g_assert_no_error(error);

	after = venture_database_count(fixture->database, query, NULL);
	g_assert_cmpint(before, ==, after);
}

static void
test_database_seeds_chart_of_accounts(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(VentureEntity) sales = NULL;
	VentureAccountKind kind;

	query = venture_query_new(VENTURE_TYPE_ACCOUNT);
	g_assert_true(venture_query_add_filter_string(query, "code",
		VENTURE_FILTER_OP_EQ, "4000", NULL));

	sales = venture_database_find_one(fixture->database, query, NULL);

	g_assert_nonnull(sales);
	g_object_get(sales, "kind", &kind, NULL);
	g_assert_cmpint(kind, ==, VENTURE_ACCOUNT_KIND_INCOME);
}

static void
test_database_seeds_tax_categories_conservatively(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(VentureEntity) travel = NULL;
	VentureDeductibility deductibility;

	query = venture_query_new(VENTURE_TYPE_TAX_CATEGORY);
	g_assert_true(venture_query_add_filter_string(query, "code",
		VENTURE_FILTER_OP_EQ, "TRAVEL", NULL));

	travel = venture_database_find_one(fixture->database, query, NULL);
	g_assert_nonnull(travel);

	/* The contentious categories default to review, not to a confident
	 * deduction the operator never actually confirmed. */
	g_object_get(travel, "deductibility", &deductibility, NULL);
	g_assert_cmpint(deductibility, ==, VENTURE_DEDUCTIBILITY_REVIEW);
}

/* --- Round trip ---------------------------------------------------------- */

static VentureVenture *
create_venture(
	Fixture		*fixture,
	const gchar	*name
){
	VentureVenture *venture;
	g_autoptr(GError) error = NULL;

	venture = venture_venture_new();
	g_object_set(venture,
	             "name", name,
	             "slug", name,
	             "venture-type", "books",
	             "status", VENTURE_VENTURE_STATUS_ACTIVE,
	             NULL);
	venture_entity_set_organization_id(VENTURE_ENTITY(venture),
	                                   fixture->organization_id);

	g_assert_true(venture_database_save(fixture->database,
	                                    VENTURE_ENTITY(venture), NULL, &error));
	g_assert_no_error(error);

	return venture;
}

/*
 * Creates a real organisation and returns its id. organization-id is a
 * declared reference like any other, so the save path refuses a fabricated
 * one -- a test that wants a second entity has to actually make one.
 */
static gint64
create_organization(
	VentureDatabase	 *database,
	const gchar	 *name,
	const gchar	 *slug
){
	g_autoptr(VentureOrganization) organization = NULL;

	organization = venture_organization_new();
	g_object_set(organization, "name", name, "slug", slug,
	             "kind", VENTURE_ORGANIZATION_KIND_SOLE_PROPRIETOR,
	             "active", TRUE, NULL);
	g_assert_true(venture_database_save(database,
	                                    VENTURE_ENTITY(organization), NULL,
	                                    NULL));

	return venture_entity_get_id(VENTURE_ENTITY(organization));
}

static void
test_database_save_and_get(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureVenture) original = NULL;
	g_autoptr(VentureEntity) loaded = NULL;
	g_autofree gchar *name = NULL;
	VentureVentureStatus status;

	original = create_venture(fixture, "etsy-shop");

	g_assert_true(venture_entity_is_persisted(VENTURE_ENTITY(original)));
	g_assert_cmpint(venture_entity_get_id(VENTURE_ENTITY(original)), >, 0);

	loaded = venture_database_get(fixture->database, VENTURE_TYPE_VENTURE,
	                              venture_entity_get_id(VENTURE_ENTITY(original)),
	                              NULL);

	g_assert_nonnull(loaded);
	g_object_get(loaded, "name", &name, "status", &status, NULL);
	g_assert_cmpstr(name, ==, "etsy-shop");
	g_assert_cmpint(status, ==, VENTURE_VENTURE_STATUS_ACTIVE);
}

/*
 * A stored conversation is replayed to the model when its thread resumes, so
 * the transcript must come back exactly as written and in the order it was
 * said. If the role enum did not survive the round trip, a resumed thread
 * would replay the assistant's words as the user's -- which does not crash
 * anything, it just quietly makes every resumed conversation nonsense.
 */
static void
test_database_chat_round_trip(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureChatThread) thread = NULL;
	g_autoptr(GPtrArray) messages = NULL;
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GError) error = NULL;
	static const struct
	{
		VentureChatRole	 role;
		const gchar	*body;
	} lines[] = {
		{ VENTURE_CHAT_ROLE_USER,      "how were sales in march" },
		{ VENTURE_CHAT_ROLE_ASSISTANT, "March grossed $1,240."   },
		{ VENTURE_CHAT_ROLE_USER,      "and the fees on that"    }
	};
	gsize i;

	/* A real account to own the thread: user-id is a declared reference,
	 * and the save path refuses a fabricated one. */
	{
		g_autoptr(VentureUser) user = NULL;

		user = venture_user_new();
		g_object_set(user, "username", "asker",
		             "role", VENTURE_USER_ROLE_VIEWER, "active", TRUE, NULL);
		venture_entity_set_organization_id(VENTURE_ENTITY(user),
		                                   fixture->organization_id);
		g_assert_true(venture_database_save(fixture->database,
		                                    VENTURE_ENTITY(user), NULL, NULL));

		thread = venture_chat_thread_new();
		g_object_set(thread, "title", "march numbers",
		             "user-id", venture_entity_get_id(VENTURE_ENTITY(user)),
		             NULL);
	}

	venture_entity_set_organization_id(VENTURE_ENTITY(thread),
	                                   fixture->organization_id);
	g_assert_true(venture_database_save(fixture->database,
	                                    VENTURE_ENTITY(thread), NULL, &error));
	g_assert_no_error(error);

	for (i = 0; i < G_N_ELEMENTS(lines); i++)
	{
		g_autoptr(VentureChatMessage) message = NULL;

		message = venture_chat_message_new();
		g_object_set(message,
		             "thread-id",
		             venture_entity_get_id(VENTURE_ENTITY(thread)),
		             "role", lines[i].role,
		             "body", lines[i].body,
		             NULL);
		venture_entity_set_organization_id(VENTURE_ENTITY(message),
		                                   fixture->organization_id);
		g_assert_true(venture_database_save(fixture->database,
		                                    VENTURE_ENTITY(message), NULL,
		                                    &error));
		g_assert_no_error(error);
	}

	query = venture_query_new(VENTURE_TYPE_CHAT_MESSAGE);
	g_assert_true(venture_query_add_filter_int(query, "thread-id",
		VENTURE_FILTER_OP_EQ,
		venture_entity_get_id(VENTURE_ENTITY(thread)), NULL));
	venture_query_add_order(query, "id", VENTURE_SORT_ASCENDING, NULL);

	messages = venture_database_find(fixture->database, query, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(messages->len, ==, G_N_ELEMENTS(lines));

	for (i = 0; i < messages->len; i++)
	{
		g_autofree gchar *body = NULL;
		VentureChatRole role;

		g_object_get(g_ptr_array_index(messages, i),
		             "role", &role, "body", &body, NULL);
		g_assert_cmpint(role, ==, lines[i].role);
		g_assert_cmpstr(body, ==, lines[i].body);
	}
}

/*
 * 2.5 x $19.99 is $49.975, which does not exist. The line amount must be
 * $49.98 by one half-to-even rounding of the exact rational -- not $49.97
 * from a truncated double, and not a stored third copy of the number that
 * could disagree with quantity and unit price later.
 */
static void
test_database_invoice_line_amount(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureInvoiceLine) line = NULL;
	g_autoptr(VentureMoney) unit_price = NULL;
	g_autoptr(VentureMoney) amount = NULL;
	g_autoptr(GError) error = NULL;

	line = venture_invoice_line_new();
	unit_price = venture_money_new(1999, "USD", 2);
	g_object_set(line, "description", "editing, hourly",
	             "quantity", 2.5,
	             "unit-price", unit_price, NULL);

	amount = venture_invoice_line_get_amount(line, &error);

	g_assert_no_error(error);
	g_assert_nonnull(amount);
	g_assert_cmpint(venture_money_get_amount(amount), ==, 4998);

	/* A whole quantity stays exact. */
	g_object_set(line, "quantity", 3.0, NULL);
	g_clear_pointer(&amount, venture_money_free);
	amount = venture_invoice_line_get_amount(line, NULL);
	g_assert_cmpint(venture_money_get_amount(amount), ==, 5997);

	/* No unit price is an error, not a zero: a zero would total as if
	 * the line were free, which is a claim, not an absence. */
	g_object_set(line, "unit-price", NULL, NULL);
	g_clear_pointer(&amount, venture_money_free);
	amount = venture_invoice_line_get_amount(line, &error);
	g_assert_null(amount);
	g_assert_nonnull(error);
}

static void
test_database_money_round_trip(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureVenture) venture = NULL;
	g_autoptr(VentureSale) sale = NULL;
	g_autoptr(VentureEntity) loaded = NULL;
	g_autoptr(VentureMoney) gross = NULL;
	g_autoptr(VentureMoney) loaded_gross = NULL;
	g_autoptr(GError) error = NULL;

	venture = create_venture(fixture, "books");

	sale = venture_sale_new();
	gross = venture_money_new(2599, "EUR", 2);
	g_object_set(sale,
	             "venture-id", venture_entity_get_id(VENTURE_ENTITY(venture)),
	             "gross", gross,
	             NULL);
	venture_entity_set_organization_id(VENTURE_ENTITY(sale),
	                                   fixture->organization_id);

	g_assert_true(venture_database_save(fixture->database,
	                                    VENTURE_ENTITY(sale), NULL, &error));
	g_assert_no_error(error);

	loaded = venture_database_get(fixture->database, VENTURE_TYPE_SALE,
	                              venture_entity_get_id(VENTURE_ENTITY(sale)),
	                              NULL);
	g_object_get(loaded, "gross", &loaded_gross, NULL);

	/* The exact amount, the currency and the exponent all survive. */
	g_assert_nonnull(loaded_gross);
	g_assert_cmpint(venture_money_get_amount(loaded_gross), ==, 2599);
	g_assert_cmpstr(venture_money_get_currency(loaded_gross), ==, "EUR");
	g_assert_true(venture_money_equal(gross, loaded_gross));
}

static void
test_database_null_money_stays_null(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureVenture) venture = NULL;
	g_autoptr(VentureSale) sale = NULL;
	g_autoptr(VentureEntity) loaded = NULL;
	g_autoptr(VentureMoney) fees = NULL;

	venture = create_venture(fixture, "books");

	sale = venture_sale_new();
	g_object_set(sale, "venture-id",
	             venture_entity_get_id(VENTURE_ENTITY(venture)), NULL);
	g_assert_true(venture_database_save(fixture->database,
	                                    VENTURE_ENTITY(sale), NULL, NULL));

	loaded = venture_database_get(fixture->database, VENTURE_TYPE_SALE,
	                              venture_entity_get_id(VENTURE_ENTITY(sale)),
	                              NULL);
	g_object_get(loaded, "fees", &fees, NULL);

	/* An unset amount must stay unset rather than becoming zero, so
	 * "no fee recorded" is distinguishable from "the fee was nothing". */
	g_assert_null(fees);
}

static void
test_database_timestamp_round_trip(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureVenture) venture = NULL;
	g_autoptr(VentureEntity) loaded = NULL;
	g_autoptr(GDateTime) started = NULL;
	g_autoptr(GDateTime) loaded_started = NULL;

	venture = create_venture(fixture, "books");
	started = g_date_time_new_utc(2026, 3, 14, 9, 26, 53.0);
	g_object_set(venture, "started-at", started, NULL);

	g_assert_true(venture_database_save(fixture->database,
	                                    VENTURE_ENTITY(venture), NULL, NULL));

	loaded = venture_database_get(fixture->database, VENTURE_TYPE_VENTURE,
	                              venture_entity_get_id(VENTURE_ENTITY(venture)),
	                              NULL);
	g_object_get(loaded, "started-at", &loaded_started, NULL);

	g_assert_nonnull(loaded_started);
	g_assert_cmpint(g_date_time_get_year(loaded_started), ==, 2026);
	g_assert_cmpint(g_date_time_get_month(loaded_started), ==, 3);
	g_assert_cmpint(g_date_time_get_day_of_month(loaded_started), ==, 14);
	g_assert_cmpint(g_date_time_get_hour(loaded_started), ==, 9);
}

static void
test_database_get_by_uuid(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureVenture) venture = NULL;
	g_autoptr(VentureEntity) loaded = NULL;

	venture = create_venture(fixture, "books");

	loaded = venture_database_get_by_uuid(fixture->database,
		VENTURE_TYPE_VENTURE,
		venture_entity_get_uuid(VENTURE_ENTITY(venture)), NULL);

	g_assert_nonnull(loaded);
	g_assert_cmpint(venture_entity_get_id(loaded), ==,
	                venture_entity_get_id(VENTURE_ENTITY(venture)));
}

/* --- Concurrency --------------------------------------------------------- */

static void
test_database_optimistic_concurrency(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureVenture) venture = NULL;
	g_autoptr(VentureEntity) first_window = NULL;
	g_autoptr(VentureEntity) second_window = NULL;
	g_autoptr(GError) error = NULL;

	venture = create_venture(fixture, "books");

	/* Two independent loads of the same row, as two browser tabs or a
	 * person and an automation would produce. */
	first_window = venture_database_get(fixture->database, VENTURE_TYPE_VENTURE,
		venture_entity_get_id(VENTURE_ENTITY(venture)), NULL);
	second_window = venture_database_get(fixture->database, VENTURE_TYPE_VENTURE,
		venture_entity_get_id(VENTURE_ENTITY(venture)), NULL);

	g_object_set(first_window, "name", "renamed-by-first", NULL);
	g_assert_true(venture_database_save(fixture->database, first_window,
	                                    NULL, &error));
	g_assert_no_error(error);

	/* The second write carries a version that is no longer current and
	 * must be refused rather than silently overwriting the first. */
	g_object_set(second_window, "name", "renamed-by-second", NULL);
	g_assert_false(venture_database_save(fixture->database, second_window,
	                                     NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT);
}

static void
test_database_save_without_changes_is_noop(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureVenture) venture = NULL;
	gint64 version_before;

	venture = create_venture(fixture, "books");
	version_before = venture_entity_get_version(VENTURE_ENTITY(venture));

	g_assert_true(venture_database_save(fixture->database,
	                                    VENTURE_ENTITY(venture), NULL, NULL));

	/* Saving an unchanged record must not bump the version, or two tabs
	 * merely viewing a record would start conflicting with each other. */
	g_assert_cmpint(venture_entity_get_version(VENTURE_ENTITY(venture)),
	                ==, version_before);
}

static void
test_database_validation_blocks_save(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureAccount) account = NULL;
	g_autoptr(GError) error = NULL;

	account = venture_account_new();

	/* Required fields are checked before anything is written. */
	g_assert_false(venture_database_save(fixture->database,
	                                     VENTURE_ENTITY(account), NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
	g_assert_false(venture_entity_is_persisted(VENTURE_ENTITY(account)));
}

static void
test_database_refuses_dangling_reference(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureExpense) expense = NULL;
	g_autoptr(GError) error = NULL;

	expense = venture_expense_new();
	g_object_set(expense, "description", "Cover art",
	             "venture-id", (gint64)99999, NULL);
	venture_entity_set_organization_id(VENTURE_ENTITY(expense),
	                                   fixture->organization_id);

	/* The field table declares venture-id a reference, and the save path
	 * enforces it. Without this, the dangling row saves fine and turns up
	 * later as a report quietly missing an expense -- which looks like a
	 * data problem and is actually this bug. */
	g_assert_false(venture_database_save(fixture->database,
	                                     VENTURE_ENTITY(expense), NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
	g_assert_nonnull(g_strstr_len(error->message, -1, "venture"));
	g_assert_false(venture_entity_is_persisted(VENTURE_ENTITY(expense)));
}

static void
test_database_refuses_reference_to_deleted_row(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureVenture) venture = NULL;
	g_autoptr(VentureExpense) expense = NULL;
	g_autoptr(GError) error = NULL;

	venture = create_venture(fixture, "closed-shop");
	g_assert_true(venture_database_delete(fixture->database,
	                                      VENTURE_ENTITY(venture), NULL, NULL));

	expense = venture_expense_new();
	g_object_set(expense, "description", "Late invoice",
	             "venture-id",
	             venture_entity_get_id(VENTURE_ENTITY(venture)), NULL);
	venture_entity_set_organization_id(VENTURE_ENTITY(expense),
	                                   fixture->organization_id);

	/* A soft-deleted row is recoverable, but new records must not file
	 * themselves against it: restore the venture first, or the restore
	 * button becomes the only thing keeping the books coherent. */
	g_assert_false(venture_database_save(fixture->database,
	                                     VENTURE_ENTITY(expense), NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
	g_assert_nonnull(g_strstr_len(error->message, -1, "deleted"));
}

static void
test_database_keeps_old_reference_editable(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureVenture) venture = NULL;
	g_autoptr(VentureExpense) expense = NULL;
	g_autoptr(GError) error = NULL;

	venture = create_venture(fixture, "was-open");

	expense = venture_expense_new();
	g_object_set(expense, "description", "Cover art",
	             "venture-id",
	             venture_entity_get_id(VENTURE_ENTITY(venture)), NULL);
	venture_entity_set_organization_id(VENTURE_ENTITY(expense),
	                                   fixture->organization_id);
	g_assert_true(venture_database_save(fixture->database,
	                                    VENTURE_ENTITY(expense), NULL, NULL));

	g_assert_true(venture_database_delete(fixture->database,
	                                      VENTURE_ENTITY(venture), NULL, NULL));

	/* Only a reference being written is checked. The venture this expense
	 * has always pointed at is gone, and correcting the description must
	 * still work -- refusing every edit until the reference is fixed
	 * would brick historical records. */
	g_object_set(expense, "description", "Cover art, final invoice", NULL);
	g_assert_true(venture_database_save(fixture->database,
	                                    VENTURE_ENTITY(expense), NULL, &error));
	g_assert_no_error(error);
}

/* --- Querying ------------------------------------------------------------ */

static void
test_database_query_filters(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GPtrArray) results = NULL;
	g_autoptr(VentureVenture) active = NULL;
	g_autoptr(VentureVenture) paused = NULL;

	active = create_venture(fixture, "active-one");
	paused = create_venture(fixture, "paused-one");
	g_object_set(paused, "status", VENTURE_VENTURE_STATUS_PAUSED, NULL);
	g_assert_true(venture_database_save(fixture->database,
	                                    VENTURE_ENTITY(paused), NULL, NULL));

	query = venture_query_new(VENTURE_TYPE_VENTURE);
	g_assert_true(venture_query_add_filter_string(query, "status",
		VENTURE_FILTER_OP_EQ, "active", NULL));

	results = venture_database_find(fixture->database, query, NULL);

	g_assert_nonnull(results);
	g_assert_cmpuint(results->len, ==, 1);
}

/*
 * venture_database_find() hands back the batch it built, including
 * the empty one.
 *
 * VENTURE #359: db_build_records allocates that GPtrArray on the
 * worker, statement_send stores it, and fetch steals it for the
 * caller. tests/test-telephony.c read ->len on two empty results
 * (a hosted image after the MMS receive, a text message after a
 * consent refusal) and dropped the pointer. LeakSanitizer then
 * reported 64 bytes in two direct shells from those drops. The library
 * path is a successful transfer, not a cancel and not orm-glib.
 * Returning NULL for a zero-length batch would break every caller
 * that dereferences ->len, which those tests do. This case holds
 * the empty array in g_autoptr so the transferred shell is freed.
 */
static void
test_database_empty_find_returns_an_owned_array(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GPtrArray) rows = NULL;
	g_autoptr(GError) error = NULL;

	(void)user_data;

	query = venture_query_new(VENTURE_TYPE_TICKET);
	rows = venture_database_find(fixture->database, query, &error);
	g_assert_no_error(error);
	g_assert_nonnull(rows);
	g_assert_cmpuint(rows->len, ==, 0);
}

/*
 * An empty string filter means "blank", and blank is two things.
 *
 * A text column that was never written is NULL; one that was written and
 * then cleared is the empty string. Nothing about a ticket's assignee
 * makes those different to a person -- both mean nobody has it -- but
 * `assignee=` used to match only the second, so a dashboard card
 * counting unassigned work read zero while the list beside it showed
 * two of them. Which of the two a row holds depends on whether the
 * field was ever filled in and then emptied, which is not something
 * anybody writing a filter knows.
 *
 * If this regresses, every "unassigned" view silently under-counts, and
 * by an amount that depends on how each row happened to be created.
 */
static void
test_database_empty_filter_matches_null_and_blank(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureTicket) never = NULL;
	g_autoptr(VentureTicket) cleared = NULL;
	g_autoptr(VentureTicket) taken = NULL;
	g_autoptr(VentureQuery) blank = NULL;
	g_autoptr(VentureQuery) named = NULL;
	g_autoptr(GPtrArray) results = NULL;

	(void)user_data;

	/* Never given an assignee at all: the column is NULL. */
	never = venture_ticket_new();
	g_object_set(never, "title", "Nobody ever had it", NULL);
	venture_entity_set_organization_id(VENTURE_ENTITY(never),
		fixture->organization_id);
	g_assert_true(venture_database_save(fixture->database,
	                                    VENTURE_ENTITY(never), NULL, NULL));

	/* Given one and then cleared: the column is the empty string. */
	cleared = venture_ticket_new();
	g_object_set(cleared, "title", "Handed back", "assignee", "bob", NULL);
	venture_entity_set_organization_id(VENTURE_ENTITY(cleared),
		fixture->organization_id);
	g_assert_true(venture_database_save(fixture->database,
	                                    VENTURE_ENTITY(cleared), NULL, NULL));
	g_object_set(cleared, "assignee", "", NULL);
	g_assert_true(venture_database_save(fixture->database,
	                                    VENTURE_ENTITY(cleared), NULL, NULL));

	taken = venture_ticket_new();
	g_object_set(taken, "title", "Carol has it", "assignee", "carol", NULL);
	venture_entity_set_organization_id(VENTURE_ENTITY(taken),
		fixture->organization_id);
	g_assert_true(venture_database_save(fixture->database,
	                                    VENTURE_ENTITY(taken), NULL, NULL));

	/* Both blank ones, and only those. */
	blank = venture_query_new(VENTURE_TYPE_TICKET);
	g_assert_true(venture_query_add_filter_string(blank, "assignee",
		VENTURE_FILTER_OP_EQ, "", NULL));
	results = venture_database_find(fixture->database, blank, NULL);
	g_assert_nonnull(results);
	g_assert_cmpuint(results->len, ==, 2);
	g_assert_cmpint(venture_database_count(fixture->database, blank, NULL),
	                ==, 2);

	/* And the negation is the other one, not the other two. */
	named = venture_query_new(VENTURE_TYPE_TICKET);
	g_assert_true(venture_query_add_filter_string(named, "assignee",
		VENTURE_FILTER_OP_NE, "", NULL));
	g_clear_pointer(&results, g_ptr_array_unref);
	results = venture_database_find(fixture->database, named, NULL);
	g_assert_cmpuint(results->len, ==, 1);

	{
		g_autofree gchar *title = NULL;

		g_object_get(g_ptr_array_index(results, 0), "title", &title, NULL);
		g_assert_cmpstr(title, ==, "Carol has it");
	}
}

/*
 * Counting by an enum column.
 *
 * Enum columns store their nick, not their ordinal, so "how many tickets are
 * todo" is a comparison against the text 'todo'. Asking whether that text
 * equals the number 1 is a valid query that can never match: no error, no
 * crash, just zero rows for ever.
 *
 * That is what the dashboard's open-ticket figures did. Five counters, all
 * confidently zero on every install, which reads exactly like a quiet week
 * rather than like a bug -- it was reported as "is this only counting
 * customer tickets?", which is how long it survives.
 *
 * If this regresses, the count comes back zero while the board beside it
 * still lists the tickets.
 */
static void
test_database_counts_by_enum_column(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	static const VentureTicketStatus statuses[] = {
		VENTURE_TICKET_STATUS_TODO,
		VENTURE_TICKET_STATUS_TODO,
		VENTURE_TICKET_STATUS_IN_PROGRESS,
		VENTURE_TICKET_STATUS_DONE
	};
	g_autoptr(VentureQuery) by_nick = NULL;
	g_autoptr(VentureQuery) by_ordinal = NULL;
	gsize i;

	for (i = 0; i < G_N_ELEMENTS(statuses); i++)
	{
		g_autoptr(VentureTicket) ticket = NULL;
		g_autofree gchar *title = NULL;
		g_autoptr(GError) error = NULL;

		title = g_strdup_printf("ticket %" G_GSIZE_FORMAT, i);

		ticket = venture_ticket_new();
		g_object_set(ticket, "title", title, "status", statuses[i], NULL);
		venture_entity_set_organization_id(VENTURE_ENTITY(ticket),
		                                   fixture->organization_id);

		g_assert_true(venture_database_save(fixture->database,
		                                    VENTURE_ENTITY(ticket), NULL,
		                                    &error));
		g_assert_no_error(error);
	}

	/* The spelling the board uses, and the one that always worked. */
	by_nick = venture_query_new(VENTURE_TYPE_TICKET);
	g_assert_true(venture_query_add_filter_string(by_nick, "status",
		VENTURE_FILTER_OP_EQ, "todo", NULL));
	g_assert_cmpint(venture_database_count(fixture->database, by_nick, NULL),
	                ==, 2);

	/*
	 * And the spelling the dashboard used. It reads as obviously correct,
	 * which is the whole problem, so the query layer translates the
	 * ordinal to its nick rather than printing it as a number.
	 */
	by_ordinal = venture_query_new(VENTURE_TYPE_TICKET);
	g_assert_true(venture_query_add_filter_int(by_ordinal, "status",
		VENTURE_FILTER_OP_EQ, (gint64)VENTURE_TICKET_STATUS_TODO, NULL));
	g_assert_cmpint(venture_database_count(fixture->database, by_ordinal,
	                                       NULL), ==, 2);
}

/*
 * An ordinal outside the enum is a real mistake, so it says so rather than
 * quietly filtering on a number that matches nothing. This is the one case
 * the translation above must not paper over.
 */
static void
test_database_rejects_an_ordinal_outside_the_enum(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GError) error = NULL;

	query = venture_query_new(VENTURE_TYPE_TICKET);

	g_assert_false(venture_query_add_filter_int(query, "status",
		VENTURE_FILTER_OP_EQ, 9999, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT);
}

/*
 * The translation is for enum columns only: an id is a number and must stay
 * one. Getting this backwards would break every reference filter in the
 * product at once.
 */
static void
test_database_integer_columns_stay_numeric(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureVenture) venture = NULL;
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(VentureTicket) ticket = NULL;
	g_autoptr(GError) error = NULL;

	venture = create_venture(fixture, "filter-by-id");

	ticket = venture_ticket_new();
	g_object_set(ticket,
	             "title", "attached",
	             "venture-id", venture_entity_get_id(VENTURE_ENTITY(venture)),
	             NULL);
	venture_entity_set_organization_id(VENTURE_ENTITY(ticket),
	                                   fixture->organization_id);
	g_assert_true(venture_database_save(fixture->database,
	                                    VENTURE_ENTITY(ticket), NULL, &error));
	g_assert_no_error(error);

	query = venture_query_new(VENTURE_TYPE_TICKET);
	g_assert_true(venture_query_add_filter_int(query, "venture-id",
		VENTURE_FILTER_OP_EQ,
		venture_entity_get_id(VENTURE_ENTITY(venture)), NULL));
	g_assert_cmpint(venture_database_count(fixture->database, query, NULL),
	                ==, 1);
}

static void
test_database_query_rejects_unknown_field(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GError) error = NULL;

	query = venture_query_new(VENTURE_TYPE_VENTURE);

	/*
	 * The gate that makes injection structurally impossible: a field name
	 * that is not a real property is rejected here, so no caller-supplied
	 * string can ever reach the statement as text.
	 */
	g_assert_false(venture_query_add_filter_string(query,
		"name\"; DROP TABLE ventures; --", VENTURE_FILTER_OP_EQ, "x",
		&error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT);
}

static void
test_database_query_value_is_never_interpolated(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GPtrArray) results = NULL;
	g_autoptr(VentureVenture) venture = NULL;
	g_autoptr(GError) error = NULL;

	venture = create_venture(fixture, "books");

	query = venture_query_new(VENTURE_TYPE_VENTURE);
	g_assert_true(venture_query_add_filter_string(query, "name",
		VENTURE_FILTER_OP_EQ, "'; DROP TABLE ventures; --", NULL));

	/* A hostile value is bound as a parameter, so it simply matches
	 * nothing and the table is still there afterwards. */
	results = venture_database_find(fixture->database, query, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(results->len, ==, 0);

	{
		g_autoptr(VentureQuery) verify = NULL;

		verify = venture_query_new(VENTURE_TYPE_VENTURE);
		g_assert_cmpint(venture_database_count(fixture->database, verify,
		                                       NULL), ==, 1);
	}
}

static void
test_database_query_in_operator(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GPtrArray) results = NULL;
	g_autoptr(GPtrArray) values = NULL;
	g_autoptr(VentureVenture) a = NULL;
	g_autoptr(VentureVenture) b = NULL;
	g_autoptr(VentureVenture) c = NULL;

	a = create_venture(fixture, "alpha");
	b = create_venture(fixture, "beta");
	c = create_venture(fixture, "gamma");

	values = g_ptr_array_new();
	g_ptr_array_add(values, (gpointer)"alpha");
	g_ptr_array_add(values, (gpointer)"gamma");

	query = venture_query_new(VENTURE_TYPE_VENTURE);
	g_assert_true(venture_query_add_filter(query, "name",
		VENTURE_FILTER_OP_IN, values, NULL));

	results = venture_database_find(fixture->database, query, NULL);
	g_assert_cmpuint(results->len, ==, 2);
}

static void
test_database_query_search(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GPtrArray) results = NULL;
	g_autoptr(VentureContact) contact = NULL;

	contact = venture_contact_new();
	g_object_set(contact, "name", "Ada Lovelace",
	             "role", "Analyst", NULL);
	venture_entity_set_organization_id(VENTURE_ENTITY(contact),
	                                   fixture->organization_id);
	g_assert_true(venture_database_save(fixture->database,
	                                    VENTURE_ENTITY(contact), NULL, NULL));

	query = venture_query_new(VENTURE_TYPE_CONTACT);
	venture_query_set_search(query, "lovelace");

	/* Search spans every searchable field and ignores case. */
	results = venture_database_find(fixture->database, query, NULL);
	g_assert_cmpuint(results->len, ==, 1);
}

/*
 * Saves a contact called @name, with no other searchable text, so a search
 * can only match through the name.
 */
static void
create_search_contact(
	Fixture		*fixture,
	const gchar	*name
){
	g_autoptr(VentureContact) contact = NULL;
	g_autoptr(GError) error = NULL;

	contact = venture_contact_new();
	g_object_set(contact, "name", name, NULL);
	venture_entity_set_organization_id(VENTURE_ENTITY(contact),
	                                   fixture->organization_id);
	g_assert_true(venture_database_save(fixture->database,
	                                    VENTURE_ENTITY(contact), NULL, &error));
	g_assert_no_error(error);
}

/*
 * Runs a search over the seeded contacts and checks it finds exactly the
 * one named @expected.
 */
static void
assert_search_finds_only(
	Fixture		*fixture,
	const gchar	*text,
	const gchar	*expected
){
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GPtrArray) results = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *name = NULL;

	query = venture_query_new(VENTURE_TYPE_CONTACT);
	venture_query_set_search(query, text);

	results = venture_database_find(fixture->database, query, &error);
	g_assert_no_error(error);
	g_assert_nonnull(results);
	g_assert_cmpuint(results->len, ==, 1);

	g_object_get(g_ptr_array_index(results, 0), "name", &name, NULL);
	g_assert_cmpstr(name, ==, expected);
}

static void
seed_search_contacts(Fixture *fixture)
{
	create_search_contact(fixture, "50% off");
	create_search_contact(fixture, "500 units");
	create_search_contact(fixture, "a_b");
	create_search_contact(fixture, "axb");
	create_search_contact(fixture, "back\\slash");
	create_search_contact(fixture, "back");
}

/* A percent sign is the character, not "anything": "50%" is not "500 units". */
static void
test_database_query_search_escapes_percent(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	seed_search_contacts(fixture);
	assert_search_finds_only(fixture, "50%", "50% off");
}

/* An underscore is the character, not "any one": "a_b" is not "axb". */
static void
test_database_query_search_escapes_underscore(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	seed_search_contacts(fixture);
	assert_search_finds_only(fixture, "a_b", "a_b");
}

/*
 * A trailing backslash does not escape the closing wildcard (PostgreSQL's
 * default escape): "back\" finds "back\slash", and not "back".
 */
static void
test_database_query_search_escapes_backslash(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	seed_search_contacts(fixture);
	assert_search_finds_only(fixture, "back\\", "back\\slash");
}

static void
test_database_query_paging_is_stable(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureQuery) first_page = NULL;
	g_autoptr(VentureQuery) second_page = NULL;
	g_autoptr(GPtrArray) first = NULL;
	g_autoptr(GPtrArray) second = NULL;
	guint i;

	for (i = 0; i < 5; i++)
	{
		g_autofree gchar *name = NULL;
		g_autoptr(VentureVenture) venture = NULL;

		name = g_strdup_printf("venture-%u", i);
		venture = create_venture(fixture, name);
	}

	first_page = venture_query_new(VENTURE_TYPE_VENTURE);
	venture_query_set_limit(first_page, 2);
	first = venture_database_find(fixture->database, first_page, NULL);

	second_page = venture_query_new(VENTURE_TYPE_VENTURE);
	venture_query_set_limit(second_page, 2);
	venture_query_set_offset(second_page, 2);
	second = venture_database_find(fixture->database, second_page, NULL);

	g_assert_cmpuint(first->len, ==, 2);
	g_assert_cmpuint(second->len, ==, 2);

	/* Without a deterministic default order the two pages could overlap. */
	g_assert_cmpint(venture_entity_get_id(g_ptr_array_index(first, 0)), !=,
	                venture_entity_get_id(g_ptr_array_index(second, 0)));
	g_assert_cmpint(venture_entity_get_id(g_ptr_array_index(first, 1)), !=,
	                venture_entity_get_id(g_ptr_array_index(second, 0)));
}

static void
test_database_query_organization_scope(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureQuery) scoped = NULL;
	g_autoptr(GPtrArray) results = NULL;
	g_autoptr(VentureVenture) mine = NULL;
	g_autoptr(VentureVenture) theirs = NULL;

	mine = create_venture(fixture, "mine");

	theirs = venture_venture_new();
	g_object_set(theirs, "name", "theirs", NULL);
	venture_entity_set_organization_id(VENTURE_ENTITY(theirs),
		create_organization(fixture->database, "Theirs", "theirs"));
	g_assert_true(venture_database_save(fixture->database,
	                                    VENTURE_ENTITY(theirs), NULL, NULL));

	scoped = venture_query_new(VENTURE_TYPE_VENTURE);
	venture_query_set_organization(scoped, fixture->organization_id);

	/* Organisation scoping is what keeps a personal entity's records out
	 * of a business's reports. */
	results = venture_database_find(fixture->database, scoped, NULL);
	g_assert_cmpuint(results->len, ==, 1);
}

static void
test_database_query_date_range_is_half_open(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureVenture) venture = NULL;
	g_autoptr(VentureDateRange) january = NULL;
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GPtrArray) results = NULL;
	g_autoptr(GTimeZone) utc = NULL;
	guint i;

	venture = create_venture(fixture, "books");
	utc = g_time_zone_new_utc();

	/* One sale on the last instant of January and one at the start of
	 * February. A half-open month must claim exactly the first. */
	for (i = 0; i < 2; i++)
	{
		g_autoptr(VentureSale) sale = NULL;
		g_autoptr(GDateTime) when = NULL;

		when = (0 == i)
			? g_date_time_new(utc, 2026, 1, 31, 23, 59, 59.0)
			: g_date_time_new(utc, 2026, 2, 1, 0, 0, 0.0);

		sale = venture_sale_new();
		g_object_set(sale,
		             "venture-id",
		             venture_entity_get_id(VENTURE_ENTITY(venture)),
		             "occurred-at", when,
		             NULL);
		g_assert_true(venture_database_save(fixture->database,
		                                    VENTURE_ENTITY(sale), NULL, NULL));
	}

	january = venture_date_range_new_month(2026, 1, utc);
	query = venture_query_new(VENTURE_TYPE_SALE);
	g_assert_true(venture_query_set_date_range(query, "occurred-at", january,
	                                           NULL));

	results = venture_database_find(fixture->database, query, NULL);
	g_assert_cmpuint(results->len, ==, 1);
}

/*
 * The first second of a period includes its fractions, and the first
 * second of the next period does not.
 *
 * Stored times are text, and ISO 8601 as GLib writes it leaves out a zero
 * fraction: the boundary is "...T00:00:00Z" and a sale half a second
 * later is "...T00:00:00.5Z". '.' sorts before 'Z', so compared as text
 * the later sale came first -- it fell out of the month it happened in
 * and into the one before.
 */
static void
test_database_query_date_range_counts_fractions(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureVenture) venture = NULL;
	g_autoptr(VentureDateRange) february = NULL;
	g_autoptr(VentureDateRange) january = NULL;
	g_autoptr(VentureQuery) in_february = NULL;
	g_autoptr(VentureQuery) in_january = NULL;
	g_autoptr(GPtrArray) february_rows = NULL;
	g_autoptr(GPtrArray) january_rows = NULL;
	g_autoptr(GTimeZone) utc = NULL;
	guint i;

	(void)user_data;

	venture = create_venture(fixture, "fractions");
	utc = g_time_zone_new_utc();

	/* Half a second into February, and exactly on the start of March. */
	for (i = 0; i < 2; i++)
	{
		g_autoptr(VentureSale) sale = NULL;
		g_autoptr(GDateTime) when = NULL;

		when = (0 == i)
			? g_date_time_new(utc, 2026, 2, 1, 0, 0, 0.5)
			: g_date_time_new(utc, 2026, 3, 1, 0, 0, 0.25);

		sale = venture_sale_new();
		g_object_set(sale,
		             "venture-id",
		             venture_entity_get_id(VENTURE_ENTITY(venture)),
		             "occurred-at", when,
		             NULL);
		g_assert_true(venture_database_save(fixture->database,
		                                    VENTURE_ENTITY(sale), NULL, NULL));
	}

	february = venture_date_range_new_month(2026, 2, utc);
	in_february = venture_query_new(VENTURE_TYPE_SALE);
	g_assert_true(venture_query_set_date_range(in_february, "occurred-at",
	                                           february, NULL));
	february_rows = venture_database_find(fixture->database, in_february,
	                                      NULL);

	/* The one half a second in, and not the one a quarter second into
	 * March. */
	g_assert_cmpuint(february_rows->len, ==, 1);

	january = venture_date_range_new_month(2026, 1, utc);
	in_january = venture_query_new(VENTURE_TYPE_SALE);
	g_assert_true(venture_query_set_date_range(in_january, "occurred-at",
	                                           january, NULL));
	january_rows = venture_database_find(fixture->database, in_january, NULL);
	g_assert_cmpuint(january_rows->len, ==, 0);

	/* And the two comparisons that put the whole second first. One more
	 * sale exactly on the start of February: after it is only the one
	 * half a second in; up to and including it is only itself. */
	{
		g_autoptr(VentureSale) exact = NULL;
		g_autoptr(GDateTime) boundary = NULL;
		g_autoptr(VentureQuery) after = NULL;
		g_autoptr(VentureQuery) until = NULL;
		g_autoptr(VentureQuery) between = NULL;
		g_autoptr(GPtrArray) after_rows = NULL;
		g_autoptr(GPtrArray) until_rows = NULL;
		g_autoptr(GPtrArray) between_rows = NULL;
		g_autoptr(GPtrArray) bounds = NULL;

		boundary = g_date_time_new(utc, 2026, 2, 1, 0, 0, 0.0);
		exact = venture_sale_new();
		g_object_set(exact,
		             "venture-id",
		             venture_entity_get_id(VENTURE_ENTITY(venture)),
		             "occurred-at", boundary, NULL);
		g_assert_true(venture_database_save(fixture->database,
		                                    VENTURE_ENTITY(exact), NULL, NULL));

		after = venture_query_new(VENTURE_TYPE_SALE);
		g_assert_true(venture_query_add_filter_string(after, "occurred-at",
			VENTURE_FILTER_OP_GT, "2026-02-01T00:00:00Z", NULL));
		after_rows = venture_database_find(fixture->database, after, NULL);
		g_assert_cmpuint(after_rows->len, ==, 2);

		until = venture_query_new(VENTURE_TYPE_SALE);
		g_assert_true(venture_query_add_filter_string(until, "occurred-at",
			VENTURE_FILTER_OP_LTE, "2026-02-01T00:00:00Z", NULL));
		until_rows = venture_database_find(fixture->database, until, NULL);
		g_assert_cmpuint(until_rows->len, ==, 1);

		/* Inclusive at both ends: the whole second, and its half. */
		bounds = g_ptr_array_new();
		g_ptr_array_add(bounds, (gpointer)"2026-02-01T00:00:00Z");
		g_ptr_array_add(bounds, (gpointer)"2026-02-01T00:00:00.5Z");
		between = venture_query_new(VENTURE_TYPE_SALE);
		g_assert_true(venture_query_add_filter(between, "occurred-at",
			VENTURE_FILTER_OP_BETWEEN, bounds, NULL));
		between_rows = venture_database_find(fixture->database, between, NULL);
		g_assert_cmpuint(between_rows->len, ==, 2);
	}
}

static void
test_database_query_from_json(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(JsonNode) node = NULL;
	g_autoptr(GPtrArray) results = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureVenture) active = NULL;
	g_autoptr(VentureVenture) paused = NULL;

	active = create_venture(fixture, "active-one");
	paused = create_venture(fixture, "paused-one");
	g_object_set(paused, "status", VENTURE_VENTURE_STATUS_PAUSED, NULL);
	g_assert_true(venture_database_save(fixture->database,
	                                    VENTURE_ENTITY(paused), NULL, NULL));

	node = venture_json_parse(
		"{\"filters\": [{\"field\": \"status\", \"op\": \"eq\","
		" \"value\": \"paused\"}], \"limit\": 10}", &error);
	g_assert_no_error(error);

	query = venture_query_new(VENTURE_TYPE_VENTURE);
	g_assert_true(venture_query_apply_json(query, node, &error));
	g_assert_no_error(error);

	results = venture_database_find(fixture->database, query, NULL);
	g_assert_cmpuint(results->len, ==, 1);
}

static void
test_database_query_json_rejects_bad_operator(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(JsonNode) node = NULL;
	g_autoptr(GError) error = NULL;

	node = venture_json_parse(
		"{\"filters\": [{\"field\": \"name\", \"op\": \"sqlinject\","
		" \"value\": \"x\"}]}", NULL);

	query = venture_query_new(VENTURE_TYPE_VENTURE);

	g_assert_false(venture_query_apply_json(query, node, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT);
	/* The message lists the valid comparisons, since the AI reads it. */
	g_assert_nonnull(g_strstr_len(error->message, -1, "between"));
}

/*
 * What breaks if this regresses: a caller reads a value no response shows by
 * filtering or sorting on it, one guess at a time. The two caller-written
 * forms of a query refuse, saying the same thing whatever is stored; the
 * server's own filter, which finds a token by its hash, goes on working.
 */
static void
test_database_query_refuses_sensitive_fields(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	static const gchar *const bodies[] = {
		"{\"filters\": [{\"field\": \"token\", \"op\": \"like\", \"value\": \"a\"}]}",
		"{\"filters\": [{\"field\": \"webhook-secret\", \"op\": \"in\", \"values\": [\"a\"]}]}",
		"{\"filters\": [{\"field\": \"webhook_secret\", \"op\": \"is_null\"}]}",
		"{\"order\": [{\"field\": \"token\", \"direction\": \"asc\"}]}",
		"{\"period\": \"this_year\", \"period_field\": \"token\"}"
	};
	static const gchar *const strings[][2] = {
		{ "token", "a" },
		{ "token__like", "a" },
		{ "webhook_secret__like", "a" },
		{ "order", "token" },
		{ "order", "-webhook-secret" }
	};
	g_autoptr(VentureQuery) own = NULL;
	guint i;

	(void)fixture;
	(void)user_data;

	for (i = 0; i < G_N_ELEMENTS(bodies); i++)
	{
		g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_FORGE);
		g_autoptr(JsonNode) node = venture_json_parse(bodies[i], NULL);
		g_autoptr(GError) error = NULL;

		g_assert_nonnull(node);
		g_assert_false(venture_query_apply_json(query, node, &error));
		g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED);
	}

	for (i = 0; i < G_N_ELEMENTS(strings); i++)
	{
		g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_FORGE);
		g_autoptr(GHashTable) params = NULL;
		g_autoptr(GError) error = NULL;

		params = g_hash_table_new(g_str_hash, g_str_equal);
		g_hash_table_insert(params, (gpointer)strings[i][0],
		                    (gpointer)strings[i][1]);
		g_assert_false(venture_query_apply_query_string(query, params, &error));
		g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED);
	}

	own = venture_query_new(VENTURE_TYPE_FORGE);
	g_assert_true(venture_query_add_filter_string(own, "token",
		VENTURE_FILTER_OP_EQ, "a", NULL));
}

/*
 * What breaks if this regresses: "values" kept a string's JSON quotes, so
 * "one of these" over text matched nothing and said so as an empty answer.
 */
static void
test_database_query_json_string_values(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(JsonNode) node = NULL;
	g_autoptr(GPtrArray) results = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureVenture) one = NULL;
	g_autoptr(VentureVenture) two = NULL;
	g_autoptr(VentureVenture) three = NULL;
	g_autofree gchar *text = NULL;

	(void)user_data;

	one = create_venture(fixture, "one");
	two = create_venture(fixture, "two");
	three = create_venture(fixture, "three");

	node = venture_json_parse(
		"{\"filters\": [{\"field\": \"name\", \"op\": \"in\","
		" \"values\": [\"one\", \"two\"]}]}", &error);
	g_assert_no_error(error);
	query = venture_query_new(VENTURE_TYPE_VENTURE);
	g_assert_true(venture_query_apply_json(query, node, &error));
	results = venture_database_find(fixture->database, query, NULL);
	g_assert_cmpuint(results->len, ==, 2);

	/* Numbers in the array are still numbers. */
	g_clear_pointer(&results, g_ptr_array_unref);
	g_clear_pointer(&node, json_node_unref);
	g_clear_object(&query);
	text = g_strdup_printf("{\"filters\": [{\"field\": \"id\", \"op\": \"in\","
	                       " \"values\": [%" G_GINT64_FORMAT "]}]}",
	                       venture_entity_get_id(VENTURE_ENTITY(three)));
	node = venture_json_parse(text, NULL);
	query = venture_query_new(VENTURE_TYPE_VENTURE);
	g_assert_true(venture_query_apply_json(query, node, &error));
	results = venture_database_find(fixture->database, query, NULL);
	g_assert_cmpuint(results->len, ==, 1);
}

/* --- Deletion ------------------------------------------------------------ */

static void
test_database_soft_delete_hides_but_keeps(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureVenture) venture = NULL;
	g_autoptr(VentureQuery) visible = NULL;
	g_autoptr(VentureQuery) including_deleted = NULL;
	g_autoptr(GError) error = NULL;

	venture = create_venture(fixture, "books");

	g_assert_true(venture_database_delete(fixture->database,
	                                      VENTURE_ENTITY(venture), NULL,
	                                      &error));
	g_assert_no_error(error);
	g_assert_true(venture_entity_is_deleted(VENTURE_ENTITY(venture)));

	visible = venture_query_new(VENTURE_TYPE_VENTURE);
	g_assert_cmpint(venture_database_count(fixture->database, visible, NULL),
	                ==, 0);

	/* The row survives, so a report over a past period still
	 * reconstructs and an accidental deletion is recoverable. */
	including_deleted = venture_query_new(VENTURE_TYPE_VENTURE);
	venture_query_set_include_deleted(including_deleted, TRUE);
	g_assert_cmpint(venture_database_count(fixture->database,
	                                       including_deleted, NULL), ==, 1);
}

static void
test_database_restore(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureVenture) venture = NULL;
	g_autofree gchar *changed_by = NULL;
	VentureActor restorer = { VENTURE_ACTOR_KIND_USER, "restorer", NULL, NULL, NULL };
	g_autoptr(VentureQuery) visible = NULL;

	venture = create_venture(fixture, "books");

	g_assert_true(venture_database_delete(fixture->database,
	                                      VENTURE_ENTITY(venture), NULL, NULL));
	g_assert_true(venture_database_restore(fixture->database,
	                                       VENTURE_ENTITY(venture), &restorer, NULL));

	/* Whoever restored it is who last changed it. */
	g_object_get(venture, "changed-by", &changed_by, NULL);
	g_assert_cmpstr(changed_by, ==, "restorer");

	g_assert_false(venture_entity_is_deleted(VENTURE_ENTITY(venture)));

	visible = venture_query_new(VENTURE_TYPE_VENTURE);
	g_assert_cmpint(venture_database_count(fixture->database, visible, NULL),
	                ==, 1);
}

static void
test_database_purge_removes_row(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureVenture) venture = NULL;
	g_autoptr(VentureQuery) including_deleted = NULL;

	venture = create_venture(fixture, "books");

	g_assert_true(venture_database_purge(fixture->database,
	                                     VENTURE_ENTITY(venture), NULL, NULL));

	including_deleted = venture_query_new(VENTURE_TYPE_VENTURE);
	venture_query_set_include_deleted(including_deleted, TRUE);
	g_assert_cmpint(venture_database_count(fixture->database,
	                                       including_deleted, NULL), ==, 0);
}

/* --- Auditing ------------------------------------------------------------ */

static void
test_database_writes_audit_entries(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureVenture) venture = NULL;
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GPtrArray) entries = NULL;
	VentureActor actor;

	actor.kind = VENTURE_ACTOR_KIND_AI;
	actor.name = "claude-sonnet-5";
	actor.prompt = "mark the etsy shop as active";
	actor.request_id = "req-1";
	actor.approved_by = NULL;

	venture = venture_venture_new();
	g_object_set(venture, "name", "etsy", NULL);
	g_assert_true(venture_database_save(fixture->database,
	                                    VENTURE_ENTITY(venture), &actor, NULL));

	query = venture_query_new(VENTURE_TYPE_AUDIT_ENTRY);
	g_assert_true(venture_query_add_filter_string(query, "target-type",
		VENTURE_FILTER_OP_EQ, "venture", NULL));

	entries = venture_database_find(fixture->database, query, NULL);
	g_assert_cmpuint(entries->len, ==, 1);

	{
		g_autofree gchar *actor_name = NULL;
		g_autofree gchar *prompt = NULL;
		VentureActorKind kind;
		VentureAuditAction action;

		g_object_get(g_ptr_array_index(entries, 0),
		             "actor", &actor_name,
		             "actor-kind", &kind,
		             "action", &action,
		             "prompt", &prompt,
		             NULL);

		g_assert_cmpstr(actor_name, ==, "claude-sonnet-5");
		g_assert_cmpint(kind, ==, VENTURE_ACTOR_KIND_AI);
		g_assert_cmpint(action, ==, VENTURE_AUDIT_ACTION_CREATE);
		/* The instruction that caused the change is retained, because
		 * "why did this number change" is otherwise unanswerable. */
		g_assert_cmpstr(prompt, ==, "mark the etsy shop as active");
	}
}

static void
test_database_audit_records_diff(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureVenture) venture = NULL;
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GPtrArray) entries = NULL;
	g_autofree gchar *diff = NULL;

	venture = create_venture(fixture, "books");
	g_object_set(venture, "status", VENTURE_VENTURE_STATUS_PAUSED, NULL);
	g_assert_true(venture_database_save(fixture->database,
	                                    VENTURE_ENTITY(venture), NULL, NULL));

	query = venture_query_new(VENTURE_TYPE_AUDIT_ENTRY);
	g_assert_true(venture_query_add_filter_string(query, "action",
		VENTURE_FILTER_OP_EQ, "update", NULL));

	entries = venture_database_find(fixture->database, query, NULL);
	g_assert_cmpuint(entries->len, >=, 1);

	g_object_get(g_ptr_array_index(entries, 0), "diff", &diff, NULL);
	g_assert_nonnull(diff);
	g_assert_nonnull(g_strstr_len(diff, -1, "paused"));
}

/* A rename must still save, but neither creation nor rename may publish
 * the owner's token name through the shared audit table. */
static void
test_database_token_name_audit(Fixture *fixture, gconstpointer user_data)
{
	g_autoptr(VentureApiToken) token = venture_api_token_new();
	g_autoptr(VentureEntity) loaded = NULL;
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GPtrArray) entries = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *secret = venture_api_token_generate(token);
	g_autofree gchar *name = NULL;
	g_autofree gchar *expected = NULL;
	guint i;

	(void)user_data;
	g_object_set(token, "name", "private old token name", NULL);
	venture_entity_set_organization_id(VENTURE_ENTITY(token), fixture->organization_id);
	g_assert_true(venture_database_save(fixture->database, VENTURE_ENTITY(token), NULL, &error));
	g_assert_no_error(error);
	g_object_set(token, "name", "private new token name", NULL);
	g_assert_true(venture_database_save(fixture->database, VENTURE_ENTITY(token), NULL, &error));
	g_assert_no_error(error);
	loaded = venture_database_get(fixture->database, VENTURE_TYPE_API_TOKEN,
		venture_entity_get_id(VENTURE_ENTITY(token)), &error);
	g_assert_no_error(error);
	g_object_get(loaded, "name", &name, NULL);
	g_assert_cmpstr(name, ==, "private new token name");
	query = venture_query_new(VENTURE_TYPE_AUDIT_ENTRY);
	g_assert_true(venture_query_add_filter_string(query, "target-type", VENTURE_FILTER_OP_EQ, "api_token", &error));
	entries = venture_database_find(fixture->database, query, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(entries->len, ==, 2);
	expected = g_strdup_printf("API token #%" G_GINT64_FORMAT,
		venture_entity_get_id(VENTURE_ENTITY(token)));
	for (i = 0; i < entries->len; i++)
	{
		g_autofree gchar *label = NULL;
		g_autofree gchar *diff = NULL;
		g_object_get(g_ptr_array_index(entries, i), "target-label", &label, "diff", &diff, NULL);
		g_assert_cmpstr(label, ==, expected);
		if (diff != NULL)
			g_assert_null(strstr(diff, "private"));
	}
}

/* --- Ledger -------------------------------------------------------------- */

static VentureLedgerEntry *
make_ledger_line(
	Fixture			*fixture,
	const gchar		*transaction_id,
	VentureLedgerSide	 side,
	gint64			 minor_units
){
	VentureLedgerEntry *entry;
	g_autoptr(VentureMoney) amount = NULL;

	entry = venture_ledger_entry_new();
	amount = venture_money_new(minor_units, "USD", 2);

	g_object_set(entry,
	             "transaction-id", transaction_id,
	             "account-id", (gint64)1,
	             "side", side,
	             "amount", amount,
	             NULL);
	venture_entity_set_organization_id(VENTURE_ENTITY(entry),
	                                   fixture->organization_id);

	return entry;
}

static void
test_database_ledger_balanced_transaction(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(GPtrArray) entries = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureQuery) query = NULL;

	entries = g_ptr_array_new_with_free_func(g_object_unref);
	g_ptr_array_add(entries, make_ledger_line(fixture, "txn-1",
		VENTURE_LEDGER_SIDE_DEBIT, 10000));
	g_ptr_array_add(entries, make_ledger_line(fixture, "txn-1",
		VENTURE_LEDGER_SIDE_CREDIT, 10000));

	g_assert_true(venture_database_save_ledger_transaction(fixture->database,
	                                                       entries, NULL,
	                                                       &error));
	g_assert_no_error(error);

	query = venture_query_new(VENTURE_TYPE_LEDGER_ENTRY);
	g_assert_cmpint(venture_database_count(fixture->database, query, NULL),
	                ==, 2);
}

static void
test_database_ledger_rejects_unbalanced(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(GPtrArray) entries = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureQuery) query = NULL;

	entries = g_ptr_array_new_with_free_func(g_object_unref);
	g_ptr_array_add(entries, make_ledger_line(fixture, "txn-2",
		VENTURE_LEDGER_SIDE_DEBIT, 10000));
	g_ptr_array_add(entries, make_ledger_line(fixture, "txn-2",
		VENTURE_LEDGER_SIDE_CREDIT, 9900));

	/*
	 * A half-posted transaction leaves the books wrong in a way nothing
	 * downstream can detect, so the whole set is refused and nothing at
	 * all is written.
	 */
	g_assert_false(venture_database_save_ledger_transaction(fixture->database,
	                                                        entries, NULL,
	                                                        &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_BALANCE);

	query = venture_query_new(VENTURE_TYPE_LEDGER_ENTRY);
	g_assert_cmpint(venture_database_count(fixture->database, query, NULL),
	                ==, 0);
}

/* --- Aggregation --------------------------------------------------------- */

static void
test_database_sum_money(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureVenture) venture = NULL;
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(VentureMoney) total = NULL;
	g_autoptr(GError) error = NULL;
	gint64 amounts[3];
	gsize i;

	venture = create_venture(fixture, "books");

	amounts[0] = 1050;
	amounts[1] = 2075;
	amounts[2] = 999;

	for (i = 0; i < G_N_ELEMENTS(amounts); i++)
	{
		g_autoptr(VentureSale) sale = NULL;
		g_autoptr(VentureMoney) gross = NULL;

		sale = venture_sale_new();
		gross = venture_money_new(amounts[i], "USD", 2);
		g_object_set(sale,
		             "organization-id", fixture->organization_id,
		             "venture-id",
		             venture_entity_get_id(VENTURE_ENTITY(venture)),
		             "gross", gross,
		             NULL);
		g_assert_true(venture_database_save(fixture->database,
		                                    VENTURE_ENTITY(sale), NULL, NULL));
	}

	query = venture_query_new(VENTURE_TYPE_SALE);
	total = venture_database_sum_money(fixture->database, query, "gross",
	                                   &error);

	g_assert_no_error(error);
	g_assert_cmpint(venture_money_get_amount(total), ==, 1050 + 2075 + 999);
	g_assert_cmpstr(venture_money_get_currency(total), ==, "USD");
}

static void
test_database_sum_money_empty_is_zero(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(VentureMoney) total = NULL;
	g_autoptr(GError) error = NULL;

	query = venture_query_new(VENTURE_TYPE_SALE);
	total = venture_database_sum_money(fixture->database, query, "gross",
	                                   &error);

	/* A month with no sales reports 0.00; it does not fail. */
	g_assert_no_error(error);
	g_assert_nonnull(total);
	g_assert_true(venture_money_is_zero(total));
}

/* --- Transactions -------------------------------------------------------- */

static void
test_database_transaction_rollback(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(VentureVenture) venture = NULL;

	g_assert_true(venture_database_begin(fixture->database, NULL));

	venture = venture_venture_new();
	g_object_set(venture, "name", "doomed", NULL);
	g_assert_true(venture_database_save(fixture->database,
	                                    VENTURE_ENTITY(venture), NULL, NULL));

	venture_database_rollback(fixture->database);

	query = venture_query_new(VENTURE_TYPE_VENTURE);
	g_assert_cmpint(venture_database_count(fixture->database, query, NULL),
	                ==, 0);
}

static void
test_database_transaction_commit(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(VentureVenture) venture = NULL;
	g_autoptr(GError) error = NULL;

	g_assert_true(venture_database_begin(fixture->database, NULL));

	venture = venture_venture_new();
	g_object_set(venture, "name", "kept", NULL);
	g_assert_true(venture_database_save(fixture->database,
	                                    VENTURE_ENTITY(venture), NULL, NULL));

	g_assert_true(venture_database_commit(fixture->database, &error));
	g_assert_no_error(error);

	query = venture_query_new(VENTURE_TYPE_VENTURE);
	g_assert_cmpint(venture_database_count(fixture->database, query, NULL),
	                ==, 1);
}

/* The callback runs with the turn already held, so the raw connection
 * is the one the turn handed it. */
static gboolean
test_database_writer_sees_the_connection(
	VentureDatabase	 *database,
	OrmConnection	 *connection,
	gpointer	  data,
	GError		**error
){
	OrmConnection **seen = data;

	(void)error;
	*seen = venture_database_get_connection(database);
	return *seen == connection;
}

static void
test_database_run_on_writer_holds_the_turn(void)
{
	g_autoptr(VentureDatabase) database = NULL;
	g_autoptr(GError) error = NULL;
	OrmConnection *seen = NULL;

	database = venture_database_new("sqlite://:memory:", &error);
	g_assert_no_error(error);
	g_assert_nonnull(database);
	g_assert_true(venture_database_run_on_writer(database,
		test_database_writer_sees_the_connection, &seen, &error));
	g_assert_no_error(error);
	g_assert_nonnull(seen);
}

/*
 * A nested begin/commit pair must leave the lock exactly as it found it.
 *
 * What breaks if this regresses: nothing visible, until something other than
 * the main thread touches the database -- and then the server stops
 * answering with no error and no CPU. venture_database_begin() used to take
 * the recursive lock and return early on a nested call without releasing it,
 * while commit released a level only when it had a transaction to close. The
 * count never came back to zero. A GRecMutex lets the owning thread re-lock
 * for free, so on one thread the leak is completely silent; this test makes
 * it loud by handing the database to a second thread afterwards.
 */
typedef struct
{
	VentureDatabase	*database;
	GAsyncQueue	*done;
} LockProbe;

static gpointer
test_database_lock_prober(gpointer user_data)
{
	LockProbe *probe = user_data;
	g_autoptr(VentureQuery) query = NULL;

	/* Any operation will do; every one of them takes the lock. */
	query = venture_query_new(VENTURE_TYPE_VENTURE);
	venture_database_count(probe->database, query, NULL);

	g_async_queue_push(probe->done, GINT_TO_POINTER(1));

	return NULL;
}

static void
test_database_nested_transaction_releases_the_lock(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(GError) error = NULL;
	g_autoptr(GAsyncQueue) done = NULL;
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(VentureVenture) venture = NULL;
	GThread *thread;
	LockProbe probe;

	g_assert_true(venture_database_begin(fixture->database, &error));
	g_assert_no_error(error);

	/* The nested pair: joins the running transaction, and must not leave
	 * a lock level behind when it closes. */
	g_assert_true(venture_database_begin(fixture->database, &error));
	g_assert_no_error(error);

	venture = venture_venture_new();
	g_object_set(venture, "name", "nested", NULL);
	g_assert_true(venture_database_save(fixture->database,
	                                    VENTURE_ENTITY(venture), NULL, &error));
	g_assert_no_error(error);

	g_assert_true(venture_database_commit(fixture->database, &error));
	g_assert_no_error(error);

	g_assert_true(venture_database_commit(fixture->database, &error));
	g_assert_no_error(error);

	query = venture_query_new(VENTURE_TYPE_VENTURE);
	g_assert_cmpint(venture_database_count(fixture->database, query, NULL),
	                ==, 1);

	/*
	 * The real assertion. If a level leaked, this thread still holds the
	 * mutex and the prober never finishes. Popping with a deadline rather
	 * than joining outright keeps that a failure instead of a hang -- a
	 * test that hangs tells you far less than one that fails.
	 */
	done = g_async_queue_new();
	probe.database = fixture->database;
	probe.done = done;

	thread = g_thread_new("lock-prober", test_database_lock_prober, &probe);

	g_assert_nonnull(g_async_queue_timeout_pop(done, 5 * G_USEC_PER_SEC));

	g_thread_join(thread);
}

/*
 * A commit issued without a matching begin must not release a level.
 *
 * What breaks if this regresses: an unbalanced caller silently unlocks a
 * mutex it never took, and the next thread to begin a transaction finds the
 * database unguarded mid-write.
 */
static void
test_database_unmatched_commit_is_a_no_op(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(GError) error = NULL;

	g_assert_true(venture_database_commit(fixture->database, &error));
	g_assert_no_error(error);

	venture_database_rollback(fixture->database);

	/* Still usable, and still able to open a transaction properly. */
	g_assert_true(venture_database_begin(fixture->database, &error));
	g_assert_no_error(error);
	g_assert_true(venture_database_commit(fixture->database, &error));
	g_assert_no_error(error);
}

/*
 * A rollback at any depth loses the whole transaction, and the outermost
 * commit must then fail rather than report success.
 *
 * What breaks if this regresses: a caller whose inner step failed and rolled
 * back is told its outer commit succeeded, and carries on believing writes
 * landed that were thrown away.
 */
static void
test_database_inner_rollback_fails_the_outer_commit(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(VentureVenture) venture = NULL;

	g_assert_true(venture_database_begin(fixture->database, &error));
	g_assert_no_error(error);
	g_assert_true(venture_database_begin(fixture->database, &error));
	g_assert_no_error(error);

	venture = venture_venture_new();
	g_object_set(venture, "name", "abandoned", NULL);
	g_assert_true(venture_database_save(fixture->database,
	                                    VENTURE_ENTITY(venture), NULL, &error));
	g_assert_no_error(error);

	venture_database_rollback(fixture->database);

	g_assert_false(venture_database_commit(fixture->database, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_DATABASE);

	query = venture_query_new(VENTURE_TYPE_VENTURE);
	g_assert_cmpint(venture_database_count(fixture->database, query, NULL),
	                ==, 0);
}

/* --- Test hooks ---------------------------------------------------------- */

#define TEST_STATEMENT_DELAY_MS (25)

/*
 * The slow-statement hook (VENTURE #98) slows every statement by at least
 * its delay, and setting it back to 0 turns it off. Only a lower bound is
 * asserted: an upper bound would be a timing test on a loaded machine.
 */
static void
test_database_statement_delay(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureQuery) query = NULL;
	guint64 before;
	guint64 sent;
	gint64 started;
	gint64 elapsed;
	gint64 count;

	query = venture_query_new(VENTURE_TYPE_ORGANIZATION);

	venture_database_set_statement_delay(fixture->database, TEST_STATEMENT_DELAY_MS);
	before = venture_database_get_statement_count(fixture->database);
	started = g_get_monotonic_time();
	count = venture_database_count(fixture->database, query, &error);
	elapsed = g_get_monotonic_time() - started;
	sent = venture_database_get_statement_count(fixture->database) - before;
	g_assert_no_error(error);
	g_assert_cmpint(count, >=, 1);
	g_assert_cmpuint(sent, >=, 1);
	g_assert_cmpint(elapsed, >=, (gint64)sent * TEST_STATEMENT_DELAY_MS * G_TIME_SPAN_MILLISECOND);

	/* Off again: the same count still answers, and the hook is per database. */
	venture_database_set_statement_delay(fixture->database, 0);
	count = venture_database_count(fixture->database, query, &error);
	g_assert_no_error(error);
	g_assert_cmpint(count, >=, 1);
}

/*
 * What the statement hook saw: how many statements, how many of them on
 * the thread that runs the test (the main thread), and whether a BEGIN,
 * a COMMIT and a ROLLBACK went by. The hook runs on whichever thread
 * sends the statement, so the counters are atomic and the flags are set
 * under a mutex.
 */
typedef struct
{
	GThread	*main_thread;
	gint	 sent;
	gint	 on_main;
	GMutex	 lock;
	gboolean saw_begin;
	gboolean saw_commit;
	gboolean saw_rollback;
	gchar	*first_on_main;
} StatementThreads;

static void
record_statement_thread(
	VentureDatabase	*database,
	const gchar	*sql,
	gpointer	 user_data
){
	StatementThreads *seen = user_data;

	g_atomic_int_inc(&seen->sent);
	g_mutex_lock(&seen->lock);
	if (g_thread_self() == seen->main_thread)
	{
		seen->on_main++;
		if (NULL == seen->first_on_main)
			seen->first_on_main = g_strdup(sql);
	}
	if (0 == g_strcmp0(sql, "BEGIN"))
		seen->saw_begin = TRUE;
	else if (0 == g_strcmp0(sql, "COMMIT"))
		seen->saw_commit = TRUE;
	else if (0 == g_strcmp0(sql, "ROLLBACK"))
		seen->saw_rollback = TRUE;
	g_mutex_unlock(&seen->lock);
}

/*
 * VENTURE #98, conversion step 2: every statement the database layer
 * sends -- reads, writes, raw SQL, and the BEGIN, COMMIT and ROLLBACK of a
 * transaction -- is sent on the connection's own thread, never on the
 * thread that called. The calls themselves still wait, so the test is
 * ordinary sequential code; what it checks is where the statements ran.
 */
static void
test_database_statements_leave_the_main_thread(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	VentureDatabase *database = fixture->database;
	StatementThreads seen;
	g_autoptr(VentureVenture) kept = NULL;
	g_autoptr(VentureVenture) undone = NULL;
	g_autoptr(VentureEntity) loaded = NULL;
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GPtrArray) found = NULL;
	g_autoptr(OrmResult) rows = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *update_sql = NULL;
	g_autofree gchar *count_sql = NULL;

	memset(&seen, 0, sizeof(seen));
	g_mutex_init(&seen.lock);
	seen.main_thread = g_thread_self();
	venture_database_set_statement_hook(database, record_statement_thread, &seen);

	/* A save, which is a transaction of several statements, and a read. */
	kept = create_venture(fixture, "kept");
	loaded = venture_database_get(database, VENTURE_TYPE_VENTURE,
		venture_entity_get_id(VENTURE_ENTITY(kept)), &error);
	g_assert_no_error(error);
	g_assert_nonnull(loaded);

	/* A list and a count. */
	query = venture_query_new(VENTURE_TYPE_VENTURE);
	found = venture_database_find(database, query, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(found->len, >=, 1);
	g_assert_cmpint(venture_database_count(database, query, &error), >=, 1);
	g_assert_no_error(error);

	/* A transaction that commits, around an update. */
	g_assert_true(venture_database_begin(database, &error));
	g_object_set(kept, "name", "kept-renamed", NULL);
	g_assert_true(venture_database_save(database, VENTURE_ENTITY(kept), NULL, &error));
	g_assert_true(venture_database_commit(database, &error));
	g_assert_no_error(error);

	/* One that rolls back: its row must not survive, which also shows the
	 * statements ran inside the transaction they belong to. */
	g_assert_true(venture_database_begin(database, &error));
	undone = venture_venture_new();
	g_object_set(undone, "name", "undone", "slug", "undone", NULL);
	venture_entity_set_organization_id(VENTURE_ENTITY(undone),
	                                   fixture->organization_id);
	g_assert_true(venture_database_save(database, VENTURE_ENTITY(undone), NULL, &error));
	g_assert_no_error(error);
	venture_database_rollback(database);
	g_assert_null(venture_database_get(database, VENTURE_TYPE_VENTURE,
		venture_entity_get_id(VENTURE_ENTITY(undone)), NULL));

	/* Raw SQL both ways, and a delete. */
	update_sql = g_strdup_printf("UPDATE %s SET name = name WHERE id = 0",
		venture_entity_get_table_name(VENTURE_ENTITY(kept)));
	count_sql = g_strdup_printf("SELECT COUNT(*) FROM %s",
		venture_entity_get_table_name(VENTURE_ENTITY(kept)));
	g_assert_true(venture_database_execute(database, update_sql, NULL, &error));
	g_assert_no_error(error);
	rows = venture_database_query_raw(database, count_sql, NULL, &error);
	g_assert_no_error(error);
	g_assert_true(orm_result_next(rows));
	g_assert_true(venture_database_delete(database, VENTURE_ENTITY(kept), NULL, &error));
	g_assert_no_error(error);

	venture_database_set_statement_hook(database, NULL, NULL);

	g_test_message("%d statements, %d on the main thread (first: %s)",
	               seen.sent, seen.on_main,
	               (NULL != seen.first_on_main) ? seen.first_on_main : "none");
	/* Enough went by for "none on the main thread" to mean something,
	 * including the transaction's own statements. */
	g_assert_cmpint(seen.sent, >=, 10);
	g_assert_true(seen.saw_begin);
	g_assert_true(seen.saw_commit);
	g_assert_true(seen.saw_rollback);
	g_assert_cmpstr(seen.first_on_main, ==, NULL);
	g_assert_cmpint(seen.on_main, ==, 0);

	g_free(seen.first_on_main);
	g_mutex_clear(&seen.lock);
}

/*
 * An in-memory database is one shared memdb database, not a private
 * ":memory:" one per connection: a second connection the same process
 * opens on its engine sees the rows the first wrote. A second in-memory
 * VentureDatabase is still a database of its own.
 */
static void
test_database_memory_connections_share_rows(void)
{
	g_autoptr(VentureDatabase) database = NULL;
	g_autoptr(VentureDatabase) other = NULL;
	g_autoptr(OrmConnection) second = NULL;
	g_autoptr(OrmResult) rows = NULL;
	g_autoptr(OrmResult) missing = NULL;
	g_autoptr(GError) error = NULL;

	database = venture_database_new("sqlite://:memory:", &error);
	g_assert_no_error(error);
	g_assert_true(venture_database_execute(database,
		"CREATE TABLE shared_rows (value INTEGER)", NULL, &error));
	g_assert_true(venture_database_execute(database,
		"INSERT INTO shared_rows (value) VALUES (41), (42)", NULL, &error));
	g_assert_no_error(error);

	{
		g_autoptr(VentureDatabaseTurn) writer_turn = venture_database_lock_scope(database);
		g_assert_nonnull(writer_turn);
		second = orm_engine_connect(orm_connection_get_engine(
			venture_database_get_connection(database)), &error);
	}
	g_assert_no_error(error);
	g_assert_nonnull(second);
	rows = orm_connection_query(second,
		"SELECT COUNT(*), MAX(value) FROM shared_rows", &error);
	g_assert_no_error(error);
	g_assert_true(orm_result_next(rows));
	g_assert_cmpint(orm_row_get_integer(orm_result_get_row(rows), 0), ==, 2);
	g_assert_cmpint(orm_row_get_integer(orm_result_get_row(rows), 1), ==, 42);
	g_clear_object(&rows);

	/* And the other way round: a write on the second is read by the first. */
	g_assert_true(orm_connection_execute(second,
		"INSERT INTO shared_rows (value) VALUES (43)", &error));
	g_assert_no_error(error);
	rows = venture_database_query_raw(database,
		"SELECT COUNT(*) FROM shared_rows", NULL, &error);
	g_assert_no_error(error);
	g_assert_true(orm_result_next(rows));
	g_assert_cmpint(orm_row_get_integer(orm_result_get_row(rows), 0), ==, 3);
	orm_connection_close(second);

	/* Two in-memory databases are not one. */
	other = venture_database_new("sqlite://:memory:", &error);
	g_assert_no_error(error);
	missing = venture_database_query_raw(other, "SELECT COUNT(*) FROM shared_rows",
	                                     NULL, &error);
	g_assert_null(missing);
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_DATABASE);
}

/* --- Schema evolution ---------------------------------------------------- */

static void
test_database_adds_missing_columns(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(GHashTable) columns = NULL;
	g_autoptr(GError) error = NULL;

	/* Simulate a table created before a field existed. */
	g_assert_true(venture_database_execute(fixture->database,
		"ALTER TABLE ventures DROP COLUMN \"color\"", NULL, &error));
	g_assert_no_error(error);

	{
		g_autoptr(VentureDatabaseTurn) writer_turn = venture_database_lock_scope(fixture->database);
		g_assert_nonnull(writer_turn);
		g_assert_true(venture_schema_create_table(
			venture_database_get_connection(fixture->database),
			VENTURE_TYPE_VENTURE, &error));
	}
	g_assert_no_error(error);

	{
		g_autoptr(VentureDatabaseTurn) writer_turn = venture_database_lock_scope(fixture->database);
		g_assert_nonnull(writer_turn);
		/* Adding a field must be a non-event: the column appears on next
		 * startup and nothing has to be migrated by hand. */
		columns = venture_schema_get_existing_columns(
			venture_database_get_connection(fixture->database), "ventures",
			&error);
	}
	g_assert_true(g_hash_table_contains(columns, "color"));
}

/*
 * The database password comes from the environment, never from the
 * configuration file -- that is what database.password_env is for. These
 * check the URI that gets built, because that is the thing handed to the
 * driver; the error message deliberately shows a redacted one.
 */
static void
test_database_uri_takes_password_from_environment(void)
{
	g_autoptr(VentureConfig) config = NULL;
	g_autofree gchar *uri = NULL;

	config = venture_config_new();
	g_object_set(config,
	             "database-uri", "postgres://venture@db.internal:5432/venture",
	             "database-password-env", "VENTURE_TEST_DB_PASSWORD",
	             NULL);

	g_setenv("VENTURE_TEST_DB_PASSWORD", "s3cr3t", TRUE);

	uri = venture_database_build_uri(config);

	g_assert_cmpstr(uri, ==,
	                "postgres://venture:s3cr3t@db.internal:5432/venture");

	g_unsetenv("VENTURE_TEST_DB_PASSWORD");
}

static void
test_database_uri_keeps_an_explicit_password(void)
{
	g_autoptr(VentureConfig) config = NULL;
	g_autofree gchar *uri = NULL;

	config = venture_config_new();
	g_object_set(config,
	             "database-uri", "postgres://venture:spelled-out@db/venture",
	             "database-password-env", "VENTURE_TEST_DB_PASSWORD",
	             NULL);

	g_setenv("VENTURE_TEST_DB_PASSWORD", "from-the-environment", TRUE);

	uri = venture_database_build_uri(config);

	/* Someone who spelled a password out is not overridden by a stray
	 * variable in their environment. */
	g_assert_cmpstr(uri, ==, "postgres://venture:spelled-out@db/venture");

	g_unsetenv("VENTURE_TEST_DB_PASSWORD");
}

static void
test_database_uri_escapes_the_password(void)
{
	g_autoptr(VentureConfig) config = NULL;
	g_autofree gchar *uri = NULL;

	config = venture_config_new();
	g_object_set(config,
	             "database-uri", "postgres://venture@db/venture",
	             "database-password-env", "VENTURE_TEST_DB_PASSWORD",
	             NULL);

	/* `openssl rand -base64` produces these routinely, and all three are
	 * structural in a URI. */
	g_setenv("VENTURE_TEST_DB_PASSWORD", "a/b+c@d", TRUE);

	uri = venture_database_build_uri(config);

	g_assert_cmpstr(uri, ==, "postgres://venture:a%2Fb%2Bc%40d@db/venture");

	g_unsetenv("VENTURE_TEST_DB_PASSWORD");
}

static void
test_database_uri_needs_a_user_to_attach_a_password_to(void)
{
	g_autoptr(VentureConfig) config = NULL;
	g_autofree gchar *uri = NULL;

	config = venture_config_new();
	g_object_set(config, "database-uri", "postgres://db/venture",
	             "database-password-env", "VENTURE_TEST_DB_PASSWORD", NULL);

	g_setenv("VENTURE_TEST_DB_PASSWORD", "s3cr3t", TRUE);

	/* With no username there is nobody to authenticate as, and inventing
	 * one would connect as somebody unexpected. */
	uri = venture_database_build_uri(config);
	g_assert_cmpstr(uri, ==, "postgres://db/venture");

	g_unsetenv("VENTURE_TEST_DB_PASSWORD");
}

static void
test_database_sqlite_ignores_the_password(void)
{
	g_autoptr(VentureConfig) config = NULL;
	g_autoptr(VentureDatabase) database = NULL;
	g_autoptr(GError) error = NULL;

	config = venture_config_new();
	g_object_set(config, "database-uri", "sqlite://:memory:",
	             "database-password-env", "VENTURE_TEST_DB_PASSWORD", NULL);

	g_setenv("VENTURE_TEST_DB_PASSWORD", "irrelevant", TRUE);

	/* SQLite has no authority to rewrite, and mangling the path would
	 * turn a working default into a broken one. */
	database = venture_database_new_for_config(config, &error);

	g_assert_no_error(error);
	g_assert_nonnull(database);

	g_unsetenv("VENTURE_TEST_DB_PASSWORD");
}

static void
test_database_error_message_hides_the_password(void)
{
	g_autoptr(VentureConfig) config = NULL;
	g_autoptr(VentureDatabase) database = NULL;
	g_autoptr(GError) error = NULL;

	config = venture_config_new();
	g_object_set(config,
	             "database-uri", "postgres://venture@127.0.0.1:1/venture",
	             "database-password-env", "VENTURE_TEST_DB_PASSWORD",
	             NULL);

	g_setenv("VENTURE_TEST_DB_PASSWORD", "sup3rs3cret", TRUE);

	database = venture_database_new_for_config(config, &error);

	/*
	 * A refused connection is the moment the URI gets printed, and the
	 * moment somebody copies it into a bug report. The password must not
	 * travel with it -- but enough of the URI must survive to be worth
	 * reading.
	 */
	g_assert_null(database);
	g_assert_nonnull(error);
	g_assert_null(g_strstr_len(error->message, -1, "sup3rs3cret"));
	g_assert_nonnull(g_strstr_len(error->message, -1, "127.0.0.1:1/venture"));

	g_unsetenv("VENTURE_TEST_DB_PASSWORD");
}


/*
 * Entities nest, and looking at a parent means looking at everything
 * beneath it. Without that, a business holding a sub-entity shows figures
 * that silently exclude part of itself -- which is worse than showing
 * nothing, because it looks like an answer.
 */
static void
test_database_organization_tree_rolls_up_children(void)
{
	g_autoptr(VentureDatabase) database = NULL;
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GError) error = NULL;
	gint64 tree[2];
	gint64 count;

	database = venture_database_new("sqlite://:memory:", &error);
	g_assert_no_error(error);
	g_assert_true(venture_database_migrate(database,
		venture_entity_registry_get_default(), &error));

	tree[0] = create_organization(database, "Parent", "parent");
	tree[1] = create_organization(database, "Child", "child");

	/* One venture filed against each of two entities. */
	{
		g_autoptr(VentureVenture) parent_record = NULL;
		g_autoptr(VentureVenture) child_record = NULL;

		parent_record = venture_venture_new();
		g_object_set(parent_record, "name", "Filed against the parent", NULL);
		venture_entity_set_organization_id(VENTURE_ENTITY(parent_record),
		                                   tree[0]);
		g_assert_true(venture_database_save(database,
			VENTURE_ENTITY(parent_record), NULL, &error));

		child_record = venture_venture_new();
		g_object_set(child_record, "name", "Filed against the child", NULL);
		venture_entity_set_organization_id(VENTURE_ENTITY(child_record),
		                                   tree[1]);
		g_assert_true(venture_database_save(database,
			VENTURE_ENTITY(child_record), NULL, &error));
	}

	/* The parent alone sees only its own. */
	query = venture_query_new(VENTURE_TYPE_VENTURE);
	venture_query_set_organization(query, tree[0]);
	g_assert_cmpint(venture_database_count(database, query, &error), ==, 1);

	/* The parent plus its child sees both. */
	{
		g_autoptr(VentureQuery) rolled_up = NULL;

		rolled_up = venture_query_new(VENTURE_TYPE_VENTURE);
		venture_query_set_organization_tree(rolled_up, tree, 2);

		count = venture_database_count(database, rolled_up, &error);
		g_assert_no_error(error);
		g_assert_cmpint(count, ==, 2);
	}

	/* And an unrelated entity still sees neither, so the widening is
	 * scoped rather than a way of turning the filter off. */
	{
		g_autoptr(VentureQuery) elsewhere = NULL;

		elsewhere = venture_query_new(VENTURE_TYPE_VENTURE);
		venture_query_set_organization(elsewhere, 12);

		g_assert_cmpint(venture_database_count(database, elsewhere, &error),
		                ==, 0);
	}
}


/*
 * Moving a record between entities has to persist.
 *
 * A save short-circuits when the diff is empty, so anything the diff cannot
 * see is a field that silently refuses to change: the call returns success,
 * the audit log records nothing, and the row keeps its old value. That is
 * exactly what happened when the entity identifier was mistaken for
 * bookkeeping and excluded from diffing.
 */
static void
test_database_moving_a_record_between_entities_persists(void)
{
	g_autoptr(VentureDatabase) database = NULL;
	g_autoptr(VentureVenture) venture = NULL;
	g_autoptr(VentureEntity) reloaded = NULL;
	g_autoptr(GError) error = NULL;
	gint64 first;
	gint64 second;

	database = venture_database_new("sqlite://:memory:", &error);
	g_assert_no_error(error);
	g_assert_true(venture_database_migrate(database,
		venture_entity_registry_get_default(), &error));

	first = create_organization(database, "First", "first");
	second = create_organization(database, "Second", "second");

	venture = venture_venture_new();
	g_object_set(venture, "name", "Filed against the wrong entity", NULL);
	venture_entity_set_organization_id(VENTURE_ENTITY(venture), first);

	g_assert_true(venture_database_save(database, VENTURE_ENTITY(venture),
	                                    NULL, &error));

	venture_entity_set_organization_id(VENTURE_ENTITY(venture), second);

	g_assert_true(venture_database_save(database, VENTURE_ENTITY(venture),
	                                    NULL, &error));
	g_assert_no_error(error);

	reloaded = venture_database_get(database, VENTURE_TYPE_VENTURE,
	                                venture_entity_get_id(
	                                        VENTURE_ENTITY(venture)),
	                                &error);

	g_assert_nonnull(reloaded);
	g_assert_cmpint(venture_entity_get_organization_id(reloaded), ==, second);
}

static void
test_database_moving_a_record_between_entities_is_audited(void)
{
	g_autoptr(VentureDatabase) database = NULL;
	g_autoptr(VentureVenture) venture = NULL;
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GPtrArray) entries = NULL;
	g_autoptr(GError) error = NULL;
	VentureActor actor;
	gboolean found;
	guint i;

	database = venture_database_new("sqlite://:memory:", &error);
	g_assert_true(venture_database_migrate(database,
		venture_entity_registry_get_default(), &error));

	actor.kind = VENTURE_ACTOR_KIND_USER;
	actor.name = "someone";
	actor.prompt = NULL;
	actor.request_id = NULL;
	actor.approved_by = NULL;

	venture = venture_venture_new();
	g_object_set(venture, "name", "Moved", NULL);
	venture_entity_set_organization_id(VENTURE_ENTITY(venture),
		create_organization(database, "First", "first"));
	g_assert_true(venture_database_save(database, VENTURE_ENTITY(venture),
	                                    &actor, &error));

	venture_entity_set_organization_id(VENTURE_ENTITY(venture),
		create_organization(database, "Second", "second"));
	g_assert_true(venture_database_save(database, VENTURE_ENTITY(venture),
	                                    &actor, &error));

	query = venture_query_new(VENTURE_TYPE_AUDIT_ENTRY);
	venture_query_set_limit(query, 0);
	entries = venture_database_find(database, query, &error);

	g_assert_nonnull(entries);

	/*
	 * Which business a record belongs to is exactly the sort of change
	 * somebody needs to be able to find afterwards -- it moves money
	 * between tax returns.
	 */
	found = FALSE;

	for (i = 0; i < entries->len; i++)
	{
		g_autofree gchar *changes = NULL;

		g_object_get(g_ptr_array_index(entries, i), "diff", &changes, NULL);

		if ((NULL != changes) &&
		    (NULL != g_strstr_len(changes, -1, "organization_id")))
			found = TRUE;
	}

	g_assert_true(found);
}

/* --- Strict mode (VENTURE #98 step 4) --------------------------------------- */

typedef struct
{
	VentureDatabase	*database;
	gboolean	 done;
	gint64		 count;
} StrictProbe;

/* One read through the writer turn: what strict mode looks at. */
static void
strict_probe_count(StrictProbe *probe)
{
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_ORGANIZATION);
	g_autoptr(GError) error = NULL;

	probe->count = venture_database_count(probe->database, query, &error);
	g_assert_no_error(error);
	probe->done = TRUE;
}

static gboolean
strict_probe_idle(gpointer data)
{
	strict_probe_count(data);
	return G_SOURCE_REMOVE;
}

static void
strict_probe_fiber(gpointer data)
{
	strict_probe_count(data);
}

static void
strict_spin(StrictProbe *probe)
{
	gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;

	while (!probe->done && g_get_monotonic_time() < deadline)
		g_main_context_iteration(NULL, TRUE);
	g_assert_true(probe->done);
}

/*
 * Strict mode reports a database call a main-loop dispatch makes on a
 * plain stack -- a g_critical() naming where it came from -- and not the
 * same call from a test body, which is not dispatched.
 */
static void
test_database_strict_reports_a_plain_dispatch(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	StrictProbe probe = { fixture->database, FALSE, 0 };
	guint reports = venture_database_get_strict_reports();

	venture_database_set_strict(VENTURE_DATABASE_STRICT_CRITICAL);

	strict_probe_count(&probe);
	g_assert_cmpuint(venture_database_get_strict_reports(), ==, reports);

	probe.done = FALSE;
	g_test_expect_message("Venture", G_LOG_LEVEL_CRITICAL,
	                      "A database call from a main-loop dispatch outside a fiber*");
	g_idle_add(strict_probe_idle, &probe);
	strict_spin(&probe);
	g_test_assert_expected_messages();

	venture_database_set_strict(VENTURE_DATABASE_STRICT_OFF);
	g_assert_cmpuint(venture_database_get_strict_reports(), ==, reports + 1);
	g_assert_cmpint(probe.count, >=, 1);
}

/* The same call from a fiber is what step 4 makes of every entry point,
 * and strict mode says nothing about it. */
static void
test_database_strict_ignores_a_fiber(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	StrictProbe probe = { fixture->database, FALSE, 0 };
	guint reports = venture_database_get_strict_reports();

	/* As the server does when it starts; the first call wins. */
	venture_fiber_init();
	venture_database_set_strict(VENTURE_DATABASE_STRICT_CRITICAL);
	g_assert_true(venture_fiber_spawn(fixture->database, strict_probe_fiber, &probe, NULL));
	strict_spin(&probe);
	venture_database_set_strict(VENTURE_DATABASE_STRICT_OFF);

	g_assert_cmpuint(venture_database_get_strict_reports(), ==, reports);
	g_assert_cmpint(probe.count, >=, 1);
}

/* In log mode each report is a line in VENTURE_DB_STRICT_LOG: the source
 * that dispatched it and the frames above the database layer, which
 * tools/db-strict-report.sh resolves to function names. */
static void
test_database_strict_log_names_the_call_site(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *directory = g_dir_make_tmp("venture-strict-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(directory, "strict.log", NULL);
	g_autofree gchar *text = NULL;
	g_auto(GStrv) fields = NULL;
	StrictProbe probe = { fixture->database, FALSE, 0 };
	GSource *source;

	g_assert_nonnull(directory);
	g_setenv("VENTURE_DB_STRICT_LOG", path, TRUE);
	venture_database_set_strict(VENTURE_DATABASE_STRICT_LOG);
	source = g_idle_source_new();
	g_source_set_callback(source, strict_probe_idle, &probe, NULL);
	g_source_set_static_name(source, "strict-probe");
	g_source_attach(source, NULL);
	g_source_unref(source);
	strict_spin(&probe);
	venture_database_set_strict(VENTURE_DATABASE_STRICT_OFF);
	g_unsetenv("VENTURE_DB_STRICT_LOG");

	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	g_assert_true(g_str_has_prefix(text, "STRICT\t"));
	fields = g_strsplit(text, "\t", 3);
	g_assert_cmpuint(g_strv_length(fields), ==, 3);
	g_assert_cmpstr(fields[1], ==, "strict-probe");
	g_assert_cmpuint(strlen(fields[2]), >, 1);
	g_assert_cmpint(g_unlink(path), ==, 0);
	g_assert_cmpint(g_rmdir(directory), ==, 0);
}

int
main(
	int	  argc,
	char	**argv
){
	g_test_init(&argc, &argv, NULL);

#define ADD(path, func) \
	g_test_add(path, Fixture, NULL, fixture_set_up, func, fixture_tear_down)

	ADD("/database/migrate-creates-tables", test_database_migrate_creates_tables);
	ADD("/database/migrate-is-idempotent", test_database_migrate_is_idempotent);
	ADD("/database/seeds-chart-of-accounts", test_database_seeds_chart_of_accounts);
	ADD("/database/seeds-tax-categories-conservatively",
	    test_database_seeds_tax_categories_conservatively);

	ADD("/database/statement-delay", test_database_statement_delay);
	ADD("/database/statements-leave-the-main-thread",
	    test_database_statements_leave_the_main_thread);
	g_test_add_func("/database/memory-connections-share-rows",
	                test_database_memory_connections_share_rows);

	ADD("/database/save-and-get", test_database_save_and_get);
	ADD("/database/chat-round-trip", test_database_chat_round_trip);
	ADD("/database/invoice-line-amount", test_database_invoice_line_amount);
	ADD("/database/money-round-trip", test_database_money_round_trip);
	ADD("/database/null-money-stays-null", test_database_null_money_stays_null);
	ADD("/database/timestamp-round-trip", test_database_timestamp_round_trip);
	ADD("/database/get-by-uuid", test_database_get_by_uuid);

	ADD("/database/optimistic-concurrency", test_database_optimistic_concurrency);
	ADD("/database/save-without-changes-is-noop",
	    test_database_save_without_changes_is_noop);
	ADD("/database/validation-blocks-save", test_database_validation_blocks_save);
	ADD("/database/refuses-dangling-reference",
	    test_database_refuses_dangling_reference);
	ADD("/database/refuses-reference-to-deleted-row",
	    test_database_refuses_reference_to_deleted_row);
	ADD("/database/keeps-old-reference-editable",
	    test_database_keeps_old_reference_editable);

	ADD("/database/query-filters", test_database_query_filters);
	ADD("/database/empty-filter-matches-null-and-blank",
	    test_database_empty_filter_matches_null_and_blank);
	ADD("/database/empty-find-returns-an-owned-array",
	    test_database_empty_find_returns_an_owned_array);
	ADD("/database/counts-by-enum-column",
	    test_database_counts_by_enum_column);
	ADD("/database/rejects-an-ordinal-outside-the-enum",
	    test_database_rejects_an_ordinal_outside_the_enum);
	ADD("/database/integer-columns-stay-numeric",
	    test_database_integer_columns_stay_numeric);
	ADD("/database/query-rejects-unknown-field",
	    test_database_query_rejects_unknown_field);
	ADD("/database/query-value-is-never-interpolated",
	    test_database_query_value_is_never_interpolated);
	ADD("/database/query-in-operator", test_database_query_in_operator);
	ADD("/database/query-search", test_database_query_search);
	ADD("/database/query-search-escapes-percent", test_database_query_search_escapes_percent);
	ADD("/database/query-search-escapes-underscore", test_database_query_search_escapes_underscore);
	ADD("/database/query-search-escapes-backslash", test_database_query_search_escapes_backslash);
	ADD("/database/query-paging-is-stable", test_database_query_paging_is_stable);
	ADD("/database/query-organization-scope",
	    test_database_query_organization_scope);
	ADD("/database/query-date-range-is-half-open",
	    test_database_query_date_range_is_half_open);
	ADD("/database/query-date-range-counts-fractions",
	    test_database_query_date_range_counts_fractions);
	ADD("/database/query-refuses-sensitive-fields", test_database_query_refuses_sensitive_fields);
	ADD("/database/query-json-string-values", test_database_query_json_string_values);
	ADD("/database/query-from-json", test_database_query_from_json);
	ADD("/database/query-json-rejects-bad-operator",
	    test_database_query_json_rejects_bad_operator);

	ADD("/database/soft-delete-hides-but-keeps",
	    test_database_soft_delete_hides_but_keeps);
	ADD("/database/restore", test_database_restore);
	ADD("/database/purge-removes-row", test_database_purge_removes_row);

	ADD("/database/writes-audit-entries", test_database_writes_audit_entries);
	ADD("/database/audit-records-diff", test_database_audit_records_diff);
	ADD("/database/token-name-audit", test_database_token_name_audit);

	ADD("/database/ledger-balanced-transaction",
	    test_database_ledger_balanced_transaction);
	ADD("/database/ledger-rejects-unbalanced",
	    test_database_ledger_rejects_unbalanced);

	ADD("/database/sum-money", test_database_sum_money);
	ADD("/database/sum-money-empty-is-zero", test_database_sum_money_empty_is_zero);

	ADD("/database/transaction-rollback", test_database_transaction_rollback);
	ADD("/database/transaction-commit", test_database_transaction_commit);
	g_test_add_func("/database/run-on-writer-holds-the-turn",
	                test_database_run_on_writer_holds_the_turn);
	ADD("/database/nested-transaction-releases-the-lock",
	    test_database_nested_transaction_releases_the_lock);
	ADD("/database/unmatched-commit-is-a-no-op",
	    test_database_unmatched_commit_is_a_no_op);
	ADD("/database/inner-rollback-fails-the-outer-commit",
	    test_database_inner_rollback_fails_the_outer_commit);

	ADD("/database/adds-missing-columns", test_database_adds_missing_columns);

	/* Last: the fiber case sets fibers up for the rest of the process. */
	ADD("/database/strict/reports-a-plain-dispatch", test_database_strict_reports_a_plain_dispatch);
	ADD("/database/strict/log-names-the-call-site", test_database_strict_log_names_the_call_site);
	ADD("/database/strict/ignores-a-fiber", test_database_strict_ignores_a_fiber);

	g_test_add_func("/database/moving-a-record-between-entities-persists",
	                test_database_moving_a_record_between_entities_persists);
	g_test_add_func("/database/moving-a-record-between-entities-is-audited",
	                test_database_moving_a_record_between_entities_is_audited);
	g_test_add_func("/database/organization-tree-rolls-up-children",
	                test_database_organization_tree_rolls_up_children);
	g_test_add_func("/database/uri-takes-password-from-environment",
	                test_database_uri_takes_password_from_environment);
	g_test_add_func("/database/uri-keeps-an-explicit-password",
	                test_database_uri_keeps_an_explicit_password);
	g_test_add_func("/database/uri-escapes-the-password",
	                test_database_uri_escapes_the_password);
	g_test_add_func("/database/uri-needs-a-user-to-attach-a-password-to",
	                test_database_uri_needs_a_user_to_attach_a_password_to);
	g_test_add_func("/database/sqlite-ignores-the-password",
	                test_database_sqlite_ignores_the_password);
	g_test_add_func("/database/error-message-hides-the-password",
	                test_database_error_message_hides_the_password);

#undef ADD

	return g_test_run();
}
