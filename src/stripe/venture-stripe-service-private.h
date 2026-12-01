/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * venture-stripe-service-private.h - The Stripe service's party hold, for
 * the rest of src/stripe/ and for the hosted billing (src/billing/
 * venture-lightsite-billing.c), which reaches Stripe for the same customers
 *
 * Private to VENTURE. Not installed, not introspected.
 */

#ifndef VENTURE_STRIPE_SERVICE_PRIVATE_H
#define VENTURE_STRIPE_SERVICE_PRIVATE_H

#include <venture.h>
#include "core/venture-fiber-private.h"

G_BEGIN_DECLS

/*
 * The start of every customer (paying party) hold's key. Lock order:
 * a business hold (lightsite_hold() in src/billing/), then a customer
 * hold, never the other way round; lightsite_hold() refuses a stack that
 * already holds a key starting with this.
 */
#define VENTURE_STRIPE_PARTY_KEY_PREFIX "venture-stripe-party:"

/*
 * venture_stripe_service_hold_record:
 * @self: the service the caller is about to use
 * @record: the record a Stripe record action was asked for: an invoice,
 *   a stripe_checkout or stripe_payment_link (held by its invoice's
 *   party), a customer_subscription or stripe_authorization (held by its
 *   company)
 *
 * Takes the hold a Checkout, a Pay now click and Stripe customer creation
 * take for the same paying party (stripe_party_hold() in
 * venture-stripe-customers.inc), so a record action that reaches Stripe
 * waits for any other fiber paying that party, and they for it. The hold
 * is re-entrant: the service functions the action calls take it again
 * and only count.
 *
 * Never call it with a transaction open; it then answers %NULL.
 *
 * Returns: (transfer full) (nullable): the hold, for
 *   venture_fiber_release(); %NULL when there is nothing to hold (another
 *   record type, no party, an unreadable invoice), with a transaction open,
 *   or on a plain stack that found a fiber holding it -- the caller then
 *   goes on unguarded, as it always has
 */
VentureFiberHold *
venture_stripe_service_hold_record(
	VentureStripeService	*self,
	VentureEntity		*record
);

/*
 * venture_stripe_hold_party:
 * @database: the database the caller writes to
 * @organization_id: the organization whose Stripe account bills the party
 * @company_id: the paying company, or 0
 * @contact_id: the paying contact, when @company_id is 0
 *
 * The same party hold, for a caller that has no service yet: the hosted
 * billing takes it for the business's customer company under its own
 * business hold (lightsite_hold()), always in that order, so a record
 * action or a collection sweep for that customer waits for a hosted
 * operation and the hosted operation for them (VENTURE #78).
 *
 * Returns: (transfer full) (nullable): the hold, as
 *   venture_stripe_service_hold_record() answers it
 */
VentureFiberHold *
venture_stripe_hold_party(
	VentureDatabase	*database,
	gint64		 organization_id,
	gint64		 company_id,
	gint64		 contact_id
);

G_END_DECLS

#endif /* VENTURE_STRIPE_SERVICE_PRIVATE_H */
