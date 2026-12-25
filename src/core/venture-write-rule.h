/*
 * venture-write-rule.h - Which records nobody writes by hand
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef VENTURE_WRITE_RULE_H
#define VENTURE_WRITE_RULE_H

#if !defined(VENTURE_INSIDE) && !defined(VENTURE_COMPILATION)
#error "Only <venture.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * venture_entity_type_accepts_writes:
 * @entity_type: a record type
 * @error: (out) (optional): return location for a #GError
 *
 * Whether a record type accepts writes through the generic surfaces at all:
 * the pages, REST, MCP and the assistant ask this one question, so that a
 * type refused by one cannot be written through another.
 *
 * The audit log does not, for anybody. It is the record of what happened,
 * written only by the audit system itself as a side effect of the writes it
 * documents; a POST /api/v1/audit_entry that worked would let any editor
 * plant "someone else did this" rows, and an editable trail proves nothing.
 * Reading stays open -- the trail is only useful read. The other types here
 * are evidence of the same kind, or have a service that is their one writer.
 *
 * Returns: %TRUE if the type may be written, or %FALSE with @error set
 */
gboolean
venture_entity_type_accepts_writes(
	GType	  entity_type,
	GError	**error
);

G_END_DECLS

#endif /* VENTURE_WRITE_RULE_H */
