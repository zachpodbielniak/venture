/*
 * venture-database-test-private.h - Test hooks for VentureDatabase
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Not installed and not introspected: for the test suite only.
 */

#ifndef VENTURE_DATABASE_TEST_PRIVATE_H
#define VENTURE_DATABASE_TEST_PRIVATE_H

#include "venture.h"

G_BEGIN_DECLS

/*
 * venture_database_set_statement_delay:
 * @self: a #VentureDatabase
 * @delay_ms: milliseconds every statement sleeps before it is sent; 0 for none
 *
 * Slows every statement on @self, on whichever thread sends it (see
 * docs/architecture.org, "Concurrency", Tests).
 */
void
venture_database_set_statement_delay(
	VentureDatabase	*self,
	guint		 delay_ms
);

/*
 * VentureDatabaseStatementHook:
 * @database: the database sending the statement
 * @sql: the statement's text ("BEGIN", "COMMIT", "ROLLBACK" for those)
 * @user_data: what venture_database_set_statement_hook() was given
 *
 * Called on the thread that sends the statement, just before it is sent.
 * It must not call into @database.
 */
typedef void (*VentureDatabaseStatementHook)(
	VentureDatabase	*database,
	const gchar	*sql,
	gpointer	 user_data
);

/*
 * venture_database_set_statement_hook:
 * @self: a #VentureDatabase
 * @hook: (nullable): called with each statement on the thread that sends it
 * @user_data: data for @hook
 *
 * Lets a test record which thread sends each statement the database layer
 * sends, on the primary connection and on a read worker's leased one (see
 * docs/architecture.org, "Concurrency", Tests). Set it while no statement
 * is running.
 */
void
venture_database_set_statement_hook(
	VentureDatabase			*self,
	VentureDatabaseStatementHook	 hook,
	gpointer			 user_data
);

G_END_DECLS

#endif /* VENTURE_DATABASE_TEST_PRIVATE_H */
