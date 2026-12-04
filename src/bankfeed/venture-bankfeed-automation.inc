/* SPDX-License-Identifier: AGPL-3.0-or-later */
typedef struct
{
	VentureContext *context;
	gint64 organization;
} VenturePodBankfeedSync;

/*
 * The scheduled import has ended: logged, and raised to automation as
 * bankfeed_synced with what the call itself once answered -- so a rule that
 * piped on {pipe->imported} binds to the event instead
 * (bank->bankfeed_synced => ... {event->imported}).
 */
static void
venture_pod_module_bankfeed_synced(GObject *source, GAsyncResult *result, gpointer data)
{
	VenturePodBankfeedSync *job = data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GError) emit_error = NULL;
	GVariantDict event;
	gint imported = venture_bankfeed_service_sync_due_finish(VENTURE_BANKFEED_SERVICE(source), result, &error);

	if (imported < 0)
		g_warning("venture->bankfeed_sync: %s", error->message);
	else
		g_message("venture->bankfeed_sync: organization %" G_GINT64_FORMAT ": imported %d",
		          job->organization, imported);
	g_variant_dict_init(&event, NULL);
	g_variant_dict_insert(&event, "organization_id", "x", job->organization);
	g_variant_dict_insert(&event, "status", "s", imported < 0 ? "failed" : "ok");
	g_variant_dict_insert(&event, "imported", "x", (gint64)(imported < 0 ? 0 : imported));
	g_variant_dict_insert(&event, "error", "s", imported < 0 ? error->message : "");
	if (!venture_automation_emit(job->context, "bankfeed_synced", g_variant_dict_end(&event), &emit_error))
		g_message("venture->bankfeed_sync: bankfeed_synced was not emitted: %s", emit_error->message);
	g_object_unref(job->context);
	g_free(job);
}

/*
 * venture->bankfeed_sync(ORG): starts the organization's scheduled bank
 * import and returns at once with {'queued': <true>}; the import goes on
 * asynchronously, its outcome is logged and raised as bankfeed_synced. The
 * handler once waited for every provider in a nested run of the main loop
 * (ticket #98).
 */
static gboolean venture_pod_module_handle_bankfeed(VentureAutomationCall *self, GVariant *params, GVariant **result)
{
	VentureBankFeedService *service = venture_context_get_bankfeed_service(self->context);
	const gchar *organization = venture_pod_module_argument(params, 0);
	VenturePodBankfeedSync *job;
	gchar *end;
	gint64 org;
	if (!service || !organization) return FALSE;
	org = g_ascii_strtoll(organization, &end, 10);
	if (*end || org <= 0) return FALSE;
	job = g_new0(VenturePodBankfeedSync, 1);
	job->context = g_object_ref(self->context);
	job->organization = org;
	/* Its outcome is raised from a fiber of its own (VENTURE #98 step 4c):
	 * rules on bankfeed_synced may write. */
	venture_bankfeed_service_sync_due_async(service, org, NULL, NULL, venture_fiber_ready,
		venture_fiber_ready_new(venture_context_get_database(self->context),
		                        venture_pod_module_bankfeed_synced, job));
	if (result) *result = g_variant_ref_sink(g_variant_new_parsed("{'queued': <true>}"));
	return TRUE;
}
