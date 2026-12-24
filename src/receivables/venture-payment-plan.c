/*
 * venture-payment-plan.c - An invoice paid in parts (VENTURE #663)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Paying one invoice in parts already worked -- partial payments, a deposit
 * kept as credit, one receipt split across several invoices. What was
 * missing was the agreement: "three parts, a month apart", with each part's
 * due date, what it still owes, and a reminder for each.
 *
 * A plan is a schedule of invoice_installment rows and nothing else. It
 * posts nothing and moves no balance: what each part still owes is worked
 * out from the invoice's balance every time it is asked (payments cover the
 * parts in order), so the books, the customer's balance and every report
 * stay the one figure they were.
 *
 * It does say when the invoice is late: reminders and late fees go by the
 * first part still owed (venture_payment_plan_current()), not by the
 * invoice's own due date.
 */

#include "venture.h"

#include <string.h>

static gboolean
plan_refuse(GError **error, const gchar *message)
{
	venture_set_error_validation(error, "invoice_installment", "%s", message);
	return FALSE;
}

static gint64
plan_number(VentureEntity *row, const gchar *field)
{
	gint64 value = 0;

	g_object_get(row, field, &value, NULL);
	return value;
}

void
venture_payment_plan_part_free(VenturePaymentPlanPart *part)
{
	if (NULL == part)
		return;
	g_clear_object(&part->installment);
	g_clear_pointer(&part->amount, venture_money_free);
	g_clear_pointer(&part->paid, venture_money_free);
	g_clear_pointer(&part->remaining, venture_money_free);
	g_clear_pointer(&part->due, g_date_time_unref);
	g_free(part);
}

/* The invoice's balance, which says its currency too. */
static VentureMoney *
plan_balance(VentureDatabase *database, gint64 invoice_id, GError **error)
{
	return venture_settlement_service_invoice_balance(venture_settlement_service_get(database),
		invoice_id, NULL, error);
}

/*
 * What is owed on the invoice itself: its balance less the late fees that
 * stand. A fee is no part's. A plan is split from this figure and measured
 * against it: were the fee in one and not in the other, a plan made after a
 * fee would show its first part paid by as much as the fee.
 */
static VentureMoney *
plan_owed(VentureDatabase *database, gint64 invoice_id, GError **error)
{
	g_autoptr(VentureMoney) balance = plan_balance(database, invoice_id, error);
	g_autoptr(VentureMoney) fees = NULL;

	if (NULL == balance)
		return NULL;
	fees = venture_settlement_service_invoice_late_fees(venture_settlement_service_get(database), invoice_id, error);
	if (NULL == fees)
		return NULL;
	return venture_money_new(MAX(balance->amount - fees->amount, 0), balance->currency, balance->exponent);
}

/* The plan's parts, live ones only, in order. */
static GPtrArray *
plan_rows(VentureDatabase *database, gint64 invoice_id, GError **error)
{
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_INVOICE_INSTALLMENT);

	venture_query_add_filter_int(query, "invoice-id", VENTURE_FILTER_OP_EQ, invoice_id, NULL);
	venture_query_add_order(query, "position", VENTURE_SORT_ASCENDING, NULL);
	venture_query_add_order(query, "id", VENTURE_SORT_ASCENDING, NULL);
	venture_query_set_limit(query, 0);
	return venture_database_find(database, query, error);
}

/* --- The validator -------------------------------------------------------- */

/*
 * A part names a live invoice that is not a draft or void, is due on a
 * date, and asks for a positive amount in the invoice's currency. Judged
 * when written; a part kept as it was is left alone.
 */
static gboolean
plan_validate(VentureDatabase *database, VentureEntity *entity, VentureEntity *previous,
	gpointer data, GError **error)
{
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(VentureMoney) amount = NULL;
	g_autoptr(VentureMoney) balance = NULL;
	g_autoptr(GDateTime) due = NULL;
	VentureInvoiceStatus status = VENTURE_INVOICE_STATUS_DRAFT;
	gint64 invoice_id = plan_number(entity, "invoice-id");

	(void)data;
	(void)previous;
	g_object_get(entity, "amount", &amount, "due-at", &due, NULL);
	if (NULL == due)
		return plan_refuse(error, "A part needs the day it is due");
	if ((NULL == amount) || (amount->amount <= 0))
		return plan_refuse(error, "A part asks for an amount above zero");
	invoice = venture_database_get(database, VENTURE_TYPE_INVOICE, invoice_id, NULL);
	if ((NULL == invoice) || venture_entity_is_deleted(invoice))
		return plan_refuse(error, "A part belongs to an invoice that exists");
	if (venture_entity_get_organization_id(invoice) != venture_entity_get_organization_id(entity))
		return plan_refuse(error, "A part is filed under its invoice's organization");
	g_object_get(invoice, "status", &status, NULL);
	if ((VENTURE_INVOICE_STATUS_DRAFT == status) || (VENTURE_INVOICE_STATUS_VOID == status))
		return plan_refuse(error, "A payment plan is for an invoice that has been sent; this one is a draft or void");
	balance = plan_balance(database, invoice_id, error);
	if (NULL == balance)
		return FALSE;
	if (0 != g_ascii_strcasecmp(balance->currency, amount->currency))
	{
		g_autofree gchar *message = g_strdup_printf("A part is in the invoice's currency, %s", balance->currency);

		return plan_refuse(error, message);
	}
	return TRUE;
}

void
venture_payment_plan_install(VentureDatabase *database)
{
	venture_database_add_save_validator(database, VENTURE_TYPE_INVOICE_INSTALLMENT, plan_validate, NULL, NULL);
}

/* --- Making a plan ---------------------------------------------------------- */

GPtrArray *
venture_payment_plan_create(VentureDatabase *database, VentureEntity *invoice, gint64 parts,
	GDateTime *first_due, gint64 every_days, const VentureActor *actor, GError **error)
{
	g_autoptr(GPtrArray) existing = NULL;
	g_autoptr(GPtrArray) made = NULL;
	g_autoptr(VentureMoney) owed = NULL;
	g_autoptr(GDateTime) start = NULL;
	gint64 invoice_id = venture_entity_get_id(invoice);
	gint64 share;
	gint64 left;
	gint64 i;

	if ((parts < 2) || (parts > VENTURE_PAYMENT_PLAN_MAX_PARTS))
	{
		plan_refuse(error, "A payment plan has 2 to 24 parts");
		return NULL;
	}
	if ((every_days < 1) || (every_days > 366))
	{
		plan_refuse(error, "Parts are 1 to 366 days apart");
		return NULL;
	}
	existing = plan_rows(database, invoice_id, error);
	if (NULL == existing)
		return NULL;
	if (existing->len > 0)
	{
		plan_refuse(error, "This invoice already has a payment plan; delete its parts to make another");
		return NULL;
	}
	owed = plan_owed(database, invoice_id, error);
	if (NULL == owed)
		return NULL;
	if (owed->amount < parts)
	{
		plan_refuse(error, "There is nothing left to pay in parts on this invoice");
		return NULL;
	}

	/* Equal parts; the last takes what the division leaves, so the plan
	 * adds up to what is owed to the minor unit. */
	share = owed->amount / parts;
	left = owed->amount - (share * parts);
	if (NULL != first_due)
		start = g_date_time_ref(first_due);
	else
	{
		g_object_get(invoice, "due-at", &start, NULL);
		if (NULL == start)
			start = g_date_time_new_now_utc();
	}

	made = g_ptr_array_new_with_free_func(g_object_unref);
	if (!venture_database_begin(database, error))
		return NULL;
	for (i = 0; i < parts; i++)
	{
		g_autoptr(VentureEntity) part = VENTURE_ENTITY(venture_invoice_installment_new());
		g_autoptr(VentureMoney) amount = venture_money_new(share + ((i == parts - 1) ? left : 0),
			owed->currency, owed->exponent);
		g_autoptr(GDateTime) due = g_date_time_add_days(start, (gint)(i * every_days));

		venture_entity_set_organization_id(part, venture_entity_get_organization_id(invoice));
		g_object_set(part, "invoice-id", invoice_id, "position", i + 1, "due-at", due, "amount", amount, NULL);
		if (!venture_database_save(database, part, actor, error))
		{
			venture_database_rollback(database);
			return NULL;
		}
		g_ptr_array_add(made, g_object_ref(part));
	}
	if (!venture_database_commit(database, error))
		return NULL;
	return g_steal_pointer(&made);
}

/* --- What each part still owes -------------------------------------------- */

GPtrArray *
venture_payment_plan_parts(VentureDatabase *database, gint64 invoice_id, GError **error)
{
	g_autoptr(GPtrArray) rows = NULL;
	g_autoptr(GPtrArray) parts = NULL;
	g_autoptr(VentureMoney) owed = NULL;
	gint64 total = 0;
	gint64 covered;
	guint i;

	rows = plan_rows(database, invoice_id, error);
	if (NULL == rows)
		return NULL;
	parts = g_ptr_array_new_with_free_func((GDestroyNotify)venture_payment_plan_part_free);
	if (0 == rows->len)
		return g_steal_pointer(&parts);
	owed = plan_owed(database, invoice_id, error);
	if (NULL == owed)
		return NULL;
	for (i = 0; i < rows->len; i++)
	{
		g_autoptr(VentureMoney) amount = NULL;

		g_object_get(g_ptr_array_index(rows, i), "amount", &amount, NULL);
		if (NULL != amount)
			total += amount->amount;
	}

	/* Paid toward the plan: what the plan asked for less what is still
	 * owed on the invoice, never below nothing and never above the plan.
	 * It covers the parts in order. A late fee raises the balance but is no
	 * part's: counting it would reopen a part already paid, and charge that
	 * part late again. */
	covered = CLAMP(total - owed->amount, 0, total);
	for (i = 0; i < rows->len; i++)
	{
		VenturePaymentPlanPart *part = g_new0(VenturePaymentPlanPart, 1);
		gint64 asked;
		gint64 paid;

		part->installment = g_object_ref(g_ptr_array_index(rows, i));
		part->position = plan_number(part->installment, "position");
		part->count = rows->len;
		g_object_get(part->installment, "amount", &part->amount, "due-at", &part->due, NULL);
		asked = (NULL != part->amount) ? part->amount->amount : 0;
		paid = MIN(covered, asked);
		covered -= paid;
		part->paid = venture_money_new(paid, owed->currency, owed->exponent);
		part->remaining = venture_money_new(asked - paid, owed->currency, owed->exponent);
		g_ptr_array_add(parts, part);
	}
	return g_steal_pointer(&parts);
}

VenturePaymentPlanPart *
venture_payment_plan_current(VentureDatabase *database, VentureEntity *invoice, GError **error)
{
	g_autoptr(GPtrArray) parts = NULL;
	g_autoptr(GDateTime) invoice_due = NULL;
	VenturePaymentPlanPart *part;
	guint i;

	parts = venture_payment_plan_parts(database, venture_entity_get_id(invoice), error);
	if ((NULL == parts) || (0 == parts->len))
		return NULL;
	for (i = 0; i + 1 < parts->len; i++)
	{
		part = g_ptr_array_index(parts, i);
		if (part->remaining->amount > 0)
			break;
	}
	part = g_ptr_array_steal_index(parts, i);

	/* A part due on the invoice's own day is the same debt on the same day:
	 * a plan made after a reminder or a fee must not send or charge it
	 * again. */
	part->key = venture_entity_get_id(part->installment);
	g_object_get(invoice, "due-at", &invoice_due, NULL);
	if ((NULL != invoice_due) && (NULL != part->due))
	{
		g_autofree gchar *own = venture_time_to_date_string(invoice_due, NULL);
		g_autofree gchar *due = venture_time_to_date_string(part->due, NULL);

		if (0 == g_strcmp0(own, due))
			part->key = 0;
	}
	return part;
}

gchar *
venture_payment_plan_key_append(gchar *key, gint64 part)
{
	g_autofree gchar *own = key;

	if (part <= 0)
		return g_steal_pointer(&own);
	return g_strdup_printf("%s:part:%" G_GINT64_FORMAT, own, part);
}

gint64
venture_payment_plan_key_part(const gchar *key)
{
	const gchar *found = (NULL != key) ? strstr(key, ":part:") : NULL;

	return (NULL != found) ? g_ascii_strtoll(found + strlen(":part:"), NULL, 10) : 0;
}

VentureMoney *
venture_payment_plan_payable_now(VentureDatabase *database, gint64 invoice_id, const VentureMoney *balance)
{
	g_autoptr(GPtrArray) parts = NULL;
	guint i;

	parts = venture_payment_plan_parts(database, invoice_id, NULL);
	for (i = 0; NULL != parts && i < parts->len; i++)
	{
		VenturePaymentPlanPart *part = g_ptr_array_index(parts, i);

		if (part->remaining->amount <= 0)
			continue;
		if ((0 == g_ascii_strcasecmp(part->remaining->currency, balance->currency)) &&
		    (part->remaining->amount < balance->amount))
			return venture_money_copy(part->remaining);
		break;
	}
	return venture_money_copy(balance);
}

/* --- Reminders -------------------------------------------------------------- */

/* The email of the invoice's customer, or NULL. */
static gchar *
plan_recipient(VentureDatabase *database, VentureEntity *invoice)
{
	g_autoptr(VentureEntity) company = NULL;
	gchar *email = NULL;
	gint64 company_id = plan_number(invoice, "company-id");

	if (company_id <= 0)
		return NULL;
	company = venture_database_get(database, VENTURE_TYPE_COMPANY, company_id, NULL);
	if (NULL == company)
		return NULL;
	g_object_get(company, "email", &email, NULL);
	if (venture_string_is_empty(email) || (NULL == strchr(email, '@')))
	{
		g_free(email);
		return NULL;
	}
	return email;
}

gboolean
venture_payment_plan_remind_due(VentureDatabase *database, gint64 organization_id, GDateTime *as_of,
	gboolean dry_run, const VentureActor *actor, guint *queued, GError **error)
{
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_INVOICE_INSTALLMENT);
	g_autoptr(GPtrArray) due_soon = NULL;
	g_autoptr(GDateTime) now = (NULL != as_of) ? g_date_time_ref(as_of) : g_date_time_new_now_utc();
	g_autoptr(GDateTime) horizon = g_date_time_add_days(now, VENTURE_PAYMENT_PLAN_REMIND_DAYS);
	g_autofree gchar *day = venture_time_to_date_string(now, NULL);
	g_autofree gchar *horizon_text = venture_time_to_string(horizon);
	gboolean mail = venture_entity_registry_is_type_enabled(venture_entity_registry_get_default(), "mail_message");
	guint i;

	*queued = 0;
	venture_query_set_organization(query, organization_id);
	venture_query_add_filter_string(query, "due-at", VENTURE_FILTER_OP_LTE, horizon_text, NULL);
	venture_query_add_order(query, "due-at", VENTURE_SORT_ASCENDING, NULL);
	venture_query_set_limit(query, 0);
	due_soon = venture_database_find(database, query, error);
	if (NULL == due_soon)
		return FALSE;

	for (i = 0; i < due_soon->len; i++)
	{
		VentureEntity *row = g_ptr_array_index(due_soon, i);
		g_autoptr(GPtrArray) parts = NULL;
		g_autoptr(VentureEntity) invoice = NULL;
		g_autoptr(VentureMailMessage) message = NULL;
		g_autoptr(VentureMailMessage) sent = NULL;
		g_autofree gchar *reminded = NULL, *recipient = NULL, *number = NULL;
		g_autofree gchar *subject = NULL, *body = NULL, *key = NULL, *owed = NULL, *due_text = NULL;
		g_autoptr(GDateTime) due = NULL;
		VenturePaymentPlanPart *mine = NULL;
		guint j;

		/* Once a day per part. */
		g_object_get(row, "reminded-on", &reminded, "due-at", &due, NULL);
		if (0 == g_strcmp0(reminded, day))
			continue;
		parts = venture_payment_plan_parts(database, plan_number(row, "invoice-id"), error);
		if (NULL == parts)
			return FALSE;
		for (j = 0; j < parts->len; j++)
		{
			VenturePaymentPlanPart *part = g_ptr_array_index(parts, j);

			if (venture_entity_get_id(part->installment) == venture_entity_get_id(row))
				mine = part;
		}
		/* A part the payments have covered asks for nothing. */
		if ((NULL == mine) || (mine->remaining->amount <= 0))
			continue;
		invoice = venture_database_get(database, VENTURE_TYPE_INVOICE, plan_number(row, "invoice-id"), NULL);
		if (NULL == invoice)
			continue;
		recipient = plan_recipient(database, invoice);
		if ((NULL == recipient) || !mail)
			continue;
		(*queued)++;
		if (dry_run)
			continue;

		g_object_get(invoice, "number", &number, NULL);
		owed = venture_money_to_display_string(mine->remaining, TRUE);
		due_text = venture_time_to_date_string(due, NULL);
		subject = g_strdup_printf("Part %" G_GINT64_FORMAT " of %u of invoice %s: %s due %s",
			mine->position, parts->len, (NULL != number) ? number : "", owed, due_text);
		body = g_strdup_printf("Part %" G_GINT64_FORMAT " of the %u-part payment plan for invoice %s "
			"is due on %s.\n\nStill to pay on this part: %s.\n\nThank you.\n",
			mine->position, parts->len, (NULL != number) ? number : "", due_text, owed);
		key = g_strdup_printf("installment:%s:%s", venture_entity_get_uuid(row), day);
		message = g_object_new(VENTURE_TYPE_MAIL_MESSAGE, "organization-id", organization_id,
			"to", recipient, "subject", subject, "text-body", body,
			"related-type", "invoice_installment", "related-id", venture_entity_get_id(row),
			"idempotency-key", key, NULL);
		if (!venture_database_begin(database, error))
			return FALSE;
		sent = venture_mail_outbox_enqueue(venture_database_get_mail_outbox(database), message, actor, error);
		if (NULL == sent)
		{
			venture_database_rollback(database);
			return FALSE;
		}
		g_object_set(row, "reminded-on", day, NULL);
		if (!venture_database_save(database, row, actor, error))
		{
			venture_database_rollback(database);
			return FALSE;
		}
		if (!venture_database_commit(database, error))
			return FALSE;
	}
	return TRUE;
}

/* --- The actions ------------------------------------------------------------ */

static gint64
plan_param_int(GHashTable *params, const gchar *name, gint64 fallback)
{
	JsonNode *node = (NULL != params) ? g_hash_table_lookup(params, name) : NULL;

	if ((NULL == node) || !JSON_NODE_HOLDS_VALUE(node))
		return fallback;
	if (G_TYPE_STRING == json_node_get_value_type(node))
		return g_ascii_strtoll(json_node_get_string(node), NULL, 10);
	return json_node_get_int(node);
}

static const gchar *
plan_param_string(GHashTable *params, const gchar *name)
{
	JsonNode *node = (NULL != params) ? g_hash_table_lookup(params, name) : NULL;

	if ((NULL == node) || !JSON_NODE_HOLDS_VALUE(node) || (G_TYPE_STRING != json_node_get_value_type(node)))
		return NULL;
	return json_node_get_string(node);
}

static gboolean
plan_param_bool(GHashTable *params, const gchar *name)
{
	JsonNode *node = (NULL != params) ? g_hash_table_lookup(params, name) : NULL;

	if ((NULL == node) || !JSON_NODE_HOLDS_VALUE(node))
		return FALSE;
	if (G_TYPE_BOOLEAN == json_node_get_value_type(node))
		return json_node_get_boolean(node);
	if (G_TYPE_STRING == json_node_get_value_type(node))
		return 0 == g_strcmp0(json_node_get_string(node), "true");
	return FALSE;
}

static gboolean
plan_allowed(VentureAction *action, VentureEntity *entity, const VentureActor *actor, GError **error)
{
	(void)action;
	(void)actor;
	if (!VENTURE_IS_INVOICE(entity) || (venture_entity_get_id(entity) <= 0))
		return plan_refuse(error, "A payment plan is made on a saved invoice");
	return TRUE;
}

static VentureEntity *
plan_invoke(VentureAction *action, VentureEntity *entity, GHashTable *params, const VentureActor *actor, GError **error)
{
	g_autoptr(GPtrArray) made = NULL;
	g_autoptr(GDateTime) first = NULL;
	const gchar *first_text = plan_param_string(params, "first_due");
	VentureDatabase *database = venture_action_get_data(action);

	if (!venture_string_is_empty(first_text))
	{
		first = venture_time_from_string(first_text, error);
		if (NULL == first)
			return NULL;
	}
	made = venture_payment_plan_create(database, entity, plan_param_int(params, "parts", 0), first,
		plan_param_int(params, "every_days", 30), actor, error);
	if (NULL == made)
		return NULL;
	/* The invoice is the subject; its parts are listed under it. */
	return g_object_ref(entity);
}

static gboolean
remind_allowed(VentureAction *action, VentureEntity *entity, const VentureActor *actor, GError **error)
{
	(void)action;
	(void)entity;
	(void)actor;
	(void)error;
	return TRUE;
}

static VentureEntity *
remind_invoke(VentureAction *action, VentureEntity *entity, GHashTable *params, const VentureActor *actor, GError **error)
{
	g_autoptr(GDateTime) as_of = NULL;
	g_autofree gchar *count = NULL;
	const gchar *as_of_text = plan_param_string(params, "as_of");
	VentureDatabase *database = venture_action_get_data(action);
	VentureEntity *result;
	gint64 organization = venture_entity_get_organization_id(entity);
	guint queued = 0;

	if (!venture_string_is_empty(as_of_text))
	{
		as_of = venture_time_from_string(as_of_text, error);
		if (NULL == as_of)
			return NULL;
	}
	if (!venture_payment_plan_remind_due(database, organization, as_of, plan_param_bool(params, "dry_run"),
		actor, &queued, error))
		return NULL;
	/* A type-level action answers with an unsaved record carrying what it
	 * did; nothing stores it. */
	count = g_strdup_printf("%u", queued);
	result = VENTURE_ENTITY(venture_invoice_installment_new());
	venture_entity_set_organization_id(result, organization);
	venture_entity_set_attribute(result, "queued", count);
	return result;
}

void
venture_payment_plan_actions_register(VentureDatabase *database)
{
	VentureActionRegistry *registry = venture_database_get_action_registry(database);
	g_autoptr(GPtrArray) parameters = g_ptr_array_new_with_free_func((GDestroyNotify)venture_field_spec_free);
	g_autoptr(VentureAction) plan = NULL;
	g_autoptr(VentureAction) remind = NULL;
	g_autoptr(GError) error = NULL;
	VentureFieldSpec *spec;

	spec = venture_field_spec_new("parts", "Parts", VENTURE_FIELD_KIND_INTEGER);
	spec->required = TRUE;
	g_ptr_array_add(parameters, spec);
	g_ptr_array_add(parameters, venture_field_spec_new("first_due", "First part due", VENTURE_FIELD_KIND_DATETIME));
	g_ptr_array_add(parameters, venture_field_spec_new("every_days", "Days between parts", VENTURE_FIELD_KIND_INTEGER));
	plan = g_object_new(VENTURE_TYPE_ACTION, "data-class", VENTURE_DATA_CLASS_TENANT, "type-name", "invoice",
		"name", "payment_plan", "label", "Payment plan",
		"description", "Split what is left to pay into equal parts, a set number of days apart, each with its own due date and reminder",
		"parameters", parameters, "stageable", TRUE, "type-level", FALSE, "service-transaction", TRUE,
		"roles", VENTURE_USER_ROLE_EDITOR, NULL);
	if (!venture_action_registry_register(registry, plan, plan_allowed, plan_invoke, database, NULL, &error))
		g_error("Payment plan action registration: %s", error->message);

	g_ptr_array_set_size(parameters, 0);
	g_ptr_array_add(parameters, venture_field_spec_new("organization_id", "Organization", VENTURE_FIELD_KIND_INTEGER));
	g_ptr_array_add(parameters, venture_field_spec_new("as_of", "As of", VENTURE_FIELD_KIND_DATETIME));
	g_ptr_array_add(parameters, venture_field_spec_new("dry_run", "Dry run", VENTURE_FIELD_KIND_BOOLEAN));
	remind = g_object_new(VENTURE_TYPE_ACTION, "data-class", VENTURE_DATA_CLASS_TENANT, "type-name", "invoice_installment",
		"name", "remind_due", "label", "Remind parts due",
		"description", "Email each customer whose payment-plan part falls due within three days or is overdue, once a day per part",
		"parameters", parameters, "stageable", TRUE, "type-level", TRUE, "service-transaction", TRUE,
		"roles", VENTURE_USER_ROLE_EDITOR, NULL);
	if (!venture_action_registry_register(registry, remind, remind_allowed, remind_invoke, database, NULL, &error))
		g_error("Payment plan reminder registration: %s", error->message);
}
