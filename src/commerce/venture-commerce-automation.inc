/* SPDX-License-Identifier: AGPL-3.0-or-later */
typedef struct
{
	VentureContext *context;
	VentureCommerceService *service;
	gint64 organization;
	gchar *name;
} VenturePodCommerceImport;

static void
venture_pod_commerce_import_free(gpointer data)
{
	VenturePodCommerceImport *job = data;
	g_clear_object(&job->service);
	g_clear_object(&job->context);
	g_free(job->name);
	g_free(job);
}

/* On a fiber of its own: the shop's answers are waited for by yielding.
 * The outcome is logged and raised as commerce_imported, with what the call
 * itself once answered, so a rule that piped on {pipe->imported} binds to
 * the event instead. */
static void
venture_pod_commerce_import_run(gpointer data)
{
	VenturePodCommerceImport *job = data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GError) emit_error = NULL;
	GVariantDict event;
	gint imported = venture_commerce_service_import_for_organization(job->service, job->organization,
		job->name, NULL, NULL, NULL, &error);

	if (imported < 0)
		g_warning("venture->commerce_import: %s", error->message);
	else
		g_message("venture->commerce_import: organization %" G_GINT64_FORMAT ": imported %d",
		          job->organization, imported);
	g_variant_dict_init(&event, NULL);
	g_variant_dict_insert(&event, "organization_id", "x", job->organization);
	g_variant_dict_insert(&event, "connector", "s", NULL != job->name ? job->name : "shopify");
	g_variant_dict_insert(&event, "status", "s", imported < 0 ? "failed" : "ok");
	g_variant_dict_insert(&event, "imported", "x", (gint64)(imported < 0 ? 0 : imported));
	g_variant_dict_insert(&event, "error", "s", imported < 0 ? error->message : "");
	if (!venture_automation_emit(job->context, "commerce_imported", g_variant_dict_end(&event), &emit_error))
		g_message("venture->commerce_import: commerce_imported was not emitted: %s", emit_error->message);
}

/*
 * venture->commerce_import(ORG [, CONNECTOR]): starts the import on a fiber
 * of its own (venture_fiber_spawn()) and returns at once with
 * {'queued': <true>}; the outcome is logged and raised as commerce_imported. The import's reads from the
 * shop once waited in a nested run of the main loop (ticket #98).
 */
static gboolean venture_pod_module_handle_commerce(VentureAutomationCall *self, GVariant *params, GVariant **result)
{
	VentureCommerceService *service = venture_context_get_commerce_service(self->context);
	const gchar *organization = venture_pod_module_argument(params, 0);
	const gchar *name = venture_pod_module_argument(params, 1);
	VenturePodCommerceImport *job;
	gchar *end;
	gint64 org;
	if (!service || !organization) return FALSE;
	org = g_ascii_strtoll(organization, &end, 10);
	if (*end || org <= 0) return FALSE;
	job = g_new0(VenturePodCommerceImport, 1);
	job->context = g_object_ref(self->context);
	job->service = g_object_ref(service);
	job->organization = org;
	job->name = g_strdup(name);
	venture_fiber_spawn(venture_context_get_database(self->context), venture_pod_commerce_import_run,
		job, venture_pod_commerce_import_free);
	if (result) *result = g_variant_ref_sink(g_variant_new_parsed("{'queued': <true>}"));
	return TRUE;
}
