/* Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later */
#include <venture.h>
#include <string.h>
#include <libsoup/soup.h>
#include "venture-test-util.h"
#include "db/venture-database-test-private.h"
#include "venture-test-ready-database.h"

typedef struct {
	VentureDatabase *db;
	VentureContext *context;
	VentureConfig *config;
	gint64 org;
	gint64 company;
} Fixture;

static GType
type(const gchar *name)
{
	GType result = venture_entity_registry_lookup(venture_entity_registry_get_default(), name);
	g_assert_cmpuint(result, !=, G_TYPE_INVALID);
	return result;
}

static VentureEntity *
record(Fixture *f, const gchar *name)
{
	VentureEntity *r = g_object_new(type(name), NULL);
	venture_entity_set_organization_id(r, f->org);
	return r;
}

static void
save(Fixture *f, VentureEntity *r)
{
	g_autoptr(GError) error = NULL;
	gboolean ok = venture_database_save(f->db, r, NULL, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
}

static void
field(VentureEntity *r, const gchar *key, const gchar *value)
{
	g_autoptr(GError) error = NULL;
	g_assert_true(venture_entity_set_field_from_string(r, key, value, &error));
	g_assert_no_error(error);
}

static void
setup(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) company = NULL;
	f->config = venture_config_new();
	f->db = venture_database_new("sqlite://:memory:", &error);
	g_assert_no_error(error);
	g_assert_true(venture_test_database_make_ready(f->db, &error));
	g_assert_no_error(error);
	f->context = venture_context_new(f->config, f->db);
	f->org = venture_context_get_default_organization_id(f->context);
	company = record(f, "company");
	g_object_set(company, "name", "Buyer", NULL);
	save(f, company);
	f->company = venture_entity_get_id(company);
}

static void
teardown(Fixture *f, gconstpointer data)
{
	g_clear_object(&f->context);
	g_clear_object(&f->db);
	g_clear_object(&f->config);
}

static VentureEntity *
quote(Fixture *f, const gchar *number)
{
	VentureEntity *r = record(f, "quote");
	g_object_set(r, "number", number, "company-id", f->company, "currency", "USD", NULL);
	save(f, r);
	return r;
}

static VentureEntity *
line(Fixture *f, VentureEntity *q)
{
	VentureEntity *r = record(f, "quote_line");
	g_object_set(r, "quote-id", venture_entity_get_id(q), "description", "Consulting", NULL);
	field(r, "quantity", "3");
	field(r, "unit-price", "19.99 USD");
	field(r, "discount-percent", "10");
	field(r, "tax-percent", "5");
	save(f, r);
	return r;
}

static VentureEntity *
fresh(Fixture *f, const gchar *name, gint64 id)
{
	g_autoptr(GError) error = NULL;
	VentureEntity *r = venture_database_get(f->db, type(name), id, &error);
	g_assert_no_error(error);
	g_assert_nonnull(r);
	return r;
}

static VentureEntity *
request(Fixture *f, VentureEntity *q, const gchar *action)
{
	g_autoptr(VentureEntity) current = fresh(f, "quote", venture_entity_get_id(q));
	VentureEntity *r = record(f, "quote_action");
	g_object_set(r, "quote-id", venture_entity_get_id(q), "action", action,
		"expected-version", venture_entity_get_version(current), "accepted-by", "Alex Buyer", "reason", "Budget", NULL);
	return r;
}

static void
action(Fixture *f, VentureEntity *q, const gchar *verb)
{
	g_autoptr(VentureEntity) r = request(f, q, verb);
	save(f, r);
}

/* The action's outcome, for an action that may be refused. */
static gboolean
try_action(Fixture *f, VentureEntity *q, const gchar *verb, GError **error)
{
	g_autoptr(VentureEntity) r = request(f, q, verb);
	return venture_database_save(f->db, r, NULL, error);
}

static gint64
amount(VentureEntity *r, const gchar *key)
{
	g_autoptr(VentureMoney) money = NULL;
	g_object_get(r, key, &money, NULL);
	g_assert_nonnull(money);
	return venture_money_get_amount(money);
}

static gint64
integer(VentureEntity *r, const gchar *key)
{
	gint64 value = 0;
	g_object_get(r, key, &value, NULL);
	return value;
}

static void
status(Fixture *f, VentureEntity *q, const gchar *expected)
{
	g_autoptr(VentureEntity) r = fresh(f, "quote", venture_entity_get_id(q));
	gint state;
	const gchar *value;
	GParamSpec *spec = g_object_class_find_property(G_OBJECT_GET_CLASS(r), "status");
	g_object_get(r, "status", &state, NULL);
	value = venture_enum_to_nick(G_PARAM_SPEC_VALUE_TYPE(spec), state);
	g_assert_cmpstr(value, ==, expected);
}

static GPtrArray *
rows(Fixture *f, const gchar *name)
{
	g_autoptr(VentureQuery) query = venture_query_new(type(name));
	g_autoptr(GError) error = NULL;
	GPtrArray *result;
	venture_query_set_organization(query, f->org);
	venture_query_set_limit(query, 0);
	venture_query_add_order(query, "id", VENTURE_SORT_ASCENDING, NULL);
	result = venture_database_find(f->db, query, &error);
	g_assert_no_error(error);
	g_assert_nonnull(result);
	return result;
}

/* A waiting quote can be resent as a reminder: the same private acceptance
 * link, "Reminder" in the subject, once a day; only a sent quote. */
static void
test_delivery_remind(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) customer = fresh(f, "company", f->company);
	g_autoptr(VentureEntity) q = quote(f, "MAIL-02");
	g_autoptr(VentureEntity) l = line(f, q);
	g_autoptr(VentureEntity) draft = quote(f, "MAIL-03");
	g_autoptr(GPtrArray) messages = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *subject = NULL, *private_body = NULL, *first_body = NULL, *related = NULL;
	(void)data;
	g_object_set(f->config, "server-base-url", "https://quotes.example.test", NULL);
	g_object_set(customer, "email", "buyer@example.test", NULL);
	save(f, customer);
	action(f, q, "send");
	g_clear_object(&q);
	q = fresh(f, "quote", integer(l, "quote-id"));
	action(f, q, "remind");
	messages = rows(f, "mail_message");
	g_assert_cmpuint(messages->len, ==, 2);
	g_object_get(g_ptr_array_index(messages, 0), "private-text-body", &first_body, NULL);
	g_object_get(g_ptr_array_index(messages, 1), "subject", &subject, "private-text-body", &private_body, "related-type", &related, NULL);
	g_assert_cmpstr(subject, ==, "Reminder: Quote MAIL-02");
	g_assert_cmpstr(related, ==, "quote");
	g_assert_nonnull(strstr(private_body, "https://quotes.example.test/q/"));
	g_assert_nonnull(strstr(first_body, strstr(private_body, "https://")));
	g_clear_object(&q);
	q = fresh(f, "quote", integer(l, "quote-id"));
	action(f, q, "remind");
	g_clear_pointer(&messages, g_ptr_array_unref);
	messages = rows(f, "mail_message");
	g_assert_cmpuint(messages->len, ==, 2);
	g_assert_false(try_action(f, draft, "remind", &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
}

static void
test_delivery_mail(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) customer = fresh(f, "company", f->company);
	g_autoptr(VentureEntity) q = quote(f, "MAIL-01");
	g_autoptr(VentureEntity) l = line(f, q);
	g_autoptr(GPtrArray) messages = NULL, deliveries = NULL;
	g_autoptr(JsonNode) safe = NULL;
	g_autofree gchar *recipient = NULL, *private_body = NULL, *token = NULL, *json = NULL;
	(void)data;
	g_object_set(f->config, "server-base-url", "https://quotes.example.test", NULL);
	g_object_set(customer, "email", "buyer@example.test", NULL);
	save(f, customer);
	action(f, q, "send");
	messages = rows(f, "mail_message");
	g_assert_cmpuint(messages->len, ==, 1);
	g_assert_cmpint(venture_entity_get_organization_id(g_ptr_array_index(messages, 0)), ==, f->org);
	g_object_get(g_ptr_array_index(messages, 0), "to", &recipient, "private-text-body", &private_body, NULL);
	g_assert_cmpstr(recipient, ==, "buyer@example.test");
	g_assert_nonnull(strstr(private_body, "MAIL-01"));
	g_assert_nonnull(strstr(private_body, "https://quotes.example.test/q/"));
	g_clear_object(&q);
	q = fresh(f, "quote", integer(l, "quote-id"));
	g_object_get(q, "acceptance-token", &token, NULL);
	g_assert_nonnull(strstr(private_body, token));
	safe = venture_serializable_to_json(VENTURE_SERIALIZABLE(g_ptr_array_index(messages, 0)), FALSE);
	json = json_to_string(safe, FALSE);
	g_assert_null(strstr(json, token));
	deliveries = rows(f, "quote_delivery");
	g_assert_cmpuint(deliveries->len, ==, 1);
	g_clear_pointer(&recipient, g_free);
	g_object_get(g_ptr_array_index(deliveries, 0), "recipient", &recipient, NULL);
	g_assert_cmpstr(recipient, ==, "buyer@example.test");
}

static void
test_delivery_recipient_rollback(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) q = quote(f, "MAIL-REFUSED");
	g_autoptr(VentureEntity) l = line(f, q);
	g_autoptr(VentureEntity) r = request(f, q, "send");
	g_autoptr(GPtrArray) messages = NULL, deliveries = NULL, events = NULL;
	(void)data;
	g_object_set(f->config, "server-base-url", "https://quotes.example.test", NULL);
	g_assert_false(venture_database_save(f->db, r, NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
	status(f, q, "draft");
	messages = rows(f, "mail_message");
	deliveries = rows(f, "quote_delivery");
	events = rows(f, "quote_event");
	g_assert_cmpuint(messages->len, ==, 0);
	g_assert_cmpuint(deliveries->len, ==, 0);
	g_assert_cmpuint(events->len, ==, 0);
}

static void
test_delivery_transaction(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) customer = fresh(f, "company", f->company);
	g_autoptr(VentureEntity) q = quote(f, "MAIL-TRANSACTION");
	g_autoptr(VentureEntity) l = line(f, q);
	g_autoptr(VentureEntity) repeated = NULL;
	g_autoptr(GPtrArray) messages = NULL, deliveries = NULL, events = NULL;
	gboolean rollback = GPOINTER_TO_INT(data);
	gint64 original_message;
	g_object_set(f->config, "server-base-url", "https://quotes.example.test", NULL);
	g_object_set(customer, "email", "buyer@example.test", NULL);
	save(f, customer);
	if (rollback) {
		g_assert_true(venture_database_begin(f->db, &error));
		g_assert_no_error(error);
	}
	action(f, q, "send");
	messages = rows(f, "mail_message");
	g_assert_cmpuint(messages->len, ==, 1);
	original_message = venture_entity_get_id(g_ptr_array_index(messages, 0));
	g_clear_pointer(&messages, g_ptr_array_unref);
	if (rollback) {
		venture_database_rollback(f->db);
		status(f, q, "draft");
	} else {
		repeated = request(f, q, "send");
		g_assert_false(venture_database_save(f->db, repeated, NULL, &error));
		g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
		status(f, q, "sent");
	}
	messages = rows(f, "mail_message");
	deliveries = rows(f, "quote_delivery");
	events = rows(f, "quote_event");
	g_assert_cmpuint(messages->len, ==, rollback ? 0 : 1);
	g_assert_cmpuint(deliveries->len, ==, rollback ? 0 : 1);
	g_assert_cmpuint(events->len, ==, rollback ? 0 : 1);
	if (!rollback)
		g_assert_cmpint(venture_entity_get_id(g_ptr_array_index(messages, 0)), ==, original_message);
}

static void
test_records(Fixture *f, gconstpointer data)
{
	const gchar *names[] = { "price_list", "price_list_item", "quote", "quote_line", "quote_event", "quote_delivery", "quote_action", NULL };
	guint i;
	for (i = 0; names[i] != NULL; i++)
	{
		g_autoptr(VentureEntity) r = record(f, names[i]);
		g_assert_cmpstr(venture_entity_get_entity_name(r), ==, names[i]);
	}
}

/* 59.97 - 6.00 + 2.70 = 56.67; discount rounds before tax. */
static void
test_totals(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) q = quote(f, "Q-1");
	g_autoptr(VentureEntity) l = line(f, q);
	g_autoptr(VentureEntity) r = fresh(f, "quote", venture_entity_get_id(q));
	g_assert_cmpint(amount(r, "subtotal"), ==, 5997);
	g_assert_cmpint(amount(r, "discount"), ==, 600);
	g_assert_cmpint(amount(r, "tax"), ==, 270);
	g_assert_cmpint(amount(r, "total"), ==, 5667);
	field(l, "quantity", "1");
	field(l, "unit-price", "0.05 USD");
	field(l, "discount-percent", "50");
	field(l, "tax-percent", "50");
	save(f, l);
	g_clear_object(&r);
	r = fresh(f, "quote", venture_entity_get_id(q));
	g_assert_cmpint(amount(r, "discount"), ==, 2);
	g_assert_cmpint(amount(r, "tax"), ==, 2);
	g_assert_cmpint(amount(r, "total"), ==, 5);
}

/*
 * A quote line taxed by a rate record is taxed exactly, like an invoice
 * line: 8.875% of 53.97 is 4.79, which no whole percent can say. The
 * invoice made on acceptance carries the same rate record, so it asks the
 * customer for exactly what the quote promised. If this regresses, a New
 * York quote is rounded to 9% and the invoice disagrees with it.
 */
static void
test_tax_code(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) q = quote(f, "Q-TAX");
	g_autoptr(VentureEntity) rate = record(f, "tax_code");
	g_autoptr(VentureEntity) l = record(f, "quote_line");
	g_autoptr(VentureEntity) r = NULL;
	g_autoptr(GPtrArray) invoices = NULL;
	g_autoptr(GPtrArray) lines = NULL;
	g_autoptr(VentureMoney) balance = NULL;
	g_autoptr(GError) error = NULL;
	gint64 invoice_id;
	guint i, found = 0;
	g_object_set(rate, "code", "NY", "name", "New York sales tax",
		"rate-numerator", (gint64)8875, "rate-denominator", (gint64)100000, "active", TRUE, NULL);
	save(f, rate);
	g_object_set(l, "quote-id", venture_entity_get_id(q), "description", "Consulting",
		"tax-code-id", venture_entity_get_id(rate), NULL);
	field(l, "quantity", "3");
	field(l, "unit-price", "19.99 USD");
	field(l, "discount-percent", "10");
	save(f, l);
	r = fresh(f, "quote", venture_entity_get_id(q));
	g_assert_cmpint(amount(r, "subtotal"), ==, 5997);
	g_assert_cmpint(amount(r, "discount"), ==, 600);
	g_assert_cmpint(amount(r, "tax"), ==, 479);
	g_assert_cmpint(amount(r, "total"), ==, 5876);

	action(f, q, "send");
	action(f, q, "accept");
	invoices = rows(f, "invoice");
	g_assert_cmpuint(invoices->len, ==, 1);
	invoice_id = venture_entity_get_id(g_ptr_array_index(invoices, 0));
	lines = rows(f, "invoice_line");
	for (i = 0; i < lines->len; i++)
	{
		VentureEntity *row = g_ptr_array_index(lines, i);
		gint64 owner = 0, code = 0;
		g_object_get(row, "invoice-id", &owner, "tax-code-id", &code, NULL);
		if (owner != invoice_id) continue;
		g_assert_cmpint(code, ==, venture_entity_get_id(rate));
		found++;
	}
	g_assert_cmpuint(found, ==, 1);
	balance = venture_settlement_service_invoice_balance(venture_settlement_service_get(f->db),
		invoice_id, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpint(venture_money_get_amount(balance), ==, 5876);
}

static void
test_lifecycle(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) q = quote(f, "Q-1");
	g_autoptr(VentureEntity) l = line(f, q);
	g_autoptr(VentureEntity) deal = record(f, "deal");
	g_autoptr(VentureEntity) current = fresh(f, "quote", venture_entity_get_id(q));
	g_autoptr(GPtrArray) invoices = NULL;
	g_autoptr(GPtrArray) events = NULL;
	g_autoptr(GPtrArray) deliveries = NULL;
	g_autoptr(VentureMoney) balance = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) contact = record(f, "contact");
	g_autoptr(VentureEntity) sequence = record(f, "sequence");
	g_autoptr(VentureEntity) step = record(f, "sequence_step");
	g_autoptr(VentureEntity) enrollment = record(f, "sequence_enrollment");
	g_object_set(deal, "name", "Services", "company-id", f->company, NULL);
	save(f, deal);
	/* Acceptance must also stop follow-ups through the same won transition. */
	g_object_set(contact, "name", "Buyer", "email", "buyer@example.com", NULL);
	save(f, contact);
	g_object_set(deal, "contact-id", venture_entity_get_id(contact), NULL);
	save(f, deal);
	g_object_set(sequence, "name", "Proposal follow-up", "active", TRUE, "timezone", "UTC",
		"send-window-start", (gint64)9, "send-window-end", (gint64)17,
		"weekdays", "1,2,3,4,5", "exit-on-deal-won", TRUE, NULL);
	save(f, sequence);
	g_object_set(step, "sequence-id", venture_entity_get_id(sequence), "position", (gint64)1,
		"active", TRUE, "subject", "Following up", "body", "Your proposal", NULL);
	save(f, step);
	g_object_set(enrollment, "sequence-id", venture_entity_get_id(sequence),
		"contact-id", venture_entity_get_id(contact), "deal-id", venture_entity_get_id(deal),
		"enrollment-reason", "Requested proposal", NULL);
	save(f, enrollment);
	g_object_set(current, "deal-id", venture_entity_get_id(deal), NULL);
	save(f, current);
	action(f, q, "send");
	status(f, q, "sent");
	deliveries = rows(f, "quote_delivery");
	g_assert_cmpuint(deliveries->len, ==, 1);
	action(f, q, "accept");
	status(f, q, "accepted");
	{
		g_autoptr(VentureEntity) exited = fresh(f, "sequence_enrollment", venture_entity_get_id(enrollment));
		g_autofree gchar *reason = NULL;
		gint enrollment_status;
		g_object_get(exited, "status", &enrollment_status, "exit-reason", &reason, NULL);
		g_assert_cmpint(enrollment_status, ==, 3);
		g_assert_cmpstr(reason, ==, "deal_won");
	}
	invoices = rows(f, "invoice");
	g_assert_cmpuint(invoices->len, ==, 1);
	balance = venture_settlement_service_invoice_balance(venture_settlement_service_get(f->db),
		venture_entity_get_id(g_ptr_array_index(invoices, 0)), NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpint(venture_money_get_amount(balance), ==, 5667);
	events = rows(f, "quote_event");
	g_assert_cmpuint(events->len, ==, 2);
	g_assert_cmpint(amount(g_ptr_array_index(events, 0), "total"), ==, 5667);
	g_clear_object(&current);
	current = fresh(f, "deal", venture_entity_get_id(deal));
	{
		gint stage;
		g_object_get(current, "stage", &stage, NULL);
		g_assert_cmpint(stage, ==, VENTURE_DEAL_STAGE_WON);
		{
			g_autoptr(GPtrArray) history = rows(f, "deal_stage_entry");
			g_assert_cmpuint(history->len, ==, 2);
		}
	}
}

static gint64
plan_price(Fixture *f, gboolean per_seat)
{
	g_autoptr(VentureEntity) plan = record(f, "plan");
	g_autoptr(VentureEntity) price = record(f, "plan_price");
	g_object_set(plan, "name", per_seat ? "Team" : "Solo", "code", per_seat ? "team" : "solo", "active", TRUE, NULL);
	save(f, plan);
	g_object_set(price, "plan-id", venture_entity_get_id(plan), "currency", "USD", "active", TRUE,
		"per-seat", per_seat, NULL);
	field(price, "amount", "30 USD");
	save(f, price);
	return venture_entity_get_id(price);
}

static gboolean
plan_line(Fixture *f, VentureEntity *q, gint64 price, const gchar *seats, const gchar *tax, GError **error)
{
	g_autoptr(VentureEntity) r = record(f, "quote_line");
	g_object_set(r, "quote-id", venture_entity_get_id(q), "description", "Team plan", "plan-price-id", price, NULL);
	field(r, "quantity", seats);
	if (tax != NULL)
		field(r, "tax-percent", tax);
	return venture_database_save(f->db, r, NULL, error);
}

/*
 * A quote whose line names a plan price starts that subscription in one
 * step once accepted: the price and seats come from the line, the
 * subscription and the quote point at each other, and the acceptance
 * invoice leaves the plan line to the subscription's own first invoice.
 * A second start is refused, from the quote or behind its back. If this
 * regresses, an accepted subscription quote is billed twice for its first
 * period, retyped by hand, or starts two subscriptions.
 */
static void
test_start_subscription(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) q = quote(f, "Q-SUB");
	g_autoptr(VentureEntity) consulting = line(f, q);
	g_autoptr(VentureEntity) current = NULL;
	g_autoptr(VentureEntity) sub = NULL;
	g_autoptr(VentureEntity) again = NULL;
	g_autoptr(VentureEntity) direct = record(f, "billing_request");
	g_autoptr(GPtrArray) invoices = NULL;
	g_autoptr(GPtrArray) plan_lines = NULL;
	g_autoptr(VentureMoney) balance = NULL;
	g_autoptr(GError) error = NULL;
	gint64 team = plan_price(f, TRUE), solo = plan_price(f, FALSE), subscription_id = 0, quote_id = 0;
	(void)data;
	/* A plan line may not carry a tax or a discount the subscription would
	 * not charge, a flat price takes one seat, and a quote starts one. */
	g_assert_false(plan_line(f, q, team, "3", "5", &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
	g_clear_error(&error);
	g_assert_false(plan_line(f, q, solo, "2", NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
	g_clear_error(&error);
	/* Nor a tax rate other than the plan price's own. */
	{
		g_autoptr(VentureEntity) rate = record(f, "tax_code");
		g_autoptr(VentureEntity) taxed = record(f, "quote_line");
		g_object_set(rate, "code", "SUB", "name", "Sales tax", "rate-numerator", (gint64)8875,
			"rate-denominator", (gint64)100000, "active", TRUE, NULL);
		save(f, rate);
		g_object_set(taxed, "quote-id", venture_entity_get_id(q), "description", "Team plan", "plan-price-id", team,
			"tax-code-id", venture_entity_get_id(rate), NULL);
		field(taxed, "quantity", "3");
		g_assert_false(venture_database_save(f->db, taxed, NULL, &error));
		g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
		g_clear_error(&error);
	}
	g_assert_true(plan_line(f, q, team, "3", NULL, &error));
	g_assert_no_error(error);
	g_assert_false(plan_line(f, q, solo, "1", NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
	g_clear_error(&error);
	plan_lines = rows(f, "quote_line");
	g_assert_cmpuint(plan_lines->len, ==, 2);
	/* The line is priced from the plan: three seats at $30. */
	g_assert_cmpint(amount(g_ptr_array_index(plan_lines, 1), "unit-price"), ==, 3000);
	current = fresh(f, "quote", venture_entity_get_id(q));
	g_assert_cmpint(amount(current, "total"), ==, 5667 + 9000);

	action(f, q, "send");
	g_clear_object(&again);
	again = request(f, q, "start-subscription");
	g_assert_false(venture_database_save(f->db, again, NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
	g_clear_error(&error);
	action(f, q, "accept");
	invoices = rows(f, "invoice");
	g_assert_cmpuint(invoices->len, ==, 1);
	balance = venture_settlement_service_invoice_balance(venture_settlement_service_get(f->db),
		venture_entity_get_id(g_ptr_array_index(invoices, 0)), NULL, &error);
	g_assert_no_error(error);
	/* Consulting only; the plan is billed by the subscription. */
	g_assert_cmpint(venture_money_get_amount(balance), ==, 5667);

	g_clear_object(&again);
	again = request(f, q, "start-subscription");
	save(f, again);
	g_object_get(again, "result-subscription-id", &subscription_id, NULL);
	g_assert_cmpint(subscription_id, >, 0);
	g_clear_object(&current);
	current = fresh(f, "quote", venture_entity_get_id(q));
	g_assert_cmpint(integer(current, "subscription-id"), ==, subscription_id);
	sub = fresh(f, "customer_subscription", subscription_id);
	g_object_get(sub, "quote-id", &quote_id, NULL);
	g_assert_cmpint(quote_id, ==, venture_entity_get_id(q));
	g_assert_cmpint(integer(sub, "seats"), ==, 3);
	g_assert_cmpint(integer(sub, "plan-price-id"), ==, team);
	g_assert_cmpint(integer(sub, "company-id"), ==, f->company);
	g_clear_pointer(&invoices, g_ptr_array_unref);
	invoices = rows(f, "invoice");
	g_assert_cmpuint(invoices->len, ==, 2);
	g_clear_pointer(&balance, venture_money_free);
	balance = venture_settlement_service_invoice_balance(venture_settlement_service_get(f->db),
		venture_entity_get_id(g_ptr_array_index(invoices, 1)), NULL, &error);
	g_assert_cmpint(venture_money_get_amount(balance), ==, 9000);

	/* Twice from the quote, and once around it through billing. */
	g_clear_object(&again);
	again = request(f, q, "start-subscription");
	g_assert_false(venture_database_save(f->db, again, NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
	g_clear_error(&error);
	g_object_set(direct, "action", "start", "company-id", f->company, "plan-price-id", team,
		"quote-id", venture_entity_get_id(q), NULL);
	field(direct, "at", "2026-01-01");
	g_assert_false(venture_database_save(f->db, direct, NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
	g_clear_error(&error);
	g_clear_pointer(&invoices, g_ptr_array_unref);
	invoices = rows(f, "customer_subscription");
	g_assert_cmpuint(invoices->len, ==, 1);
	(void)consulting;
}

/*
 * A subscription line quotes what the subscription's first invoice will
 * charge, tax included: the price's own rate when it has one, else the
 * customer's address rate, and nothing for an exempt customer. The
 * started subscription's invoice then asks for exactly the quote's total.
 * If this regresses, the customer signs for $90.00 and is invoiced $99.00.
 */
static void
test_plan_line_tax(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) rate = record(f, "tax_code");
	g_autoptr(VentureEntity) jurisdiction = record(f, "tax_jurisdiction");
	g_autoptr(VentureEntity) rule = record(f, "tax_rule");
	g_autoptr(VentureEntity) price = NULL, q = NULL, current = NULL, start = NULL, company = NULL;
	g_autoptr(GPtrArray) lines = NULL, invoices = NULL;
	g_autoptr(VentureMoney) balance = NULL;
	g_autoptr(GError) error = NULL;
	gint64 team = plan_price(f, TRUE), solo = plan_price(f, FALSE), code = 0;
	(void)data;
	g_object_set(rate, "code", "TEN", "name", "Ten percent", "rate-numerator", (gint64)10,
		"rate-denominator", (gint64)100, "active", TRUE, NULL);
	save(f, rate);
	price = fresh(f, "plan_price", team);
	g_object_set(price, "tax-code-id", venture_entity_get_id(rate), NULL);
	save(f, price);

	/* The price's code: three seats at $30 plus 10%. */
	q = quote(f, "Q-TAXED");
	g_assert_true(plan_line(f, q, team, "3", NULL, &error));
	g_assert_no_error(error);
	lines = rows(f, "quote_line");
	g_object_get(g_ptr_array_index(lines, lines->len - 1), "tax-code-id", &code, NULL);
	g_assert_cmpint(code, ==, venture_entity_get_id(rate));
	current = fresh(f, "quote", venture_entity_get_id(q));
	g_assert_cmpint(amount(current, "tax"), ==, 900);
	g_assert_cmpint(amount(current, "total"), ==, 9900);
	action(f, q, "send");
	action(f, q, "accept");
	start = request(f, q, "start-subscription");
	save(f, start);
	invoices = rows(f, "invoice");
	g_assert_cmpuint(invoices->len, ==, 1);
	balance = venture_settlement_service_invoice_balance(venture_settlement_service_get(f->db),
		venture_entity_get_id(g_ptr_array_index(invoices, 0)), NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpint(venture_money_get_amount(balance), ==, 9900);
	g_clear_object(&q);
	g_clear_object(&current);

	/* No code: the customer's address rate, 8.875% on $30, half to even. */
	g_object_set(jurisdiction, "code", "QUOTE", "name", "Quote rate", "kind", "sales",
		"rate-scaled", (gint64)88750, NULL);
	field(jurisdiction, "effective-from", "2020-01-01");
	save(f, jurisdiction);
	g_object_set(rule, "jurisdiction-id", venture_entity_get_id(jurisdiction), "state", "NY", "active", TRUE, NULL);
	save(f, rule);
	company = fresh(f, "company", f->company);
	g_object_set(company, "address-state", "NY", NULL);
	save(f, company);
	q = quote(f, "Q-ADDRESS");
	g_assert_true(plan_line(f, q, solo, "1", NULL, &error));
	g_assert_no_error(error);
	current = fresh(f, "quote", venture_entity_get_id(q));
	g_assert_cmpint(amount(current, "total"), ==, 3266);
	g_clear_object(&q);
	g_clear_object(&current);

	/* An exempt customer is quoted no tax, with a code or without. */
	g_object_set(company, "tax-exempt", TRUE, "tax-exempt-reason", "Resale", NULL);
	save(f, company);
	q = quote(f, "Q-EXEMPT");
	g_assert_true(plan_line(f, q, solo, "1", NULL, &error));
	g_assert_no_error(error);
	current = fresh(f, "quote", venture_entity_get_id(q));
	g_assert_cmpint(amount(current, "total"), ==, 3000);
}

/* A 6% address rule for PA, and the buyer in PA. */
static gint64
address_rule(Fixture *f)
{
	g_autoptr(VentureEntity) jurisdiction = record(f, "tax_jurisdiction");
	g_autoptr(VentureEntity) rule = record(f, "tax_rule");
	g_autoptr(VentureEntity) company = fresh(f, "company", f->company);
	g_object_set(jurisdiction, "code", "PA", "name", "Pennsylvania", "kind", "sales", "rate-scaled", (gint64)60000, NULL);
	field(jurisdiction, "effective-from", "2020-01-01");
	save(f, jurisdiction);
	g_object_set(rule, "jurisdiction-id", venture_entity_get_id(jurisdiction), "state", "PA", "active", TRUE, NULL);
	save(f, rule);
	g_object_set(company, "address-state", "PA", NULL);
	save(f, company);
	return venture_entity_get_id(rule);
}

/* Ten at $100, of @product and at @code when they are not 0. */
static VentureEntity *
ten_hundreds(Fixture *f, const gchar *number, gint64 product, gint64 code)
{
	VentureEntity *q = quote(f, number);
	g_autoptr(VentureEntity) l = record(f, "quote_line");
	g_object_set(l, "quote-id", venture_entity_get_id(q), "description", "Work", "product-id", product, "tax-code-id", code, NULL);
	field(l, "quantity", "10");
	field(l, "unit-price", "100 USD");
	save(f, l);
	return q;
}

/* Sends and accepts @q, whose total must be @expected before and on its
 * invoice; returns the invoice's line. */
static VentureEntity *
accepted_line(Fixture *f, VentureEntity *q, gint64 expected)
{
	g_autoptr(VentureEntity) current = NULL;
	g_autoptr(VentureMoney) balance = NULL;
	g_autoptr(GPtrArray) lines = NULL;
	g_autoptr(GError) error = NULL;
	gint64 invoice = 0;
	action(f, q, "accept");
	current = fresh(f, "quote", venture_entity_get_id(q));
	g_assert_cmpint(amount(current, "total"), ==, expected);
	g_object_get(current, "invoice-id", &invoice, NULL);
	balance = venture_settlement_service_invoice_balance(venture_settlement_service_get(f->db), invoice, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpint(venture_money_get_amount(balance), ==, expected);
	lines = rows(f, "invoice_line");
	return g_object_ref(g_ptr_array_index(lines, lines->len - 1));
}

/* The quote names the tax its invoice will charge, and the invoice asks for
 * what was accepted even when the rate has changed since (#960). */
static void
test_address_tax(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) rate = record(f, "tax_code");
	g_autoptr(VentureEntity) product = record(f, "product");
	g_autoptr(VentureEntity) rule = NULL, company = NULL;
	g_autoptr(VentureEntity) q = NULL, coded = NULL, exempt = NULL, free = NULL, later = NULL;
	g_autoptr(VentureEntity) current = NULL, a = NULL, b = NULL, c = NULL, d = NULL, e = NULL;
	g_autoptr(GPtrArray) lines = NULL;
	g_autofree gchar *shown = NULL;
	gint64 jurisdiction = 0, item = 0;
	gboolean flagged = FALSE;
	(void)data;
	rule = fresh(f, "tax_rule", address_rule(f));
	g_object_set(rate, "code", "TEN", "name", "Ten percent", "rate-numerator", (gint64)10,
		"rate-denominator", (gint64)100, "active", TRUE, NULL);
	save(f, rate);
	g_object_set(product, "name", "Book", "tax-exempt", TRUE, NULL);
	save(f, product);

	q = ten_hundreds(f, "Q-PA", 0, 0);
	current = fresh(f, "quote", venture_entity_get_id(q));
	g_assert_cmpint(amount(current, "tax"), ==, 6000);
	g_assert_cmpint(amount(current, "total"), ==, 106000);
	lines = rows(f, "quote_line");
	shown = venture_quote_service_describe_tax(venture_database_get_quote_service(f->db), current, g_ptr_array_index(lines, 0));
	g_assert_cmpstr(shown, ==, "Pennsylvania (6%)");
	coded = ten_hundreds(f, "Q-CODE", 0, venture_entity_get_id(rate));
	exempt = ten_hundreds(f, "Q-BOOK", venture_entity_get_id(product), 0);
	action(f, q, "send");
	action(f, coded, "send");
	action(f, exempt, "send");

	/* The rule stops levying after the customer was sent $1,060.00. */
	g_object_set(rule, "active", FALSE, NULL);
	save(f, rule);
	a = accepted_line(f, q, 106000);
	g_assert_cmpint(amount(a, "tax-amount"), ==, 6000);
	g_object_get(a, "tax-jurisdiction-id", &jurisdiction, NULL);
	g_assert_cmpint(jurisdiction, >, 0);
	b = accepted_line(f, coded, 110000);
	/* An exempt product stays exempt: the invoice line names it. */
	c = accepted_line(f, exempt, 100000);
	g_object_get(c, "product-id", &item, "tax-exempt", &flagged, NULL);
	g_assert_cmpint(item, ==, venture_entity_get_id(product));
	g_assert_true(flagged);

	/* And the other way: a rule made after sending adds nothing. */
	later = ten_hundreds(f, "Q-LATER", 0, 0);
	action(f, later, "send");
	g_object_set(rule, "active", TRUE, NULL);
	save(f, rule);
	d = accepted_line(f, later, 100000);

	/* An exempt customer is quoted none, by code or by address. */
	company = fresh(f, "company", f->company);
	g_object_set(company, "tax-exempt", TRUE, "tax-exempt-reason", "Resale", NULL);
	save(f, company);
	free = ten_hundreds(f, "Q-FREE", 0, venture_entity_get_id(rate));
	action(f, free, "send");
	e = accepted_line(f, free, 100000);
}

/* Slices of a taxed quote add up to the accepted total and its tax. */
static void
test_address_tax_progress(Fixture *f, gconstpointer data)
{
	const gint64 percents[] = { 33, 33, 34 };
	g_autoptr(VentureEntity) product = record(f, "product");
	g_autoptr(VentureEntity) q = NULL, l = NULL, current = NULL;
	g_autoptr(GPtrArray) lines = NULL;
	gint64 total = 0, tax = 0, book = 0;
	guint i;
	(void)data;
	address_rule(f);
	g_object_set(product, "name", "Book", "tax-exempt", TRUE, NULL);
	save(f, product);
	q = ten_hundreds(f, "Q-SLICES", 0, 0);
	g_object_set(q, "billing-mode", "progress", NULL);
	{
		g_autoptr(VentureEntity) header = fresh(f, "quote", venture_entity_get_id(q));
		g_object_set(header, "billing-mode", "progress", NULL);
		save(f, header);
	}
	l = record(f, "quote_line");
	g_object_set(l, "quote-id", venture_entity_get_id(q), "description", "Book", "product-id", venture_entity_get_id(product), NULL);
	field(l, "quantity", "1");
	field(l, "unit-price", "50.01 USD");
	save(f, l);
	action(f, q, "send");
	action(f, q, "accept");
	current = fresh(f, "quote", venture_entity_get_id(q));
	g_assert_cmpint(amount(current, "total"), ==, 111001);
	for (i = 0; i < G_N_ELEMENTS(percents); i++)
	{
		g_autoptr(GError) error = NULL;
		g_autoptr(VentureMoney) rest = venture_progress_service_remaining(venture_progress_service_get(f->db), VENTURE_QUOTE(current), &error);
		g_autoptr(VentureMoney) balance = NULL;
		g_autoptr(VentureEntity) invoice = venture_progress_service_invoice(venture_progress_service_get(f->db),
			VENTURE_QUOTE(current), i == 2 ? 0 : percents[i], i == 2 ? rest : NULL, NULL, &error);
		g_assert_no_error(error);
		balance = venture_settlement_service_invoice_balance(venture_settlement_service_get(f->db),
			venture_entity_get_id(invoice), NULL, &error);
		g_assert_no_error(error);
		total += venture_money_get_amount(balance);
	}
	g_assert_cmpint(total, ==, 111001);
	lines = rows(f, "invoice_line");
	for (i = 0; i < lines->len; i++)
	{
		gboolean exempt = FALSE;
		g_object_get(g_ptr_array_index(lines, i), "tax-exempt", &exempt, NULL);
		tax += amount(g_ptr_array_index(lines, i), "tax-amount");
		if (exempt)
			book += amount(g_ptr_array_index(lines, i), "income-amount");
	}
	g_assert_cmpint(tax, ==, 6000);
	g_assert_cmpint(book, ==, 5001);
}

/* A process refusing its won stage must roll back the issued invoice too. */
static void
test_pipeline_refusal(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) q = quote(f, "Required-field");
	g_autoptr(VentureEntity) l = line(f, q);
	g_autoptr(VentureEntity) deal = record(f, "deal");
	g_autoptr(VentureEntity) current = fresh(f, "quote", venture_entity_get_id(q));
	g_autoptr(VentureEntity) accept = NULL;
	g_autoptr(VentureEntity) won = NULL;
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_PIPELINE_STAGE);
	g_autoptr(GPtrArray) invoices = NULL;
	g_autoptr(GPtrArray) entries = NULL;
	g_autoptr(GError) error = NULL;
	(void)data;
	g_object_set(deal, "name", "Needs approval", NULL);
	save(f, deal);
	g_object_set(current, "deal-id", venture_entity_get_id(deal), NULL);
	save(f, current);
	venture_query_add_filter_string(query, "kind", VENTURE_FILTER_OP_EQ, "won", NULL);
	won = venture_database_find_one(f->db, query, &error);
	g_assert_nonnull(won);
	g_object_set(won, "required-fields", "next_step", NULL);
	save(f, won);
	action(f, q, "send");
	accept = request(f, q, "accept");
	g_assert_false(venture_database_save(f->db, accept, NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
	status(f, q, "sent");
	invoices = rows(f, "invoice");
	entries = rows(f, "deal_stage_entry");
	g_assert_cmpuint(invoices->len, ==, 0);
	g_assert_cmpuint(entries->len, ==, 1);
}

static gboolean
fail_invoice(VentureDatabase *db, VentureEntity *r, VentureEntity *previous, gpointer data, GError **error)
{
	g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION, "Injected invoice failure");
	return FALSE;
}

static void
test_rollback(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) q = quote(f, "Q-1");
	g_autoptr(VentureEntity) l = line(f, q);
	g_autoptr(VentureEntity) a = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) events = NULL;
	g_autoptr(GPtrArray) invoices = NULL;
	action(f, q, "send");
	venture_database_add_save_validator(f->db, VENTURE_TYPE_INVOICE, fail_invoice, NULL, NULL);
	a = request(f, q, "accept");
	g_assert_false(venture_database_save(f->db, a, NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
	status(f, q, "sent");
	events = rows(f, "quote_event");
	invoices = rows(f, "invoice");
	g_assert_cmpuint(events->len, ==, 1);
	g_assert_cmpuint(invoices->len, ==, 0);
}

static void
test_freeze(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) q = quote(f, "Q-1");
	g_autoptr(VentureEntity) l = line(f, q);
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) current = fresh(f, "quote", venture_entity_get_id(q));
	field(current, "status", "accepted");
	g_assert_false(venture_database_save(f->db, current, NULL, &error));
	g_assert_nonnull(strstr(error->message, "VentureQuoteService"));
	g_clear_error(&error);
	action(f, q, "send");
	field(l, "unit-price", "1 USD");
	g_assert_false(venture_database_save(f->db, l, NULL, &error));
	g_clear_error(&error);
	g_assert_false(venture_database_delete(f->db, l, NULL, &error));
	g_clear_error(&error);
	action(f, q, "revise");
	status(f, q, "superseded");
	{
		g_autoptr(GPtrArray) quotes = rows(f, "quote");
		g_autoptr(GPtrArray) lines = rows(f, "quote_line");
		gint64 revision;
		g_assert_cmpuint(quotes->len, ==, 2);
		g_assert_cmpuint(lines->len, ==, 2);
		g_object_get(g_ptr_array_index(quotes, 1), "revision", &revision, NULL);
		g_assert_cmpint(revision, ==, 2);
	}
}

static void
test_prices(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) q = quote(f, "Priced");
	g_autoptr(VentureEntity) product = record(f, "product");
	g_autoptr(VentureEntity) list = record(f, "price_list");
	g_autoptr(VentureEntity) item = record(f, "price_list_item");
	g_autoptr(VentureEntity) l = record(f, "quote_line");
	g_object_set(product, "name", "Service", NULL);
	field(product, "list-price", "50 USD");
	save(f, product);
	g_object_set(list, "name", "Default", "currency", "USD", "is-default", TRUE, NULL);
	save(f, list);
	g_object_set(item, "price-list-id", venture_entity_get_id(list), "product-id", venture_entity_get_id(product), NULL);
	field(item, "unit-price", "42 USD");
	field(item, "min-quantity", "2");
	save(f, item);
	g_object_set(l, "quote-id", venture_entity_get_id(q), "product-id", venture_entity_get_id(product), "description", "Service", NULL);
	field(l, "quantity", "3");
	save(f, l);
	g_assert_cmpint(amount(l, "unit-price"), ==, 4200);
	{
		g_autoptr(VentureEntity) customer = fresh(f, "company", f->company);
		g_autoptr(VentureEntity) special = record(f, "price_list");
		g_autoptr(VentureEntity) tier = record(f, "price_list_item");
		g_autoptr(VentureEntity) next = record(f, "quote_line");
		g_autofree gchar *id = NULL;
		g_object_set(special, "name", "Customer terms", "currency", "USD", NULL);
		save(f, special);
		g_object_set(tier, "price-list-id", venture_entity_get_id(special), "product-id", venture_entity_get_id(product), NULL);
		field(tier, "unit-price", "35 USD");
		save(f, tier);
		id = g_strdup_printf("%" G_GINT64_FORMAT, venture_entity_get_id(special));
		field(customer, "default-price-list-id", id);
		save(f, customer);
		g_object_set(next, "quote-id", venture_entity_get_id(q), "product-id", venture_entity_get_id(product), "description", "Customer rate", NULL);
		field(next, "quantity", "3");
		save(f, next);
		g_assert_cmpint(amount(next, "unit-price"), ==, 3500);
	}

}

static void
test_scope(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) q = quote(f, "Q-1");
	g_autoptr(VentureEntity) duplicate = record(f, "quote");
	g_autoptr(GError) error = NULL;
	g_object_set(duplicate, "number", "Q-1", "currency", "USD", NULL);
	g_assert_false(venture_database_save(f->db, duplicate, NULL, &error));
	g_clear_error(&error);
	{
		g_autoptr(VentureEntity) org = record(f, "organization");
		g_autoptr(VentureEntity) q2 = record(f, "quote");
		g_object_set(org, "name", "Other", NULL);
		save(f, org);
		venture_entity_set_organization_id(q2, venture_entity_get_id(org));
		g_object_set(q2, "number", "Q-1", "currency", "USD", NULL);
		save(f, q2);
		g_object_set(q2, "company-id", f->company, NULL);
		g_assert_false(venture_database_save(f->db, q2, NULL, &error));
		g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND);
	}
}

static void
test_stale(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) q = quote(f, "Q-1");
	g_autoptr(VentureEntity) l = line(f, q);
	g_autoptr(VentureEntity) a = request(f, q, "send");
	g_autoptr(GError) error = NULL;
	field(l, "unit-price", "30 USD");
	save(f, l);
	g_assert_false(venture_database_save(f->db, a, NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT);
	status(f, q, "draft");
}

typedef struct { gboolean done; GBytes *body; GError *error; } HttpResult;

static void
http_done(GObject *source, GAsyncResult *result, gpointer data)
{
	HttpResult *r = data;
	r->body = soup_session_send_and_read_finish(SOUP_SESSION(source), result, &r->error);
	r->done = TRUE;
}

static guint
http(SoupSession *session, const gchar *base, const gchar *method, const gchar *path, const gchar *body, gchar **response)
{
	g_autofree gchar *url = g_strconcat(base, path, NULL);
	g_autoptr(SoupMessage) message = soup_message_new(method, url);
	HttpResult r = { FALSE, NULL, NULL };
	guint code;
	soup_message_set_flags(message, SOUP_MESSAGE_NO_REDIRECT);
	if (g_object_get_data(G_OBJECT(session), "quote-test-bearer") != NULL)
		soup_message_headers_replace(soup_message_get_request_headers(message), "Authorization",
			g_object_get_data(G_OBJECT(session), "quote-test-bearer"));
	if (body != NULL)
	{
		g_autoptr(GBytes) bytes = g_bytes_new(body, strlen(body));
		soup_message_set_request_body_from_bytes(message, "application/json", bytes);
	}
	soup_session_send_and_read_async(session, message, G_PRIORITY_DEFAULT, NULL, http_done, &r);
	while (!r.done) g_main_context_iteration(NULL, TRUE);
	g_assert_no_error(r.error);
	*response = g_strndup(g_bytes_get_data(r.body, NULL), g_bytes_get_size(r.body));
	code = soup_message_get_status(message);
	g_bytes_unref(r.body);
	return code;
}

typedef struct { gboolean done; gchar *out; gchar *err; GError *error; } CliResult;
static void
cli_done(GObject *source, GAsyncResult *result, gpointer data)
{
	CliResult *r = data;
	g_subprocess_communicate_utf8_finish(G_SUBPROCESS(source), result, &r->out, &r->err, &r->error);
	r->done = TRUE;
}

static void
test_http(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) q = quote(f, "Public-proposal");
	g_autoptr(VentureEntity) l = line(f, q);
	g_autoptr(VentureEntity) current = NULL;
	g_autoptr(VentureWebServer) server = NULL;
	g_autoptr(SoupSession) session = soup_session_new();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = g_dir_make_tmp("venture-quotes-http-XXXXXX", NULL);
	g_autofree gchar *base = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *body = NULL;
	g_autofree gchar *token = NULL;
	guint port = 0;
	g_object_set(f->config, "server-bind-address", "127.0.0.1", "server-port", (gint64)port,
		"security-require-auth", FALSE, "state-dir", dir, NULL);
	server = venture_web_server_new(f->context, &error);
	g_assert_no_error(error);
	g_assert_true(venture_web_server_start(server, &error));
	g_assert_no_error(error);
	port = venture_web_server_get_port(server);
	base = g_strdup_printf("http://127.0.0.1:%u", port);
	/* An invalid staging flag must never publish a draft immediately. */
	path = g_strdup_printf("/api/v1/quotes/%" G_GINT64_FORMAT "/send?stage=typo", venture_entity_get_id(q));
	g_assert_cmpuint(http(session, base, "POST", path, "{}", &body), ==, 400);
	status(f, q, "draft");
	g_clear_pointer(&body, g_free);
	g_clear_pointer(&path, g_free);
	path = g_strdup_printf("/api/v1/quotes/%" G_GINT64_FORMAT "/send", venture_entity_get_id(q));
	g_assert_cmpuint(http(session, base, "POST", path, "{}", &body), ==, 200);
	g_clear_pointer(&body, g_free);
	g_assert_cmpuint(http(session, base, "GET", "/q/wrong-token", NULL, &body), ==, 404);
	g_clear_pointer(&body, g_free);
	g_assert_cmpuint(http(session, base, "POST", "/api/v1/quotes/999999/send", "{}", &body), ==, 404);
	g_clear_pointer(&body, g_free);
	current = fresh(f, "quote", venture_entity_get_id(q));
	g_object_get(current, "acceptance-token", &token, NULL);
	g_assert_cmpuint(strlen(token), ==, 64);
	g_clear_pointer(&path, g_free);
	path = g_strconcat("/q/", token, NULL);
	g_assert_cmpuint(http(session, base, "GET", path, NULL, &body), ==, 200);
	g_assert_nonnull(strstr(body, "Public-proposal"));
	g_assert_nonnull(strstr(body, "56.67"));
	g_assert_null(strstr(body, "company_id"));
	g_assert_null(strstr(body, "/e/"));
	g_clear_pointer(&body, g_free);
	g_clear_pointer(&path, g_free);
	path = g_strconcat("/q/", token, "/accept", NULL);
	g_assert_cmpuint(http(session, base, "POST", path, "{\"accepted_by\":\"Public Buyer\"}", &body), ==, 200);
	status(f, q, "accepted");
	{
		g_autoptr(GPtrArray) events = rows(f, "quote_event");
		g_autofree gchar *method = NULL;
		g_object_get(g_ptr_array_index(events, 1), "method", &method, NULL);
		g_assert_cmpstr(method, ==, "web");
	}
	{
		g_autoptr(VentureEntity) q2 = quote(f, "CLI");
		g_autoptr(VentureEntity) l2 = line(f, q2);
		g_autoptr(GSubprocessLauncher) launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE);
		g_autoptr(GSubprocess) child = NULL;
		g_autofree gchar *id = g_strdup_printf("%" G_GINT64_FORMAT, venture_entity_get_id(q2));
		const gchar *args[] = { VENTURE_TEST_BIN_DIR "/venturectl", "--server", base, "quote", "send", id, NULL };
		CliResult r = { FALSE, NULL, NULL, NULL };
		g_subprocess_launcher_unsetenv(launcher, "VENTURE_TOKEN");
		child = g_subprocess_launcher_spawnv(launcher, args, &error);
		g_assert_no_error(error);
		g_subprocess_communicate_utf8_async(child, NULL, NULL, cli_done, &r);
		while (!r.done) g_main_context_iteration(NULL, TRUE);
		g_assert_no_error(r.error);
		g_assert_true(g_subprocess_get_successful(child));
		status(f, q2, "sent");
		g_free(r.out);
		g_free(r.err);
	}
	venture_web_server_stop(server);
	g_clear_object(&server);
	g_object_set(f->config, "security-require-auth", TRUE, NULL);
	server = venture_web_server_new(f->context, &error);
	g_assert_no_error(error);
	g_assert_true(venture_web_server_start(server, &error));
	g_assert_no_error(error);
	/* A restart on port 0 is a new port; the old base points at nothing. */
	g_clear_pointer(&base, g_free);
	base = g_strdup(venture_web_server_get_base_url(server));
	g_clear_pointer(&body, g_free);
	g_clear_pointer(&path, g_free);
	path = g_strconcat("/q/", token, NULL);
	g_assert_cmpuint(http(session, base, "GET", path, NULL, &body), ==, 200);
	g_clear_pointer(&body, g_free);
	g_assert_cmpuint(http(session, base, "GET", "/quotes/1/print", NULL, &body), ==, 302);
	g_clear_pointer(&body, g_free);
	g_assert_cmpuint(http(session, base, "POST", "/api/v1/quotes/1/send", "{}", &body), ==, 401);
	{
		guint i;
		guint code = 0;
		for (i = 0; i < 32; i++)
		{
			g_clear_pointer(&body, g_free);
			code = http(session, base, "GET", "/q/wrong-token", NULL, &body);
		}
		g_assert_cmpuint(code, ==, 429);
	}
	venture_config_set_module_enabled(f->config, "quotes", FALSE);
	g_clear_pointer(&body, g_free);
	g_assert_cmpuint(http(session, base, "GET", path, NULL, &body), ==, 404);
	g_assert_cmpuint(venture_entity_registry_lookup(venture_entity_registry_get_default(), "quote"), ==, G_TYPE_INVALID);
	g_assert_null(venture_report_registry_lookup(venture_context_get_report_registry(f->context), "quotes"));
	venture_config_set_module_enabled(f->config, "quotes", TRUE);
	venture_web_server_stop(server);
	g_clear_object(&server);
	venture_test_remove_tree(dir);
}

/* A sent quote and the server its customer opens it on. */
typedef struct {
	VentureEntity *quote;
	VentureEntity *line;
	VentureWebServer *server;
	SoupSession *session;
	gchar *dir;
	gchar *url;
} CustomerPage;

static void
customer_page_open(CustomerPage *page, Fixture *f)
{
	g_autoptr(VentureEntity) sent = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *token = NULL;
	page->quote = quote(f, "Customer-page");
	page->line = line(f, page->quote);
	action(f, page->quote, "send");
	sent = fresh(f, "quote", venture_entity_get_id(page->quote));
	g_object_get(sent, "acceptance-token", &token, NULL);
	page->dir = g_dir_make_tmp("venture-quotes-customer-XXXXXX", &error);
	g_assert_no_error(error);
	g_object_set(f->config, "server-bind-address", "127.0.0.1", "server-port", (gint64)0,
		"security-require-auth", FALSE, "state-dir", page->dir, NULL);
	page->server = venture_web_server_new(f->context, &error);
	g_assert_no_error(error);
	g_assert_true(venture_web_server_start(page->server, &error));
	g_assert_no_error(error);
	page->url = g_strdup_printf("http://127.0.0.1:%u/q/%s", venture_web_server_get_port(page->server), token);
	page->session = soup_session_new_with_options("timeout", 60, NULL);
}

static void
customer_page_close(CustomerPage *page)
{
	venture_web_server_stop(page->server);
	g_clear_object(&page->server);
	g_clear_object(&page->session);
	g_clear_object(&page->line);
	g_clear_object(&page->quote);
	venture_test_remove_tree(page->dir);
	g_free(page->dir);
	g_free(page->url);
}

/* One press of the page's Accept button. */
typedef struct {
	SoupMessage *message;
	HttpResult result;
	gchar *page;
} Press;

static void
press_accept(CustomerPage *page, Press *press, const gchar *by)
{
	g_autofree gchar *form = soup_form_encode("accepted_by", by, NULL);
	press->message = soup_message_new_from_encoded_form("POST", page->url, g_steal_pointer(&form));
	soup_session_send_and_read_async(page->session, press->message, G_PRIORITY_DEFAULT, NULL, http_done, &press->result);
}

static guint
press_answered(Press *press)
{
	while (!press->result.done) g_main_context_iteration(NULL, TRUE);
	g_assert_no_error(press->result.error);
	press->page = g_strndup(g_bytes_get_data(press->result.body, NULL), g_bytes_get_size(press->result.body));
	return soup_message_get_status(press->message);
}

static void
press_clear(Press *press)
{
	g_clear_object(&press->message);
	g_clear_pointer(&press->result.body, g_bytes_unref);
	g_clear_pointer(&press->page, g_free);
}

/* One acceptance is one action, one event under @by and one invoice. */
static void
assert_accepted_once(Fixture *f, VentureEntity *q, const gchar *by)
{
	g_autoptr(GPtrArray) actions = rows(f, "quote_action");
	g_autoptr(GPtrArray) events = rows(f, "quote_event");
	g_autoptr(GPtrArray) invoices = rows(f, "invoice");
	g_autofree gchar *recorded = NULL;
	status(f, q, "accepted");
	/* The send, then the acceptance. */
	g_assert_cmpuint(actions->len, ==, 2);
	g_assert_cmpuint(events->len, ==, 2);
	g_assert_cmpuint(invoices->len, ==, 1);
	g_object_get(g_ptr_array_index(events, 1), "accepted-by", &recorded, NULL);
	g_assert_cmpstr(recorded, ==, by);
}

/* Breaks if a customer who presses Accept again, or reloads the answer, is
 * told that the quote they accepted cannot be accepted. */
static void
test_accept_twice(Fixture *f, gconstpointer data)
{
	CustomerPage page = { NULL };
	Press first = { NULL }, second = { NULL };
	g_autoptr(VentureEntity) before = NULL;
	g_autoptr(VentureEntity) after = NULL;
	customer_page_open(&page, f);
	press_accept(&page, &first, "Alex Buyer");
	g_assert_cmpuint(press_answered(&first), ==, 200);
	g_assert_nonnull(strstr(first.page, "Quote accepted"));
	before = fresh(f, "quote", venture_entity_get_id(page.quote));
	press_accept(&page, &second, "Somebody Else");
	g_assert_cmpuint(press_answered(&second), ==, 200);
	g_assert_cmpstr(second.page, ==, first.page);
	after = fresh(f, "quote", venture_entity_get_id(page.quote));
	g_assert_cmpint(venture_entity_get_version(after), ==, venture_entity_get_version(before));
	assert_accepted_once(f, page.quote, "Alex Buyer");
	press_clear(&first);
	press_clear(&second);
	customer_page_close(&page);
}

/* Holds the first acceptance at its commit until the second press is sent. */
typedef struct {
	GMutex lock;
	GCond cond;
	gboolean second_sent;
	gboolean held;
	gboolean overlapped;
} DoublePress;

static void
second_press_sent(SoupMessage *message, gpointer data)
{
	DoublePress *race = data;
	g_mutex_lock(&race->lock);
	race->second_sent = TRUE;
	g_cond_signal(&race->cond);
	g_mutex_unlock(&race->lock);
}

static void
hold_first_commit(VentureDatabase *database, const gchar *sql, gpointer data)
{
	DoublePress *race = data;
	g_mutex_lock(&race->lock);
	if (!race->held && g_str_equal(sql, "COMMIT"))
	{
		gint64 deadline = g_get_monotonic_time() + 20 * G_TIME_SPAN_SECOND;
		race->held = TRUE;
		while (!race->second_sent)
			if (!g_cond_wait_until(&race->cond, &race->lock, deadline)) break;
		race->overlapped = race->second_sent;
	}
	g_mutex_unlock(&race->lock);
}

/* Breaks if the second of two quick presses, sent before the first is
 * recorded, is told that the quote cannot be accepted. */
static void
test_accept_at_once(Fixture *f, gconstpointer data)
{
	CustomerPage page = { NULL };
	Press first = { NULL }, second = { NULL };
	DoublePress race = { 0 };
	g_mutex_init(&race.lock);
	g_cond_init(&race.cond);
	customer_page_open(&page, f);
	venture_database_set_statement_hook(f->db, hold_first_commit, &race);
	press_accept(&page, &first, "Alex Buyer");
	press_accept(&page, &second, "Alex Buyer");
	g_signal_connect(second.message, "wrote-body", G_CALLBACK(second_press_sent), &race);
	g_assert_cmpuint(press_answered(&first), ==, 200);
	g_assert_cmpuint(press_answered(&second), ==, 200);
	venture_database_set_statement_hook(f->db, NULL, NULL);
	g_assert_true(race.overlapped);
	g_assert_nonnull(strstr(first.page, "Quote accepted"));
	g_assert_cmpstr(second.page, ==, first.page);
	assert_accepted_once(f, page.quote, "Alex Buyer");
	press_clear(&first);
	press_clear(&second);
	customer_page_close(&page);
	g_mutex_clear(&race.lock);
	g_cond_clear(&race.cond);
}

/* The quote's validity has run out, whether or not the sweep has said so. */
static void
let_validity_run_out(Fixture *f, VentureEntity *q)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *sql = g_strdup_printf("UPDATE quotes SET valid_until = '2020-01-01T00:00:00Z' WHERE id = %" G_GINT64_FORMAT,
		venture_entity_get_id(q));
	g_assert_true(venture_database_execute(f->db, sql, NULL, &error));
	g_assert_no_error(error);
}

/* Breaks if a quote that nobody accepted is answered as accepted. @data is
 * the state it is in when the customer presses Accept. */
static void
test_accept_refused(Fixture *f, gconstpointer data)
{
	const gchar *state = data;
	const gchar *expected = state;
	CustomerPage page = { NULL };
	Press press = { NULL };
	g_autoptr(GPtrArray) invoices = NULL;
	customer_page_open(&page, f);
	if (g_str_equal(state, "declined"))
		action(f, page.quote, "decline");
	else if (g_str_equal(state, "superseded"))
		action(f, page.quote, "revise");
	else
	{
		let_validity_run_out(f, page.quote);
		if (g_str_equal(state, "expired")) action(f, page.quote, "expire");
		else expected = "sent";
	}
	status(f, page.quote, expected);
	press_accept(&page, &press, "Alex Buyer");
	g_assert_cmpuint(press_answered(&press), ==, 400);
	g_assert_nonnull(strstr(press.page, "This quote cannot be accepted"));
	status(f, page.quote, expected);
	invoices = rows(f, "invoice");
	g_assert_cmpuint(invoices->len, ==, 0);
	press_clear(&press);
	customer_page_close(&page);
}

static void
test_report(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) q = quote(f, "Report");
	g_autoptr(VentureEntity) l = line(f, q);
	g_autoptr(VentureEntity) still_sent = quote(f, "Still sent");
	g_autoptr(VentureEntity) still_sent_line = line(f, still_sent);
	g_autoptr(VentureReportResult) result = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) node = NULL;
	g_autofree gchar *json = NULL;
	g_autoptr(VentureDateRange) period = venture_date_range_new_all_time();
	VentureReport *report = venture_report_registry_lookup(venture_context_get_report_registry(f->context), "quotes");
	g_assert_nonnull(report);
	action(f, q, "send");
	action(f, q, "accept");
	action(f, still_sent, "send");
	result = venture_report_generate(report, f->context, period, NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(result);
	node = venture_report_result_to_json(result);
	json = venture_json_to_string(node, FALSE);
	g_assert_nonnull(strstr(json, "acceptance_rate"));
	g_assert_nonnull(strstr(json, "sent_win_rate"));
	{
		GPtrArray *metrics = venture_report_result_get_metrics(result);
		guint i;
		gboolean found = FALSE;
		gboolean found_win_rate = FALSE;
		gboolean found_acceptance_rate = FALSE;
		for (i = 0; i < metrics->len; i++)
		{
			VentureMetric *metric = g_ptr_array_index(metrics, i);
			if (g_strcmp0(venture_metric_get_key(metric), "accepted_count") == 0)
			{
				g_assert_cmpfloat(metric->number, ==, 1.0);
				found = TRUE;
			}
			if (g_strcmp0(venture_metric_get_key(metric), "sent_win_rate") == 0)
			{
				g_assert_cmpfloat(metric->number, ==, 1.0);
				found_win_rate = TRUE;
			}
			if (g_strcmp0(venture_metric_get_key(metric), "acceptance_rate") == 0)
			{
				g_assert_cmpfloat(metric->number, ==, 0.5);
				found_acceptance_rate = TRUE;
			}
		}
		g_assert_true(found);
		g_assert_true(found_win_rate);
		g_assert_true(found_acceptance_rate);
	}
}

static void
test_staged(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) q = quote(f, "Staged");
	g_autoptr(VentureEntity) l = line(f, q);
	g_autoptr(VentureEntity) a = NULL;
	g_autoptr(GError) error = NULL;
	VentureConfirmationStore *store = venture_context_get_confirmations(f->context);
	VentureConfirmation *confirmation;
	VentureActor origin;
	origin.kind = VENTURE_ACTOR_KIND_AI;
	origin.name = "assistant";
	origin.prompt = "Accept the quote for Alex Buyer";
	origin.request_id = NULL;
	origin.approved_by = NULL;
	action(f, q, "send");
	a = request(f, q, "accept");
	confirmation = venture_confirmation_store_stage(store, VENTURE_AUDIT_ACTION_CREATE, a, NULL, &origin, "assistant", &error);
	g_assert_no_error(error);
	g_assert_nonnull(confirmation);
	status(f, q, "sent");
	g_assert_true(venture_confirmation_store_approve(store, venture_confirmation_get_id(confirmation), "owner", &error));
	g_assert_no_error(error);
	status(f, q, "accepted");
}

static void
test_expiry(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) q = quote(f, "Expiring");
	g_autoptr(VentureEntity) l = line(f, q);
	g_autoptr(VentureEntity) current = fresh(f, "quote", venture_entity_get_id(q));
	g_autoptr(GDateTime) now = venture_time_now();
	g_autoptr(GDateTime) until = g_date_time_add_seconds(now, 1);
	g_autoptr(GError) error = NULL;
	g_object_set(current, "valid-until", until, NULL);
	save(f, current);
	action(f, q, "send");
	g_usleep(1200000);
	g_clear_pointer(&now, g_date_time_unref);
	now = venture_time_now();
	g_assert_cmpint(venture_quote_service_sweep(venture_database_get_quote_service(f->db), f->org, now, &error), ==, 1);
	g_assert_no_error(error);
	status(f, q, "expired");
	g_assert_cmpint(venture_quote_service_sweep(venture_database_get_quote_service(f->db), f->org, now, &error), ==, 0);
	g_assert_no_error(error);
}

static void
test_decline(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) q = quote(f, "Declined");
	g_autoptr(VentureEntity) l = line(f, q);
	g_autoptr(VentureEntity) a = NULL;
	g_autoptr(GError) error = NULL;
	action(f, q, "send");
	a = request(f, q, "decline");
	g_object_set(a, "reason", "", NULL);
	g_assert_false(venture_database_save(f->db, a, NULL, &error));
	g_clear_error(&error);
	action(f, q, "decline");
	status(f, q, "declined");
	g_clear_object(&a);
	a = request(f, q, "accept");
	g_assert_false(venture_database_save(f->db, a, NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
}

static void
test_upgrade(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) org = NULL;
	/* Model the prior schema as a history prefix when later modules exist. */
	g_assert_true(venture_database_execute(f->db, "UPDATE organizations SET quote_valid_days = NULL; DELETE FROM schema_migrations WHERE version >= 150", NULL, &error));
	g_assert_no_error(error);
	g_assert_true(venture_database_migrate(f->db, venture_entity_registry_get_default(), &error));
	g_assert_no_error(error);
	org = fresh(f, "organization", f->org);
	{
		gint64 days;
		g_object_get(org, "quote-valid-days", &days, NULL);
		g_assert_cmpint(days, ==, 30);
	}
	g_assert_true(venture_database_migrate(f->db, venture_entity_registry_get_default(), &error));
	g_assert_no_error(error);
}

static GError *
veto_action(VentureQuoteService *service, VentureEntity *q, const gchar *action_name, gpointer data)
{
	return g_error_new_literal(VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED, "Approval required by quote policy");
}

static void
test_veto(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) q = quote(f, "Policy");
	g_autoptr(VentureEntity) l = line(f, q);
	g_autoptr(VentureEntity) a = request(f, q, "send");
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) events = NULL;
	g_signal_connect(venture_database_get_quote_service(f->db), "before-action", G_CALLBACK(veto_action), NULL);
	g_assert_false(venture_database_save(f->db, a, NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED);
	status(f, q, "draft");
	events = rows(f, "quote_event");
	g_assert_cmpuint(events->len, ==, 0);
}

static void
test_draft_removal(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) q = quote(f, "Editable");
	g_autoptr(VentureEntity) l = line(f, q);
	g_autoptr(VentureEntity) current = NULL;
	g_autoptr(GError) error = NULL;
	g_assert_true(venture_database_delete(f->db, l, NULL, &error));
	g_assert_no_error(error);
	current = fresh(f, "quote", venture_entity_get_id(q));
	g_assert_cmpint(amount(current, "total"), ==, 0);
	g_assert_true(venture_database_restore(f->db, l, NULL, &error));
	g_assert_no_error(error);
	g_clear_object(&current);
	current = fresh(f, "quote", venture_entity_get_id(q));
	g_assert_cmpint(amount(current, "total"), ==, 5667);
}

static gboolean
forge_state(VentureDatabase *db, VentureEntity *r, VentureEntity *previous, gpointer data, GError **error)
{
	g_object_set(r, "status", VENTURE_QUOTE_ACCEPTED, NULL);
	return TRUE;
}

static void
test_validator_boundary(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) q = quote(f, "Protected");
	g_autoptr(GError) error = NULL;
	venture_database_add_save_validator(f->db, VENTURE_TYPE_QUOTE, forge_state, NULL, NULL);
	g_object_set(q, "terms", "Changed", NULL);
	g_assert_false(venture_database_save(f->db, q, NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
	status(f, q, "draft");
}

/* Tax is computed on the discounted net, never on the pre-discount subtotal. */
static void
test_percentage_parts(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureMoney) subtotal = venture_money_new_for_currency(10000, "USD");
	g_autoptr(VentureMoney) discount = NULL;
	g_autoptr(VentureMoney) net = NULL;
	g_autoptr(VentureMoney) tax = NULL;
	g_autoptr(VentureMoney) total = NULL;
	g_autoptr(GError) error = NULL;
	(void)f;
	(void)data;
	g_assert_true(venture_quote_percentage_parts(subtotal, 10, 5, &discount, &net, &tax, &total, &error));
	g_assert_no_error(error);
	g_assert_cmpint(venture_money_get_amount(discount), ==, 1000);
	g_assert_cmpint(venture_money_get_amount(net), ==, 9000);
	g_assert_cmpint(venture_money_get_amount(tax), ==, 450);
	g_assert_cmpint(venture_money_get_amount(total), ==, 9450);
}

/* The discount gate uses the ordinary confirmation queue, including for a
 * generic quote_action save. No sent evidence may precede approval. */
static void
test_discount_approval(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureSettingValue) enabled = NULL;
	g_autoptr(VentureSettingValue) threshold = NULL;
	g_autoptr(VentureEntity) q = NULL;
	g_autoptr(VentureEntity) l = NULL;
	g_autoptr(GPtrArray) pending = NULL;
	g_autoptr(GPtrArray) deliveries = NULL;
	g_autoptr(VentureEntity) author = g_object_new(VENTURE_TYPE_USER,
		"username", "quote-author", "active", TRUE, "role", VENTURE_USER_ROLE_OWNER, NULL);
	g_autoptr(VentureEntity) approver = g_object_new(VENTURE_TYPE_USER,
		"username", "quote-approver", "active", TRUE, "role", VENTURE_USER_ROLE_OWNER, NULL);
	g_autofree gchar *confirmation_id = NULL;
	g_autoptr(VentureAccessScope) scope = NULL;
	VentureAuthPrincipal principal = {0};
	gint scenario = GPOINTER_TO_INT(data);
	save(f, author);
	save(f, approver);
	principal.authenticated = TRUE;
	principal.user_id = venture_entity_get_id(author);
	principal.role = VENTURE_USER_ROLE_OWNER;
	scope = venture_access_policy_enter(venture_database_get_access_policy(f->db), &principal);
	enabled = venture_settings_set(f->context, f->org, "quotes.discount-approval", "true", NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(enabled);
	threshold = venture_settings_set(f->context, f->org, "quotes.max-line-discount-percent", scenario == 3 ? "10" : "5", NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(threshold);
	if (scenario == 7)
	{
		g_autoptr(VentureSettingValue) role = venture_settings_set(f->context, f->org,
			"quotes.discount-approver", "admin", NULL, &error);
		g_assert_no_error(error);
		g_assert_nonnull(role);
	}
	q = quote(f, "Discount approval");
	l = line(f, q);
	g_assert_cmpint(integer(q, "author-user-id"), ==, venture_entity_get_id(author));
	{
		g_autoptr(VentureEntity) forged = fresh(f, "quote", venture_entity_get_id(q));
		g_object_set(forged, "author-user-id", venture_entity_get_id(approver), NULL);
		g_assert_false(venture_database_save(f->db, forged, NULL, &error));
		g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED);
		g_clear_error(&error);
	}
	if (scenario == 3)
	{
		action(f, q, "send");
		status(f, q, "sent");
		pending = venture_confirmation_store_list_pending(venture_context_get_confirmations(f->context));
		g_assert_cmpuint(pending->len, ==, 0);
		return;
	}
	g_assert_false(try_action(f, q, scenario == 4 ? "share" : "send", &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_AI_CONFIRMATION_REQUIRED);
	g_clear_error(&error);
	status(f, q, "draft");
	deliveries = rows(f, "quote_delivery");
	g_assert_cmpuint(deliveries->len, ==, 0);
	pending = venture_confirmation_store_list_pending(venture_context_get_confirmations(f->context));
	g_assert_cmpuint(pending->len, ==, 1);
	confirmation_id = g_strdup(venture_confirmation_get_id(g_ptr_array_index(pending, 0)));
	g_assert_false(venture_confirmation_store_approve_as(venture_context_get_confirmations(f->context),
		venture_confirmation_get_id(g_ptr_array_index(pending, 0)), "quote-author", VENTURE_USER_ROLE_OWNER, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED);
	g_clear_error(&error);
	status(f, q, "draft");
	if (scenario == 0)
	{
		g_autoptr(VentureEntity) generic = request(f, q, "send");
		VentureConfirmation *proposal = venture_confirmation_store_stage(venture_context_get_confirmations(f->context),
			VENTURE_AUDIT_ACTION_CREATE, generic, NULL, NULL, "api", &error);
		g_autofree gchar *generic_id = NULL;
		g_assert_no_error(error);
		g_assert_nonnull(proposal);
		generic_id = g_strdup(venture_confirmation_get_id(proposal));
		g_assert_false(venture_confirmation_store_approve_as(venture_context_get_confirmations(f->context),
			generic_id, "forged approver", VENTURE_USER_ROLE_OWNER, &error));
		g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_AI_CONFIRMATION_REQUIRED);
		g_clear_error(&error);
		status(f, q, "draft");
		g_assert_true(venture_confirmation_store_reject(venture_context_get_confirmations(f->context), generic_id, "quote-author", &error));
		g_assert_no_error(error);
	}
	/* Retrying a send must retain one request and one notification. */
	g_assert_false(try_action(f, q, scenario == 4 ? "share" : "send", &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_AI_CONFIRMATION_REQUIRED);
	g_clear_error(&error);
	g_clear_pointer(&pending, g_ptr_array_unref);
	pending = venture_confirmation_store_list_pending(venture_context_get_confirmations(f->context));
	g_assert_cmpuint(pending->len, ==, 1);
	{
		g_autoptr(GPtrArray) notices = rows(f, "notification");
		g_assert_cmpuint(notices->len, ==, 1);
		g_assert_cmpint(integer(g_ptr_array_index(notices, 0), "user-id"), ==, venture_entity_get_id(approver));
	}
	if (scenario == 1 || scenario == 6)
	{
		g_autoptr(VentureEntity) current = fresh(f, "quote_line", venture_entity_get_id(l));
		if (scenario == 6) g_object_set(current, "description", "Changed scope of work", NULL);
		else field(current, "discount-percent", "20");
		save(f, current);
	}
	g_clear_object(&scope);
	principal.user_id = venture_entity_get_id(approver);
	if (scenario == 7) principal.role = VENTURE_USER_ROLE_ADMIN;
	scope = venture_access_policy_enter(venture_database_get_access_policy(f->db), &principal);
	if (scenario != 7)
	{
		g_autoptr(VentureAccessScope) limited = NULL;
		VentureAuthPrincipal administrator = principal;
		administrator.role = VENTURE_USER_ROLE_ADMIN;
		limited = venture_access_policy_enter(venture_database_get_access_policy(f->db), &administrator);
		g_assert_false(venture_confirmation_store_approve_as(venture_context_get_confirmations(f->context),
			confirmation_id, "quote-approver", VENTURE_USER_ROLE_OWNER, &error));
		g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED);
		g_clear_error(&error);
	}
	if (scenario == 1 || scenario == 6)
	{
		g_assert_false(venture_confirmation_store_approve_as(venture_context_get_confirmations(f->context),
			confirmation_id, "quote-approver", VENTURE_USER_ROLE_OWNER, &error));
		g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT);
		status(f, q, "draft");
		return;
	}
	if (scenario == 2)
	{
		g_assert_false(venture_confirmation_store_reject(venture_context_get_confirmations(f->context),
			confirmation_id, "quote-approver", &error));
		g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
		g_clear_error(&error);
		g_assert_true(venture_confirmation_store_reject_with_reason(venture_context_get_confirmations(f->context),
			confirmation_id, "quote-approver", "Discount exceeds margin", &error));
		g_assert_no_error(error);
		status(f, q, "draft");
		return;
	}
	g_assert_true(venture_confirmation_store_approve_as(venture_context_get_confirmations(f->context),
		confirmation_id, "quote-approver", VENTURE_USER_ROLE_OWNER, &error));
	g_assert_no_error(error);
	status(f, q, "sent");
	g_assert_false(venture_confirmation_store_approve_as(venture_context_get_confirmations(f->context),
		confirmation_id, "quote-approver", VENTURE_USER_ROLE_OWNER, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND);
	g_clear_error(&error);
	g_clear_pointer(&deliveries, g_ptr_array_unref);
	deliveries = rows(f, "quote_delivery");
	g_assert_cmpuint(deliveries->len, ==, 1);
	{
		g_autoptr(VentureEntity) revision = request(f, q, "revise");
		g_autoptr(VentureEntity) next = NULL;
		save(f, revision);
		next = fresh(f, "quote", integer(revision, "result-quote-id"));
		g_assert_false(try_action(f, next, "send", &error));
		g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_AI_CONFIRMATION_REQUIRED);
		status(f, next, "draft");
	}
}

static void
test_discount_http(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) author = g_object_new(VENTURE_TYPE_USER, "username", "http-author", "active", TRUE, "role", VENTURE_USER_ROLE_OWNER, NULL);
	g_autoptr(VentureEntity) approver = g_object_new(VENTURE_TYPE_USER, "username", "http-approver", "active", TRUE, "role", VENTURE_USER_ROLE_OWNER, NULL);
	g_autoptr(VentureApiToken) author_token = venture_api_token_new();
	g_autoptr(VentureApiToken) approver_token = venture_api_token_new();
	g_autofree gchar *author_secret = venture_api_token_generate(author_token);
	g_autofree gchar *approver_secret = venture_api_token_generate(approver_token);
	g_autofree gchar *author_bearer = g_strconcat("Bearer ", author_secret, NULL);
	g_autofree gchar *approver_bearer = g_strconcat("Bearer ", approver_secret, NULL);
	g_autoptr(VentureAccessScope) scope = NULL;
	g_autoptr(VentureSettingValue) setting = NULL;
	g_autoptr(VentureEntity) q = NULL;
	g_autoptr(VentureEntity) l = NULL;
	g_autoptr(VentureWebServer) server = NULL;
	g_autoptr(SoupSession) session = soup_session_new();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = g_dir_make_tmp("venture-discount-http-XXXXXX", NULL);
	g_autofree gchar *base = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *body = NULL;
	g_autofree gchar *decision_path = NULL;
	VentureAuthPrincipal principal = {0};
	VentureConfirmation *pending;
	g_autoptr(GPtrArray) deliveries = NULL;
	(void)data;
	save(f, author);
	save(f, approver);
	g_object_set(author_token, "name", "test-author", "user-id", venture_entity_get_id(author), "role", VENTURE_USER_ROLE_OWNER, NULL);
	g_object_set(approver_token, "name", "test-approver", "user-id", venture_entity_get_id(approver), "role", VENTURE_USER_ROLE_OWNER, NULL);
	save(f, VENTURE_ENTITY(author_token));
	save(f, VENTURE_ENTITY(approver_token));
	principal.authenticated = TRUE;
	principal.user_id = venture_entity_get_id(author);
	principal.role = VENTURE_USER_ROLE_OWNER;
	scope = venture_access_policy_enter(venture_database_get_access_policy(f->db), &principal);
	setting = venture_settings_set(f->context, f->org, "quotes.discount-approval", "true", NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(setting);
	q = quote(f, "HTTP approval");
	l = line(f, q);
	g_clear_object(&scope);
	g_object_set(f->config, "server-bind-address", "127.0.0.1", "server-port", (gint64)0,
		"security-require-auth", TRUE, "state-dir", dir, NULL);
	server = venture_web_server_new(f->context, &error);
	g_assert_no_error(error);
	g_assert_true(venture_web_server_start(server, &error));
	g_assert_no_error(error);
	base = g_strdup_printf("http://127.0.0.1:%u", venture_web_server_get_port(server));
	path = g_strdup_printf("/api/v1/quotes/%" G_GINT64_FORMAT "/send", venture_entity_get_id(q));
	g_object_set_data(G_OBJECT(session), "quote-test-bearer", author_bearer);
	g_assert_cmpuint(http(session, base, "POST", path, "{}", &body), ==, 202);
	g_assert_nonnull(strstr(body, "staged"));
	g_clear_pointer(&body, g_free);
	g_clear_object(&q);
	q = fresh(f, "quote", integer(l, "quote-id"));
	{
		g_autofree gchar *edit_path = g_strdup_printf("/e/quote/%" G_GINT64_FORMAT "/edit", venture_entity_get_id(q));
		g_autofree gchar *page_path = g_strdup_printf("/e/quote/%" G_GINT64_FORMAT, venture_entity_get_id(q));
		g_assert_cmpuint(http(session, base, "GET", edit_path, NULL, &body), ==, 200);
		g_assert_nonnull(strstr(body, "name=\"terms\""));
		g_assert_null(strstr(body, "name=\"author-user-id\""));
		g_clear_pointer(&body, g_free);
		g_assert_cmpuint(http(session, base, "GET", page_path, NULL, &body), ==, 200);
		g_assert_nonnull(strstr(body, "Pending discount approval"));
		g_assert_nonnull(strstr(body, "approval threshold"));
		g_clear_pointer(&body, g_free);
	}
	pending = venture_confirmation_store_find_quote_discount(venture_context_get_confirmations(f->context), q);
	g_assert_nonnull(pending);
	decision_path = g_strdup_printf("/api/v1/confirmations/%s/approve", venture_confirmation_get_id(pending));
	g_assert_cmpuint(http(session, base, "POST", decision_path, "{}", &body), ==, 403);
	g_clear_pointer(&body, g_free);
	g_object_set_data(G_OBJECT(session), "quote-test-bearer", approver_bearer);
	g_assert_cmpuint(http(session, base, "POST", decision_path, "{}", &body), ==, 200);
	g_clear_pointer(&body, g_free);
	g_assert_cmpuint(http(session, base, "POST", decision_path, "{}", &body), ==, 404);
	status(f, q, "sent");
	deliveries = rows(f, "quote_delivery");
	g_assert_cmpuint(deliveries->len, ==, 1);
	venture_web_server_stop(server);
	g_clear_object(&server);
	venture_test_remove_tree(dir);
}

static void
test_discount_upgrade(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("venture-discount-upgrade-XXXXXX", NULL);
	g_autofree gchar *uri = g_strdup_printf("sqlite://%s/data.db", dir);
	g_autoptr(VentureConfig) config = venture_config_new();
	g_autoptr(VentureDatabase) db = NULL;
	g_autoptr(VentureContext) context = NULL;
	g_autoptr(VentureEntity) q = NULL;
	g_autoptr(GError) error = NULL;
	gint64 id, org_id;
	guint i;
	g_object_set(config, "state-dir", dir, NULL);
	db = venture_database_new(uri, &error);
	g_assert_no_error(error);
	g_assert_true(venture_database_migrate(db, venture_entity_registry_get_default(), &error));
	g_assert_no_error(error);
	context = venture_context_new(config, db);
	org_id = venture_context_get_default_organization_id(context);
	q = g_object_new(VENTURE_TYPE_QUOTE, "number", "Retained draft", "currency", "USD", "organization-id", org_id, NULL);
	g_assert_true(venture_database_save(db, q, NULL, &error));
	g_assert_no_error(error);
	id = venture_entity_get_id(q);
	g_assert_true(venture_database_execute(db,
		"DROP INDEX idx_quotes_author_user_id; ALTER TABLE quotes DROP COLUMN author_user_id;"
		"ALTER TABLE organizations DROP COLUMN quote_discount_approval;"
		"ALTER TABLE organizations DROP COLUMN quote_max_line_discount_percent;"
		"ALTER TABLE organizations DROP COLUMN quote_discount_approver;"
		"DELETE FROM schema_migrations WHERE version >= 994", NULL, &error));
	g_assert_no_error(error);
	g_clear_object(&q);
	g_clear_object(&context);
	g_clear_object(&db);
	for (i = 0; i < 2; i++)
	{
		g_autoptr(VentureEntity) org = NULL;
		g_autofree gchar *number = NULL;
		gboolean enabled = TRUE;
		db = venture_database_new(uri, &error);
		g_assert_no_error(error);
		g_assert_true(venture_database_migrate(db, venture_entity_registry_get_default(), &error));
		g_assert_no_error(error);
		context = venture_context_new(config, db);
		q = venture_database_get(db, VENTURE_TYPE_QUOTE, id, &error);
		g_assert_no_error(error);
		g_assert_nonnull(q);
		g_object_get(q, "number", &number, NULL);
		g_assert_cmpstr(number, ==, "Retained draft");
		g_assert_cmpint(integer(q, "author-user-id"), ==, 0);
		org = venture_database_get(db, VENTURE_TYPE_ORGANIZATION, org_id, &error);
		g_assert_no_error(error);
		g_object_get(org, "quote-discount-approval", &enabled, NULL);
		g_assert_false(enabled);
		g_clear_object(&q);
		g_clear_object(&context);
		g_clear_object(&db);
	}
	venture_test_remove_tree(dir);
}

/*
 * VENTURE #661: an accepted estimate changed afterwards asks the customer
 * to accept again. Revise was refused for an accepted quote, so a change
 * could not reach the customer at all. While the invoice the acceptance
 * issued is unpaid, revising voids it and makes a new draft revision that
 * has to be sent and accepted again; once money was paid on it the change
 * is a credit note, and revising is refused.
 */
static void
test_revise_accepted(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) q = quote(f, "Q-REACCEPT");
	g_autoptr(VentureEntity) paid_quote = quote(f, "Q-PAID");
	g_autoptr(VentureEntity) l1 = line(f, q);
	g_autoptr(VentureEntity) l2 = line(f, paid_quote);
	g_autoptr(VentureEntity) after = NULL;
	g_autoptr(VentureEntity) invoice = NULL;
	g_autoptr(VentureEntity) payment = NULL;
	g_autoptr(GError) error = NULL;
	gint64 invoice_id = 0;
	gint status = 0, invoice_status = 0;
	(void)data;
	action(f, q, "send");
	action(f, q, "accept");
	after = fresh(f, "quote", venture_entity_get_id(q));
	g_object_get(after, "invoice-id", &invoice_id, NULL);
	g_assert_cmpint(invoice_id, >, 0);
	action(f, q, "revise");
	g_clear_object(&after);
	after = fresh(f, "quote", venture_entity_get_id(q));
	g_object_get(after, "status", &status, NULL);
	g_assert_cmpint(status, ==, VENTURE_QUOTE_SUPERSEDED);
	invoice = fresh(f, "invoice", invoice_id);
	g_object_get(invoice, "status", &invoice_status, NULL);
	g_assert_cmpint(invoice_status, ==, VENTURE_INVOICE_STATUS_VOID);
	/* The revision is a draft the customer has not accepted. */
	{
		g_autoptr(VentureQuery) query = venture_query_new(type("quote"));
		g_autoptr(VentureEntity) revision = NULL;
		gint revision_status = -1;
		venture_query_add_filter_int(query, "parent-id", VENTURE_FILTER_OP_EQ, venture_entity_get_id(q), NULL);
		revision = venture_database_find_one(f->db, query, &error);
		g_assert_no_error(error);
		g_assert_nonnull(revision);
		g_object_get(revision, "status", &revision_status, NULL);
		g_assert_cmpint(revision_status, ==, VENTURE_QUOTE_DRAFT);
	}

	/* Paid: the change is a credit note, not a revision. */
	action(f, paid_quote, "send");
	action(f, paid_quote, "accept");
	g_clear_object(&after);
	after = fresh(f, "quote", venture_entity_get_id(paid_quote));
	g_object_get(after, "invoice-id", &invoice_id, NULL);
	payment = record(f, "payment");
	g_object_set(payment, "customer-id", f->company, "invoice-id", invoice_id, "method", "manual", NULL);
	field(payment, "amount", "10 USD");
	field(payment, "date", "today");
	save(f, payment);
	g_assert_false(try_action(f, paid_quote, "revise", &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
	g_assert_nonnull(strstr(error->message, "credit note"));
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	venture_entity_registry_get_default();
	g_test_add_func("/quotes/discount-upgrade", test_discount_upgrade);
	g_test_add("/quotes/discount-http", Fixture, NULL, setup, test_discount_http, teardown);
	g_test_add("/quotes/revise-accepted", Fixture, NULL, setup, test_revise_accepted, teardown);
	g_test_add("/quotes/discount-approval", Fixture, NULL, setup, test_discount_approval, teardown);
	g_test_add("/quotes/discount-stale", Fixture, GINT_TO_POINTER(1), setup, test_discount_approval, teardown);
	g_test_add("/quotes/discount-stale-description", Fixture, GINT_TO_POINTER(6), setup, test_discount_approval, teardown);
	g_test_add("/quotes/discount-reject", Fixture, GINT_TO_POINTER(2), setup, test_discount_approval, teardown);
	g_test_add("/quotes/discount-under-limit", Fixture, GINT_TO_POINTER(3), setup, test_discount_approval, teardown);
	g_test_add("/quotes/discount-share", Fixture, GINT_TO_POINTER(4), setup, test_discount_approval, teardown);
	g_test_add("/quotes/discount-admin", Fixture, GINT_TO_POINTER(7), setup, test_discount_approval, teardown);
	g_test_add("/quotes/percentage-parts", Fixture, NULL, setup, test_percentage_parts, teardown);
	g_test_add("/quotes/delivery-mail", Fixture, NULL, setup, test_delivery_mail, teardown);
	g_test_add("/quotes/delivery-remind", Fixture, NULL, setup, test_delivery_remind, teardown);
	g_test_add("/quotes/delivery-recipient-rollback", Fixture, NULL, setup, test_delivery_recipient_rollback, teardown);
	g_test_add("/quotes/delivery-repeated-send", Fixture, NULL, setup, test_delivery_transaction, teardown);
	g_test_add("/quotes/delivery-transaction-rollback", Fixture, GINT_TO_POINTER(1), setup, test_delivery_transaction, teardown);
	g_test_add("/quotes/records", Fixture, NULL, setup, test_records, teardown);
	g_test_add("/quotes/tax-code", Fixture, NULL, setup, test_tax_code, teardown);
	g_test_add("/quotes/totals", Fixture, NULL, setup, test_totals, teardown);
	g_test_add("/quotes/pipeline-refusal", Fixture, NULL, setup, test_pipeline_refusal, teardown);
	g_test_add("/quotes/lifecycle", Fixture, NULL, setup, test_lifecycle, teardown);
	g_test_add("/quotes/start-subscription", Fixture, NULL, setup, test_start_subscription, teardown);
	g_test_add("/quotes/plan-line-tax", Fixture, NULL, setup, test_plan_line_tax, teardown);
	g_test_add("/quotes/address-tax", Fixture, NULL, setup, test_address_tax, teardown);
	g_test_add("/quotes/address-tax-progress", Fixture, NULL, setup, test_address_tax_progress, teardown);
	g_test_add("/quotes/rollback", Fixture, NULL, setup, test_rollback, teardown);
	g_test_add("/quotes/freeze-revision", Fixture, NULL, setup, test_freeze, teardown);
	g_test_add("/quotes/prices", Fixture, NULL, setup, test_prices, teardown);
	g_test_add("/quotes/scope", Fixture, NULL, setup, test_scope, teardown);
	g_test_add("/quotes/stale", Fixture, NULL, setup, test_stale, teardown);
	g_test_add("/quotes/http", Fixture, NULL, setup, test_http, teardown);
	g_test_add("/quotes/accept-twice", Fixture, NULL, setup, test_accept_twice, teardown);
	g_test_add("/quotes/accept-at-once", Fixture, NULL, setup, test_accept_at_once, teardown);
	g_test_add("/quotes/accept-refused/declined", Fixture, "declined", setup, test_accept_refused, teardown);
	g_test_add("/quotes/accept-refused/superseded", Fixture, "superseded", setup, test_accept_refused, teardown);
	g_test_add("/quotes/accept-refused/expired", Fixture, "expired", setup, test_accept_refused, teardown);
	g_test_add("/quotes/accept-refused/run-out", Fixture, "run-out", setup, test_accept_refused, teardown);
	g_test_add("/quotes/report", Fixture, NULL, setup, test_report, teardown);
	g_test_add("/quotes/staged", Fixture, NULL, setup, test_staged, teardown);
	g_test_add("/quotes/expiry", Fixture, NULL, setup, test_expiry, teardown);
	g_test_add("/quotes/decline", Fixture, NULL, setup, test_decline, teardown);
	g_test_add("/quotes/upgrade", Fixture, NULL, setup, test_upgrade, teardown);
	g_test_add("/quotes/veto", Fixture, NULL, setup, test_veto, teardown);
	g_test_add("/quotes/draft-removal", Fixture, NULL, setup, test_draft_removal, teardown);
	g_test_add("/quotes/validator-boundary", Fixture, NULL, setup, test_validator_boundary, teardown);
	return g_test_run();
}
