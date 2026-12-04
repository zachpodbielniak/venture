/*
 * venture-entity-test-private.h - Test hooks for VentureEntity
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Not installed and not introspected: for the test suite only. Include
 * <venture.h> first.
 */

#ifndef VENTURE_ENTITY_TEST_PRIVATE_H
#define VENTURE_ENTITY_TEST_PRIVATE_H

#include <glib-object.h>

G_BEGIN_DECLS

/*
 * venture_entity_type_test_thaw:
 * @type: a #VentureEntity type
 *
 * Test hook for the VENTURE #98 step 5 addendum: lets a test change a
 * frozen type's metadata -- column flags rewritten to stand in for an
 * older schema, then put back -- by clearing its frozen mark. The next
 * record of @type the database layer builds freezes it again. Only while
 * no record of @type is being built on another thread.
 */
void
venture_entity_type_test_thaw(GType type);

/*
 * venture_entity_type_test_has_snapshot:
 * @type: a #VentureEntity type
 *
 * Test hook (VENTURE #98 step 5, round 2): whether @type's frozen
 * snapshot is published -- the copy of its persistent properties, column
 * flags and default names that records built and rendered off the main
 * thread read without GLib's type lock. Made by every freeze, dropped by
 * venture_entity_type_test_thaw() (that type's only).
 *
 * Returns: %TRUE if @type answers from a snapshot
 */
gboolean
venture_entity_type_test_has_snapshot(GType type);

G_END_DECLS

#endif /* VENTURE_ENTITY_TEST_PRIVATE_H */
