/*
 * venture-books-import-quickbooks.h - Connect QuickBooks Online once, read
 * its whole history into a books import (VENTURE #655)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef VENTURE_BOOKS_IMPORT_QUICKBOOKS_H
#define VENTURE_BOOKS_IMPORT_QUICKBOOKS_H

#include <glib.h>
#include <json-glib/json-glib.h>

G_BEGIN_DECLS

/* The entities read, in the order they are asked for. */
#define VENTURE_QUICKBOOKS_ENTITIES "Account,Customer,Vendor,Item,Invoice,SalesReceipt,Payment,Bill,BillPayment," \
	"Purchase,CreditMemo,RefundReceipt,VendorCredit,Deposit,Transfer,JournalEntry,Estimate,PurchaseOrder"

/* Rows read per query page, and the most rows read at all. */
#define VENTURE_QUICKBOOKS_PAGE (1000)
#define VENTURE_QUICKBOOKS_MAX_ROWS (500000)

/* One answer's largest body. */
#define VENTURE_QUICKBOOKS_MAX_REPLY (64 * 1024 * 1024)

/* Where a fetch goes and what it may present, copied on the main thread
 * so the worker reads nothing of the configuration. */
typedef struct
{
	gchar *token_url;	/* Intuit's token endpoint */
	gchar *revoke_url;	/* Intuit's revocation endpoint */
	gchar *api_base;	/* https://quickbooks.api.intuit.com or the sandbox */
	gchar *client_id;
	gchar *client_secret;	/* wiped when the request is freed */
	gchar *code;		/* the authorization code; wiped too */
	gchar *redirect_uri;
	gchar *realm;		/* the company id Intuit sent back */
	gchar *as_of;		/* YYYY-MM-DD: the reports' date */
	guint timeout_seconds;
} VentureQuickbooksRequest;

void venture_quickbooks_request_free(VentureQuickbooksRequest *request);
G_DEFINE_AUTOPTR_CLEANUP_FUNC(VentureQuickbooksRequest, venture_quickbooks_request_free)

/*
 * venture_quickbooks_read_company: (skip)
 * @request: what to fetch and with which client
 * @cancellable: (nullable): stops the reading between requests
 * @error: (out) (optional): why nothing was read
 *
 * Blocking: for a worker thread only. Exchanges the code for a token,
 * reads every entity of VENTURE_QUICKBOOKS_ENTITIES a page at a time,
 * CompanyInfo and the TrialBalance, AgedReceivables and AgedPayables
 * reports at @request's as_of, then revokes the token. The token is never
 * stored or returned, and is wiped from memory before this returns.
 *
 * Returns: (transfer full) (nullable): the company as JSON text: one
 * array per entity, "CompanyInfo", and "reports" -- the shape a
 * quickbooks_online manifest's "quickbooks" member takes.
 */
gchar *venture_quickbooks_read_company(const VentureQuickbooksRequest *request, GCancellable *cancellable,
	GError **error);

/* The main-thread halves; these need <venture.h> included first. */
#ifdef VENTURE_TYPE_DATABASE
gchar *venture_quickbooks_begin(VentureDatabase *database, VentureConfig *config, gint64 organization_id,
	gint64 user_id, const gchar *redirect_uri, const gchar *start, const gchar *export_date, GError **error);
VentureEntity *venture_quickbooks_complete(VentureDatabase *database, VentureConfig *config, const gchar *state,
	const gchar *code, const gchar *realm, gint64 user_id, const gchar *redirect_uri, const VentureActor *actor,
	GError **error);
#endif

G_END_DECLS

#endif /* VENTURE_BOOKS_IMPORT_QUICKBOOKS_H */
