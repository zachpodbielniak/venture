/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef VENTURE_PORTAL_PRIVATE_H
#define VENTURE_PORTAL_PRIVATE_H
#include "venture.h"

/* Whether the customer may see @invoice: a draft is not theirs yet, and a
 * void only when it was issued to them before it was voided. */
gboolean venture_portal_invoice_visible(VentureDatabase *database, VentureEntity *invoice);
/* The company an invitation names: live and in @organization_id, or NULL
 * with @error set. */
VentureEntity *venture_portal_invited_company(VentureDatabase *database, gint64 organization_id,
	gint64 company_id, GError **error);

#endif
