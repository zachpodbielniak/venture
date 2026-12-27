/*
 * venture-database-context-private.h - Per-stack database state
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The twelve request permits and the helpers that run one connection
 * call on the writer turn. Include <venture.h> first.
 */

#ifndef VENTURE_DATABASE_CONTEXT_PRIVATE_H
#define VENTURE_DATABASE_CONTEXT_PRIVATE_H

#include <glib.h>

G_BEGIN_DECLS

typedef struct _VentureDatabase VentureDatabase;

typedef enum
{
	VENTURE_DB_PERMIT_STRIPE_ACTION = 0,
	VENTURE_DB_PERMIT_ACCOUNTING_OPERATION = 1,
	VENTURE_DB_PERMIT_ACCOUNTING_SUSPENDED = 2,
	VENTURE_DB_PERMIT_ACCOUNTING_APPROVAL = 3,
	VENTURE_DB_PERMIT_FORGE_IMPORT = 4,
	VENTURE_DB_PERMIT_COMMERCE_IDENTITY = 5,
	VENTURE_DB_PERMIT_CRM_IMPORT_QUIET = 6,
	VENTURE_DB_PERMIT_FORMS_PAYMENT = 7,
	VENTURE_DB_PERMIT_SALES_ORDER_WRITING = 8,
	VENTURE_DB_PERMIT_PURCHASING_WRITING = 9,
	VENTURE_DB_PERMIT_SUPPLIER_PORTAL_WRITING = 10,
	VENTURE_DB_PERMIT_HOUSEHOLD_REMINDER = 11
} VentureDbPermit;

void
venture_database_permit_set(
	VentureDatabase	*self,
	gint		 permit,
	gpointer	 value
);

void
venture_database_permit_set_full(
	VentureDatabase	*self,
	gint		 permit,
	gpointer	 value,
	GDestroyNotify	 destroy
);

gpointer
venture_database_permit_get(
	VentureDatabase	*self,
	gint		 permit
);

/*
 * venture_database_add_save_step:
 * @self: a #VentureDatabase
 * @entity_type: the record type; subclasses too
 * @step: called as a #VentureSaveValidator is, with the same arguments
 * @user_data: (nullable): passed to @step
 * @destroy: (nullable): called on @user_data when the database is finalised
 *
 * Registers a step that runs inside every save of @entity_type, in the
 * save's own transaction, after the row is written and before it commits:
 * what it writes commits with the change or not at all, and a %FALSE
 * rolls the whole save back. For an obligation a change creates that
 * must not be lost to a stop between the commit and a later handler
 * (VENTURE #372, the forge issue a ticket's new status must reach). Keep
 * it to the database: it runs holding the writer turn with the
 * transaction open.
 */
void
venture_database_add_save_step(
	VentureDatabase		*self,
	GType			 entity_type,
	VentureSaveValidator	 step,
	gpointer		 user_data,
	GDestroyNotify		 destroy
);

/* Drops every context keyed by @fiber. venture-fiber.c calls this as
 * the fiber's stack is unmapped. */
void
venture_database_fiber_disposed(gpointer fiber);

/* One connection call under venture_database_run_on_writer(). The turn
 * level this takes is released before the function returns. */
GHashTable *
venture_database_writer_columns(
	VentureDatabase	 *self,
	const gchar	 *table,
	GError		**error
);

OrmInspector *
venture_database_writer_inspector(
	VentureDatabase	 *self,
	GError		**error
);

/*
 * venture_database_list_tables:
 * @self: a #VentureDatabase
 * @error: return location for a #GError
 *
 * Every table in the database's schema (SQLite's main schema, PostgreSQL's
 * current one), read with one statement sent like any other read: a fiber
 * yields while it runs, and nothing waits on the main thread (VENTURE
 * #365). Use this, not an OrmInspector, to ask whether an optional
 * module's table exists: venture_database_writer_inspector() runs its
 * catalogue queries on the calling thread, and a merge that asked it once
 * per registered type held the main loop for seconds at a time.
 *
 * Returns: (transfer full) (nullable): a set of table names, or %NULL
 *   with @error set
 */
GHashTable *
venture_database_list_tables(
	VentureDatabase	 *self,
	GError		**error
);

/*
 * venture_database_has_table:
 * @self: a #VentureDatabase
 * @table: a table name
 * @exists: (out): whether it exists
 * @error: return location for a #GError
 *
 * Whether @table exists, asked the way venture_database_list_tables()
 * asks: one statement, never on the main thread's own stack.
 *
 * Returns: %FALSE with @error set when the question could not be asked
 */
gboolean
venture_database_has_table(
	VentureDatabase	 *self,
	const gchar	 *table,
	gboolean	 *exists,
	GError		**error
);

gboolean
venture_database_writer_create_table(
	VentureDatabase	 *self,
	GType		  type,
	GError		**error
);

gboolean
venture_database_writer_in_transaction(VentureDatabase *self);

/* How many times the calling stack took the writer turn for a write or a
 * begin (execute, save, delete, restore, purge, begin). A request fiber's
 * stack is its own, so the difference across a route is that route's
 * (VENTURE #98 step 4a: a GET that writes without being declared writing). */
guint
venture_database_stack_writes(VentureDatabase *self);

/*
 * venture_database_stack_away:
 * @self: a #VentureDatabase
 * @out_away: (out): statements of the calling stack that failed because the
 *   database server is away
 * @out_kept: (out): changes it saved, or sent without learning whether they
 *   were saved
 *
 * Both only grow, and a request fiber's stack is its own: the difference
 * across a request says whether its answer can be believed (VENTURE #1057).
 */
void
venture_database_stack_away(
	VentureDatabase	*self,
	guint		*out_away,
	guint		*out_kept
);

/*
 * venture_database_set_writer_claim:
 * @self: a #VentureDatabase
 * @sql: (nullable): a query that takes what only one session may hold and
 *   answers 1 when it did, or %NULL for none
 *
 * Run by every new session of the writer before it is used in the place of
 * one the server ended. Call it holding the writer turn.
 */
void
venture_database_set_writer_claim(
	VentureDatabase	*self,
	const gchar	*sql
);

/*
 * venture_database_check_reachable:
 * @self: a #VentureDatabase
 * @error: (out) (optional): why not
 *
 * Asks the database for one row, on a read connection and, when the
 * writer's connection was lost, on that too, so that a lost one is replaced.
 *
 * Returns: %TRUE when it answered
 */
gboolean
venture_database_check_reachable(
	VentureDatabase	 *self,
	GError		**error
);

/*
 * venture_database_set_read_cancellable:
 * @self: a #VentureDatabase
 * @cancellable: (nullable) (transfer none): what gives this stack's reads
 *   up, kept alive by the caller until it is put back
 *
 * From here on, a read this fiber sends to a read connection ends soon
 * after @cancellable is cancelled, with %VENTURE_ERROR_TIMEOUT: one running
 * is interrupted, one still in line is not sent (VENTURE #935), and a
 * venture_database_find_each() walk stops between two chunks. For a stack
 * whose reads serve one answer nobody may be waiting for any more. No
 * statement on the writer connection is interrupted.
 *
 * Returns: (transfer none) (nullable): the one it replaces, to put back
 */
GCancellable *
venture_database_set_read_cancellable(
	VentureDatabase	*self,
	GCancellable	*cancellable
);

/* Whether the calling stack holds the writer turn. */
gboolean
venture_database_turn_is_mine(VentureDatabase *self);

/*
 * venture_database_turn_take / venture_database_turn_give:
 *
 * One level of the writer turn for a C span, without a variable to hold
 * it: a service that sets a shared "this record may be written" field,
 * saves, and clears the field takes the turn before the set and gives it
 * after the clear (VENTURE #98 step 5). Since statements yield, another
 * writer could otherwise set or clear the same field while this one is
 * suspended inside its save; holding the turn across the whole span
 * keeps the next writer out until the field is clear again. A take that
 * is refused (a plain stack dispatched from the loop meeting a fiber's
 * turn: BUSY and a g_critical()) leaves nothing to give, and the give
 * then does nothing, so the pair stays balanced.
 */
/*
 * venture_database_wait_idle:
 * @self: a database
 * @seconds: how long at most
 *
 * VENTURE #98 step 5: a fiber can be suspended half-way through a save,
 * parked on its statement with the writer turn held. Whoever is about to
 * tear down what such a fiber still uses (a context's dispose) waits here
 * until no fiber is parked on a statement of @self and nobody holds its
 * turn, running the default context as the loop's outermost caller would
 * next. Anywhere else -- inside a dispatch, on a fiber, off the fibers'
 * thread -- it only reports.
 *
 * Returns: %TRUE when @self is idle
 */
gboolean
venture_database_wait_idle(
	VentureDatabase	*self,
	guint		 seconds
);

void
venture_database_turn_take(VentureDatabase *self);

void
venture_database_turn_give(VentureDatabase *self);

/* How many levels of the turn its holder has taken; 0 when it is free.
 * Read without the turn: for tests and diagnostics only. */
gint
venture_database_get_turn_depth(VentureDatabase *self);

/* How many fibers wait for the turn now. For tests. */
guint
venture_database_get_turn_waiters(VentureDatabase *self);

/*
 * venture_database_turn_is_held:
 * @self: a database
 *
 * Returns: %TRUE when any stack holds the writer turn. Asked from the main
 *   loop before a background fiber starts (venture_fiber_spawn()): a turn
 *   held across a return to the loop belongs to a stack that is not the
 *   one about to start, which could not have it.
 */
gboolean
venture_database_turn_is_held(VentureDatabase *self);

/*
 * venture_database_strict_undeclared_write:
 * @route: "GET /pattern", as the route was registered
 *
 * Reports, under strict mode (VENTURE_DB_STRICT; see
 * venture_database_set_strict()), a GET route that wrote without being
 * declared writing: its turn was taken lazily, so another writer's
 * request could fall between its reads and its first write (VENTURE
 * ticket #140). "critical" is a g_critical() (fatal in a test), "log" an
 * UNDECLARED line in VENTURE_DB_STRICT_LOG that tools/db-strict-report.sh
 * lists and fails on; off -- production -- reports nothing. Counted in
 * venture_database_get_strict_reports() either way it reports.
 */
void
venture_database_strict_undeclared_write(const gchar *route);

G_END_DECLS

#endif /* VENTURE_DATABASE_CONTEXT_PRIVATE_H */
