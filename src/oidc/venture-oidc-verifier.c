/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "venture-oidc-verifier-private.h"
/* venture.h brings JSON-GLib, which may not meet Jansson here: the fiber
 * wait needs only the database's name. */
typedef struct _VentureDatabase VentureDatabase;
#include "core/venture-fiber-private.h"
#include <oidc-glib.h>
#include <openssl/crypto.h>
#include <string.h>
static gboolean verify_deadline(gpointer data) { g_cancellable_cancel(data); return G_SOURCE_REMOVE; }
/*
 * The library worker owns JWT/HTTP data only; its answer comes back to the
 * context the wait runs, bounded by 5 s.
 *
 * Waited for the fiber's way (venture_fiber_wait_begin()): on a fiber it
 * yields while the keys are fetched and the token checked, so the server
 * goes on serving. Every request runs its whole pipeline on a fiber of its
 * own since VENTURE #98 step 4a, so that is sign-in's callback and a
 * provider bearer token checked as a request is authenticated alike. A
 * plain stack (a test) blocks on a private context that runs only this
 * verification, so no Venture database or automation callback ever runs
 * inside it (ticket #98). Never called with a transaction open.
 */
static OidcPrincipal *verify_bounded(GObject *verifier, const gchar *issuer, const gchar *token, GError **error)
{
	g_autoptr(GMainContext) waited_on = NULL;
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GCancellable) cancel = g_cancellable_new();
	g_autoptr(GSource) deadline = g_timeout_source_new(5000);
	VentureFiberWait *wait = venture_fiber_wait_begin(NULL);
	waited_on = g_main_context_ref_thread_default();
	g_source_set_callback(deadline, verify_deadline, cancel, NULL);
	g_source_set_static_name(deadline, "venture-oidc-verify-deadline");
	g_source_attach(deadline, waited_on);
	oidc_verifier_verify_async(OIDC_VERIFIER(verifier), issuer, token, cancel, venture_fiber_wait_ready, wait);
	result = venture_fiber_wait_end(wait);
	g_source_destroy(deadline);
	return oidc_verifier_verify_finish(OIDC_VERIFIER(verifier), result, error);
}
GObject *venture_oidc_verifier_new(const gchar *issuer, const gchar *client_id, const gchar *jwks_uri, GError **error)
{
	json_t *settings = json_pack("{s:[{s:s,s:s,s:s,s:i,s:i}]}", "issuers", "issuer", issuer,
		"audience", client_id, "jwks_uri", jwks_uri, "clock_skew", 30, "timeout", 10);
	g_autofree gchar *serialized = json_dumps(settings, JSON_COMPACT);
	OidcVerifier *verifier = oidc_verifier_new(serialized, NULL, error);
	json_decref(settings);
	return verifier != NULL ? G_OBJECT(verifier) : NULL;
}
gchar *venture_oidc_verifier_subject(GObject *verifier, const gchar *issuer, const gchar *client_id,
	const gchar *token, const gchar *nonce, GError **error)
{
	OidcPrincipal *principal = verify_bounded(verifier, issuer, token, error);
	json_t *claims, *aud, *azp_value;
	const gchar *received_nonce, *azp, *subject;
	gchar *result = NULL;
	gboolean valid;
	if (principal == NULL) return NULL;
	claims = oidc_principal_dup_claims(principal);
	received_nonce = json_string_value(json_object_get(claims, "nonce"));
	aud = json_object_get(claims, "aud"); azp_value = json_object_get(claims, "azp");
	azp = json_string_value(azp_value); subject = oidc_principal_get_subject(principal);
	valid = received_nonce != NULL && nonce != NULL && strlen(received_nonce) == strlen(nonce) &&
		CRYPTO_memcmp(received_nonce, nonce, strlen(nonce)) == 0 && subject != NULL && strlen(subject) <= 255;
	/* The resource-server verifier checks audience membership; an ID token
	 * additionally binds its authorized party when present or multi-audience. */
	if (azp_value != NULL || (json_is_array(aud) && json_array_size(aud) > 1))
		valid = valid && azp != NULL && g_strcmp0(azp, client_id) == 0;
	if (valid) result = g_strdup(subject);
	else g_set_error_literal(error, OIDC_ERROR, OIDC_ERROR_CLAIMS, "OIDC nonce or authorized party is invalid");
	json_decref(claims); oidc_principal_unref(principal);
	return result;
}
/* An access token: the library checks signature, issuer, audience and times;
 * this keeps the subject and when it was issued. No nonce: nothing was asked. */
gchar *venture_oidc_verifier_access_subject(GObject *verifier, const gchar *issuer, const gchar *token,
	gint64 *issued_at, GError **error)
{
	OidcPrincipal *principal = verify_bounded(verifier, issuer, token, error);
	json_t *claims;
	const gchar *subject;
	gchar *result = NULL;
	if (principal == NULL) return NULL;
	claims = oidc_principal_dup_claims(principal);
	subject = oidc_principal_get_subject(principal);
	if (subject != NULL && *subject && strlen(subject) <= 255 && json_is_integer(json_object_get(claims, "iat"))) {
		result = g_strdup(subject);
		if (issued_at) *issued_at = (gint64)json_integer_value(json_object_get(claims, "iat"));
	} else g_set_error_literal(error, OIDC_ERROR, OIDC_ERROR_CLAIMS, "access token subject or issue time is invalid");
	json_decref(claims); oidc_principal_unref(principal);
	return result;
}
