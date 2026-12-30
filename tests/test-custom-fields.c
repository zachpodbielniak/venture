/*
 * test-custom-fields.c - Accounting custom fields, layouts and required values.
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <venture.h>
#include <string.h>
#include <libsoup/soup.h>
#include "venture-test-util.h"
#include "venture-test-ready-database.h"

typedef struct
{
	VentureDatabase *db;
	VentureConfig *config;
	VentureContext *context;
	gint64 org;
} Fixture;

static void
actor_init(VentureActor *actor)
{
	actor->kind = VENTURE_ACTOR_KIND_USER;
	actor->name = "fields";
	actor->prompt = NULL;
	actor->request_id = NULL;
	actor->approved_by = NULL;
}

static void
save(Fixture *f, VentureEntity *record)
{
	g_autoptr(GError) error = NULL;
	g_assert_true(venture_database_save(f->db, record, NULL, &error));
	g_assert_no_error(error);
}

static void
setup(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	(void)data;
	f->config = venture_config_new();
	f->db = venture_database_new("sqlite://:memory:", &error);
	g_assert_no_error(error);
	g_assert_true(venture_test_database_make_ready(f->db, &error));
	g_assert_no_error(error);
	f->context = venture_context_new(f->config, f->db);
	f->org = venture_context_get_default_organization_id(f->context);
}

static void
teardown(Fixture *f, gconstpointer data)
{
	(void)data;
	g_clear_object(&f->context);
	g_clear_object(&f->db);
	g_clear_object(&f->config);
}

typedef struct
{
	gboolean done;
	GBytes *bytes;
	GError *error;
} HttpResult;

static void
http_done(GObject *source, GAsyncResult *result, gpointer data)
{
	HttpResult *response = data;
	response->bytes = soup_session_send_and_read_finish(SOUP_SESSION(source), result, &response->error);
	response->done = TRUE;
}

static guint
http_request(VentureWebServer *server, const gchar *method, const gchar *path,
	const gchar *content_type, const gchar *body, gchar **out)
{
	g_autoptr(SoupSession) session = soup_session_new_with_options("timeout", 15, NULL);
	g_autoptr(SoupMessage) message = NULL;
	g_autofree gchar *url = g_strconcat(venture_web_server_get_base_url(server), path, NULL);
	HttpResult response;
	memset(&response, 0, sizeof(response));
	message = soup_message_new(method, url);
	soup_message_set_flags(message, SOUP_MESSAGE_NO_REDIRECT);
	if (body != NULL)
	{
		g_autoptr(GBytes) payload = g_bytes_new(body, strlen(body));
		soup_message_set_request_body_from_bytes(message,
			content_type ? content_type : "application/json", payload);
	}
	soup_session_send_and_read_async(session, message, G_PRIORITY_DEFAULT, NULL, http_done, &response);
	while (!response.done)
		g_main_context_iteration(NULL, TRUE);
	g_assert_no_error(response.error);
	if (out && response.bytes)
		*out = g_strndup(g_bytes_get_data(response.bytes, NULL), g_bytes_get_size(response.bytes));
	g_clear_pointer(&response.bytes, g_bytes_unref);
	return soup_message_get_status(message);
}

static void
test_required_value_and_layout(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) field = NULL;
	g_autoptr(VentureEntity) layout = NULL;
	g_autoptr(VentureCompany) company = NULL;
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GPtrArray) values = NULL;
	g_autofree gchar *order = NULL;
	VentureActor actor;
	(void)data;
	actor_init(&actor);
	company = venture_company_new();
	g_object_set(company, "name", "With extras", NULL);
	venture_entity_set_organization_id(VENTURE_ENTITY(company), f->org);
	save(f, VENTURE_ENTITY(company));
	field = venture_custom_fields_service_define(venture_custom_fields_service_get(f->db),
		f->org, "company", "po_number", "string", TRUE, NULL, &actor, &error);
	g_assert_no_error(error);
	g_assert_nonnull(field);
	g_assert_false(venture_database_save(f->db, VENTURE_ENTITY(company), &actor, &error));
	g_assert_nonnull(error);
	g_assert_nonnull(strstr(error->message, "po_number"));
	g_clear_error(&error);
	g_assert_true(venture_custom_fields_service_put_value(venture_custom_fields_service_get(f->db),
		f->org, "company", venture_entity_get_id(VENTURE_ENTITY(company)),
		"po_number", "PO-42", &actor, &error));
	g_assert_no_error(error);
	{
		gint64 id = venture_entity_get_id(VENTURE_ENTITY(company));
		g_clear_object(&company);
		company = VENTURE_COMPANY(venture_database_get(f->db, VENTURE_TYPE_COMPANY, id, &error));
		g_assert_no_error(error);
	}
	g_object_set(company, "name", "With extras named", NULL);
	save(f, VENTURE_ENTITY(company));
	query = venture_query_new(VENTURE_TYPE_CUSTOM_FIELD_VALUE);
	venture_query_set_organization(query, f->org);
	venture_query_add_filter_string(query, "record-type", VENTURE_FILTER_OP_EQ, "company", NULL);
	venture_query_add_filter_int(query, "record-id", VENTURE_FILTER_OP_EQ,
		venture_entity_get_id(VENTURE_ENTITY(company)), NULL);
	values = venture_database_find(f->db, query, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(values->len, ==, 1);
	layout = venture_custom_fields_service_set_layout(venture_custom_fields_service_get(f->db),
		f->org, "company", "[\"name\",\"po_number\"]", &actor, &error);
	g_assert_no_error(error);
	g_object_get(layout, "field-order", &order, NULL);
	g_assert_nonnull(strstr(order, "po_number"));
}

static void
test_attribute_satisfies_required(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) field = NULL;
	g_autoptr(VentureCompany) company = NULL;
	VentureActor actor;
	(void)data;
	actor_init(&actor);
	field = venture_custom_fields_service_define(venture_custom_fields_service_get(f->db),
		f->org, "company", "cost_center", "string", TRUE, NULL, &actor, &error);
	g_assert_no_error(error);
	g_assert_nonnull(field);
	company = venture_company_new();
	g_object_set(company, "name", "Needs center", NULL);
	venture_entity_set_organization_id(VENTURE_ENTITY(company), f->org);
	g_assert_false(venture_database_save(f->db, VENTURE_ENTITY(company), &actor, &error));
	g_clear_error(&error);
	venture_entity_set_attribute(VENTURE_ENTITY(company), "cost_center", "OPS");
	save(f, VENTURE_ENTITY(company));
}

static void
test_settings_fields_page(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureWebServer) server = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *body = NULL;
	guint16 port;
	VentureActor actor;
	(void)data;
	actor_init(&actor);
	g_assert_nonnull(venture_custom_fields_service_define(venture_custom_fields_service_get(f->db),
		f->org, "vendor_bill", "job_code", "string", FALSE, NULL, &actor, &error));
	dir = g_dir_make_tmp("venture-fields-XXXXXX", &error);
	g_assert_no_error(error);
	port = 0;
	g_object_set(f->config, "state-dir", dir, "server-bind-address", "127.0.0.1",
		"server-port", (gint64)port, "security-require-auth", FALSE, NULL);
	server = venture_web_server_new(f->context, &error);
	g_assert_true(venture_web_server_start(server, &error));
	port = venture_web_server_get_port(server);
	g_assert_cmpuint(http_request(server, "GET", "/settings/fields", NULL, NULL, &body), ==, 200);
	g_assert_nonnull(strstr(body, "job_code"));
	g_assert_cmpuint(http_request(server, "POST", "/settings/fields",
		"application/x-www-form-urlencoded",
		"action=field&record_type=vendor_bill&name=site&kind=string&required=0", NULL), ==, 302);
	venture_test_remove_tree(dir);
}

static void
test_kind_and_enum_validation(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) field = NULL;
	g_autoptr(VentureCompany) company = NULL;
	VentureActor actor;
	(void)data;
	actor_init(&actor);
	field = venture_custom_fields_service_define(venture_custom_fields_service_get(f->db),
		f->org, "company", "headcount", "integer", TRUE, NULL, &actor, &error);
	g_assert_no_error(error);
	company = venture_company_new();
	g_object_set(company, "name", "Counts", NULL);
	venture_entity_set_organization_id(VENTURE_ENTITY(company), f->org);
	venture_entity_set_attribute(VENTURE_ENTITY(company), "headcount", "not an integer");
	g_assert_false(venture_database_save(f->db, VENTURE_ENTITY(company), &actor, &error));
	g_assert_nonnull(error);
	g_assert_true(strstr(error->message, "integer") != NULL || strstr(error->message, "headcount") != NULL);
	g_clear_error(&error);
	venture_entity_set_attribute(VENTURE_ENTITY(company), "headcount", "12");
	save(f, VENTURE_ENTITY(company));
	g_assert_nonnull(venture_custom_fields_service_define(venture_custom_fields_service_get(f->db),
		f->org, "company", "region", "enum", TRUE, "[\"east\",\"west\"]", &actor, &error));
	g_assert_no_error(error);
	venture_entity_set_attribute(VENTURE_ENTITY(company), "region", "south");
	g_assert_false(venture_database_save(f->db, VENTURE_ENTITY(company), &actor, &error));
	g_clear_error(&error);
	venture_entity_set_attribute(VENTURE_ENTITY(company), "region", "east");
	save(f, VENTURE_ENTITY(company));
}

static void
test_form_shows_layout_field(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureWebServer) server = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *body = NULL;
	guint16 port;
	VentureActor actor;
	(void)data;
	actor_init(&actor);
	g_assert_nonnull(venture_custom_fields_service_define(venture_custom_fields_service_get(f->db),
		f->org, "company", "po_number", "string", TRUE, NULL, &actor, &error));
	g_assert_nonnull(venture_custom_fields_service_set_layout(venture_custom_fields_service_get(f->db),
		f->org, "company", "[\"po_number\",\"name\"]", &actor, &error));
	dir = g_dir_make_tmp("venture-fields-form-XXXXXX", &error);
	g_assert_no_error(error);
	port = 0;
	g_object_set(f->config, "state-dir", dir, "server-bind-address", "127.0.0.1",
		"server-port", (gint64)port, "security-require-auth", FALSE, NULL);
	server = venture_web_server_new(f->context, &error);
	g_assert_true(venture_web_server_start(server, &error));
	port = venture_web_server_get_port(server);
	g_assert_cmpuint(http_request(server, "GET", "/e/company/new", NULL, NULL, &body), ==, 200);
	g_assert_nonnull(strstr(body, "po_number"));
	g_assert_nonnull(strstr(body, "name=\"po_number\""));
	g_assert_true(strstr(body, "name=\"po_number\"") < strstr(body, "name=\"name\""));
	venture_test_remove_tree(dir);
}

/* Custom definitions must never turn a built-in secret into a form input. */
static void
test_reserved_names(Fixture *f, gconstpointer data)
{
	const gchar *names[] = { "token", "id", "uuid", "created_at", "bad.name", NULL };
	guint i;
	(void)data;
	for (i = 0; names[i] != NULL; i++)
	{
		g_autoptr(GError) error = NULL;
		g_autoptr(VentureEntity) field = venture_custom_fields_service_define(
			venture_custom_fields_service_get(f->db), f->org, "forge", names[i],
			"string", FALSE, NULL, NULL, &error);
		g_assert_null(field);
		g_assert_nonnull(error);
	}
}

static void
test_clear_and_overflow(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) field = NULL;
	g_autoptr(VentureCompany) company = venture_company_new();
	(void)data;
	field = venture_custom_fields_service_define(venture_custom_fields_service_get(f->db),
		f->org, "company", "count", "integer", TRUE, NULL, NULL, &error);
	g_assert_no_error(error);
	g_object_set(company, "name", "Counted", NULL);
	venture_entity_set_organization_id(VENTURE_ENTITY(company), f->org);
	venture_entity_set_attribute(VENTURE_ENTITY(company), "count", "12");
	save(f, VENTURE_ENTITY(company));
	venture_entity_set_attribute(VENTURE_ENTITY(company), "count", "");
	g_assert_false(venture_database_save(f->db, VENTURE_ENTITY(company), NULL, &error));
	g_assert_nonnull(error);
	g_clear_error(&error);
	venture_entity_set_attribute(VENTURE_ENTITY(company), "count", "9999999999999999999999999");
	g_assert_false(venture_database_save(f->db, VENTURE_ENTITY(company), NULL, &error));
	g_assert_nonnull(error);
}

/* Clearing an optional value must clear its index as well, so reopening
 * the form cannot resurrect the old text. */
static void
test_optional_clear_and_direct_write(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) field = NULL;
	g_autoptr(VentureEntity) stored = NULL;
	g_autoptr(VentureCompany) company = venture_company_new();
	g_autoptr(VentureCustomFieldValue) direct = venture_custom_field_value_new();
	g_autoptr(GPtrArray) specs = NULL;
	(void)data;
	field = venture_custom_fields_service_define(venture_custom_fields_service_get(f->db),
		f->org, "company", "optional_code", "string", FALSE, NULL, NULL, &error);
	g_assert_no_error(error);
	g_object_set(company, "name", "Optional", "organization-id", f->org, NULL);
	venture_entity_set_attribute(VENTURE_ENTITY(company), "optional_code", "OLD");
	save(f, VENTURE_ENTITY(company));
	venture_entity_set_attribute(VENTURE_ENTITY(company), "optional_code", NULL);
	save(f, VENTURE_ENTITY(company));
	stored = venture_database_get(f->db, VENTURE_TYPE_COMPANY, venture_entity_get_id(VENTURE_ENTITY(company)), &error);
	g_assert_no_error(error);
	specs = venture_custom_fields_form_specs(f->db, f->org, "company", stored, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(venture_entity_get_attribute(stored, "optional_code"), ==, "");
	g_object_set(direct, "organization-id", f->org, "record-type", "company",
		"record-id", venture_entity_get_id(stored), "name", "optional_code", "value", "BYPASS", NULL);
	g_assert_false(venture_database_save(f->db, VENTURE_ENTITY(direct), NULL, &error));
	g_assert_nonnull(error);
	g_clear_error(&error);
	g_clear_object(&field);
	field = venture_custom_fields_service_define(venture_custom_fields_service_get(f->db),
		f->org, "company", "bad_enum", "enum", FALSE, "[42]", NULL, &error);
	g_assert_null(field);
	g_assert_nonnull(error);
}

static void
test_legacy_secret_redaction(void)
{
	g_autoptr(VentureForge) before = venture_forge_new();
	g_autoptr(VentureForge) after = venture_forge_new();
	g_autoptr(VentureCustomFieldValue) value = venture_custom_field_value_new();
	g_autoptr(JsonNode) node = NULL;
	g_autofree gchar *json = NULL;
	venture_entity_set_attribute(VENTURE_ENTITY(before), "token", "legacy-synthetic-secret");
	venture_entity_set_attribute(VENTURE_ENTITY(after), "token", "legacy-synthetic-secret");
	venture_entity_set_attribute(VENTURE_ENTITY(after), "label", "changed");
	node = venture_serializable_to_json(VENTURE_SERIALIZABLE(after), FALSE);
	json = venture_json_to_string(node, FALSE);
	g_assert_null(strstr(json, "legacy-synthetic-secret"));
	g_clear_pointer(&node, json_node_unref);
	g_clear_pointer(&json, g_free);
	node = venture_entity_diff(VENTURE_ENTITY(before), VENTURE_ENTITY(after));
	json = venture_json_to_string(node, FALSE);
	g_assert_null(strstr(json, "legacy-synthetic-secret"));
	g_assert_nonnull(strstr(json, "redacted"));
	g_clear_pointer(&node, json_node_unref);
	g_clear_pointer(&json, g_free);
	g_object_set(value, "value", "legacy-synthetic-secret", NULL);
	node = venture_serializable_to_json(VENTURE_SERIALIZABLE(value), FALSE);
	json = venture_json_to_string(node, FALSE);
	g_assert_null(strstr(json, "legacy-synthetic-secret"));
}

/*
 * What `venturectl fields define` and `fields layout` send: the names, and
 * not the key made of them, which is the server's to work out. A required
 * column, it was asked for before it was derived, and the documented
 * command was refused with "Field key: is required".
 */
static void
test_generic_create_derives_the_key(Fixture *f, gconstpointer data)
{
	g_autoptr(VentureEntity) field = VENTURE_ENTITY(venture_accounting_custom_field_new());
	g_autoptr(VentureEntity) layout = VENTURE_ENTITY(venture_accounting_layout_new());
	g_autoptr(VentureEntity) nameless = VENTURE_ENTITY(venture_accounting_custom_field_new());
	g_autoptr(GError) error = NULL;
	g_autofree gchar *field_key = NULL;
	g_autofree gchar *layout_key = NULL;
	VentureActor actor;
	(void)data;
	actor_init(&actor);
	g_object_set(field, "record-type", "company", "name", "shelf", "kind", "string", "organization-id", f->org, NULL);
	g_assert_true(venture_database_save(f->db, field, &actor, &error));
	g_assert_no_error(error);
	g_object_get(field, "field-key", &field_key, NULL);
	g_assert_cmpstr(field_key, ==, "company:shelf");
	g_object_set(layout, "record-type", "company", "field-order", "[\"shelf\"]", "organization-id", f->org, NULL);
	g_assert_true(venture_database_save(f->db, layout, &actor, &error));
	g_assert_no_error(error);
	g_object_get(layout, "layout-key", &layout_key, NULL);
	g_assert_cmpstr(layout_key, ==, "company");
	/* What is really missing is still what the refusal names. */
	g_object_set(nameless, "record-type", "company", "kind", "string", "organization-id", f->org, NULL);
	g_assert_false(venture_database_save(f->db, nameless, &actor, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
	g_assert_nonnull(strstr(error->message, "Name"));
}

/*
 * What breaks if this regresses: a deleted definition or layout keeps its
 * key, so the field can never be defined again -- not from the settings page,
 * and not through the generic create the CLI and REST use.
 */
static void
test_define_after_delete(Fixture *f, gconstpointer data)
{
	VentureCustomFieldsService *service = venture_custom_fields_service_get(f->db);
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) field = NULL;
	g_autoptr(VentureEntity) again = NULL;
	g_autoptr(VentureEntity) layout = NULL;
	g_autoptr(VentureEntity) relaid = NULL;
	g_autoptr(VentureEntity) generic = NULL;
	g_autoptr(VentureEntity) stored = NULL;
	g_autoptr(VentureEntity) second = NULL;
	g_autofree gchar *kind = NULL;
	gboolean required = TRUE;
	VentureActor actor;
	(void)data;
	actor_init(&actor);
	field = venture_custom_fields_service_define(service, f->org, "company", "po_number", "string",
		TRUE, NULL, &actor, &error);
	g_assert_no_error(error);
	g_assert_true(venture_database_delete(f->db, field, &actor, &error));
	again = venture_custom_fields_service_define(service, f->org, "company", "po_number", "integer",
		FALSE, NULL, &actor, &error);
	g_assert_no_error(error);
	g_assert_nonnull(again);
	g_assert_cmpint(venture_entity_get_id(again), ==, venture_entity_get_id(field));

	g_assert_true(venture_database_delete(f->db, again, &actor, &error));
	generic = VENTURE_ENTITY(venture_accounting_custom_field_new());
	g_object_set(generic, "record-type", "company", "name", "po_number", "kind", "double",
		"field-key", "company:po_number", NULL);
	venture_entity_set_organization_id(generic, f->org);
	g_assert_true(venture_database_save(f->db, generic, &actor, &error));
	g_assert_no_error(error);
	stored = venture_database_get(f->db, VENTURE_TYPE_ACCOUNTING_CUSTOM_FIELD,
		venture_entity_get_id(generic), &error);
	g_assert_nonnull(stored);
	g_assert_false(venture_entity_is_deleted(stored));
	g_object_get(stored, "kind", &kind, "required", &required, NULL);
	g_assert_cmpstr(kind, ==, "double");
	g_assert_false(required);

	/* A live one is still one of a kind. */
	second = VENTURE_ENTITY(venture_accounting_custom_field_new());
	g_object_set(second, "record-type", "company", "name", "po_number", "kind", "string",
		"field-key", "company:po_number", NULL);
	venture_entity_set_organization_id(second, f->org);
	g_assert_false(venture_database_save(f->db, second, &actor, &error));
	g_assert_nonnull(error);
	g_clear_error(&error);

	layout = venture_custom_fields_service_set_layout(service, f->org, "company", "[\"name\"]", &actor, &error);
	g_assert_no_error(error);
	g_assert_true(venture_database_delete(f->db, layout, &actor, &error));
	relaid = venture_custom_fields_service_set_layout(service, f->org, "company", "[\"po_number\"]", &actor, &error);
	g_assert_no_error(error);
	g_assert_nonnull(relaid);
	g_assert_false(venture_entity_is_deleted(relaid));
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_test_add("/custom-fields/required-and-layout", Fixture, NULL, setup,
		test_required_value_and_layout, teardown);
	g_test_add("/custom-fields/attribute-satisfies-required", Fixture, NULL, setup,
		test_attribute_satisfies_required, teardown);
	g_test_add("/custom-fields/settings-page", Fixture, NULL, setup,
		test_settings_fields_page, teardown);
	g_test_add("/custom-fields/kind-and-enum", Fixture, NULL, setup,
		test_kind_and_enum_validation, teardown);
	g_test_add("/custom-fields/form-layout", Fixture, NULL, setup,
		test_form_shows_layout_field, teardown);
	g_test_add("/custom-fields/reserved-names", Fixture, NULL, setup, test_reserved_names, teardown);
	g_test_add("/custom-fields/clear-overflow", Fixture, NULL, setup, test_clear_and_overflow, teardown);
	g_test_add("/custom-fields/optional-clear-direct", Fixture, NULL, setup, test_optional_clear_and_direct_write, teardown);
	g_test_add("/custom-fields/generic-create-derives-the-key", Fixture, NULL, setup, test_generic_create_derives_the_key, teardown);
	g_test_add("/custom-fields/define-after-delete", Fixture, NULL, setup, test_define_after_delete, teardown);
	g_test_add_func("/custom-fields/legacy-secret-redaction", test_legacy_secret_redaction);
	return g_test_run();
}
