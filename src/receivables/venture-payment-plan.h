/*
 * venture-payment-plan.h - An invoice paid in parts (VENTURE #663)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef VENTURE_PAYMENT_PLAN_H
#define VENTURE_PAYMENT_PLAN_H

#if !defined(VENTURE_INSIDE) && !defined(VENTURE_COMPILATION)
#error "Only <venture.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/* Most parts one plan may have. */
#define VENTURE_PAYMENT_PLAN_MAX_PARTS 24

/* A part is reminded from this many days before it falls due. */
#define VENTURE_PAYMENT_PLAN_REMIND_DAYS 3

/**
 * VenturePaymentPlanPart:
 * @installment: the part's record
 * @position: 1 for the first part
 * @amount: what the part asks for
 * @paid: how much of it the invoice's payments have covered
 * @remaining: what of it is still owed
 *
 * One part of a plan, as it stands: payments cover the parts in order.
 */
typedef struct
{
	VentureEntity	*installment;
	gint64		 position;
	VentureMoney	*amount;
	VentureMoney	*paid;
	VentureMoney	*remaining;
} VenturePaymentPlanPart;

/**
 * venture_payment_plan_part_free: (skip)
 * @part: (nullable): a part
 *
 * Frees a #VenturePaymentPlanPart.
 */
void venture_payment_plan_part_free(VenturePaymentPlanPart *part);

/**
 * venture_payment_plan_install: (skip)
 * @database: the database
 *
 * Installs the installment save validator: a part is a positive amount in
 * the invoice's currency, due on a date, on an invoice that is not a draft
 * or void.
 */
void venture_payment_plan_install(VentureDatabase *database);

/**
 * venture_payment_plan_actions_register: (skip)
 * @database: the database
 *
 * Registers `payment_plan` on an invoice and the type-level `remind_due`
 * on invoice_installment.
 */
void venture_payment_plan_actions_register(VentureDatabase *database);

/**
 * venture_payment_plan_create: (skip)
 * @database: the database
 * @invoice: a sent invoice with a balance and no plan yet
 * @parts: how many parts, 2 to %VENTURE_PAYMENT_PLAN_MAX_PARTS
 * @first_due: (nullable): when the first part is due; the invoice's due
 *   date, or today, when %NULL
 * @every_days: days between parts, 1 to 366
 * @actor: (nullable): who asked
 * @error: (out) (optional): why not
 *
 * Splits the invoice's balance into @parts parts that add up to it exactly:
 * the parts are equal, and the last takes the minor units the division
 * leaves over. Refused for an invoice that already has a plan (delete its
 * parts first), is paid, a draft or void.
 *
 * Returns: (transfer full) (element-type VentureEntity) (nullable): the parts
 */
GPtrArray *venture_payment_plan_create(VentureDatabase *database, VentureEntity *invoice, gint64 parts,
	GDateTime *first_due, gint64 every_days, const VentureActor *actor, GError **error);

/**
 * venture_payment_plan_parts: (skip)
 * @database: the database
 * @invoice_id: the invoice
 * @error: (out) (optional): why it could not be read
 *
 * The invoice's plan as it stands. What has been paid toward the plan is
 * the plan's total less the invoice's balance, and covers the parts in
 * order, so a part is paid, partly paid or open -- worked out from the
 * payments every time, never stored.
 *
 * Returns: (transfer full) (element-type VenturePaymentPlanPart) (nullable):
 *   the parts in order; empty without a plan
 */
GPtrArray *venture_payment_plan_parts(VentureDatabase *database, gint64 invoice_id, GError **error);

/**
 * venture_payment_plan_payable_now: (skip)
 * @database: the database
 * @invoice_id: the invoice
 * @balance: the invoice's balance now
 *
 * What the customer is asked to pay online now: the remainder of the first
 * part still owed when the invoice has a plan and that is less than the
 * balance, else the whole balance. Checkout reserves this amount and the
 * settlement holds a completed payment to it, so a part is paid as a part
 * and a change to the invoice while it is pending is still caught.
 *
 * Returns: (transfer full): the amount, in the balance's currency
 */
VentureMoney *venture_payment_plan_payable_now(VentureDatabase *database, gint64 invoice_id,
	const VentureMoney *balance);

/**
 * venture_payment_plan_remind_due: (skip)
 * @database: the database
 * @organization_id: one organization
 * @as_of: (nullable): the day judged; now when %NULL
 * @dry_run: count what would be queued and write nothing
 * @actor: (nullable): who asked
 * @queued: (out): how many reminders were (or would be) queued
 * @error: (out) (optional): why it stopped
 *
 * Queues one email to the invoice's customer for each part still owed that
 * falls due within %VENTURE_PAYMENT_PLAN_REMIND_DAYS days or is overdue,
 * once per part per day (keyed `installment:<uuid>:<day>`). A customer with
 * no email address, or the mail module off, is skipped.
 *
 * Returns: %TRUE when the sweep ran
 */
gboolean venture_payment_plan_remind_due(VentureDatabase *database, gint64 organization_id, GDateTime *as_of,
	gboolean dry_run, const VentureActor *actor, guint *queued, GError **error);

G_END_DECLS

#endif /* VENTURE_PAYMENT_PLAN_H */
