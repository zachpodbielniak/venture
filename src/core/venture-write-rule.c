/*
 * venture-write-rule.c - Which records nobody writes by hand
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "venture.h"

gboolean
venture_entity_type_accepts_writes(
	GType	  entity_type,
	GError	**error
){
	if (venture_data_class_for_type(entity_type) == VENTURE_DATA_CLASS_TENANT_ADMIN) {
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED,
			"Use the declared workspace administration actions");
		return FALSE;
	}

	if (VENTURE_TYPE_FEDERATION_REPLICA == entity_type)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED,
			"Use federation replica operations to edit or synchronize a working copy");
		return FALSE;
	}

	/* A form version is what a form asked when it was published. Answers
	 * are read against it, so nothing edits or deletes one; publishing
	 * makes it. */
	if (VENTURE_TYPE_FORM_VERSION == entity_type)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED,
			"Form versions are made by publishing the form and cannot be edited or deleted");
		return FALSE;
	}

	if (VENTURE_TYPE_LEDGER_ENTRY == entity_type)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED,
			"Ledger entries are read-only journal projections; use the posting service");
		return FALSE;
	}

	if (VENTURE_TYPE_AUDIT_ENTRY == entity_type)
	{
		g_set_error_literal(error, VENTURE_ERROR,
		                    VENTURE_ERROR_PERMISSION_DENIED,
		                    "The audit log is written by the system as "
		                    "changes happen; it cannot be edited");
		return FALSE;
	}

	/*
	 * Nor does a run record. It is what a runner did, written as it did
	 * it: the branch it produced, what it cost, why it stopped. An
	 * editable one would let somebody rewrite the cost or the outcome
	 * after the fact, and the entire value of the record is that it is
	 * evidence. Same argument as the audit log, and reading stays open.
	 */
	if (VENTURE_TYPE_FORGE_RUN == entity_type)
	{
		g_set_error_literal(error, VENTURE_ERROR,
		                    VENTURE_ERROR_PERMISSION_DENIED,
		                    "A run record is written by the runner as it "
		                    "works; it cannot be edited");
		return FALSE;
	}

	/* A commit recorded on a ticket is what the forge said was pushed
	 * (VENTURE #649): only the push webhook writes one. */
	if (VENTURE_TYPE_TICKET_COMMIT == entity_type)
	{
		g_set_error_literal(error, VENTURE_ERROR,
		                    VENTURE_ERROR_PERMISSION_DENIED,
		                    "A commit is recorded on a ticket when it is "
		                    "pushed; it cannot be edited");
		return FALSE;
	}

	/* And a delivery is what went out and what came back, written as it
	 * happened. Same argument again; reading stays open. */
	if (VENTURE_TYPE_WEBHOOK_DELIVERY == entity_type)
	{
		g_set_error_literal(error, VENTURE_ERROR,
		                    VENTURE_ERROR_PERMISSION_DENIED,
		                    "A delivery record is written as the delivery "
		                    "happens; it cannot be edited");
		return FALSE;
	}

	/* An inbound row is what the sweep filed, including the UID key that
	 * makes a rerun a no-op. Editing one would let somebody plant mail
	 * that never arrived, or reset a key so the next sweep double-files. */
	if (VENTURE_TYPE_MAIL_INBOUND == entity_type)
	{
		g_set_error_literal(error, VENTURE_ERROR,
		                    VENTURE_ERROR_PERMISSION_DENIED,
		                    "An inbound mail record is written by the "
		                    "sync; it cannot be edited");
		return FALSE;
	}

	/* A data source run is what a feed did, written once by the feeds
	 * service as the system when the run ended. An edited one would make
	 * a failed fetch read as fine, or invent rows the store never had. */
	if (VENTURE_TYPE_DATA_SOURCE_RUN == entity_type)
	{
		g_set_error_literal(error, VENTURE_ERROR,
		                    VENTURE_ERROR_PERMISSION_DENIED,
		                    "A data source run is written by the feeds "
		                    "service when the run ends; it cannot be edited");
		return FALSE;
	}

	/* An external ledger day is the books' memory of what a source
	 * posted; written by hand it would make a posted day look unposted
	 * (posted twice) or the other way round (never posted). */
	if (VENTURE_TYPE_EXTERNAL_POSTING == entity_type)
	{
		g_set_error_literal(error, VENTURE_ERROR,
		                    VENTURE_ERROR_PERMISSION_DENIED,
		                    "An external ledger day is written by the data "
		                    "source's Post to books action; it cannot be edited");
		return FALSE;
	}

	/* Nor is an alert hit: it is what a rule saw, written by the system
	 * when it fired. A hit somebody could write would deliver a webhook
	 * and run an automation for a price nobody saw. */
	if (VENTURE_TYPE_ALERT_HIT == entity_type)
	{
		g_set_error_literal(error, VENTURE_ERROR,
		                    VENTURE_ERROR_PERMISSION_DENIED,
		                    "An alert hit is written when its rule fires; "
		                    "it cannot be written or edited");
		return FALSE;
	}

	/*
	 * A comment is written through /api/v1/comments, which takes the
	 * author from the session, places it on its record and tells the
	 * people it names. The generic create would also be staged for a
	 * viewer, and approving it would post it under the approver's name.
	 */
	if (VENTURE_TYPE_COMMENT == entity_type)
	{
		g_set_error_literal(error, VENTURE_ERROR,
		                    VENTURE_ERROR_PERMISSION_DENIED,
		                    "Comments are written through /api/v1/comments "
		                    "(venturectl comments add)");
		return FALSE;
	}

	/* A calendar_event row is the sync's memory of what both sides looked
	 * like; editing one would make the next sweep overwrite or duplicate. */
	if (VENTURE_TYPE_CALENDAR_EVENT == entity_type)
	{
		g_set_error_literal(error, VENTURE_ERROR,
		                    VENTURE_ERROR_PERMISSION_DENIED,
		                    "A calendar event link is written by the "
		                    "sync; it cannot be edited");
		return FALSE;
	}

	return TRUE;
}
