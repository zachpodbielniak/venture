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

/*
 * VentureDatabaseStrict:
 * @VENTURE_DATABASE_STRICT_OFF: nothing is reported (production)
 * @VENTURE_DATABASE_STRICT_CRITICAL: each one is a g_critical()
 * @VENTURE_DATABASE_STRICT_LOG: each one is a line in VENTURE_DB_STRICT_LOG
 *
 * How a database call made on a plain stack from a main-loop dispatch is
 * reported (VENTURE #98 step 4). The environment variable
 * VENTURE_DB_STRICT ("1"/"critical", "log") sets it; this overrides it.
 */
typedef enum
{
	VENTURE_DATABASE_STRICT_OFF = 0,
	VENTURE_DATABASE_STRICT_CRITICAL = 1,
	VENTURE_DATABASE_STRICT_LOG = 2
} VentureDatabaseStrict;

void
venture_database_set_strict(VentureDatabaseStrict mode);

guint
venture_database_get_strict_reports(void);

/*
 * venture_database_get_statement_yields:
 *
 * VENTURE #98 step 5: how many statements a fiber has yielded for in this
 * process, on any database. A test reads it before and after to prove a
 * request's statements yielded rather than blocked the loop.
 *
 * Returns: the count
 */
guint
venture_database_get_statement_yields(void);

/**
 * venture_database_get_live_statement_yields:
 *
 * How many statements a fiber yielded for still hold their record and
 * their task. Returns to zero once they are all over: a value that stays
 * up is a leak that grows with every request.
 *
 * Returns: the count
 */
gint
venture_database_get_live_statement_yields(void);

void
venture_database_set_statement_delay_writer_only(
	VentureDatabase	*self,
	gboolean	 writer_only
);

guint64
venture_database_get_records_built_off_main(void);

GPtrArray *
venture_database_test_build_records(
	VentureDatabase	*self,
	GType		 entity_type,
	OrmResult	*rows
);

G_END_DECLS

#endif /* VENTURE_DATABASE_TEST_PRIVATE_H */
