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

G_END_DECLS

#endif /* VENTURE_DATABASE_TEST_PRIVATE_H */
