/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef VENTURE_BACKUP_PRIVATE_H
#define VENTURE_BACKUP_PRIVATE_H

#include "venture.h"

G_BEGIN_DECLS

/*
 * venture_backup_service_restore_for_verification:
 * @self: the service of the scratch database
 * @organization_id: the empty organization there to restore into
 * @payload: the accounting snapshot
 * @live: the database the snapshot was taken from
 * @missing: (element-type utf8): receives a sentence for every external
 *   identity @live no longer has
 * @error: (out) (optional): return location for a #GError
 *
 * venture_backup_service_restore() for a scratch database. The users and
 * other organizations an archive names by UUID are never in one, so they are
 * looked up in @live, where a real restore of the file would need them.
 *
 * Returns: %TRUE when the archive restored, whatever @missing holds
 */
gboolean venture_backup_service_restore_for_verification(VentureBackupService *self, gint64 organization_id,
	const gchar *payload, VentureDatabase *live, GPtrArray *missing, GError **error);

G_END_DECLS

#endif
