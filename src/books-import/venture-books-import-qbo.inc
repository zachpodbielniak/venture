/*
 * venture-books-import-qbo.inc - QuickBooks Online history, read as the
 * books_import plan (VENTURE #655)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Included by venture-books-import-service.c, before the planner.
 *
 * A QuickBooks Online company is read through the Accounting API: one
 * query per entity (Account, Customer, Vendor, Item, Invoice, SalesReceipt,
 * Payment, Bill, BillPayment, Purchase, CreditMemo, RefundReceipt,
 * VendorCredit, Deposit, Transfer, JournalEntry) and three reports
 * (TrialBalance, AgedReceivables, AgedPayables). Those answers are
 * translated here into exactly the tables the Zoho planner reads, so one
 * planner, one replay through the owning services, one reconcile, one
 * activation and one rollback serve both sources. A second translation
 * beside the planner would be a second set of accounting rules; this file
 * only says where each QuickBooks member goes.
 *
 * The translation is a pure function of the stored manifest: preview,
 * import and reconcile each rebuild the plan from the same recorded
 * answers, so they always agree.
 *
 * Accounts are named by their FullyQualifiedName ("Utilities:Gas"):
 * QuickBooks allows two sub-accounts of one name under different parents,
 * and the planner keys accounts by name. Every reference is resolved
 * through the account's id, never its display name.
 *
 * QuickBooks sends amounts as JSON numbers. They are turned into minor
 * units once, here, by rounding to the currency's exponent -- the API
 * never carries more places than the currency has -- and everything after
 * is integer arithmetic. A unit price is not an amount: it can be a
 * fraction of a cent, and keeps it.
 */

/* The tables a QuickBooks company becomes, and their columns. */
typedef struct
{
	const gchar		*file;
	const gchar *const	*columns;
	GString			*text;
	guint			 rows;
} QboTable;

static const gchar *const qbo_chart_columns[] = {
	"Account ID", "Account Name", "Account Code", "Account Type", "Account Status", "Currency", NULL
};
static const gchar *const qbo_party_columns[] = {
	"Contact ID", "Display Name", "Company Name", "First Name", "Last Name", "Primary Contact ID", "EmailID",
	"Phone", "MobilePhone", "Website", "Billing Address", "Billing City", "Billing State", "Billing Code",
	"Billing Country", "Notes", "Opening Balance", "Payment Terms Label", "Status", NULL
};
static const gchar *const qbo_invoice_columns[] = {
	"Invoice Date", "Invoice ID", "Invoice Number", "Invoice Status", "Customer ID", "Customer Name", "Due Date",
	"Currency Code", "Total", "Balance", "Adjustment", "Adjustment Account", "Shipping Charge", "Item Name",
	"Item Desc", "Quantity", "Item Price", "Item Gross", "Item Total", "Item Tax Amount", "Account", "Payment Terms Label",
	"Notes", NULL
};
static const gchar *const qbo_payment_columns[] = {
	"Payment Number", "CustomerPayment ID", "Mode", "Customer ID", "Amount", "Unused Amount",
	"Reference Number", "Currency Code", "Customer Name", "Date", "Deposit To", "Amount Applied to Invoice",
	"Invoice Number", NULL
};
static const gchar *const qbo_bill_columns[] = {
	"Bill Date", "Due Date", "Bill ID", "Vendor ID", "Vendor Name", "Bill Number", "Currency Code", "Total",
	"Balance", "Adjustment", "Adjustment Account", "Bill Status", "Item Name", "Account", "Description",
	"Quantity", "Rate", "Item Total", "Tax Amount", "Vendor Notes", NULL
};
static const gchar *const qbo_vendor_payment_columns[] = {
	"Payment Number", "VendorPayment ID", "Mode", "Amount", "Unused Amount", "Reference Number", "Currency Code",
	"Bank Charges", "Date", "Vendor ID", "Vendor Name", "Paid Through", "Bill ID", "Bill Amount", "Bill Number", NULL
};
static const gchar *const qbo_expense_columns[] = {
	"Expense Date", "Expense Description", "Expense Account", "Paid Through", "Vendor", "Entry Number",
	"Currency Code", "Tax Amount", "Total", "Reference#", NULL
};
static const gchar *const qbo_move_columns[] = {
	"Transaction Date", "Transaction Type", "From Account", "To Account", "Reference", "Description",
	"Currency Code", "Total", NULL
};
static const gchar *const qbo_journal_columns[] = {
	"Journal Date", "Journal ID", "Journal Number", "Status", "Account", "Debit", "Credit", "Contact Name",
	"Description", NULL
};
static const gchar *const qbo_credit_columns[] = {
	"Credit Note Date", "CreditNotes ID", "Credit Note Number", "Credit Note Status", "Customer ID",
	"Customer Name", "Total", "Balance", "Item Name", "Item Desc", "Quantity", "Item Price", "Item Total",
	"Item Tax Amount", "Account", NULL
};
static const gchar *const qbo_credit_application_columns[] = {
	"Date", "Credit Note Number", "Invoice Number", "Amount", NULL
};
static const gchar *const qbo_refund_columns[] = {
	"Date", "Credit Note Number", "Amount", "Refund From Account", "Mode", "Reference Number", NULL
};
static const gchar *const qbo_vendor_credit_columns[] = {
	"Vendor Credit Date", "Vendor Credit ID", "Vendor Credit Number", "Vendor Credit Status", "Vendor ID",
	"Vendor Name", "Total", "Balance", "Item Name", "Account", "Description", "Item Total", "Item Tax Amount", NULL
};

/* Everything the translation keeps while it walks the company. */
typedef struct
{
	JsonObject	*company;	/* the recorded answers, by entity name */
	JsonObject	*manifest;	/* the manifest being written */
	guint		 exponent;
	gint64		 scale;		/* 10^exponent */
	const gchar	*currency;
	GHashTable	*accounts;	/* Account Id -> FullyQualifiedName */
	GHashTable	*items;		/* Item Id -> JsonObject (borrowed) */
	GHashTable	*invoice_numbers;	/* Invoice Id -> number */
	GHashTable	*credit_numbers;	/* CreditMemo Id -> number */
	GHashTable	*bill_numbers;	/* Bill Id -> number */
	GHashTable	*payment_accounts;	/* Payment Id -> account it was deposited to */
	GHashTable	*customers;	/* Customer Id -> TRUE */
	GHashTable	*roles;		/* Account Id -> "retained_earnings" or "tax" */
	QboTable	 tables[16];
	guint		 n_tables;
	GPtrArray	*notes;		/* what was not translated, for the report */
	gboolean	 cash_customer;	/* a sale named no customer */
	const gchar	*undeposited;	/* the Undeposited Funds account's name */
} Qbo;

static QboTable *
qbo_table(Qbo *qbo, const gchar *file, const gchar *const *columns)
{
	guint i;
	for (i = 0; i < qbo->n_tables; i++)
		if (g_strcmp0(qbo->tables[i].file, file) == 0)
			return &qbo->tables[i];
	g_assert(qbo->n_tables < G_N_ELEMENTS(qbo->tables));
	qbo->tables[qbo->n_tables].file = file;
	qbo->tables[qbo->n_tables].columns = columns;
	qbo->tables[qbo->n_tables].text = g_string_new(NULL);
	for (i = 0; columns[i] != NULL; i++)
		g_string_append_printf(qbo->tables[qbo->n_tables].text, "%s%s", i > 0 ? "," : "", columns[i]);
	g_string_append_c(qbo->tables[qbo->n_tables].text, '\n');
	return &qbo->tables[qbo->n_tables++];
}

/* One CSV field, quoted when it must be. */
static void
qbo_field(GString *text, const gchar *value)
{
	const gchar *p;
	if (value == NULL)
		return;
	if (strpbrk(value, ",\"\r\n") == NULL)
	{
		g_string_append(text, value);
		return;
	}
	g_string_append_c(text, '"');
	for (p = value; *p != '\0'; p++)
	{
		if (*p == '"')
			g_string_append_c(text, '"');
		g_string_append_c(text, *p);
	}
	g_string_append_c(text, '"');
}

/*
 * Appends one row. @pairs is column, value, column, value, ... NULL; a
 * column the table does not have is a programming error, caught in tests.
 */
static void
qbo_row(QboTable *table, ...) G_GNUC_NULL_TERMINATED;
static void
qbo_row(QboTable *table, ...)
{
	g_autoptr(GHashTable) values = g_hash_table_new(g_str_hash, g_str_equal);
	va_list args;
	const gchar *column;
	guint i;
	va_start(args, table);
	while ((column = va_arg(args, const gchar *)) != NULL)
	{
		const gchar *value = va_arg(args, const gchar *);
		g_hash_table_insert(values, (gpointer)column, (gpointer)(value != NULL ? value : ""));
	}
	va_end(args);
	for (i = 0; table->columns[i] != NULL; i++)
	{
		if (i > 0)
			g_string_append_c(table->text, ',');
		qbo_field(table->text, g_hash_table_lookup(values, table->columns[i]));
		g_hash_table_remove(values, table->columns[i]);
	}
	g_string_append_c(table->text, '\n');
	g_warn_if_fail(g_hash_table_size(values) == 0);
	table->rows++;
}

/* --- reading the answers ------------------------------------------------ */

static JsonArray *
qbo_entities(Qbo *qbo, const gchar *name)
{
	JsonNode *node = json_object_get_member(qbo->company, name);
	return node != NULL && JSON_NODE_HOLDS_ARRAY(node) ? json_node_get_array(node) : NULL;
}

static JsonObject *
qbo_object(JsonObject *object, const gchar *member)
{
	JsonNode *node = object != NULL ? json_object_get_member(object, member) : NULL;
	return node != NULL && JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : NULL;
}

static JsonArray *
qbo_array(JsonObject *object, const gchar *member)
{
	JsonNode *node = object != NULL ? json_object_get_member(object, member) : NULL;
	return node != NULL && JSON_NODE_HOLDS_ARRAY(node) ? json_node_get_array(node) : NULL;
}

/* A string member, or "" -- QuickBooks omits empty members. */
static const gchar *
qbo_text(JsonObject *object, const gchar *member)
{
	JsonNode *node = object != NULL ? json_object_get_member(object, member) : NULL;
	if (node == NULL || !JSON_NODE_HOLDS_VALUE(node) || json_node_get_value_type(node) != G_TYPE_STRING)
		return "";
	return json_node_get_string(node);
}

/* A reference's id ("value") or display name ("name"). */
static const gchar *
qbo_ref(JsonObject *object, const gchar *member, const gchar *part)
{
	return qbo_text(qbo_object(object, member), part);
}

/* A nested member's string: PrimaryEmailAddr.Address and the like. */
static const gchar *
qbo_inner(JsonObject *object, const gchar *member, const gchar *inner)
{
	return qbo_text(qbo_object(object, member), inner);
}

/* A number member in minor units; 0 when absent. QuickBooks sends some
 * numbers as strings in reports, so a string is read as well. */
static gint64
qbo_minor(Qbo *qbo, JsonObject *object, const gchar *member)
{
	JsonNode *node = object != NULL ? json_object_get_member(object, member) : NULL;
	gdouble value = 0;
	if (node == NULL || !JSON_NODE_HOLDS_VALUE(node))
		return 0;
	if (json_node_get_value_type(node) == G_TYPE_STRING)
		value = g_ascii_strtod(json_node_get_string(node), NULL);
	else
		value = json_node_get_double(node);
	return (gint64)llround(value * (gdouble)qbo->scale);
}

/* Minor units as the planner's decimal text. */
static gchar *
qbo_amount_text(Qbo *qbo, gint64 minor)
{
	guint64 magnitude = minor < 0 ? (guint64)-(minor + 1) + 1 : (guint64)minor;
	if (qbo->exponent == 0)
		return g_strdup_printf("%s%" G_GUINT64_FORMAT, minor < 0 ? "-" : "", magnitude);
	return g_strdup_printf("%s%" G_GUINT64_FORMAT ".%0*" G_GUINT64_FORMAT, minor < 0 ? "-" : "",
		magnitude / (guint64)qbo->scale, (gint)qbo->exponent, magnitude % (guint64)qbo->scale);
}

/* A number member with the places it has, for a unit price: QuickBooks
 * prices to fractions of a cent (0.0125), and only the line's Amount is
 * rounded to one. Six places are what VentureMoney holds. */
static gchar *
qbo_price_text(JsonObject *object, const gchar *member)
{
	JsonNode *node = object != NULL ? json_object_get_member(object, member) : NULL;
	gdouble value = 0;
	gchar *text;
	if (node != NULL && JSON_NODE_HOLDS_VALUE(node))
		value = json_node_get_value_type(node) == G_TYPE_STRING
			? g_ascii_strtod(json_node_get_string(node), NULL) : json_node_get_double(node);
	text = g_malloc(G_ASCII_DTOSTR_BUF_SIZE * 10);
	return g_ascii_formatd(text, G_ASCII_DTOSTR_BUF_SIZE * 10, "%.6f", value);
}

/* A quantity in the planner's thousandths text. */
static gchar *
qbo_quantity_text(JsonObject *detail)
{
	JsonNode *node = detail != NULL ? json_object_get_member(detail, "Qty") : NULL;
	gint64 thousandths = 1000;
	if (node != NULL && JSON_NODE_HOLDS_VALUE(node) && json_node_get_value_type(node) != G_TYPE_STRING)
		thousandths = (gint64)llround(json_node_get_double(node) * 1000.0);
	if (thousandths <= 0)
		thousandths = 1000;
	return g_strdup_printf("%" G_GINT64_FORMAT ".%03" G_GINT64_FORMAT, thousandths / 1000, thousandths % 1000);
}

/* An account by the id a reference carries; its own display name when the
 * chart does not hold it, so the planner names it in a problem. */
static const gchar *
qbo_account(Qbo *qbo, JsonObject *object, const gchar *member)
{
	const gchar *id = qbo_ref(object, member, "value");
	const gchar *name = g_hash_table_lookup(qbo->accounts, id);
	return name != NULL ? name : qbo_ref(object, member, "name");
}

/* The account an item posts to: its income account on a sale, its expense
 * (else asset) account on a purchase. */
static const gchar *
qbo_item_account(Qbo *qbo, JsonObject *detail, gboolean sale)
{
	JsonObject *item = g_hash_table_lookup(qbo->items, qbo_ref(detail, "ItemRef", "value"));
	if (item == NULL)
		return "";
	if (sale)
		return qbo_account(qbo, item, "IncomeAccountRef");
	if (*qbo_ref(item, "ExpenseAccountRef", "value") != '\0')
		return qbo_account(qbo, item, "ExpenseAccountRef");
	return qbo_account(qbo, item, "AssetAccountRef");
}

static void
qbo_note(Qbo *qbo, const gchar *format, ...) G_GNUC_PRINTF(2, 3);
static void
qbo_note(Qbo *qbo, const gchar *format, ...)
{
	va_list args;
	va_start(args, format);
	g_ptr_array_add(qbo->notes, g_strdup_vprintf(format, args));
	va_end(args);
}

/* The sales lines of a document, group bundles opened. */
static void
qbo_sales_lines(JsonArray *lines, GPtrArray *out)
{
	guint i;
	for (i = 0; lines != NULL && i < json_array_get_length(lines); i++)
	{
		JsonObject *line = json_array_get_object_element(lines, i);
		const gchar *kind = qbo_text(line, "DetailType");
		if (g_strcmp0(kind, "SalesItemLineDetail") == 0)
			g_ptr_array_add(out, line);
		else if (g_strcmp0(kind, "GroupLineDetail") == 0)
			qbo_sales_lines(qbo_array(qbo_object(line, "GroupLineDetail"), "Line"), out);
	}
}

/* The discount lines' total, positive, and the account the first names. */
static gint64
qbo_discount(Qbo *qbo, JsonArray *lines, const gchar **account)
{
	gint64 total = 0;
	guint i;
	*account = "";
	for (i = 0; lines != NULL && i < json_array_get_length(lines); i++)
	{
		JsonObject *line = json_array_get_object_element(lines, i);
		if (g_strcmp0(qbo_text(line, "DetailType"), "DiscountLineDetail") != 0)
			continue;
		total += qbo_minor(qbo, line, "Amount");
		if (**account == '\0')
			*account = qbo_account(qbo, qbo_object(line, "DiscountLineDetail"), "DiscountAccountRef");
	}
	return total;
}

/* --- the chart and the people ------------------------------------------ */

/* "Active", or "Inactive" for a list record QuickBooks calls deleted: it
 * only leaves the pick lists, and its history stays. */
static const gchar *
qbo_status(JsonObject *object)
{
	return !json_object_has_member(object, "Active") || json_object_get_boolean_member(object, "Active")
		? "Active" : "Inactive";
}

static void
qbo_chart(Qbo *qbo)
{
	JsonArray *accounts = qbo_entities(qbo, "Account");
	QboTable *table = qbo_table(qbo, "Chart_of_Accounts.csv", qbo_chart_columns);
	guint i;
	for (i = 0; accounts != NULL && i < json_array_get_length(accounts); i++)
	{
		JsonObject *account = json_array_get_object_element(accounts, i);
		const gchar *name = *qbo_text(account, "FullyQualifiedName") != '\0'
			? qbo_text(account, "FullyQualifiedName") : qbo_text(account, "Name");
		g_hash_table_insert(qbo->accounts, g_strdup(qbo_text(account, "Id")), g_strdup(name));
		if (g_strcmp0(qbo_text(account, "AccountSubType"), "UndepositedFunds") == 0)
			qbo->undeposited = g_hash_table_lookup(qbo->accounts, qbo_text(account, "Id"));
		if (g_strcmp0(qbo_text(account, "AccountSubType"), "RetainedEarnings") == 0)
			g_hash_table_insert(qbo->roles, g_strdup(qbo_text(account, "Id")), (gpointer)"retained_earnings");
		else if (g_strcmp0(qbo_text(account, "AccountSubType"), "SalesTaxPayable") == 0 ||
			g_strcmp0(qbo_text(account, "AccountSubType"), "GlobalTaxPayable") == 0)
			g_hash_table_insert(qbo->roles, g_strdup(qbo_text(account, "Id")), (gpointer)"tax");
		qbo_row(table, "Account ID", qbo_text(account, "Id"), "Account Name", name,
			"Account Code", qbo_text(account, "AcctNum"), "Account Type", qbo_text(account, "AccountType"),
			"Account Status", qbo_status(account), "Currency", qbo->currency, NULL);
	}
	/* QuickBooks' account number stays in the chart's Account Code
	 * column, which the planner does not read: the manifest's "accounts"
	 * map is the owner's choice of an existing VENTURE account for a
	 * QuickBooks one, and a number QuickBooks picked is no such choice. */
}

static void
qbo_parties(Qbo *qbo, const gchar *entity, const gchar *file)
{
	JsonArray *parties = qbo_entities(qbo, entity);
	QboTable *table = qbo_table(qbo, file, qbo_party_columns);
	gboolean customers = g_strcmp0(entity, "Customer") == 0;
	guint i;
	for (i = 0; parties != NULL && i < json_array_get_length(parties); i++)
	{
		JsonObject *party = json_array_get_object_element(parties, i);
		JsonObject *address = qbo_object(party, "BillAddr");
		if (customers)
			g_hash_table_add(qbo->customers, g_strdup(qbo_text(party, "Id")));
		qbo_row(table, "Contact ID", qbo_text(party, "Id"), "Display Name", qbo_text(party, "DisplayName"),
			"Company Name", qbo_text(party, "CompanyName"), "First Name", qbo_text(party, "GivenName"),
			"Last Name", qbo_text(party, "FamilyName"),
			"EmailID", qbo_inner(party, "PrimaryEmailAddr", "Address"),
			"Phone", qbo_inner(party, "PrimaryPhone", "FreeFormNumber"),
			"MobilePhone", qbo_inner(party, "Mobile", "FreeFormNumber"),
			"Website", qbo_inner(party, "WebAddr", "URI"),
			"Billing Address", qbo_text(address, "Line1"), "Billing City", qbo_text(address, "City"),
			"Billing State", qbo_text(address, "CountrySubDivisionCode"), "Billing Code", qbo_text(address, "PostalCode"),
			"Billing Country", qbo_text(address, "Country"), "Notes", qbo_text(party, "Notes"),
			"Payment Terms Label", qbo_ref(party, customers ? "SalesTermRef" : "TermRef", "name"),
			"Status", qbo_status(party), NULL);
	}
}

/* --- money in ------------------------------------------------------------ */

/* A document's customer, or the cash customer for a sale that named none. */
static void
qbo_customer(Qbo *qbo, JsonObject *document, const gchar **id, const gchar **name)
{
	*id = qbo_ref(document, "CustomerRef", "value");
	*name = qbo_ref(document, "CustomerRef", "name");
	if (**id == '\0')
	{
		qbo->cash_customer = TRUE;
		*id = "qbo-cash-sales";
		*name = "Cash sales";
	}
}

/*
 * One sales document (an invoice, or a sales receipt read as an invoice
 * paid the same day) as Invoice.csv rows. Tax is a document total in
 * QuickBooks; it rides on the first line, which is where the planner adds
 * a line's tax into the document's.
 *
 * A discount is a line of its own in QuickBooks. The planner reads a
 * discount the way a backup carries one: a line whose total is less than
 * its quantity times rate, the difference to the discount account. So the
 * discount is taken off the lines' totals, first line first, to the cent,
 * and the discount account the document names becomes the manifest's.
 */
static void
qbo_sales_document(Qbo *qbo, JsonObject *document, const gchar *id, const gchar *number, const gchar *status)
{
	QboTable *table = qbo_table(qbo, "Invoice.csv", qbo_invoice_columns);
	g_autoptr(GPtrArray) lines = g_ptr_array_new();
	const gchar *discount_account, *customer, *customer_name;
	gint64 discount = qbo_discount(qbo, qbo_array(document, "Line"), &discount_account);
	gint64 tax = qbo_minor(qbo, qbo_object(document, "TxnTaxDetail"), "TotalTax");
	g_autofree gchar *total = qbo_amount_text(qbo, qbo_minor(qbo, document, "TotalAmt"));
	g_autofree gchar *balance = qbo_amount_text(qbo, qbo_minor(qbo, document, "Balance"));
	gint64 discount_left = discount;
	guint i;
	if (discount != 0 && *discount_account != '\0')
	{
		const gchar *chosen = json_object_get_string_member_with_default(qbo->manifest, "discount_account", NULL);
		if (chosen == NULL)
			json_object_set_string_member(qbo->manifest, "discount_account", discount_account);
		else if (g_strcmp0(chosen, discount_account) != 0)
			qbo_note(qbo, "%s %s takes its discount to %s; it is posted to %s, the first discount account seen",
				id, number, discount_account, chosen);
	}
	qbo_customer(qbo, document, &customer, &customer_name);
	qbo_sales_lines(qbo_array(document, "Line"), lines);
	for (i = 0; i < lines->len; i++)
	{
		JsonObject *line = g_ptr_array_index(lines, i);
		JsonObject *detail = qbo_object(line, "SalesItemLineDetail");
		gint64 amount = qbo_minor(qbo, line, "Amount");
		gint64 take = MIN(discount_left, MAX(amount, 0));
		g_autofree gchar *amount_text = qbo_amount_text(qbo, amount);
		g_autofree gchar *net_text = qbo_amount_text(qbo, amount - take);
		g_autofree gchar *quantity = qbo_quantity_text(detail);
		g_autofree gchar *price = NULL;
		g_autofree gchar *tax_text = qbo_amount_text(qbo, i == 0 ? tax : 0);
		discount_left -= take;
		/* QuickBooks' Amount is what the line came to and goes along as
		 * Item Gross; quantity and price only describe it. The price is
		 * the Amount when the line has none (or a quantity of one). */
		if (detail != NULL && json_object_has_member(detail, "UnitPrice") && json_object_has_member(detail, "Qty"))
			price = qbo_price_text(detail, "UnitPrice");
		else
			price = g_strdup(amount_text);
		qbo_row(table, "Invoice Date", qbo_text(document, "TxnDate"), "Invoice ID", id, "Invoice Number", number,
			"Invoice Status", status, "Customer ID", customer, "Customer Name", customer_name,
			"Due Date", qbo_text(document, "DueDate"), "Currency Code", qbo->currency, "Total", total,
			"Balance", balance, "Adjustment", "0", "Adjustment Account", "",
			"Shipping Charge", "0", "Item Name", qbo_ref(detail, "ItemRef", "name"),
			"Item Desc", qbo_text(line, "Description"), "Quantity", quantity, "Item Price", price,
			"Item Gross", amount_text, "Item Total", net_text, "Item Tax Amount", tax_text, "Account", qbo_item_account(qbo, detail, TRUE),
			"Payment Terms Label", qbo_ref(document, "SalesTermRef", "name"), "Notes", qbo_text(document, "CustomerMemo"),
			NULL);
	}
	if (lines->len == 0)
		qbo_note(qbo, "%s %s has no sales lines and was left out", id, number);
	if (discount_left > 0)
		qbo_note(qbo, "%s %s has a discount larger than its lines; the planner will name it", id, number);
}

static void
qbo_invoices(Qbo *qbo)
{
	JsonArray *invoices = qbo_entities(qbo, "Invoice");
	guint i;
	for (i = 0; invoices != NULL && i < json_array_get_length(invoices); i++)
	{
		JsonObject *invoice = json_array_get_object_element(invoices, i);
		const gchar *id = qbo_text(invoice, "Id");
		gint64 total = qbo_minor(qbo, invoice, "TotalAmt");
		gint64 balance = qbo_minor(qbo, invoice, "Balance");
		g_autofree gchar *number = *qbo_text(invoice, "DocNumber") != '\0'
			? g_strdup(qbo_text(invoice, "DocNumber")) : g_strdup_printf("QB-%s", id);
		const gchar *status;
		/* QuickBooks keeps a voided invoice with its amounts zeroed and
		 * says so in its private note; it has no drafts. What it was for
		 * is gone, and a VENTURE invoice is voided from an amount, so it
		 * is left out and named rather than given an amount it never
		 * had. It posted nothing, so the books do not miss it. */
		if (total == 0 && g_str_has_prefix(qbo_text(invoice, "PrivateNote"), "Voided"))
		{
			qbo_note(qbo, "QuickBooks invoice %s was voided (QuickBooks zeroes a voided invoice) and is not imported", number);
			continue;
		}
		if (balance == 0)
			status = "Closed";
		else if (balance < total)
			status = "PartiallyPaid";
		else
			status = "Sent";
		g_hash_table_insert(qbo->invoice_numbers, g_strdup(id), g_strdup(number));
		qbo_sales_document(qbo, invoice, id, number, status);
	}
}

/* A payment row, one per invoice it settles. */
static void
qbo_payment_row(Qbo *qbo, const gchar *id, const gchar *number, JsonObject *document, const gchar *customer,
	const gchar *customer_name, gint64 amount, gint64 unused, const gchar *deposit, const gchar *invoice, gint64 applied)
{
	QboTable *table = qbo_table(qbo, "Customer_Payment.csv", qbo_payment_columns);
	g_autofree gchar *amount_text = qbo_amount_text(qbo, amount);
	g_autofree gchar *unused_text = qbo_amount_text(qbo, unused);
	g_autofree gchar *applied_text = qbo_amount_text(qbo, applied);
	qbo_row(table, "Payment Number", number, "CustomerPayment ID", id,
		"Mode", qbo_ref(document, "PaymentMethodRef", "name"), "Customer ID", customer, "Amount", amount_text,
		"Unused Amount", unused_text, "Reference Number", qbo_text(document, "PaymentRefNum"),
		"Currency Code", qbo->currency, "Customer Name", customer_name, "Date", qbo_text(document, "TxnDate"),
		"Deposit To", deposit, "Amount Applied to Invoice", applied_text, "Invoice Number", invoice, NULL);
}

/* Where a payment's money went: its deposit account, else Undeposited
 * Funds, which is QuickBooks' own default. */
static const gchar *
qbo_deposit_to(Qbo *qbo, JsonObject *document)
{
	if (*qbo_ref(document, "DepositToAccountRef", "value") != '\0')
		return qbo_account(qbo, document, "DepositToAccountRef");
	return qbo->undeposited != NULL ? qbo->undeposited : "Undeposited Funds";
}

static void
qbo_sales_receipts(Qbo *qbo)
{
	JsonArray *receipts = qbo_entities(qbo, "SalesReceipt");
	guint i;
	for (i = 0; receipts != NULL && i < json_array_get_length(receipts); i++)
	{
		JsonObject *receipt = json_array_get_object_element(receipts, i);
		g_autofree gchar *id = g_strdup_printf("sr-%s", qbo_text(receipt, "Id"));
		g_autofree gchar *number = g_strdup_printf("SR-%s", *qbo_text(receipt, "DocNumber") != '\0'
			? qbo_text(receipt, "DocNumber") : qbo_text(receipt, "Id"));
		const gchar *customer, *customer_name;
		gint64 total = qbo_minor(qbo, receipt, "TotalAmt");
		qbo_customer(qbo, receipt, &customer, &customer_name);
		g_hash_table_insert(qbo->invoice_numbers, g_strdup(id), g_strdup(number));
		qbo_sales_document(qbo, receipt, id, number, "Closed");
		if (total > 0)
			qbo_payment_row(qbo, id, number, receipt, customer, customer_name, total, 0,
				qbo_deposit_to(qbo, receipt), number, total);
	}
}

/*
 * A received payment. QuickBooks applies credit memos inside a payment:
 * its lines link invoices for the whole amount settled and credit memos
 * for what the credits paid, while TotalAmt is only the money. The credits
 * become credit applications (oldest invoice first) and the money is
 * applied to what they left.
 */
static void
qbo_payments(Qbo *qbo)
{
	JsonArray *payments = qbo_entities(qbo, "Payment");
	QboTable *applications = NULL;
	guint i, l, k;
	for (i = 0; payments != NULL && i < json_array_get_length(payments); i++)
	{
		JsonObject *payment = json_array_get_object_element(payments, i);
		JsonArray *lines = qbo_array(payment, "Line");
		g_autoptr(GPtrArray) invoices = g_ptr_array_new();
		g_autoptr(GArray) owed = g_array_new(FALSE, FALSE, sizeof(gint64));
		const gchar *id = qbo_text(payment, "Id");
		const gchar *customer, *customer_name, *deposit = qbo_deposit_to(qbo, payment);
		gint64 total = qbo_minor(qbo, payment, "TotalAmt");
		gint64 unused = qbo_minor(qbo, payment, "UnappliedAmt");
		gint64 money_left = total - unused;
		g_autofree gchar *number = *qbo_text(payment, "PaymentRefNum") != '\0'
			? g_strdup(qbo_text(payment, "PaymentRefNum")) : g_strdup_printf("QB-%s", id);
		gboolean wrote = FALSE;
		qbo_customer(qbo, payment, &customer, &customer_name);
		g_hash_table_insert(qbo->payment_accounts, g_strdup(id), g_strdup(deposit));
		/* What each linked invoice was settled by, and the credits. */
		for (l = 0; lines != NULL && l < json_array_get_length(lines); l++)
		{
			JsonObject *line = json_array_get_object_element(lines, l);
			JsonArray *links = qbo_array(line, "LinkedTxn");
			gint64 amount = qbo_minor(qbo, line, "Amount");
			for (k = 0; links != NULL && k < json_array_get_length(links); k++)
			{
				JsonObject *link = json_array_get_object_element(links, k);
				const gchar *kind = qbo_text(link, "TxnType");
				if (g_strcmp0(kind, "Invoice") == 0)
				{
					g_ptr_array_add(invoices, (gpointer)qbo_text(link, "TxnId"));
					g_array_append_val(owed, amount);
				}
				else if (g_strcmp0(kind, "CreditMemo") == 0)
				{
					const gchar *credit = g_hash_table_lookup(qbo->credit_numbers, qbo_text(link, "TxnId"));
					gint64 left = amount;
					guint v;
					for (v = 0; v < invoices->len && left > 0; v++)
					{
						gint64 take = MIN(left, g_array_index(owed, gint64, v));
						g_autofree gchar *take_text = NULL;
						if (take <= 0)
							continue;
						take_text = qbo_amount_text(qbo, take);
						if (applications == NULL)
							applications = qbo_table(qbo, "Creditnotes_Invoice.csv", qbo_credit_application_columns);
						qbo_row(applications, "Date", qbo_text(payment, "TxnDate"),
							"Credit Note Number", credit != NULL ? credit : qbo_text(link, "TxnId"),
							"Invoice Number", g_hash_table_lookup(qbo->invoice_numbers, g_ptr_array_index(invoices, v)),
							"Amount", take_text, NULL);
						g_array_index(owed, gint64, v) -= take;
						left -= take;
					}
					if (left > 0)
					{
						g_autofree gchar *left_text = qbo_amount_text(qbo, left);
						qbo_note(qbo, "Payment %s: %s of a credit memo was applied before the invoice it settles "
							"in the payment's lines; list the invoice first", id, left_text);
					}
				}
			}
		}
		for (l = 0; l < invoices->len && total > 0; l++)
		{
			gint64 part = MIN(g_array_index(owed, gint64, l), money_left);
			const gchar *invoice = g_hash_table_lookup(qbo->invoice_numbers, g_ptr_array_index(invoices, l));
			if (part <= 0)
				continue;
			qbo_payment_row(qbo, id, number, payment, customer, customer_name, total, unused, deposit,
				invoice != NULL ? invoice : g_ptr_array_index(invoices, l), part);
			money_left -= part;
			wrote = TRUE;
		}
		/* A payment that settles nothing yet is all unused credit. */
		if (!wrote && total > 0)
			qbo_payment_row(qbo, id, number, payment, customer, customer_name, total, unused, deposit, "", 0);
	}
}

/* A credit memo, or a refund receipt read as a credit memo refunded the
 * same day. */
static void
qbo_credit_document(Qbo *qbo, JsonObject *document, const gchar *id, const gchar *number, const gchar *status)
{
	QboTable *table = qbo_table(qbo, "Credit_Note.csv", qbo_credit_columns);
	g_autoptr(GPtrArray) lines = g_ptr_array_new();
	const gchar *customer, *customer_name;
	gint64 tax = qbo_minor(qbo, qbo_object(document, "TxnTaxDetail"), "TotalTax");
	g_autofree gchar *total = qbo_amount_text(qbo, qbo_minor(qbo, document, "TotalAmt"));
	g_autofree gchar *balance = qbo_amount_text(qbo, qbo_minor(qbo, document, "Balance"));
	guint i;
	qbo_customer(qbo, document, &customer, &customer_name);
	qbo_sales_lines(qbo_array(document, "Line"), lines);
	for (i = 0; i < lines->len; i++)
	{
		JsonObject *line = g_ptr_array_index(lines, i);
		JsonObject *detail = qbo_object(line, "SalesItemLineDetail");
		g_autofree gchar *amount = qbo_amount_text(qbo, qbo_minor(qbo, line, "Amount"));
		g_autofree gchar *quantity = qbo_quantity_text(detail);
		g_autofree gchar *tax_text = qbo_amount_text(qbo, i == 0 ? tax : 0);
		qbo_row(table, "Credit Note Date", qbo_text(document, "TxnDate"), "CreditNotes ID", id,
			"Credit Note Number", number, "Credit Note Status", status, "Customer ID", customer,
			"Customer Name", customer_name, "Total", total, "Balance", balance,
			"Item Name", qbo_ref(detail, "ItemRef", "name"), "Item Desc", qbo_text(line, "Description"),
			"Quantity", quantity, "Item Price", amount, "Item Total", amount, "Item Tax Amount", tax_text,
			"Account", qbo_item_account(qbo, detail, TRUE), NULL);
	}
}

static void
qbo_credits(Qbo *qbo)
{
	JsonArray *memos = qbo_entities(qbo, "CreditMemo");
	JsonArray *refunds = qbo_entities(qbo, "RefundReceipt");
	guint i;
	for (i = 0; memos != NULL && i < json_array_get_length(memos); i++)
	{
		JsonObject *memo = json_array_get_object_element(memos, i);
		const gchar *id = qbo_text(memo, "Id");
		g_autofree gchar *number = *qbo_text(memo, "DocNumber") != '\0'
			? g_strdup(qbo_text(memo, "DocNumber")) : g_strdup_printf("CM-%s", id);
		g_hash_table_insert(qbo->credit_numbers, g_strdup(id), g_strdup(number));
		qbo_credit_document(qbo, memo, id, number,
			qbo_minor(qbo, memo, "RemainingCredit") == 0 && qbo_minor(qbo, memo, "Balance") == 0 ? "Closed" : "Open");
	}
	for (i = 0; refunds != NULL && i < json_array_get_length(refunds); i++)
	{
		JsonObject *refund = json_array_get_object_element(refunds, i);
		g_autofree gchar *id = g_strdup_printf("rr-%s", qbo_text(refund, "Id"));
		g_autofree gchar *number = g_strdup_printf("RR-%s", *qbo_text(refund, "DocNumber") != '\0'
			? qbo_text(refund, "DocNumber") : qbo_text(refund, "Id"));
		g_autofree gchar *amount = qbo_amount_text(qbo, qbo_minor(qbo, refund, "TotalAmt"));
		qbo_credit_document(qbo, refund, id, number, "Closed");
		qbo_row(qbo_table(qbo, "Refund.csv", qbo_refund_columns), "Date", qbo_text(refund, "TxnDate"),
			"Credit Note Number", number, "Amount", amount,
			"Refund From Account", qbo_account(qbo, refund, "DepositToAccountRef"),
			"Mode", qbo_ref(refund, "PaymentMethodRef", "name"), "Reference Number", qbo_text(refund, "PaymentRefNum"), NULL);
	}
}

/* --- money out ----------------------------------------------------------- */

/* The account a purchase line posts to. */
static const gchar *
qbo_expense_line_account(Qbo *qbo, JsonObject *line)
{
	if (g_strcmp0(qbo_text(line, "DetailType"), "ItemBasedExpenseLineDetail") == 0)
		return qbo_item_account(qbo, qbo_object(line, "ItemBasedExpenseLineDetail"), FALSE);
	return qbo_account(qbo, qbo_object(line, "AccountBasedExpenseLineDetail"), "AccountRef");
}

static gboolean
qbo_is_expense_line(JsonObject *line)
{
	const gchar *kind = qbo_text(line, "DetailType");
	return g_strcmp0(kind, "AccountBasedExpenseLineDetail") == 0 || g_strcmp0(kind, "ItemBasedExpenseLineDetail") == 0;
}

static void
qbo_bills(Qbo *qbo)
{
	JsonArray *bills = qbo_entities(qbo, "Bill");
	QboTable *table = qbo_table(qbo, "Bill.csv", qbo_bill_columns);
	guint i, l;
	for (i = 0; bills != NULL && i < json_array_get_length(bills); i++)
	{
		JsonObject *bill = json_array_get_object_element(bills, i);
		JsonArray *lines = qbo_array(bill, "Line");
		const gchar *id = qbo_text(bill, "Id");
		gint64 total = qbo_minor(qbo, bill, "TotalAmt");
		gint64 balance = qbo_minor(qbo, bill, "Balance");
		gint64 tax = qbo_minor(qbo, qbo_object(bill, "TxnTaxDetail"), "TotalTax");
		g_autofree gchar *total_text = qbo_amount_text(qbo, total);
		g_autofree gchar *balance_text = qbo_amount_text(qbo, balance);
		g_autofree gchar *number = g_strdup(qbo_text(bill, "DocNumber"));
		gboolean first = TRUE;
		g_hash_table_insert(qbo->bill_numbers, g_strdup(id), g_strdup(number));
		for (l = 0; lines != NULL && l < json_array_get_length(lines); l++)
		{
			JsonObject *line = json_array_get_object_element(lines, l);
			JsonObject *detail = qbo_object(line, "ItemBasedExpenseLineDetail");
			g_autofree gchar *amount = NULL, *tax_text = NULL, *quantity = NULL;
			if (!qbo_is_expense_line(line))
				continue;
			amount = qbo_amount_text(qbo, qbo_minor(qbo, line, "Amount"));
			tax_text = qbo_amount_text(qbo, first ? tax : 0);
			quantity = qbo_quantity_text(detail);
			qbo_row(table, "Bill Date", qbo_text(bill, "TxnDate"), "Due Date", qbo_text(bill, "DueDate"),
				"Bill ID", id, "Vendor ID", qbo_ref(bill, "VendorRef", "value"),
				"Vendor Name", qbo_ref(bill, "VendorRef", "name"), "Bill Number", number,
				"Currency Code", qbo->currency, "Total", total_text, "Balance", balance_text, "Adjustment", "0",
				"Bill Status", balance == 0 ? "Paid" : balance < total ? "PartiallyPaid" : "Open",
				"Item Name", qbo_ref(detail, "ItemRef", "name"), "Account", qbo_expense_line_account(qbo, line),
				"Description", qbo_text(line, "Description"), "Quantity", quantity, "Rate", amount,
				"Item Total", amount, "Tax Amount", tax_text, "Vendor Notes", qbo_text(bill, "PrivateNote"), NULL);
			first = FALSE;
		}
	}
}

static void
qbo_bill_payments(Qbo *qbo)
{
	JsonArray *payments = qbo_entities(qbo, "BillPayment");
	QboTable *table = qbo_table(qbo, "Vendor_Payment.csv", qbo_vendor_payment_columns);
	guint i, l, k;
	for (i = 0; payments != NULL && i < json_array_get_length(payments); i++)
	{
		JsonObject *payment = json_array_get_object_element(payments, i);
		JsonArray *lines = qbo_array(payment, "Line");
		const gchar *id = qbo_text(payment, "Id");
		gboolean card = g_strcmp0(qbo_text(payment, "PayType"), "CreditCard") == 0;
		const gchar *paid = card ? qbo_account(qbo, qbo_object(payment, "CreditCardPayment"), "CCAccountRef")
			: qbo_account(qbo, qbo_object(payment, "CheckPayment"), "BankAccountRef");
		gint64 total = qbo_minor(qbo, payment, "TotalAmt"), applied = 0;
		g_autofree gchar *total_text = qbo_amount_text(qbo, total);
		g_autofree gchar *unused_text = NULL;
		g_autofree gchar *number = *qbo_text(payment, "DocNumber") != '\0'
			? g_strdup(qbo_text(payment, "DocNumber")) : g_strdup_printf("QB-%s", id);
		for (l = 0; lines != NULL && l < json_array_get_length(lines); l++)
			applied += qbo_minor(qbo, json_array_get_object_element(lines, l), "Amount");
		unused_text = qbo_amount_text(qbo, total - applied);
		for (l = 0; lines != NULL && l < json_array_get_length(lines); l++)
		{
			JsonObject *line = json_array_get_object_element(lines, l);
			JsonArray *links = qbo_array(line, "LinkedTxn");
			g_autofree gchar *amount = qbo_amount_text(qbo, qbo_minor(qbo, line, "Amount"));
			for (k = 0; links != NULL && k < json_array_get_length(links); k++)
			{
				JsonObject *link = json_array_get_object_element(links, k);
				if (g_strcmp0(qbo_text(link, "TxnType"), "Bill") != 0)
				{
					qbo_note(qbo, "BillPayment %s applies a %s, which is not imported; the payment is applied to its bills only",
						id, qbo_text(link, "TxnType"));
					continue;
				}
				qbo_row(table, "Payment Number", number, "VendorPayment ID", id, "Mode", qbo_text(payment, "PayType"),
					"Amount", total_text, "Unused Amount", unused_text, "Reference Number", qbo_text(payment, "DocNumber"),
					"Currency Code", qbo->currency, "Bank Charges", "0", "Date", qbo_text(payment, "TxnDate"),
					"Vendor ID", qbo_ref(payment, "VendorRef", "value"), "Vendor Name", qbo_ref(payment, "VendorRef", "name"),
					"Paid Through", paid, "Bill ID", qbo_text(link, "TxnId"), "Bill Amount", amount,
					"Bill Number", g_hash_table_lookup(qbo->bill_numbers, qbo_text(link, "TxnId")), NULL);
			}
		}
	}
}

/* A journal entry's line. */
static void
qbo_journal_line(Qbo *qbo, QboTable *table, const gchar *date, const gchar *id, const gchar *number,
	const gchar *account, gint64 debit, gint64 credit, const gchar *contact, const gchar *description)
{
	g_autofree gchar *debit_text = qbo_amount_text(qbo, debit);
	g_autofree gchar *credit_text = qbo_amount_text(qbo, credit);
	qbo_row(table, "Journal Date", date, "Journal ID", id, "Journal Number", number, "Status", "Published",
		"Account", account, "Debit", debit_text, "Credit", credit_text, "Contact Name", contact,
		"Description", description, NULL);
}

/*
 * Expenses, checks and card charges. A purchase with one line is one
 * expense; one with several is one expense per line, numbered so a second
 * import finds the same rows. A credit (a card refund) is the reverse of
 * a purchase and has no expense of its own, so it is a journal.
 */
static void
qbo_purchases(Qbo *qbo)
{
	JsonArray *purchases = qbo_entities(qbo, "Purchase");
	QboTable *table = qbo_table(qbo, "Expense.csv", qbo_expense_columns);
	guint i, l;
	for (i = 0; purchases != NULL && i < json_array_get_length(purchases); i++)
	{
		JsonObject *purchase = json_array_get_object_element(purchases, i);
		JsonArray *lines = qbo_array(purchase, "Line");
		const gchar *id = qbo_text(purchase, "Id");
		const gchar *paid = qbo_account(qbo, purchase, "AccountRef");
		gint64 tax = qbo_minor(qbo, qbo_object(purchase, "TxnTaxDetail"), "TotalTax");
		gboolean refund = json_object_has_member(purchase, "Credit") && json_object_get_boolean_member(purchase, "Credit");
		guint count = 0, n = 0;
		for (l = 0; lines != NULL && l < json_array_get_length(lines); l++)
			count += qbo_is_expense_line(json_array_get_object_element(lines, l)) ? 1 : 0;
		if (refund)
		{
			QboTable *journal = qbo_table(qbo, "Journal.csv", qbo_journal_columns);
			g_autofree gchar *journal_id = g_strdup_printf("purchase-credit-%s", id);
			qbo_journal_line(qbo, journal, qbo_text(purchase, "TxnDate"), journal_id, journal_id, paid,
				qbo_minor(qbo, purchase, "TotalAmt"), 0, "", qbo_text(purchase, "PrivateNote"));
			for (l = 0; lines != NULL && l < json_array_get_length(lines); l++)
			{
				JsonObject *line = json_array_get_object_element(lines, l);
				if (qbo_is_expense_line(line))
					qbo_journal_line(qbo, journal, qbo_text(purchase, "TxnDate"), journal_id, journal_id,
						qbo_expense_line_account(qbo, line), 0, qbo_minor(qbo, line, "Amount"), "", qbo_text(line, "Description"));
			}
			if (tax != 0)
				qbo_note(qbo, "Purchase %s is a credit with tax; its tax was left out of the journal", id);
			continue;
		}
		for (l = 0; lines != NULL && l < json_array_get_length(lines); l++)
		{
			JsonObject *line = json_array_get_object_element(lines, l);
			gint64 line_tax = n == 0 ? tax : 0;
			g_autofree gchar *entry = NULL, *total = NULL, *tax_text = NULL;
			if (!qbo_is_expense_line(line))
				continue;
			entry = count > 1 ? g_strdup_printf("qb-%s-%u", id, n + 1) : g_strdup_printf("qb-%s", id);
			total = qbo_amount_text(qbo, qbo_minor(qbo, line, "Amount") + line_tax);
			tax_text = qbo_amount_text(qbo, line_tax);
			qbo_row(table, "Expense Date", qbo_text(purchase, "TxnDate"), "Expense Description", qbo_text(line, "Description"),
				"Expense Account", qbo_expense_line_account(qbo, line), "Paid Through", paid,
				"Vendor", qbo_ref(purchase, "EntityRef", "name"), "Entry Number", entry, "Currency Code", qbo->currency,
				"Tax Amount", tax_text, "Total", total, "Reference#", qbo_text(purchase, "DocNumber"), NULL);
			n++;
		}
	}
}

static void
qbo_vendor_credits(Qbo *qbo)
{
	JsonArray *credits = qbo_entities(qbo, "VendorCredit");
	guint i, l;
	for (i = 0; credits != NULL && i < json_array_get_length(credits); i++)
	{
		JsonObject *credit = json_array_get_object_element(credits, i);
		JsonArray *lines = qbo_array(credit, "Line");
		const gchar *id = qbo_text(credit, "Id");
		gint64 total = qbo_minor(qbo, credit, "TotalAmt");
		gint64 balance = json_object_has_member(credit, "Balance") ? qbo_minor(qbo, credit, "Balance") : total;
		g_autofree gchar *total_text = qbo_amount_text(qbo, total);
		g_autofree gchar *balance_text = qbo_amount_text(qbo, balance);
		g_autofree gchar *number = *qbo_text(credit, "DocNumber") != '\0'
			? g_strdup(qbo_text(credit, "DocNumber")) : g_strdup_printf("VC-%s", id);
		for (l = 0; lines != NULL && l < json_array_get_length(lines); l++)
		{
			JsonObject *line = json_array_get_object_element(lines, l);
			g_autofree gchar *amount = NULL;
			if (!qbo_is_expense_line(line))
				continue;
			amount = qbo_amount_text(qbo, qbo_minor(qbo, line, "Amount"));
			qbo_row(qbo_table(qbo, "Vendor_Credits.csv", qbo_vendor_credit_columns),
				"Vendor Credit Date", qbo_text(credit, "TxnDate"), "Vendor Credit ID", id, "Vendor Credit Number", number,
				"Vendor Credit Status", balance == 0 ? "Closed" : "Open", "Vendor ID", qbo_ref(credit, "VendorRef", "value"),
				"Vendor Name", qbo_ref(credit, "VendorRef", "name"), "Total", total_text, "Balance", balance_text,
				"Item Name", qbo_ref(qbo_object(line, "ItemBasedExpenseLineDetail"), "ItemRef", "name"),
				"Account", qbo_expense_line_account(qbo, line), "Description", qbo_text(line, "Description"),
				"Item Total", amount, "Item Tax Amount", "0", NULL);
		}
	}
}

/* --- money moving between accounts --------------------------------------- */

/*
 * A bank deposit. A line linking a received payment moves that payment out
 * of the account it was deposited to (Undeposited Funds); any other line
 * brings money in from the account it names (an owner's contribution,
 * other income). Cash back is a negative line and is left out with a note.
 */
static void
qbo_deposits(Qbo *qbo)
{
	JsonArray *deposits = qbo_entities(qbo, "Deposit");
	QboTable *table = qbo_table(qbo, "Deposit.csv", qbo_move_columns);
	guint i, l;
	for (i = 0; deposits != NULL && i < json_array_get_length(deposits); i++)
	{
		JsonObject *deposit = json_array_get_object_element(deposits, i);
		JsonArray *lines = qbo_array(deposit, "Line");
		const gchar *to = qbo_account(qbo, deposit, "DepositToAccountRef");
		for (l = 0; lines != NULL && l < json_array_get_length(lines); l++)
		{
			JsonObject *line = json_array_get_object_element(lines, l);
			JsonArray *links = qbo_array(line, "LinkedTxn");
			gint64 amount = qbo_minor(qbo, line, "Amount");
			g_autofree gchar *amount_text = NULL;
			const gchar *from = NULL;
			if (amount <= 0)
			{
				qbo_note(qbo, "Deposit %s line %u: cash back is not imported", qbo_text(deposit, "Id"), l + 1);
				continue;
			}
			if (links != NULL && json_array_get_length(links) > 0)
			{
				JsonObject *link = json_array_get_object_element(links, 0);
				from = g_hash_table_lookup(qbo->payment_accounts, qbo_text(link, "TxnId"));
				if (from == NULL)
					from = qbo->undeposited != NULL ? qbo->undeposited : "Undeposited Funds";
			}
			else
				from = qbo_account(qbo, qbo_object(line, "DepositLineDetail"), "AccountRef");
			amount_text = qbo_amount_text(qbo, amount);
			qbo_row(table, "Transaction Date", qbo_text(deposit, "TxnDate"), "Transaction Type", "Deposit",
				"From Account", from, "To Account", to, "Reference", qbo_text(deposit, "Id"),
				"Description", qbo_text(line, "Description"), "Currency Code", qbo->currency, "Total", amount_text, NULL);
		}
	}
}

static void
qbo_transfers(Qbo *qbo)
{
	JsonArray *transfers = qbo_entities(qbo, "Transfer");
	QboTable *table = qbo_table(qbo, "Transfer_Fund.csv", qbo_move_columns);
	guint i;
	for (i = 0; transfers != NULL && i < json_array_get_length(transfers); i++)
	{
		JsonObject *transfer = json_array_get_object_element(transfers, i);
		g_autofree gchar *amount = qbo_amount_text(qbo, qbo_minor(qbo, transfer, "Amount"));
		qbo_row(table, "Transaction Date", qbo_text(transfer, "TxnDate"), "Transaction Type", "Funds Transfer",
			"From Account", qbo_account(qbo, transfer, "FromAccountRef"),
			"To Account", qbo_account(qbo, transfer, "ToAccountRef"), "Reference", qbo_text(transfer, "Id"),
			"Description", qbo_text(transfer, "PrivateNote"), "Currency Code", qbo->currency, "Total", amount, NULL);
	}
}

static void
qbo_journals(Qbo *qbo)
{
	JsonArray *entries = qbo_entities(qbo, "JournalEntry");
	QboTable *table = qbo_table(qbo, "Journal.csv", qbo_journal_columns);
	guint i, l;
	for (i = 0; entries != NULL && i < json_array_get_length(entries); i++)
	{
		JsonObject *entry = json_array_get_object_element(entries, i);
		JsonArray *lines = qbo_array(entry, "Line");
		g_autofree gchar *id = g_strdup_printf("je-%s", qbo_text(entry, "Id"));
		const gchar *number = *qbo_text(entry, "DocNumber") != '\0' ? qbo_text(entry, "DocNumber") : id;
		for (l = 0; lines != NULL && l < json_array_get_length(lines); l++)
		{
			JsonObject *line = json_array_get_object_element(lines, l);
			JsonObject *detail = qbo_object(line, "JournalEntryLineDetail");
			gint64 amount = qbo_minor(qbo, line, "Amount");
			gboolean debit = g_strcmp0(qbo_text(detail, "PostingType"), "Debit") == 0;
			if (detail == NULL)
				continue;
			qbo_journal_line(qbo, table, qbo_text(entry, "TxnDate"), id, number, qbo_account(qbo, detail, "AccountRef"),
				debit ? amount : 0, debit ? 0 : amount, qbo_ref(qbo_object(detail, "Entity"), "EntityRef", "name"),
				qbo_text(line, "Description"));
		}
	}
}

/* --- the checks QuickBooks itself answers --------------------------------- */

/* The rows of a report, depth first: Data rows' ColData, every level. */
static void
qbo_report_rows(JsonObject *rows, GPtrArray *out)
{
	JsonArray *list = qbo_array(rows, "Row");
	guint i;
	for (i = 0; list != NULL && i < json_array_get_length(list); i++)
	{
		JsonObject *row = json_array_get_object_element(list, i);
		if (qbo_array(row, "ColData") != NULL && g_strcmp0(qbo_text(row, "type"), "Section") != 0)
			g_ptr_array_add(out, qbo_array(row, "ColData"));
		qbo_report_rows(qbo_object(row, "Rows"), out);
	}
}

/* The grand total of an aging report: the last column of the summary of
 * the row grouped GrandTotal. */
static gboolean
qbo_report_total(Qbo *qbo, JsonObject *report, gint64 *out)
{
	JsonArray *rows = qbo_array(qbo_object(report, "Rows"), "Row");
	guint i;
	for (i = 0; rows != NULL && i < json_array_get_length(rows); i++)
	{
		JsonObject *row = json_array_get_object_element(rows, i);
		JsonArray *columns = qbo_array(qbo_object(row, "Summary"), "ColData");
		if (g_strcmp0(qbo_text(row, "group"), "GrandTotal") != 0 || columns == NULL || json_array_get_length(columns) == 0)
			continue;
		*out = qbo_minor(qbo, json_array_get_object_element(columns, json_array_get_length(columns) - 1), "value");
		return TRUE;
	}
	return FALSE;
}

/*
 * QuickBooks' own trial balance and aging totals, as the reconcile step's
 * "check": every account's balance at the report date, and what customers
 * and vendors still owed. The import is then held to QuickBooks' figures,
 * not only to the documents it was built from.
 */
static void
qbo_checks(Qbo *qbo)
{
	JsonObject *reports = qbo_object(qbo->company, "reports");
	JsonObject *trial = qbo_object(reports, "TrialBalance");
	JsonObject *check = json_object_new();
	JsonArray *rows = json_array_new();
	g_autoptr(GPtrArray) data = g_ptr_array_new();
	gint64 total = 0;
	guint i;
	qbo_report_rows(qbo_object(trial, "Rows"), data);
	for (i = 0; i < data->len; i++)
	{
		JsonArray *columns = g_ptr_array_index(data, i);
		JsonObject *name, *row;
		const gchar *account;
		g_autofree gchar *debit = NULL, *credit = NULL;
		if (json_array_get_length(columns) < 3)
			continue;
		name = json_array_get_object_element(columns, 0);
		/* Only rows naming an account: the total row carries no id. */
		if (*qbo_text(name, "id") == '\0')
			continue;
		account = g_hash_table_lookup(qbo->accounts, qbo_text(name, "id"));
		debit = qbo_amount_text(qbo, qbo_minor(qbo, json_array_get_object_element(columns, 1), "value"));
		credit = qbo_amount_text(qbo, qbo_minor(qbo, json_array_get_object_element(columns, 2), "value"));
		row = json_object_new();
		json_object_set_string_member(row, "account", account != NULL ? account : qbo_text(name, "value"));
		/* Retained earnings holds earlier years' profit in a trial
		 * balance; a sales tax liability is VENTURE's tax control. */
		{
			const gchar *role = g_hash_table_lookup(qbo->roles, qbo_text(name, "id"));
			if (role != NULL)
				json_object_set_string_member(row, "role", role);
		}
		json_object_set_string_member(row, "debit", debit);
		json_object_set_string_member(row, "credit", credit);
		json_array_add_object_element(rows, row);
	}
	if (json_array_get_length(rows) > 0)
	{
		json_object_set_string_member(check, "as_of", qbo_text(qbo_object(trial, "Header"), "EndPeriod"));
		json_object_set_array_member(check, "trial_balance", rows);
	}
	else
		json_array_unref(rows);
	if (qbo_report_total(qbo, qbo_object(reports, "AgedReceivables"), &total))
	{
		g_autofree gchar *text = qbo_amount_text(qbo, total);
		json_object_set_string_member(check, "receivables", text);
		json_object_set_string_member(check, "receivables_as_of",
			qbo_text(qbo_object(qbo_object(reports, "AgedReceivables"), "Header"), "EndPeriod"));
	}
	if (qbo_report_total(qbo, qbo_object(reports, "AgedPayables"), &total))
	{
		g_autofree gchar *text = qbo_amount_text(qbo, total);
		json_object_set_string_member(check, "payables", text);
		json_object_set_string_member(check, "payables_as_of",
			qbo_text(qbo_object(qbo_object(reports, "AgedPayables"), "Header"), "EndPeriod"));
	}
	json_object_set_object_member(qbo->manifest, "check", check);
}

/* Entities QuickBooks holds that have no home here, counted for the report. */
static void
qbo_unsupported(Qbo *qbo, JsonArray *unsupported)
{
	static const struct { const gchar *entity; const gchar *why; } homeless[] = {
		{ "Estimate", "estimates are not imported yet" },
		{ "PurchaseOrder", "purchase orders are not imported yet" },
		{ "TimeActivity", "time entries are not imported yet" },
		{ "InventoryAdjustment", "stock adjustments need the goods module's own counts" },
		{ "Budget", "budgets are set up for the year ahead, not imported" },
		{ "TaxAgency", "taxes are set up in VENTURE's tax codes" },
		{ "Class", "classes have no VENTURE record; use categories" },
		{ "Department", "locations are set up in VENTURE" },
	};
	guint i;
	for (i = 0; i < G_N_ELEMENTS(homeless); i++)
	{
		JsonArray *rows = qbo_entities(qbo, homeless[i].entity);
		if (rows != NULL && json_array_get_length(rows) > 0)
		{
			g_autofree gchar *line = g_strdup_printf("QuickBooks %s: %u not imported (%s)",
				homeless[i].entity, json_array_get_length(rows), homeless[i].why);
			json_array_add_string_element(unsupported, line);
		}
	}
	for (i = 0; i < qbo->notes->len; i++)
		json_array_add_string_element(unsupported, g_ptr_array_index(qbo->notes, i));
}

/*
 * The manifest the planner reads, from a quickbooks_online manifest: its
 * settings kept, "files" written from "quickbooks" (the recorded API
 * answers, keyed by entity name, with "reports" beside them), and "check"
 * from QuickBooks' own reports. Returns NULL with @error when the answers are
 * missing altogether; anything row-shaped is left for the planner to
 * locate.
 */
static JsonObject *
qbo_translate(JsonObject *source, guint exponent, GError **error)
{
	JsonNode *company = json_object_get_member(source, "quickbooks");
	g_autoptr(JsonNode) copy = company != NULL ? json_node_copy(company) : NULL;
	g_autoptr(JsonNode) whole = NULL;
	JsonObject *manifest, *files;
	JsonArray *unsupported;
	Qbo qbo;
	guint i;
	if (copy == NULL || !JSON_NODE_HOLDS_OBJECT(copy))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
			"VentureBooksImportService: a quickbooks_online import needs \"quickbooks\": the company's API answers by entity");
		return NULL;
	}
	/* A deep copy of the settings: json_node_copy() shares nested
	 * objects, and the stored manifest must not change under the plan. */
	{
		g_autoptr(JsonGenerator) generator = json_generator_new();
		g_autoptr(JsonParser) parser = json_parser_new();
		g_autofree gchar *text = NULL;
		JsonNode *root = json_node_new(JSON_NODE_OBJECT);
		json_node_set_object(root, source);
		json_generator_set_root(generator, root);
		text = json_generator_to_data(generator, NULL);
		json_node_unref(root);
		if (!json_parser_load_from_data(parser, text, -1, error))
			return NULL;
		whole = json_node_copy(json_parser_get_root(parser));
	}
	manifest = json_node_get_object(whole);
	json_object_remove_member(manifest, "quickbooks");
	memset(&qbo, 0, sizeof qbo);
	qbo.company = json_node_get_object(copy);
	qbo.manifest = manifest;
	qbo.exponent = exponent;
	qbo.scale = 1;
	for (i = 0; i < exponent; i++)
		qbo.scale *= 10;
	qbo.currency = json_object_get_string_member_with_default(manifest, "currency", "");
	qbo.accounts = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	qbo.items = g_hash_table_new(g_str_hash, g_str_equal);
	qbo.invoice_numbers = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	qbo.credit_numbers = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	qbo.bill_numbers = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	qbo.payment_accounts = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	qbo.customers = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	qbo.roles = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	qbo.notes = g_ptr_array_new_with_free_func(g_free);
	{
		JsonArray *items = qbo_entities(&qbo, "Item");
		for (i = 0; items != NULL && i < json_array_get_length(items); i++)
		{
			JsonObject *item = json_array_get_object_element(items, i);
			g_hash_table_insert(qbo.items, (gpointer)qbo_text(item, "Id"), item);
		}
	}
	/* Order matters only where one entity names another: the chart before
	 * anything that names an account, documents before the money that
	 * settles them, payments before the deposits that move them. */
	qbo_chart(&qbo);
	qbo_parties(&qbo, "Customer", "Contacts.csv");
	qbo_parties(&qbo, "Vendor", "Vendors.csv");
	qbo_invoices(&qbo);
	qbo_credits(&qbo);
	qbo_sales_receipts(&qbo);
	qbo_payments(&qbo);
	qbo_bills(&qbo);
	qbo_bill_payments(&qbo);
	qbo_purchases(&qbo);
	qbo_vendor_credits(&qbo);
	qbo_deposits(&qbo);
	qbo_transfers(&qbo);
	qbo_journals(&qbo);
	qbo_checks(&qbo);
	if (qbo.cash_customer)
		qbo_row(qbo_table(&qbo, "Contacts.csv", qbo_party_columns), "Contact ID", "qbo-cash-sales",
			"Display Name", "Cash sales", NULL);
	files = json_object_new();
	for (i = 0; i < qbo.n_tables; i++)
	{
		/* An empty table is no file, as in a backup that never had one. */
		if (qbo.tables[i].rows > 0)
			json_object_set_string_member(files, qbo.tables[i].file, qbo.tables[i].text->str);
		g_string_free(qbo.tables[i].text, TRUE);
	}
	json_object_set_object_member(manifest, "files", files);
	unsupported = json_object_has_member(manifest, "unsupported") &&
		JSON_NODE_HOLDS_ARRAY(json_object_get_member(manifest, "unsupported"))
		? json_object_get_array_member(manifest, "unsupported") : NULL;
	if (unsupported == NULL)
	{
		unsupported = json_array_new();
		json_object_set_array_member(manifest, "unsupported", unsupported);
	}
	qbo_unsupported(&qbo, unsupported);
	g_hash_table_unref(qbo.accounts);
	g_hash_table_unref(qbo.items);
	g_hash_table_unref(qbo.invoice_numbers);
	g_hash_table_unref(qbo.credit_numbers);
	g_hash_table_unref(qbo.bill_numbers);
	g_hash_table_unref(qbo.payment_accounts);
	g_hash_table_unref(qbo.customers);
	g_hash_table_unref(qbo.roles);
	g_ptr_array_unref(qbo.notes);
	return json_object_ref(manifest);
}
