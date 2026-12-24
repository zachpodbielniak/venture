/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * test-db-yield.c - Fibers yield on statements (VENTURE #98 step 5)
 *
 * The acceptance tests of docs/architecture.org, "Conversion steps", step
 * 5 and "Tests": a statement sent from a fiber yields while its
 * connection's thread runs it, the fiber keeps the writer turn across
 * that yield, reads without the turn go to read-only connections, and a
 * plain stack still works -- waiting for the turn when it is the loop's
 * outermost caller, answered BUSY when it is dispatched from the loop.
 * Plus the conditions oxpecker set on the step 5 addendum: a turn holder
 * reads its own writes, a committed row is seen on a read connection,
 * find_each() builds in chunks and keeps its visibility when its callback
 * writes.
 *
 * Each case runs where it matters on file SQLite and on the shared
 * in-memory database; PostgreSQL through VENTURE_TEST_DB where the case
 * opens its database with test_database().
 */
#include <venture.h>
#include <libsoup/soup.h>
#include <string.h>

#include "venture-test-util.h"
#include "venture-test-fiber.h"
#include "db/venture-database-test-private.h"
#include "db/venture-database-context-private.h"

/* --- Databases ------------------------------------------------------------ */

typedef struct
{
	gchar		*directory;
	VentureDatabase	*database;
} TestDb;

/* A migrated database: file SQLite in a temporary directory, or the shared
 * in-memory one, with @readers read connections (0: none). */
static void
test_db_open(TestDb *t, gboolean memory, guint readers)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *uri = NULL;

	t->directory = g_dir_make_tmp("venture-db-yield-XXXXXX", NULL);
	uri = memory ? g_strdup("sqlite://:memory:")
	             : g_strdup_printf("sqlite://%s/venture.db", t->directory);
	t->database = venture_database_new(uri, &error);
	g_assert_no_error(error);
	g_assert_true(venture_database_migrate(t->database, venture_entity_registry_get_default(), &error));
	g_assert_no_error(error);
	if (readers > 0)
	{
		g_assert_true(venture_database_enable_parallel_reads(t->database, readers, &error));
		g_assert_no_error(error);
	}
}

static void
test_db_close(TestDb *t)
{
	g_clear_object(&t->database);
	venture_test_remove_tree(t->directory);
	g_clear_pointer(&t->directory, g_free);
}

static gint64
make_company(VentureDatabase *db, const gchar *name, const VentureActor *actor)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) company = g_object_new(VENTURE_TYPE_COMPANY, "name", name, NULL);

	g_assert_true(venture_database_save(db, company, actor, &error));
	g_assert_no_error(error);
	return venture_entity_get_id(company);
}

/* How many companies are called @name, as the calling stack reads them. */
static gint64
count_named(VentureDatabase *db, const gchar *name)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_COMPANY);
	g_autoptr(GPtrArray) values = g_ptr_array_new_with_free_func(g_free);
	gint64 count;

	g_ptr_array_add(values, g_strdup(name));
	g_assert_true(venture_query_add_filter(query, "name", VENTURE_FILTER_OP_EQ, values, &error));
	count = venture_database_count(db, query, &error);
	g_assert_no_error(error);
	return count;
}

/* 1 when the calling stack's read reaches a read connection, 0 the writer. */
static gint64
read_lands_on_reader(VentureDatabase *db)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(OrmResult) result = NULL;

	result = venture_database_query_raw(db, "SELECT query_only FROM pragma_query_only", NULL, &error);
	g_assert_no_error(error);
	g_assert_true(orm_result_next(result));
	return orm_row_get_integer(orm_result_get_row(result), 0);
}

/* Runs @func on a new fiber, started now; @done is set when it returns. */
typedef struct
{
	VentureTestFiberFunc	 func;
	gpointer		 data;
	gboolean		 done;
} Started;

static void
started_run(gpointer data)
{
	Started *s = data;

	s->func(s->data);
}

static void
started_done(gpointer data)
{
	((Started *)data)->done = TRUE;
}

static void
start_fiber(Started *s, VentureTestFiberFunc func, gpointer data)
{
	VentureFiber *fiber;

	venture_fiber_init();
	s->func = func;
	s->data = data;
	s->done = FALSE;
	fiber = venture_fiber_new(started_run, started_done, NULL, s);
	g_assert_nonnull(fiber);
	venture_fiber_wake(fiber);
}

static void
iterate_until(gboolean *flag, gint seconds)
{
	gint64 deadline = g_get_monotonic_time() + seconds * G_TIME_SPAN_SECOND;

	while (!*flag && g_get_monotonic_time() < deadline)
		g_main_context_iteration(NULL, TRUE);
	g_assert_true(*flag);
}

/* --- Transaction isolation -------------------------------------------------- */

typedef struct
{
	VentureDatabase	*db;
	gboolean	 a_written;
	gboolean	 b_saw_uncommitted;
	gboolean	 b_saved;
	gboolean	 a_rolled_back;
	gboolean	 nested_joined;
} Isolation;

/* Fiber A: begin, write X, a nested begin that joins, then a slow
 * statement it yields on with the transaction open; then roll back. */
static void
isolation_a(gpointer data)
{
	Isolation *iso = data;
	g_autoptr(GError) error = NULL;

	g_assert_true(venture_database_begin(iso->db, &error));
	make_company(iso->db, "Uncommitted X", NULL);
	g_assert_true(venture_database_begin(iso->db, &error));
	g_assert_true(venture_database_commit(iso->db, &error));
	/* The inner commit only left its level: the outer one is open. */
	iso->nested_joined = venture_database_has_transaction(iso->db);
	iso->a_written = TRUE;
	/* Through the writer (the turn is held), slow, and yielded on. */
	g_assert_cmpint(count_named(iso->db, "Uncommitted X"), ==, 1);
	venture_database_rollback(iso->db);
	venture_database_rollback(iso->db);
	iso->a_rolled_back = TRUE;
}

/* Fiber B: read X (committed rows only), then write, which must wait. */
static void
isolation_b(gpointer data)
{
	Isolation *iso = data;

	iso->b_saw_uncommitted = count_named(iso->db, "Uncommitted X") > 0;
	make_company(iso->db, "Written by B", NULL);
	/* B's write could only go once A had ended. */
	g_assert_true(iso->a_rolled_back);
	iso->b_saved = TRUE;
}

/*
 * Breaks if a fiber suspended mid-transaction lets another stack see or
 * join its transaction: B reads while A's write is uncommitted and sees
 * the committed state (no X), B's write waits for the turn until A has
 * rolled back, and a nested begin joins the outer transaction.
 */
static void
test_transaction_isolation(gconstpointer data)
{
	gboolean memory = GPOINTER_TO_INT(data);
	TestDb t = { NULL };
	Isolation iso;
	Started a, b;

	test_db_open(&t, memory, 2);
	memset(&iso, 0, sizeof iso);
	iso.db = t.database;
	venture_database_set_statement_delay_writer_only(t.database, TRUE);
	venture_database_set_statement_delay(t.database, 150);

	start_fiber(&a, isolation_a, &iso);
	iterate_until(&iso.a_written, 10);	/* then parked on its slow count, turn held */
	g_assert_false(a.done);
	start_fiber(&b, isolation_b, &iso);
	if (!memory)
	{
		gint64 deadline = g_get_monotonic_time() + 10 * G_TIME_SPAN_SECOND;

		/* B has read (WAL: beside A's open write) and waits for the
		 * turn A holds. */
		while (0 == venture_database_get_turn_waiters(t.database) && !b.done &&
		       g_get_monotonic_time() < deadline)
			g_main_context_iteration(NULL, TRUE);
		g_assert_cmpuint(venture_database_get_turn_waiters(t.database), ==, 1);
		g_assert_false(a.done);
	}
	/* In memory there is no WAL: B's read waits on its read connection's
	 * thread until A's transaction ends -- the loop stays free, A's row is
	 * never seen -- and B's write follows A's rollback (isolation_b()). */
	iterate_until(&a.done, 20);
	iterate_until(&b.done, 20);

	g_assert_true(iso.nested_joined);
	g_assert_false(iso.b_saw_uncommitted);
	g_assert_true(iso.b_saved);
	venture_database_set_statement_delay(t.database, 0);
	g_assert_cmpint(count_named(t.database, "Uncommitted X"), ==, 0);
	g_assert_cmpint(count_named(t.database, "Written by B"), ==, 1);
	g_assert_cmpint(venture_database_get_turn_depth(t.database), ==, 0);
	test_db_close(&t);
}

/* --- What a turn holder and a committed row read ------------------------- */

typedef struct
{
	VentureDatabase	*db;
	gint64		 own_count;
	gint64		 own_on_reader;
	gint64		 other_count;
} OwnWrites;

/* A request that writes and then reads, holding the turn: it reads on the
 * writer and sees its own uncommitted row. */
static void
own_writes_fiber(gpointer data)
{
	OwnWrites *own = data;
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureDatabaseTurn) turn = venture_database_lock_scope(own->db);

	g_assert_nonnull(turn);
	g_assert_true(venture_database_begin(own->db, &error));
	make_company(own->db, "Own row", NULL);
	own->own_count = count_named(own->db, "Own row");
	own->own_on_reader = read_lands_on_reader(own->db);
	venture_database_rollback(own->db);
}

static void
test_turn_holder_reads_own_writes(gconstpointer data)
{
	TestDb t = { NULL };
	OwnWrites own = { NULL };

	test_db_open(&t, GPOINTER_TO_INT(data), 2);
	own.db = t.database;
	venture_test_on_fiber(own_writes_fiber, &own);
	g_assert_cmpint(own.own_count, ==, 1);
	g_assert_cmpint(own.own_on_reader, ==, 0);
	g_assert_cmpint(count_named(t.database, "Own row"), ==, 0);
	test_db_close(&t);
}

typedef struct
{
	VentureDatabase	*db;
	gint64		 seen;
	gint64		 on_reader;
} Committed;

/* A request that commits, then reads without the turn: on a read
 * connection, and the committed row is there. */
static void
committed_fiber(gpointer data)
{
	Committed *c = data;

	make_company(c->db, "Committed row", NULL);
	g_assert_false(venture_database_turn_is_mine(c->db));
	c->on_reader = read_lands_on_reader(c->db);
	c->seen = count_named(c->db, "Committed row");
}

static void
test_committed_row_on_reader(gconstpointer data)
{
	TestDb t = { NULL };
	Committed c = { NULL };

	test_db_open(&t, GPOINTER_TO_INT(data), 2);
	c.db = t.database;
	venture_test_on_fiber(committed_fiber, &c);
	g_assert_cmpint(c.on_reader, ==, 1);
	g_assert_cmpint(c.seen, ==, 1);
	test_db_close(&t);
}

/* --- Permits and actors across a yield --------------------------------- */

typedef struct
{
	VentureDatabase	*db;
	gboolean	 b_saw_permit;
	gboolean	 a_kept_permit;
	gint64		 a_id;
	gint64		 b_id;
} Permits;

static void
permits_a(gpointer data)
{
	Permits *p = data;
	const VentureActor alice = { VENTURE_ACTOR_KIND_USER, "alice", NULL, NULL, NULL };

	venture_database_permit_set(p->db, VENTURE_DB_PERMIT_CRM_IMPORT_QUIET, GINT_TO_POINTER(1));
	p->a_id = make_company(p->db, "Saved by alice", &alice);	/* yields, slowly */
	p->a_kept_permit = GINT_TO_POINTER(1) ==
		venture_database_permit_get(p->db, VENTURE_DB_PERMIT_CRM_IMPORT_QUIET);
	venture_database_permit_set(p->db, VENTURE_DB_PERMIT_CRM_IMPORT_QUIET, NULL);
}

static void
permits_b(gpointer data)
{
	Permits *p = data;
	const VentureActor bob = { VENTURE_ACTOR_KIND_USER, "bob", NULL, NULL, NULL };

	p->b_saw_permit = NULL != venture_database_permit_get(p->db, VENTURE_DB_PERMIT_CRM_IMPORT_QUIET);
	p->b_id = make_company(p->db, "Saved by bob", &bob);
}

static gchar *
audit_actor_for(VentureDatabase *db, gint64 id)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_AUDIT_ENTRY);
	g_autoptr(GPtrArray) values = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GPtrArray) rows = NULL;
	gchar *actor = NULL;

	g_ptr_array_add(values, g_strdup_printf("%" G_GINT64_FORMAT, id));
	g_assert_true(venture_query_add_filter(query, "target-id", VENTURE_FILTER_OP_EQ, values, &error));
	g_assert_true(venture_query_add_filter_string(query, "target-type", VENTURE_FILTER_OP_EQ, "company", &error));
	g_assert_true(venture_query_add_filter_string(query, "action", VENTURE_FILTER_OP_EQ, "create", &error));
	rows = venture_database_find(db, query, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(rows->len, ==, 1);
	g_object_get(g_ptr_array_index(rows, 0), "actor", &actor, NULL);
	return actor;
}

/*
 * Breaks if a permit one fiber set is seen by another while the first is
 * suspended on a statement, or if an audit entry carries the other
 * request's actor.
 */
static void
test_permits_and_actors(void)
{
	TestDb t = { NULL };
	Permits p = { NULL };
	Started a, b;
	g_autofree gchar *actor_a = NULL;
	g_autofree gchar *actor_b = NULL;

	test_db_open(&t, FALSE, 2);
	p.db = t.database;
	venture_database_set_statement_delay_writer_only(t.database, TRUE);
	venture_database_set_statement_delay(t.database, 20);
	start_fiber(&a, permits_a, &p);
	g_assert_false(a.done);	/* suspended on its first statement */
	start_fiber(&b, permits_b, &p);
	iterate_until(&a.done, 30);
	iterate_until(&b.done, 30);
	venture_database_set_statement_delay(t.database, 0);

	g_assert_false(p.b_saw_permit);
	g_assert_true(p.a_kept_permit);
	actor_a = audit_actor_for(t.database, p.a_id);
	actor_b = audit_actor_for(t.database, p.b_id);
	g_assert_cmpstr(actor_a, ==, "alice");
	g_assert_cmpstr(actor_b, ==, "bob");
	test_db_close(&t);
}

/* --- Plain stacks ------------------------------------------------------- */

typedef struct
{
	VentureDatabase	*db;
	gboolean	 holding;
	gboolean	 release;
} Holder;

/* Holds the turn with a transaction open, parked on its own slow
 * statements, until told to let go. */
static void
holder_fiber(gpointer data)
{
	Holder *h = data;
	g_autoptr(GError) error = NULL;

	g_assert_true(venture_database_begin(h->db, &error));
	h->holding = TRUE;
	while (!h->release)
		(void)count_named(h->db, "nothing");	/* writer: slow, yields */
	g_assert_true(venture_database_commit(h->db, &error));
	h->holding = FALSE;
}

typedef struct
{
	Holder		*holder;
	gboolean	 refused;
	gboolean	 ran;
} Dispatched;

/* A plain stack dispatched from the loop (not a fiber) that writes while
 * a fiber holds the turn: BUSY and a g_critical(). */
static gboolean
dispatched_write(gpointer data)
{
	Dispatched *d = data;
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) company = g_object_new(VENTURE_TYPE_COMPANY, "name", "From a dispatch", NULL);

	g_assert_null(venture_fiber_current());
	g_assert_cmpint(g_main_depth(), >, 0);
	d->refused = !venture_database_save(d->holder->db, company, NULL, &error) &&
		g_error_matches(error, VENTURE_ERROR, VENTURE_ERROR_BUSY);
	d->holder->release = TRUE;
	d->ran = TRUE;
	return G_SOURCE_REMOVE;
}

/*
 * Breaks if a plain stack stopped working or stopped being refused where
 * it must be. Migration and a save and a read with no loop running (start
 * up, a command-line tool) work; a test body -- the loop's outermost
 * caller -- that writes while a fiber holds the turn waits for it, running
 * the loop; one dispatched from the loop is BUSY with a g_critical().
 */
static void
test_plain_stacks(void)
{
	TestDb t = { NULL };
	Holder h = { NULL };
	Dispatched d = { NULL };
	Started holder;

	/* Start-up and a tool: migrate (test_db_open), write and read. */
	test_db_open(&t, FALSE, 2);
	make_company(t.database, "From the command line", NULL);
	g_assert_cmpint(count_named(t.database, "From the command line"), ==, 1);

	/* The outermost caller waits, running the loop. */
	venture_database_set_statement_delay_writer_only(t.database, TRUE);
	venture_database_set_statement_delay(t.database, 20);
	h.db = t.database;
	start_fiber(&holder, holder_fiber, &h);
	iterate_until(&h.holding, 10);	/* its BEGIN yields first */
	h.release = TRUE;
	make_company(t.database, "After the holder", NULL);
	g_assert_true(holder.done);

	/* A dispatch is refused. */
	h.release = FALSE;
	start_fiber(&holder, holder_fiber, &h);
	iterate_until(&h.holding, 10);	/* its BEGIN yields first */
	d.holder = &h;
	g_test_expect_message("Venture", G_LOG_LEVEL_CRITICAL, "*writer turn is held by another fiber*");
	g_idle_add(dispatched_write, &d);
	iterate_until(&d.ran, 10);
	g_test_assert_expected_messages();
	g_assert_true(d.refused);
	iterate_until(&holder.done, 10);
	venture_database_set_statement_delay(t.database, 0);
	g_assert_cmpint(count_named(t.database, "From a dispatch"), ==, 0);
	test_db_close(&t);
}

/* --- find_each() in chunks ------------------------------------------------ */

typedef struct
{
	guint	 seen;
	guint	 stop_after;
} Walk;

static gboolean
walk_count(VentureEntity *entity, gpointer data)
{
	Walk *w = data;

	(void)entity;
	w->seen++;
	return w->seen < w->stop_after;
}

static void
seed_walk(VentureDatabase *db, guint n)
{
	g_autoptr(GError) error = NULL;
	guint i;

	g_assert_true(venture_database_begin(db, &error));
	for (i = 0; i < n; i++)
	{
		g_autofree gchar *name = g_strdup_printf("Walk %03u", i);

		make_company(db, name, NULL);
	}
	g_assert_true(venture_database_commit(db, &error));
}

/* Breaks if a walk that stops early has built more than one chunk past
 * where it stopped (256 rows, VENTURE_DATABASE_BUILD_CHUNK). */
static void
test_find_each_stops_within_a_chunk(void)
{
	TestDb t = { NULL };
	g_autoptr(GError) error = NULL;
	guint stops[] = { 10, 300 };
	guint i;

	test_db_open(&t, FALSE, 2);
	seed_walk(t.database, 600);
	for (i = 0; i < G_N_ELEMENTS(stops); i++)
	{
		g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_COMPANY);
		Walk w = { 0, stops[i] };
		guint64 before = venture_database_get_records_built_off_main();
		guint64 built;

		g_assert_true(venture_database_find_each(t.database, query, walk_count, &w, &error));
		g_assert_no_error(error);
		built = venture_database_get_records_built_off_main() - before;
		g_assert_cmpuint(w.seen, ==, stops[i]);
		g_test_message("stopped at %u, built %" G_GUINT64_FORMAT, stops[i], built);
		g_assert_cmpuint(built, >=, stops[i]);
		g_assert_cmpuint(built, <=, ((stops[i] + 255) / 256) * 256);
		g_assert_cmpuint(built - stops[i], <, 256);
	}
	test_db_close(&t);
}

typedef struct
{
	VentureDatabase	*db;
	gint64		 target;
	guint		 seen;
	gchar		*target_name_seen;
	gboolean	 wrote;
} WalkWrite;

/* At the fifth row, take the turn and rename a row the walk reaches
 * later, in another chunk. */
static gboolean
walk_write(VentureEntity *entity, gpointer data)
{
	WalkWrite *w = data;

	w->seen++;
	if (5 == w->seen)
	{
		g_autoptr(GError) error = NULL;
		g_autoptr(VentureDatabaseTurn) turn = venture_database_lock_scope(w->db);
		g_autoptr(VentureEntity) target = venture_database_get(w->db, VENTURE_TYPE_COMPANY, w->target, &error);

		g_assert_nonnull(target);
		g_object_set(target, "name", "Renamed mid-walk", NULL);
		g_assert_true(venture_database_save(w->db, target, NULL, &error));
		g_assert_no_error(error);
		w->wrote = TRUE;
	}
	if (venture_entity_get_id(entity) == w->target)
		g_object_get(entity, "name", &w->target_name_seen, NULL);
	return TRUE;
}

static void
walk_write_fiber(gpointer data)
{
	WalkWrite *w = data;
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_COMPANY);

	g_assert_true(venture_query_add_order(query, "id", VENTURE_SORT_ASCENDING, &error));
	g_assert_true(venture_database_find_each(w->db, query, walk_write, w, &error));
	g_assert_no_error(error);
}

/*
 * Breaks if a find_each() callback that writes mid-walk changes what the
 * walk's later chunks see. The chunks are built on a read connection's
 * thread from the rows the walk's one query buffered, so the row renamed
 * at the fifth step still arrives, 395 rows later in another chunk, with
 * the name the query read -- as it did before step 5, when every row was
 * buffered by that query too.
 */
static void
test_find_each_write_mid_walk(void)
{
	TestDb t = { NULL };
	WalkWrite w = { NULL };
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) after = NULL;
	g_autofree gchar *name_after = NULL;

	test_db_open(&t, FALSE, 2);
	seed_walk(t.database, 600);
	w.db = t.database;
	{
		g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_COMPANY);
		g_autoptr(GPtrArray) values = g_ptr_array_new_with_free_func(g_free);
		g_autoptr(VentureEntity) target = NULL;

		g_ptr_array_add(values, g_strdup("Walk 399"));
		g_assert_true(venture_query_add_filter(query, "name", VENTURE_FILTER_OP_EQ, values, &error));
		target = venture_database_find_one(t.database, query, &error);
		g_assert_nonnull(target);
		w.target = venture_entity_get_id(target);
	}
	venture_test_on_fiber(walk_write_fiber, &w);
	g_assert_true(w.wrote);
	g_assert_cmpuint(w.seen, >=, 600);
	g_assert_cmpstr(w.target_name_seen, ==, "Walk 399");
	after = venture_database_get(t.database, VENTURE_TYPE_COMPANY, w.target, &error);
	g_object_get(after, "name", &name_after, NULL);
	g_assert_cmpstr(name_after, ==, "Renamed mid-walk");
	g_free(w.target_name_seen);
	test_db_close(&t);
}

/* --- Through a server ----------------------------------------------------- */


typedef struct
{
	gchar			*directory;
	VentureConfig		*config;
	VentureDatabase		*database;
	VentureContext		*context;
	VentureWebServer	*server;
	gchar			*secret;
	gchar			*host;
	gint64			 company;
} Server;

/* An owner and a token for it. Hosted, the owner is the workspace's
 * bootstrapped administrator: only a member of the workspace is let in. */
static void
seed_owner(VentureDatabase *db, gchar **secret)
{
	g_autoptr(VentureEntity) owner = NULL;
	g_autoptr(VentureApiToken) token = venture_api_token_new();
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_USER);
	g_autoptr(GError) error = NULL;

	g_assert_true(venture_query_add_filter_string(query, "username", VENTURE_FILTER_OP_EQ, "administrator", &error));
	owner = venture_database_find_one(db, query, &error);
	if (NULL == owner)
	{
		owner = g_object_new(VENTURE_TYPE_USER, "username", "owner", "active", TRUE,
			"role", VENTURE_USER_ROLE_OWNER, NULL);
		g_assert_true(venture_database_save(db, owner, NULL, NULL));
	}
	g_object_set(token, "name", "db-yield", "user-id", venture_entity_get_id(owner),
		"role", VENTURE_USER_ROLE_OWNER, NULL);
	*secret = venture_api_token_generate(token);
	g_assert_true(venture_database_save(db, VENTURE_ENTITY(token), NULL, NULL));
}

/*
 * A server on a file database (or, hosted, a workspace of its own named
 * @workspace with its own origin). Its companies are named after @label,
 * so a response can be checked for another's rows by text alone.
 */
static void
server_start(Server *s, const gchar *label, const gchar *workspace, guint concurrency)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *uri = NULL;
	guint i;

	s->directory = g_dir_make_tmp("venture-db-yield-server-XXXXXX", NULL);
	uri = g_strdup_printf("sqlite://%s/venture.db", s->directory);
	s->config = venture_config_new();
	g_object_set(s->config, "state-dir", s->directory, "server-bind-address", "127.0.0.1",
		"server-port", (gint64)0, "server-read-workers", (gint64)4, NULL);
	s->database = venture_database_new(uri, &error);
	g_assert_no_error(error);
	g_assert_true(venture_database_migrate(s->database, venture_entity_registry_get_default(), &error));
	g_assert_no_error(error);
	if (NULL != workspace)
	{
		VentureTenantService *tenant = venture_tenant_service_get(s->database);
		g_autoptr(VentureTenantMaintenance) maintenance = NULL;
		g_autofree gchar *origin = g_strdup_printf("https://%s.example.test", label);

		s->host = g_strdup_printf("%s.example.test", label);
		g_object_set(s->config, "hosted-enabled", TRUE, "hosted-workspace-id", workspace,
			"hosted-origin", origin, "security-password-iterations", (gint64)2000,
			"security-mfa-key-env", "VENTURE_TEST_TENANT_MFA_KEY",
			"hosted-http-concurrency", (gint64)concurrency, NULL);
		g_assert_true(venture_tenant_service_configure(tenant, s->config, &error));
		g_assert_no_error(error);
		g_assert_true(venture_tenant_service_initialize(tenant, &error));
		g_assert_no_error(error);
		g_assert_true(venture_tenant_service_bootstrap_admin(tenant, s->config, "administrator",
			"private-initial-password", FALSE, "Fixture bootstrap", &error));
		g_assert_no_error(error);
		maintenance = venture_tenant_service_enter_maintenance(tenant, "Seed", &error);
		g_assert_no_error(error);
		seed_owner(s->database, &s->secret);
		g_assert_true(venture_tenant_maintenance_finish(maintenance, &error));
		g_assert_no_error(error);
	}
	else
		seed_owner(s->database, &s->secret);
	s->context = venture_context_new(s->config, s->database);
	for (i = 0; i < 20; i++)
	{
		g_autofree gchar *name = g_strdup_printf("Customer of %s %u", label, i);
		g_autoptr(VentureEntity) company = g_object_new(VENTURE_TYPE_COMPANY, "name", name,
			"organization-id", venture_context_get_default_organization_id(s->context), NULL);

		g_assert_true(venture_database_save(s->database, company, NULL, &error));
		g_assert_no_error(error);
		s->company = venture_entity_get_id(company);
	}
	s->server = venture_web_server_new(s->context, &error);
	g_assert_no_error(error);
	g_assert_true(venture_web_server_start(s->server, &error));
	g_assert_no_error(error);
	g_assert_true(venture_database_has_parallel_reads(s->database));
}

static void
server_stop(Server *s)
{
	venture_web_server_stop(s->server);
	g_clear_object(&s->server);
	g_clear_object(&s->context);
	g_clear_object(&s->database);
	g_clear_object(&s->config);
	g_clear_pointer(&s->secret, g_free);
	g_clear_pointer(&s->host, g_free);
	venture_test_remove_tree(s->directory);
	g_clear_pointer(&s->directory, g_free);
}

typedef struct
{
	SoupMessage	*message;
	GBytes		*body;
	GError		*error;
	gboolean	 done;
	gint64		 started;
	gint64		 took;
} Call;

static void
call_done(GObject *source, GAsyncResult *result, gpointer data)
{
	Call *call = data;

	call->body = soup_session_send_and_read_finish(SOUP_SESSION(source), result, &call->error);
	call->took = g_get_monotonic_time() - call->started;
	call->done = TRUE;
}

static Call *
call_start(SoupSession *session, Server *s, const gchar *method, const gchar *path, const gchar *json)
{
	Call *call = g_new0(Call, 1);
	g_autofree gchar *url = g_strconcat(venture_web_server_get_base_url(s->server), path, NULL);
	g_autofree gchar *bearer = g_strconcat("Bearer ", s->secret, NULL);

	call->message = soup_message_new(method, url);
	soup_message_headers_replace(soup_message_get_request_headers(call->message), "Authorization", bearer);
	if (NULL != s->host)
		soup_message_headers_replace(soup_message_get_request_headers(call->message), "Host", s->host);
	if (NULL != json)
	{
		g_autoptr(GBytes) bytes = g_bytes_new(json, strlen(json));
		soup_message_set_request_body_from_bytes(call->message, "application/json", bytes);
	}
	call->started = g_get_monotonic_time();
	soup_session_send_and_read_async(session, call->message, G_PRIORITY_DEFAULT, NULL, call_done, call);
	return call;
}

static void
call_free(Call *call)
{
	g_clear_object(&call->message);
	g_clear_pointer(&call->body, g_bytes_unref);
	g_clear_error(&call->error);
	g_free(call);
}

static gchar *
call_text(Call *call)
{
	gsize size = 0;
	const gchar *data;

	g_assert_no_error(call->error);
	data = g_bytes_get_data(call->body, &size);
	return g_strndup(data, size);
}

/*
 * The two reads test_loop_answers() makes while the POST is in flight,
 * asked from a timer 20 ms after the POST was sent. Their time is counted
 * from when they were due, not from when the loop got round to sending
 * them: the client shares the server's loop here, and a loop held by the
 * POST would otherwise hide its own delay.
 */
typedef struct
{
	SoupSession	*session;
	Server		*server;
	const gchar	*record;
	gint64		 due;
	Call		*health;
	Call		*get;
} Ask;

static gboolean
ask_now(gpointer data)
{
	Ask *ask = data;

	ask->health = call_start(ask->session, ask->server, "GET", "/api/v1/health", NULL);
	ask->get = call_start(ask->session, ask->server, "GET", ask->record, NULL);
	ask->health->started = ask->due;
	ask->get->started = ask->due;
	return G_SOURCE_REMOVE;
}

/*
 * The acceptance test the design names first. Breaks -- and on 71b44a91
 * does -- if a slow write holds the loop: with every writer statement
 * 50 ms slow, a POST that sends at least ten statements is in flight,
 * and GET /api/v1/health and GET /api/v1/company/:id, due 20 ms after it,
 * must each be answered within 100 ms of being due, before the POST ends. The POST must itself take at least
 * ten delays, so a delay that stopped applying fails it too.
 */
static void
test_loop_answers(void)
{
	Server s = { NULL };
	g_autoptr(SoupSession) session = soup_session_new_with_options("timeout", 60, "max-conns-per-host", 8, NULL);
	g_autofree gchar *record = NULL;
	Call *post;
	Call *health;
	Call *get;
	guint64 yields;

	server_start(&s, "loop", NULL, 0);
	record = g_strdup_printf("/api/v1/company/%" G_GINT64_FORMAT, s.company);
	/* Warm the connections and the token cache first. */
	{
		Call *warm = call_start(session, &s, "GET", record, NULL);

		iterate_until(&warm->done, 30);
		g_assert_cmpuint(soup_message_get_status(warm->message), ==, 200);
		call_free(warm);
	}
	venture_database_set_statement_delay_writer_only(s.database, TRUE);
	venture_database_set_statement_delay(s.database, 50);
	yields = venture_database_get_statement_yields();

	post = call_start(session, &s, "POST", "/api/v1/company", "{\"name\":\"Slow write\"}");
	{
		Ask ask = { session, &s, record, 0, NULL, NULL };

		ask.due = g_get_monotonic_time() + 20 * G_TIME_SPAN_MILLISECOND;
		g_timeout_add(20, ask_now, &ask);
		while (NULL == ask.health)
			g_main_context_iteration(NULL, TRUE);
		health = ask.health;
		get = ask.get;
	}
	iterate_until(&health->done, 30);
	iterate_until(&get->done, 30);
	g_test_message("health %" G_GINT64_FORMAT " ms, record %" G_GINT64_FORMAT " ms, POST still in flight: %s",
		health->took / 1000, get->took / 1000, post->done ? "no" : "yes");
	g_assert_cmpuint(soup_message_get_status(health->message), ==, 200);
	g_assert_cmpuint(soup_message_get_status(get->message), ==, 200);
	if (health->took >= 100 * G_TIME_SPAN_MILLISECOND || get->took >= 100 * G_TIME_SPAN_MILLISECOND)
		g_error("the loop did not answer while a slow POST was in flight: health %" G_GINT64_FORMAT
		        " ms, record %" G_GINT64_FORMAT " ms", health->took / 1000, get->took / 1000);
	/* And they were answered beside the POST, not after it. */
	g_assert_false(post->done);

	iterate_until(&post->done, 60);
	g_assert_cmpuint(soup_message_get_status(post->message), ==, 201);
	g_test_message("POST took %" G_GINT64_FORMAT " ms, %u statements yielded",
		post->took / 1000, venture_database_get_statement_yields() - (guint)yields);
	/* At least ten slow statements, each yielded on. */
	g_assert_cmpint(post->took, >=, 10 * 50 * G_TIME_SPAN_MILLISECOND);
	g_assert_cmpuint(venture_database_get_statement_yields() - (guint)yields, >=, 10);
	venture_database_set_statement_delay(s.database, 0);

	call_free(post);
	call_free(health);
	call_free(get);
	server_stop(&s);
}

/*
 * Breaks if concurrent writers interleave: twenty PATCHes of one record
 * at once, each reading it and saving it with the version it read, must
 * all succeed (no CONFLICT one-at-a-time would not give), leave the
 * version twenty higher, and leave twenty update entries in its audit
 * trail. Every writer statement is slow, so each request yields many
 * times inside its read-modify-write; a turn given up across a statement
 * yield lets two requests read the same version and one of them fails.
 */
static void
test_writes_keep_order(void)
{
	Server s = { NULL };
	g_autoptr(SoupSession) session = soup_session_new_with_options("timeout", 60, "max-conns-per-host", 32, NULL);
	g_autoptr(GPtrArray) calls = g_ptr_array_new_with_free_func((GDestroyNotify)call_free);
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) before = NULL;
	g_autoptr(VentureEntity) after = NULL;
	g_autofree gchar *path = NULL;
	gint64 version_before;
	guint i;

	server_start(&s, "order", NULL, 0);
	before = venture_database_get(s.database, VENTURE_TYPE_COMPANY, s.company, &error);
	version_before = venture_entity_get_version(before);
	path = g_strdup_printf("/api/v1/company/%" G_GINT64_FORMAT, s.company);
	venture_database_set_statement_delay_writer_only(s.database, TRUE);
	venture_database_set_statement_delay(s.database, 3);
	for (i = 0; i < 20; i++)
	{
		g_autofree gchar *json = g_strdup_printf("{\"name\":\"Order %02u\"}", i);

		g_ptr_array_add(calls, call_start(session, &s, "PATCH", path, json));
	}
	for (i = 0; i < calls->len; i++)
	{
		Call *call = g_ptr_array_index(calls, i);

		iterate_until(&call->done, 60);
	}
	venture_database_set_statement_delay(s.database, 0);
	for (i = 0; i < calls->len; i++)
	{
		Call *call = g_ptr_array_index(calls, i);
		g_autofree gchar *text = call_text(call);

		if (200 != soup_message_get_status(call->message))
			g_error("PATCH %u: %u %.300s", i, soup_message_get_status(call->message), text);
	}
	after = venture_database_get(s.database, VENTURE_TYPE_COMPANY, s.company, &error);
	g_assert_cmpint(venture_entity_get_version(after), ==, version_before + 20);
	{
		g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_AUDIT_ENTRY);
		g_autoptr(GPtrArray) values = g_ptr_array_new_with_free_func(g_free);
		g_autoptr(GPtrArray) actions = g_ptr_array_new_with_free_func(g_free);
		g_autoptr(GPtrArray) types = g_ptr_array_new_with_free_func(g_free);
		gint64 updates;

		g_ptr_array_add(values, g_strdup_printf("%" G_GINT64_FORMAT, s.company));
		g_ptr_array_add(actions, g_strdup("update"));
		g_ptr_array_add(types, g_strdup("company"));
		g_assert_true(venture_query_add_filter(query, "target-id", VENTURE_FILTER_OP_EQ, values, &error));
		g_assert_true(venture_query_add_filter(query, "action", VENTURE_FILTER_OP_EQ, actions, &error));
		g_assert_true(venture_query_add_filter(query, "target-type", VENTURE_FILTER_OP_EQ, types, &error));
		updates = venture_database_count(s.database, query, &error);
		g_assert_no_error(error);
		g_assert_cmpint(updates, ==, 20);
	}
	server_stop(&s);
}

/*
 * Holds the admitted request inside its handler, at a point the test
 * controls (VENTURE #364). The test used to make that request slow (a
 * 100 ms statement delay) and wait for the writer turn to be taken, on the
 * belief that a held turn meant an admitted request. It does not: the
 * hosted preflight authenticates before admission, and authenticating
 * records the token's use -- a write, which takes the turn. The second
 * request, reading the token before that write committed, then wanted the
 * turn for the same write; when it got it only after the first request's
 * POST had taken the turn eagerly, it waited out the whole POST, reached
 * admission after the count had gone back, and was admitted: 200, not
 * 429. Under load that ordering came up about one run in four.
 *
 * So the hold is on the INSERT of the company itself, which only the
 * handler -- after admission -- sends. By then the first request's token
 * write has committed, so the second request reads a token used a moment
 * ago, writes nothing, and goes straight to admission.
 */
typedef struct
{
	GMutex		 lock;
	GCond		 cond;
	gboolean	 armed;
	gboolean	 reached;	/* the handler's INSERT is held */
	gboolean	 on_main;	/* it came on the main thread: cannot hold */
	gboolean	 released;
} AdmittedHold;

/* Bound on the hold, so a broken run fails instead of hanging. */
#define ADMITTED_HOLD_US (30 * G_USEC_PER_SEC)

/* Statement hook, on the thread that sends the statement. It never calls
 * into the database; it parks that thread until the test lets go. */
static void
hold_admitted_insert(VentureDatabase *database, const gchar *sql, gpointer data)
{
	AdmittedHold *hold = data;
	gint64 deadline;

	(void)database;
	if (!g_str_has_prefix(sql, "INSERT INTO \"companies\""))
		return;
	g_mutex_lock(&hold->lock);
	if (!hold->armed)
	{
		g_mutex_unlock(&hold->lock);
		return;
	}
	hold->armed = FALSE;
	if (g_main_context_is_owner(g_main_context_default()))
	{
		/* Waiting here would stop the loop the test needs. */
		hold->on_main = TRUE;
		g_mutex_unlock(&hold->lock);
		return;
	}
	hold->reached = TRUE;
	g_cond_broadcast(&hold->cond);
	deadline = g_get_monotonic_time() + ADMITTED_HOLD_US;
	while (!hold->released)
		if (!g_cond_wait_until(&hold->cond, &hold->lock, deadline))
			break;
	g_mutex_unlock(&hold->lock);
}

static gboolean
admitted_hold_reached(AdmittedHold *hold)
{
	gboolean reached;

	g_mutex_lock(&hold->lock);
	reached = hold->reached;
	g_mutex_unlock(&hold->lock);
	return reached;
}

static void
admitted_hold_release(AdmittedHold *hold)
{
	g_mutex_lock(&hold->lock);
	hold->released = TRUE;
	g_cond_broadcast(&hold->cond);
	g_mutex_unlock(&hold->lock);
}

/*
 * Breaks if hosted mode lost its isolation or its admission with readers
 * in it. Two workspaces, each a server and a database of its own in this
 * process, are read at once: each list holds only its own twenty
 * customers. With a third workspace's concurrency at one, a second request
 * while a first is admitted -- held in its handler -- is refused (429), and
 * once both are answered the next is admitted again: the count went back.
 */
static void
test_hosted(void)
{
	Server a = { NULL };
	Server b = { NULL };
	g_autoptr(SoupSession) session = soup_session_new_with_options("timeout", 60, "max-conns-per-host", 32, NULL);
	g_autoptr(GPtrArray) calls = g_ptr_array_new_with_free_func((GDestroyNotify)call_free);
	guint i;

	g_setenv("VENTURE_TEST_TENANT_MFA_KEY", "synthetic-tenant-factor-encryption-fixture", TRUE);
	server_start(&a, "tenant-a", "1b1f2c7e-3a7d-4f6e-9c1a-2d4e8f0a6b13", 64);
	server_start(&b, "tenant-b", "2b1f2c7e-3a7d-4f6e-9c1a-2d4e8f0a6b13", 64);

	/* Isolation, both at once. */
	for (i = 0; i < 20; i++)
		g_ptr_array_add(calls, call_start(session, (0 == i % 2) ? &a : &b, "GET",
			"/api/v1/company?limit=50", NULL));
	for (i = 0; i < calls->len; i++)
	{
		Call *call = g_ptr_array_index(calls, i);
		g_autofree gchar *text = NULL;

		iterate_until(&call->done, 60);
		text = call_text(call);
		if (200 != soup_message_get_status(call->message) ||
		    NULL == strstr(text, "\"total\" : 20") ||
		    NULL != strstr(text, (0 == i % 2) ? "tenant-b" : "tenant-a"))
			g_error("workspace %s: %u %.300s", (0 == i % 2) ? "a" : "b",
			        soup_message_get_status(call->message), text);
	}

	server_stop(&b);
	server_stop(&a);

	/* Admission: one at a time in workspace c. */
	server_start(&b, "tenant-c", "3b1f2c7e-3a7d-4f6e-9c1a-2d4e8f0a6b13", 1);
	{
		AdmittedHold hold;
		Call *slow;
		Call *second;
		Call *third;

		memset(&hold, 0, sizeof hold);
		g_mutex_init(&hold.lock);
		g_cond_init(&hold.cond);
		hold.armed = TRUE;
		venture_database_set_statement_hook(b.database, hold_admitted_insert, &hold);
		slow = call_start(session, &b, "POST", "/api/v1/company", "{\"name\":\"Slow in b\"}");
		{
			gint64 deadline = g_get_monotonic_time() + 10 * G_TIME_SPAN_SECOND;

			while (!admitted_hold_reached(&hold) && !slow->done &&
			       g_get_monotonic_time() < deadline)
				g_main_context_iteration(NULL, TRUE);
		}
		/* The first request is admitted and inside its handler -- not
		 * merely holding the turn, which it also does before admission.
		 * A run that got here any other way fails here, by name, rather
		 * than as a wrong status below. */
		g_assert_false(hold.on_main);
		if (!admitted_hold_reached(&hold))
			g_error("the admitted request never reached its INSERT (done: %d, status %u)",
			        slow->done, soup_message_get_status(slow->message));
		g_assert_false(slow->done);
		second = call_start(session, &b, "GET", "/api/v1/company?limit=1", NULL);
		iterate_until(&second->done, 30);
		g_assert_cmpuint(soup_message_get_status(second->message), ==, 429);
		g_assert_false(slow->done);
		admitted_hold_release(&hold);
		iterate_until(&slow->done, 60);
		venture_database_set_statement_hook(b.database, NULL, NULL);
		g_mutex_clear(&hold.lock);
		g_cond_clear(&hold.cond);
		g_assert_cmpuint(soup_message_get_status(slow->message), ==, 201);
		third = call_start(session, &b, "GET", "/api/v1/company?limit=1", NULL);
		iterate_until(&third->done, 30);
		g_assert_cmpuint(soup_message_get_status(third->message), ==, 200);
		call_free(slow);
		call_free(second);
		call_free(third);
	}

	server_stop(&b);
}

/*
 * A save that posts takes a level of the writer turn around its permit
 * (venture_ledger_save_source()) and must give it back on success as well
 * as on failure. It once did only on failure: every posted save on a plain
 * stack left a level held, and the first fiber after it -- a timer, a
 * request -- waited for the turn forever.
 */
static void
test_posted_save_gives_the_turn_back(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureConfig) config = venture_config_new();
	g_autoptr(VentureContext) context = NULL;
	TestDb t = { NULL, NULL };
	guint i;

	test_db_open(&t, TRUE, 0);
	g_object_set(config, "state-dir", t.directory, NULL);
	context = venture_context_new(config, t.database);
	for (i = 0; i < 2; i++)
	{
		g_autoptr(VentureEntity) sale = venture_entity_registry_create(venture_entity_registry_get_default(), "sale", NULL);

		venture_entity_set_organization_id(sale, venture_context_get_default_organization_id(context));
		g_assert_true(venture_entity_set_field_from_string(sale, "gross", "12.50 USD", &error));
		g_assert_true(venture_entity_set_field_from_string(sale, "occurred-at", "2025-03-04", &error));
		g_object_set(sale, "quantity", (gint64)1, "channel", "direct", NULL);
		g_assert_true(venture_database_save(t.database, sale, NULL, &error));
		g_assert_no_error(error);
		g_assert_cmpint(venture_database_get_turn_depth(t.database), ==, 0);
	}
	g_clear_object(&context);
	test_db_close(&t);
}

/* --- Nothing left behind ------------------------------------------------- */

/* One request's worth of statements: a write on the writer, a count and a
 * page of records, which go to a read connection when there are some. */
static void
idle_fiber(gpointer data)
{
	VentureDatabase *db = data;
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_COMPANY);
	g_autoptr(GPtrArray) records = NULL;

	make_company(db, "Idle again", NULL);
	g_assert_cmpint(count_named(db, "Idle again"), >, 0);
	records = venture_database_find(db, query, &error);
	g_assert_no_error(error);
	g_assert_nonnull(records);
	g_assert_cmpuint(records->len, >, 0);
}

/*
 * Breaks if a statement a fiber yielded for leaves anything allocated once
 * it is over (VENTURE #98 step 5, round 2): its DbYield and the orm-glib
 * task it was queued with kept each other alive, so every request leaked
 * both and the server slowed run over run. Three batches of concurrent
 * fibers, each writing and reading -- with read connections (file and
 * memory) and on the writer alone (server.read_workers = 0): after each
 * one the count of live yielded statements is back where it started, and
 * the batch did yield (or the check would prove nothing).
 */
static void
test_statements_leave_nothing(gconstpointer data)
{
	static const struct
	{
		gboolean	memory;
		guint		readers;
	} shapes[] = { { FALSE, 2 }, { TRUE, 2 }, { FALSE, 0 } };
	guint shape = GPOINTER_TO_UINT(data);
	TestDb t = { NULL };
	gint idle;
	guint batch;

	test_db_open(&t, shapes[shape].memory, shapes[shape].readers);
	idle = venture_database_get_live_statement_yields();
	for (batch = 0; batch < 3; batch++)
	{
		Started fibers[10];
		guint yields = venture_database_get_statement_yields();
		gint64 deadline;
		guint i;

		for (i = 0; i < G_N_ELEMENTS(fibers); i++)
			start_fiber(&fibers[i], idle_fiber, t.database);
		for (i = 0; i < G_N_ELEMENTS(fibers); i++)
			iterate_until(&fibers[i].done, 20);
		g_assert_cmpuint(venture_database_get_statement_yields(), >=, yields + 30);
		/* The last tasks are let go as the loop finishes their callbacks. */
		deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
		while (venture_database_get_live_statement_yields() != idle &&
		       g_get_monotonic_time() < deadline)
			g_main_context_iteration(NULL, FALSE);
		g_assert_cmpint(venture_database_get_live_statement_yields(), ==, idle);
	}
	g_assert_cmpint(venture_database_get_turn_depth(t.database), ==, 0);
	test_db_close(&t);
}

/* --- A read given up (VENTURE #935) ----------------------------------------- */

/* Counts to a number no machine reaches inside the test's patience. */
#define ENDLESS_READ "SELECT count(*) FROM (WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL " \
	"SELECT i + 1 FROM n WHERE i < 100000000000) SELECT i FROM n)"
/* A second or so of work, and an answer to check. */
#define LONG_READ "SELECT count(*) FROM (WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL " \
	"SELECT i + 1 FROM n WHERE i < 3000000) SELECT i FROM n)"

typedef struct
{
	VentureDatabase	*db;
	const gchar	*sql;
	GCancellable	*cancellable;
	gint64		 answer;
	GError		*error;
} GivenUp;

static void
given_up_read(gpointer data)
{
	GivenUp *g = data;
	g_autoptr(OrmResult) result = NULL;

	g_assert_null(venture_database_set_read_cancellable(g->db, g->cancellable));
	result = venture_database_query_raw(g->db, g->sql, NULL, &g->error);
	g_assert_true(venture_database_set_read_cancellable(g->db, NULL) == g->cancellable);
	if (NULL != result && orm_result_next(result))
		g->answer = orm_row_get_integer(orm_result_get_row(result), 0);
}

/* Loop for a while, so the read connection is on its statement. */
static void
iterate_for(guint milliseconds)
{
	gint64 until = g_get_monotonic_time() + milliseconds * G_TIME_SPAN_MILLISECOND;

	while (g_get_monotonic_time() < until)
		if (!g_main_context_iteration(NULL, FALSE))
			g_usleep(500);
}

/*
 * Breaks if a cancelled read runs to its end, if cancelling one that waits
 * in line stops the other request's read its connection is on, or if a
 * read connection is of no use after an interrupt.
 */
static void
test_read_given_up(void)
{
	g_autoptr(GCancellable) running = g_cancellable_new();
	g_autoptr(GCancellable) queued = g_cancellable_new();
	TestDb t;
	GivenUp endless = { NULL, ENDLESS_READ, NULL, 0, NULL };
	GivenUp neighbour = { NULL, LONG_READ, NULL, 0, NULL };
	GivenUp waiting = { NULL, LONG_READ, NULL, 0, NULL };
	Started first, second;
	gint64 deadline;

	/* One read connection, so the second read waits behind the first. */
	test_db_open(&t, FALSE, 1);
	endless.db = neighbour.db = waiting.db = t.database;
	endless.cancellable = running;
	waiting.cancellable = queued;

	start_fiber(&first, given_up_read, &endless);
	iterate_for(50);
	g_assert_false(first.done);
	g_cancellable_cancel(running);
	iterate_until(&first.done, 20);
	g_assert_error(endless.error, VENTURE_ERROR, VENTURE_ERROR_TIMEOUT);

	start_fiber(&first, given_up_read, &neighbour);
	start_fiber(&second, given_up_read, &waiting);
	iterate_for(50);
	g_assert_false(first.done);
	g_cancellable_cancel(queued);
	iterate_until(&first.done, 60);
	iterate_until(&second.done, 60);
	g_assert_no_error(neighbour.error);
	g_assert_cmpint(neighbour.answer, ==, 3000000);
	g_assert_error(waiting.error, VENTURE_ERROR, VENTURE_ERROR_TIMEOUT);
	/* The connection's thread may still hold the last task for a moment
	 * after its answer is in; a leak would hold it for good. */
	deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
	while (venture_database_get_live_statement_yields() != 0 &&
	       g_get_monotonic_time() < deadline)
		g_main_context_iteration(NULL, FALSE);
	g_assert_cmpint(venture_database_get_live_statement_yields(), ==, 0);

	g_clear_error(&endless.error);
	g_clear_error(&waiting.error);
	test_db_close(&t);
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/db-yield/loop-answers", test_loop_answers);
	g_test_add_func("/db-yield/writes-keep-order", test_writes_keep_order);
	g_test_add_data_func("/db-yield/transaction-isolation/file", GINT_TO_POINTER(FALSE), test_transaction_isolation);
	g_test_add_data_func("/db-yield/transaction-isolation/memory", GINT_TO_POINTER(TRUE), test_transaction_isolation);
	g_test_add_data_func("/db-yield/turn-holder-reads-own-writes/file", GINT_TO_POINTER(FALSE), test_turn_holder_reads_own_writes);
	g_test_add_data_func("/db-yield/turn-holder-reads-own-writes/memory", GINT_TO_POINTER(TRUE), test_turn_holder_reads_own_writes);
	g_test_add_data_func("/db-yield/committed-row-on-reader/file", GINT_TO_POINTER(FALSE), test_committed_row_on_reader);
	g_test_add_data_func("/db-yield/committed-row-on-reader/memory", GINT_TO_POINTER(TRUE), test_committed_row_on_reader);
	g_test_add_func("/db-yield/permits-and-actors", test_permits_and_actors);
	g_test_add_func("/db-yield/plain-stacks", test_plain_stacks);
	g_test_add_func("/db-yield/find-each-stops-within-a-chunk", test_find_each_stops_within_a_chunk);
	g_test_add_func("/db-yield/find-each-write-mid-walk", test_find_each_write_mid_walk);
	g_test_add_func("/db-yield/hosted", test_hosted);
	g_test_add_func("/db-yield/read-given-up", test_read_given_up);
	g_test_add_func("/db-yield/posted-save-gives-the-turn-back", test_posted_save_gives_the_turn_back);
	g_test_add_data_func("/db-yield/statements-leave-nothing/file", GUINT_TO_POINTER(0), test_statements_leave_nothing);
	g_test_add_data_func("/db-yield/statements-leave-nothing/memory", GUINT_TO_POINTER(1), test_statements_leave_nothing);
	g_test_add_data_func("/db-yield/statements-leave-nothing/writer-only", GUINT_TO_POINTER(2), test_statements_leave_nothing);
	return g_test_run();
}
