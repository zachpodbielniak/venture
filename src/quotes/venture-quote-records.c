/* Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later */
#include "venture.h"
#include <vk-kernels.h>

GType
venture_quote_status_get_type(void)
{
	static gsize type_id;
	static const GEnumValue values[] = {
		{ 0, "VENTURE_QUOTE_DRAFT", "draft" },
		{ 1, "VENTURE_QUOTE_SENT", "sent" },
		{ 2, "VENTURE_QUOTE_ACCEPTED", "accepted" },
		{ 3, "VENTURE_QUOTE_DECLINED", "declined" },
		{ 4, "VENTURE_QUOTE_EXPIRED", "expired" },
		{ 5, "VENTURE_QUOTE_SUPERSEDED", "superseded" },
		{ 0, NULL, NULL }
	};
	if (g_once_init_enter(&type_id))
	{
		GType result = g_enum_register_static("VentureQuoteStatus", values);
		g_once_init_leave(&type_id, result);
	}
	return type_id;
}

static const VentureFieldDecl price_list_fields[] = {
	VENTURE_FIELD("name", "Name", NULL, VENTURE_FIELD_KIND_STRING, VENTURE_COLUMN_FLAG_NOT_NULL),
	VENTURE_FIELD("currency", "Currency", NULL, VENTURE_FIELD_KIND_STRING, VENTURE_COLUMN_FLAG_NONE),
	VENTURE_FIELD("is-default", "Is default", NULL, VENTURE_FIELD_KIND_BOOLEAN, VENTURE_COLUMN_FLAG_NONE)
};
VENTURE_DEFINE_ENTITY(VenturePriceList, venture_price_list, price_list_fields)

static const VentureFieldDecl price_list_item_fields[] = {
	VENTURE_FIELD_REF("price-list-id", "Price-list", NULL, "price_list", VENTURE_COLUMN_FLAG_NOT_NULL),
	VENTURE_FIELD_REF("product-id", "Product", NULL, "product", VENTURE_COLUMN_FLAG_NOT_NULL),
	VENTURE_FIELD_MONEY("unit-price", "Unit-price", NULL),
	VENTURE_FIELD("min-quantity", "Min quantity", NULL, VENTURE_FIELD_KIND_INTEGER, VENTURE_COLUMN_FLAG_NONE)
};
VENTURE_DEFINE_ENTITY(VenturePriceListItem, venture_price_list_item, price_list_item_fields)

static const VentureFieldDecl quote_fields[] = {
	VENTURE_FIELD("number", "Number", NULL, VENTURE_FIELD_KIND_STRING, VENTURE_COLUMN_FLAG_NOT_NULL | VENTURE_COLUMN_FLAG_UNIQUE_ORGANIZATION),
	VENTURE_FIELD("revision", "Revision", NULL, VENTURE_FIELD_KIND_INTEGER, VENTURE_COLUMN_FLAG_NONE),
	VENTURE_FIELD_REF("parent-id", "Parent", NULL, "quote", VENTURE_COLUMN_FLAG_NONE),
	VENTURE_FIELD_REF("venture-id", "Venture", NULL, "venture", VENTURE_COLUMN_FLAG_NONE),
	VENTURE_FIELD_REF("company-id", "Company", NULL, "company", VENTURE_COLUMN_FLAG_NONE),
	VENTURE_FIELD_REF("contact-id", "Attention of", NULL, "contact", VENTURE_COLUMN_FLAG_SAME_PARENT),
	VENTURE_FIELD_REF("deal-id", "Deal", NULL, "deal", VENTURE_COLUMN_FLAG_NONE),
	VENTURE_FIELD_ENUM("status", "Status", "Use the actions on the quote to change its status", venture_quote_status_get_type, VENTURE_COLUMN_FLAG_INDEXED),
	VENTURE_FIELD("issued-at", "Issued at", NULL, VENTURE_FIELD_KIND_DATETIME, VENTURE_COLUMN_FLAG_NONE),
	VENTURE_FIELD("valid-until", "Valid until", NULL, VENTURE_FIELD_KIND_DATETIME, VENTURE_COLUMN_FLAG_NONE),
	VENTURE_FIELD("currency", "Currency", NULL, VENTURE_FIELD_KIND_STRING, VENTURE_COLUMN_FLAG_NONE),
	VENTURE_FIELD_TEXT("service-address", "Service address", "Where the quoted work will take place; shown to the customer"),
	VENTURE_FIELD("terms", "Terms", NULL, VENTURE_FIELD_KIND_TEXT, VENTURE_COLUMN_FLAG_NONE),
	VENTURE_FIELD("notes", "Notes", NULL, VENTURE_FIELD_KIND_TEXT, VENTURE_COLUMN_FLAG_NONE),
	VENTURE_FIELD("acceptance-token", "Acceptance token", NULL, VENTURE_FIELD_KIND_STRING, VENTURE_COLUMN_FLAG_SENSITIVE),
	VENTURE_FIELD_REF("invoice-id", "Invoice", NULL, "invoice", VENTURE_COLUMN_FLAG_NONE),
	VENTURE_FIELD("billing-mode", "Billing mode", "full (default: invoiced on acceptance), after_work (a draft invoice, issued when the job is invoiced) or progress",
		VENTURE_FIELD_KIND_STRING, VENTURE_COLUMN_FLAG_NONE),
	VENTURE_FIELD_MONEY("subtotal", "Subtotal", NULL),
	VENTURE_FIELD_MONEY("discount", "Discount", NULL),
	VENTURE_FIELD_MONEY("tax", "Tax", NULL),
	VENTURE_FIELD_MONEY("total", "Total", NULL),
	VENTURE_FIELD_REF("subscription-id", "Started subscription", "Set by Start subscription on an accepted quote",
		"customer_subscription", VENTURE_COLUMN_FLAG_NONE),
	VENTURE_FIELD_REF("author-user-id", "Author", "Authenticated creator; service-owned", "user", VENTURE_COLUMN_FLAG_IMMUTABLE | VENTURE_COLUMN_FLAG_TECHNICAL)
};
VENTURE_DEFINE_ENTITY_WITH_CODE(VentureQuote, venture_quote, quote_fields,
	venture_entity_class_set_create_path(VENTURE_ENTITY_CLASS(klass), "/quotes/compose");
	venture_entity_class_set_reference_view(VENTURE_ENTITY_CLASS(klass), "company-id", "Customers");)

static const VentureFieldDecl quote_line_fields[] = {
	VENTURE_FIELD_REF("quote-id", "Quote", NULL, "quote", VENTURE_COLUMN_FLAG_NOT_NULL),
	VENTURE_FIELD_REF("product-id", "Product", NULL, "product", VENTURE_COLUMN_FLAG_NONE),
	VENTURE_FIELD("description", "Description", NULL, VENTURE_FIELD_KIND_STRING, VENTURE_COLUMN_FLAG_NOT_NULL),
	VENTURE_FIELD("quantity", "Quantity", "Whole units", VENTURE_FIELD_KIND_INTEGER, VENTURE_COLUMN_FLAG_NONE),
	VENTURE_FIELD_MONEY("unit-price", "Unit-price", NULL),
	VENTURE_FIELD("discount-percent", "Discount percent", NULL, VENTURE_FIELD_KIND_INTEGER, VENTURE_COLUMN_FLAG_NONE),
	VENTURE_FIELD("tax-percent", "Tax percent", NULL, VENTURE_FIELD_KIND_INTEGER, VENTURE_COLUMN_FLAG_NONE),
	VENTURE_FIELD("position", "Position", NULL, VENTURE_FIELD_KIND_INTEGER, VENTURE_COLUMN_FLAG_NONE),
	VENTURE_FIELD_REF("plan-price-id", "Subscription price", "A plan price started as a subscription once the quote is accepted; the quantity is its seats",
		"plan_price", VENTURE_COLUMN_FLAG_NONE),
	/* The same exact rate an invoice line takes, so the quote asks for what
	 * its invoice will: a whole percent cannot say 8.875%. */
	VENTURE_FIELD_REF("tax-code-id", "Tax code", "Exact rate and jurisdiction; used instead of tax-percent when set",
		"tax_code", VENTURE_COLUMN_FLAG_NONE),
	/* What the customer was asked for, written when the quote is sent and
	 * carried onto the acceptance invoice. Empty on a draft, and on a line
	 * sent before these existed. */
	VENTURE_FIELD_MONEY("tax-amount", "Quoted tax", "Frozen when the quote is sent"),
	VENTURE_FIELD_REF("tax-jurisdiction-id", "Tax jurisdiction", "Selected by the customer's address when the quote is sent",
		"tax_jurisdiction", VENTURE_COLUMN_FLAG_NONE),
	VENTURE_FIELD("tax-rate-scaled", "Quoted tax rate", "Percent times 10000 of the jurisdiction; 0 when exempt",
		VENTURE_FIELD_KIND_INTEGER, VENTURE_COLUMN_FLAG_NONE),
	VENTURE_FIELD("tax-exempt", "Tax exempt", "Frozen when the quote is sent, from the customer or the product",
		VENTURE_FIELD_KIND_BOOLEAN, VENTURE_COLUMN_FLAG_NONE)
};
VENTURE_DEFINE_ENTITY(VentureQuoteLine, venture_quote_line, quote_line_fields)

static const VentureFieldDecl quote_event_fields[] = {
	VENTURE_FIELD_REF("quote-id", "Quote", NULL, "quote", VENTURE_COLUMN_FLAG_NOT_NULL),
	VENTURE_FIELD("kind", "Kind", NULL, VENTURE_FIELD_KIND_STRING, VENTURE_COLUMN_FLAG_NONE),
	VENTURE_FIELD("accepted-by", "Accepted by", NULL, VENTURE_FIELD_KIND_STRING, VENTURE_COLUMN_FLAG_NONE),
	VENTURE_FIELD("accepted-at", "Accepted at", NULL, VENTURE_FIELD_KIND_DATETIME, VENTURE_COLUMN_FLAG_NONE),
	VENTURE_FIELD("method", "Method", NULL, VENTURE_FIELD_KIND_STRING, VENTURE_COLUMN_FLAG_NONE),
	VENTURE_FIELD("ip", "Ip", NULL, VENTURE_FIELD_KIND_STRING, VENTURE_COLUMN_FLAG_NONE),
	VENTURE_FIELD("reason", "Reason", NULL, VENTURE_FIELD_KIND_TEXT, VENTURE_COLUMN_FLAG_NONE),
	VENTURE_FIELD("occurred-at", "Occurred at", NULL, VENTURE_FIELD_KIND_DATETIME, VENTURE_COLUMN_FLAG_NONE),
	VENTURE_FIELD_MONEY("subtotal", "Subtotal", NULL),
	VENTURE_FIELD_MONEY("discount", "Discount", NULL),
	VENTURE_FIELD_MONEY("tax", "Tax", NULL),
	VENTURE_FIELD_MONEY("total", "Total", NULL)
};
VENTURE_DEFINE_ENTITY(VentureQuoteEvent, venture_quote_event, quote_event_fields)

static const VentureFieldDecl quote_delivery_fields[] = {
	VENTURE_FIELD_REF("quote-id", "Quote", NULL, "quote", VENTURE_COLUMN_FLAG_NOT_NULL),
	VENTURE_FIELD("channel", "Channel", NULL, VENTURE_FIELD_KIND_STRING, VENTURE_COLUMN_FLAG_NONE),
	VENTURE_FIELD("recipient", "Recipient", NULL, VENTURE_FIELD_KIND_STRING, VENTURE_COLUMN_FLAG_NONE),
	VENTURE_FIELD("acceptance-url", "Acceptance url", NULL, VENTURE_FIELD_KIND_STRING, VENTURE_COLUMN_FLAG_SENSITIVE)
};
VENTURE_DEFINE_ENTITY(VentureQuoteDelivery, venture_quote_delivery, quote_delivery_fields)

static const VentureFieldDecl quote_action_fields[] = {
	VENTURE_FIELD_REF("quote-id", "Quote", NULL, "quote", VENTURE_COLUMN_FLAG_NOT_NULL),
	VENTURE_FIELD("action", "Action", NULL, VENTURE_FIELD_KIND_STRING, VENTURE_COLUMN_FLAG_NOT_NULL),
	VENTURE_FIELD("expected-version", "Expected version", NULL, VENTURE_FIELD_KIND_INTEGER, VENTURE_COLUMN_FLAG_NONE),
	VENTURE_FIELD("accepted-by", "Accepted by", NULL, VENTURE_FIELD_KIND_STRING, VENTURE_COLUMN_FLAG_NONE),
	VENTURE_FIELD("reason", "Reason", NULL, VENTURE_FIELD_KIND_TEXT, VENTURE_COLUMN_FLAG_NONE),
	VENTURE_FIELD_REF("result-quote-id", "Result-quote", NULL, "quote", VENTURE_COLUMN_FLAG_NONE),
	VENTURE_FIELD_REF("result-subscription-id", "Started subscription", "Set by start-subscription",
		"customer_subscription", VENTURE_COLUMN_FLAG_NONE)
};
VENTURE_DEFINE_ENTITY(VentureQuoteAction, venture_quote_action, quote_action_fields)


gboolean
venture_quote_rate_parts(const VentureMoney *subtotal, gint64 discount_percent,
	gint64 tax_numerator, gint64 tax_denominator, VentureMoney **discount, VentureMoney **net,
	VentureMoney **tax, VentureMoney **total, GError **error)
{
	g_autoptr(VkLinesParts) parts = NULL;
	const gchar *code;
	guint8 exponent;
	if (discount != NULL)
		*discount = NULL;
	if (net != NULL)
		*net = NULL;
	if (tax != NULL)
		*tax = NULL;
	if (total != NULL)
		*total = NULL;
	if (!vk_lines_valid(discount_percent, tax_numerator, tax_denominator))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
			"Discount must be 0..100 and the tax rate a nonnegative numerator over a positive denominator");
		return FALSE;
	}
	/* vk_lines_rate_parts: the discount and the tax each rounded half to
	 * even once at the subtotal's exponent; discount + net is the
	 * subtotal and net + tax the total, by contract. */
	parts = vk_lines_rate_parts(venture_money_get_amount(subtotal), discount_percent, tax_numerator, tax_denominator);
	if (parts == NULL)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
			"A discount, tax or total overflows a 64-bit minor-unit amount");
		return FALSE;
	}
	code = venture_money_get_currency(subtotal);
	exponent = venture_money_get_exponent(subtotal);
	if (discount != NULL)
		*discount = venture_money_new(parts->discount, code, exponent);
	if (net != NULL)
		*net = venture_money_new(parts->net, code, exponent);
	if (tax != NULL)
		*tax = venture_money_new(parts->tax, code, exponent);
	if (total != NULL)
		*total = venture_money_new(parts->total, code, exponent);
	return TRUE;
}

gboolean
venture_quote_percentage_parts(const VentureMoney *subtotal, gint64 discount_percent,
	gint64 tax_percent, VentureMoney **discount, VentureMoney **net, VentureMoney **tax,
	VentureMoney **total, GError **error)
{
	if (tax_percent < 0 || tax_percent > 100)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION, "Percentages must be 0..100");
		return FALSE;
	}
	return venture_quote_rate_parts(subtotal, discount_percent, tax_percent, 100,
		discount, net, tax, total, error);
}

VentureMoney *
venture_quote_apply_percentages(const VentureMoney *subtotal, gint64 discount_percent,
	gint64 tax_percent, GError **error)
{
	VentureMoney *total = NULL;
	if (!venture_quote_percentage_parts(subtotal, discount_percent, tax_percent,
		NULL, NULL, NULL, &total, error))
		return NULL;
	return total;
}
