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

/* Whether the calling stack holds the writer turn. */
gboolean
venture_database_turn_is_mine(VentureDatabase *self);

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

G_END_DECLS

#endif /* VENTURE_DATABASE_CONTEXT_PRIVATE_H */
