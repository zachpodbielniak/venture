/* SPDX-License-Identifier: AGPL-3.0-or-later */

static VentureEntity *booking_page_current(VentureBookingService *self, VentureEntity *page, GError **error)
{
	g_autoptr(VentureEntity) fresh = NULL;
	gboolean active = FALSE;
	if (self->database == NULL || venture_entity_registry_lookup(venture_entity_registry_get_default(), "booking_page") == G_TYPE_INVALID)
		return refuse(error, VENTURE_ERROR_NOT_FOUND, "Booking not found"), NULL;
	fresh = venture_database_get(self->database, VENTURE_TYPE_BOOKING_PAGE, venture_entity_get_id(page), NULL);
	if (fresh != NULL) g_object_get(fresh, "active", &active, NULL);
	if (fresh == NULL || !active || venture_entity_is_deleted(fresh) || venture_entity_get_organization_id(fresh) != venture_entity_get_organization_id(page))
		return refuse(error, VENTURE_ERROR_NOT_FOUND, "Booking not found"), NULL;
	return g_steal_pointer(&fresh);
}

static gboolean booking_offered(VentureBookingService *self, VentureEntity *page, Page *shape,
	GDateTime *when, GDateTime *now, GError **error)
{
	g_autoptr(GPtrArray) slots = compute_slots(self, page, shape, now, error);
	guint i;
	if (slots == NULL) return FALSE;
	for (i = 0; i < slots->len; i++) if (g_date_time_equal(g_ptr_array_index(slots, i), when)) return TRUE;
	return refuse(error, VENTURE_ERROR_CONFLICT, "That time is not available; choose another slot");
}

VentureEntity *venture_booking_service_reserve_selected(VentureBookingService *self, VentureEntity *page,
	const gchar *start, const gchar *resource, gint64 group_size, guint seconds, GDateTime *now, GError **error)
{
	g_autoptr(VentureEntity) fresh = NULL, hold = NULL;
	g_autoptr(GDateTime) reference = now != NULL ? g_date_time_ref(now) : venture_time_now();
	g_autoptr(GDateTime) when = NULL, ends = NULL, expires = NULL;
	g_autofree gchar *secret = NULL;
	g_autofree gchar *names = NULL;
	g_autoptr(GPtrArray) busy = NULL;
	Page shape;
	g_return_val_if_fail(VENTURE_IS_BOOKING_SERVICE(self), NULL);
	g_return_val_if_fail(VENTURE_IS_BOOKING_PAGE(page), NULL);
	if (seconds == 0 || seconds > 2700) return refuse(error, VENTURE_ERROR_VALIDATION, "A hold lasts between 1 and 2700 seconds"), NULL;
	when = venture_string_is_empty(start) ? NULL : venture_time_from_string(start, NULL);
	if (when == NULL) return refuse(error, VENTURE_ERROR_VALIDATION, "A start time is required"), NULL;
	if (self->database == NULL || !venture_database_begin(self->database, error)) return NULL;
	fresh = booking_page_current(self, page, error);
	if (fresh == NULL) goto fail;
	if (!page_read(fresh, &shape, error)) { page_clear(&shape); goto fail; }
	if (!booking_offered(self, fresh, &shape, when, reference, error)) { page_clear(&shape); goto fail; }
	ends = g_date_time_add_minutes(when, (gint)shape.duration);
	busy = load_busy(self, venture_entity_get_organization_id(fresh), &shape, reference, error);
	if (busy == NULL) { page_clear(&shape); goto fail; }
	names = booking_allocate(busy, when, ends, &shape, resource, group_size, error);
	if (names == NULL) { page_clear(&shape); goto fail; }
	expires = g_date_time_add_seconds(reference, seconds);
	secret = venture_generate_token(32);
	hold = g_object_new(VENTURE_TYPE_BOOKING_RESERVATION, "organization-id", venture_entity_get_organization_id(fresh),
		"name", "Private booking reservation", "page-id", venture_entity_get_id(fresh), "owner", shape.owner,
		"starts-at", when, "ends-at", ends, "expires-at", expires, "state", "held", "secret", secret,
		"resource-names", names, "group-size", group_size, NULL);
	page_clear(&shape);
	if (!reservation_write(self, hold, error)) goto fail;
	if (!venture_database_commit(self->database, error)) return NULL;
	return g_steal_pointer(&hold);
fail:
	venture_database_rollback(self->database);
	return NULL;
}

VentureEntity *venture_booking_service_reserve(VentureBookingService *self, VentureEntity *page,
	const gchar *start, guint seconds, GDateTime *now, GError **error)
{
	return venture_booking_service_reserve_selected(self, page, start, NULL, 1, seconds, now, error);
}

static gboolean booking_origin_valid(const gchar *origin)
{
	g_autoptr(GUri) uri = NULL;
	g_autoptr(GInetAddress) address = NULL;
	const gchar *host, *scheme, *path;
	if (venture_string_is_empty(origin) || strlen(origin) > 2048) return FALSE;
	uri = g_uri_parse(origin, G_URI_FLAGS_NONE, NULL);
	if (uri == NULL || g_uri_get_userinfo(uri) != NULL || g_uri_get_query(uri) != NULL || g_uri_get_fragment(uri) != NULL) return FALSE;
	host = g_uri_get_host(uri); scheme = g_uri_get_scheme(uri); path = g_uri_get_path(uri);
	if (venture_string_is_empty(host) || (path != NULL && *path != '\0' && g_strcmp0(path, "/") != 0)) return FALSE;
	if (g_strcmp0(scheme, "https") == 0) return TRUE;
	address = g_inet_address_new_from_string(host);
	return g_strcmp0(scheme, "http") == 0 && address != NULL && g_inet_address_get_is_loopback(address);
}

static gchar *booking_capability(VentureEntity *reservation)
{
	g_autofree gchar *secret = booking_string(reservation, "secret");
	g_autofree gchar *payload = NULL, *signature = NULL;
	g_autoptr(GDateTime) start = NULL;
	if (venture_string_is_empty(secret)) return NULL;
	g_object_get(reservation, "starts-at", &start, NULL);
	if (start == NULL) return NULL;
	payload = g_strdup_printf("%s:%" G_GINT64_FORMAT ":%" G_GINT64_FORMAT,
		venture_entity_get_uuid(reservation), g_date_time_to_unix(start) + 86400, booking_int(reservation, "generation"));
	signature = g_compute_hmac_for_string(G_CHECKSUM_SHA256, (const guchar *)secret, strlen(secret), payload, -1);
	return g_strdup_printf("%s:%s", payload, signature);
}

gchar *venture_booking_service_manage_url(VentureBookingService *self, VentureEntity *reservation,
	const gchar *origin, GError **error)
{
	g_autoptr(VentureEntity) page = NULL;
	g_autofree gchar *slug = NULL, *encoded = NULL, *capability = NULL;
	g_return_val_if_fail(VENTURE_IS_BOOKING_SERVICE(self), NULL);
	g_return_val_if_fail(VENTURE_IS_BOOKING_RESERVATION(reservation), NULL);
	if (!booking_origin_valid(origin)) return refuse(error, VENTURE_ERROR_VALIDATION, "Booking links require an HTTPS origin (or loopback HTTP)"), NULL;
	page = venture_database_get(self->database, VENTURE_TYPE_BOOKING_PAGE, booking_int(reservation, "page-id"), error);
	if (page == NULL) return NULL;
	slug = booking_string(page, "slug"); encoded = g_uri_escape_string(slug, NULL, TRUE); capability = booking_capability(reservation);
	if (capability == NULL) return refuse(error, VENTURE_ERROR_NOT_FOUND, "Booking not found"), NULL;
	return g_strdup_printf("%.*s/book/%s/manage/%s", (gint)(strlen(origin) - (g_str_has_suffix(origin, "/") ? 1 : 0)), origin, encoded, capability);
}

static gboolean booking_mail(VentureBookingService *self, VentureEntity *reservation, VentureEntity *activity,
	const gchar *email, const gchar *origin, GError **error)
{
	VentureMailOutbox *outbox = venture_database_get_mail_outbox(self->database);
	g_autoptr(VentureMailMessage) message = NULL, queued = NULL;
	g_autofree gchar *url = NULL, *body = NULL, *key = NULL, *when_text = NULL, *resource_text = NULL;
	g_autoptr(JsonArray) names = booking_names(reservation, "resource-names");
	g_autoptr(GDateTime) when = NULL;
	if (venture_string_is_empty(origin) || outbox == NULL || venture_entity_registry_lookup(venture_entity_registry_get_default(), "mail_message") == G_TYPE_INVALID) return TRUE;
	url = venture_booking_service_manage_url(self, reservation, origin, error);
	if (url == NULL) return FALSE;
	g_object_get(activity, "starts-at", &when, NULL); when_text = venture_time_to_string(when);
	resource_text = booking_names_label(names);
	body = g_strdup_printf("Your booking is confirmed for %s.\nResources: %s\nGroup size: %" G_GINT64_FORMAT
		"\n\nUse this private link to cancel or choose another time:\n%s", when_text, resource_text,
		MAX(booking_int(reservation, "group-size"), 1), url);
	key = g_strdup_printf("booking:%s:%" G_GINT64_FORMAT, venture_entity_get_uuid(reservation), booking_int(reservation, "generation"));
	message = venture_mail_message_new();
	g_object_set(message, "organization-id", venture_entity_get_organization_id(reservation), "to", email,
		"subject", "Booking confirmation", "text-body", "A private booking confirmation was issued.", "private-text-body", body,
		"idempotency-key", key, "related-type", "booking_reservation", "related-id", venture_entity_get_id(reservation), NULL);
	queued = venture_mail_outbox_enqueue(outbox, message, NULL, error);
	return queued != NULL;
}

/* The meeting body is the one place the customer's own words are kept, and
 * booking_hook_note() reads them back from it: change both together. */
#define BOOKING_BODY_PREFIX "Booked through /book: "

VentureEntity *venture_booking_service_confirm(VentureBookingService *self, VentureEntity *reservation,
	const gchar *name, const gchar *email, const gchar *notes, const gchar *origin,
	GDateTime *now, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureEntity) hold = NULL, page = NULL, fresh = NULL, contact = NULL, activity = NULL;
	g_autoptr(GPtrArray) busy = NULL;
	g_autoptr(JsonArray) names = NULL;
	g_autoptr(GDateTime) reference = now != NULL ? g_date_time_ref(now) : venture_time_now(), expires = NULL, when = NULL, ends = NULL;
	g_autofree gchar *normal = venture_lead_normalize_email(email), *state = NULL, *subject = NULL, *body = NULL, *base = NULL, *resource_text = NULL, *resources = NULL;
	gint64 org;
	Page shape;
	g_return_val_if_fail(VENTURE_IS_BOOKING_SERVICE(self), NULL);
	g_return_val_if_fail(VENTURE_IS_BOOKING_RESERVATION(reservation), NULL);
	if (venture_string_is_empty(name) || strlen(name) > BOOKING_MAX_NAME || !g_utf8_validate(name, -1, NULL) ||
	    !*normal || !strchr(normal, '@') || strlen(normal) > BOOKING_MAX_EMAIL || strpbrk(normal, "\r\n") != NULL ||
	    (notes != NULL && (strlen(notes) > BOOKING_MAX_NOTES || !g_utf8_validate(notes, -1, NULL))))
		return refuse(error, VENTURE_ERROR_VALIDATION, "Check the name, email and notes"), NULL;
	if (self->database == NULL || !venture_database_begin(self->database, error)) return NULL;
	hold = venture_database_get(self->database, VENTURE_TYPE_BOOKING_RESERVATION, venture_entity_get_id(reservation), error);
	if (hold == NULL) goto fail;
	state = booking_string(hold, "state");
	g_object_get(hold, "expires-at", &expires, "starts-at", &when, "ends-at", &ends, NULL);
	if (g_strcmp0(state, "held") != 0 || expires == NULL || when == NULL || ends == NULL || g_date_time_compare(reference, expires) >= 0 ||
	    venture_entity_get_organization_id(hold) != venture_entity_get_organization_id(reservation))
	{ refuse(error, VENTURE_ERROR_CONFLICT, "The slot hold has expired or was used"); goto fail; }
	page = venture_database_get(self->database, VENTURE_TYPE_BOOKING_PAGE, booking_int(hold, "page-id"), error);
	if (page == NULL) goto fail;
	fresh = booking_page_current(self, page, error); if (fresh == NULL) goto fail;
	if (!page_read(fresh, &shape, error)) { page_clear(&shape); goto fail; }
	{
		g_autoptr(GDateTime) expected_end = g_date_time_add_minutes(when, (gint)shape.duration);
		if (!g_date_time_equal(expected_end, ends))
		{ page_clear(&shape); refuse(error, VENTURE_ERROR_CONFLICT, "The booking duration changed; choose another slot"); goto fail; }
	}
	shape.ignore = venture_entity_get_id(hold);
	if (!booking_offered(self, fresh, &shape, when, reference, error)) { page_clear(&shape); goto fail; }
	names = booking_names(hold, "resource-names");
	busy = load_busy(self, venture_entity_get_organization_id(fresh), &shape, reference, error);
	if (busy == NULL) { page_clear(&shape); goto fail; }
	if (!booking_assignment_free(busy, when, ends, &shape, names, MAX(booking_int(hold, "group-size"), 1)))
	{ page_clear(&shape); refuse(error, VENTURE_ERROR_CONFLICT, "That resource is no longer available"); goto fail; }
	base = !venture_string_is_empty(origin) ? g_strdup(origin) : booking_string(fresh, "public-origin");
	if (!venture_string_is_empty(base) && !booking_origin_valid(base))
	{ page_clear(&shape); refuse(error, VENTURE_ERROR_VALIDATION, "Booking links require an HTTPS origin"); goto fail; }
	org = venture_entity_get_organization_id(fresh);
	{
		g_autoptr(GError) lookup = NULL;
		contact = find_contact(self, org, email, &lookup);
		if (lookup != NULL) { page_clear(&shape); g_propagate_error(error, g_steal_pointer(&lookup)); goto fail; }
	}
	if (contact == NULL)
	{
		contact = g_object_new(VENTURE_TYPE_CONTACT, "organization-id", org, "name", name, "email", normal, "source", "booking", NULL);
		if (!venture_database_save(self->database, contact, actor, error)) { page_clear(&shape); goto fail; }
	}
	subject = g_strdup_printf("%s with %s", venture_string_is_empty(shape.title) ? "Meeting" : shape.title, name);
	resource_text = booking_names_label(names);
	resources = booking_string(hold, "resource-names");
	body = g_strdup_printf(BOOKING_BODY_PREFIX "%s <%s>\nResources: %s\nGroup size: %" G_GINT64_FORMAT "%s%s",
		name, normal, resource_text, MAX(booking_int(hold, "group-size"), 1),
		venture_string_is_empty(notes) ? "" : "\n\n", venture_string_is_empty(notes) ? "" : notes);
	activity = g_object_new(VENTURE_TYPE_ACTIVITY, "organization-id", org, "kind", VENTURE_ACTIVITY_KIND_MEETING, "owner", shape.owner,
		"subject", subject, "body", body, "starts-at", when, "ends-at", ends, "due-at", when, "status", VENTURE_ACTIVITY_STATUS_PLANNED,
		"contact-id", venture_entity_get_id(contact), "related-type", "contact", "related-id", venture_entity_get_id(contact),
		"booking-resources", resources, "booking-group-size", MAX(booking_int(hold, "group-size"), 1), NULL);
	page_clear(&shape);
	if (!venture_database_save(self->database, activity, actor, error)) goto fail;
	g_object_set(hold, "activity-id", venture_entity_get_id(activity), "state", "confirmed", "public-origin", base, NULL);
	if (!reservation_write(self, hold, error) || !booking_mail(self, hold, activity, email, base, error)) goto fail;
	if (!venture_database_commit(self->database, error)) return NULL;
	return g_steal_pointer(&activity);
fail:
	venture_database_rollback(self->database);
	return NULL;
}

VentureEntity *venture_booking_service_book_selected(VentureBookingService *self, VentureEntity *page, const gchar *start,
	const gchar *resource, gint64 group_size, const gchar *name, const gchar *email, const gchar *notes,
	GDateTime *now, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureEntity) hold = NULL, activity = NULL;
	g_return_val_if_fail(VENTURE_IS_BOOKING_SERVICE(self), NULL);
	if (self->database == NULL || !venture_database_begin(self->database, error)) return NULL;
	hold = venture_booking_service_reserve_selected(self, page, start, resource, group_size, 30, now, error);
	if (hold != NULL) activity = venture_booking_service_confirm(self, hold, name, email, notes, NULL, now, actor, error);
	if (activity == NULL) { venture_database_rollback(self->database); return NULL; }
	if (!venture_database_commit(self->database, error)) return NULL;
	return g_steal_pointer(&activity);
}

VentureEntity *venture_booking_service_book(VentureBookingService *self, VentureEntity *page, const gchar *start,
	const gchar *name, const gchar *email, const gchar *notes, GDateTime *now, const VentureActor *actor, GError **error)
{
	return venture_booking_service_book_selected(self, page, start, NULL, 1, name, email, notes, now, actor, error);
}

VentureEntity *venture_booking_service_lookup_capability(VentureBookingService *self, VentureEntity *page,
	const gchar *capability, GDateTime *now, GError **error)
{
	g_auto(GStrv) parts = NULL;
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(VentureEntity) reservation = NULL, activity = NULL;
	g_autoptr(GDateTime) reference = now != NULL ? g_date_time_ref(now) : venture_time_now();
	g_autofree gchar *expected = NULL, *state = NULL;
	gint64 expiry;
	gint status;
	g_return_val_if_fail(VENTURE_IS_BOOKING_SERVICE(self), NULL);
	if (capability == NULL || strlen(capability) > 256) goto absent;
	parts = g_strsplit(capability, ":", 5);
	if (g_strv_length(parts) != 4 || !g_uuid_string_is_valid(parts[0]) ||
	    !g_ascii_string_to_signed(parts[1], 10, 1, G_MAXINT64, &expiry, NULL) || g_date_time_to_unix(reference) >= expiry) goto absent;
	query = venture_query_new(VENTURE_TYPE_BOOKING_RESERVATION);
	venture_query_set_organization(query, venture_entity_get_organization_id(page));
	venture_query_add_filter_string(query, "uuid", VENTURE_FILTER_OP_EQ, parts[0], NULL);
	venture_query_add_filter_int(query, "page-id", VENTURE_FILTER_OP_EQ, venture_entity_get_id(page), NULL);
	reservation = venture_database_find_one(self->database, query, error);
	if (reservation == NULL) { if (error != NULL && *error != NULL) return NULL; goto absent; }
	state = booking_string(reservation, "state"); expected = booking_capability(reservation);
	if (g_strcmp0(state, "confirmed") != 0 || expected == NULL || !venture_constant_time_equal(expected, capability)) goto absent;
	activity = venture_database_get(self->database, VENTURE_TYPE_ACTIVITY, booking_int(reservation, "activity-id"), NULL);
	if (activity == NULL || venture_entity_is_deleted(activity)) goto absent;
	g_object_get(activity, "status", &status, NULL);
	if (status != VENTURE_ACTIVITY_STATUS_PLANNED) goto absent;
	return g_steal_pointer(&reservation);
absent:
	refuse(error, VENTURE_ERROR_NOT_FOUND, "Booking not found");
	return NULL;
}

/* Both the private customer link and the authenticated owner action settle
 * the reservation and meeting under their caller's transaction. */
static gboolean booking_cancel_records(VentureBookingService *self, VentureEntity *reservation,
	VentureEntity *activity, const VentureActor *actor, GError **error)
{
	g_object_set(reservation, "state", "cancelled", "secret", NULL, NULL);
	g_object_set(activity, "status", VENTURE_ACTIVITY_STATUS_CANCELLED, NULL);
	return reservation_write(self, reservation, error) && venture_database_save(self->database, activity, actor, error);
}

/* Confirmation writes "Resources: …" into the meeting. A move that only
 * updates the JSON leaves the calendar naming the lane that was left. */
static void booking_replace_resources(VentureEntity *activity, const gchar *names_json)
{
	g_autofree gchar *body = NULL, *label = NULL, *line = NULL, *next = NULL;
	g_autoptr(JsonNode) node = NULL;
	g_auto(GStrv) lines = NULL;
	guint i;
	g_object_get(activity, "body", &body, NULL);
	if (body == NULL) return;
	node = venture_json_parse(names_json, NULL);
	label = booking_names_label(node != NULL && JSON_NODE_HOLDS_ARRAY(node) ? json_node_get_array(node) : NULL);
	line = g_strdup_printf("Resources: %s", label != NULL ? label : "");
	lines = g_strsplit(body, "\n", -1);
	for (i = 0; lines != NULL && lines[i] != NULL; i++)
		if (g_str_has_prefix(lines[i], "Resources: ")) {
			g_free(lines[i]);
			lines[i] = g_strdup(line);
			break;
		}
	next = g_strjoinv("\n", lines);
	g_object_set(activity, "body", next, NULL);
}

/* The one reschedule, for the customer's link and the owner alike, under
 * the caller's transaction: the start must be offered and free. The customer
 * takes the page's current duration; @keep_length keeps the booked one. */
static gboolean booking_reschedule(VentureBookingService *self, VentureEntity *page, VentureEntity *reservation,
	VentureEntity *activity, const gchar *start, const gchar *resource, gboolean keep_length,
	GDateTime *reference, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureEntity) fresh = NULL;
	g_autoptr(GPtrArray) busy = NULL;
	g_autoptr(JsonArray) old_names = NULL;
	g_autoptr(GDateTime) when = NULL, ends = NULL, booked = NULL, booked_end = NULL;
	g_autofree gchar *secret = NULL, *names = NULL;
	gboolean ok;
	Page shape;
	fresh = booking_page_current(self, page, error); if (fresh == NULL) return FALSE;
	when = venture_string_is_empty(start) ? NULL : venture_time_from_string(start, NULL);
	if (when == NULL) return refuse(error, VENTURE_ERROR_VALIDATION, "Choose an offered time");
	if (!page_read(fresh, &shape, error)) { page_clear(&shape); return FALSE; }
	shape.ignore = venture_entity_get_id(reservation);
	if (!booking_offered(self, fresh, &shape, when, reference, error)) { page_clear(&shape); return FALSE; }
	if (keep_length) {
		g_object_get(reservation, "starts-at", &booked, "ends-at", &booked_end, NULL);
		if (booked == NULL || booked_end == NULL || g_date_time_difference(booked_end, booked) <= 0)
		{ page_clear(&shape); return refuse(error, VENTURE_ERROR_CONFLICT, "The booking has no length to keep"); }
		ends = g_date_time_add(when, g_date_time_difference(booked_end, booked));
	} else ends = g_date_time_add_minutes(when, (gint)shape.duration);
	old_names = booking_names(reservation, "resource-names");
	if (g_strcmp0(shape.selection, "pick") == 0 && venture_string_is_empty(resource) &&
	    old_names != NULL && json_array_get_length(old_names) > 0)
		resource = json_array_get_string_element(old_names, 0);
	busy = load_busy(self, venture_entity_get_organization_id(fresh), &shape, reference, error);
	if (busy == NULL) { page_clear(&shape); return FALSE; }
	/* The offered slot has the page's length today. The booking may keep a
	 * longer one, and what follows the slot can already be taken. A page
	 * with named resources is checked for the real window as they are
	 * assigned. */
	if ((shape.resources == NULL || json_array_get_length(shape.resources) == 0) && !is_free(busy, when, ends, &shape))
	{ page_clear(&shape); return refuse(error, VENTURE_ERROR_CONFLICT, "That time is not available for the booking's length; choose another slot"); }
	names = booking_allocate(busy, when, ends, &shape, resource, MAX(booking_int(reservation, "group-size"), 1), error);
	if (names == NULL) { page_clear(&shape); return FALSE; }
	booking_replace_resources(activity, names);
	g_object_set(activity, "owner", shape.owner, "starts-at", when, "ends-at", ends, "due-at", when,
		"booking-resources", names, NULL);
	secret = venture_generate_token(32);
	g_object_set(reservation, "owner", shape.owner, "starts-at", when, "ends-at", ends, "secret", secret,
		"resource-names", names, NULL);
	page_clear(&shape);
	ok = reservation_write(self, reservation, error) && venture_database_save(self->database, activity, actor, error);
	return ok;
}

/* The letter to the customer after they rescheduled through the private link. */
static gboolean booking_notify_moved(VentureBookingService *self, VentureEntity *reservation,
	VentureEntity *activity, GError **error)
{
	g_autoptr(VentureEntity) contact = NULL;
	g_autofree gchar *email = NULL, *origin = NULL;
	contact = venture_database_get(self->database, VENTURE_TYPE_CONTACT, booking_int(activity, "contact-id"), error);
	if (contact == NULL) return FALSE;
	email = booking_string(contact, "email"); origin = booking_string(reservation, "public-origin");
	return booking_mail(self, reservation, activity, email, origin, error);
}

VentureEntity *venture_booking_service_manage_selected(VentureBookingService *self, VentureEntity *page,
	const gchar *capability, const gchar *start, const gchar *resource,
	GDateTime *now, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureEntity) reservation = NULL, activity = NULL;
	g_autoptr(GDateTime) reference = now != NULL ? g_date_time_ref(now) : venture_time_now();
	g_return_val_if_fail(VENTURE_IS_BOOKING_SERVICE(self), NULL);
	if (self->database == NULL || !venture_database_begin(self->database, error)) return NULL;
	reservation = venture_booking_service_lookup_capability(self, page, capability, reference, error);
	if (reservation == NULL) goto fail;
	activity = venture_database_get(self->database, VENTURE_TYPE_ACTIVITY, booking_int(reservation, "activity-id"), error);
	if (activity == NULL) goto fail;
	if (start == NULL)
	{
		if (!booking_cancel_records(self, reservation, activity, actor, error)) goto fail;
	}
	else if (!booking_reschedule(self, page, reservation, activity, start, resource, FALSE, reference, actor, error) ||
	         !booking_notify_moved(self, reservation, activity, error)) goto fail;
	if (!venture_database_commit(self->database, error)) return NULL;
	return g_steal_pointer(&activity);
fail:
	venture_database_rollback(self->database);
	return NULL;
}

VentureEntity *venture_booking_service_move(VentureBookingService *self, gint64 organization_id,
	gint64 activity_id, const gchar *start, GDateTime *now, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureEntity) activity = NULL, reservation = NULL, page = NULL;
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GDateTime) reference = now != NULL ? g_date_time_ref(now) : venture_time_now();
	g_autoptr(GError) local = NULL;
	g_autofree gchar *state = NULL;
	gint status = 0;
	g_return_val_if_fail(VENTURE_IS_BOOKING_SERVICE(self), NULL);
	if (organization_id <= 0 || activity_id <= 0) return refuse(error, VENTURE_ERROR_NOT_FOUND, "Booking not found"), NULL;
	if (self->database == NULL || venture_entity_registry_lookup(venture_entity_registry_get_default(), "booking_page") == G_TYPE_INVALID)
		return refuse(error, VENTURE_ERROR_NOT_FOUND, "Booking not found"), NULL;
	if (!venture_database_begin(self->database, error)) return NULL;
	activity = venture_database_get(self->database, VENTURE_TYPE_ACTIVITY, activity_id, &local);
	if (local != NULL) { g_propagate_error(error, g_steal_pointer(&local)); goto fail; }
	if (activity == NULL || venture_entity_is_deleted(activity) || venture_entity_get_organization_id(activity) != organization_id)
	{ refuse(error, VENTURE_ERROR_NOT_FOUND, "Booking not found"); goto fail; }
	query = venture_query_new(VENTURE_TYPE_BOOKING_RESERVATION);
	venture_query_set_organization(query, organization_id);
	venture_query_add_filter_int(query, "activity-id", VENTURE_FILTER_OP_EQ, activity_id, NULL);
	reservation = venture_database_find_one(self->database, query, &local);
	if (local != NULL) { g_propagate_error(error, g_steal_pointer(&local)); goto fail; }
	if (reservation == NULL) { refuse(error, VENTURE_ERROR_NOT_FOUND, "Booking not found"); goto fail; }
	state = booking_string(reservation, "state");
	g_object_get(activity, "status", &status, NULL);
	if (g_strcmp0(state, "confirmed") != 0 || status != VENTURE_ACTIVITY_STATUS_PLANNED)
	{ refuse(error, VENTURE_ERROR_CONFLICT, "Only a confirmed booking can be moved"); goto fail; }
	page = venture_database_get(self->database, VENTURE_TYPE_BOOKING_PAGE, booking_int(reservation, "page-id"), error);
	if (page == NULL) { if (error == NULL || *error == NULL) refuse(error, VENTURE_ERROR_NOT_FOUND, "Booking not found"); goto fail; }
	/* No letter here: the caller sends it, with the owner as the reply address. */
	if (!booking_reschedule(self, page, reservation, activity, start, NULL, TRUE, reference, actor, error)) goto fail;
	if (!venture_database_commit(self->database, error)) return NULL;
	return g_steal_pointer(&activity);
fail:
	venture_database_rollback(self->database);
	return NULL;
}

VentureEntity *venture_booking_service_cancel(VentureBookingService *self, gint64 organization_id,
	gint64 activity_id, const VentureActor *actor, GError **error)
{
	g_autoptr(VentureEntity) activity = NULL, reservation = NULL;
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GError) local = NULL;
	g_autofree gchar *state = NULL;
	gint status = 0;
	g_return_val_if_fail(VENTURE_IS_BOOKING_SERVICE(self), NULL);
	if (organization_id <= 0 || activity_id <= 0) return refuse(error, VENTURE_ERROR_NOT_FOUND, "Booking not found"), NULL;
	if (self->database == NULL || venture_entity_registry_lookup(venture_entity_registry_get_default(), "booking_page") == G_TYPE_INVALID)
		return refuse(error, VENTURE_ERROR_NOT_FOUND, "Booking not found"), NULL;
	if (!venture_database_begin(self->database, error)) return NULL;
	activity = venture_database_get(self->database, VENTURE_TYPE_ACTIVITY, activity_id, &local);
	if (local != NULL) { g_propagate_error(error, g_steal_pointer(&local)); goto fail; }
	if (activity == NULL || venture_entity_is_deleted(activity) || venture_entity_get_organization_id(activity) != organization_id)
	{ refuse(error, VENTURE_ERROR_NOT_FOUND, "Booking not found"); goto fail; }
	query = venture_query_new(VENTURE_TYPE_BOOKING_RESERVATION);
	venture_query_set_organization(query, organization_id);
	venture_query_add_filter_int(query, "activity-id", VENTURE_FILTER_OP_EQ, activity_id, NULL);
	reservation = venture_database_find_one(self->database, query, &local);
	if (local != NULL) { g_propagate_error(error, g_steal_pointer(&local)); goto fail; }
	if (reservation == NULL) { refuse(error, VENTURE_ERROR_NOT_FOUND, "Booking not found"); goto fail; }
	state = booking_string(reservation, "state");
	g_object_get(activity, "status", &status, NULL);
	/* Already cancelled: a retry after a crash. Nothing is written. */
	if (g_strcmp0(state, "cancelled") == 0 && status == VENTURE_ACTIVITY_STATUS_CANCELLED)
	{
		venture_database_rollback(self->database);
		return g_steal_pointer(&reservation);
	}
	if (g_strcmp0(state, "confirmed") != 0 || status != VENTURE_ACTIVITY_STATUS_PLANNED)
	{ refuse(error, VENTURE_ERROR_CONFLICT, "Only a confirmed booking can be cancelled"); goto fail; }
	/* No letter here: the caller sends it. */
	if (!booking_cancel_records(self, reservation, activity, actor, error)) goto fail;
	if (!venture_database_commit(self->database, error)) return NULL;
	return g_steal_pointer(&reservation);
fail:
	venture_database_rollback(self->database);
	return NULL;
}

VentureEntity *venture_booking_service_manage(VentureBookingService *self, VentureEntity *page,
	const gchar *capability, const gchar *start, GDateTime *now, const VentureActor *actor, GError **error)
{
	return venture_booking_service_manage_selected(self, page, capability, start, NULL, now, actor, error);
}

gboolean venture_booking_service_release(VentureBookingService *self, VentureEntity *reservation, GError **error)
{
	g_autoptr(VentureEntity) fresh = NULL;
	g_autofree gchar *state = NULL;
	g_return_val_if_fail(VENTURE_IS_BOOKING_SERVICE(self), FALSE);
	if (self->database == NULL || !venture_database_begin(self->database, error)) return FALSE;
	fresh = venture_database_get(self->database, VENTURE_TYPE_BOOKING_RESERVATION, venture_entity_get_id(reservation), error);
	if (fresh == NULL) goto fail;
	state = booking_string(fresh, "state");
	if (g_strcmp0(state, "held") == 0)
	{
		g_object_set(fresh, "state", "expired", "secret", NULL, NULL);
		if (!reservation_write(self, fresh, error)) goto fail;
	}
	return venture_database_commit(self->database, error);
fail:
	venture_database_rollback(self->database);
	return FALSE;
}

/*
 * owner-user-id names the owner by account, for a writer who may not read
 * a username. Written (new, or changed), it must be an active member of the
 * page's organization and the writer that organization's owner or
 * administrator -- anyone else could turn account ids into usernames -- and
 * the member's username replaces owner. Kept while owner is changed by hand,
 * it no longer names the owner and is cleared, or the old account would
 * keep the page through the policy's owner-user-id rule.
 */
static gboolean booking_resolve_owner(VentureDatabase *database, VentureEntity *entity,
	VentureEntity *previous, GError **error)
{
	static const gint managers[] = { VENTURE_ORGANIZATION_ROLE_OWNER, VENTURE_ORGANIZATION_ROLE_ADMIN };
	VentureAccessPolicy *policy = venture_database_get_access_policy(database);
	const VentureAuthPrincipal *actor = venture_access_policy_get_actor(policy);
	gint64 user_id = booking_int(entity, "owner-user-id");
	gint64 org = venture_entity_get_organization_id(entity);
	g_autoptr(VentureAccessScope) internal = NULL;
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(VentureEntity) user = NULL;
	g_autofree gchar *username = NULL;
	gboolean active = FALSE;
	gint64 members;
	if (user_id < 0)
		return refuse(error, VENTURE_ERROR_VALIDATION, "owner_user_id must be an account id, or 0 for none");
	if (user_id == 0)
		return TRUE;
	if (previous != NULL && booking_int(previous, "owner-user-id") == user_id) {
		g_autofree gchar *owner = booking_string(entity, "owner");
		g_autofree gchar *before = booking_string(previous, "owner");
		if (g_strcmp0(owner, before) != 0)
			g_object_set(entity, "owner-user-id", (gint64)0, NULL);
		return TRUE;
	}
	if (actor != NULL && !venture_access_policy_has_organization_role(policy, actor, org, managers, G_N_ELEMENTS(managers)))
		return refuse(error, VENTURE_ERROR_PERMISSION_DENIED,
			"Only the organization's owner or administrator may name the owner by owner_user_id; name a username in owner");
	internal = venture_access_policy_enter(policy, NULL);
	query = venture_query_new(VENTURE_TYPE_ORGANIZATION_MEMBERSHIP);
	venture_query_add_filter_int(query, "user-id", VENTURE_FILTER_OP_EQ, user_id, NULL);
	venture_query_add_filter_int(query, "organization-id", VENTURE_FILTER_OP_EQ, org, NULL);
	venture_query_add_filter_string(query, "active", VENTURE_FILTER_OP_EQ, "true", NULL);
	members = venture_database_count(database, query, error);
	if (members < 0)
		return FALSE;
	if (members > 0) {
		user = venture_database_get(database, VENTURE_TYPE_USER, user_id, error);
		/* A missing row is NULL with no error; a real failure must not
		 * be rewritten as "not a member". */
		if (user == NULL && error != NULL && *error != NULL)
			return FALSE;
	}
	if (user != NULL && !venture_entity_is_deleted(user))
		g_object_get(user, "username", &username, "active", &active, NULL);
	if (!active || venture_string_is_empty(username))
		return refuse(error, VENTURE_ERROR_VALIDATION,
			"owner_user_id must name an active member of the page's organization");
	g_object_set(entity, "owner", username, NULL);
	return TRUE;
}

static gboolean booking_validate_page(VentureDatabase *database, VentureEntity *entity,
	VentureEntity *previous, gpointer data, GError **error)
{
	g_autofree gchar *origin = booking_string(entity, "public-origin");
	gboolean active = FALSE, valid;
	Page shape;
	(void)data;
	if (!booking_resolve_owner(database, entity, previous, error))
		return FALSE;
	if (booking_int(entity, "capacity") < 0 || booking_int(entity, "capacity") > 10000 ||
	    (!venture_string_is_empty(origin) && !booking_origin_valid(origin)))
		return refuse(error, VENTURE_ERROR_VALIDATION, "Use capacity 0 to 10000 and an HTTPS public origin");
	if (!venture_booking_service_price_valid(entity))
		return refuse(error, VENTURE_ERROR_VALIDATION, "Use a price of zero or more in an ISO currency, per visit, night, hour or day");
	g_object_get(entity, "active", &active, NULL);
	if (!active) return TRUE;
	valid = page_read(entity, &shape, error); page_clear(&shape);
	return valid;
}

static gboolean booking_validate_reservation(VentureDatabase *database, VentureEntity *entity,
	VentureEntity *previous, gpointer data, GError **error)
{
	(void)database; (void)previous; (void)data;
	return g_object_get_data(G_OBJECT(entity), "venture-booking-write") != NULL ||
		refuse(error, VENTURE_ERROR_PERMISSION_DENIED, "Booking reservations are maintained by the booking service");
}

#include "venture-booking-actions.inc"

void venture_booking_service_install(VentureDatabase *database)
{
	g_return_if_fail(VENTURE_IS_DATABASE(database));
	if (g_object_get_data(G_OBJECT(database), "venture-booking-installed") != NULL) return;
	venture_database_add_save_validator(database, VENTURE_TYPE_BOOKING_PAGE, booking_validate_page, NULL, NULL);
	venture_database_add_save_validator(database, VENTURE_TYPE_BOOKING_RESERVATION, booking_validate_reservation, NULL, NULL);
	g_object_set_data(G_OBJECT(database), "venture-booking-installed", GINT_TO_POINTER(1));
	booking_register_cancel(database);
}

/* The confirmation header has no blank line, so the customer's note is all
 * that follows the first one. A meeting the owner rewrote keeps whatever
 * they left there; one that no longer starts with the header has no note. */
static gchar *booking_hook_note(VentureEntity *activity)
{
	g_autofree gchar *body = NULL;
	const gchar *gap;
	g_object_get(activity, "body", &body, NULL);
	if (body == NULL || !g_str_has_prefix(body, BOOKING_BODY_PREFIX)) return NULL;
	gap = strstr(body, "\n\n");
	return gap != NULL && gap[2] != '\0' ? g_strdup(gap + 2) : NULL;
}

static void booking_hook_string(JsonBuilder *builder, const gchar *member, const gchar *value)
{
	json_builder_set_member_name(builder, member);
	if (venture_string_is_empty(value)) json_builder_add_null_value(builder);
	else json_builder_add_string_value(builder, value);
}

static void booking_hook_time(JsonBuilder *builder, const gchar *member, GDateTime *when, GTimeZone *zone)
{
	g_autoptr(GDateTime) local = when != NULL ? g_date_time_to_timezone(when, zone) : NULL;
	g_autofree gchar *text = local != NULL ? g_date_time_format(local, "%Y-%m-%dT%H:%M:%S%:z") : NULL;
	booking_hook_string(builder, member, text);
}

JsonNode *venture_booking_service_hook_details(VentureBookingService *self, gint64 reservation_id, GError **error)
{
	g_autoptr(VentureEntity) reservation = NULL, page = NULL, activity = NULL, contact = NULL;
	g_autoptr(GDateTime) starts = NULL, ends = NULL;
	g_autoptr(GTimeZone) zone = NULL;
	g_autoptr(JsonBuilder) builder = NULL;
	g_autofree gchar *state = NULL, *zone_name = NULL, *title = NULL, *note = NULL;
	g_autofree gchar *name = NULL, *email = NULL, *phone = NULL;
	gint64 contact_id = 0;
	g_return_val_if_fail(VENTURE_IS_BOOKING_SERVICE(self), NULL);
	if (self->database == NULL)
		return refuse(error, VENTURE_ERROR_NOT_FOUND, "Booking not found"), NULL;
	reservation = venture_database_get(self->database, VENTURE_TYPE_BOOKING_RESERVATION, reservation_id, error);
	if (reservation == NULL)
	{
		if (error == NULL || *error == NULL) refuse(error, VENTURE_ERROR_NOT_FOUND, "Booking not found");
		return NULL;
	}
	g_object_get(reservation, "state", &state, "starts-at", &starts, "ends-at", &ends, NULL);
	/* A removed page, meeting or contact leaves its values null: the
	 * reservation alone still says when it was. A failed read is an error,
	 * so the caller retries rather than sending a letter with holes in it. */
	page = venture_database_get(self->database, VENTURE_TYPE_BOOKING_PAGE, booking_int(reservation, "page-id"), error);
	if (page == NULL && error != NULL && *error != NULL) return NULL;
	if (page != NULL && !venture_entity_is_deleted(page))
		g_object_get(page, "timezone", &zone_name, "title", &title, NULL);
	activity = venture_database_get(self->database, VENTURE_TYPE_ACTIVITY, booking_int(reservation, "activity-id"), error);
	if (activity == NULL && error != NULL && *error != NULL) return NULL;
	if (activity != NULL && !venture_entity_is_deleted(activity))
	{
		note = booking_hook_note(activity);
		g_object_get(activity, "contact-id", &contact_id, NULL);
		contact = contact_id > 0 ? venture_database_get(self->database, VENTURE_TYPE_CONTACT, contact_id, error) : NULL;
		if (contact == NULL && error != NULL && *error != NULL) return NULL;
		if (contact != NULL && !venture_entity_is_deleted(contact))
			g_object_get(contact, "name", &name, "email", &email, "phone", &phone, NULL);
	}
	zone = !venture_string_is_empty(zone_name) ? g_time_zone_new_identifier(zone_name) : NULL;
	if (zone == NULL)
	{
		/* An unknown zone is shown as UTC and named so, never mislabelled. */
		g_free(zone_name);
		zone_name = g_strdup("UTC");
		zone = g_time_zone_new_utc();
	}
	builder = json_builder_new();
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "reservation_id"); json_builder_add_int_value(builder, reservation_id);
	booking_hook_string(builder, "state", state);
	booking_hook_time(builder, "starts_at", starts, zone);
	booking_hook_time(builder, "ends_at", ends, zone);
	booking_hook_string(builder, "time_zone", zone_name);
	booking_hook_string(builder, "service", title);
	json_builder_set_member_name(builder, "customer");
	json_builder_begin_object(builder);
	booking_hook_string(builder, "name", name);
	booking_hook_string(builder, "email", email);
	booking_hook_string(builder, "phone", phone);
	json_builder_end_object(builder);
	booking_hook_string(builder, "note", note);
	json_builder_end_object(builder);
	return json_builder_get_root(builder);
}
