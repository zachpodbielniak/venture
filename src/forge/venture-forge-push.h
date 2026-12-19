/*
 * venture-forge-push.h - Pushed commits that name tickets (VENTURE #649)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef VENTURE_FORGE_PUSH_H
#define VENTURE_FORGE_PUSH_H

#if !defined(VENTURE_INSIDE) && !defined(VENTURE_COMPILATION)
#error "Only <venture.h> can be included directly."
#endif

#include <glib-object.h>
#include <json-glib/json-glib.h>

G_BEGIN_DECLS

/* What a commit message writes before a ticket number when the
 * organization has not said otherwise. */
#define VENTURE_FORGE_PUSH_DEFAULT_PREFIX "T-"

/* The words that close the ticket they precede, by default. */
#define VENTURE_FORGE_PUSH_DEFAULT_KEYWORDS \
	"close,closes,closed,fix,fixes,fixed,resolve,resolves,resolved"

/**
 * VentureForgePushReference:
 * @ticket_id: the ticket number named
 * @closes: a closing keyword stood immediately before it
 *
 * One ticket a commit message names.
 */
typedef struct
{
	gint64		ticket_id;
	gboolean	closes;
} VentureForgePushReference;

/**
 * VentureForgePushResult:
 * @linked: commits recorded on a ticket by this delivery
 * @closed: tickets this delivery closed
 * @ignored: references that touched nothing -- no such ticket, another
 *   organization's, or a commit already recorded on it
 *
 * What one push delivery did.
 */
typedef struct
{
	guint	linked;
	guint	closed;
	guint	ignored;
} VentureForgePushResult;

/**
 * venture_forge_push_references: (skip)
 * @message: a commit message
 * @prefix: (nullable): the reference prefix; %NULL or empty is
 *   %VENTURE_FORGE_PUSH_DEFAULT_PREFIX
 * @keywords: (nullable): comma-separated closing keywords; %NULL or empty
 *   is %VENTURE_FORGE_PUSH_DEFAULT_KEYWORDS
 *
 * Reads the tickets @message names. A reference is the prefix, then the
 * ticket's number, standing on its own (not inside a longer word), matched
 * ignoring case. It closes when the word just before it -- a colon and
 * spaces between allowed -- is a closing keyword: "Closes T-12", "fix: T-3".
 * A ticket named twice is one reference, closing if either does. A bare
 * "#12" is the forge's own issue number and never a ticket.
 *
 * Returns: (transfer full): the references, in the order first named
 */
GArray *venture_forge_push_references(const gchar *message, const gchar *prefix,
	const gchar *keywords);

/**
 * venture_forge_push_apply: (skip)
 * @context: the context
 * @repo: the enrolled repository the push is for, already opted in
 * @payload: the push webhook's JSON body (Forgejo or Gitea)
 * @delivery_id: (nullable): the delivery's id, recorded on each commit
 * @result: (out) (optional): what the delivery did
 * @error: (out) (optional): why it could not be applied
 *
 * Records each pushed commit on every ticket of the repository's
 * organization its message names, and closes those a closing keyword names
 * when the push is to one of the repository's closing branches (its
 * `closing-branches`, else its default branch). A commit already recorded
 * on a ticket is skipped whole, so a redelivered push changes nothing and
 * never closes a ticket somebody reopened. A cancelled or done ticket is
 * linked and left as it is. Written as the forge automation, in one
 * transaction.
 *
 * The caller has verified the signature, applied the loop guard and checked
 * the repository's opt-in.
 *
 * Returns: %TRUE when applied (which may be nothing at all)
 */
gboolean venture_forge_push_apply(VentureContext *context, VentureForgeRepo *repo, JsonNode *payload,
	const gchar *delivery_id, VentureForgePushResult *result, GError **error);

/**
 * venture_forge_settings_register: (skip)
 *
 * Registers the forge's workflow settings, the ticket reference prefix and
 * the closing keywords (docs/settings.org).
 */
void venture_forge_settings_register(void);

G_END_DECLS

#endif /* VENTURE_FORGE_PUSH_H */
