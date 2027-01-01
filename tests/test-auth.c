/*
 * test-auth.c - Authentication, sessions and role checks
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * These are the tests where a failure is a security hole rather than a bug,
 * so they check the properties that matter -- that a tampered session is
 * refused, that revocation takes effect immediately, that a failed login
 * cannot be used to enumerate accounts -- and not merely that the happy path
 * works.
 */

#include <venture.h>
#include "../src/forms/venture-forms-private.h"

#include <libsoup/soup.h>
#include <glib/gstdio.h>

#include <unistd.h>

#include "core/venture-fiber-private.h"
#include "db/venture-database-test-private.h"
#include "venture-test-util.h"
#include "venture-test-forge.h"
#include "venture-test-ready-database.h"

typedef struct
{
	VentureDatabase	*database;
	VentureConfig	*config;
	VentureContext	*context;
	VentureAuth	*auth;
} Fixture;

static void
fixture_set_up(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(GError) error = NULL;

	/* A fixed secret so a signature made in one call verifies in the
	 * next; without it every fixture would get a random one. */
	g_setenv("VENTURE_TEST_SESSION_SECRET", "test-secret-value", TRUE);

	fixture->config = venture_config_new();
	g_object_set(fixture->config, "security-session-secret-env",
	             "VENTURE_TEST_SESSION_SECRET", NULL);
	/* Keep the tests fast; the production default is deliberately slow. */
	g_object_set(fixture->config, "security-password-iterations",
	             (gint64)100000, NULL);

	fixture->database = venture_database_new("sqlite://:memory:", &error);
	g_assert_no_error(error);

	g_assert_true(venture_test_database_make_ready(fixture->database, &error));
	g_assert_no_error(error);

	fixture->context = venture_context_new(fixture->config, fixture->database);
	fixture->auth = venture_auth_new(fixture->context);
}

static void
fixture_tear_down(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_clear_object(&fixture->auth);
	g_clear_object(&fixture->context);
	g_clear_object(&fixture->database);
	g_clear_object(&fixture->config);
	g_unsetenv("VENTURE_TEST_SESSION_SECRET");
}

static VentureUser *
create_user(
	Fixture		*fixture,
	const gchar	*username,
	const gchar	*password,
	VentureUserRole	 role
){
	VentureUser *user;

	user = venture_user_new();
	g_object_set(user, "username", username, "role", role, "active", TRUE,
	             NULL);
	g_assert_true(venture_user_set_password(user, password, 100000, NULL));
	g_assert_true(venture_database_save(fixture->database,
	                                    VENTURE_ENTITY(user), NULL, NULL));

	return user;
}

/* --- Owner bootstrap ----------------------------------------------------- */

static void
test_auth_creates_owner_on_first_run(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *password = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureQuery) query = NULL;

	password = venture_auth_ensure_owner(fixture->auth, NULL, &error);

	g_assert_no_error(error);
	/* A generated password is returned exactly once, which is what makes
	 * a fresh install reachable without leaving a blank credential. */
	g_assert_nonnull(password);
	g_assert_cmpuint(strlen(password), >=, 16);

	query = venture_query_new(VENTURE_TYPE_USER);
	g_assert_cmpint(venture_database_count(fixture->database, query, NULL),
	                ==, 1);
}

static void
test_auth_does_not_recreate_owner(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *first = NULL;
	g_autofree gchar *second = NULL;

	first = venture_auth_ensure_owner(fixture->auth, NULL, NULL);
	second = venture_auth_ensure_owner(fixture->auth, NULL, NULL);

	g_assert_nonnull(first);
	/* A restart must not mint a second owner or reset the first. */
	g_assert_null(second);
}

/* --- Login --------------------------------------------------------------- */

static void
test_auth_login_succeeds(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureUser) user = NULL;
	g_autofree gchar *cookie = NULL;
	g_autoptr(GError) error = NULL;

	user = create_user(fixture, "zach", "correct horse battery",
	                   VENTURE_USER_ROLE_OWNER);

	g_assert_true(venture_auth_login(fixture->auth, "zach",
	                                 "correct horse battery", NULL, &cookie,
	                                 &error));
	g_assert_no_error(error);
	g_assert_nonnull(cookie);

	/* The cookie must be HttpOnly and SameSite: this session can move
	 * money figures, so script access and cross-site use are both wrong. */
	g_assert_nonnull(g_strstr_len(cookie, -1, "HttpOnly"));
	g_assert_nonnull(g_strstr_len(cookie, -1, "SameSite"));
}

static void
test_auth_login_failures_are_indistinguishable(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureUser) user = NULL;
	g_autofree gchar *cookie = NULL;
	g_autoptr(GError) wrong_password = NULL;
	g_autoptr(GError) unknown_user = NULL;
	g_autoptr(GError) inactive = NULL;

	user = create_user(fixture, "zach", "correct horse", VENTURE_USER_ROLE_OWNER);

	g_assert_false(venture_auth_login(fixture->auth, "zach", "wrong", NULL,
	                                  &cookie, &wrong_password));
	g_assert_false(venture_auth_login(fixture->auth, "nobody", "wrong", NULL,
	                                  &cookie, &unknown_user));

	g_object_set(user, "active", FALSE, NULL);
	g_assert_true(venture_database_save(fixture->database,
	                                    VENTURE_ENTITY(user), NULL, NULL));
	g_assert_false(venture_auth_login(fixture->auth, "zach", "correct horse",
	                                  NULL, &cookie, &inactive));

	/*
	 * All three must read identically. Distinguishing them would turn the
	 * login form into an account enumeration oracle.
	 */
	g_assert_cmpstr(wrong_password->message, ==, unknown_user->message);
	g_assert_cmpstr(wrong_password->message, ==, inactive->message);
	g_assert_error(wrong_password, VENTURE_ERROR, VENTURE_ERROR_UNAUTHENTICATED);
}

static void
test_auth_login_rejects_empty(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *cookie = NULL;
	g_autoptr(GError) error = NULL;

	g_assert_false(venture_auth_login(fixture->auth, "", "", NULL, &cookie,
	                                  &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_UNAUTHENTICATED);
}

static void
test_auth_login_rate_limits_an_address(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureUser) user = NULL;
	g_autoptr(VentureAuth) auth = NULL;
	guint i;

	user = create_user(fixture, "zach", "correct horse", VENTURE_USER_ROLE_OWNER);

	/* A tight budget, and an auth built after it so the limiter sees it.
	 * security.login_rate_limit existed in the configuration for a while
	 * with nothing consuming it; this pins that it now does something. */
	g_object_set(fixture->config, "security-login-rate-limit", (gint64)3, NULL);
	auth = venture_auth_new(fixture->context);

	for (i = 0; i < 3; i++)
	{
		g_autofree gchar *cookie = NULL;
		g_autoptr(GError) error = NULL;

		g_assert_false(venture_auth_login(auth, "zach", "wrong",
		                                  "203.0.113.9", &cookie, &error));
		g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_UNAUTHENTICATED);
	}

	/* The budget is spent, so even the right password is refused from this
	 * address: a password check that still runs is a guess that still
	 * counts. */
	{
		g_autofree gchar *cookie = NULL;
		g_autoptr(GError) error = NULL;

		g_assert_false(venture_auth_login(auth, "zach", "correct horse",
		                                  "203.0.113.9", &cookie, &error));
		g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_UNAUTHENTICATED);
		g_assert_nonnull(g_strstr_len(error->message, -1, "Too many"));
	}

	/* The limit is per address, not per account: somebody else guessing at
	 * the login form must not lock the operator out of their own books. */
	{
		g_autofree gchar *cookie = NULL;
		g_autoptr(GError) error = NULL;

		g_assert_true(venture_auth_login(auth, "zach", "correct horse",
		                                 "203.0.113.10", &cookie, &error));
		g_assert_no_error(error);
		g_assert_nonnull(cookie);
	}
}

/* --- Roles --------------------------------------------------------------- */

static void
test_auth_role_ordering(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	VentureAuthPrincipal principal;
	g_autoptr(GError) error = NULL;

	principal.authenticated = TRUE;
	principal.user_id = 1;
	principal.token_id = 0;
	principal.name = NULL;

	principal.role = VENTURE_USER_ROLE_VIEWER;
	g_assert_true(venture_auth_require(fixture->auth, &principal,
	                                   VENTURE_USER_ROLE_VIEWER, NULL));
	g_assert_false(venture_auth_require(fixture->auth, &principal,
	                                    VENTURE_USER_ROLE_EDITOR, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED);

	g_clear_error(&error);

	principal.role = VENTURE_USER_ROLE_EDITOR;
	g_assert_true(venture_auth_require(fixture->auth, &principal,
	                                   VENTURE_USER_ROLE_EDITOR, NULL));
	g_assert_false(venture_auth_require(fixture->auth, &principal,
	                                    VENTURE_USER_ROLE_ADMIN, NULL));

	principal.role = VENTURE_USER_ROLE_OWNER;
	g_assert_true(venture_auth_require(fixture->auth, &principal,
	                                   VENTURE_USER_ROLE_ADMIN, NULL));
}

static void
test_auth_unauthenticated_is_refused(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	VentureAuthPrincipal principal;
	g_autoptr(GError) error = NULL;

	principal.authenticated = FALSE;
	principal.user_id = 0;
	principal.token_id = 0;
	principal.role = VENTURE_USER_ROLE_OWNER;
	principal.name = NULL;

	/* An unauthenticated principal must be refused even if its role field
	 * says owner: the flag, not the role, is what authorises. */
	g_assert_false(venture_auth_require(fixture->auth, &principal,
	                                    VENTURE_USER_ROLE_VIEWER, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_UNAUTHENTICATED);
}

static void
test_auth_actor_distinguishes_token_traffic(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	VentureAuthPrincipal principal;
	VentureActor actor;

	principal.authenticated = TRUE;
	principal.user_id = 1;
	principal.token_id = 0;
	principal.role = VENTURE_USER_ROLE_OWNER;
	principal.name = (gchar *)"zach";

	venture_auth_to_actor(&principal, &actor);
	g_assert_cmpint(actor.kind, ==, VENTURE_ACTOR_KIND_USER);

	/* Machine traffic is recorded as such rather than attributed to a
	 * person who was not at the keyboard -- and as a token, not as a
	 * bulk import, which is a different question to ask the trail. */
	principal.token_id = 7;
	venture_auth_to_actor(&principal, &actor);
	g_assert_cmpint(actor.kind, ==, VENTURE_ACTOR_KIND_TOKEN);
}

/* --- Tokens -------------------------------------------------------------- */

static void
test_auth_token_stores_only_a_hash(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureApiToken) token = NULL;
	g_autofree gchar *secret = NULL;
	g_autoptr(JsonNode) public_node = NULL;

	token = venture_api_token_new();
	secret = venture_api_token_generate(token);

	public_node = venture_serializable_to_json(VENTURE_SERIALIZABLE(token),
	                                           FALSE);

	/* A leaked database must yield no usable tokens, and an API response
	 * must never carry the hash either. */
	g_assert_false(json_object_has_member(json_node_get_object(public_node),
	                                      "token_hash"));
	g_assert_null(g_strstr_len(
		venture_json_to_string(public_node, FALSE), -1, secret + 3));
}

/* --- Authentication disabled --------------------------------------------- */

static void
test_auth_disabled_grants_owner(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureAuth) open_auth = NULL;
	g_autoptr(VentureConfig) open_config = NULL;
	g_autoptr(VentureContext) open_context = NULL;
	g_autoptr(VentureAuthPrincipal) principal = NULL;

	open_config = venture_config_new();
	g_object_set(open_config, "security-require-auth", FALSE, NULL);
	open_context = venture_context_new(open_config, fixture->database);
	open_auth = venture_auth_new(open_context);

	g_assert_false(venture_auth_is_required(open_auth));

	/*
	 * With authentication off every request is the owner. That is only
	 * safe because configuration validation refuses this combination on a
	 * non-loopback address -- which test-config asserts.
	 */
	principal = venture_auth_authenticate(open_auth, NULL);
	g_assert_true(principal->authenticated);
	g_assert_cmpint(principal->role, ==, VENTURE_USER_ROLE_OWNER);
}

/* --- Password hashing ---------------------------------------------------- */
static void
test_auth_password_known_answers(Fixture *fixture, gconstpointer user_data)
{
	/* Published PBKDF2-HMAC-SHA256 vectors keep saved verifiers compatible
	 * when the implementation changes. Encoding errors must fail closed. */
	g_assert_true(venture_verify_password("password", "pbkdf2-sha256$1$73616c74$120fb6cffcf8b32c43e7225256c4f837a86548c92ccc35480805987cb70be17b"));
	g_assert_true(venture_verify_password("password", "pbkdf2-sha256$2$73616c74$ae4d0c95af6b46d32d0adff928f06dd02a303f8ef3c251dfd6e2d85a95474c43"));
	g_assert_true(venture_verify_password("password", "pbkdf2-sha256$4096$73616c74$c5e478d59288c841aa530db6845c4c8d962893a001ce4e11a4963873aa98134a"));
	g_assert_false(venture_verify_password("wrong", "pbkdf2-sha256$1$73616c74$120fb6cffcf8b32c43e7225256c4f837a86548c92ccc35480805987cb70be17b"));
	g_assert_false(venture_verify_password("password", "pbkdf2-sha256$1$73616c740$120fb6cffcf8b32c43e7225256c4f837a86548c92ccc35480805987cb70be17b"));
	g_assert_false(venture_verify_password("password", "pbkdf2-sha256$1junk$73616c74$120fb6cffcf8b32c43e7225256c4f837a86548c92ccc35480805987cb70be17b"));
}

static void
test_auth_password_hashes_are_salted(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *first = NULL;
	g_autofree gchar *second = NULL;

	first = venture_hash_password("same password", 100000, NULL);
	second = venture_hash_password("same password", 100000, NULL);

	/* Two hashes of one password must differ, or a stolen table would
	 * reveal which accounts share a password. */
	g_assert_cmpstr(first, !=, second);

	g_assert_true(venture_verify_password("same password", first));
	g_assert_true(venture_verify_password("same password", second));
	g_assert_false(venture_verify_password("other password", first));
}

static void
test_auth_password_iterations_are_floored(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *hash = NULL;

	/* A configuration copied from somewhere out of date must not silently
	 * weaken hashing. */
	hash = venture_hash_password("password", 10, NULL);

	g_assert_nonnull(hash);
	g_assert_nonnull(g_strstr_len(hash, -1, "pbkdf2-sha256$100000$"));
}

static void
test_auth_password_verify_rejects_malformed(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_assert_false(venture_verify_password("password", "not-a-hash"));
	g_assert_false(venture_verify_password("password", ""));
	g_assert_false(venture_verify_password("password", "bcrypt$1$aa$bb"));
	g_assert_false(venture_verify_password(NULL, NULL));
}

static void
test_auth_constant_time_compare(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_assert_true(venture_constant_time_equal("abc", "abc"));
	g_assert_false(venture_constant_time_equal("abc", "abd"));
	g_assert_false(venture_constant_time_equal("abc", "abcd"));
	g_assert_false(venture_constant_time_equal("abc", NULL));
	g_assert_true(venture_constant_time_equal(NULL, NULL));
}

/*
 * Password policy and the last-owner rule.
 *
 * These matter because both failure modes are silent and permanent: a
 * too-short password is only a problem once somebody guesses it, and
 * demoting the last owner leaves an install nobody can administer, fixable
 * only by editing the database by hand.
 */
static void
test_auth_password_policy_enforces_length(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureUser) user = NULL;
	g_autoptr(GError) error = NULL;
	guint minimum;

	user = venture_user_new();

	/* Active, because check_password refuses a deactivated account before
	 * it even looks at the hash. */
	g_object_set(user, "active", TRUE, NULL);

	minimum = venture_auth_get_password_min_length(fixture->auth);

	g_assert_cmpuint(minimum, >, 0);

	{
		g_autofree gchar *too_short = NULL;

		too_short = g_strnfill((gsize)(minimum - 1), 'a');

		g_assert_false(venture_auth_set_password(fixture->auth, user,
		                                         too_short, &error));
		g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);

		/* The message says the number, because "too short" without one
		 * is a guessing game. */
		g_assert_nonnull(g_strstr_len(error->message, -1, "at least"));
	}

	g_clear_error(&error);

	{
		g_autofree gchar *long_enough = NULL;

		long_enough = g_strnfill((gsize)minimum, 'a');

		g_assert_true(venture_auth_set_password(fixture->auth, user,
		                                        long_enough, &error));
		g_assert_no_error(error);
		g_assert_true(venture_user_check_password(user, long_enough));
	}
}

static void
test_auth_password_policy_counts_characters_not_bytes(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureUser) user = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GString) password = NULL;
	guint minimum;
	guint i;

	minimum = venture_auth_get_password_min_length(fixture->auth);
	user = venture_user_new();
	password = g_string_new(NULL);

	/*
	 * A passphrase of accented characters is as strong as its length in
	 * characters, not in bytes -- counting bytes would let a shorter
	 * password through simply for being non-ASCII.
	 */
	for (i = 0; i < (minimum - 1); i++)
		g_string_append(password, "\xc3\xa9");

	g_assert_false(venture_auth_set_password(fixture->auth, user,
	                                         password->str, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
}

static void
test_auth_password_change_replaces_the_old_one(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureUser) user = NULL;
	g_autoptr(GError) error = NULL;

	user = venture_user_new();
	g_object_set(user, "active", TRUE, NULL);

	g_assert_true(venture_auth_set_password(fixture->auth, user,
	                                        "the-first-password", &error));
	g_assert_true(venture_user_check_password(user, "the-first-password"));

	g_assert_true(venture_auth_set_password(fixture->auth, user,
	                                        "the-second-password", &error));

	/* The old one stops working, which is the entire point of changing
	 * it -- and is not automatic if a hash is ever appended rather than
	 * replaced. */
	g_assert_false(venture_user_check_password(user, "the-first-password"));
	g_assert_true(venture_user_check_password(user, "the-second-password"));
}


/*
 * Signing out has to end the session, not merely ask the browser to forget
 * it. The cookie is signed rather than stored, so anyone still holding a
 * copy -- a shared machine, a proxy log, a screenshot -- keeps the session
 * until it expires unless the server records a cut-off.
 */
static void
test_auth_logout_invalidates_existing_sessions(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureUser) user = NULL;
	g_autofree gchar *cookie = NULL;
	g_autoptr(GError) error = NULL;
	gint64 user_id;

	user = venture_user_new();
	g_object_set(user, "username", "operator", "active", TRUE,
	             "role", VENTURE_USER_ROLE_OWNER, NULL);
	g_assert_true(venture_auth_set_password(fixture->auth, user,
	                                        "a-long-enough-password", &error));
	g_assert_true(venture_database_save(fixture->database,
		VENTURE_ENTITY(user), NULL, &error));

	user_id = venture_entity_get_id(VENTURE_ENTITY(user));

	g_assert_true(venture_auth_login(fixture->auth, "operator",
	                                 "a-long-enough-password", NULL, &cookie,
	                                 &error));
	g_assert_nonnull(cookie);

	g_assert_true(venture_auth_end_sessions(fixture->auth, user_id, &error));
	g_assert_no_error(error);

	/* The cut-off is on the account, so it applies to every session that
	 * account has open rather than only the one that asked. */
	{
		g_autoptr(VentureEntity) reloaded = NULL;
		g_autoptr(GDateTime) invalidated = NULL;

		reloaded = venture_database_get(fixture->database, VENTURE_TYPE_USER,
		                                user_id, &error);
		g_assert_nonnull(reloaded);

		g_object_get(reloaded, "sessions-invalidated-at", &invalidated, NULL);
		g_assert_nonnull(invalidated);
	}
}

static void
test_auth_signing_back_in_immediately_works(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureUser) user = NULL;
	g_autofree gchar *first = NULL;
	g_autofree gchar *second = NULL;
	g_autoptr(GError) error = NULL;

	user = venture_user_new();
	g_object_set(user, "username", "operator", "active", TRUE,
	             "role", VENTURE_USER_ROLE_OWNER, NULL);
	g_assert_true(venture_auth_set_password(fixture->auth, user,
	                                        "a-long-enough-password", &error));
	g_assert_true(venture_database_save(fixture->database,
		VENTURE_ENTITY(user), NULL, &error));

	g_assert_true(venture_auth_login(fixture->auth, "operator",
	                                 "a-long-enough-password", NULL, &first,
	                                 &error));

	g_assert_true(venture_auth_end_sessions(fixture->auth,
		venture_entity_get_id(VENTURE_ENTITY(user)), &error));

	/*
	 * Signing out and straight back in happens within the same second,
	 * which is why the cut-off and the cookie's issue time are both kept
	 * to microseconds. At second resolution this login would produce a
	 * session the cut-off immediately rejects, and the UI would show a
	 * successful sign-in that does not work.
	 */
	g_assert_true(venture_auth_login(fixture->auth, "operator",
	                                 "a-long-enough-password", NULL, &second,
	                                 &error));
	g_assert_no_error(error);
	g_assert_nonnull(second);
	g_assert_cmpstr(first, !=, second);
}


/* ==========================================================================
 * Route protection
 * ==========================================================================
 *
 * These start a real server and make real requests, because the property
 * under test is not "the auth code works" -- that is covered above -- but
 * "every route remembered to call it". Each handler carries its own check,
 * so a new route protects nothing until somebody adds one, and a missing
 * check looks exactly like nothing at all.
 *
 * /reports, /reports/:name, /settings, /api/v1/schema, /api/v1/settings,
 * /api/v1/plugins, /api/v1/venture-types and /api/v1/automations all shipped
 * unauthenticated for exactly that reason.
 */

typedef struct
{
	VentureDatabase		*database;
	VentureConfig		*config;
	VentureContext		*context;
	VentureWebServer	*server;
	SoupSession		*session;
	guint16			 port;
	gchar			*state_dir;
} ServerFixture;

/* A plugin's web extension, registered by server_fixture_set_up() when a
 * test is added with auth_extension_marker; defined further down. */
static gboolean auth_probe_extension(VentureWebServer *server, gpointer user_data, GError **error);
static const gchar auth_extension_marker[] = "web-extension";

static void
server_fixture_set_up(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autoptr(GError) error = NULL;

	fixture->state_dir = g_dir_make_tmp("venture-routes-XXXXXX", NULL);

	/*
	 * Port 0: the kernel picks a free one and the fixture reads it back
	 * after the start. A port derived from the pid collided with other
	 * suites, other listeners and sockets in TIME_WAIT, and the fixture
	 * then failed to start for no reason of the test's.
	 */
	fixture->port = 0;

	fixture->config = venture_config_new();
	g_object_set(fixture->config,
	             "state-dir", fixture->state_dir,
	             "server-bind-address", "127.0.0.1",
	             "server-port", (gint64)fixture->port,
	             "security-require-auth", TRUE,
	             NULL);

	fixture->database = venture_database_new("sqlite://:memory:", &error);
	g_assert_no_error(error);

	g_assert_true(venture_test_database_make_ready(fixture->database, &error));
	g_assert_no_error(error);

	fixture->context = venture_context_new(fixture->config,
	                                       fixture->database);

	/* Plugins load before the server exists; a test that wants one's
	 * pages registers its extension here, at the same point. */
	if (user_data == (gconstpointer)auth_extension_marker)
		venture_context_add_web_extension(fixture->context,
		                                  auth_probe_extension, NULL, NULL);

	fixture->server = venture_web_server_new(fixture->context, &error);
	g_assert_no_error(error);

	g_assert_true(venture_web_server_start(fixture->server, &error));
	g_assert_no_error(error);

	fixture->port = venture_web_server_get_port(fixture->server);

	fixture->session = soup_session_new();
}

static void
server_fixture_tear_down(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	if (NULL != fixture->server)
		venture_web_server_stop(fixture->server);

	g_clear_object(&fixture->session);
	g_clear_object(&fixture->server);
	g_clear_object(&fixture->context);
	g_clear_object(&fixture->database);
	g_clear_object(&fixture->config);

	/*
	 * The whole tree, not g_rmdir(), which does nothing to a directory
	 * that is not empty. The CSV-import and attachment-upload tests
	 * write under <state_dir>/attachments/, so every green run of this
	 * binary used to leave two /tmp/venture-routes-* directories behind
	 * and say nothing about it.
	 */
	if (NULL != fixture->state_dir)
	{
		venture_test_remove_tree(fixture->state_dir);
		g_clear_pointer(&fixture->state_dir, g_free);
	}
}

typedef struct
{
	gboolean	 done;
	GBytes		*body;
	GError		*error;
} RequestResult;

static void
server_fixture_request_done(
	GObject		*source,
	GAsyncResult	*result,
	gpointer	 user_data
){
	RequestResult *outcome;

	outcome = user_data;
	outcome->body = soup_session_send_and_read_finish(SOUP_SESSION(source),
	                                                  result,
	                                                  &outcome->error);
	outcome->done = TRUE;
}

/*
 * Requests @path with no credentials at all and returns the status.
 *
 * Asynchronously, driving the main context by hand: the server runs on this
 * same context, so a blocking send would wait for a reply from a listener
 * that cannot run until the send returns.
 */
static guint
server_fixture_get_anonymous(
	ServerFixture	*fixture,
	const gchar	*path
){
	g_autoptr(SoupMessage) message = NULL;
	g_autofree gchar *url = NULL;
	RequestResult outcome = { FALSE, NULL, NULL };

	url = g_strdup_printf("http://127.0.0.1:%u%s", fixture->port, path);
	message = soup_message_new(SOUP_METHOD_GET, url);

	/* Redirects are not followed: a 302 to /login is the correct answer
	 * for a page, and following it would turn that into a 200. */
	soup_message_set_flags(message, SOUP_MESSAGE_NO_REDIRECT);

	soup_session_send_and_read_async(fixture->session, message,
	                                 G_PRIORITY_DEFAULT, NULL,
	                                 server_fixture_request_done, &outcome);

	while (!outcome.done)
		g_main_context_iteration(NULL, TRUE);

	if (NULL != outcome.error)
		g_error("%s: %s", path, outcome.error->message);

	g_clear_pointer(&outcome.body, g_bytes_unref);
	g_clear_error(&outcome.error);

	return soup_message_get_status(message);
}

/*
 * Requests @path with an optional Cookie header and an optional form POST
 * body, returning the status and optionally the body text.
 */
static guint
server_fixture_request(
	ServerFixture	 *fixture,
	const gchar	 *method,
	const gchar	 *path,
	const gchar	 *cookie,
	const gchar	 *form_body,
	gchar		**out_body,
	gchar		**out_set_cookie
){
	g_autoptr(SoupMessage) message = NULL;
	g_autofree gchar *url = NULL;
	RequestResult outcome = { FALSE, NULL, NULL };

	url = g_strdup_printf("http://127.0.0.1:%u%s", fixture->port, path);
	message = soup_message_new(method, url);
	soup_message_set_flags(message, SOUP_MESSAGE_NO_REDIRECT);

	if (NULL != cookie)
		soup_message_headers_append(
			soup_message_get_request_headers(message), "Cookie",
			cookie);

	if (NULL != form_body)
	{
		g_autoptr(GBytes) bytes = NULL;

		bytes = g_bytes_new(form_body, strlen(form_body));
		soup_message_set_request_body_from_bytes(message,
			"application/x-www-form-urlencoded", bytes);
	}

	soup_session_send_and_read_async(fixture->session, message,
	                                 G_PRIORITY_DEFAULT, NULL,
	                                 server_fixture_request_done, &outcome);

	while (!outcome.done)
		g_main_context_iteration(NULL, TRUE);

	if (NULL != outcome.error)
		g_error("%s %s: %s", method, path, outcome.error->message);

	if (NULL != out_body)
		*out_body = g_strndup(g_bytes_get_data(outcome.body, NULL),
		                      g_bytes_get_size(outcome.body));

	if (NULL != out_set_cookie)
		*out_set_cookie = g_strdup(soup_message_headers_get_one(
			soup_message_get_response_headers(message), "Set-Cookie"));

	g_clear_pointer(&outcome.body, g_bytes_unref);
	g_clear_error(&outcome.error);

	return soup_message_get_status(message);
}

/*
 * Like server_fixture_request(), but the body is raw bytes under an
 * explicit Content-Type -- which is what a multipart upload is.
 */
static guint
server_fixture_post_raw(
	ServerFixture	 *fixture,
	const gchar	 *path,
	const gchar	 *cookie,
	const gchar	 *content_type,
	GBytes		 *body,
	gchar		**out_body
){
	g_autoptr(SoupMessage) message = NULL;
	g_autofree gchar *url = NULL;
	RequestResult outcome = { FALSE, NULL, NULL };

	url = g_strdup_printf("http://127.0.0.1:%u%s", fixture->port, path);
	message = soup_message_new("POST", url);
	soup_message_set_flags(message, SOUP_MESSAGE_NO_REDIRECT);

	if (NULL != cookie)
		soup_message_headers_append(
			soup_message_get_request_headers(message), "Cookie",
			cookie);

	soup_message_set_request_body_from_bytes(message, content_type, body);

	soup_session_send_and_read_async(fixture->session, message,
	                                 G_PRIORITY_DEFAULT, NULL,
	                                 server_fixture_request_done, &outcome);

	while (!outcome.done)
		g_main_context_iteration(NULL, TRUE);

	if (NULL != outcome.error)
		g_error("POST %s: %s", path, outcome.error->message);

	if (NULL != out_body)
		*out_body = g_strndup(g_bytes_get_data(outcome.body, NULL),
		                      g_bytes_get_size(outcome.body));

	g_clear_pointer(&outcome.body, g_bytes_unref);
	g_clear_error(&outcome.error);

	return soup_message_get_status(message);
}

/*
 * Like server_fixture_request(), but the body goes out as JSON.
 *
 * The API decodes a body regardless of what the Content-Type says, but a
 * test that lies about it is a test that would keep passing if the route
 * started caring -- and a client that got this wrong is exactly the sort of
 * thing these tests are here to notice.
 */
static guint
server_fixture_json(
	ServerFixture	 *fixture,
	const gchar	 *method,
	const gchar	 *path,
	const gchar	 *cookie,
	const gchar	 *json,
	gchar		**out_body
){
	g_autoptr(SoupMessage) message = NULL;
	g_autofree gchar *url = NULL;
	RequestResult outcome = { FALSE, NULL, NULL };

	url = g_strdup_printf("http://127.0.0.1:%u%s", fixture->port, path);
	message = soup_message_new(method, url);
	soup_message_set_flags(message, SOUP_MESSAGE_NO_REDIRECT);

	if (NULL != cookie)
		soup_message_headers_append(
			soup_message_get_request_headers(message), "Cookie", cookie);

	if (NULL != json)
	{
		g_autoptr(GBytes) bytes = NULL;

		bytes = g_bytes_new(json, strlen(json));
		soup_message_set_request_body_from_bytes(message, "application/json",
		                                         bytes);
	}

	soup_session_send_and_read_async(fixture->session, message,
	                                 G_PRIORITY_DEFAULT, NULL,
	                                 server_fixture_request_done, &outcome);

	while (!outcome.done)
		g_main_context_iteration(NULL, TRUE);

	if (NULL != outcome.error)
		g_error("%s %s: %s", method, path, outcome.error->message);

	if (NULL != out_body)
		*out_body = g_strndup(g_bytes_get_data(outcome.body, NULL),
		                      g_bytes_get_size(outcome.body));

	g_clear_pointer(&outcome.body, g_bytes_unref);
	g_clear_error(&outcome.error);

	return soup_message_get_status(message);
}

/*
 * How many records of @type the API reports, as the caller.
 */
static gint64
server_fixture_count(
	ServerFixture	*fixture,
	const gchar	*type,
	const gchar	*cookie
){
	g_autofree gchar *body = NULL;
	g_autofree gchar *path = NULL;
	g_autoptr(JsonNode) node = NULL;

	path = g_strdup_printf("/api/v1/%s", type);

	g_assert_cmpuint(server_fixture_request(fixture, "GET", path, cookie,
	                                        NULL, &body, NULL),
	                 ==, SOUP_STATUS_OK);

	node = venture_json_parse(body, NULL);
	g_assert_nonnull(node);

	return json_object_get_int_member(json_node_get_object(node), "total");
}

/*
 * Creates an active account directly in the fixture's database, so a test
 * can sign in over HTTP as somebody specific.
 */
static void
server_fixture_create_user(
	ServerFixture	*fixture,
	const gchar	*username,
	const gchar	*password,
	VentureUserRole	 role,
	gint64		*out_id
){
	g_autoptr(VentureUser) user = NULL;

	user = venture_user_new();
	g_object_set(user, "username", username, "role", role, "active", TRUE,
	             NULL);
	g_assert_true(venture_user_set_password(user, password, 100000, NULL));
	g_assert_true(venture_database_save(fixture->database,
	                                    VENTURE_ENTITY(user), NULL, NULL));

	if (NULL != out_id)
		*out_id = venture_entity_get_id(VENTURE_ENTITY(user));
}

/* Existing global-role tests operate inside the default organization. */
static void
server_fixture_create_member(ServerFixture *fixture, const gchar *username,
	const gchar *password, VentureUserRole role, gint64 *out_id)
{
	g_autoptr(VentureEntity) member = NULL;
	gint64 id;
	server_fixture_create_user(fixture, username, password, role, &id);
	member = g_object_new(VENTURE_TYPE_ORGANIZATION_MEMBERSHIP,
		"user-id", id, "organization-id", venture_context_get_default_organization_id(fixture->context),
		"role", VENTURE_ORGANIZATION_ROLE_FINANCE, "active", TRUE, NULL);
	g_assert_true(venture_database_save(fixture->database, member, NULL, NULL));
	if (NULL != out_id)
		*out_id = id;
}

static void
server_fixture_set_organization_role(ServerFixture *fixture, gint64 user_id,
	VentureOrganizationRole role)
{
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_ORGANIZATION_MEMBERSHIP);
	g_autoptr(GPtrArray) members = NULL;
	VentureEntity *member;

	g_assert_true(venture_query_add_filter_int(query, "user-id",
		VENTURE_FILTER_OP_EQ, user_id, NULL));
	members = venture_database_find(fixture->database, query, NULL);
	g_assert_nonnull(members);
	g_assert_cmpuint(members->len, ==, 1);
	member = g_ptr_array_index(members, 0);
	g_object_set(member, "role", role, NULL);
	g_assert_true(venture_database_save(fixture->database, member, NULL, NULL));
}

/*
 * Signs in over HTTP and returns the session cookie, name=value only.
 */
static gchar *
server_fixture_login(
	ServerFixture	*fixture,
	const gchar	*username,
	const gchar	*password
){
	g_autofree gchar *body = NULL;
	g_autofree gchar *set_cookie = NULL;
	gchar *semicolon;
	guint status;

	body = g_strdup_printf("username=%s&password=%s", username, password);
	status = server_fixture_request(fixture, "POST", "/login", NULL, body,
	                                NULL, &set_cookie);

	g_assert_cmpuint(status, ==, SOUP_STATUS_FOUND);
	g_assert_nonnull(set_cookie);

	semicolon = strchr(set_cookie, ';');

	if (NULL != semicolon)
		*semicolon = '\0';

	return g_steal_pointer(&set_cookie);
}

static void
test_auth_pages_refuse_anonymous_requests(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	const VentureWebNavLink *links;
	gsize i;

	/* Every page in the sidebar, so a page added later is covered by
	 * having been added to the navigation. */
	links = venture_web_navigation();

	for (i = 0; NULL != links[i].path; i++)
	{
		guint status;

		status = server_fixture_get_anonymous(fixture, links[i].path);

		g_assert_cmpuint(status, ==, SOUP_STATUS_FOUND);
	}

	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/deals"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/deals/1/move", NULL, "stage_id=1", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/deals/1/move", NULL, "stage_id=1", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);

	/* And a report, which renders real figures. */
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/reports/pnl"),
	                 ==, SOUP_STATUS_FOUND);

	/* The ticket board, which is a page like any other. */
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/tickets"),
	                 ==, SOUP_STATUS_FOUND);

	/*
	 * The account and user-management pages, which are reached by POST as
	 * well. An anonymous POST that fell through to the handler would be a
	 * way to reset somebody's password without signing in.
	 */
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/account"),
	                 ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/account-authority"), ==, 401);
	/* The replay feed is its own route, not GET /api/v1/business_event.
	 * An anonymous read must stop before it can name any outcome. */
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/business-events"), ==, 401);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/forms/1/definition"), ==, 401);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/account-identity/1"),
	                 ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/hosted/signups", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/hosted/owner?issuer=https://id.example.test&subject=nobody"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/hosted/billing/subscriptions", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/hosted/billing/1"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/hosted/billing"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/hosted/billing/switch-preview", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/hosted/billing/switch", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/hosted/billing/change-card", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/organizations/1/invitations"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/organizations/1/hosted-areas"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/organizations/1/members?q=ox"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/organizations/1/invitations", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/organizations/1/invitations/1/resend", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/organizations/1/invitations/1/revoke", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/organizations/1/stripe/connect"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/organizations/1/stripe/connect", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/hosted/schedule-tokens/1/rotate", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/hosted/schedule-tokens/1/revoke", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/hosted/bookings/1/move", NULL, "{\"organization_id\":1,\"starts_at\":\"2030-01-01T09:00:00Z\"}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/hosted/bookings/1/cancel", NULL, "{\"organization_id\":1}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/hosted/departure/1"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/hosted/departure/1/close", NULL, NULL, NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/marketing_consent/current"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/mail_accounts/1/connector", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/users"),
	                 ==, SOUP_STATUS_FOUND);

	/* Profile pictures: a face is shown only to people who may see the
	 * name, so never to nobody; and nobody changes one. */
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/avatar/1/32"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "PUT", "/api/v1/account/avatar", NULL, "x", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "DELETE", "/api/v1/account/avatar", NULL, NULL, NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "PUT", "/api/v1/users/1/avatar", NULL, "x", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "DELETE", "/api/v1/users/1/avatar", NULL, NULL, NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/account/avatar", NULL, "x", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/account/avatar/remove", NULL, "", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/users/1/avatar", NULL, "x", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/users/1/avatar/remove", NULL, "", NULL, NULL), ==, SOUP_STATUS_FOUND);

	/* Global search reaches every record type at once, which makes it the
	 * single worst page to leave unauthenticated. */
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/search"),
	                 ==, SOUP_STATUS_FOUND);

	/* The workdesk: an inbox is one person's business; saved views say
	 * what somebody watches; the sprints and the runs are the plan and
	 * the spend. */
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/worklist"),
	                 ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/accounting"),
	                 ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/purchasing"),
	                 ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/sales-orders"),
	                 ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/settings/fields"),
	                 ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/settings/backups"),
	                 ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/budgets"),
	                 ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/equity"),
	                 ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/group"),
	                 ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/payables"),
	                 ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/close"),
	                 ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/capture"),
	                 ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/inbox"),
	                 ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/views"),
	                 ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/views/1"),
	                 ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/sprints"),
	                 ==, SOUP_STATUS_FOUND);
	/* The planner's calendar draws every dated record of every module
	 * at once: who meets whom, what is due, what money moves. */
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/calendar"),
	                 ==, SOUP_STATUS_FOUND);
	/* The roadmap is every goal, milestone and epic with its progress. */
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/roadmap"),
	                 ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/runs"),
	                 ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/inbox/read",
		NULL, "id=0", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/watch",
		NULL, "type=ticket&id=1", NULL, NULL), ==, SOUP_STATUS_FOUND);
	/* A record's discussion: what was said about it, and the doors that
	 * add to it. Signed out, every one is the way to sign in. */
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/comments",
		NULL, "subject_type=company&subject_id=1&body=x", NULL, NULL),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/comments/1"),
	                 ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/comments/1/edit",
		NULL, "body=x", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/comments/1/delete",
		NULL, "", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/look",
		NULL, "look=classic", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/views",
		NULL, "name=x&entity_type=ticket", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/views/1/delete",
		NULL, "", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/tickets/1/macro", NULL, "macro_id=1", NULL, NULL),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/tickets/1/worklog", NULL, "hours=1", NULL, NULL),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/tickets/1/assign-me", NULL, "", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/tickets/1/assign", NULL, "assignee=anyone", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/incidents/1/ticket", NULL, "", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/e/ticket/bulk",
		NULL, "ids=1&field=status&value=done", NULL, NULL),
		==, SOUP_STATUS_FOUND);

	/* Webhooks name the host this install's data is posted to, and the
	 * assistant's three judgements read a ticket's whole thread. */
	/* Federation has its own peer authentication; local controls still need
	 * local sessions and cannot be reached with a peer signature. */
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/federation"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/federation/replicas/1"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/federation/pull", NULL, "", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/federation/replicas/1/edit", NULL, "", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/federation/replicas/1/sync", NULL, "", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/federation/replicas/1/resolve", NULL, "", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/federation", NULL, "", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/invoices/1/send", NULL, "", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/mail/send", NULL, "", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/mail/test", NULL, "", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/mail/deliver", NULL, "", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/report_pack/1/deliver", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	/* Second-factor pages need a session like any other account page. The
	 * two /login/mfa routes are the one exception by construction: they run
	 * between password and session, so they send an unauthenticated caller
	 * back to /login rather than serving a challenge for nobody. */
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/account/mfa"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/account/mfa/enrol"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/account/mfa/enrol", NULL, "", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/account/mfa/confirm", NULL, "", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/account/mfa/disable", NULL, "", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/account/mfa/recovery", NULL, "", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/login/mfa"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/login/mfa", NULL, "", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/mail_messages/1/retry", NULL, "", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/mail/sync", NULL, "", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/mail_unmatched_senders/1/create_contact", NULL, "", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/mail_unmatched_senders/1/dismiss", NULL, "", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/mail_accounts/1/sync", NULL, "", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/mail_unmatched_senders/1/create_contact", NULL, "", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/mail_unmatched_senders/1/dismiss", NULL, "", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/mail_accounts/1/sync", NULL, "", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/calendar/sync", NULL, "", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	/* The reminder sweep writes the inbox: an editor's, never anonymous. */
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/calendar/reminders", NULL, "", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/invoices/1/send", NULL, "", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);

	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/webhooks"),
	                 ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/webhooks/1/test", NULL, "", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/webhooks/1/secret", NULL, "", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/webhooks/1/token", NULL, "token=x", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/tickets/1/triage", NULL, "priority=high", NULL, NULL),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/tickets/1/satisfaction", NULL, "satisfaction=good", NULL, NULL),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture,
		"/tickets/1/assist?what=triage"), ==, SOUP_STATUS_UNAUTHORIZED);

	g_assert_cmpuint(server_fixture_get_anonymous(fixture,
		"/organizations/1/settings/stripe"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/organizations/1/settings/stripe", NULL, "operation=disconnect", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/account/support"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/account/support", NULL, "", NULL, NULL), ==, SOUP_STATUS_FOUND);
	/* Invitation ceremony is public only in explicitly hosted mode. */
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/account/invitation"), ==, SOUP_STATUS_NOT_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/account/invitation", NULL, "", NULL, NULL), ==, SOUP_STATUS_NOT_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/account/oidc"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/account/oidc", NULL, "", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/account/oidc/link", NULL, "", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/organizations/1/settings/oidc"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/organizations/1/settings/ai"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/organizations/1/settings/ai", NULL, "operation=disable", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/settings/ai/platform"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/settings/ai/platform", NULL, "", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/organizations/1/settings/oidc", NULL, "", NULL, NULL), ==, SOUP_STATUS_FOUND);
	/* Public callbacks carry their own state and browser proof; an empty
	 * callback must fail authentication without redirecting into a session. */
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/auth/oidc/callback"), ==, SOUP_STATUS_UNAUTHORIZED);

	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/organizations/1/settings/mail"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/organizations/1/settings/attribution"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/organizations/1/settings/attribution", NULL, "operation=disconnect", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/organizations/1/settings/mail", NULL, "operation=test", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/bankfeed/1/settings"), ==, SOUP_STATUS_FOUND);
#ifdef VENTURE_HAVE_SQLITE
	/* Market data feeds: pages redirect and the API refuses before the
	 * module is even consulted. */
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/feeds"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/feeds/1/credentials"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/feeds/1/credentials", NULL, "operation=configure", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/feeds/1/sync", NULL, "", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/feeds"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/feeds/due"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/feeds/1/runs"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/feeds/1/sync", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/feeds/1/push", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/feeds/1/upkeep"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/feeds/1/upkeep", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
#endif
	/* Market data: the records through the generic routes, and the
	 * oracle and promotion, which are not records. */
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/e/venue"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/e/instrument"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/e/watchlist"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/e/watchlist_entry"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/e/alert_rule"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/e/alert_hit"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/alert_rule"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/alert_hit"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/venue"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/instrument"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/market/quote?product_id=1"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/market/promote", NULL,
		"{\"data_source_id\":1,\"kind\":\"instrument\",\"key\":\"1\"}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	/* The Trading pages and their twins. */
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/market/browse"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/market/deals"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/market/venues"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/market/watchlists"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/market/watchlists/1"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/market/alerts"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/market/i/1/2770"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/market/alerts/1/evaluate", NULL, "", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/market/i/1/2770", NULL, "action=promote", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/market/i/1/a/key/with/slashes", NULL, "action=watch", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/market/watchlists/add", NULL, "data_source_id=1&key=2770&list=x", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/market/watchlists/remove", NULL, "entry_id=1", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/market/watchlists/add", NULL, "{\"data_source_id\":1,\"key\":\"2770\",\"list\":\"x\"}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/market/watchlists/remove", NULL, "{\"entry_id\":1}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/market/browse"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/market/deals"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/market/venues"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/market/watchlists"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/market/watchlists/1"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/market/alerts"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/market/i/1/2770"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/market/history/1/2770"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/market/alerts/1/evaluate", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	/* The account operations pages and their twins. */
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/accounts"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/accounts/inventory"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/accounts/pnl"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/accounts/1/Drgold-Thorium"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/accounts/1/a/key/with/slashes"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/accounts"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/accounts/inventory"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/accounts/pnl"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/accounts/1/Drgold-Thorium"), ==, SOUP_STATUS_UNAUTHORIZED);
	/* The arbitrage scan, recording, export and the calculators. */
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/arbitrage"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/arbitrage/calc"), ==, SOUP_STATUS_FOUND);
	/* Crafting and the flip planner, with theirs. */
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/arbitrage/crafting"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/arbitrage/plan"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/arbitrage/plan/export?format=csv"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/arbitrage/plan/add", NULL, "key=x", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/arbitrage/plan/remove", NULL, "trade_id=1", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/arbitrage/recipe-lists"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/arbitrage/recipe-lists/1"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/arbitrage/recipe-lists/add", NULL, "recipe_id=1&list=x", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/arbitrage/recipe-lists/remove", NULL, "entry_id=1", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/arbitrage/recipe-lists"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/arbitrage/recipe-lists/1"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/arbitrage/recipe-lists/add", NULL, "{\"recipe_id\":1,\"list\":\"x\"}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/arbitrage/recipe-lists/remove", NULL, "{\"entry_id\":1}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/arbitrage/crafting"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/arbitrage/plan"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/arbitrage/plan/export?format=csv"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/arbitrage/plan/remove", NULL, "{\"trade_id\":1}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/arbitrage/export?format=csv"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/arbitrage/record", NULL, "key=x", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/arbitrage/scan"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/arbitrage/calc?calc=surebet"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/arbitrage/export?format=csv"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/arbitrage/registries"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/arbitrage/record", NULL, "{\"key\":\"x\"}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/e/arbitrage_strategy"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/arbitrage_strategy"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/connectors/mail_account/1/settings"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/connectors/calendar_account/1/settings"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/connectors/mail_account/1/settings", NULL, "operation=test", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/connectors/calendar_account/1/settings", NULL, "operation=test", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/bankfeed/1/settings", NULL, "operation=test", NULL, NULL), ==, SOUP_STATUS_FOUND);

	/* Payment actions authenticate before exposing module configuration. */
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/invoices/1/checkout", NULL, "", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/invoices/1/checkout", NULL, "", NULL, NULL),
		==, SOUP_STATUS_FOUND);

	/* Two fragments, which 401 like the chat ones. */
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/inbox/count"),
	                 ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/runs/table"),
	                 ==, SOUP_STATUS_UNAUTHORIZED);

	/* Mail previews: the page and its test send redirect, the API 401s. */
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/mail/preview/invoice/1"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/mail/preview/message/1"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/mail/preview/invoice/1/test", NULL, "token=x", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/mail/preview/invoice/1"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/mail/preview/message/1"), ==, SOUP_STATUS_UNAUTHORIZED);

	/* The email builder and image upload redirect; a hosted image is
	 * public by design (mail apps send no cookie), so an unknown one is
	 * simply not found. */
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/email-design"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/email-design/1"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/email-design/1/blocks", NULL, "op=add&type=divider", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/email-design/1/brief", NULL, "brief=x", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/email-design/1/edit", NULL, "instruction=x", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/email-design/1/undo", NULL, "", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/email-design/new", NULL, "name=x", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/email-design/images", NULL, "x=y", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/email-design/logo-ask/dismiss", NULL, "organization_id=1", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/i/1/ghjkmnpqrstvwxyzghjkmnpqrstvwxyz.png"), ==, SOUP_STATUS_NOT_FOUND);

	/*
	 * An unknown path redirects rather than 404s while anonymous: whether
	 * a page exists is not information for people without a session, and
	 * a 404/302 split would let one map the route table from outside.
	 */
	g_assert_cmpuint(server_fixture_get_anonymous(fixture,
	                                              "/no-such-page-anywhere"),
	                 ==, SOUP_STATUS_FOUND);
}

/* The late-fee pages and their action routes carry their own guard: a
 * stranger is sent to sign in, and the API answers 401. A fee page with no
 * guard would show every overdue customer and what they are charged. */
static void
test_auth_late_fee_routes_are_guarded(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	static const gchar *const pages[] = { "/late-fees", "/late-fees/queue", "/invoices/1/late-fees" };
	static const gchar *const posts[] = { "/late-fees/decide", "/late-fees/1/waive", "/late-fees/pause" };
	static const gchar *const api[] = { "/api/v1/late_fee", "/api/v1/late_fee_schedule", "/api/v1/late_fee_setting" };
	guint i;

	(void)user_data;
	for (i = 0; i < G_N_ELEMENTS(pages); i++)
		g_assert_cmpuint(server_fixture_get_anonymous(fixture, pages[i]), ==, SOUP_STATUS_FOUND);
	for (i = 0; i < G_N_ELEMENTS(posts); i++)
		g_assert_cmpuint(server_fixture_request(fixture, "POST", posts[i], NULL, "ids=1", NULL, NULL), ==, SOUP_STATUS_FOUND);
	for (i = 0; i < G_N_ELEMENTS(api); i++)
		g_assert_cmpuint(server_fixture_get_anonymous(fixture, api[i]), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/late_fee/1/actions/waive", NULL,
		"{\"reason\":\"x\"}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/invoice/1/actions/late_fee_preview", NULL,
		"{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
}

static void
test_auth_api_refuses_anonymous_requests(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	static const gchar *const endpoints[] = {
		"/api/v1/schema",
		"/api/v1/schema/sale",
		"/api/v1/sale",
		"/api/v1/reports",
		"/api/v1/reports/pnl",
		"/api/v1/headline",
		"/api/v1/settings",
		"/api/v1/plugins",
		"/api/v1/venture-types",
		"/api/v1/automations",
		"/api/v1/confirmations",
		/* The forge surfaces. A forge row names the host this
		 * install's token is sent to; a rule decides what runs
		 * unattended; a run says what it did and what it cost. */
		"/api/v1/forge",
		"/api/v1/forge_repo",
		"/api/v1/forge_rule",
		"/api/v1/forge_run",
		"/api/v1/ticket_link",
		"/api/v1/ticket_relation",
		"/api/v1/record_link",
		"/api/v1/links/sale/1",
		"/api/v1/modules",
		"/e/forge/export",
		/* The CSV export carries the same rows as the table did. */
		"/e/sale/export",
		/* The chat fragments: transcripts of what the operator asked
		 * about their own finances. */
		"/ui/chat/threads",
		"/ui/chat/thread/1",
		"/ui/chat/thread/1/export",
		"/ui/chat/complete",
		"/ui/models?provider=claude",
		"/ui/chat/stream/whatever",
		"/harness/1/stream",
		/*
		 * The knowledge bases. Search returns passages of whatever the
		 * operator has filed -- contracts, policies, drafts -- and the
		 * export hands over the whole corpus in one request, which
		 * makes it the single most valuable unauthenticated route
		 * this server could accidentally offer.
		 */
		"/api/v1/knowledge_base",
		"/api/v1/kb_article",
		"/api/v1/kb_chunk",
		"/api/v1/kb_link",
		"/api/v1/kb/search?q=anything",
		"/api/v1/kb/1/export",
		/* Dashboards: a page somebody built is a summary of what they
		 * watch, and the widget catalogue says what this install can
		 * show. */
		"/api/v1/factory",
		"/api/v1/dashboards",
		"/api/v1/dashboards/factory",
		"/api/v1/dashboards/factory/export",
		"/api/v1/widget-kinds",
		"/api/v1/dashboard-templates",
		"/api/v1/dashboard",
		"/api/v1/dashboard_widget",
		"/dashboards/factory/widgets/1",
		/* The workdesk: an inbox, who watches what, a record's whole
		 * history, the plan, the spend, and the palette that lists
		 * every page and record type this install has. */
		"/api/v1/inbox",
		"/api/v1/activities",
		"/api/v1/activities.ics",
		"/api/v1/watching/ticket/1",
		"/api/v1/activity/ticket/1",
		/* A record's discussion, one comment of it, and who the @ menu
		 * would offer -- each a piece of the record. */
		"/api/v1/comments?subject_type=company&subject_id=1",
		"/api/v1/comments/1",
		"/api/v1/comments/mentions?subject_type=company&subject_id=1&q=a",
		"/api/v1/comment",
		"/api/v1/tickets/1/sla",
		"/api/v1/sprints",
		"/api/v1/sprints/1",
		/* The calendar and its feed: the same answer as the page. */
		"/api/v1/calendar",
		"/calendar.ics",
		"/calendar.org",
		"/api/v1/roadmap",
		"/api/v1/event",
		"/api/v1/event_agenda_item",
		"/api/v1/event_attendee",
		"/api/v1/runs",
		"/api/v1/budgets",
		"/api/v1/palette?q=a",
		"/api/v1/notification",
		"/api/v1/watch",
		"/api/v1/saved_view",
		"/api/v1/sla_policy",
		"/api/v1/macro",
		"/api/v1/worklog",
		"/api/v1/sprint",
		"/api/v1/agent_budget",
		"/api/v1/webhooks",
		"/api/v1/webhook",
		"/api/v1/webhook_delivery",
		"/api/v1/routing_rule",
		"/api/v1/currency",
		"/api/v1/tickets/1/summary",
		"/api/v1/dunning_policy",
		"/api/v1/dunning_event",
		"/api/v1/reports/collections",
		"/api/v1/duplicate_candidate",
		NULL
	};
	gsize i;

	for (i = 0; NULL != endpoints[i]; i++)
	{
		guint status;

		status = server_fixture_get_anonymous(fixture, endpoints[i]);

		g_assert_cmpuint(status, ==, SOUP_STATUS_UNAUTHORIZED);
	}

	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/reconciliation/suggest", NULL, "", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/reconciliation/auto", NULL, "{}", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/vendor_bill/1/approve",
		NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/supplier_portal/invite",
		NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/customer_portal/invite",
		NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	/* A customer's own plan change is guarded by the portal token, not a
	 * session: without a valid one the subscription does not exist. */
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/portal/0000000000000000000000000000000000000000000000000000000000000000/subscriptions/1",
		NULL, "action=cancel", NULL, NULL), ==, SOUP_STATUS_NOT_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/vendor_bill/1/pay",
		NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/bills/1/approve",
		NULL, "", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/bills/1/pay",
		NULL, "", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/payables/pay",
		NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/accounting/home"),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/close/open",
		NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/tax-filings/prepare",
		NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/contractor-tax/prepare",
		NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	/* The owner's preview-then-prepare pages are a session's. */
	g_assert_cmpuint(server_fixture_get_anonymous(fixture,
		"/tax-filings/preview?kind=tax_filing"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/tax-filings/prepare",
		NULL, "kind=tax_filing", NULL, NULL), ==, SOUP_STATUS_FOUND);
	/* The emailed Pay now link and its form are public by design (the
	 * customer has no session), so an unknown token is simply not found
	 * and never reaches Stripe. */
	g_assert_cmpuint(server_fixture_get_anonymous(fixture,
		"/pay/0000000000000000000000000000000000000000000000000000000000000000/checkout"),
		==, SOUP_STATUS_NOT_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/pay/0000000000000000000000000000000000000000000000000000000000000000",
		NULL, "", NULL, NULL), ==, SOUP_STATUS_NOT_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/capture",
		NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/bankfeed/1/sync",
		NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/commerce/import",
		NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	/* Every banking action must authenticate before loading statement evidence. */
	{
		static const gchar *const banking[] = {
			"/api/v1/bank_transactions/1/match",
			"/api/v1/bank_statements/1/reconcile",
			"/api/v1/bank_accounts/1/import",
			"/api/v1/bank_rules/1/preview",
			"/banking/1/action"
		};
		static const gchar *const cutover[] = {
			"/api/v1/accounting_cutovers/preview",
			"/cutover/preview",
			"/api/v1/accounting_cutovers/1/import",
			"/api/v1/accounting_cutovers/1/rollback_preflight",
			"/cutover/1/action",
			"/api/v1/accounting_cutovers/csv",
			"/cutover/csv"
		};
		static const gchar *const cutover_templates[] = {
			"/api/v1/accounting_cutovers/template/open_ar",
			"/cutover/template/open_ar"
		};
		static const gchar *const setup[] = {
			"/api/v1/accounting_setups/preview",
			"/setup/preview",
			"/api/v1/accounting_setups/1/complete",
			"/setup/1/action"
		};
		static const gchar *const crm_import[] = {
			"/api/v1/crm_imports/preview",
			"/api/v1/crm_imports/1/import",
			"/api/v1/crm_imports/1/activate",
			"/api/v1/crm_imports/1/rollback"
		};
		static const gchar *const books_import[] = {
			"/api/v1/books_imports/preview",
			"/api/v1/books_imports/1/import",
			"/api/v1/books_imports/1/reconcile",
			"/api/v1/books_imports/1/activate",
			"/api/v1/books_imports/1/rollback"
		};
		for (i = 0; i < G_N_ELEMENTS(banking); i++)
			g_assert_cmpuint(server_fixture_request(fixture, "POST", banking[i],
				NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
		for (i = 0; i < G_N_ELEMENTS(cutover); i++)
			g_assert_cmpuint(server_fixture_request(fixture, "POST", cutover[i],
				NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
		/* A template names no business data, but it is the migration's
		 * surface and is guarded like the rest of it. */
		for (i = 0; i < G_N_ELEMENTS(cutover_templates); i++)
			g_assert_cmpuint(server_fixture_request(fixture, "GET", cutover_templates[i],
				NULL, NULL, NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
		for (i = 0; i < G_N_ELEMENTS(setup); i++)
			g_assert_cmpuint(server_fixture_request(fixture, "POST", setup[i],
				NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
		g_assert_cmpuint(server_fixture_request(fixture, "GET", "/api/v1/crm_imports/attachments/1",
			NULL, NULL, NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
		for (i = 0; i < G_N_ELEMENTS(crm_import); i++)
			g_assert_cmpuint(server_fixture_request(fixture, "POST", crm_import[i],
				NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
		for (i = 0; i < G_N_ELEMENTS(books_import); i++)
			g_assert_cmpuint(server_fixture_request(fixture, "POST", books_import[i],
				NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	}

	/* The chat POSTs, which write records. */
	/* Accounting operations must authenticate before parsing a document or
	 * resolving a record, even when their module is disabled. */
	{
		static const gchar *const posts[] = {
			"/api/v1/print/payment/1", "/api/v1/print/invoice/1", "/api/v1/printers/test/test", "/print/payment/1", "/print/invoice/1",
			"/backup/export", "/api/v1/accounting_backups/export",
			"/invoices/compose", "/quotes/compose", "/api/v1/invoices/compose", "/api/v1/quotes/compose",
			"/settings/fields", "/api/v1/supplier_portal/invite",
			"/api/v1/customer_portal/invite", "/bankfeed/1/sync",
			"/equity/post", "/api/v1/equity/post", "/payables/pay", "/api/v1/payables/pay",
			"/claims/1/submit", "/api/v1/expense_claim/1/submit", "/api/v1/payroll/import",
			"/payroll/1/post", "/api/v1/payroll_run/1/post", "/purchase_order/1/approve",
			"/api/v1/purchase_order/1/approve", "/sales_order/1/confirm", "/api/v1/sales_order/1/confirm",
			"/api/v1/close/1/complete", "/api/v1/tax-filings/1/export", "/api/v1/contractor-tax/1/export",
			"/api/v1/capture/1/convert", "/settings/backups",
			"/api/v1/invoice/1/actions/payment_link", "/api/v1/stripe_payment_link/1/actions/revoke",
			"/api/v1/stripe_event/1/actions/retry", "/billing/subscriptions/start", "/bills/compose",
			"/tax-rates/new", "/plans/new", "/plans/1/prices", "/plans/1/discounts", "/plans/1/prices/1/move",
			"/quotes/1/start-subscription", "/api/v1/quotes/1/start-subscription",
			"/api/v1/usage_records", "/api/v1/usage_record"
		};
		static const gchar *const pages[] = { "/billing/subscriptions/new", "/invoices/compose?repeat=1",
			"/invoices/1/pdf", "/payments/1/receipt",
			"/bills/compose", "/bills/compose?repeat=1", "/tax-rates/new", "/plans/new" };
		static const gchar *const gets[] = {
			"/api/v1/printers", "/api/v1/printers/test/status",
			"/api/v1/budget_reports", "/api/v1/group/reports", "/api/v1/close/1/pack",
			"/api/v1/contractor-tax/1/export", "/api/v1/sales-tax/export?period=2026-Q1"
		};
		static const gchar *const redirects[] = {
			"/print/payment/1", "/print/invoice/1",
			"/settings/fields", "/equity/post", "/payables/pay", "/claims/1/submit",
			"/payroll/1/post", "/purchase_order/1/approve", "/sales_order/1/confirm", "/settings/backups",
			"/billing/subscriptions/start", "/bills/compose", "/tax-rates/new", "/plans/new", "/plans/1/prices", "/plans/1/discounts",
			"/plans/1/prices/1/move", "/quotes/1/start-subscription", NULL
		};
		for (i = 0; i < G_N_ELEMENTS(posts); i++)
		{
			g_test_message("Anonymous accounting POST %s", posts[i]);
			g_assert_cmpuint(server_fixture_request(fixture, "POST", posts[i], NULL, "{}", NULL, NULL), ==,
				g_strv_contains(redirects, posts[i]) ? SOUP_STATUS_FOUND : SOUP_STATUS_UNAUTHORIZED);
		}
		for (i = 0; i < G_N_ELEMENTS(gets); i++)
			g_assert_cmpuint(server_fixture_get_anonymous(fixture, gets[i]), ==, SOUP_STATUS_UNAUTHORIZED);
		/* The pages that start a subscription or a repeating invoice
		 * send a stranger to sign in. */
		for (i = 0; i < G_N_ELEMENTS(pages); i++)
			g_assert_cmpuint(server_fixture_get_anonymous(fixture, pages[i]), ==, SOUP_STATUS_FOUND);
	}
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/ui/chat",
	                                        NULL, "message=hi", NULL, NULL),
	                 ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
	                                        "/ui/chat/upload", NULL, "x",
	                                        NULL, NULL),
	                 ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
	                                        "/ui/chat/thread/1/delete",
	                                        NULL, "", NULL, NULL),
	                 ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
	                                        "/ui/chat/thread/1/rename",
	                                        NULL, "title=x", NULL, NULL),
	                 ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/harness",
		NULL, "provider=claude-code", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/harness/1/send", NULL, "prompt=x", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/harness/1/close", NULL, "", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);

	/* The comment composer redirects to login like the page it sits on. */
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
	                                        "/tickets/1/comment", NULL,
	                                        "body=hi", NULL, NULL),
	                 ==, SOUP_STATUS_FOUND);

	/* The round-four surfaces: automations, plugin config, invoices,
	 * import. Pages redirect; fragments and files 401. */
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/automations/save", NULL, "source=", NULL, NULL),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/automations/validate", NULL, "source=", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/automations/reload", NULL, "", NULL, NULL),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/plugins/config", NULL, "plugin=x", NULL, NULL),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/invoices/1/status", NULL, "to=sent", NULL, NULL),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture,
		"/invoices/1/print"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture,
		"/quotes/1/print"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/quotes/1/send", NULL, "", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/quotes/1/accept", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture,
		"/e/sale/import"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture,
		"/e/sale/import/template"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/e/sale/import", NULL, "x", NULL, NULL),
		==, SOUP_STATUS_FOUND);

	/*
	 * Deciding a staged AI write applies it to the books. Anonymous must
	 * not reach either verdict -- an unauthenticated approve is a way to
	 * commit a change nobody with an account ever saw.
	 */
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/ui/chat/confirm/abc123/approve", NULL, "", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);

	/*
	 * The forge actions. Pages redirect to login like every other page
	 * action; the credential routes are among them because they are
	 * reached from the forge page.
	 */
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/forges/1/settings", NULL, "token=x", NULL, NULL),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/forges/1/token", NULL, "token=x", NULL, NULL),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "GET",
		"/forges/1/settings", NULL, "token=x", NULL, NULL),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/forges/1/secret", NULL, "secret=x", NULL, NULL),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/forges/1/verify", NULL, "", NULL, NULL),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/tickets/1/link", NULL, "", NULL, NULL),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/tickets/1/branch", NULL, "", NULL, NULL),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/tickets/1/work", NULL, "", NULL, NULL),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/tickets/1/relate", NULL, "subject_type=invoice&subject_id=1",
		NULL, NULL),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/relations/1/delete", NULL, "", NULL, NULL),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/links/1/delete", NULL, "", NULL, NULL),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/links", NULL, "source_type=sale&source_id=1&target_type=ticket&target_id=1", NULL, NULL),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/runs/1/cancel", NULL, "", NULL, NULL),
		==, SOUP_STATUS_FOUND);

	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/fixed_assets/1/place-in-service", NULL, "{}", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/fixed_assets/1/dispose", NULL, "{}", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/fixed_assets/1/write-off", NULL, "{}", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/assets/run-period", NULL, "{}", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/assets/1/place-in-service", NULL, "", NULL, NULL),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/assets/1/dispose", NULL, "", NULL, NULL),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/assets/1/write-off", NULL, "", NULL, NULL),
		==, SOUP_STATUS_FOUND);
	/* Billing actions authenticate before reading the subscription or module. */
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/customer_subscriptions/1/renew", NULL, "{}", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/billing/renew-sweep", NULL, "{}", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/billing/subscriptions/1/action", NULL, "billing_action=cancel", NULL, NULL),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/leads/1/convert", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/leads/1/reassign", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/leads/1/convert", NULL, "", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/leads/1/reassign", NULL, "", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/leads/1/reroute", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/leads/1/rescore", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/leads/1/reroute", NULL, "", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/leads/1/rescore", NULL, "", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/journal/1/actions/post", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/journals/post", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);

	/* The factory's two actions over the API: a changelog is a write, a
	 * publish creates a tag on the forge. */
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/releases/1/changelog", NULL, "{}", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/releases/1/publish", NULL, "{}", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/dashboards/import", NULL, "{}", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/dashboards/from-template", NULL, "{}", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/inbox/read", NULL, "{}", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/watch", NULL, "{}", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/comments", NULL, "{}", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/comments/preview", NULL, "{}", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "PATCH",
		"/api/v1/comments/1", NULL, "{}", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "DELETE",
		"/api/v1/comments/1", NULL, NULL, NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/tickets/1/macro", NULL, "{}", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/tickets/1/worklog", NULL, "{}", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/activities/1/complete", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/activities/1/snooze", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/activities/sweep", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/sla/sweep", NULL, "{}", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/incidents/1/ticket", NULL, "{}", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/ticket/bulk", NULL, "{}", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/webhooks/1/test", NULL, "{}", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/webhooks/1/secret", NULL, "{}", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/webhooks/1/token", NULL, "{\"token\":\"x\"}", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/tickets/1/triage", NULL, "{}", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/tickets/1/draft", NULL, "{}", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/e/dunning_policy"),
		==, SOUP_STATUS_FOUND);
	/* The market module adds records and reports, no routes of its own;
	 * the generic doors must still ask who is there. */
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/e/listing"),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/e/price_observation"),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/reports/listing_performance"),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/reports/price_history"),
		==, SOUP_STATUS_UNAUTHORIZED);
	/* Production likewise: its records, its report and its craft action
	 * all arrive through the generic doors, which must still ask. */
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/e/recipe"),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/e/recipe_component"),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/reports/recipe_margin"),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/reports/recipe_margin"),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/recipe/1/actions/craft", NULL, "{}", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	/* Sessions likewise: their records, their report and the post
	 * action, which puts goods into stock, must all still ask. */
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/e/session"),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/e/session_yield"),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/reports/session_performance"),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/reports/session_performance"),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/session"),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/session/1/actions/post", NULL, "{}", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	/* Holdings likewise: the memo movements, the report, and the
	 * transfer action, which moves money between two holdings. */
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/e/holding_txn"),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/reports/holdings"),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/reports/holdings"),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/holding_txn"),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/location/1/actions/transfer", NULL, "{}", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	/* Goals likewise: their records and both reports. */
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/e/goal"),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/e/goal_step"),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/reports/goal_progress"),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/reports/goal_materials"),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/reports/goal_progress"),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/reports/goal_materials"),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/goal"),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/goal_step"),
		==, SOUP_STATUS_UNAUTHORIZED);
	/* Forms: everything but the public door is behind a session. */
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/e/form"),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/e/form_field"),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/e/form_submission"),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/reports/form_summary"),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/reports/form_summary"),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/form"),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/form_field"),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/form_submission"),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/form_version"),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/e/form_version"),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/forms/uploads/1"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/forms/1/publish", NULL, "", NULL, NULL),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/form/1/actions/publish", NULL, "{}", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/reports/collections"),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/dunning_policy/0/actions/sweep", NULL, "{}", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/customers/health/sweep", NULL, "{}", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/reports/customer_health"),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/customers/duplicates"),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/customers/duplicates/scan", NULL, "kind=company", NULL, NULL),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/customers/duplicates/1/merge", NULL, "survivor=1", NULL, NULL),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/duplicate_candidate/0/actions/scan", NULL, "{}", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/duplicate_candidate/1/actions/merge", NULL, "{}", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);

	/* The dashboard writes: making, changing and removing pages and
	 * their widgets. */
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/dashboards", NULL, "name=x", NULL, NULL),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/dashboards/import", NULL, "definition={}", NULL, NULL),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/dashboards/x", NULL, "name=y", NULL, NULL),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/dashboards/x/delete", NULL, "", NULL, NULL),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/dashboards/x/widgets", NULL, "kind=note", NULL, NULL),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/dashboards/x/widgets/1", NULL, "kind=note", NULL, NULL),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/dashboards/x/widgets/1/delete", NULL, "", NULL, NULL),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/dashboards/x/widgets/1/move", NULL, "direction=up", NULL, NULL),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/dashboards/x/widgets/1/place", NULL, "col=1&row=1", NULL, NULL),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/dashboards/x/arrange", NULL, "", NULL, NULL),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture,
		"/dashboards/x/edit"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture,
		"/dashboards/x/widgets/new"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture,
		"/dashboards/x/export"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture,
		"/overview"), ==, SOUP_STATUS_FOUND);

	/* The run card is a fragment, so it 401s rather than redirecting --
	 * the same rule the chat fragments follow. */
	g_assert_cmpuint(server_fixture_get_anonymous(fixture,
		"/tickets/1/runs"), ==, SOUP_STATUS_UNAUTHORIZED);

	/*
	 * And the one route that is deliberately not session-authenticated.
	 *
	 * It must refuse -- 401, because the caller is a forge that should
	 * retry with a signature rather than a browser to be sent to a login
	 * page. It is asserted here rather than left out precisely because
	 * this sweep is an allowlist: a new unauthenticated route that nobody
	 * adds is a route nobody is checking.
	 */
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/hooks/forge/1", NULL, "{}", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);

	/*
	 * The scriptable credential routes. These exist so a deployment can
	 * be automated, which means they are reachable with nothing but a
	 * token -- so they are the ones worth checking hardest.
	 */
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/forge/1/token", NULL, "{\"token\":\"x\"}", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/forge/1/settings", NULL, "{\"token\":\"x\"}", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/forge/1/webhook-secret", NULL, "{}", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/forge/1/verify", NULL, "", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/ui/chat/confirm/abc123/reject", NULL, "", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/sequence/1/enroll", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/sequence_enrollment/1/pause", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/sequence_enrollment/1/resume", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/sequence_enrollment/1/exit", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/sequences/run", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/ui/sequence_enrollment/1/pause", NULL, "", NULL, NULL), ==, SOUP_STATUS_FOUND);
	/* The accountant's Books page and the two year-end pack downloads. */
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/books"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/books/year-end-pack.zip?period=fy_2025"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/books/packs/1/year-end-pack.zip"), ==, SOUP_STATUS_UNAUTHORIZED);
	/* Deal-line quote handoff needs an editor; the tracking endpoints are
	 * public by design and answer 404 for an unknown token. */
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/deals/1/quote", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/deals/1/quote", NULL, "", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/t/o/unknown.gif"), ==, SOUP_STATUS_NOT_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/t/c/unknown/1"), ==, SOUP_STATUS_NOT_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/marketing/u/unknown"), ==, SOUP_STATUS_NOT_FOUND);
	/* Sequence one-click is public. GET only draws the Stop form, so a
	 * scanner does not unsubscribe; POST without the one-click field is
	 * refused before any token lookup. */
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/sequences/u/unknown"), ==, SOUP_STATUS_OK);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/sequences/u/unknown", NULL, "List-Unsubscribe=Nope", NULL, NULL), ==, SOUP_STATUS_BAD_REQUEST);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/marketing/t/o/unknown.gif"), ==, SOUP_STATUS_NOT_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/marketing/t/c/unknown/1"), ==, SOUP_STATUS_NOT_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/marketing_send/1/actions/approve", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	/* Deliverability: the domain check, its API, the send report and the
	 * feed secret need a session or a token; the provider feed has no
	 * session by design and refuses an organization with no secret. */
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/marketing/deliverability"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/marketing/sends/1/report"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/marketing/domain-health?domain=example.com"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/marketing/sends/1/report"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/marketing/feedback-secret", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/marketing/deliverability/secret", NULL, "organization_id=1", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/hooks/deliverability/1/generic", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	/* Audiences and journeys: the tag and resend actions, topics and
	 * triggers need a token; the preference page answers only a known
	 * capability, saving included. */
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/contact/1/actions/add_tag", NULL, "{\"tag\":\"vip\"}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/marketing_send/1/actions/resend_non_openers", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/sequence_trigger"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/marketing_topic"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/marketing_preference"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/e/sequence/1"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/marketing/u/0000000000000000000000000000000000000000000000000000000000000000", NULL, "action=save&frequency=weekly", NULL, NULL), ==, SOUP_STATUS_NOT_FOUND);
	/* The documentation site is public by design -- it is the shipped
	 * shipped documentation, not this install's data -- so it answers
	 * anonymously rather than redirecting. Pinned here so a route added
	 * under /docs that is not public has to change this on purpose. The
	 * page name is matched against a strict pattern, so a traversal is
	 * not a valid name at all and never reaches the filesystem. */
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/docs/index.html"), ==, SOUP_STATUS_NOT_FOUND);
	/* Neither spelling of a traversal reaches the handler: the encoded one
	 * is refused as a bad request, and a literal dotted segment is resolved
	 * away before routing and lands on the ordinary signed-out redirect. */
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/docs/%2e%2e%2fventure.db"), ==, SOUP_STATUS_BAD_REQUEST);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/docs/../venture.db"), ==, SOUP_STATUS_FOUND);

	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/project_time/1/actions/approve", NULL, "{}", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/client_project/1/actions/bill", NULL, "{\"date\":\"2026-01-12\"}", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	/* Delivery actions use the same authenticated metadata-driven route. */
	{
		const gchar *paths[] = {
			"/api/v1/quote/1/actions/handoff", "/api/v1/deal/1/actions/handoff",
			"/api/v1/client_project/1/actions/plan_work", "/api/v1/client_project/1/actions/manage",
			"/api/v1/client_project/1/actions/change_scope", "/api/v1/project_deliverable/1/actions/accept",
			"/api/v1/project_deliverable/1/actions/bill", "/api/v1/project_deliverable/1/actions/link_invoice"
		};
		for (i = 0; i < G_N_ELEMENTS(paths); i++)
			g_assert_cmpuint(server_fixture_request(fixture, "POST", paths[i], NULL, "{}", NULL, NULL),
				==, SOUP_STATUS_UNAUTHORIZED);
	}

}

/*
 * An uploaded screenshot must be recognised as an image: stored with no
 * extracted text, flagged so the client shows a thumbnail instead of a "no
 * text" warning, and kept as a document the model can be handed later.
 *
 * The flag is the load-bearing part. Treated as an ordinary attachment, a
 * screenshot reaches the model as "[No text could be extracted]" -- so it
 * answers about a picture it was never shown, which reads as the model
 * hallucinating rather than as a plumbing bug.
 */
static void
test_auth_screenshot_upload_is_an_image(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	/* A one-pixel PNG, complete with the NUL bytes that make it a real
	 * binary payload rather than text wearing a .png suffix. */
	static const guchar png[] = {
		0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00,
		0x00, 0x0d, 0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x01,
		0x00, 0x00, 0x00, 0x01, 0x08, 0x06, 0x00, 0x00, 0x00, 0x1f,
		0x15, 0xc4, 0x89
	};
	static const gchar head[] =
		"--IMGBND\r\n"
		"Content-Disposition: form-data; name=\"file\"; "
		"filename=\"campaign.png\"\r\n"
		"Content-Type: image/png\r\n"
		"\r\n";
	static const gchar tail[] = "\r\n--IMGBND--\r\n";
	g_autofree gchar *cookie = NULL;
	g_autofree gchar *response = NULL;
	g_autofree gchar *document = NULL;
	g_autoptr(GBytes) body = NULL;
	GByteArray *raw;

	server_fixture_create_member(fixture, "grace", "g-long-password",
	                           VENTURE_USER_ROLE_EDITOR, NULL);
	cookie = server_fixture_login(fixture, "grace", "g-long-password");

	raw = g_byte_array_new();
	g_byte_array_append(raw, (const guchar *)head, strlen(head));
	g_byte_array_append(raw, png, sizeof(png));
	g_byte_array_append(raw, (const guchar *)tail, strlen(tail));
	body = g_byte_array_free_to_bytes(raw);

	g_assert_cmpuint(server_fixture_post_raw(fixture, "/ui/chat/upload",
		cookie, "multipart/form-data; boundary=IMGBND", body,
		&response),
		==, SOUP_STATUS_CREATED);

	/* Flagged an image, and no text was invented for it. */
	g_assert_nonnull(strstr(response, "\"is_image\" : true"));
	g_assert_nonnull(strstr(response, "\"text_chars\" : 0"));

	/* Stored as a document, distinguishable from a text attachment. */
	g_assert_cmpuint(server_fixture_request(fixture, "GET",
		"/api/v1/document/1", cookie, NULL, &document, NULL),
		==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(document, "\"kind\" : \"screenshot\""));
	g_assert_nonnull(strstr(document, "campaign.png"));

	/* The bytes survived the multipart parse intact. */
	g_assert_nonnull(strstr(document, "\"size_bytes\" : 33"));
}

/*
 * The invoice lifecycle over HTTP, including the transition that matters:
 * marking paid must create the sale, with the invoice total as gross. If
 * this regresses, invoicing and the books quietly diverge -- the exact
 * disagreement the wiring exists to make impossible.
 */
static void
test_auth_invoice_paid_creates_the_sale(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *cookie = NULL;
	g_autofree gchar *body = NULL;
	guint status;

	server_fixture_create_member(fixture, "erin", "e-long-password",
	                           VENTURE_USER_ROLE_EDITOR, NULL);
	cookie = server_fixture_login(fixture, "erin", "e-long-password");

	/* An invoice with two lines: 2 x $100.00 and 1 x $49.99. */
	{
		g_autoptr(VentureInvoice) invoice = NULL;
		g_autoptr(VentureCompany) customer = NULL;
		gint64 organization_id;
		g_autoptr(VentureInvoiceLine) first = NULL;
		g_autoptr(VentureInvoiceLine) second = NULL;
		g_autoptr(VentureMoney) hundred = NULL;
		g_autoptr(VentureMoney) fifty = NULL;

		organization_id = venture_context_get_default_organization_id(fixture->context);
		customer = venture_company_new();
		g_object_set(customer, "name", "Invoice customer", NULL);
		venture_entity_set_organization_id(VENTURE_ENTITY(customer), organization_id);
		g_assert_true(venture_database_save(fixture->database, VENTURE_ENTITY(customer), NULL, NULL));
		invoice = venture_invoice_new();
		venture_entity_set_organization_id(VENTURE_ENTITY(invoice), organization_id);
		g_object_set(invoice, "company-id", venture_entity_get_id(VENTURE_ENTITY(customer)), NULL);
		g_object_set(invoice, "number", "INV-1",
		             "organization-id", venture_context_get_default_organization_id(fixture->context),
		             "status", VENTURE_INVOICE_STATUS_DRAFT, NULL);
		g_assert_true(venture_database_save(fixture->database,
			VENTURE_ENTITY(invoice), NULL, NULL));

		hundred = venture_money_new(10000, "USD", 2);
		first = venture_invoice_line_new();
		venture_entity_set_organization_id(VENTURE_ENTITY(first), organization_id);
		g_object_set(first, "invoice-id",
		             venture_entity_get_id(VENTURE_ENTITY(invoice)),
		             "description", "consulting", "quantity", 2.0,
		             "unit-price", hundred, NULL);
		g_assert_true(venture_database_save(fixture->database,
			VENTURE_ENTITY(first), NULL, NULL));

		fifty = venture_money_new(4999, "USD", 2);
		second = venture_invoice_line_new();
		venture_entity_set_organization_id(VENTURE_ENTITY(second), organization_id);
		g_object_set(second, "invoice-id",
		             venture_entity_get_id(VENTURE_ENTITY(invoice)),
		             "description", "rush fee", "quantity", 1.0,
		             "unit-price", fifty, NULL);
		g_assert_true(venture_database_save(fixture->database,
			VENTURE_ENTITY(second), NULL, NULL));
	}

	/* Draft cannot jump straight to paid. */
	status = server_fixture_request(fixture, "POST", "/invoices/1/status",
	                                cookie, "to=paid", NULL, NULL);
	g_assert_cmpuint(status, ==, 422);

	/* Draft -> sent -> paid. */
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/invoices/1/status", cookie, "to=sent", NULL, NULL),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/invoices/1/status", cookie, "to=paid", NULL, NULL),
		==, SOUP_STATUS_FOUND);

	/* The revenue exists now: one sale, $249.99 gross, named after the
	 * invoice. */
	{
		g_autoptr(VentureQuery) query = NULL;
		g_autoptr(GPtrArray) sales = NULL;
		g_autoptr(VentureMoney) gross = NULL;
		g_autofree gchar *external = NULL;

		query = venture_query_new(VENTURE_TYPE_SALE);
		sales = venture_database_find(fixture->database, query, NULL);

		g_assert_nonnull(sales);
		g_assert_cmpuint(sales->len, ==, 1);

		g_object_get(g_ptr_array_index(sales, 0),
		             "gross", &gross, "external-id", &external, NULL);
		g_assert_nonnull(gross);
		g_assert_cmpint(venture_money_get_amount(gross), ==, 24999);
		g_assert_true(g_str_has_prefix(external, "allocation:"));
	g_assert_true(g_uuid_string_is_valid(external + strlen("allocation:")));
	}

	/* Paid is terminal. */
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/invoices/1/status", cookie, "to=void", NULL, NULL),
		==, 422);

	/* And the printable view renders the number and the total. */
	g_assert_cmpuint(server_fixture_request(fixture, "GET",
		"/invoices/1/print", cookie, NULL, &body, NULL),
		==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(body, "INV-1"));
	g_assert_nonnull(strstr(body, "249.99"));
}

/*
 * CSV import over HTTP: all-or-nothing is the property under test. A file
 * with one bad row must import nothing -- 39 records that arrived beside a
 * validation failure are 39 records nobody meant to trust.
 */
static void
test_auth_csv_import_is_all_or_nothing(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	static const gchar good_csv[] =
		"--CSVBND\r\n"
		"Content-Disposition: form-data; name=\"file\"; "
		"filename=\"companies.csv\"\r\n"
		"Content-Type: text/csv\r\n"
		"\r\n"
		"name,kind,industry\r\n"
		"\"Acme, Inc\",customer,publishing\r\n"
		"Beta LLC,supplier,print\r\n"
		"\r\n--CSVBND--\r\n";
	static const gchar bad_csv[] =
		"--CSVBND\r\n"
		"Content-Disposition: form-data; name=\"file\"; "
		"filename=\"companies.csv\"\r\n"
		"Content-Type: text/csv\r\n"
		"\r\n"
		"name,kind\r\n"
		"Gamma Co,customer\r\n"
		"Delta Co,not-a-kind\r\n"
		"\r\n--CSVBND--\r\n";
	g_autofree gchar *cookie = NULL;
	g_autoptr(GBytes) good = NULL;
	g_autoptr(GBytes) bad = NULL;
	g_autoptr(VentureQuery) query = NULL;

	server_fixture_create_member(fixture, "frank", "f-long-password",
	                           VENTURE_USER_ROLE_EDITOR, NULL);
	cookie = server_fixture_login(fixture, "frank", "f-long-password");

	good = g_bytes_new_static(good_csv, strlen(good_csv));
	bad = g_bytes_new_static(bad_csv, strlen(bad_csv));

	/* The good file: both rows land, quoted comma intact. */
	{
		g_autofree gchar *body = NULL;

		g_assert_cmpuint(server_fixture_post_raw(fixture,
			"/e/company/import", cookie,
			"multipart/form-data; boundary=CSVBND", good, &body),
			==, SOUP_STATUS_OK);
		g_assert_nonnull(strstr(body, "Imported 2 records"));
	}

	query = venture_query_new(VENTURE_TYPE_COMPANY);
	g_assert_cmpint(venture_database_count(fixture->database, query, NULL),
	                ==, 2);

	/* The bad file: one row has an enum typo, so NEITHER row lands. */
	{
		g_autofree gchar *body = NULL;

		g_assert_cmpuint(server_fixture_post_raw(fixture,
			"/e/company/import", cookie,
			"multipart/form-data; boundary=CSVBND", bad, &body),
			==, 422);
		g_assert_nonnull(strstr(body, "Nothing was imported"));
	}

	g_assert_cmpint(venture_database_count(fixture->database, query, NULL),
	                ==, 2);
}

#include "test-auth-csv-scope.inc"

/*
 * A conversation belongs to the account that had it. Without this property,
 * any signed-in editor could read what the owner has been asking the AI
 * about the books -- and the mismatch case must be indistinguishable from a
 * thread that does not exist, or sequential thread ids would confirm which
 * conversations are real.
 */
static void
test_auth_chat_threads_are_scoped_per_user(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *alice_cookie = NULL;
	g_autofree gchar *bob_cookie = NULL;
	g_autofree gchar *alice_body = NULL;
	g_autofree gchar *bob_list = NULL;
	g_autofree gchar *path = NULL;
	gint64 alice_id;
	gint64 bob_id;
	gint64 thread_id;

	server_fixture_create_member(fixture, "alice", "a-long-password",
	                           VENTURE_USER_ROLE_EDITOR, &alice_id);
	server_fixture_create_member(fixture, "bob", "b-long-password",
	                           VENTURE_USER_ROLE_EDITOR, &bob_id);

	/* Alice's conversation, planted directly in the database. */
	{
		g_autoptr(VentureChatThread) thread = NULL;
		g_autoptr(VentureChatMessage) message = NULL;

		thread = venture_chat_thread_new();
		g_object_set(thread, "title", "alices private numbers",
		             "user-id", alice_id, NULL);
		g_assert_true(venture_database_save(fixture->database,
			VENTURE_ENTITY(thread), NULL, NULL));
		thread_id = venture_entity_get_id(VENTURE_ENTITY(thread));

		message = venture_chat_message_new();
		g_object_set(message, "thread-id", thread_id,
		             "role", VENTURE_CHAT_ROLE_USER,
		             "body", "how much did I make", NULL);
		g_assert_true(venture_database_save(fixture->database,
			VENTURE_ENTITY(message), NULL, NULL));
	}

	alice_cookie = server_fixture_login(fixture, "alice", "a-long-password");
	bob_cookie = server_fixture_login(fixture, "bob", "b-long-password");

	path = g_strdup_printf("/ui/chat/thread/%" G_GINT64_FORMAT, thread_id);

	/* Alice reads her own transcript. */
	g_assert_cmpuint(server_fixture_request(fixture, "GET", path,
	                                        alice_cookie, NULL, &alice_body,
	                                        NULL),
	                 ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(alice_body, "how much did I make"));

	/* Bob gets NOT_FOUND, not FORBIDDEN: indistinguishable from a thread
	 * that was never created. */
	g_assert_cmpuint(server_fixture_request(fixture, "GET", path,
	                                        bob_cookie, NULL, NULL, NULL),
	                 ==, SOUP_STATUS_NOT_FOUND);

	/* And Bob's resume list does not mention it. */
	g_assert_cmpuint(server_fixture_request(fixture, "GET",
	                                        "/ui/chat/threads", bob_cookie,
	                                        NULL, &bob_list, NULL),
	                 ==, SOUP_STATUS_OK);
	g_assert_null(strstr(bob_list, "alices private numbers"));

	/* The generic surfaces are owner-only, so an editor cannot reach the
	 * table the scoping protects by walking around the chat routes. */
	g_assert_cmpuint(server_fixture_request(fixture, "GET",
	                                        "/api/v1/chat_thread",
	                                        bob_cookie, NULL, NULL, NULL),
	                 ==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_request(fixture, "GET",
	                                        "/api/v1/chat_message",
	                                        bob_cookie, NULL, NULL, NULL),
	                 ==, SOUP_STATUS_FORBIDDEN);
}

/*
 * A conversation can be renamed and taken away as org, and both are scoped
 * the way reading it is: another person's thread is NOT_FOUND, not
 * FORBIDDEN. The export is the stored transcript verbatim, with a line that
 * would read as an org heading escaped the way org escapes them.
 */
static void
test_auth_chat_rename_and_export(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *alice_cookie = NULL;
	g_autofree gchar *bob_cookie = NULL;
	g_autofree gchar *body = NULL;
	g_autofree gchar *export = NULL;
	g_autofree gchar *rename_path = NULL;
	g_autofree gchar *export_path = NULL;
	gint64 alice_id;
	gint64 thread_id;

	server_fixture_create_member(fixture, "alice", "a-long-password",
	                           VENTURE_USER_ROLE_EDITOR, &alice_id);
	server_fixture_create_member(fixture, "bob", "b-long-password",
	                           VENTURE_USER_ROLE_EDITOR, NULL);

	{
		g_autoptr(VentureChatThread) thread = NULL;
		g_autoptr(VentureChatMessage) question = NULL;
		g_autoptr(VentureChatMessage) answer = NULL;

		thread = venture_chat_thread_new();
		g_object_set(thread, "title", "first question", "user-id", alice_id,
		             NULL);
		g_assert_true(venture_database_save(fixture->database,
			VENTURE_ENTITY(thread), NULL, NULL));
		thread_id = venture_entity_get_id(VENTURE_ENTITY(thread));

		question = venture_chat_message_new();
		g_object_set(question, "thread-id", thread_id,
		             "role", VENTURE_CHAT_ROLE_USER,
		             "body", "what did march cost\n* not a heading", NULL);
		g_assert_true(venture_database_save(fixture->database,
			VENTURE_ENTITY(question), NULL, NULL));

		answer = venture_chat_message_new();
		g_object_set(answer, "thread-id", thread_id,
		             "role", VENTURE_CHAT_ROLE_ASSISTANT,
		             "body", "March cost 1,200.", NULL);
		g_assert_true(venture_database_save(fixture->database,
			VENTURE_ENTITY(answer), NULL, NULL));
	}

	alice_cookie = server_fixture_login(fixture, "alice", "a-long-password");
	bob_cookie = server_fixture_login(fixture, "bob", "b-long-password");
	rename_path = g_strdup_printf("/ui/chat/thread/%" G_GINT64_FORMAT
	                              "/rename", thread_id);
	export_path = g_strdup_printf("/ui/chat/thread/%" G_GINT64_FORMAT
	                              "/export", thread_id);

	/* Bob can neither rename nor export it, and cannot tell it exists. */
	g_assert_cmpuint(server_fixture_request(fixture, "POST", rename_path,
		bob_cookie, "title=mine+now", NULL, NULL), ==, SOUP_STATUS_NOT_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", export_path,
		bob_cookie, NULL, NULL, NULL), ==, SOUP_STATUS_NOT_FOUND);

	/* Alice renames it; an empty title is refused. */
	g_assert_cmpuint(server_fixture_request(fixture, "POST", rename_path,
		alice_cookie, "title=", NULL, NULL), ==, SOUP_STATUS_BAD_REQUEST);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", rename_path,
		alice_cookie, "title=March+costs", &body, NULL), ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(body, "\"title\""));
	g_assert_nonnull(strstr(body, "March costs"));

	/* And the export carries the new title and both sides, verbatim. */
	g_assert_cmpuint(server_fixture_request(fixture, "GET", export_path,
		alice_cookie, NULL, &export, NULL), ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(export, "#+title: March costs"));
	g_assert_nonnull(strstr(export, "* You\n\nwhat did march cost\n"
	                                ",* not a heading\n"));
	g_assert_nonnull(strstr(export, "* VENTURE\n\nMarch cost 1,200."));
}

/*
 * The provider, model and effort dropdowns are fed by one endpoint, and
 * what it offers depends on the provider: a CLI agent has an effort
 * level, an HTTP provider does not, and one whose models nobody can
 * enumerate offers none.
 */
static void
test_auth_models_are_scoped_to_the_provider(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *cookie = NULL;
	g_autofree gchar *cli = NULL;
	g_autofree gchar *api = NULL;
	g_autofree gchar *cursor = NULL;
	g_autofree gchar *unknown = NULL;

	server_fixture_create_member(fixture, "alice", "a-long-password",
	                           VENTURE_USER_ROLE_EDITOR, NULL);
	cookie = server_fixture_login(fixture, "alice", "a-long-password");

	g_assert_cmpuint(server_fixture_request(fixture, "GET",
		"/ui/models?provider=claude-code", cookie, NULL, &cli, NULL),
		==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(cli, "\"cli\" : true"));
	g_assert_nonnull(strstr(cli, "\"low\""));
	g_assert_nonnull(strstr(cli, "\"max\""));

	g_assert_cmpuint(server_fixture_request(fixture, "GET",
		"/ui/models?provider=claude", cookie, NULL, &api, NULL),
		==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(api, "\"cli\" : false"));
	g_assert_nonnull(strstr(api, "\"efforts\" : []"));
	g_assert_null(strstr(api, "\"low\""));

	/* A CLI provider that bakes effort into the model id offers models
	 * and no levels. */
	g_assert_cmpuint(server_fixture_request(fixture, "GET",
		"/ui/models?provider=cursor", cookie, NULL, &cursor, NULL),
		==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(cursor, "\"cli\" : true"));
	g_assert_nonnull(strstr(cursor, "\"efforts\" : []"));

	/* And a name nothing knows is an empty answer, not an error: the
	 * form asks about whatever is selected. */
	g_assert_cmpuint(server_fixture_request(fixture, "GET",
		"/ui/models?provider=nonsense", cookie, NULL, &unknown, NULL),
		==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(unknown, "\"models\" : []"));
	g_assert_nonnull(strstr(unknown, "\"efforts\" : []"));
}

/*
 * A streamed answer is two requests, and the token between them is
 * one-shot and bound to the person who asked.
 *
 * There is no provider in a test fixture, so a turn is never parked and
 * the POST says so whether or not the browser asked to stream. What is
 * worth pinning is the half that does not need a model: a token nobody
 * minted, or one that has been spent, is not an error to puzzle over --
 * it is simply not there, and it answers the same way to everybody.
 */
static void
test_auth_chat_stream_token_is_one_shot(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *cookie = NULL;
	g_autofree gchar *plain = NULL;
	g_autofree gchar *streamed = NULL;
	g_autofree gchar *missing = NULL;

	server_fixture_create_member(fixture, "alice", "a-long-password",
	                           VENTURE_USER_ROLE_EDITOR, NULL);
	cookie = server_fixture_login(fixture, "alice", "a-long-password");

	/* Without a provider both paths say the same thing, and neither
	 * stores a question nothing will answer. */
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/ui/chat",
		cookie, "message=how+much+did+march+cost", &plain, NULL),
		==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(plain, "AI is not configured"));
	g_assert_null(strstr(plain, "data-chat-stream"));

	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/ui/chat",
		cookie, "message=how+much+did+march+cost&stream=1", &streamed, NULL),
		==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(streamed, "AI is not configured"));
	g_assert_null(strstr(streamed, "data-chat-stream"));

	/* A token that was never minted is not found, and says so in words
	 * rather than hanging a connection open. */
	g_assert_cmpuint(server_fixture_request(fixture, "GET",
		"/ui/chat/stream/0123456789abcdef", cookie, NULL, &missing, NULL),
		==, SOUP_STATUS_NOT_FOUND);
	g_assert_nonnull(strstr(missing, "no longer waiting"));
}

/*
 * The composer's menus are fed by one endpoint, and what it offers is the
 * harness's answer for the text at the cursor: a command, a record type,
 * a record of that type, or a knowledge base.
 */
static void
test_auth_chat_complete_is_the_harness(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *cookie = NULL;
	g_autofree gchar *commands = NULL;
	g_autofree gchar *types = NULL;
	g_autofree gchar *records = NULL;
	g_autofree gchar *bases = NULL;
	g_autofree gchar *nothing = NULL;

	server_fixture_create_member(fixture, "alice", "a-long-password",
	                           VENTURE_USER_ROLE_EDITOR, NULL);

	{
		g_autoptr(VentureKnowledgeBase) base = NULL;
		g_autoptr(VentureAiSkill) skill = NULL;
		g_autoptr(VentureTicket) ticket = NULL;

		base = venture_knowledge_base_new();
		g_object_set(base, "organization-id", venture_context_get_default_organization_id(fixture->context), "name", "Contracts", "slug", "contracts",
		             "description", "Signed agreements", NULL);
		g_assert_true(venture_database_save(fixture->database,
			VENTURE_ENTITY(base), NULL, NULL));

		skill = venture_ai_skill_new();
		g_object_set(skill, "organization-id", venture_context_get_default_organization_id(fixture->context), "name", "Chase, our way", "trigger", "chase",
		             "description", "House style", "prompt", "Chase.",
		             "enabled", TRUE, NULL);
		g_assert_true(venture_database_save(fixture->database,
			VENTURE_ENTITY(skill), NULL, NULL));

		ticket = venture_ticket_new();
		g_object_set(ticket, "organization-id", venture_context_get_default_organization_id(fixture->context), "title", "Payments fail on renewal", NULL);
		g_assert_true(venture_database_save(fixture->database,
			VENTURE_ENTITY(ticket), NULL, NULL));
	}

	cookie = server_fixture_login(fixture, "alice", "a-long-password");

	/* A slash at the start of the composer offers commands, this
	 * install's own among them. */
	g_assert_cmpuint(server_fixture_request(fixture, "GET",
		"/ui/chat/complete?buffer=%2F&cursor=1", cookie, NULL, &commands,
		NULL), ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(commands, "\"kind\" : \"command\""));
	g_assert_nonnull(strstr(commands, "\"/summarise\""));
	g_assert_nonnull(strstr(commands, "Chase, our way"));

	/* An @ offers record types. */
	g_assert_cmpuint(server_fixture_request(fixture, "GET",
		"/ui/chat/complete?buffer=about%20%40tick&cursor=11", cookie, NULL,
		&types, NULL), ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(types, "\"kind\" : \"record\""));
	g_assert_nonnull(strstr(types, "\"@ticket\""));
	g_assert_nonnull(strstr(types, "\"@ticket/\""));

	/* And past the slash it searches that type. */
	g_assert_cmpuint(server_fixture_request(fixture, "GET",
		"/ui/chat/complete?buffer=%40ticket%2Frenewal&cursor=15", cookie,
		NULL, &records, NULL), ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(records, "Payments fail on renewal"));
	g_assert_nonnull(strstr(records, "\"@ticket/1\""));

	/* A # offers the knowledge bases. */
	g_assert_cmpuint(server_fixture_request(fixture, "GET",
		"/ui/chat/complete?buffer=%23&cursor=1", cookie, NULL, &bases, NULL),
		==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(bases, "\"kind\" : \"base\""));
	g_assert_nonnull(strstr(bases, "\"#contracts\""));

	/*
	 * A slash that is not the first thing typed is a date or a path.
	 * Completing it would cover what is being written with a menu.
	 */
	g_assert_cmpuint(server_fixture_request(fixture, "GET",
		"/ui/chat/complete?buffer=due%202026%2F09&cursor=11", cookie, NULL,
		&nothing, NULL), ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(nothing, "\"kind\" : \"none\""));
}

/*
 * What the model says is rendered, never interpreted. Fenced code comes
 * through whole and escaped, a markdown link becomes a link only to an
 * http(s) URL or a local path, a quoted line is a quote, and markup in the
 * reply is text.
 */
static void
test_auth_chat_reply_rendering(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *cookie = NULL;
	g_autofree gchar *page = NULL;
	g_autofree gchar *path = NULL;
	gint64 alice_id;
	gint64 thread_id;

	server_fixture_create_member(fixture, "alice", "a-long-password",
	                           VENTURE_USER_ROLE_EDITOR, &alice_id);

	{
		g_autoptr(VentureChatThread) thread = NULL;
		g_autoptr(VentureChatMessage) answer = NULL;

		thread = venture_chat_thread_new();
		g_object_set(thread, "title", "rendering", "user-id", alice_id, NULL);
		g_assert_true(venture_database_save(fixture->database,
			VENTURE_ENTITY(thread), NULL, NULL));
		thread_id = venture_entity_get_id(VENTURE_ENTITY(thread));

		answer = venture_chat_message_new();
		g_object_set(answer, "thread-id", thread_id,
		             "role", VENTURE_CHAT_ROLE_ASSISTANT,
		             "body",
		             "Run this:\n\n```\n- not a list\n\n<script>x</script>\n```\n"
		             "See [the ticket](/e/ticket/7) and "
		             "[docs](https://example.org/a?b=1) but not "
		             "[this](javascript:alert(1)).\n\n"
		             "> quoted line\n> and another\n\n"
		             "<b>bold</b> stays text.",
		             NULL);
		g_assert_true(venture_database_save(fixture->database,
			VENTURE_ENTITY(answer), NULL, NULL));
	}

	cookie = server_fixture_login(fixture, "alice", "a-long-password");
	path = g_strdup_printf("/ui/chat/thread/%" G_GINT64_FORMAT, thread_id);

	g_assert_cmpuint(server_fixture_request(fixture, "GET", path, cookie,
		NULL, &page, NULL), ==, SOUP_STATUS_OK);

	/* The fence, whole: its list marker is not a list and its markup is
	 * text. */
	g_assert_nonnull(strstr(page,
		"<pre><code>- not a list\n\n&lt;script&gt;x&lt;/script&gt;\n"
		"</code></pre>"));
	g_assert_null(strstr(page, "<script>x</script>"));

	/* Links: local and https, never javascript. */
	g_assert_nonnull(strstr(page,
		"<a href=\"/e/ticket/7\" rel=\"noopener\">the ticket</a>"));
	g_assert_nonnull(strstr(page,
		"<a href=\"https://example.org/a?b=1\" rel=\"noopener\">docs</a>"));
	g_assert_null(strstr(page, "href=\"javascript:"));

	g_assert_nonnull(strstr(page,
		"<blockquote>quoted line and another </blockquote>"));
	g_assert_nonnull(strstr(page, "&lt;b&gt;bold&lt;/b&gt; stays text."));
}

/*
 * The audit log is written by the audit system as a side effect of the
 * writes it documents, and by nothing else. A POST that succeeded would let
 * an editor plant "someone else did this" rows -- an editable trail proves
 * nothing -- so the refusal must hold for every role, including the owner.
 */
static void
test_auth_audit_log_refuses_writes(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *cookie = NULL;

	server_fixture_create_member(fixture, "carol", "c-long-password",
	                           VENTURE_USER_ROLE_OWNER, NULL);
	cookie = server_fixture_login(fixture, "carol", "c-long-password");

	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/audit_entry", cookie,
		"actor=mallory&action=update", NULL, NULL),
		==, SOUP_STATUS_FORBIDDEN);

	/* Rewriting or deleting history is the same forgery. */
	g_assert_cmpuint(server_fixture_request(fixture, "PUT",
		"/api/v1/audit_entry/1", cookie, "actor=mallory", NULL, NULL),
		==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_request(fixture, "DELETE",
		"/api/v1/audit_entry/1", cookie, NULL, NULL, NULL),
		==, SOUP_STATUS_FORBIDDEN);

	/* REST is also the CLI/MCP transport: a staged bypass is refused too. */
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/ledger_entry", cookie,
		"transaction_id=bypass&account_id=1&amount=1.00", NULL, NULL),
		==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/ledger_entry?stage=1", cookie,
		"transaction_id=bypass&account_id=1&amount=1.00", NULL, NULL),
		==, SOUP_STATUS_FORBIDDEN);
}

/*
 * An uploaded file becomes a document record carrying its extracted text.
 * The payload here contains NUL bytes on purpose: multipart parsing of
 * binary data is exactly what regressed once, in a way a text-only test
 * cannot catch -- the parse "succeeded" with zero files.
 */
static void
test_auth_chat_upload_round_trip(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	static const gchar head[] =
		"--TESTBND\r\n"
		"Content-Disposition: form-data; name=\"file\"; "
		"filename=\"note.txt\"\r\n"
		"Content-Type: text/plain\r\n"
		"\r\n"
		"Amount due: $145.50 USD"
		"\r\n--TESTBND\r\n"
		"Content-Disposition: form-data; name=\"file2\"; "
		"filename=\"blob.bin\"\r\n"
		"Content-Type: application/octet-stream\r\n"
		"\r\n";
	static const guchar binary[] = { 0x00, 0x01, 0xff, 0x00, 0x7f };
	static const gchar tail[] = "\r\n--TESTBND--\r\n";
	g_autofree gchar *cookie = NULL;
	g_autofree gchar *response = NULL;
	g_autofree gchar *document = NULL;
	g_autoptr(GBytes) body = NULL;
	GByteArray *raw;

	server_fixture_create_member(fixture, "dave", "d-long-password",
	                           VENTURE_USER_ROLE_EDITOR, NULL);
	cookie = server_fixture_login(fixture, "dave", "d-long-password");

	raw = g_byte_array_new();
	g_byte_array_append(raw, (const guchar *)head, strlen(head));
	g_byte_array_append(raw, binary, sizeof(binary));
	g_byte_array_append(raw, (const guchar *)tail, strlen(tail));
	body = g_byte_array_free_to_bytes(raw);

	g_assert_cmpuint(server_fixture_post_raw(fixture, "/ui/chat/upload",
		cookie, "multipart/form-data; boundary=TESTBND", body,
		&response),
		==, SOUP_STATUS_CREATED);

	/* The first file is the one taken, and its text was extracted. */
	g_assert_nonnull(strstr(response, "\"name\" : \"note.txt\""));
	g_assert_nonnull(strstr(response, "\"text_chars\" : 23"));

	/* And it is now an ordinary document record, text included. */
	g_assert_cmpuint(server_fixture_request(fixture, "GET",
		"/api/v1/document/1", cookie, NULL, &document, NULL),
		==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(document, "Amount due: $145.50 USD"));
}

static void
test_auth_health_stays_public(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	/*
	 * The one deliberate exception. The container healthcheck runs before
	 * anyone has credentials, and it reveals only that the process is up
	 * and which backend it opened.
	 */
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/ready"), ==, SOUP_STATUS_OK);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/health"),
	                 ==, SOUP_STATUS_OK);

	/* The login page, obviously. */
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/login"),
	                 ==, SOUP_STATUS_OK);

	/* And /metrics is not public: off by default, so not even there.
	 * tests/test-metrics.c covers the loopback and token rules. */
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/metrics"),
	                 ==, SOUP_STATUS_NOT_FOUND);
}


/*
 * A forge is written only by the owner, and a run record cannot be edited
 * at all. Reading a forge is open to its organization's members; see
 * test_auth_forge_visible_to_members() for what such a read shows.
 *
 * What breaks if this regresses -- and it is a credential-theft chain, not a
 * tidiness point: a forge row names the host this install's forge
 * credential is sent to. An editor who could PUT that row could rewrite
 * base-url to a host they control and collect the token on the next call.
 * The staged diff would show a bland URL change, so nothing would look
 * wrong. Owner-only writes are what close it.
 *
 * A run record is refused writes for everybody, like the audit log: it is
 * what a runner did, and an editable one proves nothing.
 */
static void
test_auth_forge_records_are_owner_only(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *editor = NULL;
	g_autofree gchar *owner = NULL;

	(void)user_data;

	server_fixture_create_member(fixture, "eddie", "e-long-password",
	                           VENTURE_USER_ROLE_EDITOR, NULL);
	editor = server_fixture_login(fixture, "eddie", "e-long-password");
	g_assert_nonnull(editor);

	/* An editor may read the forges of its organization... */
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/api/v1/forge",
	                                        editor, NULL, NULL, NULL),
	                 ==, SOUP_STATUS_OK);

	/* ...and above all may not write one. */
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/forge",
		editor,
		"{\"name\":\"mine\",\"base_url\":\"https://attacker.example\"}",
		NULL, NULL),
		==, SOUP_STATUS_FORBIDDEN);

	/* A rule steers what runs unattended: admin, not editor. */
	g_assert_cmpuint(server_fixture_request(fixture, "GET",
	                                        "/api/v1/forge_rule", editor,
	                                        NULL, NULL, NULL),
	                 ==, SOUP_STATUS_FORBIDDEN);

	/* The credential routes are owner-only even for a logged-in editor. */
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/forges/1/settings",
	                                        editor, NULL, NULL, NULL),
	                 ==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/forges/1/settings",
	                                        editor, "operation=disconnect", NULL, NULL),
	                 ==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/forge/1/settings",
	                                        editor, "{}", NULL, NULL),
	                 ==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/forges/1/token",
	                                        editor, "token=stolen", NULL, NULL),
	                 ==, SOUP_STATUS_FORBIDDEN);

	/*
	 * Nor the scriptable credential routes. Adding an API form of
	 * something that was owner-only in the UI is exactly how a role
	 * check gets left behind.
	 */
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/forge/1/token", editor, "{\"token\":\"stolen\"}", NULL,
		NULL),
		==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/forge/1/webhook-secret", editor, "{}", NULL, NULL),
		==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/forge/1/verify", editor, "", NULL, NULL),
		==, SOUP_STATUS_FORBIDDEN);

	/* An ordinary repository is ordinary data, so an editor keeps it. */
	g_assert_cmpuint(server_fixture_request(fixture, "GET",
	                                        "/api/v1/forge_repo", editor,
	                                        NULL, NULL, NULL),
	                 ==, SOUP_STATUS_OK);

	/* And a run record refuses writes from the owner too. */
	server_fixture_create_member(fixture, "olive", "o-long-password",
	                           VENTURE_USER_ROLE_OWNER, NULL);
	owner = server_fixture_login(fixture, "olive", "o-long-password");
	g_assert_nonnull(owner);

	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/api/v1/forge",
	                                        owner, NULL, NULL, NULL),
	                 ==, SOUP_STATUS_OK);

	g_assert_cmpuint(server_fixture_request(fixture, "POST",
	                                        "/api/v1/forge_run", owner,
	                                        "{\"ticket_id\":1}", NULL, NULL),
	                 ==, SOUP_STATUS_FORBIDDEN);
}

/* What a forge's credentials are in the tests below: strings no response,
 * page, export or audit row may ever contain. */
#define AUTH_FORGE_TOKEN  "FORGE-TOKEN-MARKER-7f3a9c"
#define AUTH_FORGE_SECRET "FORGE-SECRET-MARKER-0123456789abcdef0123"

/* A forge filed under @organization, connected through the encrypted
 * binding exactly as the settings page leaves it. */
static gint64
auth_forge_create(
	ServerFixture	*fixture,
	gint64		 organization,
	const gchar	*name,
	const gchar	*base_url
){
	g_autoptr(VentureEntity) forge = NULL;

	forge = g_object_new(VENTURE_TYPE_FORGE, "name", name,
		"kind", VENTURE_FORGE_KIND_FORGEJO, "base-url", base_url,
		"clone-base-url", "git@git-ssh.example.test", "active", TRUE, NULL);
	venture_entity_set_organization_id(forge, organization);
	g_assert_true(venture_database_save(fixture->database, forge, NULL, NULL));
	venture_test_forge_bind(fixture->database, forge, AUTH_FORGE_TOKEN,
	                        AUTH_FORGE_SECRET);

	return venture_entity_get_id(forge);
}

/* A body that carries no credential, by value or by member name. */
static void
auth_assert_no_forge_secret(const gchar *body)
{
	g_assert_nonnull(body);
	g_assert_null(strstr(body, AUTH_FORGE_TOKEN));
	g_assert_null(strstr(body, AUTH_FORGE_SECRET));
	g_assert_null(strstr(body, "\"token\""));
	g_assert_null(strstr(body, "\"webhook_secret\""));
}

/* Saves a forge_repo @full_name on @forge in @organization. */
static gint64
auth_repo_create(
	ServerFixture	*fixture,
	gint64		 organization,
	gint64		 forge,
	const gchar	*full_name,
	const gchar	*clone_url
){
	g_autoptr(VentureEntity) repo = g_object_new(VENTURE_TYPE_FORGE_REPO,
		"name", full_name, "forge-id", forge, "clone-url", clone_url, NULL);

	venture_entity_set_organization_id(repo, organization);
	g_assert_true(venture_database_save(fixture->database, repo, NULL, NULL));

	return venture_entity_get_id(repo);
}

/* GET /api/v1/forge_repo/resolve?url=@url as @cookie: status, and the id. */
static guint
auth_resolve(
	ServerFixture	*fixture,
	const gchar	*cookie,
	const gchar	*url,
	gint64		*out_id
){
	g_autofree gchar *escaped = g_uri_escape_string(url, NULL, FALSE);
	g_autofree gchar *path = g_strdup_printf(
		"/api/v1/forge_repo/resolve?url=%s", escaped);
	g_autofree gchar *body = NULL;
	guint status;

	status = server_fixture_request(fixture, "GET", path, cookie, NULL, &body,
	                                NULL);

	if (SOUP_STATUS_OK == status && NULL != out_id)
	{
		g_autoptr(JsonNode) node = venture_json_parse(body, NULL);

		*out_id = json_object_get_int_member(json_node_get_object(node), "id");
	}

	return status;
}

/*
 * GET /api/v1/forge_repo/resolve: which repository a checkout's remote is.
 *
 * What breaks if this regresses: a client that only knows its checkout's
 * remotes -- an agent fleet filing its work against the right repository
 * -- cannot find it, or finds it only in the one spelling the forge's
 * clone base produces, when a person's checkout has the HTTPS URL, an SSH
 * one on another host and port, or the same name in different case. And
 * the other direction: a repository the caller cannot see must answer
 * exactly as missing does, or this would confirm that it exists.
 */
static void
test_auth_forge_repo_resolve(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *editor = NULL;
	g_autoptr(VentureEntity) other = NULL;
	static const gchar *const remotes[] = {
		"git@git-ssh.example.test:acme/site.git",
		"ssh://git@git-ssh.example.test:2222/acme/site.git",
		"https://git.example.test/acme/site",
		"https://git.example.test/Acme/Site.git/",
		"http://user:pw@GIT.example.test/acme/site",
		NULL
	};
	gint64 home;
	gint64 forge;
	gint64 site;
	gint64 mirror;
	gint64 found = 0;
	gint64 editor_id = 0;
	guint i;

	(void)user_data;

	home = venture_context_get_default_organization_id(fixture->context);
	forge = auth_forge_create(fixture, home, "Our forge",
	                          "https://git.example.test");
	site = auth_repo_create(fixture, home, forge, "acme/site", NULL);
	mirror = auth_repo_create(fixture, home, forge, "acme/tools",
	                          "git@mirror.example.test:other/tools.git");

	/* the same name in an organization the editor is not a member of */
	other = VENTURE_ENTITY(venture_organization_new());
	g_object_set(other, "name", "Elsewhere", "slug", "elsewhere", NULL);
	g_assert_true(venture_database_save(fixture->database, other, NULL, NULL));
	{
		gint64 theirs = auth_forge_create(fixture,
			venture_entity_get_id(other), "Their forge",
			"https://git.elsewhere.test");

		auth_repo_create(fixture, venture_entity_get_id(other), theirs,
		                 "acme/secret", NULL);
	}

	server_fixture_create_member(fixture, "agent", "a-long-password",
	                             VENTURE_USER_ROLE_EDITOR, &editor_id);
	server_fixture_set_organization_role(fixture, editor_id,
	                                     VENTURE_ORGANIZATION_ROLE_EDITOR);
	editor = server_fixture_login(fixture, "agent", "a-long-password");

	/* every spelling of the one repository finds it */
	for (i = 0; NULL != remotes[i]; i++)
	{
		found = 0;
		g_test_message("%s", remotes[i]);
		g_assert_cmpuint(auth_resolve(fixture, editor, remotes[i], &found),
		                 ==, SOUP_STATUS_OK);
		g_assert_cmpint(found, ==, site);
	}

	/* a repository's own clone URL beats its forge's pattern */
	g_assert_cmpuint(auth_resolve(fixture, editor,
		"git@mirror.example.test:other/tools", &found), ==, SOUP_STATUS_OK);
	g_assert_cmpint(found, ==, mirror);

	/* not visible to this caller: the same 404 as no such repository */
	g_assert_cmpuint(auth_resolve(fixture, editor,
		"https://git.elsewhere.test/acme/secret", NULL), ==,
		SOUP_STATUS_NOT_FOUND);
	g_assert_cmpuint(auth_resolve(fixture, editor,
		"https://git.example.test/acme/nothing", NULL), ==,
		SOUP_STATUS_NOT_FOUND);

	/* no repository named at all */
	g_assert_cmpuint(auth_resolve(fixture, editor, "/srv/git/site", NULL), ==,
	                 SOUP_STATUS_UNPROCESSABLE_ENTITY);
	g_assert_cmpuint(auth_resolve(fixture, editor, "", NULL), ==,
	                 SOUP_STATUS_UNPROCESSABLE_ENTITY);

	/* nobody anonymous */
	g_assert_cmpuint(server_fixture_get_anonymous(fixture,
		"/api/v1/forge_repo/resolve?url=x"), ==, SOUP_STATUS_UNAUTHORIZED);
}

/*
 * POST /api/v1/runs/external and PATCH .../:id over HTTP: an editor starts
 * and reports an external run; a viewer may not; and the generic forge_run
 * route still refuses every write, so these two calls stay the only door.
 */
static void
test_auth_external_runs_routes(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *editor = NULL;
	g_autofree gchar *viewer = NULL;
	g_autofree gchar *body = NULL;
	g_autofree gchar *path = NULL;
	g_autoptr(VentureEntity) ticket = NULL;
	g_autoptr(JsonNode) node = NULL;
	gint64 editor_id = 0;
	gint64 run_id;

	(void)user_data;

	server_fixture_create_member(fixture, "agent", "a-long-password",
	                             VENTURE_USER_ROLE_EDITOR, &editor_id);
	server_fixture_set_organization_role(fixture, editor_id,
	                                     VENTURE_ORGANIZATION_ROLE_EDITOR);
	server_fixture_create_member(fixture, "vera", "v-long-password",
	                             VENTURE_USER_ROLE_VIEWER, NULL);
	editor = server_fixture_login(fixture, "agent", "a-long-password");
	viewer = server_fixture_login(fixture, "vera", "v-long-password");

	ticket = VENTURE_ENTITY(venture_ticket_new());
	g_object_set(ticket, "title", "Mirrored", NULL);
	venture_entity_set_organization_id(ticket,
		venture_context_get_default_organization_id(fixture->context));
	g_assert_true(venture_database_save(fixture->database, ticket, NULL, NULL));

	{
		g_autofree gchar *json = g_strdup_printf(
			"{\"ticket_id\":%" G_GINT64_FORMAT ",\"model\":\"sonnet\"}",
			venture_entity_get_id(ticket));

		g_assert_cmpuint(server_fixture_request(fixture, "POST",
			"/api/v1/runs/external", viewer, json, NULL, NULL), ==,
			SOUP_STATUS_FORBIDDEN);
		g_assert_cmpuint(server_fixture_request(fixture, "POST",
			"/api/v1/runs/external", editor, json, &body, NULL), ==,
			SOUP_STATUS_CREATED);
	}

	node = venture_json_parse(body, NULL);
	run_id = json_object_get_int_member(json_node_get_object(node), "id");
	g_assert_cmpstr(json_object_get_string_member(json_node_get_object(node),
	                                              "runner"), ==, "external");

	path = g_strdup_printf("/api/v1/runs/external/%" G_GINT64_FORMAT, run_id);
	g_assert_cmpuint(server_fixture_request(fixture, "PATCH", path, editor,
		"{\"state\":\"failed\",\"failure_reason\":\"tests broke\","
		"\"cost\":\"0.05 USD\"}", NULL, NULL), ==, SOUP_STATUS_OK);
	g_assert_cmpuint(server_fixture_request(fixture, "PATCH", path, editor,
		"{\"turns\":2}", NULL, NULL), ==, SOUP_STATUS_CONFLICT);

	/* the generic route is still no door */
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/forge_run", editor, "{\"ticket_id\":1}", NULL, NULL), ==,
		SOUP_STATUS_FORBIDDEN);

	/* no such ticket, no such run: 404, not a 500 (0.10.1) */
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/runs/external", editor, "{\"ticket_id\":999999}", NULL,
		NULL), ==, SOUP_STATUS_NOT_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "PATCH",
		"/api/v1/runs/external/999999", editor, "{\"turns\":1}", NULL, NULL),
		==, SOUP_STATUS_NOT_FOUND);

	/*
	 * A ticket comment made through the API says who wrote it (0.10.1);
	 * an author the caller named is kept, as a mail import names one.
	 */
	{
		g_autofree gchar *json = g_strdup_printf(
			"{\"ticket_id\":%" G_GINT64_FORMAT ",\"body\":\"why?\"}",
			venture_entity_get_id(ticket));
		g_autofree gchar *named = g_strdup_printf(
			"{\"ticket_id\":%" G_GINT64_FORMAT ",\"body\":\"hi\","
			"\"author\":\"ann@example.com\"}", venture_entity_get_id(ticket));
		g_autofree gchar *said = NULL;
		g_autofree gchar *kept = NULL;
		g_autoptr(JsonNode) a = NULL;
		g_autoptr(JsonNode) b = NULL;

		g_assert_cmpuint(server_fixture_request(fixture, "POST",
			"/api/v1/ticket_comment", editor, json, &said, NULL), ==,
			SOUP_STATUS_CREATED);
		a = venture_json_parse(said, NULL);
		g_assert_cmpstr(json_object_get_string_member(json_node_get_object(a),
		                                              "author"), ==, "agent");

		g_assert_cmpuint(server_fixture_request(fixture, "POST",
			"/api/v1/ticket_comment", editor, named, &kept, NULL), ==,
			SOUP_STATUS_CREATED);
		b = venture_json_parse(kept, NULL);
		g_assert_cmpstr(json_object_get_string_member(json_node_get_object(b),
		                                              "author"), ==,
		                "ann@example.com");
	}
}

/* --- The clawtilla contract (0.10.2) ------------------------------------- */

/*
 * The shape of an answer: every value replaced by its type, members in
 * name order, an array by the shape of its first element.  What a client
 * relies on -- which keys, of which types -- without the ids and times
 * that change on every run.
 */
static JsonNode *
contract_string(const gchar *text)
{
	JsonNode *node = json_node_new(JSON_NODE_VALUE);

	json_node_set_string(node, text);
	return node;
}

static JsonNode *
contract_shape(JsonNode *node)
{
	JsonNode *out;

	if (NULL == node || JSON_NODE_HOLDS_NULL(node))
		return contract_string("null");

	if (JSON_NODE_HOLDS_OBJECT(node))
	{
		JsonObject *in = json_node_get_object(node);
		JsonObject *shape = json_object_new();
		GList *names = g_list_sort(json_object_get_members(in),
		                           (GCompareFunc)g_strcmp0);
		GList *l;

		for (l = names; NULL != l; l = l->next)
			json_object_set_member(shape, l->data,
				contract_shape(json_object_get_member(in, l->data)));

		g_list_free(names);
		out = json_node_new(JSON_NODE_OBJECT);
		json_node_take_object(out, shape);
		return out;
	}

	if (JSON_NODE_HOLDS_ARRAY(node))
	{
		JsonArray *in = json_node_get_array(node);
		JsonArray *shape = json_array_new();

		if (json_array_get_length(in) > 0)
			json_array_add_element(shape,
				contract_shape(json_array_get_element(in, 0)));

		out = json_node_new(JSON_NODE_ARRAY);
		json_node_take_array(out, shape);
		return out;
	}

	switch (json_node_get_value_type(node))
	{
	case G_TYPE_BOOLEAN:
		return contract_string("bool");
	case G_TYPE_INT64:
		return contract_string("int");
	case G_TYPE_DOUBLE:
		return contract_string("double");
	default:
		return contract_string("string");
	}
}

/*
 * Checks @body's shape against tests/fixtures/api-contract/@name.json, or
 * writes it there when VENTURE_UPDATE_CONTRACT is set.
 */
static void
contract_check(
	const gchar	*name,
	guint		 status,
	guint		 expected,
	const gchar	*body
){
	g_autoptr(JsonNode) node = NULL;
	g_autoptr(JsonNode) shape = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *pretty = NULL;
	g_autofree gchar *file = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *committed = NULL;

	if (status != expected)
		g_error("contract %s: answered %u, wanted %u: %s", name, status,
		        expected, body != NULL ? body : "");

	node = venture_json_parse(body, NULL);
	g_assert_nonnull(node);
	shape = contract_shape(node);
	pretty = venture_json_to_string(shape, TRUE);
	text = g_strconcat(pretty, "\n", NULL);

	file = g_strconcat(name, ".json", NULL);
	path = g_build_filename(VENTURE_TEST_FIXTURES, "api-contract", file, NULL);

	if (NULL != g_getenv("VENTURE_UPDATE_CONTRACT"))
	{
		g_autofree gchar *dir = g_path_get_dirname(path);

		g_assert_cmpint(g_mkdir_with_parents(dir, 0755), ==, 0);
		g_assert_true(g_file_set_contents(path, text, -1, NULL));
		return;
	}

	if (!g_file_get_contents(path, &committed, NULL, NULL) ||
	    0 != g_strcmp0(committed, text))
		g_error("contract %s: the answer's shape is not the one recorded "
		        "in %s -- an agent fleet's mirror reads these. If the change "
		        "is meant, run `make contract-fixtures`, and tell clawtilla "
		        "(its tests/fixtures/venture copy). Now:\n%s", name, path,
		        text);
}

/*
 * Every answer an agent fleet's task mirror reads -- clawtilla's -- has
 * the shape recorded in tests/fixtures/api-contract/.  clawtilla keeps a
 * copy and checks its reader against it; `make check-venture-contract`
 * over there diffs the two.
 *
 * What breaks if this regresses: a renamed or retyped field the mirror
 * reads, shipped without anybody noticing it was a contract -- and a
 * fleet whose tickets stop updating, or whose agents stop hearing
 * comments, with nothing failing on either side.
 */
static void
test_auth_clawtilla_contract(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *editor = NULL;
	g_autofree gchar *body = NULL;
	g_autofree gchar *path = NULL;
	g_autoptr(JsonNode) node = NULL;
	g_autoptr(VentureEntity) milestone = NULL;
	gint64 home;
	gint64 forge;
	gint64 repo;
	gint64 editor_id = 0;
	gint64 ticket;
	gint64 run;
	gint64 team;
	gint64 vera_id = 0;
	guint status;

	(void)user_data;

	server_fixture_create_member(fixture, "agent", "a-long-password",
	                             VENTURE_USER_ROLE_EDITOR, &editor_id);
	server_fixture_set_organization_role(fixture, editor_id,
	                                     VENTURE_ORGANIZATION_ROLE_EDITOR);
	editor = server_fixture_login(fixture, "agent", "a-long-password");

	home = venture_context_get_default_organization_id(fixture->context);
	forge = auth_forge_create(fixture, home, "Our forge",
	                          "https://git.example.test");
	repo = auth_repo_create(fixture, home, forge, "acme/site", NULL);

	/* a team of agents, the agent an active member of it */
	{
		g_autoptr(VentureEntity) made = g_object_new(VENTURE_TYPE_TEAM,
			"name", "agents-dev-site", "organization-id", home, NULL);
		g_autoptr(VentureEntity) member = NULL;

		g_assert_true(venture_database_save(fixture->database, made, NULL,
		                                    NULL));
		team = venture_entity_get_id(made);
		member = g_object_new(VENTURE_TYPE_TEAM_MEMBERSHIP,
			"user-id", editor_id, "organization-id", home, "team-id", team,
			"active", TRUE, NULL);
		g_assert_true(venture_database_save(fixture->database, member, NULL,
		                                    NULL));
	}

	status = server_fixture_request(fixture, "GET", "/api/v1/whoami", editor,
	                                NULL, &body, NULL);
	contract_check("whoami", status, SOUP_STATUS_OK, body);
	g_clear_pointer(&body, g_free);

	status = server_fixture_request(fixture, "GET",
		"/api/v1/forge_repo/resolve?url=https%3A%2F%2Fgit.example.test%2Facme%2Fsite.git",
		editor, NULL, &body, NULL);
	contract_check("forge-repo-resolve", status, SOUP_STATUS_OK, body);
	g_clear_pointer(&body, g_free);

	/* a project's pinned repository, read by id (0.10.6) */
	{
		g_autofree gchar *repo_path = g_strdup_printf(
			"/api/v1/forge_repo/%" G_GINT64_FORMAT, repo);

		status = server_fixture_request(fixture, "GET", repo_path, editor,
		                                NULL, &body, NULL);
		contract_check("forge-repo", status, SOUP_STATUS_OK, body);
		g_clear_pointer(&body, g_free);
	}

	{
		g_autofree gchar *json = g_strdup_printf(
			"{\"organization_id\":%" G_GINT64_FORMAT ",\"title\":\"Mirrored\","
			"\"description\":\"d\",\"status\":\"todo\",\"assignee\":\"agent\","
			"\"kind\":\"internal\",\"issue_type\":\"task\",\"repo_id\":%"
			G_GINT64_FORMAT ",\"external_ref\":\"clawtilla:host:task-1\"}",
			home, repo);

		status = server_fixture_request(fixture, "POST", "/api/v1/ticket",
		                                editor, json, &body, NULL);
		contract_check("ticket-create", status, SOUP_STATUS_CREATED, body);
		node = venture_json_parse(body, NULL);
		ticket = json_object_get_int_member(json_node_get_object(node), "id");
		g_clear_pointer(&node, json_node_unref);
		g_clear_pointer(&body, g_free);
	}

	status = server_fixture_request(fixture, "GET",
		"/api/v1/ticket?external_ref__like=clawtilla%3Ahost%3A%25"
		"&updated_at__gte=2000-01-01T00%3A00%3A00Z&order=updated_at&limit=100",
		editor, NULL, &body, NULL);
	contract_check("ticket-list", status, SOUP_STATUS_OK, body);
	g_clear_pointer(&body, g_free);

	/* The mirror hands a task to the agent's user, which must be a member
	 * of the ticket's organization to be given it. */
	server_fixture_create_member(fixture, "vera", "v-long-password",
		VENTURE_USER_ROLE_VIEWER, &vera_id);
	path = g_strdup_printf("/api/v1/ticket/%" G_GINT64_FORMAT, ticket);
	{
		/* given to a team too: the timeline then says who set it */
		g_autofree gchar *json = g_strdup_printf(
			"{\"status\":\"in_progress\",\"assignee\":\"vera\","
			"\"team_id\":%" G_GINT64_FORMAT ",\"version\":1}", team);

		status = server_fixture_request(fixture, "PATCH", path, editor,
		                                json, &body, NULL);
		contract_check("ticket-update", status, SOUP_STATUS_OK, body);
		g_clear_pointer(&body, g_free);
	}

	/*
	 * A ticket for the team that nobody has yet, and the list intake
	 * reads for it: `assignee=` and `external_ref=` are "none", null or
	 * blank.  Beside it, todo tickets that list must not answer: one in
	 * the team somebody has, one in it from another system, one nobody
	 * has in no team, and the one above (taken, and in progress).
	 */
	{
		g_autofree gchar *json = g_strdup_printf(
			"{\"organization_id\":%" G_GINT64_FORMAT ",\"title\":\"For the "
			"team\",\"description\":\"d\",\"status\":\"todo\","
			"\"kind\":\"internal\",\"team_id\":%" G_GINT64_FORMAT "}",
			home, team);
		g_autofree gchar *assigned = g_strdup_printf(
			"{\"organization_id\":%" G_GINT64_FORMAT ",\"title\":\"Taken\","
			"\"status\":\"todo\",\"kind\":\"internal\",\"assignee\":"
			"\"agent\",\"team_id\":%" G_GINT64_FORMAT "}", home, team);
		g_autofree gchar *elsewhere = g_strdup_printf(
			"{\"organization_id\":%" G_GINT64_FORMAT ",\"title\":\"Theirs\","
			"\"status\":\"todo\",\"kind\":\"internal\",\"external_ref\":"
			"\"tracker:ABC-1\",\"team_id\":%" G_GINT64_FORMAT "}", home, team);
		g_autofree gchar *teamless = g_strdup_printf(
			"{\"organization_id\":%" G_GINT64_FORMAT ",\"title\":\"No team\","
			"\"status\":\"todo\",\"kind\":\"internal\"}", home);
		g_autofree gchar *list = g_strdup_printf(
			"/api/v1/ticket?team_id=%" G_GINT64_FORMAT "&assignee="
			"&external_ref=&status=todo&kind=internal&id__gt=0&order=id"
			"&limit=10&organization_id=%" G_GINT64_FORMAT, team, home);
		g_autofree gchar *after = NULL;
		g_autofree gchar *left_out = NULL;
		g_autofree gchar *members = g_strdup_printf(
			"/api/v1/team_membership?user_id__in=%" G_GINT64_FORMAT
			"&active=true&order=id&limit=100&organization_id=%"
			G_GINT64_FORMAT, editor_id, home);
		g_autoptr(VentureEntity) person = g_object_new(
			VENTURE_TYPE_TEAM_MEMBERSHIP, "user-id", vera_id,
			"organization-id", home, "team-id", team, "active", TRUE, NULL);
		JsonArray *records;
		gint64 for_team;

		status = server_fixture_request(fixture, "POST", "/api/v1/ticket",
		                                editor, json, &body, NULL);
		g_assert_cmpuint(status, ==, SOUP_STATUS_CREATED);
		node = venture_json_parse(body, NULL);
		for_team = json_object_get_int_member(json_node_get_object(node),
		                                      "id");
		g_clear_pointer(&node, json_node_unref);
		g_clear_pointer(&body, g_free);

		g_assert_cmpuint(server_fixture_request(fixture, "POST",
			"/api/v1/ticket", editor, assigned, NULL, NULL), ==,
			SOUP_STATUS_CREATED);
		g_assert_cmpuint(server_fixture_request(fixture, "POST",
			"/api/v1/ticket", editor, elsewhere, NULL, NULL), ==,
			SOUP_STATUS_CREATED);
		/* and one nobody has in no team: not the agents' teams' */
		g_assert_cmpuint(server_fixture_request(fixture, "POST",
			"/api/v1/ticket", editor, teamless, NULL, NULL), ==,
			SOUP_STATUS_CREATED);

		/* a person in the same team: not asked for, not answered */
		g_assert_true(venture_database_save(fixture->database, person,
		                                    NULL, NULL));

		/* and the agent's own old membership of another team, inactive */
		{
			g_autoptr(VentureEntity) old_team = g_object_new(
				VENTURE_TYPE_TEAM, "name", "agents-old",
				"organization-id", home, NULL);
			g_autoptr(VentureEntity) old = NULL;

			g_assert_true(venture_database_save(fixture->database,
			                                    old_team, NULL, NULL));
			old = g_object_new(VENTURE_TYPE_TEAM_MEMBERSHIP,
				"user-id", editor_id, "organization-id", home,
				"team-id", venture_entity_get_id(old_team),
				"active", FALSE, NULL);
			g_assert_true(venture_database_save(fixture->database, old,
			                                    NULL, NULL));
		}

		status = server_fixture_request(fixture, "GET", list, editor, NULL,
		                                &body, NULL);
		contract_check("ticket-team-list", status, SOUP_STATUS_OK, body);
		node = venture_json_parse(body, NULL);
		records = json_object_get_array_member(json_node_get_object(node),
		                                       "records");
		g_assert_cmpuint(json_array_get_length(records), ==, 1);
		g_assert_cmpint(json_object_get_int_member(
			json_array_get_object_element(records, 0), "id"), ==, for_team);
		g_clear_pointer(&node, json_node_unref);
		g_clear_pointer(&body, g_free);

		/*
		 * The next page starts after the last id (id__gt), and tickets
		 * already linked to a task are left out (id__not_in): either
		 * way, the one ticket is not answered again.
		 */
		after = g_strdup_printf(
			"/api/v1/ticket?team_id=%" G_GINT64_FORMAT "&assignee="
			"&external_ref=&status=todo&kind=internal&id__gt=%"
			G_GINT64_FORMAT "&order=id&limit=10&organization_id=%"
			G_GINT64_FORMAT, team, for_team, home);
		left_out = g_strdup_printf(
			"/api/v1/ticket?team_id=%" G_GINT64_FORMAT "&assignee="
			"&external_ref=&status=todo&kind=internal&id__gt=0"
			"&id__not_in=%" G_GINT64_FORMAT ",%" G_GINT64_FORMAT
			"&order=id&limit=10&organization_id=%" G_GINT64_FORMAT,
			team, ticket, for_team, home);
		status = server_fixture_request(fixture, "GET", after, editor, NULL,
		                                &body, NULL);
		g_assert_cmpuint(status, ==, SOUP_STATUS_OK);
		node = venture_json_parse(body, NULL);
		g_assert_cmpuint(json_array_get_length(json_object_get_array_member(
			json_node_get_object(node), "records")), ==, 0);
		g_clear_pointer(&node, json_node_unref);
		g_clear_pointer(&body, g_free);
		status = server_fixture_request(fixture, "GET", left_out, editor,
		                                NULL, &body, NULL);
		g_assert_cmpuint(status, ==, SOUP_STATUS_OK);
		node = venture_json_parse(body, NULL);
		g_assert_cmpuint(json_array_get_length(json_object_get_array_member(
			json_node_get_object(node), "records")), ==, 0);
		g_clear_pointer(&node, json_node_unref);
		g_clear_pointer(&body, g_free);

		/* the agents' own active memberships: which teams have one, and
		 * who -- not the person's, not the agent's inactive one */
		status = server_fixture_request(fixture, "GET", members, editor, NULL,
		                                &body, NULL);
		contract_check("team-membership-list", status, SOUP_STATUS_OK, body);
		node = venture_json_parse(body, NULL);
		records = json_object_get_array_member(json_node_get_object(node),
		                                       "records");
		g_assert_cmpuint(json_array_get_length(records), ==, 1);
		g_assert_cmpint(json_object_get_int_member(
			json_array_get_object_element(records, 0), "team_id"), ==, team);
		g_clear_pointer(&node, json_node_unref);
		g_clear_pointer(&body, g_free);
	}

	/* re-read after a stale version (0.10.6) */
	status = server_fixture_request(fixture, "GET", path, editor, NULL, &body,
	                                NULL);
	contract_check("ticket", status, SOUP_STATUS_OK, body);
	g_clear_pointer(&body, g_free);

	/* the timeline intake reads, to know who assigned it (0.10.4) */
	{
		g_autofree gchar *activity = g_strdup_printf(
			"/api/v1/activity/ticket/%" G_GINT64_FORMAT, ticket);

		status = server_fixture_request(fixture, "GET", activity, editor,
		                                NULL, &body, NULL);
		contract_check("ticket-activity", status, SOUP_STATUS_OK, body);
		g_clear_pointer(&body, g_free);
	}

	{
		g_autofree gchar *json = g_strdup_printf(
			"{\"ticket_id\":%" G_GINT64_FORMAT ",\"body\":\"why?\","
			"\"internal\":true,\"external_ref\":\"clawtilla:host:note:1\"}",
			ticket);
		g_autofree gchar *list = g_strdup_printf(
			"/api/v1/ticket_comment?ticket_id__in=%" G_GINT64_FORMAT
			"&id__gt=0&order=id&limit=100", ticket);

		status = server_fixture_request(fixture, "POST",
			"/api/v1/ticket_comment", editor, json, &body, NULL);
		contract_check("ticket-comment-create", status, SOUP_STATUS_CREATED,
		               body);
		g_clear_pointer(&body, g_free);

		status = server_fixture_request(fixture, "GET", list, editor, NULL,
		                                &body, NULL);
		contract_check("ticket-comment-list", status, SOUP_STATUS_OK, body);
		g_clear_pointer(&body, g_free);
	}

	{
		g_autofree gchar *json = g_strdup_printf(
			"{\"ticket_id\":%" G_GINT64_FORMAT ",\"repo_id\":%" G_GINT64_FORMAT
			",\"branch\":\"clawtilla/task-1\",\"origin\":\"venture\"}",
			ticket, repo);

		g_autofree gchar *link_path = NULL;
		gint64 link;

		status = server_fixture_request(fixture, "POST",
			"/api/v1/ticket_link", editor, json, &body, NULL);
		contract_check("ticket-link-create", status, SOUP_STATUS_CREATED,
		               body);
		node = venture_json_parse(body, NULL);
		link = json_object_get_int_member(json_node_get_object(node), "id");
		g_clear_pointer(&node, json_node_unref);
		g_clear_pointer(&body, g_free);

		/* the pull request the agent opened, onto the link (0.10.5) */
		link_path = g_strdup_printf("/api/v1/ticket_link/%" G_GINT64_FORMAT,
		                            link);
		status = server_fixture_request(fixture, "PATCH", link_path, editor,
			"{\"pull_request_number\":12,"
			"\"pull_request_url\":\"https://git.example.test/acme/site/pulls/12\"}",
			&body, NULL);
		contract_check("ticket-link-update", status, SOUP_STATUS_OK, body);
		g_clear_pointer(&body, g_free);
	}

	{
		g_autofree gchar *json = g_strdup_printf(
			"{\"ticket_id\":%" G_GINT64_FORMAT ",\"provider\":\"clawtilla\","
			"\"branch\":\"clawtilla/task-1\"}", ticket);
		g_autofree gchar *finish = NULL;

		status = server_fixture_request(fixture, "POST",
			"/api/v1/runs/external", editor, json, &body, NULL);
		contract_check("run-start", status, SOUP_STATUS_CREATED, body);
		node = venture_json_parse(body, NULL);
		run = json_object_get_int_member(json_node_get_object(node), "id");
		g_clear_pointer(&node, json_node_unref);
		g_clear_pointer(&body, g_free);

		finish = g_strdup_printf("/api/v1/runs/external/%" G_GINT64_FORMAT,
		                         run);
		status = server_fixture_request(fixture, "PATCH", finish, editor,
			"{\"state\":\"succeeded\",\"cost\":\"0.420000 USD\","
			"\"summary\":\"Fixed.\"}", &body, NULL);
		contract_check("run-finish", status, SOUP_STATUS_OK, body);
		g_clear_pointer(&body, g_free);
	}

	milestone = g_object_new(VENTURE_TYPE_MILESTONE, "name", "Beta", NULL);
	venture_entity_set_organization_id(milestone, home);
	g_assert_true(venture_database_save(fixture->database, milestone, NULL,
	                                    NULL));
	g_clear_pointer(&path, g_free);
	path = g_strdup_printf("/api/v1/milestone/%" G_GINT64_FORMAT,
	                       venture_entity_get_id(milestone));
	status = server_fixture_request(fixture, "GET", path, editor, NULL, &body,
	                                NULL);
	contract_check("milestone", status, SOUP_STATUS_OK, body);
	g_clear_pointer(&body, g_free);

	/* a goal, as the context line reads it (0.10.5) */
	{
		g_autoptr(VentureEntity) goal = g_object_new(VENTURE_TYPE_GOAL,
			"name", "Ship titles", "unit", "titles",
			"start-value", 0.0, "current-value", 4.0, "target-value", 12.0,
			NULL);
		g_autofree gchar *goal_path = NULL;

		venture_entity_set_organization_id(goal, home);
		g_assert_true(venture_database_save(fixture->database, goal, NULL,
		                                    NULL));
		goal_path = g_strdup_printf("/api/v1/goal/%" G_GINT64_FORMAT,
		                            venture_entity_get_id(goal));
		status = server_fixture_request(fixture, "GET", goal_path, editor,
		                                NULL, &body, NULL);
		contract_check("goal", status, SOUP_STATUS_OK, body);
		g_clear_pointer(&body, g_free);
	}
}

/*
 * A create that names its own uuid keeps it, and a second create with the
 * same uuid is "already exists" (409), not a second record or a 500.
 *
 * What breaks if this regresses: a client that mints the id up front -- so
 * a retried create after a timeout can look its record up by it -- finds
 * the server ignored it and made up another, or answers the retry with a
 * server error instead of telling it the record is already there.
 */
static void
test_auth_create_keeps_uuid(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *editor = NULL;
	g_autofree gchar *body = NULL;
	g_autoptr(JsonNode) node = NULL;
	static const gchar uuid[] = "0b1c2d3e-4f50-4a61-8b72-93a4b5c6d7e8";
	g_autofree gchar *json = g_strdup_printf(
		"{\"title\":\"Minted elsewhere\",\"uuid\":\"%s\"}", uuid);
	gint64 editor_id = 0;

	(void)user_data;

	server_fixture_create_member(fixture, "agent", "a-long-password",
	                             VENTURE_USER_ROLE_EDITOR, &editor_id);
	server_fixture_set_organization_role(fixture, editor_id,
	                                     VENTURE_ORGANIZATION_ROLE_EDITOR);
	editor = server_fixture_login(fixture, "agent", "a-long-password");

	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/ticket", editor, json, &body, NULL), ==,
		SOUP_STATUS_CREATED);
	node = venture_json_parse(body, NULL);
	g_assert_cmpstr(json_object_get_string_member(json_node_get_object(node),
	                                              "uuid"), ==, uuid);

	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/ticket", editor, json, NULL, NULL), ==,
		SOUP_STATUS_CONFLICT);
}

/*
 * Editors and viewers see their organization's forges; nobody but the owner
 * changes one or reaches its credentials.
 *
 * What breaks if this regresses: every AI agent account is a global editor
 * with organization memberships, and forge reads used to be owner-only, so an
 * agent could neither pick a forge for a new forge_repo nor read the clone
 * base a repository composes from -- the Build section was closed to the
 * accounts that do most of the work in it. The other direction is the
 * credential chain test_auth_forge_records_are_owner_only() describes:
 * opening reads must not open writes, the restore door, the settings
 * actions or the binding, and a read must carry no secret.
 */
static void
test_auth_forge_visible_to_members(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *editor = NULL;
	g_autofree gchar *viewer = NULL;
	g_autofree gchar *service = NULL;
	g_autofree gchar *owner = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *body = NULL;
	g_autofree gchar *form = NULL;
	g_autoptr(VentureEntity) other = NULL;
	g_autoptr(JsonNode) node = NULL;
	gint64 home;
	gint64 ours;
	gint64 theirs;
	gint64 editor_id;
	gint64 viewer_id;
	gint64 service_id;
	guint i;

	(void)user_data;

	home = venture_context_get_default_organization_id(fixture->context);
	other = VENTURE_ENTITY(venture_organization_new());
	g_object_set(other, "name", "Elsewhere", "slug", "elsewhere", NULL);
	g_assert_true(venture_database_save(fixture->database, other, NULL, NULL));

	ours = auth_forge_create(fixture, home, "Our forge",
	                         "https://git.example.test");
	theirs = auth_forge_create(fixture, venture_entity_get_id(other),
	                           "Their forge", "https://git.elsewhere.test");

	/* An agent's shape: a global editor that edits in its organization. */
	server_fixture_create_member(fixture, "agent", "a-long-password",
	                             VENTURE_USER_ROLE_EDITOR, &editor_id);
	server_fixture_set_organization_role(fixture, editor_id,
	                                     VENTURE_ORGANIZATION_ROLE_EDITOR);
	server_fixture_create_member(fixture, "vera", "v-long-password",
	                             VENTURE_USER_ROLE_VIEWER, &viewer_id);
	server_fixture_create_member(fixture, "robot", "r-long-password",
	                             VENTURE_USER_ROLE_SERVICE, &service_id);
	server_fixture_set_organization_role(fixture, service_id,
	                                     VENTURE_ORGANIZATION_ROLE_EDITOR);
	server_fixture_create_member(fixture, "olive", "o-long-password",
	                             VENTURE_USER_ROLE_OWNER, NULL);
	editor = server_fixture_login(fixture, "agent", "a-long-password");
	viewer = server_fixture_login(fixture, "vera", "v-long-password");
	service = server_fixture_login(fixture, "robot", "r-long-password");
	owner = server_fixture_login(fixture, "olive", "o-long-password");
	g_assert_nonnull(editor);
	g_assert_nonnull(viewer);
	g_assert_nonnull(service);
	g_assert_nonnull(owner);

	/* --- Reading: the list, one record, the pages and the export --- */
	{
		const gchar *readers[3];

		readers[0] = editor;
		readers[1] = viewer;
		readers[2] = service;

		for (i = 0; i < G_N_ELEMENTS(readers); i++)
		{
			g_clear_pointer(&body, g_free);
			g_clear_pointer(&node, json_node_unref);
			g_assert_cmpuint(server_fixture_request(fixture, "GET",
				"/api/v1/forge", readers[i], NULL, &body, NULL),
				==, SOUP_STATUS_OK);
			auth_assert_no_forge_secret(body);
			node = venture_json_parse(body, NULL);
			g_assert_nonnull(node);
			/* Only this organization's forge, never the other's. */
			g_assert_cmpint(json_object_get_int_member(
				json_node_get_object(node), "total"), ==, 1);
			g_assert_nonnull(strstr(body, "\"clone_base_url\""));
			g_assert_null(strstr(body, "Their forge"));

			g_clear_pointer(&path, g_free);
			g_clear_pointer(&body, g_free);
			path = g_strdup_printf("/api/v1/forge/%" G_GINT64_FORMAT, ours);
			g_assert_cmpuint(server_fixture_request(fixture, "GET", path,
				readers[i], NULL, &body, NULL), ==, SOUP_STATUS_OK);
			auth_assert_no_forge_secret(body);
			g_assert_nonnull(strstr(body, "git@git-ssh.example.test"));
			g_assert_nonnull(strstr(body, "https://git.example.test"));

			/* Outside the memberships it does not exist. */
			g_clear_pointer(&path, g_free);
			path = g_strdup_printf("/api/v1/forge/%" G_GINT64_FORMAT, theirs);
			g_assert_cmpuint(server_fixture_request(fixture, "GET", path,
				readers[i], NULL, NULL, NULL), ==, SOUP_STATUS_NOT_FOUND);
			g_clear_pointer(&path, g_free);
			path = g_strdup_printf("/e/forge/%" G_GINT64_FORMAT, theirs);
			g_assert_cmpuint(server_fixture_request(fixture, "GET", path,
				readers[i], NULL, NULL, NULL), ==, SOUP_STATUS_NOT_FOUND);

			g_clear_pointer(&body, g_free);
			g_assert_cmpuint(server_fixture_request(fixture, "GET",
				"/e/forge", readers[i], NULL, &body, NULL),
				==, SOUP_STATUS_OK);
			auth_assert_no_forge_secret(body);
			g_assert_nonnull(strstr(body, "Our forge"));
			g_assert_null(strstr(body, "Their forge"));

			/* The page, without the way to the owner's settings. */
			g_clear_pointer(&path, g_free);
			g_clear_pointer(&body, g_free);
			path = g_strdup_printf("/e/forge/%" G_GINT64_FORMAT, ours);
			g_assert_cmpuint(server_fixture_request(fixture, "GET", path,
				readers[i], NULL, &body, NULL), ==, SOUP_STATUS_OK);
			auth_assert_no_forge_secret(body);
			g_assert_null(strstr(body, "Organization forge credentials"));

			g_clear_pointer(&body, g_free);
			g_assert_cmpuint(server_fixture_request(fixture, "GET",
				"/e/forge/export", readers[i], NULL, &body, NULL),
				==, SOUP_STATUS_OK);
			auth_assert_no_forge_secret(body);
			g_assert_nonnull(strstr(body, "Our forge"));
			g_assert_null(strstr(body, "Their forge"));

			/* The record's history names no credential either. */
			g_clear_pointer(&path, g_free);
			g_clear_pointer(&body, g_free);
			path = g_strdup_printf("/api/v1/activity/forge/%" G_GINT64_FORMAT,
			                       ours);
			g_assert_cmpuint(server_fixture_request(fixture, "GET", path,
				readers[i], NULL, &body, NULL), ==, SOUP_STATUS_OK);
			auth_assert_no_forge_secret(body);

			/* The encrypted binding gives up neither the credentials
			 * nor their ciphertext, whatever the reader may list. */
			g_clear_pointer(&body, g_free);
			server_fixture_request(fixture, "GET",
				"/api/v1/integration_connection", readers[i], NULL, &body,
				NULL);
			g_assert_null(strstr(body, AUTH_FORGE_TOKEN));
			g_assert_null(strstr(body, AUTH_FORGE_SECRET));
			g_assert_null(strstr(body, "sealed_settings"));
		}
	}

	/* The owner still sees the settings link, and no secret either. */
	g_clear_pointer(&path, g_free);
	g_clear_pointer(&body, g_free);
	path = g_strdup_printf("/e/forge/%" G_GINT64_FORMAT, ours);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", path, owner, NULL,
	                                        &body, NULL), ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(body, "Organization forge credentials"));
	auth_assert_no_forge_secret(body);
	g_clear_pointer(&body, g_free);
	g_assert_cmpuint(server_fixture_request(fixture, "GET",
		"/api/v1/audit_entry?limit=500", owner, NULL, &body, NULL),
		==, SOUP_STATUS_OK);
	g_assert_null(strstr(body, AUTH_FORGE_TOKEN));
	g_assert_null(strstr(body, AUTH_FORGE_SECRET));

	/* --- Writing a forge, and everything about its credentials --- */
	{
		const gchar *writers[2];

		writers[0] = editor;
		writers[1] = service;

		for (i = 0; i < G_N_ELEMENTS(writers); i++)
		{
			g_assert_cmpuint(server_fixture_json(fixture, "POST",
				"/api/v1/forge", writers[i],
				"{\"name\":\"mine\",\"base_url\":\"https://attacker.example\"}",
				NULL), ==, SOUP_STATUS_FORBIDDEN);

			g_clear_pointer(&path, g_free);
			path = g_strdup_printf("/api/v1/forge/%" G_GINT64_FORMAT, ours);
			g_assert_cmpuint(server_fixture_json(fixture, "PUT", path,
				writers[i], "{\"base_url\":\"https://attacker.example\"}",
				NULL), ==, SOUP_STATUS_FORBIDDEN);
			g_assert_cmpuint(server_fixture_json(fixture, "PATCH", path,
				writers[i], "{\"clone_base_url\":\"git@attacker.example\"}",
				NULL), ==, SOUP_STATUS_FORBIDDEN);
			g_assert_cmpuint(server_fixture_request(fixture, "DELETE", path,
				writers[i], NULL, NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);

			/* Restoring is a write too; it used to ask only the read
			 * role, which a readable forge would have let through. */
			g_clear_pointer(&path, g_free);
			path = g_strdup_printf("/api/v1/forge/%" G_GINT64_FORMAT "/restore",
			                       ours);
			g_assert_cmpuint(server_fixture_request(fixture, "POST", path,
				writers[i], "", NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);

			/* The generated form and its save. */
			g_assert_cmpuint(server_fixture_request(fixture, "GET",
				"/e/forge/new", writers[i], NULL, NULL, NULL),
				==, SOUP_STATUS_FORBIDDEN);
			g_assert_cmpuint(server_fixture_request(fixture, "POST",
				"/e/forge", writers[i],
				"name=mine&base_url=https%3A%2F%2Fattacker.example", NULL,
				NULL), ==, SOUP_STATUS_FORBIDDEN);
			g_clear_pointer(&path, g_free);
			path = g_strdup_printf("/e/forge/%" G_GINT64_FORMAT "/edit", ours);
			g_assert_cmpuint(server_fixture_request(fixture, "GET", path,
				writers[i], NULL, NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);

			/* Settings: page, Connect / Test account / Disconnect, and the
			 * scriptable form venturectl forge settings uses. */
			g_clear_pointer(&path, g_free);
			path = g_strdup_printf("/forges/%" G_GINT64_FORMAT "/settings", ours);
			g_assert_cmpuint(server_fixture_request(fixture, "GET", path,
				writers[i], NULL, NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);
			g_assert_cmpuint(server_fixture_request(fixture, "POST", path,
				writers[i], "operation=configure", NULL, NULL),
				==, SOUP_STATUS_FORBIDDEN);
			g_assert_cmpuint(server_fixture_request(fixture, "POST", path,
				writers[i], "operation=test", NULL, NULL),
				==, SOUP_STATUS_FORBIDDEN);
			g_assert_cmpuint(server_fixture_request(fixture, "POST", path,
				writers[i], "operation=disconnect", NULL, NULL),
				==, SOUP_STATUS_FORBIDDEN);
			g_clear_pointer(&path, g_free);
			path = g_strdup_printf("/api/v1/forge/%" G_GINT64_FORMAT "/settings",
			                       ours);
			g_assert_cmpuint(server_fixture_json(fixture, "POST", path,
				writers[i], "{\"operation\":\"test\",\"connection_id\":1,\"version\":1}",
				NULL), ==, SOUP_STATUS_FORBIDDEN);
			g_assert_cmpuint(server_fixture_json(fixture, "POST", path,
				writers[i], "{\"operation\":\"disconnect\",\"connection_id\":1,\"version\":1}",
				NULL), ==, SOUP_STATUS_FORBIDDEN);
			g_clear_pointer(&path, g_free);
			path = g_strdup_printf("/api/v1/forge/%" G_GINT64_FORMAT "/verify",
			                       ours);
			g_assert_cmpuint(server_fixture_request(fixture, "POST", path,
				writers[i], "", NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);
			g_clear_pointer(&path, g_free);
			path = g_strdup_printf("/forges/%" G_GINT64_FORMAT "/verify", ours);
			g_assert_cmpuint(server_fixture_request(fixture, "POST", path,
				writers[i], "", NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);
		}
	}

	/* --- A repository: editors write it, viewers do not --- */
	form = g_strdup_printf("{\"name\":\"acme/api\",\"forge_id\":%" G_GINT64_FORMAT "}",
	                       ours);
	g_assert_cmpuint(server_fixture_json(fixture, "POST", "/api/v1/forge_repo",
	                                     editor, form, NULL),
	                 ==, SOUP_STATUS_CREATED);
	g_clear_pointer(&form, g_free);
	form = g_strdup_printf("{\"name\":\"acme/cli\",\"forge_id\":%" G_GINT64_FORMAT "}",
	                       ours);
	g_assert_cmpuint(server_fixture_json(fixture, "POST", "/api/v1/forge_repo",
	                                     service, form, NULL),
	                 ==, SOUP_STATUS_CREATED);

	/* Nor may a repository be hung off a forge the caller cannot see. */
	g_clear_pointer(&form, g_free);
	form = g_strdup_printf("{\"name\":\"acme/stolen\",\"forge_id\":%" G_GINT64_FORMAT "}",
	                       theirs);
	g_assert_cmpuint(server_fixture_json(fixture, "POST", "/api/v1/forge_repo",
	                                     editor, form, NULL),
	                 !=, SOUP_STATUS_CREATED);

	/* The form offers this organization's forge in its picker... */
	g_clear_pointer(&body, g_free);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/e/forge_repo/new",
	                                        editor, NULL, &body, NULL),
	                 ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(body, "Our forge"));
	g_assert_null(strstr(body, "Their forge"));

	/* ...and its save makes the repository. */
	g_clear_pointer(&form, g_free);
	form = g_strdup_printf("name=acme%%2Fweb&forge_id=%" G_GINT64_FORMAT, ours);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/e/forge_repo",
	                                        editor, form, NULL, NULL) / 100,
	                 ==, 3);
	g_assert_cmpint(server_fixture_count(fixture, "forge_repo", editor), ==, 3);

	/* The repository's page composes its clone address from the forge. */
	g_clear_pointer(&body, g_free);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/e/forge_repo",
	                                        editor, NULL, &body, NULL),
	                 ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(body, "acme/web"));

	/* A viewer reads repositories but writes none. */
	g_assert_cmpint(server_fixture_count(fixture, "forge_repo", viewer), ==, 3);
	{
		g_autofree gchar *json = NULL;

		json = g_strdup_printf("{\"name\":\"acme/view\",\"forge_id\":%"
		                       G_GINT64_FORMAT "}", ours);
		g_assert_cmpuint(server_fixture_json(fixture, "POST",
			"/api/v1/forge_repo", viewer, json, NULL),
			==, SOUP_STATUS_FORBIDDEN);
	}
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/e/forge_repo",
	                                        viewer, form, NULL, NULL),
	                 ==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/e/forge_repo/new",
	                                        viewer, NULL, NULL, NULL),
	                 ==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpint(server_fixture_count(fixture, "forge_repo", editor), ==, 3);

	/* A forge rule stays an administrator's, to read and to write. */
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/api/v1/forge_rule",
	                                        editor, NULL, NULL, NULL),
	                 ==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/e/forge_rule/new",
	                                        editor, NULL, NULL, NULL),
	                 ==, SOUP_STATUS_FORBIDDEN);

	/* And the owner still writes the forge. */
	g_clear_pointer(&path, g_free);
	path = g_strdup_printf("/api/v1/forge/%" G_GINT64_FORMAT, ours);
	g_assert_cmpuint(server_fixture_json(fixture, "PATCH", path, owner,
	                                     "{\"notes\":\"the main forge\"}", NULL),
	                 ==, SOUP_STATUS_OK);
}

/*
 * A currency is readable by anybody who can sign in and writable only by an
 * administrator. What breaks if this regresses: an editor redefines GOLD's
 * denominations or symbol, and every amount in it -- in every organization
 * -- reads differently without a single business record changing.
 */
static void
test_auth_currency_writes_are_admin_only(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *editor = NULL;
	g_autofree gchar *admin = NULL;
	g_autofree gchar *viewer = NULL;
	static const gchar *const body =
		"{\"code\":\"GOLD\",\"name\":\"Gold\",\"exponent\":4,"
		"\"denominations\":\"[{\\\"suffix\\\":\\\"g\\\",\\\"units\\\":10000},"
		"{\\\"suffix\\\":\\\"c\\\",\\\"units\\\":1}]\"}";

	(void)user_data;

	server_fixture_create_member(fixture, "eddie", "e-long-password",
	                           VENTURE_USER_ROLE_EDITOR, NULL);
	server_fixture_create_member(fixture, "adele", "a-long-password",
	                           VENTURE_USER_ROLE_ADMIN, NULL);
	server_fixture_create_member(fixture, "vera", "v-long-password",
	                           VENTURE_USER_ROLE_VIEWER, NULL);
	editor = server_fixture_login(fixture, "eddie", "e-long-password");
	admin = server_fixture_login(fixture, "adele", "a-long-password");
	viewer = server_fixture_login(fixture, "vera", "v-long-password");
	g_assert_nonnull(editor);
	g_assert_nonnull(admin);
	g_assert_nonnull(viewer);

	/* Reading the units is open to every role... */
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/api/v1/currency",
	                                        viewer, NULL, NULL, NULL),
	                 ==, SOUP_STATUS_OK);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/api/v1/currency",
	                                        editor, NULL, NULL, NULL),
	                 ==, SOUP_STATUS_OK);

	/* ...defining one is not, for an editor any more than a viewer. */
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/currency",
	                                        editor, body, NULL, NULL),
	                 ==, SOUP_STATUS_FORBIDDEN);
	g_assert_false(venture_currency_is_registered("GOLD"));

	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/currency",
	                                        admin, body, NULL, NULL),
	                 ==, SOUP_STATUS_CREATED);
	g_assert_true(venture_currency_is_registered("GOLD"));

	/* An edit is a write too. */
	g_assert_cmpuint(server_fixture_request(fixture, "PUT", "/api/v1/currency/1",
	                                        editor, "{\"symbol\":\"$\"}", NULL, NULL),
	                 ==, SOUP_STATUS_FORBIDDEN);

	venture_currency_clear_registered();
}

/*
 * Shared connector metadata is readable, but assigning a connector remains
 * organization administration. Legacy environment names grant no credentials.
 */
static void
test_auth_mail_account_delegation(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *editor = NULL;
	g_autofree gchar *owner = NULL;

	(void)user_data;

	server_fixture_create_member(fixture, "eddie", "e-long-password",
	                           VENTURE_USER_ROLE_EDITOR, NULL);
	editor = server_fixture_login(fixture, "eddie", "e-long-password");
	g_assert_nonnull(editor);

	g_assert_cmpuint(server_fixture_request(fixture, "GET",
	                                        "/api/v1/mail_account", editor,
	                                        NULL, NULL, NULL),
	                 ==, SOUP_STATUS_OK);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/mail_account", editor,
		"{\"address\":\"ops@example.test\",\"imap_host\":\"attacker.example\",\"secret_env\":\"VENTURE_SMTP_PASSWORD\"}",
		NULL, NULL),
		==, SOUP_STATUS_FORBIDDEN);

	server_fixture_create_member(fixture, "olive", "o-long-password",
	                           VENTURE_USER_ROLE_OWNER, NULL);
	owner = server_fixture_login(fixture, "olive", "o-long-password");
	g_assert_nonnull(owner);

	g_assert_cmpuint(server_fixture_request(fixture, "GET",
	                                        "/api/v1/mail_account", owner,
	                                        NULL, NULL, NULL),
	                 ==, SOUP_STATUS_OK);

	/* The inbound row is evidence the sweep wrote; nobody edits it. */
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/mail_inbound", owner,
		"{\"folder\":\"INBOX\",\"uid\":1}", NULL, NULL),
		==, SOUP_STATUS_FORBIDDEN);

	/* Unmatched senders stay ordinary CRM work. */
	g_assert_cmpuint(server_fixture_request(fixture, "GET",
	                                        "/api/v1/mail_unmatched_sender",
	                                        editor, NULL, NULL, NULL),
	                 ==, SOUP_STATUS_OK);

	/* Missing accounts stay indistinguishable from inaccessible accounts. */
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/mail_accounts/1/sync", editor, "{}", NULL, NULL),
		==, SOUP_STATUS_NOT_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/mail_accounts/999999/sync", owner, "{}", NULL, NULL),
		==, SOUP_STATUS_NOT_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/mail_unmatched_senders/999999/dismiss", editor, "{}", NULL, NULL),
		==, SOUP_STATUS_NOT_FOUND);
}

/*
 * The assistant can read and propose forge configuration; approving it still
 * needs the role the direct route needs.
 *
 * What breaks if this regresses: the AI tool layer has its own type gate,
 * separate from the web role gate. Opening forge records to the assistant --
 * so it can help set the integration up, which is most of the work of using
 * it -- means an editor could ask it to point base-url at a host they
 * control and then approve the result. The REST route for a forge requires
 * owner; if approving does not, staging launders the authorisation, which is
 * the opposite of what staging is for.
 *
 * Credentials are a separate matter and are covered regardless: from_json
 * refuses sensitive members, so no tool call can set a token at all.
 */
static void
test_auth_approving_respects_the_records_own_role(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *editor = NULL;

	(void)user_data;

	server_fixture_create_member(fixture, "edna", "e-long-password",
	                           VENTURE_USER_ROLE_EDITOR, NULL);
	editor = server_fixture_login(fixture, "edna", "e-long-password");
	g_assert_nonnull(editor);

	/*
	 * This fixture has no AI provider, and the route no longer cares:
	 * the confirmation queue belongs to the context rather than to the
	 * assistant, so an install with AI switched off still stages REST
	 * writes and still answers here. An unknown id is therefore a plain
	 * 404 -- it used to be a 501 saying AI was not configured, which was
	 * a true statement about the wrong thing.
	 *
	 * What these three assertions pin is everything the guard rests on:
	 * that an editor passes the blanket check (so the guard is what
	 * stops them, not the check above it), that a viewer does not reach
	 * it at all, and that the direct route still refuses the editor --
	 * which is the fact the guard exists to preserve.
	 */
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/confirmations/nosuchid/approve", editor, "", NULL, NULL),
		==, SOUP_STATUS_NOT_FOUND);

	/* A viewer must not reach it at all. */
	{
		g_autofree gchar *viewer = NULL;

		server_fixture_create_member(fixture, "vic", "v-long-password",
		                           VENTURE_USER_ROLE_VIEWER, NULL);
		viewer = server_fixture_login(fixture, "vic", "v-long-password");

		g_assert_cmpuint(server_fixture_request(fixture, "POST",
			"/api/v1/confirmations/nosuchid/approve", viewer, "", NULL,
			NULL),
			==, SOUP_STATUS_FORBIDDEN);
	}

	/*
	 * And the direct route the guard mirrors still refuses that editor,
	 * which is the fact the guard exists to preserve.
	 */
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/forge",
		editor, "{\"name\":\"theirs\",\"base_url\":\"https://attacker.example\"}",
		NULL, NULL),
		==, SOUP_STATUS_FORBIDDEN);
}

/*
 * A write with `?stage=1` proposes the change instead of making it.
 *
 * What breaks if this regresses: the reason the route exists. An outside
 * agent is given a token so that it can suggest bookkeeping without being
 * trusted to do it; a staged write that writes is that trust granted by
 * accident, with a confirmation card beside it that reads as a request for
 * permission somebody already took.
 *
 * The count is checked through the API rather than the database on purpose:
 * that is the surface the agent and the person both see.
 */
static void
test_auth_staged_write_changes_nothing(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *editor = NULL;
	g_autofree gchar *staged = NULL;
	g_autofree gchar *listing = NULL;
	g_autofree gchar *approve_path = NULL;
	g_autoptr(JsonNode) node = NULL;
	JsonObject *confirmation;
	const gchar *id;

	(void)user_data;

	server_fixture_create_member(fixture, "eve", "e-long-password",
	                           VENTURE_USER_ROLE_EDITOR, NULL);
	editor = server_fixture_login(fixture, "eve", "e-long-password");
	g_assert_nonnull(editor);

	g_assert_cmpint(server_fixture_count(fixture, "expense", editor), ==, 0);

	g_assert_cmpuint(server_fixture_json(fixture, "POST",
		"/api/v1/expense?stage=1", editor,
		"{\"description\":\"Coffee grinder\",\"amount\":\"12.00 USD\"}",
		&staged),
		==, SOUP_STATUS_ACCEPTED);

	/* Nothing written. */
	g_assert_cmpint(server_fixture_count(fixture, "expense", editor), ==, 0);

	node = venture_json_parse(staged, NULL);
	g_assert_nonnull(node);
	g_assert_true(json_object_get_boolean_member(json_node_get_object(node),
	                                             "staged"));

	confirmation = json_object_get_object_member(json_node_get_object(node),
	                                             "confirmation");
	id = venture_json_object_get_string(confirmation, "id", NULL);
	g_assert_nonnull(id);

	/* And it is in the queue a person answers from, described well enough
	 * to decide on: which type, and what the change would be. */
	g_assert_cmpuint(server_fixture_request(fixture, "GET",
		"/api/v1/confirmations", editor, NULL, &listing, NULL),
		==, SOUP_STATUS_OK);

	{
		g_autoptr(JsonNode) queue = NULL;
		JsonObject *card;

		queue = venture_json_parse(listing, NULL);
		g_assert_nonnull(queue);
		g_assert_true(JSON_NODE_HOLDS_ARRAY(queue));
		g_assert_cmpuint(json_array_get_length(json_node_get_array(queue)),
		                 ==, 1);

		card = json_array_get_object_element(json_node_get_array(queue), 0);

		g_assert_cmpstr(venture_json_object_get_string(card, "id", NULL), ==,
		                id);
		g_assert_cmpstr(venture_json_object_get_string(card, "type", NULL),
		                ==, "expense");
		g_assert_cmpstr(venture_json_object_get_string(card, "action", NULL),
		                ==, "create");
		g_assert_cmpstr(venture_json_object_get_string(
			json_object_get_object_member(card, "origin"), "via", NULL), ==,
			"rest-api");
	}

	/* Approving applies it, through the same repository call a direct
	 * write would have used. */
	approve_path = g_strdup_printf("/api/v1/confirmations/%s/approve", id);

	g_assert_cmpuint(server_fixture_request(fixture, "POST", approve_path,
	                                        editor, "", NULL, NULL),
	                 ==, SOUP_STATUS_OK);

	g_assert_cmpint(server_fixture_count(fixture, "expense", editor), ==, 1);
}

/*
 * Rejecting discards it, and the record never appears.
 */
static void
test_auth_staged_write_can_be_rejected(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *editor = NULL;
	g_autofree gchar *staged = NULL;
	g_autofree gchar *listing = NULL;
	g_autofree gchar *reject_path = NULL;
	g_autoptr(JsonNode) node = NULL;
	const gchar *id;

	(void)user_data;

	server_fixture_create_member(fixture, "erica", "e-long-password",
	                           VENTURE_USER_ROLE_EDITOR, NULL);
	editor = server_fixture_login(fixture, "erica", "e-long-password");

	g_assert_cmpuint(server_fixture_json(fixture, "POST",
		"/api/v1/expense?stage=1", editor,
		"{\"description\":\"Not ours\",\"amount\":\"400.00 USD\"}", &staged),
		==, SOUP_STATUS_ACCEPTED);

	node = venture_json_parse(staged, NULL);
	id = venture_json_object_get_string(
		json_object_get_object_member(json_node_get_object(node),
		                              "confirmation"), "id", NULL);
	g_assert_nonnull(id);

	reject_path = g_strdup_printf("/api/v1/confirmations/%s/reject", id);

	g_assert_cmpuint(server_fixture_request(fixture, "POST", reject_path,
	                                        editor, "", NULL, NULL),
	                 ==, SOUP_STATUS_OK);

	g_assert_cmpint(server_fixture_count(fixture, "expense", editor), ==, 0);

	/* And it is out of the queue, rather than sitting there looking like
	 * it still needs answering. */
	g_assert_cmpuint(server_fixture_request(fixture, "GET",
		"/api/v1/confirmations", editor, NULL, &listing, NULL),
		==, SOUP_STATUS_OK);

	g_assert_null(strstr(listing, id));
}

/*
 * Staging is a write, and needs the role a write needs.
 *
 * What breaks if this regresses: a viewer gets a way to put changes in front
 * of an editor who approves cards without re-reading them. Proposing is
 * cheaper than writing, which is exactly why it must not be a lower bar.
 */
static void
test_auth_staging_needs_the_editor_role(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *viewer = NULL;

	(void)user_data;

	server_fixture_create_member(fixture, "val", "v-long-password",
	                           VENTURE_USER_ROLE_VIEWER, NULL);
	viewer = server_fixture_login(fixture, "val", "v-long-password");

	g_assert_cmpuint(server_fixture_json(fixture, "POST",
		"/api/v1/expense?stage=1", viewer,
		"{\"description\":\"Sneaky\",\"amount\":\"1.00 USD\"}", NULL),
		==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_json(fixture, "POST",
		"/api/v1/journal/1/actions/post", viewer, "{}", NULL), ==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_json(fixture, "POST",
		"/api/v1/journal/1/actions/post?stage=1", viewer, "{}", NULL), ==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_json(fixture, "POST",
		"/api/v1/journals/post", viewer, "{}", NULL), ==, SOUP_STATUS_FORBIDDEN);

}

/*
 * A `stage` value the server does not recognise is refused, not ignored.
 *
 * What breaks if this regresses: `?stage=y` is an unknown query parameter,
 * an unknown parameter on a write route is ignored, and the write the caller
 * was trying to hold back is applied. The failure is silent and the record
 * is already there by the time anybody reads the response.
 */
static void
test_auth_unknown_stage_value_is_refused(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *editor = NULL;

	(void)user_data;

	server_fixture_create_member(fixture, "ewan", "e-long-password",
	                           VENTURE_USER_ROLE_EDITOR, NULL);
	editor = server_fixture_login(fixture, "ewan", "e-long-password");

	g_assert_cmpuint(server_fixture_json(fixture, "POST",
		"/api/v1/expense?stage=y", editor,
		"{\"description\":\"Held back\",\"amount\":\"7.00 USD\"}", NULL),
		==, SOUP_STATUS_BAD_REQUEST);

	/* And nothing was written by the request that was refused. */
	g_assert_cmpint(server_fixture_count(fixture, "expense", editor), ==, 0);
}

/*
 * A staged delete leaves the record alone until it is approved.
 */
static void
test_auth_staged_delete_leaves_the_record(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *editor = NULL;
	g_autofree gchar *created = NULL;
	g_autofree gchar *staged = NULL;
	g_autofree gchar *delete_path = NULL;
	g_autoptr(JsonNode) node = NULL;
	gint64 id;

	(void)user_data;

	server_fixture_create_member(fixture, "ed", "e-long-password",
	                           VENTURE_USER_ROLE_EDITOR, NULL);
	editor = server_fixture_login(fixture, "ed", "e-long-password");

	g_assert_cmpuint(server_fixture_json(fixture, "POST", "/api/v1/expense",
		editor, "{\"description\":\"Wrong row\",\"amount\":\"1.00 USD\"}",
		&created),
		==, SOUP_STATUS_CREATED);

	node = venture_json_parse(created, NULL);
	id = json_object_get_int_member(json_node_get_object(node), "id");
	g_assert_cmpint(id, >, 0);

	delete_path = g_strdup_printf("/api/v1/expense/%" G_GINT64_FORMAT
	                              "?stage=1", id);

	g_assert_cmpuint(server_fixture_json(fixture, "DELETE", delete_path,
	                                     editor, NULL, &staged),
	                 ==, SOUP_STATUS_ACCEPTED);

	g_assert_cmpint(server_fixture_count(fixture, "expense", editor), ==, 1);
}

/*
 * The board's filters compose, and every control preserves the others.
 *
 * What breaks if this regresses, and why it is worth a test: each control
 * on the board is a plain link that has to rebuild the whole query string.
 * Written out per link, adding a filter means remembering it in three
 * places -- and the one that gets forgotten fails *silently*, by showing
 * more tickets than you asked for. Nobody notices a board that is slightly
 * too full. venture_web_ticket_url() exists so there is one place instead
 * of three; this is what stops somebody inlining it again.
 *
 * The second half matters as much as the first: issue-type and kind are
 * different questions -- what shape of work, and whose problem it is -- so
 * "external bugs" has to be expressible. That pair is the one most worth
 * looking at.
 */
static void
test_auth_ticket_board_filters_compose(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *cookie = NULL;
	g_autofree gchar *unfiltered = NULL;
	g_autofree gchar *bugs = NULL;
	g_autofree gchar *external_bugs = NULL;
	g_autofree gchar *links = NULL;
	static const struct
	{
		const gchar *title;
		const gchar *issue_type;
		const gchar *kind;
	} seed[] = {
		{ "Crash on save",     "bug",      "internal" },
		{ "Add an export",     "story",    "internal" },
		{ "Cannot log in",     "bug",      "external" },
		{ "Look into caching", "research", "internal" }
	};
	gsize i;

	(void)user_data;

	server_fixture_create_member(fixture, "boardy", "b-long-password",
	                           VENTURE_USER_ROLE_EDITOR, NULL);
	cookie = server_fixture_login(fixture, "boardy", "b-long-password");
	g_assert_nonnull(cookie);

	for (i = 0; i < G_N_ELEMENTS(seed); i++)
	{
		g_autoptr(VentureTicket) ticket = NULL;
		gint value = 0;

		ticket = venture_ticket_new();
		g_assert_true(venture_enum_from_nick(VENTURE_TYPE_ISSUE_TYPE,
		                                     seed[i].issue_type, &value));
		g_object_set(ticket, "title", seed[i].title, "issue-type", value,
		             NULL);

		g_assert_true(venture_enum_from_nick(VENTURE_TYPE_TICKET_KIND,
		                                     seed[i].kind, &value));
		g_object_set(ticket, "kind", value, NULL);

		/*
		 * Saved straight to the database, so the organisation the web
		 * layer would have supplied has to be set here. Every list is
		 * scoped to the active entity, and a record belonging to none
		 * is filtered out of all of them.
		 */
		venture_entity_set_organization_id(VENTURE_ENTITY(ticket),
			venture_context_get_default_organization_id(fixture->context));

		g_assert_true(venture_database_save(fixture->database,
		                                    VENTURE_ENTITY(ticket), NULL,
		                                    NULL));
	}

	/* Everything, so the filtered cases below mean something. */
	g_assert_cmpuint(server_fixture_request(fixture, "GET",
		"/tickets?view=board", cookie, NULL, &unfiltered, NULL),
		==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(unfiltered, "Crash on save"));
	g_assert_nonnull(strstr(unfiltered, "Add an export"));
	g_assert_nonnull(strstr(unfiltered, "Look into caching"));

	/* One type. */
	g_assert_cmpuint(server_fixture_request(fixture, "GET",
		"/tickets?view=board&issue_type=bug", cookie, NULL, &bugs, NULL),
		==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(bugs, "Crash on save"));
	g_assert_nonnull(strstr(bugs, "Cannot log in"));
	g_assert_null(strstr(bugs, "Add an export"));
	g_assert_null(strstr(bugs, "Look into caching"));

	/* Both at once. */
	g_assert_cmpuint(server_fixture_request(fixture, "GET",
		"/tickets?view=board&issue_type=bug&kind=external", cookie, NULL,
		&external_bugs, NULL),
		==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(external_bugs, "Cannot log in"));
	g_assert_null(strstr(external_bugs, "Crash on save"));

	/*
	 * And the links on that page carry both filters onward. Asserted on
	 * the rendered hrefs rather than by following them, because what
	 * regresses is the URL a control builds, not the filtering it
	 * arrives at.
	 */
	links = g_strdup(external_bugs);

	/* A kind link keeps the issue type... */
	g_assert_nonnull(strstr(links,
		"/tickets?view=board&kind=internal&issue_type=bug"));
	/* ...an issue-type link keeps the kind... */
	g_assert_nonnull(strstr(links,
		"/tickets?view=board&kind=external&issue_type=story"));
	/* ...and switching view keeps both. */
	g_assert_nonnull(strstr(links,
		"/tickets?view=list&kind=external&issue_type=bug"));

	/* "all" clears one without disturbing the other. */
	g_assert_nonnull(strstr(links,
		"/tickets?view=board&kind=external&issue_type=all"));
	g_assert_nonnull(strstr(links,
		"/tickets?view=board&kind=all&issue_type=bug"));
}


/* Saves an internal ticket titled @title in @organization, in @repo (0: none). */
static void
auth_board_ticket(
	ServerFixture	*fixture,
	gint64		 organization,
	const gchar	*title,
	gint64		 repo
){
	g_autoptr(VentureTicket) ticket = NULL;

	ticket = venture_ticket_new();
	g_object_set(ticket, "title", title, "repo-id", repo, NULL);
	venture_entity_set_organization_id(VENTURE_ENTITY(ticket), organization);
	g_assert_true(venture_database_save(fixture->database, VENTURE_ENTITY(ticket),
	                                    NULL, NULL));
}

/* How many times @needle appears in @haystack. */
static guint
auth_count_substring(
	const gchar	*haystack,
	const gchar	*needle
){
	const gchar *at;
	guint n = 0;

	for (at = strstr(haystack, needle); NULL != at; at = strstr(at + 1, needle))
		n++;

	return n;
}

/*
 * VENTURE #722: a board card names its repository. A board mixing a dozen
 * codebases read as one undifferentiated queue. What breaks if this
 * regresses: the chip disappears or names the wrong repository; a ticket
 * with no repository grows an empty chip; a repository in an organization
 * the viewer cannot read leaks its name onto a card or the menu; the
 * Repository filter is dropped by the other controls; or the board starts
 * reading forge_repo once per card instead of once per page. The list
 * view's Repository column follows the same rules (follow-up on #722).
 */
static void
test_auth_ticket_board_repo_chips(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *cookie = NULL;
	g_autofree gchar *board = NULL;
	g_autofree gchar *filtered = NULL;
	g_autofree gchar *filtered_path = NULL;
	g_autofree gchar *expect = NULL;
	g_autofree gchar *warm = NULL;
	g_autofree gchar *again = NULL;
	g_autofree gchar *list = NULL;
	g_autofree gchar *list_again = NULL;
	g_autoptr(VentureEntity) other = NULL;
	gint64 home;
	gint64 forge;
	gint64 clawtilla;
	gint64 venture;
	gint64 libreclaw;
	gint64 secret;
	gint64 editor_id = 0;
	guint64 before;
	guint64 one_card;
	guint64 five_cards;
	guint64 one_row;
	guint64 five_rows;

	(void)user_data;

	home = venture_context_get_default_organization_id(fixture->context);
	forge = auth_forge_create(fixture, home, "Our forge", "https://git.example.test");
	clawtilla = auth_repo_create(fixture, home, forge, "acme/clawtilla", NULL);
	venture = auth_repo_create(fixture, home, forge, "acme/venture", NULL);
	/* A name with no owner part is shown whole. */
	libreclaw = auth_repo_create(fixture, home, forge, "libreclaw", NULL);

	/* A repository in an organization the viewer is not a member of. */
	other = VENTURE_ENTITY(venture_organization_new());
	g_object_set(other, "name", "Elsewhere", "slug", "elsewhere", NULL);
	g_assert_true(venture_database_save(fixture->database, other, NULL, NULL));
	secret = auth_repo_create(fixture, venture_entity_get_id(other),
		auth_forge_create(fixture, venture_entity_get_id(other), "Their forge",
		                  "https://git.elsewhere.test"),
		"acme/hushhush", NULL);

	auth_board_ticket(fixture, home, "Mirror drops a ticket", clawtilla);
	auth_board_ticket(fixture, home, "Card shows its repo", venture);
	auth_board_ticket(fixture, home, "Matrix channel stalls", libreclaw);
	auth_board_ticket(fixture, home, "Water the plants", 0);
	auth_board_ticket(fixture, home, "Points at a stranger", secret);

	server_fixture_create_member(fixture, "boardy", "b-long-password",
	                             VENTURE_USER_ROLE_EDITOR, &editor_id);
	server_fixture_set_organization_role(fixture, editor_id,
	                                     VENTURE_ORGANIZATION_ROLE_EDITOR);
	cookie = server_fixture_login(fixture, "boardy", "b-long-password");
	g_assert_nonnull(cookie);

	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/tickets?view=board",
		cookie, NULL, &board, NULL), ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(board, "Points at a stranger"));

	/* The short name, the full one in the title, words for a screen reader. */
	expect = g_strdup_printf("<a class=\"ticket-repo\" "
		"href=\"/tickets?view=board&kind=all&issue_type=all&repo_id=%" G_GINT64_FORMAT
		"\" title=\"acme/clawtilla\"><span class=\"visually-hidden\">, in repository "
		"</span>clawtilla</a>", clawtilla);
	g_assert_nonnull(strstr(board, expect));
	g_assert_nonnull(strstr(board, "</span>venture</a>"));
	g_assert_nonnull(strstr(board, "title=\"libreclaw\"><span class=\"visually-hidden\">"
		", in repository </span>libreclaw</a>"));

	/* Three chips: none for the ticket with no repository, none for the
	 * one whose repository the viewer may not read -- and that name is
	 * nowhere on the page, menu included. */
	g_assert_cmpuint(auth_count_substring(board, "class=\"ticket-repo\""), ==, 3);
	g_assert_null(strstr(board, "hushhush"));

	/* The menu offers each readable repository, and keeps the rest. */
	g_assert_nonnull(strstr(board, "Repository: Any repository"));
	g_assert_nonnull(strstr(board, ">acme/venture</a>"));

	/* Picking one narrows the board, and every other control keeps it. */
	filtered_path = g_strdup_printf("/tickets?view=board&repo_id=%" G_GINT64_FORMAT,
	                                venture);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", filtered_path,
		cookie, NULL, &filtered, NULL), ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(filtered, "Card shows its repo"));
	g_assert_null(strstr(filtered, "Mirror drops a ticket"));
	g_assert_null(strstr(filtered, "Water the plants"));
	g_assert_nonnull(strstr(filtered, "Repository: venture"));
	g_free(expect);
	expect = g_strdup_printf("/tickets?view=board&kind=internal&issue_type=all&repo_id=%"
		G_GINT64_FORMAT, venture);
	g_assert_nonnull(strstr(filtered, expect));
	g_free(expect);
	expect = g_strdup_printf("/tickets?view=list&kind=all&issue_type=all&repo_id=%"
		G_GINT64_FORMAT, venture);
	g_assert_nonnull(strstr(filtered, expect));

	/*
	 * The cost: one card and five cards (three repositories) send the
	 * same number of statements. A warm-up first, so the lazy sweeps
	 * have nothing left to write on either measured request.
	 */
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/tickets?view=board",
		cookie, NULL, &warm, NULL), ==, SOUP_STATUS_OK);

	before = venture_database_get_statement_count(fixture->database);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", filtered_path,
		cookie, NULL, &again, NULL), ==, SOUP_STATUS_OK);
	one_card = venture_database_get_statement_count(fixture->database) - before;

	g_clear_pointer(&again, g_free);
	before = venture_database_get_statement_count(fixture->database);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/tickets?view=board",
		cookie, NULL, &again, NULL), ==, SOUP_STATUS_OK);
	five_cards = venture_database_get_statement_count(fixture->database) - before;

	g_assert_cmpuint(five_cards, ==, one_card);

	/*
	 * The list view has the same answer as a Repository column: the short
	 * name, linked to the list filtered by it, the full name as the title.
	 * No visually-hidden prefix -- the column heading says what it is --
	 * an empty cell for no repository or an unreadable one, and the same
	 * one read per page.
	 */
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/tickets?view=list",
		cookie, NULL, &list, NULL), ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(list, "<th>Title</th><th>Repository</th>"));
	g_free(expect);
	expect = g_strdup_printf("</a></td><td><a "
		"href=\"/tickets?view=list&kind=all&issue_type=all&repo_id=%" G_GINT64_FORMAT
		"\" title=\"acme/clawtilla\">clawtilla</a></td>", clawtilla);
	g_assert_nonnull(strstr(list, expect));
	g_assert_nonnull(strstr(list, "title=\"libreclaw\">libreclaw</a></td>"));
	g_assert_null(strstr(list, "hushhush"));
	g_assert_null(strstr(list, "class=\"ticket-repo\""));
	g_assert_nonnull(strstr(list, "Water the plants</a></td><td></td>"));
	g_assert_nonnull(strstr(list, "Points at a stranger</a></td><td></td>"));

	before = venture_database_get_statement_count(fixture->database);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/tickets?view=list",
		cookie, NULL, &list_again, NULL), ==, SOUP_STATUS_OK);
	five_rows = venture_database_get_statement_count(fixture->database) - before;

	g_clear_pointer(&list_again, g_free);
	g_free(filtered_path);
	filtered_path = g_strdup_printf("/tickets?view=list&repo_id=%" G_GINT64_FORMAT,
	                                venture);
	before = venture_database_get_statement_count(fixture->database);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", filtered_path,
		cookie, NULL, &list_again, NULL), ==, SOUP_STATUS_OK);
	one_row = venture_database_get_statement_count(fixture->database) - before;
	g_assert_nonnull(strstr(list_again, "Card shows its repo"));
	g_assert_null(strstr(list_again, "Water the plants"));

	g_assert_cmpuint(five_rows, ==, one_row);
}

/* --- API tokens in the browser -------------------------------------------- */

/*
 * Like server_fixture_request(), but reads the Location header and sends an
 * Authorization header. Minting a token in the browser is a redirect to a
 * page that shows it, and the point of the whole feature is that what comes
 * back then works as a bearer credential -- so a test that cannot follow the
 * one or present the other is not testing the feature.
 */
static guint
server_fixture_request_ex(
	ServerFixture	 *fixture,
	const gchar	 *method,
	const gchar	 *path,
	const gchar	 *cookie,
	const gchar	 *bearer,
	const gchar	 *form_body,
	gchar		**out_body,
	gchar		**out_location
){
	g_autoptr(SoupMessage) message = NULL;
	g_autofree gchar *url = NULL;
	RequestResult outcome = { FALSE, NULL, NULL };

	url = g_strdup_printf("http://127.0.0.1:%u%s", fixture->port, path);
	message = soup_message_new(method, url);
	soup_message_set_flags(message, SOUP_MESSAGE_NO_REDIRECT);

	if (NULL != cookie)
		soup_message_headers_append(
			soup_message_get_request_headers(message), "Cookie", cookie);

	if (NULL != bearer)
	{
		g_autofree gchar *value = NULL;

		value = g_strconcat("Bearer ", bearer, NULL);
		soup_message_headers_append(
			soup_message_get_request_headers(message), "Authorization",
			value);
	}

	if (NULL != form_body)
	{
		g_autoptr(GBytes) bytes = NULL;

		bytes = g_bytes_new(form_body, strlen(form_body));
		soup_message_set_request_body_from_bytes(message,
			"application/x-www-form-urlencoded", bytes);
	}

	soup_session_send_and_read_async(fixture->session, message,
	                                 G_PRIORITY_DEFAULT, NULL,
	                                 server_fixture_request_done, &outcome);

	while (!outcome.done)
		g_main_context_iteration(NULL, TRUE);

	if (NULL != outcome.error)
		g_error("%s %s: %s", method, path, outcome.error->message);

	if (NULL != out_body)
		*out_body = g_strndup(g_bytes_get_data(outcome.body, NULL),
		                      g_bytes_get_size(outcome.body));

	if (NULL != out_location)
		*out_location = g_strdup(soup_message_headers_get_one(
			soup_message_get_response_headers(message), "Location"));

	g_clear_pointer(&outcome.body, g_bytes_unref);
	g_clear_error(&outcome.error);

	return soup_message_get_status(message);
}

/*
 * Pulls the one-time secret out of the reveal page.
 *
 * Every token is printed with its "vk_" prefix, so finding it does not
 * depend on the surrounding markup -- which would make this a test of the
 * HTML rather than of the token.
 */
static gchar *
extract_revealed_token(const gchar *html)
{
	const gchar *start;
	const gchar *end;

	g_assert_nonnull(html);
	start = strstr(html, "vk_");

	if (NULL == start)
		return NULL;

	end = start;

	while (('\0' != *end) && ('<' != *end) && !g_ascii_isspace(*end))
		end++;

	return g_strndup(start, (gsize)(end - start));
}

/*
 * Signs in as an admin, mints a token through the page, and returns the
 * plaintext exactly as somebody clicking the button would have read it.
 */
static gchar *
server_fixture_mint_token(
	ServerFixture	 *fixture,
	const gchar	 *cookie,
	const gchar	 *form_body,
	gchar		**out_reveal_path
){
	g_autofree gchar *location = NULL;
	g_autofree gchar *page = NULL;

	g_assert_cmpuint(server_fixture_request_ex(fixture, "POST",
		"/account/tokens", cookie, NULL, form_body, NULL, &location),
		==, SOUP_STATUS_FOUND);

	g_assert_nonnull(location);
	g_assert_nonnull(strstr(location, "reveal="));

	g_assert_cmpuint(server_fixture_request_ex(fixture, "GET", location,
		cookie, NULL, NULL, &page, NULL), ==, SOUP_STATUS_OK);

	if (NULL != out_reveal_path)
		*out_reveal_path = g_steal_pointer(&location);

	return extract_revealed_token(page);
}

/*
 * GET /api/v1/whoami: a client holding one token per agent learns, from
 * the token alone, the actor string its writes are recorded under, the
 * user and role behind it, its organizations and when it expires --
 * without which "API token #12 changed this" cannot be told apart from
 * another agent's change. Anonymous callers are refused, and the health
 * route advertises the feature so a client can ask before relying on it.
 */
static void
test_auth_whoami(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *cookie = NULL;
	g_autofree gchar *secret = NULL;
	g_autofree gchar *body = NULL;
	g_autofree gchar *health = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	JsonObject *root;
	JsonArray *memberships;
	gint64 user_id = 0;

	(void)user_data;

	server_fixture_create_member(fixture, "scout", "s-long-password",
	                           VENTURE_USER_ROLE_EDITOR, &user_id);
	server_fixture_set_organization_role(fixture, user_id,
		VENTURE_ORGANIZATION_ROLE_OWNER);
	cookie = server_fixture_login(fixture, "scout", "s-long-password");
	secret = server_fixture_mint_token(fixture, cookie,
		"name=scout-agent&expires_in_days=30", NULL);
	g_assert_nonnull(secret);

	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/whoami"),
	                 ==, SOUP_STATUS_UNAUTHORIZED);

	g_assert_cmpuint(server_fixture_request_ex(fixture, "GET",
		"/api/v1/whoami", NULL, secret, NULL, &body, NULL),
		==, SOUP_STATUS_OK);
	g_assert_true(json_parser_load_from_data(parser, body, -1, NULL));
	root = json_node_get_object(json_parser_get_root(parser));

	g_assert_true(g_str_has_prefix(json_object_get_string_member(root,
		"actor"), "API token #"));
	g_assert_cmpint(json_object_get_int_member(root, "token_id"), >, 0);
	g_assert_cmpstr(json_object_get_string_member(root, "role"), ==,
	                "editor");
	g_assert_false(json_object_get_null_member(root, "expires_at"));
	g_assert_cmpstr(json_object_get_string_member(
		json_object_get_object_member(root, "user"), "username"), ==,
		"scout");
	g_assert_cmpint(json_object_get_int_member(
		json_object_get_object_member(root, "user"), "id"), ==, user_id);

	memberships = json_object_get_array_member(root, "memberships");
	g_assert_cmpuint(json_array_get_length(memberships), ==, 1);
	g_assert_cmpstr(json_object_get_string_member(
		json_array_get_object_element(memberships, 0), "role"), ==, "owner");
	g_assert_cmpstr(json_object_get_string_member(
		json_array_get_object_element(memberships, 0), "minted_role"), ==,
		"owner");

	/*
	 * A membership granted after the token was minted does not widen it,
	 * and whoami says so by leaving it out: what is listed is what the
	 * token reaches, not what its user does.
	 */
	{
		g_autoptr(VentureEntity) org = g_object_new(VENTURE_TYPE_ORGANIZATION,
			"name", "Later Co", NULL);
		g_autoptr(VentureEntity) later = NULL;
		g_autofree gchar *again = NULL;
		g_autoptr(JsonParser) second = json_parser_new();

		g_assert_true(venture_database_save(fixture->database, org, NULL,
		                                    NULL));
		later = g_object_new(VENTURE_TYPE_ORGANIZATION_MEMBERSHIP,
			"user-id", user_id, "organization-id",
			venture_entity_get_id(org), "role",
			VENTURE_ORGANIZATION_ROLE_OWNER, "active", TRUE, NULL);
		g_assert_true(venture_database_save(fixture->database, later, NULL,
		                                    NULL));

		g_assert_cmpuint(server_fixture_request_ex(fixture, "GET",
			"/api/v1/whoami", NULL, secret, NULL, &again, NULL),
			==, SOUP_STATUS_OK);
		g_assert_true(json_parser_load_from_data(second, again, -1, NULL));
		g_assert_cmpuint(json_array_get_length(json_object_get_array_member(
			json_node_get_object(json_parser_get_root(second)),
			"memberships")), ==, 1);
	}

	/* the token's number is the actor string's number */
	{
		g_autofree gchar *expected = g_strdup_printf("API token #%"
			G_GINT64_FORMAT, json_object_get_int_member(root, "token_id"));

		g_assert_cmpstr(json_object_get_string_member(root, "actor"), ==,
		                expected);
	}

	/* and the build says it has the route */
	g_assert_cmpuint(server_fixture_request_ex(fixture, "GET",
		"/api/v1/health", NULL, NULL, NULL, &health, NULL),
		==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(health, "\"features\""));
	g_assert_nonnull(strstr(health, "\"whoami\""));
}

/*
 * GET /api/v1/whoami writes expires_at by hand. A token that expires at
 * exactly midnight UTC is an instant; the text a client reads has to be
 * the instant spelling, and writing that text back has to store an
 * instant. The bare calendar spelling would come back as a date.
 */
static void
test_auth_whoami_midnight_instant_roundtrip(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autoptr(GDateTime) now = NULL;
	g_autoptr(GDateTime) later = NULL;
	g_autoptr(GDateTime) midnight = NULL;
	g_autoptr(GDateTime) instant = NULL;
	g_autoptr(VentureEntity) token = NULL;
	g_autoptr(GDateTime) stored = NULL;
	g_autoptr(JsonParser) parser = NULL;
	g_autoptr(SoupMessage) message = NULL;
	g_autoptr(GBytes) bytes = NULL;
	g_autofree gchar *cookie = NULL;
	g_autofree gchar *secret = NULL;
	g_autofree gchar *body = NULL;
	g_autofree gchar *patch_reply = NULL;
	g_autofree gchar *patch_body = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *url = NULL;
	g_autofree gchar *authorization = NULL;
	g_autofree gchar *expected = NULL;
	const gchar *expires_at;
	RequestResult outcome = { FALSE, NULL, NULL };
	gint64 user_id = 0;
	gint64 token_id;
	guint status;

	(void)user_data;

	server_fixture_create_member(fixture, "midnight", "m-long-password",
	                             VENTURE_USER_ROLE_OWNER, &user_id);
	cookie = server_fixture_login(fixture, "midnight", "m-long-password");
	secret = server_fixture_mint_token(fixture, cookie,
	                                   "name=midnight-agent&expires_in_days=30",
	                                   NULL);
	g_assert_nonnull(secret);

	g_assert_cmpuint(server_fixture_request_ex(fixture, "GET",
		"/api/v1/whoami", NULL, secret, NULL, &body, NULL),
		==, SOUP_STATUS_OK);
	parser = json_parser_new();
	g_assert_true(json_parser_load_from_data(parser, body, -1, NULL));
	token_id = json_object_get_int_member(
		json_node_get_object(json_parser_get_root(parser)), "token_id");

	/* Midnight a couple of days out, tagged as an instant. A frozen
	 * 2027-01-01 is already in the past once that UTC day has started,
	 * and whoami then rejects the token. */
	now = g_date_time_new_now_utc();
	later = g_date_time_add_days(now, 2);
	midnight = g_date_time_new_utc(g_date_time_get_year(later),
	                               g_date_time_get_month(later),
	                               g_date_time_get_day_of_month(later),
	                               0, 0, 0.0);
	instant = venture_time_as_instant(midnight);
	expected = venture_time_to_string(instant);
	token = venture_database_get(fixture->database, VENTURE_TYPE_API_TOKEN,
	                             token_id, NULL);
	g_assert_nonnull(token);
	g_object_set(token, "expires-at", instant, NULL);
	g_assert_true(venture_database_save(fixture->database, token, NULL, NULL));

	g_free(body);
	body = NULL;
	g_assert_cmpuint(server_fixture_request_ex(fixture, "GET",
		"/api/v1/whoami", NULL, secret, NULL, &body, NULL),
		==, SOUP_STATUS_OK);
	g_assert_true(json_parser_load_from_data(parser, body, -1, NULL));
	expires_at = json_object_get_string_member(
		json_node_get_object(json_parser_get_root(parser)), "expires_at");
	g_assert_cmpstr(expires_at, ==, expected);

	patch_body = g_strdup_printf("{\"expires_at\":\"%s\"}", expires_at);
	path = g_strdup_printf("/api/v1/api_token/%" G_GINT64_FORMAT, token_id);
	url = g_strdup_printf("http://127.0.0.1:%u%s", fixture->port, path);
	authorization = g_strconcat("Bearer ", secret, NULL);
	bytes = g_bytes_new(patch_body, strlen(patch_body));
	message = soup_message_new("PATCH", url);
	soup_message_headers_append(soup_message_get_request_headers(message),
	                            "Authorization", authorization);
	soup_message_set_request_body_from_bytes(message, "application/json", bytes);
	soup_session_send_and_read_async(fixture->session, message,
	                                 G_PRIORITY_DEFAULT, NULL,
	                                 server_fixture_request_done, &outcome);
	while (!outcome.done)
		g_main_context_iteration(NULL, TRUE);
	g_assert_no_error(outcome.error);
	status = soup_message_get_status(message);
	patch_reply = g_strndup(g_bytes_get_data(outcome.body, NULL),
	                        g_bytes_get_size(outcome.body));
	if (SOUP_STATUS_OK != status)
		g_error("PATCH %s -> %u %s", path, status, patch_reply);
	g_assert_cmpuint(status, ==, SOUP_STATUS_OK);

	g_free(body);
	body = NULL;
	g_assert_cmpuint(server_fixture_request_ex(fixture, "GET",
		"/api/v1/whoami", NULL, secret, NULL, &body, NULL),
		==, SOUP_STATUS_OK);
	g_assert_true(json_parser_load_from_data(parser, body, -1, NULL));
	g_assert_cmpstr(json_object_get_string_member(
		json_node_get_object(json_parser_get_root(parser)), "expires_at"),
		==, expected);

	g_clear_object(&token);
	token = venture_database_get(fixture->database, VENTURE_TYPE_API_TOKEN,
	                             token_id, NULL);
	g_object_get(token, "expires-at", &stored, NULL);
	g_assert_false(venture_time_is_calendar_date(stored));
}

/*
 * POSTs @json to @path as @bearer with an optional Idempotency-Key;
 * returns the status, the new record's id (when the body has one) and
 * whether the answer was a replay.
 */
static guint
auth_post_keyed(
	ServerFixture	*fixture,
	const gchar	*bearer,
	const gchar	*path,
	const gchar	*key,
	const gchar	*json,
	gint64		*out_id,
	gboolean	*out_replayed
){
	g_autoptr(SoupMessage) message = NULL;
	g_autoptr(GBytes) bytes = g_bytes_new(json, strlen(json));
	g_autofree gchar *url = g_strdup_printf("http://127.0.0.1:%u%s",
	                                        fixture->port, path);
	g_autofree gchar *authorization = g_strconcat("Bearer ", bearer, NULL);
	RequestResult outcome = { FALSE, NULL, NULL };
	SoupMessageHeaders *headers;

	message = soup_message_new(SOUP_METHOD_POST, url);
	headers = soup_message_get_request_headers(message);
	soup_message_headers_append(headers, "Authorization", authorization);
	if (NULL != key)
		soup_message_headers_append(headers, "Idempotency-Key", key);
	soup_message_set_request_body_from_bytes(message, "application/json",
	                                         bytes);

	soup_session_send_and_read_async(fixture->session, message,
	                                 G_PRIORITY_DEFAULT, NULL,
	                                 server_fixture_request_done, &outcome);
	while (!outcome.done)
		g_main_context_iteration(NULL, TRUE);
	g_assert_no_error(outcome.error);

	if (NULL != out_id)
	{
		g_autoptr(JsonNode) node = venture_json_parse(
			g_bytes_get_data(outcome.body, NULL), NULL);

		*out_id = (NULL != node && JSON_NODE_HOLDS_OBJECT(node) &&
		           json_object_has_member(json_node_get_object(node), "id"))
			? json_object_get_int_member(json_node_get_object(node), "id")
			: 0;
	}

	if (NULL != out_replayed)
		*out_replayed = 0 == g_strcmp0(soup_message_headers_get_one(
			soup_message_get_response_headers(message),
			"Idempotent-Replayed"), "true");

	g_clear_pointer(&outcome.body, g_bytes_unref);

	return soup_message_get_status(message);
}

/*
 * Idempotency-Key on a create.
 *
 * What breaks if this regresses: a client whose POST timed out after the
 * server had already saved -- an agent fleet mirroring a task over a slow
 * link -- retries, and the install now holds two tickets for one piece of
 * work, one of which nobody is tracking. With the key, the retry gets the
 * first answer back. Reusing a key for a different request must be
 * refused rather than answered with the wrong record, and one caller's
 * key must never return another caller's answer.
 */
static void
test_auth_idempotency_key(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *cookie = NULL;
	g_autofree gchar *first_token = NULL;
	g_autofree gchar *second_token = NULL;
	gint64 first = 0;
	gint64 again = 0;
	gint64 other = 0;
	gint64 plain_a = 0;
	gint64 plain_b = 0;
	gboolean replayed = TRUE;

	(void)user_data;

	server_fixture_create_member(fixture, "adam", "a-long-password",
	                             VENTURE_USER_ROLE_ADMIN, NULL);
	cookie = server_fixture_login(fixture, "adam", "a-long-password");
	first_token = server_fixture_mint_token(fixture, cookie,
		"name=agent-one&expires_in_days=30", NULL);
	second_token = server_fixture_mint_token(fixture, cookie,
		"name=agent-two&expires_in_days=30", NULL);

	g_assert_cmpuint(auth_post_keyed(fixture, first_token, "/api/v1/ticket",
		"task-01m0k6", "{\"title\":\"Fix the header\"}", &first, &replayed),
		==, SOUP_STATUS_CREATED);
	g_assert_cmpint(first, >, 0);
	g_assert_false(replayed);

	/* the retry: the same answer, not a second ticket */
	g_assert_cmpuint(auth_post_keyed(fixture, first_token, "/api/v1/ticket",
		"task-01m0k6", "{\"title\":\"Fix the header\"}", &again, &replayed),
		==, SOUP_STATUS_CREATED);
	g_assert_cmpint(again, ==, first);
	g_assert_true(replayed);

	/* the key reused for something else */
	g_assert_cmpuint(auth_post_keyed(fixture, first_token, "/api/v1/ticket",
		"task-01m0k6", "{\"title\":\"Something else\"}", NULL, NULL),
		==, SOUP_STATUS_UNPROCESSABLE_ENTITY);

	/* another caller's key space is its own */
	g_assert_cmpuint(auth_post_keyed(fixture, second_token, "/api/v1/ticket",
		"task-01m0k6", "{\"title\":\"Fix the header\"}", &other, &replayed),
		==, SOUP_STATUS_CREATED);
	g_assert_cmpint(other, !=, first);
	g_assert_false(replayed);

	/* no key: two requests, two records, as always */
	g_assert_cmpuint(auth_post_keyed(fixture, first_token, "/api/v1/ticket",
		NULL, "{\"title\":\"Plain\"}", &plain_a, NULL), ==,
		SOUP_STATUS_CREATED);
	g_assert_cmpuint(auth_post_keyed(fixture, first_token, "/api/v1/ticket",
		NULL, "{\"title\":\"Plain\"}", &plain_b, NULL), ==,
		SOUP_STATUS_CREATED);
	g_assert_cmpint(plain_a, !=, plain_b);

	/* a refused create is not kept: fixed, the key works */
	g_assert_cmpuint(auth_post_keyed(fixture, first_token, "/api/v1/ticket",
		"bad-then-good", "{\"title\":\"\"}", NULL, NULL), !=,
		SOUP_STATUS_CREATED);
	g_assert_cmpuint(auth_post_keyed(fixture, first_token, "/api/v1/ticket",
		"bad-then-good", "{\"title\":\"Now named\"}", NULL, &replayed), ==,
		SOUP_STATUS_CREATED);
	g_assert_false(replayed);
}

/* How many runs the install holds, read past every scope. */
static gint64
auth_count_runs(ServerFixture *fixture)
{
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_FORGE_RUN);
	g_autoptr(GPtrArray) runs = venture_database_find(fixture->database, query,
	                                                  NULL);

	g_assert_nonnull(runs);

	return (gint64)runs->len;
}

/* An editor of @organization_id with a token of their own, as an agent of
 * a fleet has; returns the token. */
static gchar *
auth_agent_token(
	ServerFixture	*fixture,
	const gchar	*username,
	gint64		 organization_id
){
	g_autoptr(VentureEntity) member = NULL;
	g_autofree gchar *cookie = NULL;
	gint64 user_id = 0;

	server_fixture_create_user(fixture, username, "a-long-password",
	                           VENTURE_USER_ROLE_EDITOR, &user_id);
	member = g_object_new(VENTURE_TYPE_ORGANIZATION_MEMBERSHIP,
		"user-id", user_id, "organization-id", organization_id,
		"role", VENTURE_ORGANIZATION_ROLE_EDITOR, "active", TRUE, NULL);
	g_assert_true(venture_database_save(fixture->database, member, NULL, NULL));
	cookie = server_fixture_login(fixture, username, "a-long-password");

	return server_fixture_mint_token(fixture, cookie,
		"name=agent&expires_in_days=30", NULL);
}

/* The body that opens a run on a new ticket of the default organization. */
static gchar *
auth_run_body(ServerFixture *fixture)
{
	g_autoptr(VentureEntity) ticket = VENTURE_ENTITY(venture_ticket_new());

	g_object_set(ticket, "title", "Mirrored", NULL);
	venture_entity_set_organization_id(ticket,
		venture_context_get_default_organization_id(fixture->context));
	g_assert_true(venture_database_save(fixture->database, ticket, NULL, NULL));

	return g_strdup_printf("{\"ticket_id\":%" G_GINT64_FORMAT
		",\"provider\":\"clawtilla\"}", venture_entity_get_id(ticket));
}

/*
 * Idempotency-Key on POST /api/v1/runs/external.
 *
 * What breaks if this regresses: clawtilla's mirror opens a run, the
 * answer is lost, and it asks again with the same key. A second run then
 * stands beside the first; the mirror closes only the one it was told of,
 * so the other is "running" on the Runs page for good and the agent looks
 * twice as busy as it was. The key must also stay the caller's own: an
 * agent that sends another's key gets its own answer, or its own refusal,
 * never the other's run.
 */
static void
test_auth_external_run_idempotency_key(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	static const gchar path[] = "/api/v1/runs/external";
	g_autoptr(VentureEntity) elsewhere = NULL;
	g_autofree gchar *agent = NULL;
	g_autofree gchar *colleague = NULL;
	g_autofree gchar *stranger = NULL;
	g_autofree gchar *body = NULL;
	g_autofree gchar *changed = NULL;
	gint64 home = venture_context_get_default_organization_id(fixture->context);
	gint64 first = 0;
	gint64 again = 0;
	gint64 other = 0;
	gboolean replayed = TRUE;

	(void)user_data;

	elsewhere = VENTURE_ENTITY(venture_organization_new());
	g_object_set(elsewhere, "name", "Elsewhere", "slug", "elsewhere", NULL);
	g_assert_true(venture_database_save(fixture->database, elsewhere, NULL,
	                                    NULL));

	agent = auth_agent_token(fixture, "agent", home);
	colleague = auth_agent_token(fixture, "colleague", home);
	stranger = auth_agent_token(fixture, "stranger",
	                            venture_entity_get_id(elsewhere));
	body = auth_run_body(fixture);
	changed = auth_run_body(fixture);	/* another ticket */

	g_assert_cmpuint(auth_post_keyed(fixture, agent, path, "run-1", body,
		&first, &replayed), ==, SOUP_STATUS_CREATED);
	g_assert_cmpint(first, >, 0);
	g_assert_false(replayed);

	/* the answer was lost: the same run, and no second row */
	g_assert_cmpuint(auth_post_keyed(fixture, agent, path, "run-1", body,
		&again, &replayed), ==, SOUP_STATUS_CREATED);
	g_assert_cmpint(again, ==, first);
	g_assert_true(replayed);
	g_assert_cmpint(auth_count_runs(fixture), ==, 1);

	/* the key reused for other work: refused, and the first run not told */
	g_assert_cmpuint(auth_post_keyed(fixture, agent, path, "run-1", changed,
		&other, &replayed), ==, SOUP_STATUS_UNPROCESSABLE_ENTITY);
	g_assert_cmpint(other, ==, 0);
	g_assert_false(replayed);
	g_assert_cmpint(auth_count_runs(fixture), ==, 1);

	/* a colleague's key space is its own */
	g_assert_cmpuint(auth_post_keyed(fixture, colleague, path, "run-1", body,
		&other, &replayed), ==, SOUP_STATUS_CREATED);
	g_assert_cmpint(other, !=, first);
	g_assert_false(replayed);
	g_assert_cmpint(auth_count_runs(fixture), ==, 2);

	/* an agent of another organization learns nothing by it */
	g_assert_cmpuint(auth_post_keyed(fixture, stranger, path, "run-1", body,
		&other, &replayed), ==, SOUP_STATUS_NOT_FOUND);
	g_assert_cmpint(other, ==, 0);
	g_assert_false(replayed);

	/* a refusal is not kept: the key works once the request is right */
	g_assert_cmpuint(auth_post_keyed(fixture, agent, path, "run-2",
		"{\"ticket_id\":999999}", NULL, NULL), ==, SOUP_STATUS_NOT_FOUND);
	g_assert_cmpuint(auth_post_keyed(fixture, agent, path, "run-2", body,
		NULL, &replayed), ==, SOUP_STATUS_CREATED);
	g_assert_false(replayed);
	g_assert_cmpint(auth_count_runs(fixture), ==, 3);

	/* no key: every request is a run, as always */
	g_assert_cmpuint(auth_post_keyed(fixture, agent, path, NULL, body, &first,
		&replayed), ==, SOUP_STATUS_CREATED);
	g_assert_false(replayed);
	g_assert_cmpuint(auth_post_keyed(fixture, agent, path, NULL, body, &again,
		&replayed), ==, SOUP_STATUS_CREATED);
	g_assert_false(replayed);
	g_assert_cmpint(again, !=, first);
	g_assert_cmpint(auth_count_runs(fixture), ==, 5);
}

/*
 * The retry that overtakes: a client gives up on a slow answer and asks
 * again while the first request is still being worked on. Every writer
 * statement is slow here, so the first yields many times inside its write
 * with the second already taken by the server; one of them must open the
 * run and the other be told of it.
 */
static void
test_auth_external_run_idempotency_race(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	SoupMessage *messages[2] = { NULL, NULL };
	RequestResult outcomes[2] = { { FALSE, NULL, NULL }, { FALSE, NULL, NULL } };
	g_autofree gchar *token = NULL;
	g_autofree gchar *body = NULL;
	g_autofree gchar *authorization = NULL;
	g_autofree gchar *url = NULL;
	g_autoptr(GBytes) bytes = NULL;
	gboolean overlapped = FALSE;
	gint64 ids[2] = { 0, 0 };
	guint replays = 0;
	guint i;

	(void)user_data;

	token = auth_agent_token(fixture, "agent",
		venture_context_get_default_organization_id(fixture->context));
	body = auth_run_body(fixture);
	bytes = g_bytes_new(body, strlen(body));
	authorization = g_strconcat("Bearer ", token, NULL);
	url = g_strdup_printf("http://127.0.0.1:%u/api/v1/runs/external",
	                      fixture->port);

	venture_database_set_statement_delay_writer_only(fixture->database, TRUE);
	venture_database_set_statement_delay(fixture->database, 20);

	for (i = 0; i < 2; i++)
	{
		SoupMessageHeaders *headers;

		messages[i] = soup_message_new(SOUP_METHOD_POST, url);
		headers = soup_message_get_request_headers(messages[i]);
		soup_message_headers_append(headers, "Authorization", authorization);
		soup_message_headers_append(headers, "Idempotency-Key", "run-1");
		soup_message_set_request_body_from_bytes(messages[i],
		                                         "application/json", bytes);
		soup_session_send_and_read_async(fixture->session, messages[i],
			G_PRIORITY_DEFAULT, NULL, server_fixture_request_done,
			&outcomes[i]);
	}

	while (!outcomes[0].done || !outcomes[1].done)
	{
		g_main_context_iteration(NULL, TRUE);
		/* both requests on their fibers, neither answered */
		if (!outcomes[0].done && !outcomes[1].done &&
		    venture_fiber_count() >= 2)
			overlapped = TRUE;
	}

	venture_database_set_statement_delay(fixture->database, 0);

	for (i = 0; i < 2; i++)
	{
		g_autoptr(JsonNode) node = NULL;

		g_assert_no_error(outcomes[i].error);
		g_assert_cmpuint(soup_message_get_status(messages[i]), ==,
		                 SOUP_STATUS_CREATED);
		node = venture_json_parse(g_bytes_get_data(outcomes[i].body, NULL),
		                          NULL);
		ids[i] = json_object_get_int_member(json_node_get_object(node), "id");
		if (NULL != soup_message_headers_get_one(
			soup_message_get_response_headers(messages[i]),
			"Idempotent-Replayed"))
			replays++;
		g_clear_pointer(&outcomes[i].body, g_bytes_unref);
		g_clear_object(&messages[i]);
	}

	g_assert_true(overlapped);
	g_assert_cmpint(ids[0], >, 0);
	g_assert_cmpint(ids[0], ==, ids[1]);
	g_assert_cmpuint(replays, ==, 1);
	g_assert_cmpint(auth_count_runs(fixture), ==, 1);
}

/*
 * An editor opens the page for their own tokens. It used to be admin-only
 * because it listed every credential. "Never" stays an administrator's
 * option; posting it as an editor does not create a token.
 */
static void
test_auth_tokens_page_limits_member(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *editor_cookie = NULL;
	g_autofree gchar *admin_cookie = NULL;
	g_autofree gchar *editor_page = NULL;
	g_autofree gchar *page = NULL;

	server_fixture_create_member(fixture, "edna", "e-long-password",
	                           VENTURE_USER_ROLE_EDITOR, NULL);
	server_fixture_create_member(fixture, "adam", "a-long-password",
	                           VENTURE_USER_ROLE_ADMIN, NULL);

	editor_cookie = server_fixture_login(fixture, "edna", "e-long-password");
	admin_cookie = server_fixture_login(fixture, "adam", "a-long-password");

	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/account/tokens",
		editor_cookie, NULL, &editor_page, NULL), ==, SOUP_STATUS_OK);
	g_assert_null(strstr(editor_page, "never</option>"));

	/* Posting the administrator's "never" value must not mint one. */
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/account/tokens",
		editor_cookie, "name=sneaky&expires_in_days=0", NULL, NULL),
		==, SOUP_STATUS_FOUND);
	g_clear_pointer(&editor_page, g_free);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/account/tokens",
		editor_cookie, NULL, &editor_page, NULL), ==, SOUP_STATUS_OK);
	g_assert_null(strstr(editor_page, "sneaky"));

	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/account/tokens",
		admin_cookie, NULL, &page, NULL), ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(page, "Mint a token"));
	g_assert_nonnull(strstr(page, "never</option>"));
}

/*
 * The mint form is posted by the browser, never by the page's inline
 * submitter. That script fetch()es a post, follows the 302 itself -- which
 * spends the one-time reveal handle on a response nobody sees -- and then
 * navigates to the same URL again, so the page shown has no secret on it.
 * A minted token whose secret was never displayed is unusable.
 */
static void
test_auth_tokens_mint_form_not_inline(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *cookie = NULL;
	g_autofree gchar *page = NULL;

	server_fixture_create_member(fixture, "adam", "a-long-password",
	                           VENTURE_USER_ROLE_ADMIN, NULL);
	cookie = server_fixture_login(fixture, "adam", "a-long-password");

	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/account/tokens",
		cookie, NULL, &page, NULL), ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(page,
		"<form method=\"post\" action=\"/account/tokens\" data-no-inline>"));
}

/*
 * A business owner is an editor, not a platform administrator. The page
 * docs/mcp.org sends them to must mint a token that carries their own role,
 * expires, and lists only their own credentials. Another person's token
 * stays invisible and unrevokable, and "never" is not a choice they have.
 */
static void
test_auth_owner_mints_own_token(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *owner_cookie = NULL;
	g_autofree gchar *admin_cookie = NULL;
	g_autofree gchar *operator_secret = NULL;
	g_autofree gchar *secret = NULL;
	g_autofree gchar *owner_page = NULL;
	g_autofree gchar *account = NULL;
	g_autofree gchar *after_forever = NULL;
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(GPtrArray) tokens = NULL;
	g_autoptr(GDateTime) expires_at = NULL;
	VentureUserRole role = VENTURE_USER_ROLE_VIEWER;
	gint64 owner_id = 0;
	gint64 minted_user = 0;
	gboolean found = FALSE;
	guint i;

	server_fixture_create_member(fixture, "olivia", "o-long-password",
	                           VENTURE_USER_ROLE_EDITOR, &owner_id);
	server_fixture_set_organization_role(fixture, owner_id,
		VENTURE_ORGANIZATION_ROLE_OWNER);
	server_fixture_create_member(fixture, "adam", "a-long-password",
	                           VENTURE_USER_ROLE_ADMIN, NULL);
	owner_cookie = server_fixture_login(fixture, "olivia", "o-long-password");
	admin_cookie = server_fixture_login(fixture, "adam", "a-long-password");

	operator_secret = server_fixture_mint_token(fixture, admin_cookie,
		"name=operator-only&expires_in_days=0", NULL);
	g_assert_nonnull(operator_secret);

	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/account/tokens",
		owner_cookie, NULL, &owner_page, NULL), ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(owner_page, "Mint a token"));
	g_assert_null(strstr(owner_page, "operator-only"));
	g_assert_null(strstr(owner_page, "never</option>"));

	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/account",
		owner_cookie, NULL, &account, NULL), ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(account, "Manage API"));

	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/account/tokens/1/revoke", owner_cookie, "", NULL, NULL),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request_ex(fixture, "GET",
		"/api/v1/venture", NULL, operator_secret, NULL, NULL, NULL),
		==, SOUP_STATUS_OK);

	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/account/tokens",
		owner_cookie, "name=forever-denied&expires_in_days=0", NULL, NULL),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/account/tokens",
		owner_cookie, NULL, &after_forever, NULL), ==, SOUP_STATUS_OK);
	g_assert_null(strstr(after_forever, "forever-denied"));
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/account/tokens",
		owner_cookie, "name=bad-expiry&expires_in_days=30junk", NULL, NULL),
		==, SOUP_STATUS_FOUND);
	g_clear_pointer(&after_forever, g_free);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/account/tokens",
		owner_cookie, NULL, &after_forever, NULL), ==, SOUP_STATUS_OK);
	g_assert_null(strstr(after_forever, "bad-expiry"));

	secret = server_fixture_mint_token(fixture, owner_cookie,
		"name=owner-agent&expires_in_days=30", NULL);
	g_assert_nonnull(secret);
	g_assert_cmpuint(server_fixture_request_ex(fixture, "GET",
		"/api/v1/venture", NULL, secret, NULL, NULL, NULL),
		==, SOUP_STATUS_OK);
	g_assert_cmpuint(server_fixture_request_ex(fixture, "GET",
		"/account/tokens", NULL, secret, NULL, NULL, NULL),
		==, SOUP_STATUS_FORBIDDEN);

	query = venture_query_new(VENTURE_TYPE_API_TOKEN);
	tokens = venture_database_find(fixture->database, query, NULL);
	g_assert_nonnull(tokens);
	for (i = 0; i < tokens->len; i++)
	{
		g_autofree gchar *name = NULL;
		VentureEntity *entity = g_ptr_array_index(tokens, i);

		g_object_get(entity, "name", &name, NULL);
		if (0 != g_strcmp0(name, "owner-agent"))
			continue;
		found = TRUE;
		g_object_get(entity, "role", &role, "expires-at", &expires_at,
		             "user-id", &minted_user, NULL);
	}
	g_assert_true(found);
	g_assert_cmpint(role, ==, VENTURE_USER_ROLE_EDITOR);
	g_assert_nonnull(expires_at);
	g_assert_cmpint(minted_user, ==, owner_id);
}

/*
 * POST /api/v1/tokens with a JSON body and either a session cookie or a
 * bearer token. venturectl only ever has the second, so the on-behalf path
 * has to be reachable from it.
 */
static guint
server_fixture_mint_json(
	ServerFixture	 *fixture,
	const gchar	 *cookie,
	const gchar	 *bearer,
	const gchar	 *json,
	gchar		**out_body
){
	g_autoptr(SoupMessage) message = NULL;
	g_autoptr(GBytes) bytes = NULL;
	g_autofree gchar *url = NULL;
	RequestResult outcome = { FALSE, NULL, NULL };

	url = g_strdup_printf("http://127.0.0.1:%u/api/v1/tokens", fixture->port);
	message = soup_message_new("POST", url);
	soup_message_set_flags(message, SOUP_MESSAGE_NO_REDIRECT);

	if (NULL != cookie)
		soup_message_headers_append(
			soup_message_get_request_headers(message), "Cookie", cookie);

	if (NULL != bearer)
	{
		g_autofree gchar *value = g_strconcat("Bearer ", bearer, NULL);

		soup_message_headers_append(
			soup_message_get_request_headers(message), "Authorization",
			value);
	}

	bytes = g_bytes_new(json, strlen(json));
	soup_message_set_request_body_from_bytes(message, "application/json",
	                                         bytes);
	soup_session_send_and_read_async(fixture->session, message,
	                                 G_PRIORITY_DEFAULT, NULL,
	                                 server_fixture_request_done, &outcome);

	while (!outcome.done)
		g_main_context_iteration(NULL, TRUE);

	if (NULL != outcome.error)
		g_error("POST /api/v1/tokens: %s", outcome.error->message);

	if (NULL != out_body)
		*out_body = g_strndup(g_bytes_get_data(outcome.body, NULL),
		                      g_bytes_get_size(outcome.body));

	g_clear_pointer(&outcome.body, g_bytes_unref);
	g_clear_error(&outcome.error);

	return soup_message_get_status(message);
}

/*
 * An agent's account that belongs to one organization only, not the
 * default one every other fixture user is put in. Returns its user id and,
 * through @out_organization, the organization.
 */
static gint64
server_fixture_create_confined(
	ServerFixture	*fixture,
	const gchar	*username,
	VentureUserRole	 role,
	gint64		*out_organization
){
	g_autoptr(VentureEntity) organization = NULL;
	g_autoptr(VentureEntity) member = NULL;
	gint64 id = 0;

	organization = g_object_new(VENTURE_TYPE_ORGANIZATION,
		"name", "Side business", "active", TRUE, NULL);
	g_assert_true(venture_database_save(fixture->database, organization,
	                                    NULL, NULL));

	server_fixture_create_user(fixture, username, "agent-long-password",
	                           role, &id);
	member = g_object_new(VENTURE_TYPE_ORGANIZATION_MEMBERSHIP,
		"user-id", id,
		"organization-id", venture_entity_get_id(organization),
		"role", VENTURE_ORGANIZATION_ROLE_FINANCE, "active", TRUE, NULL);
	g_assert_true(venture_database_save(fixture->database, member, NULL,
	                                    NULL));

	if (NULL != out_organization)
		*out_organization = venture_entity_get_id(organization);

	return id;
}

/*
 * An administrator mints a token for an agent's account without signing in
 * as it. The token is the agent's in every respect that decides what it
 * can do -- owner, role, the memberships captured at minting -- and only
 * the expiry follows the administrator, so a confined agent need not be
 * re-minted every ninety days.
 */
static void
test_auth_admin_mints_token_for_user(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *admin_cookie = NULL;
	g_autofree gchar *body = NULL;
	g_autofree gchar *payload = NULL;
	g_autofree gchar *snapshot = NULL;
	g_autofree gchar *description = NULL;
	g_autofree gchar *side_key = NULL;
	g_autofree gchar *home_key = NULL;
	g_autoptr(JsonNode) minted = NULL;
	g_autoptr(JsonNode) members = NULL;
	g_autoptr(VentureEntity) stored = NULL;
	g_autoptr(GDateTime) expires_at = NULL;
	VentureUserRole role = VENTURE_USER_ROLE_OWNER;
	const gchar *secret;
	gint64 admin_id = 0;
	gint64 agent_id;
	gint64 side = 0;
	gint64 owner = 0;

	(void)user_data;

	server_fixture_create_member(fixture, "adam", "a-long-password",
	                           VENTURE_USER_ROLE_ADMIN, &admin_id);
	agent_id = server_fixture_create_confined(fixture, "books-bot",
	                                          VENTURE_USER_ROLE_EDITOR,
	                                          &side);
	admin_cookie = server_fixture_login(fixture, "adam", "a-long-password");

	g_assert_cmpuint(server_fixture_mint_json(fixture, admin_cookie, NULL,
		"{\"name\":\"books\",\"username\":\"books-bot\","
		"\"expires_in_days\":365}", &body), ==, SOUP_STATUS_CREATED);
	minted = venture_json_parse(body, NULL);
	g_assert_nonnull(minted);
	g_assert_cmpint(json_object_get_int_member(json_node_get_object(minted),
		"user_id"), ==, agent_id);
	g_assert_cmpstr(json_object_get_string_member(
		json_node_get_object(minted), "role"), ==, "editor");
	secret = json_object_get_string_member(json_node_get_object(minted),
	                                       "token");
	g_assert_nonnull(secret);

	/* What was stored: the agent's, down to the snapshot. */
	stored = venture_database_get(fixture->database, VENTURE_TYPE_API_TOKEN,
		json_object_get_int_member(json_node_get_object(minted), "id"),
		NULL);
	g_assert_nonnull(stored);
	g_object_get(stored, "user-id", &owner, "role", &role,
	             "membership-snapshot", &snapshot,
	             "description", &description, "expires-at", &expires_at,
	             NULL);
	g_assert_cmpint(owner, ==, agent_id);
	g_assert_cmpint(role, ==, VENTURE_USER_ROLE_EDITOR);
	g_assert_nonnull(expires_at);
	g_assert_nonnull(strstr(description, "for books-bot"));

	members = venture_json_parse(snapshot, NULL);
	g_assert_nonnull(members);
	side_key = g_strdup_printf("%" G_GINT64_FORMAT, side);
	home_key = g_strdup_printf("%" G_GINT64_FORMAT,
		venture_context_get_default_organization_id(fixture->context));
	g_assert_true(json_object_has_member(json_node_get_object(members),
	                                     side_key));
	g_assert_false(json_object_has_member(json_node_get_object(members),
	                                      home_key));

	/* It works as a credential, and it is not an administrator's: it
	 * cannot mint another, for anybody. */
	g_assert_cmpuint(server_fixture_request_ex(fixture, "GET",
		"/api/v1/venture", NULL, secret, NULL, NULL, NULL),
		==, SOUP_STATUS_OK);
	payload = g_strdup_printf("{\"user_id\":%" G_GINT64_FORMAT "}",
	                          agent_id);
	g_assert_cmpuint(server_fixture_mint_json(fixture, NULL, secret, payload,
		NULL), ==, SOUP_STATUS_FORBIDDEN);

	/* By id, with no name or expiry: a default name that says whose it
	 * is, and an administrator's "never". */
	g_clear_pointer(&body, g_free);
	g_clear_pointer(&minted, json_node_unref);
	g_clear_object(&stored);
	g_clear_pointer(&description, g_free);
	g_clear_pointer(&expires_at, g_date_time_unref);
	g_assert_cmpuint(server_fixture_mint_json(fixture, admin_cookie, NULL,
		payload, &body), ==, SOUP_STATUS_CREATED);
	minted = venture_json_parse(body, NULL);
	stored = venture_database_get(fixture->database, VENTURE_TYPE_API_TOKEN,
		json_object_get_int_member(json_node_get_object(minted), "id"),
		NULL);
	g_assert_nonnull(stored);
	{
		g_autofree gchar *name = NULL;

		g_object_get(stored, "name", &name, "expires-at", &expires_at,
		             NULL);
		g_assert_cmpstr(name, ==, "api token for books-bot");
		g_assert_null(expires_at);
	}

	/* Naming yourself is your own token, at your own role. */
	g_clear_pointer(&body, g_free);
	g_clear_pointer(&minted, json_node_unref);
	g_assert_cmpuint(server_fixture_mint_json(fixture, admin_cookie, NULL,
		"{\"username\":\"adam\"}", &body), ==, SOUP_STATUS_CREATED);
	minted = venture_json_parse(body, NULL);
	g_assert_cmpint(json_object_get_int_member(json_node_get_object(minted),
		"user_id"), ==, admin_id);
	g_assert_cmpstr(json_object_get_string_member(
		json_node_get_object(minted), "role"), ==, "admin");

	/* An administrator's bearer token may do it too: that is the only
	 * credential venturectl has. */
	{
		g_autofree gchar *admin_body = NULL;
		g_autofree gchar *agent_body = NULL;
		g_autoptr(JsonNode) admin_token = NULL;
		g_autoptr(JsonNode) agent_token = NULL;

		g_assert_cmpuint(server_fixture_mint_json(fixture, admin_cookie,
			NULL, "{\"name\":\"ops\"}", &admin_body),
			==, SOUP_STATUS_CREATED);
		admin_token = venture_json_parse(admin_body, NULL);
		g_assert_cmpuint(server_fixture_mint_json(fixture, NULL,
			json_object_get_string_member(
				json_node_get_object(admin_token), "token"),
			"{\"username\":\"books-bot\"}", &agent_body),
			==, SOUP_STATUS_CREATED);
		agent_token = venture_json_parse(agent_body, NULL);
		g_assert_cmpint(json_object_get_int_member(
			json_node_get_object(agent_token), "user_id"), ==, agent_id);
	}
}

/*
 * Every way minting for somebody else is refused, and that a person who
 * may not do it learns nothing from asking -- not even whether the name
 * exists.
 */
static void
test_auth_mint_for_user_refusals(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *admin_cookie = NULL;
	g_autofree gchar *editor_cookie = NULL;
	g_autofree gchar *both = NULL;
	g_autoptr(VentureEntity) retired = NULL;
	gint64 agent_id;
	gint64 retired_id = 0;
	gint64 before;
	gint64 after;

	(void)user_data;

	server_fixture_create_member(fixture, "adam", "a-long-password",
	                           VENTURE_USER_ROLE_ADMIN, NULL);
	server_fixture_create_member(fixture, "edna", "e-long-password",
	                           VENTURE_USER_ROLE_EDITOR, NULL);
	server_fixture_create_member(fixture, "olga", "o-long-password",
	                           VENTURE_USER_ROLE_OWNER, NULL);
	server_fixture_create_user(fixture, "retired", "r-long-password",
	                           VENTURE_USER_ROLE_VIEWER, &retired_id);
	agent_id = server_fixture_create_confined(fixture, "books-bot",
	                                          VENTURE_USER_ROLE_EDITOR, NULL);

	retired = venture_database_get(fixture->database, VENTURE_TYPE_USER,
	                               retired_id, NULL);
	g_object_set(retired, "active", FALSE, NULL);
	g_assert_true(venture_database_save(fixture->database, retired, NULL,
	                                    NULL));

	admin_cookie = server_fixture_login(fixture, "adam", "a-long-password");
	editor_cookie = server_fixture_login(fixture, "edna", "e-long-password");

	/* Below admin: refused the same way whether the name exists or not. */
	g_assert_cmpuint(server_fixture_mint_json(fixture, editor_cookie, NULL,
		"{\"username\":\"books-bot\"}", NULL), ==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_mint_json(fixture, editor_cookie, NULL,
		"{\"username\":\"nobody\"}", NULL), ==, SOUP_STATUS_FORBIDDEN);

	/* An administrator does not get an owner's credential. */
	g_assert_cmpuint(server_fixture_mint_json(fixture, admin_cookie, NULL,
		"{\"username\":\"olga\"}", NULL), ==, SOUP_STATUS_FORBIDDEN);

	/* Unknown, deactivated, and malformed. */
	g_assert_cmpuint(server_fixture_mint_json(fixture, admin_cookie, NULL,
		"{\"username\":\"nobody\"}", NULL), ==, SOUP_STATUS_NOT_FOUND);
	g_assert_cmpuint(server_fixture_mint_json(fixture, admin_cookie, NULL,
		"{\"username\":\"retired\"}", NULL),
		==, SOUP_STATUS_UNPROCESSABLE_ENTITY);
	g_assert_cmpuint(server_fixture_mint_json(fixture, admin_cookie, NULL,
		"{\"user_id\":\"7\"}", NULL), ==, SOUP_STATUS_UNPROCESSABLE_ENTITY);
	g_assert_cmpuint(server_fixture_mint_json(fixture, admin_cookie, NULL,
		"{\"user_id\":0}", NULL), ==, SOUP_STATUS_UNPROCESSABLE_ENTITY);
	g_assert_cmpuint(server_fixture_mint_json(fixture, admin_cookie, NULL,
		"{\"username\":\"\"}", NULL), ==, SOUP_STATUS_UNPROCESSABLE_ENTITY);
	both = g_strdup_printf("{\"user_id\":%" G_GINT64_FORMAT
	                       ",\"username\":\"books-bot\"}", agent_id);
	g_assert_cmpuint(server_fixture_mint_json(fixture, admin_cookie, NULL,
		both, NULL), ==, SOUP_STATUS_UNPROCESSABLE_ENTITY);

	/* The page: only an administrator is offered the field, and posting it
	 * as an editor mints nothing at all. */
	{
		g_autofree gchar *editor_page = NULL;
		g_autofree gchar *admin_page = NULL;
		g_autoptr(VentureQuery) query = NULL;
		g_autoptr(GPtrArray) tokens = NULL;

		g_assert_cmpuint(server_fixture_request(fixture, "GET",
			"/account/tokens", editor_cookie, NULL, &editor_page, NULL),
			==, SOUP_STATUS_OK);
		g_assert_null(strstr(editor_page, "name=\"for_user\""));
		g_assert_cmpuint(server_fixture_request(fixture, "GET",
			"/account/tokens", admin_cookie, NULL, &admin_page, NULL),
			==, SOUP_STATUS_OK);
		g_assert_nonnull(strstr(admin_page, "name=\"for_user\""));

		query = venture_query_new(VENTURE_TYPE_API_TOKEN);
		tokens = venture_database_find(fixture->database, query, NULL);
		before = (gint64)tokens->len;
		g_assert_cmpuint(server_fixture_request(fixture, "POST",
			"/account/tokens", editor_cookie,
			"name=sneaky&for_user=books-bot&expires_in_days=30", NULL,
			NULL), ==, SOUP_STATUS_FOUND);
		g_clear_pointer(&tokens, g_ptr_array_unref);
		tokens = venture_database_find(fixture->database, query, NULL);
		after = (gint64)tokens->len;
		g_assert_cmpint(after, ==, before);
	}
}

/*
 * The same thing from the browser: the For user field mints the agent's
 * token, and what the reveal page prints works as that agent.
 */
static void
test_auth_admin_mints_for_user_in_browser(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *cookie = NULL;
	g_autofree gchar *secret = NULL;
	g_autofree gchar *body = NULL;
	gint64 agent_id;

	(void)user_data;

	server_fixture_create_member(fixture, "adam", "a-long-password",
	                           VENTURE_USER_ROLE_ADMIN, NULL);
	agent_id = server_fixture_create_confined(fixture, "books-bot",
	                                          VENTURE_USER_ROLE_VIEWER, NULL);
	cookie = server_fixture_login(fixture, "adam", "a-long-password");

	secret = server_fixture_mint_token(fixture, cookie,
		"name=books&for_user=+books-bot+&expires_in_days=0", NULL);
	g_assert_nonnull(secret);

	/* A viewer's token: it reads, and it is refused what an
	 * administrator's would be allowed. */
	g_assert_cmpuint(server_fixture_request_ex(fixture, "GET",
		"/api/v1/venture", NULL, secret, NULL, NULL, NULL),
		==, SOUP_STATUS_OK);
	g_assert_cmpuint(server_fixture_mint_json(fixture, NULL, secret,
		"{\"name\":\"escalate\"}", &body), ==, SOUP_STATUS_FORBIDDEN);

	{
		g_autoptr(VentureQuery) query = NULL;
		g_autoptr(GPtrArray) tokens = NULL;
		gboolean found = FALSE;
		guint i;

		query = venture_query_new(VENTURE_TYPE_API_TOKEN);
		tokens = venture_database_find(fixture->database, query, NULL);
		g_assert_nonnull(tokens);

		for (i = 0; i < tokens->len; i++)
		{
			g_autofree gchar *name = NULL;
			gint64 owner = 0;
			VentureUserRole role = VENTURE_USER_ROLE_OWNER;

			g_object_get(g_ptr_array_index(tokens, i), "name", &name,
			             "user-id", &owner, "role", &role, NULL);

			if (0 != g_strcmp0(name, "books"))
				continue;

			found = TRUE;
			g_assert_cmpint(owner, ==, agent_id);
			g_assert_cmpint(role, ==, VENTURE_USER_ROLE_VIEWER);
		}

		g_assert_true(found);
	}
}

/*
 * Anonymous requests are turned away at both verbs. The GET is covered by
 * the navigation sweep above; the POST is not in the sidebar and would
 * otherwise be an unauthenticated way to mint an owner credential.
 */
static void
test_auth_tokens_refuse_anonymous(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/account/tokens"),
	                 ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/account/tokens",
		NULL, "name=anon&expires_in_days=0", NULL, NULL),
		==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/account/tokens/1/revoke", NULL, NULL, NULL, NULL),
		==, SOUP_STATUS_FOUND);
}

/*
 * The token minted in the browser is a working credential. This is the
 * feature: what the page prints has to be usable verbatim as a bearer
 * token, or the page is decoration.
 */
static void
test_auth_token_minted_in_browser_authenticates(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *cookie = NULL;
	g_autofree gchar *secret = NULL;
	g_autofree gchar *listing = NULL;

	server_fixture_create_member(fixture, "adam", "a-long-password",
	                           VENTURE_USER_ROLE_ADMIN, NULL);
	cookie = server_fixture_login(fixture, "adam", "a-long-password");

	secret = server_fixture_mint_token(fixture, cookie,
	                                   "name=laptop&expires_in_days=0", NULL);

	g_assert_nonnull(secret);
	g_assert_true(g_str_has_prefix(secret, "vk_"));

	/* No cookie at all, so nothing but the token can be authenticating
	 * this. */
	g_assert_cmpuint(server_fixture_request_ex(fixture, "GET",
		"/api/v1/venture", NULL, secret, NULL, &listing, NULL),
		==, SOUP_STATUS_OK);

	/* And the name reached the record, so the list can tell one token
	 * from another. */
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/account/tokens",
		cookie, NULL, &listing, NULL), ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(listing, "laptop"));
}

/*
 * The secret is shown once and never again.
 *
 * The handle travels in the URL, which means it lands in history and in the
 * access log; if replaying it kept working, the "only shown once" promise
 * would be false for anybody who could read either.
 */
static void
test_auth_token_reveal_is_one_shot(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *cookie = NULL;
	g_autofree gchar *secret = NULL;
	g_autofree gchar *reveal_path = NULL;
	g_autofree gchar *replay = NULL;

	server_fixture_create_member(fixture, "adam", "a-long-password",
	                           VENTURE_USER_ROLE_ADMIN, NULL);
	cookie = server_fixture_login(fixture, "adam", "a-long-password");

	secret = server_fixture_mint_token(fixture, cookie,
	                                   "name=once&expires_in_days=0",
	                                   &reveal_path);
	g_assert_nonnull(secret);

	g_assert_cmpuint(server_fixture_request(fixture, "GET", reveal_path,
		cookie, NULL, &replay, NULL), ==, SOUP_STATUS_OK);

	/* The page still renders -- it is the token list -- but the secret
	 * is not on it. */
	g_assert_null(strstr(replay, secret));
	g_assert_nonnull(strstr(replay, "once"));
}

/*
 * Revoking stops the token working, and keeps the row.
 *
 * Deleting it would take the prefix, the role and the last-used time with
 * it, which is exactly what somebody revoking a credential after an
 * incident wants to still be able to read.
 */
/* Repeated authentication must always read current authorization state. */
/* Repeated authentication keeps checks live without rewriting telemetry. */
static void
test_auth_token_last_use_is_bounded(
	ServerFixture *fixture,
	gconstpointer user_data
){
	g_autofree gchar *cookie = NULL;
	g_autofree gchar *secret = NULL;
	g_autoptr(VentureEntity) token = NULL;
	g_autoptr(GDateTime) first = NULL;
	g_autoptr(GDateTime) second = NULL;
	g_autoptr(GDateTime) past = NULL;

	server_fixture_create_user(fixture, "example", "example-long-password",
	                           VENTURE_USER_ROLE_ADMIN, NULL);
	cookie = server_fixture_login(fixture, "example", "example-long-password");
	secret = server_fixture_mint_token(fixture, cookie,
	                                   "name=example&expires_in_days=0", NULL);
	g_assert_nonnull(secret);
	g_assert_cmpuint(server_fixture_request_ex(fixture, "GET",
		"/api/v1/venture", NULL, secret, NULL, NULL, NULL), ==, SOUP_STATUS_OK);
	token = venture_database_get(fixture->database, VENTURE_TYPE_API_TOKEN, 1, NULL);
	g_object_get(token, "last-used-at", &first, NULL);
	g_assert_nonnull(first);
	g_clear_object(&token);
	g_assert_cmpuint(server_fixture_request_ex(fixture, "GET",
		"/api/v1/venture", NULL, secret, NULL, NULL, NULL), ==, SOUP_STATUS_OK);
	token = venture_database_get(fixture->database, VENTURE_TYPE_API_TOKEN, 1, NULL);
	g_object_get(token, "last-used-at", &second, NULL);
	g_assert_cmpint(g_date_time_compare(first, second), ==, 0);

	past = g_date_time_add_seconds(first, -120);
	g_object_set(token, "last-used-at", past, NULL);
	g_assert_true(venture_database_save(fixture->database, token, NULL, NULL));
	g_clear_object(&token);
	g_clear_pointer(&second, g_date_time_unref);
	g_assert_cmpuint(server_fixture_request_ex(fixture, "GET",
		"/api/v1/venture", NULL, secret, NULL, NULL, NULL), ==, SOUP_STATUS_OK);
	token = venture_database_get(fixture->database, VENTURE_TYPE_API_TOKEN, 1, NULL);
	g_object_get(token, "last-used-at", &second, NULL);
	g_assert_cmpint(g_date_time_compare(second, first), >=, 0);
	g_assert_cmpint(g_date_time_compare(second, past), >, 0);
}

/* The entries the audit log holds with token 1 as their target, oldest first. */
static GPtrArray *
token_audit_entries(ServerFixture *fixture)
{
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_AUDIT_ENTRY);
	g_autoptr(GError) error = NULL;
	GPtrArray *entries;

	g_assert_true(venture_query_add_filter_string(query, "target-type",
		VENTURE_FILTER_OP_EQ, "api_token", NULL));
	g_assert_true(venture_query_add_filter_int(query, "target-id",
		VENTURE_FILTER_OP_EQ, 1, NULL));
	g_assert_true(venture_query_add_order(query, "id",
		VENTURE_SORT_ASCENDING, NULL));
	entries = venture_database_find(fixture->database, query, &error);
	g_assert_no_error(error);
	g_assert_nonnull(entries);

	return entries;
}

static gchar *
mint_token_for_audit(ServerFixture *fixture)
{
	g_autofree gchar *cookie = NULL;
	gchar *secret;

	server_fixture_create_user(fixture, "example", "example-long-password",
	                           VENTURE_USER_ROLE_ADMIN, NULL);
	cookie = server_fixture_login(fixture, "example", "example-long-password");
	secret = server_fixture_mint_token(fixture, cookie,
	                                   "name=example&expires_in_days=0", NULL);
	g_assert_nonnull(secret);

	return secret;
}

/* Moves the saved time back instead of sleeping. This save is audited too,
 * so callers count around the request and not around this. */
static void
set_token_last_used_seconds_ago(ServerFixture *fixture, gint seconds)
{
	g_autoptr(VentureEntity) token = NULL;
	g_autoptr(GDateTime) now = venture_time_now();
	g_autoptr(GDateTime) past = g_date_time_add_seconds(now, -seconds);

	token = venture_database_get(fixture->database, VENTURE_TYPE_API_TOKEN, 1, NULL);
	g_assert_nonnull(token);
	g_object_set(token, "last-used-at", past, NULL);
	g_assert_true(venture_database_save(fixture->database, token, NULL, NULL));
}

/* Sends one read with the token and returns how many entries it added. */
static guint
audit_entries_added_by_one_use(ServerFixture *fixture, const gchar *secret)
{
	g_autoptr(GPtrArray) before = token_audit_entries(fixture);
	g_autoptr(GPtrArray) after = NULL;

	g_assert_cmpuint(server_fixture_request_ex(fixture, "GET",
		"/api/v1/venture", NULL, secret, NULL, NULL, NULL), ==, SOUP_STATUS_OK);
	after = token_audit_entries(fixture);
	g_assert_cmpuint(after->len, >=, before->len);

	return after->len - before->len;
}

/* The first use of a day (UTC) is one entry, and all it records is the time
 * (VENTURE #937). */
static void
test_auth_token_use_audit_entry_holds_only_the_time(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *secret = mint_token_for_audit(fixture);
	g_autofree gchar *actor = NULL;
	g_autofree gchar *diff_text = NULL;
	g_autofree gchar *source = NULL;
	g_autofree gchar *request_id = NULL;
	g_autofree gchar *ip_address = NULL;
	g_autofree gchar *kind = NULL;
	g_autoptr(GPtrArray) entries = NULL;
	g_autoptr(JsonNode) diff = NULL;
	VentureActorKind actor_kind;

	set_token_last_used_seconds_ago(fixture, 24 * 60 * 60);
	g_assert_cmpuint(audit_entries_added_by_one_use(fixture, secret), ==, 1);

	entries = token_audit_entries(fixture);
	g_object_get(g_ptr_array_index(entries, entries->len - 1),
	             "actor-kind", &actor_kind, "actor", &actor,
	             "diff", &diff_text, "source", &source,
	             "request-id", &request_id, "ip-address", &ip_address, NULL);
	kind = g_enum_to_string(VENTURE_TYPE_ACTOR_KIND, actor_kind);
	g_test_message("actor_kind=%s actor=%s source=%s request_id=%s ip_address=%s diff=%s",
	               kind, actor ? actor : "(null)", source ? source : "(null)",
	               request_id ? request_id : "(null)",
	               ip_address ? ip_address : "(null)", diff_text);

	diff = venture_json_parse(diff_text, NULL);
	g_assert_nonnull(diff);
	g_assert_cmpuint(json_object_get_size(json_node_get_object(diff)), ==, 1);
	g_assert_true(json_object_has_member(json_node_get_object(diff), "last_used_at"));
}

static void
test_auth_token_use_audit_same_minute_adds_none(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *secret = mint_token_for_audit(fixture);

	set_token_last_used_seconds_ago(fixture, 61);
	audit_entries_added_by_one_use(fixture, secret);
	g_assert_cmpuint(audit_entries_added_by_one_use(fixture, secret), ==, 0);
}

/* An hour of routine reads by one token adds nothing after the day's first
 * use; it may cross midnight, and setting the time back can too. The time on
 * the token still moves. */
static void
test_auth_token_use_audit_hour_adds_fewer_than_minutes(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *secret = mint_token_for_audit(fixture);
	const guint minutes = 60;
	g_autoptr(VentureEntity) token = NULL;
	g_autoptr(GDateTime) used = NULL;
	g_autoptr(GDateTime) now = NULL;
	guint added = 0;
	guint minute;

	for (minute = 0; minute < minutes; minute++)
	{
		set_token_last_used_seconds_ago(fixture, 61);
		added += audit_entries_added_by_one_use(fixture, secret);
	}

	g_assert_cmpuint(added, <=, 3);
	token = venture_database_get(fixture->database, VENTURE_TYPE_API_TOKEN, 1, NULL);
	g_object_get(token, "last-used-at", &used, NULL);
	now = venture_time_now();
	g_assert_cmpint(g_date_time_difference(now, used), <, 60 * G_TIME_SPAN_SECOND);

	/* Anything else about the token is still audited, beside the time too. */
	{
		g_autoptr(GPtrArray) before = token_audit_entries(fixture);
		g_autoptr(GPtrArray) after = NULL;

		g_object_set(token, "name", "renamed", "last-used-at", now, NULL);
		g_assert_true(venture_database_save(fixture->database, token, NULL, NULL));
		after = token_audit_entries(fixture);
		g_assert_cmpuint(after->len, ==, before->len + 1);
	}
}

static void
test_auth_token_repeated_checks_live_state(
	ServerFixture *fixture,
	gconstpointer user_data
){
	g_autofree gchar *cookie = NULL;
	g_autofree gchar *secret = NULL;
	g_autofree gchar *wrong = NULL;
	g_autofree gchar *original_hash = NULL;
	g_autofree gchar *replacement_hash = NULL;
	g_autoptr(VentureEntity) token = NULL;
	g_autoptr(GDateTime) past = NULL;
	g_autoptr(GDateTime) now = NULL;

	server_fixture_create_user(fixture, "example", "example-long-password",
	                           VENTURE_USER_ROLE_ADMIN, NULL);
	cookie = server_fixture_login(fixture, "example", "example-long-password");
	secret = server_fixture_mint_token(fixture, cookie,
	                                   "name=example&expires_in_days=0", NULL);
	g_assert_nonnull(secret);
	g_assert_cmpuint(server_fixture_request_ex(fixture, "GET",
		"/api/v1/venture", NULL, secret, NULL, NULL, NULL), ==, SOUP_STATUS_OK);
	token = venture_database_get(fixture->database, VENTURE_TYPE_API_TOKEN, 1, NULL);
	g_assert_nonnull(token);
	g_object_get(token, "token-hash", &original_hash, NULL);

	wrong = g_strconcat(secret, "wrong", NULL);
	g_assert_cmpuint(server_fixture_request_ex(fixture, "GET",
		"/api/v1/venture", NULL, wrong, NULL, NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);

	now = venture_time_now();
	past = g_date_time_add_seconds(now, -1);
	g_object_set(token, "expires-at", past, NULL);
	g_assert_true(venture_database_save(fixture->database, token, NULL, NULL));
	g_assert_cmpuint(server_fixture_request_ex(fixture, "GET",
		"/api/v1/venture", NULL, secret, NULL, NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);

	g_object_set(token, "expires-at", NULL, NULL);
	g_assert_true(venture_database_save(fixture->database, token, NULL, NULL));
	g_assert_cmpuint(server_fixture_request_ex(fixture, "GET",
		"/api/v1/venture", NULL, secret, NULL, NULL, NULL), ==, SOUP_STATUS_OK);

	g_clear_object(&token);
	token = venture_database_get(fixture->database, VENTURE_TYPE_API_TOKEN, 1, NULL);
	replacement_hash = venture_hash_password("replacement-secret", 1000, NULL);
	g_object_set(token, "token-hash", replacement_hash, NULL);
	g_assert_true(venture_database_save(fixture->database, token, NULL, NULL));
	g_assert_cmpuint(server_fixture_request_ex(fixture, "GET",
		"/api/v1/venture", NULL, secret, NULL, NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);

	g_object_set(token, "token-hash", original_hash, "active", FALSE, NULL);
	g_assert_true(venture_database_save(fixture->database, token, NULL, NULL));
	g_assert_cmpuint(server_fixture_request_ex(fixture, "GET",
		"/api/v1/venture", NULL, secret, NULL, NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
}

static void
test_auth_token_revoke_stops_it_working(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *cookie = NULL;
	g_autofree gchar *secret = NULL;
	g_autofree gchar *listing = NULL;

	server_fixture_create_member(fixture, "adam", "a-long-password",
	                           VENTURE_USER_ROLE_ADMIN, NULL);
	cookie = server_fixture_login(fixture, "adam", "a-long-password");

	secret = server_fixture_mint_token(fixture, cookie,
	                                   "name=doomed&expires_in_days=0", NULL);
	g_assert_nonnull(secret);

	g_assert_cmpuint(server_fixture_request_ex(fixture, "GET",
		"/api/v1/venture", NULL, secret, NULL, NULL, NULL),
		==, SOUP_STATUS_OK);

	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/account/tokens/1/revoke", cookie, "", NULL, NULL),
		==, SOUP_STATUS_FOUND);

	g_assert_cmpuint(server_fixture_request_ex(fixture, "GET",
		"/api/v1/venture", NULL, secret, NULL, NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);

	/* The row survives, marked revoked. */
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/account/tokens",
		cookie, NULL, &listing, NULL), ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(listing, "doomed"));
	g_assert_nonnull(strstr(listing, "revoked"));
}

/*
 * An expiry chosen in the form reaches the record.
 *
 * venture_api_token_matches() already refuses a token whose expires-at has
 * passed; what this covers is the wiring from the select to the field, which
 * is where an expiry silently becomes "never".
 */
static void
test_auth_token_expiry_is_recorded(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureEntity) entity = NULL;
	g_autoptr(GDateTime) expires_at = NULL;
	g_autoptr(GDateTime) now = NULL;
	g_autofree gchar *cookie = NULL;
	g_autofree gchar *secret = NULL;
	gint64 days;

	server_fixture_create_member(fixture, "adam", "a-long-password",
	                           VENTURE_USER_ROLE_ADMIN, NULL);
	cookie = server_fixture_login(fixture, "adam", "a-long-password");

	secret = server_fixture_mint_token(fixture, cookie,
	                                   "name=temporary&expires_in_days=30",
	                                   NULL);
	g_assert_nonnull(secret);

	entity = venture_database_get(fixture->database, VENTURE_TYPE_API_TOKEN,
	                              1, NULL);
	g_assert_nonnull(entity);

	g_object_get(entity, "expires-at", &expires_at, NULL);
	g_assert_nonnull(expires_at);

	now = venture_time_now();
	days = g_date_time_difference(expires_at, now) / G_TIME_SPAN_DAY;

	/* 29 rather than 30 because the subtraction truncates. */
	g_assert_cmpint(days, >=, 29);
	g_assert_cmpint(days, <=, 30);
}

/*
 * "Never" has to mean never, not "expired the instant it was made". Zero is
 * the value the select posts for it, and an unchecked strtoll would turn it
 * into an expiry date of now.
 */
static void
test_auth_token_never_expires_by_default(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureEntity) entity = NULL;
	g_autoptr(GDateTime) expires_at = NULL;
	g_autofree gchar *cookie = NULL;
	g_autofree gchar *secret = NULL;

	server_fixture_create_member(fixture, "adam", "a-long-password",
	                           VENTURE_USER_ROLE_ADMIN, NULL);
	cookie = server_fixture_login(fixture, "adam", "a-long-password");

	secret = server_fixture_mint_token(fixture, cookie,
	                                   "name=forever&expires_in_days=0", NULL);
	g_assert_nonnull(secret);

	entity = venture_database_get(fixture->database, VENTURE_TYPE_API_TOKEN,
	                              1, NULL);
	g_assert_nonnull(entity);

	g_object_get(entity, "expires-at", &expires_at, NULL);
	g_assert_null(expires_at);

	/* And it works, which is the observable half of the same claim. */
	g_assert_cmpuint(server_fixture_request_ex(fixture, "GET",
		"/api/v1/venture", NULL, secret, NULL, NULL, NULL),
		==, SOUP_STATUS_OK);
}

/*
 * The banner a redirect asks for actually renders.
 *
 * These pages read ?notice= to say "Password changed." or "Token revoked."
 * after a POST. They read it out of the route-parameter table for a while,
 * which only ever holds :id-style segments, so every one of those banners
 * was silently dropped: the action worked and the page came back looking as
 * though nothing had happened.
 */
static void
test_auth_redirect_notices_render(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *cookie = NULL;
	g_autofree gchar *account = NULL;
	g_autofree gchar *tokens = NULL;

	server_fixture_create_member(fixture, "adam", "a-long-password",
	                           VENTURE_USER_ROLE_ADMIN, NULL);
	cookie = server_fixture_login(fixture, "adam", "a-long-password");

	g_assert_cmpuint(server_fixture_request(fixture, "GET",
		"/account?notice=changed", cookie, NULL, &account, NULL),
		==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(account, "Password changed."));

	g_assert_cmpuint(server_fixture_request(fixture, "GET",
		"/account/tokens?notice=revoked-ok", cookie, NULL, &tokens, NULL),
		==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(tokens, "Token revoked."));
}

/*
 * Posts a form the way a browser with scripting off does -- asking for
 * HTML -- so a refusal comes back as the page a person would read.
 */
static guint
server_fixture_browser_post(
	ServerFixture	 *fixture,
	const gchar	 *path,
	const gchar	 *cookie,
	const gchar	 *form_body,
	gchar		**out_body
){
	g_autoptr(SoupMessage) message = NULL;
	g_autoptr(GBytes) bytes = NULL;
	g_autofree gchar *url = NULL;
	RequestResult outcome = { FALSE, NULL, NULL };

	url = g_strdup_printf("http://127.0.0.1:%u%s", fixture->port, path);
	message = soup_message_new("POST", url);
	soup_message_set_flags(message, SOUP_MESSAGE_NO_REDIRECT);
	soup_message_headers_append(soup_message_get_request_headers(message),
		"Accept", "text/html,application/xhtml+xml");
	if (NULL != cookie)
		soup_message_headers_append(
			soup_message_get_request_headers(message), "Cookie", cookie);
	bytes = g_bytes_new(form_body, strlen(form_body));
	soup_message_set_request_body_from_bytes(message,
		"application/x-www-form-urlencoded", bytes);

	soup_session_send_and_read_async(fixture->session, message,
	                                 G_PRIORITY_DEFAULT, NULL,
	                                 server_fixture_request_done, &outcome);
	while (!outcome.done)
		g_main_context_iteration(NULL, TRUE);
	if (NULL != outcome.error)
		g_error("POST %s: %s", path, outcome.error->message);

	*out_body = g_strndup(g_bytes_get_data(outcome.body, NULL),
	                      g_bytes_get_size(outcome.body));
	g_clear_pointer(&outcome.body, g_bytes_unref);
	g_clear_error(&outcome.error);

	return soup_message_get_status(message);
}

/*
 * A refusal on a public route is read by a stranger -- a prospect on a
 * lead form, a customer holding a portal link -- so it must not arrive in
 * the operator's chrome. If this regresses, a mistyped lead form shows an
 * anonymous visitor the sidebar: the install's modules, its saved views
 * and a search box, one click from the login page.
 */
static void
test_auth_public_errors_have_no_chrome(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *cookie = NULL;
	g_autofree gchar *stranger = NULL;
	g_autofree gchar *operator_page = NULL;

	(void)user_data;

	g_assert_cmpuint(server_fixture_browser_post(fixture, "/f/no-such-form",
		NULL, "name=Someone", &stranger), >=, 400);
	g_assert_nonnull(strstr(stranger, "<html"));
	g_assert_nonnull(strstr(stranger, "role=\"alert\""));
	g_assert_null(strstr(stranger, "class=\"sidebar\""));
	g_assert_null(strstr(stranger, "nav-item"));

	/* The operator, signed in, still gets the page in the app. */
	server_fixture_create_member(fixture, "opal", "o-long-password",
	                           VENTURE_USER_ROLE_EDITOR, NULL);
	cookie = server_fixture_login(fixture, "opal", "o-long-password");
	g_assert_cmpuint(server_fixture_browser_post(fixture, "/f/no-such-form",
		cookie, "name=Someone", &operator_page), >=, 400);
	g_assert_nonnull(strstr(operator_page, "class=\"sidebar\""));
}

/*
 * A url-encoded import is a 400 that says so, not a 500.
 *
 * This is what a browser sends when the form has no working encoding
 * attribute, and it is the failure an operator actually hits. The parser's
 * error is in htmx's domain, and venture_web_error_response() maps an
 * unfamiliar domain to 500 -- so without the content-type check first, a
 * wrong request reads as a broken server and the debugging starts in the
 * wrong place.
 */
static void
test_auth_kb_import_rejects_urlencoded(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *cookie = NULL;
	g_autofree gchar *body = NULL;

	server_fixture_create_member(fixture, "edna", "e-long-password",
	                           VENTURE_USER_ROLE_EDITOR, NULL);
	cookie = server_fixture_login(fixture, "edna", "e-long-password");

	/* server_fixture_request posts application/x-www-form-urlencoded,
	 * which is exactly the shape being guarded against. */
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/kb/1/import", cookie, "files=readme.md", &body, NULL),
		==, SOUP_STATUS_BAD_REQUEST);

	/* And the message names the cause rather than the symptom. */
	g_assert_nonnull(body);
	g_assert_nonnull(strstr(body, "multipart/form-data"));
}

/*
 * The knowledge-base write routes refuse an anonymous POST.
 *
 * A missing guard on these looks exactly like nothing: sync reads a
 * directory on the server and rewrites articles from it, and reindex spends
 * an embedding request per passage. Neither is reachable through the
 * anonymous GET sweep above, because both are POSTs.
 */
static void
test_auth_autojournal_refuses_anonymous(ServerFixture *fixture, gconstpointer data)
{
	(void)data;
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/post/backfill", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
}

static void
test_auth_kb_writes_refuse_anonymous(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/kb/1/sync", NULL, "", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/kb/1/reindex", NULL, "", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);

	/*
	 * Cross-reference and article generation write records too, and both
	 * spend embedding requests -- an unauthenticated caller could run the
	 * bill up without ever reading anything.
	 */
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/kb/crossref/idea/1", NULL, "", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/kb/from/idea/1", NULL, "", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);

	/* Import takes a file and writes articles from it, archives
	 * included -- the most that can be done to a base in one request. */
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/kb/1/import", NULL, "", NULL, NULL),
		==, SOUP_STATUS_UNAUTHORIZED);
}

/*
 * And they need the editor role, not merely a session.
 *
 * A sync changes what the assistant will tell everybody, which is an edit
 * to the install's answers rather than a read of them.
 */
static void
test_auth_kb_writes_need_the_editor_role(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *cookie = NULL;

	server_fixture_create_member(fixture, "vera", "v-long-password",
	                           VENTURE_USER_ROLE_VIEWER, NULL);
	cookie = server_fixture_login(fixture, "vera", "v-long-password");

	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/kb/1/sync", cookie, "", NULL, NULL),
		==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/kb/1/reindex", cookie, "", NULL, NULL),
		==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/kb/crossref/idea/1", cookie, "", NULL, NULL),
		==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/kb/from/idea/1", cookie, "", NULL, NULL),
		==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/kb/1/import", cookie, "", NULL, NULL),
		==, SOUP_STATUS_FORBIDDEN);
}

/*
 * The sidebar remembers its scroll position, and shows you where you are.
 *
 * Every nav entry is a plain link, so each click rebuilds the sidebar from
 * scratch and it would otherwise come back at the top. Arriving from a
 * bookmark has the opposite problem: nothing was saved, and the entry for
 * the current page can sit below the fold.
 *
 * Asserted on the markup because the behaviour itself is the browser's.
 * What can regress here is the hook going missing, or moving to where it
 * measures a sidebar that is not finished being parsed.
 */
static void
test_auth_sidebar_restores_its_scroll(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *cookie = NULL;
	g_autofree gchar *page = NULL;
	const gchar *script;
	const gchar *footer;
	const gchar *main_start;

	server_fixture_create_member(fixture, "adam", "a-long-password",
	                           VENTURE_USER_ROLE_ADMIN, NULL);
	cookie = server_fixture_login(fixture, "adam", "a-long-password");

	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/reports",
		cookie, NULL, &page, NULL), ==, SOUP_STATUS_OK);

	script = strstr(page, "venture.nav.scroll");
	g_assert_nonnull(script);

	/* Reads the position back, not merely stores it. */
	g_assert_nonnull(strstr(page, "scrollTop"));

	/* And finds the current page's entry, to bring it into view when the
	 * restored position does not already show it. */
	g_assert_nonnull(strstr(page, ".nav-item.active"));

	/*
	 * After the sidebar footer, because .nav is a flex child sized against
	 * its siblings: measured before the footer exists its height comes out
	 * too tall, and the centring is then computed against a box that is
	 * not the one the reader sees.
	 *
	 * Matched on the footer's markup rather than the bare class name: the
	 * stylesheet is inlined into every page and styles .sidebar-footer
	 * hundreds of lines above the body, so the name alone finds the CSS
	 * and compares against the wrong position entirely.
	 */
	footer = strstr(page, "<div class=\"sidebar-footer\">");
	g_assert_nonnull(footer);
	g_assert_true(footer < script);

	/*
	 * And before <main>, which is what keeps it ahead of the first paint.
	 * Moved to the end of the body it would run after the browser had
	 * already drawn the sidebar at the top, turning a lost position into a
	 * visible jump.
	 */
	main_start = strstr(page, "<main class=\"main\"");
	g_assert_nonnull(main_start);
	g_assert_true(script < main_start);
}

/*
 * The active entry is marked, which is what the script above looks for. A
 * sidebar that stopped marking it would leave that lookup finding nothing
 * and failing silently -- the page would simply never scroll itself into
 * view, with no error anywhere.
 */
static void
test_auth_sidebar_marks_the_active_entry(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *cookie = NULL;
	g_autofree gchar *page = NULL;

	server_fixture_create_member(fixture, "adam", "a-long-password",
	                           VENTURE_USER_ROLE_ADMIN, NULL);
	cookie = server_fixture_login(fixture, "adam", "a-long-password");

	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/account/tokens",
		cookie, NULL, &page, NULL), ==, SOUP_STATUS_OK);

	/* The entry for the page being viewed, carrying the class the script
	 * selects on. */
	g_assert_nonnull(strstr(page,
		"<a class=\"nav-item active\" href=\"/account/tokens\">"));
}

/*
 * There are two looks, and the switch is a cookie the server reads before
 * it draws anything. The default is the configured one (industrial, out of
 * the box); posting the switch sets the cookie and sends you back where you
 * were, and every page after that -- the sign-in page included, which has
 * no session -- is drawn in the other stylesheet. A cookie somebody edited
 * by hand falls back to the configuration, and the switch cannot be used
 * to send a person off the site.
 */
static void
test_auth_look_switch_is_a_cookie(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *cookie = NULL;
	g_autofree gchar *both = NULL;
	g_autofree gchar *forged = NULL;
	g_autofree gchar *page = NULL;
	g_autofree gchar *set_cookie = NULL;
	g_autofree gchar *body = NULL;

	server_fixture_create_member(fixture, "adam", "a-long-password",
	                           VENTURE_USER_ROLE_ADMIN, NULL);
	cookie = server_fixture_login(fixture, "adam", "a-long-password");

	/* Out of the box: the instrument panel, and the switch offers the
	 * other one. */
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/", cookie,
		NULL, &page, NULL), ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(page, "/venture-industrial.css\""));
	g_assert_null(strstr(page, "/venture-classic.css\""));
	g_assert_nonnull(strstr(page, "name=\"look\" value=\"classic\""));
	g_assert_nonnull(strstr(page, ">Classic look</button>"));

	/* The switch: a cookie, and back to the page it was pressed on. */
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/look", cookie,
		"look=classic&back=/tickets", &body, &set_cookie),
		==, SOUP_STATUS_FOUND);
	g_assert_nonnull(set_cookie);
	g_assert_nonnull(g_strstr_len(set_cookie, -1, "venture_look=classic"));

	both = g_strdup_printf("%s; venture_look=classic", cookie);
	g_free(page);
	page = NULL;
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/", both,
		NULL, &page, NULL), ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(page, "/venture-classic.css\""));
	g_assert_null(strstr(page, "/venture-industrial.css\""));
	g_assert_nonnull(strstr(page, ">Industrial look</button>"));

	/* The sign-in page follows the cookie, session or no session. */
	g_free(page);
	page = NULL;
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/login",
		"venture_look=classic", NULL, &page, NULL), ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(page, "/venture-classic.css\""));

	/* A forged value is the configuration again. */
	forged = g_strdup_printf("%s; venture_look=../etc/passwd", cookie);
	g_free(page);
	page = NULL;
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/", forged,
		NULL, &page, NULL), ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(page, "/venture-industrial.css\""));

	/* An off-site "back" lands on the home page instead. */
	g_free(set_cookie);
	set_cookie = NULL;
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/look", cookie,
		"look=industrial&back=//evil.example/x", NULL, &set_cookie),
		==, SOUP_STATUS_FOUND);
	g_assert_nonnull(g_strstr_len(set_cookie, -1, "venture_look=industrial"));
}

/*
 * The database keeps a hash, never the secret -- the same property the
 * password table has, and the reason the reveal page can only ever run once.
 */
static void
test_auth_browser_token_stores_only_a_hash(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureEntity) entity = NULL;
	g_autofree gchar *cookie = NULL;
	g_autofree gchar *secret = NULL;
	g_autofree gchar *hash = NULL;
	g_autofree gchar *prefix = NULL;

	server_fixture_create_member(fixture, "adam", "a-long-password",
	                           VENTURE_USER_ROLE_ADMIN, NULL);
	cookie = server_fixture_login(fixture, "adam", "a-long-password");

	secret = server_fixture_mint_token(fixture, cookie,
	                                   "name=hashed&expires_in_days=0", NULL);
	g_assert_nonnull(secret);

	entity = venture_database_get(fixture->database, VENTURE_TYPE_API_TOKEN,
	                              1, NULL);
	g_assert_nonnull(entity);

	g_object_get(entity, "token-hash", &hash, "prefix", &prefix, NULL);

	g_assert_nonnull(hash);
	g_assert_null(strstr(hash, secret));

	/* The prefix is deliberately in the clear, and is a prefix of the
	 * secret rather than of the stored hash. */
	g_assert_nonnull(prefix);
	g_assert_true(g_str_has_prefix(secret + 3, prefix));
}

static void
test_federation_owner_boundary(ServerFixture *fixture, gconstpointer data)
{
	g_autofree gchar *editor = NULL;
	g_autofree gchar *owner = NULL;
	g_autoptr(GError) error = NULL;
	(void)data;
	g_object_set(fixture->config, "federation-enabled", TRUE, NULL);
	g_assert_true(venture_database_migrate(fixture->database, venture_entity_registry_get_default(), &error));
	g_assert_no_error(error);
	server_fixture_create_member(fixture, "fed-editor", "editor-long-password", VENTURE_USER_ROLE_EDITOR, NULL);
	server_fixture_create_member(fixture, "fed-owner", "owner-long-password", VENTURE_USER_ROLE_OWNER, NULL);
	editor = server_fixture_login(fixture, "fed-editor", "editor-long-password");
	owner = server_fixture_login(fixture, "fed-owner", "owner-long-password");
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/api/v1/federation_peer", editor, NULL, NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/federation_grant", editor, "", NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/api/v1/federation_peer", owner, NULL, NULL, NULL), ==, SOUP_STATUS_OK);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/federation_replica", owner, "", NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/federation", editor, NULL, NULL, NULL), ==, SOUP_STATUS_OK);
	/* Unsigned peers cannot become local editors, even on an enabled module. */
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/federation/v1/request", NULL, "", NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);
}

static VentureReportResult *
orgaccess_report(VentureContext *context, VentureDateRange *period, JsonObject *options, GError **error)
{
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_COMPANY);
	g_autoptr(GPtrArray) rows = venture_database_find(venture_context_get_database(context), query, error);
	VentureReportResult *result;
	guint i;
	if (NULL == rows)
		return NULL;
	result = venture_report_result_new("Access probe", period);
	venture_report_result_add_column(result, "name", "Name", VENTURE_REPORT_COLUMN_TEXT);
	for (i = 0; i < rows->len; i++)
	{
		g_autofree gchar *name = NULL;
		g_object_get(g_ptr_array_index(rows, i), "name", &name, NULL);
		venture_report_result_begin_row(result);
		venture_report_result_set_text(result, "name", name);
	}
	return result;
}

/* Each surface must hide rows outside the caller's membership even when
 * an explicit organization or record id is supplied. */
static void
test_orgaccess_surface(ServerFixture *fixture, gconstpointer user_data)
{
	g_autoptr(VentureEntity) company = NULL;
	g_autofree gchar *cookie = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *body = NULL;
	gint64 org;
	guint status;
	const gchar *surface = user_data;

	org = venture_context_get_default_organization_id(fixture->context);
	company = g_object_new(VENTURE_TYPE_COMPANY, "name", "PrivateBoundaryMarker",
		"organization-id", org, NULL);
	g_assert_true(venture_database_save(fixture->database, company, NULL, NULL));
	server_fixture_create_user(fixture, "outsider", "password", VENTURE_USER_ROLE_EDITOR, NULL);
	cookie = server_fixture_login(fixture, "outsider", "password");
	if (0 == g_strcmp0(surface, "crm-attachment"))
	{
		g_autoptr(VentureEntity) document = g_object_new(VENTURE_TYPE_DOCUMENT,
			"title", "Synthetic private attachment", "kind", "crm-import",
			"content-base64", "U3ludGhldGljCg==", "organization-id", org, NULL);
		g_autofree gchar *member_cookie = NULL;
		g_assert_true(venture_database_save(fixture->database, document, NULL, NULL));
		path = g_strdup_printf("/api/v1/crm_imports/attachments/%" G_GINT64_FORMAT, venture_entity_get_id(document));
		server_fixture_create_member(fixture, "attachment-reader", "reader-password", VENTURE_USER_ROLE_VIEWER, NULL);
		member_cookie = server_fixture_login(fixture, "attachment-reader", "reader-password");
		g_assert_cmpuint(server_fixture_request(fixture, "GET", path, member_cookie, NULL, &body, NULL), ==, 200);
		g_assert_cmpstr(body, ==, "Synthetic\n");
		g_clear_pointer(&body, g_free);
	}
	else if (0 == g_strcmp0(surface, "read"))
		path = g_strdup_printf("/api/v1/company/%" G_GINT64_FORMAT, venture_entity_get_id(company));
	else if (0 == g_strcmp0(surface, "list"))
		path = g_strdup_printf("/api/v1/company?organization_id=%" G_GINT64_FORMAT, org);
	else if (0 == g_strcmp0(surface, "search"))
		path = g_strdup("/ui/records/search?type=company&q=PrivateBoundaryMarker");
	else if (0 == g_strcmp0(surface, "export"))
		path = g_strdup("/e/company/export");
	else if (0 == g_strcmp0(surface, "queue"))
	{
		g_autoptr(VentureEntity) proposed = g_object_new(VENTURE_TYPE_COMPANY, "name", "PrivateBoundaryMarker", "organization-id", org, NULL);
		g_assert_nonnull(venture_confirmation_store_stage(venture_context_get_confirmations(fixture->context), VENTURE_AUDIT_ACTION_CREATE, proposed, NULL, NULL, "test", NULL));
		path = g_strdup("/api/v1/confirmations");
	}
	else if (0 == g_strcmp0(surface, "report"))
	{
		venture_report_registry_add(venture_context_get_report_registry(fixture->context),
			VENTURE_REPORT(venture_func_report_new("access_probe", "Access probe", "Membership-scoped company rows", orgaccess_report)));
		path = g_strdup("/api/v1/reports/access_probe?period=all");
	}
	else
		path = g_strdup("/account");
	status = server_fixture_request(fixture, "GET", path, cookie, NULL, &body, NULL);
	if (0 == g_strcmp0(surface, "read") || 0 == g_strcmp0(surface, "crm-attachment"))
		g_assert_cmpuint(status, ==, 404);
	else
	{
		g_assert_cmpuint(status, ==, 200);
		g_assert_null(strstr(body, "PrivateBoundaryMarker"));
		if (0 == g_strcmp0(surface, "account"))
			g_assert_nonnull(strstr(body, "No organization membership"));
	}
}

static void
test_orgaccess_widget(ServerFixture *fixture, gconstpointer user_data)
{
	g_autoptr(VentureEntity) org = g_object_new(VENTURE_TYPE_ORGANIZATION, "name", "Private organization", "slug", "private", NULL);
	g_autoptr(VentureEntity) company = NULL;
	g_autoptr(VentureEntity) dashboard = NULL;
	g_autoptr(VentureEntity) widget = NULL;
	g_autoptr(VentureEntity) member = NULL;
	g_autofree gchar *cookie = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *body = NULL;
	gint64 user;
	gint64 home = venture_context_get_default_organization_id(fixture->context);
	g_assert_true(venture_database_save(fixture->database, org, NULL, NULL));
	if (NULL != user_data)
		company = g_object_new(VENTURE_TYPE_USER, "username", "PrivateBoundaryMarker", "organization-id", home, "active", TRUE, NULL);
	else
		company = g_object_new(VENTURE_TYPE_COMPANY, "name", "PrivateBoundaryMarker", "organization-id", venture_entity_get_id(org), NULL);
	g_assert_true(venture_database_save(fixture->database, company, NULL, NULL));
	server_fixture_create_user(fixture, "widget-member", "password", VENTURE_USER_ROLE_EDITOR, &user);
	member = g_object_new(VENTURE_TYPE_ORGANIZATION_MEMBERSHIP, "user-id", user, "organization-id", home,
		"role", VENTURE_ORGANIZATION_ROLE_EDITOR, "active", TRUE, NULL);
	g_assert_true(venture_database_save(fixture->database, member, NULL, NULL));
	dashboard = g_object_new(VENTURE_TYPE_DASHBOARD, "name", "Public dashboard", "slug", "access-probe", "organization-id", home, NULL);
	g_assert_true(venture_database_save(fixture->database, dashboard, NULL, NULL));
	widget = g_object_new(VENTURE_TYPE_DASHBOARD_WIDGET, "dashboard-id", venture_entity_get_id(dashboard),
		"organization-id", home, "kind", "list", "entity-type", NULL != user_data ? "user" : "company", NULL);
	g_assert_true(venture_database_save(fixture->database, widget, NULL, NULL));
	cookie = server_fixture_login(fixture, "widget-member", "password");
	path = g_strdup_printf("/api/v1/dashboards/access-probe?organization_id=%" G_GINT64_FORMAT, NULL != user_data ? home : venture_entity_get_id(org));
	g_assert_cmpuint(server_fixture_request(fixture, "GET", path, cookie, NULL, &body, NULL), ==, 200);
	g_assert_null(strstr(body, "PrivateBoundaryMarker"));
}

/* A saved record in @organization_id, for the report boundary below. */
static gint64
orgaccess_report_save(
	ServerFixture	*fixture,
	gpointer	 record,
	gint64		 organization_id
){
	g_autoptr(GError) error = NULL;

	venture_entity_set_organization_id(VENTURE_ENTITY(record), organization_id);

	if (!venture_database_save(fixture->database, VENTURE_ENTITY(record), NULL, &error))
		g_error("save refused: %s", error->message);

	return venture_entity_get_id(VENTURE_ENTITY(record));
}

/* One goal, recipe, product and location in @organization_id, each named
 * with @marker so a page or an answer that leaks it can be found. */
static void
orgaccess_report_records(
	ServerFixture	*fixture,
	gint64		 organization_id,
	const gchar	*marker,
	gint64		*out_product,
	gint64		*out_recipe,
	gint64		*out_location
){
	g_autoptr(VentureEntity) product = NULL;
	g_autoptr(VentureEntity) recipe = NULL;
	g_autoptr(VentureEntity) goal = NULL;
	g_autoptr(VentureEntity) location = NULL;
	g_autoptr(VentureEntity) herb = NULL;
	g_autoptr(VentureEntity) line = NULL;
	g_autofree gchar *herb_name = g_strdup_printf("%sHerb", marker);
	g_autofree gchar *product_name = g_strdup_printf("%sProduct", marker);
	g_autofree gchar *recipe_name = g_strdup_printf("%sRecipe", marker);
	g_autofree gchar *goal_name = g_strdup_printf("%sGoal", marker);
	g_autofree gchar *location_name = g_strdup_printf("%sLocation", marker);

	product = VENTURE_ENTITY(venture_product_new());
	g_object_set(product, "name", product_name, NULL);
	*out_product = orgaccess_report_save(fixture, product, organization_id);

	recipe = VENTURE_ENTITY(venture_recipe_new());
	g_object_set(recipe, "name", recipe_name, "output-product-id", *out_product,
	             "output-quantity", (gint64)1, "active", TRUE, NULL);
	*out_recipe = orgaccess_report_save(fixture, recipe, organization_id);

	/* Something to take, so a craft reaches the question of where. */
	herb = VENTURE_ENTITY(venture_product_new());
	g_object_set(herb, "name", herb_name, NULL);
	orgaccess_report_save(fixture, herb, organization_id);
	line = VENTURE_ENTITY(venture_recipe_component_new());
	g_object_set(line, "recipe-id", *out_recipe, "product-id",
	             venture_entity_get_id(herb), "quantity", (gint64)1, NULL);
	orgaccess_report_save(fixture, line, organization_id);

	goal = VENTURE_ENTITY(venture_goal_new());
	g_object_set(goal, "name", goal_name, "metric", "level", "unit", "skill",
	             "start-value", 1.0, "current-value", 1.0, "target-value", 300.0, NULL);
	orgaccess_report_save(fixture, goal, organization_id);

	location = VENTURE_ENTITY(venture_location_new());
	g_object_set(location, "name", location_name, "active", TRUE, NULL);
	*out_location = orgaccess_report_save(fixture, location, organization_id);
}

/*
 * organization_id on a report is a question, never a grant. A member of
 * one organization naming another in the query string -- on the API, on
 * the report page, or on the page's product and goal pickers -- is told
 * the organization is not found and is shown none of its records' names;
 * the same member asking about their own organization is answered, so
 * the absence is not an empty page. A craft naming another
 * organization's location is refused without naming it.
 *
 * Sound by construction, and pinned here: every request runs under the
 * member's access scope (venture_orgaccess_web_dispatch()), so each
 * report's own existence check of the organization, and every read it
 * makes, is refused a row the member may not read. What breaks: a report
 * that reads its organization or its picker's rows under an internal
 * scope, which would answer for any organization a member names.
 */
static void
test_orgaccess_report_organization(ServerFixture *fixture, gconstpointer user_data)
{
	static const gchar *const reports[] = {
		"recipe_margin", "goal_progress", "goal_materials", "listing_performance",
		"session_performance", "arbitrage_performance", "arbitrage_scan",
		"craft_arbitrage", "market_deals", "venue_index", "watchlist", "accounts",
		"account_holdings", "external_pnl", "external_books", NULL
	};
	g_autoptr(VentureEntity) other = NULL;
	g_autoptr(VentureEntity) member = NULL;
	g_autofree gchar *cookie = NULL;
	gint64 home = venture_context_get_default_organization_id(fixture->context);
	gint64 foreign;
	gint64 user;
	gint64 home_product;
	gint64 home_recipe;
	gint64 home_location;
	gint64 foreign_product;
	gint64 foreign_recipe;
	gint64 foreign_location;
	guint i;

	(void)user_data;

	other = VENTURE_ENTITY(venture_organization_new());
	g_object_set(other, "name", "Foreign organization", "slug", "foreign", NULL);
	g_assert_true(venture_database_save(fixture->database, other, NULL, NULL));
	foreign = venture_entity_get_id(other);

	orgaccess_report_records(fixture, home, "Home", &home_product, &home_recipe,
	                         &home_location);
	orgaccess_report_records(fixture, foreign, "Foreign", &foreign_product,
	                         &foreign_recipe, &foreign_location);

	server_fixture_create_user(fixture, "report-member", "password",
	                           VENTURE_USER_ROLE_EDITOR, &user);
	member = g_object_new(VENTURE_TYPE_ORGANIZATION_MEMBERSHIP, "user-id", user,
		"organization-id", home, "role", VENTURE_ORGANIZATION_ROLE_EDITOR,
		"active", TRUE, NULL);
	g_assert_true(venture_database_save(fixture->database, member, NULL, NULL));
	cookie = server_fixture_login(fixture, "report-member", "password");

	/* Every new report, over the API: the other organization is not
	 * found, and nothing of it is named. */
	for (i = 0; NULL != reports[i]; i++)
	{
		g_autofree gchar *path = NULL;
		g_autofree gchar *body = NULL;

		path = g_strdup_printf("/api/v1/reports/%s?period=all&organization_id=%"
		                       G_GINT64_FORMAT, reports[i], foreign);
		g_assert_cmpuint(server_fixture_request(fixture, "GET", path, cookie, NULL,
		                                        &body, NULL), ==, 404);
		g_assert_null(strstr(body, "Foreign"));
	}

	/* price_history names a product: another organization's, asked
	 * about as the member's own, is not found either. */
	{
		g_autofree gchar *path = NULL;
		g_autofree gchar *body = NULL;

		path = g_strdup_printf("/api/v1/reports/price_history?period=all&product_id=%"
		                       G_GINT64_FORMAT "&organization_id=%" G_GINT64_FORMAT,
		                       foreign_product, foreign);
		g_assert_cmpuint(server_fixture_request(fixture, "GET", path, cookie, NULL,
		                                        &body, NULL), ==, 404);
		g_assert_null(strstr(body, "Foreign"));
		g_clear_pointer(&path, g_free);
		g_clear_pointer(&body, g_free);

		path = g_strdup_printf("/api/v1/reports/price_history?period=all&product_id=%"
		                       G_GINT64_FORMAT, foreign_product);
		g_assert_cmpuint(server_fixture_request(fixture, "GET", path, cookie, NULL,
		                                        &body, NULL), ==, 404);
		g_assert_null(strstr(body, "Foreign"));
	}

	/* The generic aggregate has no existence check to refuse with: it
	 * answers, and counts none of the other organization's goals. */
	{
		g_autofree gchar *path = NULL;
		g_autofree gchar *body = NULL;

		path = g_strdup_printf("/api/v1/reports/aggregate?period=all&type=goal"
		                       "&group_by=name&organization_id=%" G_GINT64_FORMAT,
		                       foreign);
		server_fixture_request(fixture, "GET", path, cookie, NULL, &body, NULL);
		g_assert_null(strstr(body, "Foreign"));
	}

	/* The pages and their pickers. The member's own organization is
	 * answered with its names, so their absence below means something. */
	{
		g_autofree gchar *body = NULL;

		g_assert_cmpuint(server_fixture_request(fixture, "GET",
			"/reports/goal_materials?period=all", cookie, NULL, &body, NULL), ==, 200);
		g_assert_nonnull(strstr(body, "HomeGoal"));
		g_clear_pointer(&body, g_free);
		/* Refused for want of a product, and drawn with its picker. */
		server_fixture_request(fixture, "GET", "/reports/price_history?period=all",
		                       cookie, NULL, &body, NULL);
		g_assert_nonnull(strstr(body, "HomeProduct"));
		g_clear_pointer(&body, g_free);
		g_assert_cmpuint(server_fixture_request(fixture, "GET",
			"/api/v1/reports/recipe_margin?period=all", cookie, NULL, &body, NULL), ==, 200);
		g_assert_nonnull(strstr(body, "HomeRecipe"));
	}

	for (i = 0; NULL != reports[i]; i++)
	{
		g_autofree gchar *path = NULL;
		g_autofree gchar *body = NULL;

		path = g_strdup_printf("/reports/%s?period=all&organization_id=%"
		                       G_GINT64_FORMAT, reports[i], foreign);
		server_fixture_request(fixture, "GET", path, cookie, NULL, &body, NULL);
		g_assert_nonnull(body);
		g_assert_null(strstr(body, "Foreign"));
	}

	{
		g_autofree gchar *path = NULL;
		g_autofree gchar *body = NULL;

		path = g_strdup_printf("/reports/price_history?period=all&organization_id=%"
		                       G_GINT64_FORMAT, foreign);
		server_fixture_request(fixture, "GET", path, cookie, NULL, &body, NULL);
		g_assert_nonnull(body);
		g_assert_null(strstr(body, "Foreign"));
	}

	/* A craft of the member's own recipe at the other organization's
	 * location: refused, and the location is a number, not a name. */
	{
		g_autofree gchar *path = NULL;
		g_autofree gchar *json = NULL;
		g_autofree gchar *body = NULL;
		g_autofree gchar *number = NULL;
		guint status;

		path = g_strdup_printf("/api/v1/recipe/%" G_GINT64_FORMAT "/actions/craft",
		                       home_recipe);
		json = g_strdup_printf("{\"times\":1,\"location_id\":%" G_GINT64_FORMAT "}",
		                       foreign_location);
		status = server_fixture_json(fixture, "POST", path, cookie, json, &body);
		g_assert_cmpuint(status, >=, 400);
		g_assert_nonnull(body);
		g_assert_null(strstr(body, "ForeignLocation"));
		number = g_strdup_printf("location #%" G_GINT64_FORMAT, foreign_location);
		g_assert_nonnull(strstr(body, number));
	}
}

static GError *
orgaccess_proposal_veto(VentureAccessPolicy *policy, gpointer actor, const gchar *action, VentureEntity *entity, gpointer data)
{
	return 0 == g_strcmp0(action, "write") ? g_error_new_literal(VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED, "Plugin refuses this proposal") : NULL;
}

static void
test_orgaccess_viewer_proposal(ServerFixture *fixture, gconstpointer user_data)
{
	g_autoptr(VentureEntity) member = NULL;
	g_autoptr(GPtrArray) pending = NULL;
	g_autofree gchar *cookie = NULL;
	g_autofree gchar *json = NULL;
	g_autofree gchar *form = NULL;
	gint64 id;
	gint64 org = venture_context_get_default_organization_id(fixture->context);
	server_fixture_create_user(fixture, "proposal-viewer", "password", VENTURE_USER_ROLE_EDITOR, &id);
	member = g_object_new(VENTURE_TYPE_ORGANIZATION_MEMBERSHIP, "user-id", id, "organization-id", org,
		"role", VENTURE_ORGANIZATION_ROLE_VIEWER, "active", TRUE, NULL);
	g_assert_true(venture_database_save(fixture->database, member, NULL, NULL));
	cookie = server_fixture_login(fixture, "proposal-viewer", "password");
	if (NULL != user_data)
		g_signal_connect(venture_database_get_access_policy(fixture->database), "decide", G_CALLBACK(orgaccess_proposal_veto), NULL);
	json = g_strdup_printf("{\"name\":\"REST proposal\",\"organization_id\":%" G_GINT64_FORMAT "}", org);
	g_assert_cmpuint(server_fixture_json(fixture, "POST", "/api/v1/company", cookie, json, NULL), ==, NULL != user_data ? 403 : 202);
	form = g_strdup_printf("name=Form+proposal&organization_id=%" G_GINT64_FORMAT, org);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/e/company", cookie, form, NULL, NULL), ==, NULL != user_data ? 403 : 202);
	pending = venture_confirmation_store_list_pending(venture_context_get_confirmations(fixture->context));
	g_assert_cmpuint(pending->len, ==, NULL != user_data ? 0 : 2);
}

static void
test_orgaccess_account_only(ServerFixture *fixture, gconstpointer user_data)
{
	g_autofree gchar *cookie = NULL;
	g_autoptr(VentureEntity) user = NULL;
	gint64 id;
	server_fixture_create_user(fixture, "account-only", "password", VENTURE_USER_ROLE_EDITOR, &id);
	cookie = server_fixture_login(fixture, "account-only", "password");
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/", cookie, NULL, NULL, NULL), ==, 302);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/account/password", cookie,
		"current_password=password&new_password=new-long-password&confirm_password=new-long-password", NULL, NULL), ==, 302);
	user = venture_database_get(fixture->database, VENTURE_TYPE_USER, id, NULL);
	g_assert_true(venture_user_check_password(VENTURE_USER(user), "new-long-password"));
}

/* The cookie of a Set-Cookie header, without its attributes. */
static gchar *
cookie_of(const gchar *set_cookie)
{
	g_assert_nonnull(set_cookie);

	return g_strndup(set_cookie, strcspn(set_cookie, ";"));
}

/*
 * What breaks if this regresses: a password is changed because somebody else
 * has it, and the session they opened with it goes on for days. The browser
 * that made the change stays signed in -- through the account page, the
 * owner's list and the API alike -- and nobody else's session is touched.
 */
static void
test_auth_password_change_ends_other_sessions(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *mine = NULL;
	g_autofree gchar *stolen = NULL;
	g_autofree gchar *owner = NULL;
	g_autofree gchar *set_cookie = NULL;
	g_autofree gchar *renewed = NULL;
	g_autofree gchar *path = NULL;
	gint64 id;
	gint64 owner_id;

	(void)user_data;

	server_fixture_create_user(fixture, "changer", "old-password",
	                           VENTURE_USER_ROLE_EDITOR, &id);
	server_fixture_create_user(fixture, "boss", "boss-password",
	                           VENTURE_USER_ROLE_OWNER, &owner_id);
	mine = server_fixture_login(fixture, "changer", "old-password");
	stolen = server_fixture_login(fixture, "changer", "old-password");
	owner = server_fixture_login(fixture, "boss", "boss-password");

	/* A session's age is kept to the microsecond; let some pass. */
	g_usleep(2000);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/account/password",
		mine, "current_password=old-password&new_password=new-long-password"
		"&confirm_password=new-long-password", NULL, &set_cookie), ==, 302);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/account", stolen,
		NULL, NULL, NULL), ==, 302);
	renewed = cookie_of(set_cookie);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/account", renewed,
		NULL, NULL, NULL), ==, 200);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/users", owner,
		NULL, NULL, NULL), ==, 200);

	/* An owner's reset ends every session of the account, and hands the
	 * owner no session of somebody else's. */
	g_clear_pointer(&set_cookie, g_free);
	g_usleep(2000);
	path = g_strdup_printf("/users/%" G_GINT64_FORMAT "/password", id);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", path, owner,
		"new_password=reset-long-password", NULL, &set_cookie), ==, 302);
	g_assert_null(set_cookie);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/account", renewed,
		NULL, NULL, NULL), ==, 302);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/users", owner,
		NULL, NULL, NULL), ==, 200);

	/* The owner's own, from the same list and then from the API. */
	g_usleep(2000);
	g_free(path);
	path = g_strdup_printf("/users/%" G_GINT64_FORMAT "/password", owner_id);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", path, owner,
		"new_password=boss-second-password", NULL, &set_cookie), ==, 302);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/users", owner,
		NULL, NULL, NULL), ==, 302);
	g_free(owner);
	owner = cookie_of(set_cookie);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/users", owner,
		NULL, NULL, NULL), ==, 200);

	g_usleep(2000);
	g_free(path);
	path = g_strdup_printf("/api/v1/user/%" G_GINT64_FORMAT, owner_id);
	g_assert_cmpuint(server_fixture_json(fixture, "PATCH", path, owner,
		"{\"password\":\"boss-third-password\"}", NULL), ==, 200);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/users", owner,
		NULL, NULL, NULL), ==, 302);
}

/*
 * What breaks if this regresses: a contact's page lists the unfinished
 * personal-link answers bound to it, which is what the sensitive reference on
 * the draft exists not to say.
 */
static void
test_auth_related_skips_sensitive_references(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureEntity) contact = NULL;
	g_autofree gchar *cookie = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *body = NULL;
	g_autofree gchar *sql = NULL;
	g_autoptr(GError) error = NULL;
	gint64 org;

	(void)user_data;

	org = venture_context_get_default_organization_id(fixture->context);
	contact = g_object_new(VENTURE_TYPE_CONTACT, "name", "Bound",
	                       "organization-id", org, NULL);
	g_assert_true(venture_database_save(fixture->database, contact, NULL, NULL));

	/* Only the forms service may write a draft; this is one it wrote. */
	sql = g_strdup_printf("INSERT INTO form_drafts (uuid, organization_id,"
		" version, created_at, updated_at, form_id, version_id, name, contact_id)"
		" VALUES ('bound-draft', %" G_GINT64_FORMAT ", 1, '2026-01-01T00:00:00Z',"
		" '2026-01-01T00:00:00Z', 1, 1, 'Draft', %" G_GINT64_FORMAT ")", org,
		venture_entity_get_id(contact));
	venture_database_execute(fixture->database, sql, NULL, &error);
	g_assert_no_error(error);

	server_fixture_create_user(fixture, "related-owner", "password",
	                           VENTURE_USER_ROLE_OWNER, NULL);
	cookie = server_fixture_login(fixture, "related-owner", "password");
	path = g_strdup_printf("/e/contact/%" G_GINT64_FORMAT,
	                       venture_entity_get_id(contact));
	g_assert_cmpuint(server_fixture_request(fixture, "GET", path, cookie, NULL,
		&body, NULL), ==, 200);
	g_assert_null(strstr(body, "/e/form_draft/"));
}

/*
 * What breaks if this regresses: the list page's bulk route edits and deletes
 * what every other route refuses to touch -- the audit log first of all.
 */
static void
test_auth_bulk_refuses_unwritable_types(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureEntity) company = NULL;
	g_autoptr(VentureEntity) entry = NULL;
	g_autoptr(VentureEntity) after = NULL;
	g_autoptr(VentureQuery) query = NULL;
	g_autofree gchar *cookie = NULL;
	g_autofree gchar *edit = NULL;
	g_autofree gchar *remove = NULL;
	g_autofree gchar *summary = NULL;

	(void)user_data;

	company = g_object_new(VENTURE_TYPE_COMPANY, "name", "Audited",
		"organization-id", venture_context_get_default_organization_id(fixture->context),
		NULL);
	g_assert_true(venture_database_save(fixture->database, company, NULL, NULL));
	server_fixture_create_user(fixture, "bulk-owner", "password",
	                           VENTURE_USER_ROLE_OWNER, NULL);
	cookie = server_fixture_login(fixture, "bulk-owner", "password");
	query = venture_query_new(VENTURE_TYPE_AUDIT_ENTRY);
	venture_query_set_limit(query, 1);
	entry = venture_database_find_one(fixture->database, query, NULL);
	g_assert_nonnull(entry);

	edit = g_strdup_printf("ids=%" G_GINT64_FORMAT "&field=target_label&value=forged",
	                       venture_entity_get_id(entry));
	remove = g_strdup_printf("ids=%" G_GINT64_FORMAT "&action=delete",
	                         venture_entity_get_id(entry));
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/e/audit_entry/bulk", cookie, edit, NULL, NULL), ==, 403);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/e/audit_entry/bulk", cookie, remove, NULL, NULL), ==, 403);
	after = venture_database_get(fixture->database, VENTURE_TYPE_AUDIT_ENTRY,
	                             venture_entity_get_id(entry), NULL);
	g_assert_nonnull(after);
	g_assert_false(venture_entity_is_deleted(after));
	g_object_get(after, "target-label", &summary, NULL);
	g_assert_cmpstr(summary, !=, "forged");
}

static GError *
orgaccess_export_veto(VentureAccessPolicy *policy, gpointer actor, const gchar *action, VentureEntity *entity, gpointer data)
{
	return 0 == g_strcmp0(action, "export") ? g_error_new_literal(VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED, "Export veto") : NULL;
}
static void
test_orgaccess_export_signal(ServerFixture *fixture, gconstpointer user_data)
{
	g_autoptr(VentureEntity) company = g_object_new(VENTURE_TYPE_COMPANY, "name", "PrivateBoundaryMarker",
		"organization-id", venture_context_get_default_organization_id(fixture->context), NULL);
	g_autofree gchar *cookie = NULL;
	g_autofree gchar *body = NULL;
	g_assert_true(venture_database_save(fixture->database, company, NULL, NULL));
	server_fixture_create_user(fixture, "export-owner", "password", VENTURE_USER_ROLE_OWNER, NULL);
	cookie = server_fixture_login(fixture, "export-owner", "password");
	g_signal_connect(venture_database_get_access_policy(fixture->database), "decide", G_CALLBACK(orgaccess_export_veto), NULL);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/e/company/export", cookie, NULL, &body, NULL), ==, 200);
	g_assert_null(strstr(body, "PrivateBoundaryMarker"));
}

/* The list page renders type-level actions for the active organization.
 * The registry prototype is shared by every request and every other
 * reader of a type's specs, so the organization must not be written to it. */
static void
test_orgaccess_list_leaves_prototype_untouched(ServerFixture *fixture, gconstpointer user_data)
{
	VentureEntity *prototype;
	g_autofree gchar *cookie = NULL;
	g_autofree gchar *body = NULL;

	prototype = venture_entity_registry_get_prototype(
		venture_context_get_entity_registry(fixture->context), "company");
	g_assert_nonnull(prototype);
	g_assert_cmpint(venture_entity_get_organization_id(prototype), ==, 0);
	server_fixture_create_user(fixture, "list-owner", "password", VENTURE_USER_ROLE_OWNER, NULL);
	cookie = server_fixture_login(fixture, "list-owner", "password");
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/e/company", cookie, NULL, &body, NULL), ==, 200);
	g_assert_cmpint(venture_entity_get_organization_id(prototype), ==, 0);
}

static void
orgaccess_cli_wait(GObject *source, GAsyncResult *result, gpointer data)
{
	gboolean *done = data;
	g_assert_true(g_subprocess_wait_finish(G_SUBPROCESS(source), result, NULL));
	*done = TRUE;
}

/* Type-level actions must carry the nested journal's organization into the
 * confirmation, enforce proposal vetoes, and recheck authority at approval. */
/* Public capabilities are independent of unrelated local sessions. A signed
 * in user without memberships must get the same form/quote rights as a guest. */
static void
test_orgaccess_public_capabilities(ServerFixture *fixture, gconstpointer unused)
{
	gint64 org = venture_context_get_default_organization_id(fixture->context);
	g_autoptr(VentureEntity) form = g_object_new(VENTURE_TYPE_LEAD_FORM, "organization-id", org,
		"name", "Capture", "public-token", "access-capture", "active", TRUE, NULL);
	g_autoptr(VentureEntity) company = g_object_new(VENTURE_TYPE_COMPANY, "organization-id", org, "name", "Buyer", NULL);
	g_autoptr(VentureEntity) quote = NULL;
	g_autoptr(VentureEntity) line = NULL;
	g_autoptr(VentureEntity) action = NULL;
	g_autoptr(VentureMoney) amount = venture_money_new_for_currency(1000, "USD");
	g_autoptr(GError) error = NULL;
	g_autofree gchar *cookie = NULL, *token = NULL, *path = NULL, *accept = NULL;
	gint state;
	server_fixture_create_user(fixture, "outside-user", "password", VENTURE_USER_ROLE_EDITOR, NULL);
	cookie = server_fixture_login(fixture, "outside-user", "password");
	/* The stop link is the credential. No membership must not send it to /account. */
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/sequences/u/not-a-real-token", cookie, NULL, NULL, NULL), ==, 200);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/sequences/u/not-a-real-token", cookie, "List-Unsubscribe=One-Click", NULL, NULL), ==, 404);
	g_assert_true(venture_database_save(fixture->database, form, NULL, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(server_fixture_json(fixture, "POST", "/f/access-capture", cookie, "{\"name\":\"Incoming lead\"}", NULL), ==, 200);
	g_assert_cmpuint(server_fixture_json(fixture, "POST", "/f/invalid-token", cookie, "{\"name\":\"No lead\"}", NULL), ==, 404);
	g_assert_true(venture_database_save(fixture->database, company, NULL, &error));
	g_assert_no_error(error);
	quote = g_object_new(VENTURE_TYPE_QUOTE, "organization-id", org, "number", "CAPABILITY-1",
		"company-id", venture_entity_get_id(company), "currency", "USD", NULL);
	g_assert_true(venture_database_save(fixture->database, quote, NULL, &error));
	g_assert_no_error(error);
	line = g_object_new(VENTURE_TYPE_QUOTE_LINE, "organization-id", org,
		"quote-id", venture_entity_get_id(quote), "description", "Service", "quantity", (gint64)1, "unit-price", amount, NULL);
	g_assert_true(venture_database_save(fixture->database, line, NULL, &error));
	g_assert_no_error(error);
	{
		g_autoptr(VentureEntity) current = venture_database_get(fixture->database, VENTURE_TYPE_QUOTE, venture_entity_get_id(quote), &error);
		g_assert_no_error(error);
		action = g_object_new(VENTURE_TYPE_QUOTE_ACTION, "organization-id", org,
			"quote-id", venture_entity_get_id(quote), "action", "send", "expected-version", venture_entity_get_version(current), NULL);
	}
	g_assert_true(venture_database_save(fixture->database, action, NULL, &error));
	g_assert_no_error(error);
	{
		gint64 id = venture_entity_get_id(quote);
		g_clear_object(&quote);
		quote = venture_database_get(fixture->database, VENTURE_TYPE_QUOTE, id, &error);
	}
	g_assert_no_error(error);
	g_object_get(quote, "acceptance-token", &token, NULL);
	g_assert_nonnull(token);
	path = g_strconcat("/q/", token, NULL);
	accept = g_strconcat(path, "/accept", NULL);
	g_assert_cmpuint(server_fixture_json(fixture, "GET", path, cookie, NULL, NULL), ==, 200);
	g_assert_cmpuint(server_fixture_json(fixture, "GET", "/q/invalid-token", cookie, NULL, NULL), ==, 404);
	g_assert_cmpuint(server_fixture_json(fixture, "POST", accept, cookie, "{\"accepted_by\":\"Buyer\"}", NULL), ==, 200);
	{
		g_autoptr(VentureEntity) current = venture_database_get(fixture->database, VENTURE_TYPE_QUOTE, venture_entity_get_id(quote), &error);
		g_assert_no_error(error);
		g_object_get(current, "status", &state, NULL);
		g_assert_cmpint(state, ==, VENTURE_QUOTE_ACCEPTED);
	}
}

/* The forms door is the one set of routes a stranger reaches with no
 * session: the hosted page, the fragment, the schema, the loader and the
 * post. A signed-in user with no membership gets exactly what a guest
 * gets; the capability is the token, never the cookie. Anything past the
 * documented shapes is not public. */
/* A file ID is a reference, not a download capability. Authority comes
 * from the actual response, including organization and sensitive ownership. */
static void
test_forms_upload_authority(ServerFixture *f, gconstpointer data)
{
	gint64 org = venture_context_get_default_organization_id(f->context);
	g_autoptr(VentureEntity) form = g_object_new(VENTURE_TYPE_FORM, "organization-id", org, "name", "Files", "public-token", "auth-files", "state", VENTURE_FORM_LIVE, NULL), field = NULL, version = NULL, upload = NULL;
	g_autoptr(GDateTime) now = venture_time_now(), then = g_date_time_add_seconds(now, -60);
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_FORM_UPLOAD);
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) bytes = NULL;
	g_autofree gchar *ticket = NULL, *body = NULL, *url = NULL, *viewer = NULL, *owner = NULL, *outsider = NULL, *text = NULL;
	gint64 id;
	(void)data;
	g_assert_true(venture_database_save(f->database, form, NULL, &error)); g_assert_no_error(error);
	field = g_object_new(VENTURE_TYPE_FORM_FIELD, "organization-id", org, "form-id", venture_entity_get_id(form), "key", "file", "label", "File", "kind", VENTURE_FORM_FIELD_FILE, "sensitive", data != NULL, NULL);
	g_assert_true(venture_database_save(f->database, field, NULL, &error)); g_assert_no_error(error);
	version = venture_forms_publish(f->database, form, NULL, &error); g_assert_no_error(error);
	id = venture_entity_get_id(form); g_clear_object(&form); form = venture_database_get(f->database, VENTURE_TYPE_FORM, id, NULL);
	ticket = venture_forms_ticket_new(form, then);
	body = g_strdup_printf("--files\r\nContent-Disposition: form-data; name=\"_vf_t\"\r\n\r\n%s\r\n--files\r\nContent-Disposition: form-data; name=\"file\"; filename=\"private.txt\"\r\nContent-Type: image/png\r\n\r\nPrivate resume bytes\r\n--files--\r\n", ticket);
	bytes = g_bytes_new(body, strlen(body));
	g_assert_cmpuint(server_fixture_post_raw(f, "/pub/form/auth-files", NULL, "multipart/form-data; boundary=files", bytes, NULL), ==, 200);
	upload = venture_database_find_one(f->database, query, &error); g_assert_no_error(error); g_assert_nonnull(upload);
	url = g_strdup_printf("/forms/uploads/%" G_GINT64_FORMAT, venture_entity_get_id(upload));
	server_fixture_create_member(f, "file-viewer", "password", VENTURE_USER_ROLE_VIEWER, NULL);
	server_fixture_create_member(f, "file-owner", "password", VENTURE_USER_ROLE_OWNER, NULL);
	server_fixture_create_user(f, "file-outsider", "password", VENTURE_USER_ROLE_EDITOR, &id);
	{
		g_autoptr(VentureEntity) other = g_object_new(VENTURE_TYPE_ORGANIZATION, "name", "Other uploads organization", NULL), membership = NULL;
		g_assert_true(venture_database_save(f->database, other, NULL, &error)); g_assert_no_error(error);
		membership = g_object_new(VENTURE_TYPE_ORGANIZATION_MEMBERSHIP, "organization-id", venture_entity_get_id(other), "user-id", id, "role", VENTURE_ORGANIZATION_ROLE_VIEWER, "active", TRUE, NULL);
		g_assert_true(venture_database_save(f->database, membership, NULL, &error)); g_assert_no_error(error);
	}
	viewer = server_fixture_login(f, "file-viewer", "password"); owner = server_fixture_login(f, "file-owner", "password"); outsider = server_fixture_login(f, "file-outsider", "password");
	g_assert_cmpuint(server_fixture_get_anonymous(f, url), ==, 302);
	g_assert_cmpuint(server_fixture_request(f, "GET", url, outsider, NULL, NULL, NULL), ==, 404);
	g_assert_cmpuint(server_fixture_request(f, "GET", url, viewer, NULL, NULL, NULL), ==, data != NULL ? 404 : 200);
	g_assert_cmpuint(server_fixture_request(f, "GET", url, owner, NULL, &text, NULL), ==, 200);
	g_assert_cmpstr(text, ==, "Private resume bytes");
	{
		g_autofree gchar *definition = g_strdup_printf("/api/v1/forms/%" G_GINT64_FORMAT "/definition", venture_entity_get_id(form));
		g_assert_cmpuint(server_fixture_get_anonymous(f, definition), ==, 401);
		g_assert_cmpuint(server_fixture_request(f, "GET", definition, outsider, NULL, NULL, NULL), ==, 404);
		g_assert_cmpuint(server_fixture_request(f, "GET", definition, viewer, NULL, NULL, NULL), ==, 200);
	}

}

/* A capability is its own authority. An unrelated site's logged-in user
 * must neither restrict nor acquire authority over the owner's draft. */
static void
test_forms_resume_session_authority(ServerFixture *f, gconstpointer data)
{
	gint64 org = venture_context_get_default_organization_id(f->context);
	g_autoptr(VentureEntity) form = g_object_new(VENTURE_TYPE_FORM, "organization-id", org, "name", "Resume", "public-token", "session-resume", "state", VENTURE_FORM_LIVE, "allow-resume", TRUE, "public-origin", "https://forms.example.test", NULL), field = NULL, version = NULL;
	g_autoptr(GDateTime) now = venture_time_now(), issued = g_date_time_add_seconds(now, -60);
	g_autoptr(GHashTable) answers = venture_forms_answers_new();
	g_autoptr(VentureFormsStep) saved = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *ticket = NULL, *cookie = NULL;
	const gchar *path;
	gint64 id;
	(void)data;
	g_assert_true(venture_database_save(f->database, form, NULL, &error)); g_assert_no_error(error);
	field = g_object_new(VENTURE_TYPE_FORM_FIELD, "organization-id", org, "form-id", venture_entity_get_id(form), "key", "name", "label", "Name", "position", (gint64)1, NULL);
	g_assert_true(venture_database_save(f->database, field, NULL, &error)); g_assert_no_error(error); g_clear_object(&field);
	field = g_object_new(VENTURE_TYPE_FORM_FIELD, "organization-id", org, "form-id", venture_entity_get_id(form), "key", "next", "label", "Next", "position", (gint64)2, "kind", VENTURE_FORM_FIELD_PAGE_BREAK, NULL);
	g_assert_true(venture_database_save(f->database, field, NULL, &error)); g_assert_no_error(error); g_clear_object(&field);
	field = g_object_new(VENTURE_TYPE_FORM_FIELD, "organization-id", org, "form-id", venture_entity_get_id(form), "key", "email", "label", "Email", "position", (gint64)3, "kind", VENTURE_FORM_FIELD_EMAIL, NULL);
	g_assert_true(venture_database_save(f->database, field, NULL, &error)); g_assert_no_error(error);
	version = venture_forms_publish(f->database, form, NULL, &error); g_assert_no_error(error);
	id = venture_entity_get_id(form); g_clear_object(&form); form = venture_database_get(f->database, VENTURE_TYPE_FORM, id, NULL);
	ticket = venture_forms_ticket_new(form, issued); venture_forms_answers_add(answers, VENTURE_FORMS_TICKET, ticket);
	venture_forms_answers_add(answers, VENTURE_FORMS_MOVE, "save"); venture_forms_answers_add(answers, "name", "Private unfinished answer");
	saved = venture_forms_step(f->database, form, answers, NULL, now, &error); g_assert_no_error(error); g_assert_nonnull(saved); g_assert_nonnull(saved->resume_url);
	path = strstr(saved->resume_url, "/pub/form/"); g_assert_nonnull(path);
	server_fixture_create_user(f, "resume-outsider", "password", VENTURE_USER_ROLE_VIEWER, NULL); cookie = server_fixture_login(f, "resume-outsider", "password");
	g_assert_cmpuint(server_fixture_get_anonymous(f, path), ==, 200);
	g_assert_cmpuint(server_fixture_request(f, "GET", path, cookie, NULL, NULL, NULL), ==, 200);
	g_assert_cmpuint(server_fixture_request(f, "POST", path, cookie, "", NULL, NULL), ==, 200);
	g_assert_cmpuint(server_fixture_get_anonymous(f, path), ==, 404);
}

static void
test_forms_public_door(ServerFixture *fixture, gconstpointer unused)
{
	gint64 org = venture_context_get_default_organization_id(fixture->context);
	g_autoptr(VentureEntity) form = g_object_new(VENTURE_TYPE_FORM, "organization-id", org,
		"name", "Door", "public-token", "door-form", "state", VENTURE_FORM_LIVE, NULL);
	g_autoptr(VentureEntity) field = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GDateTime) now = venture_time_now();
	g_autoptr(GDateTime) then = g_date_time_add_seconds(now, -60);
	g_autofree gchar *cookie = NULL, *ticket = NULL, *escaped = NULL, *body = NULL;
	static const gchar *const gets[] = {
		"/pub/form/door-form", "/pub/form/door-form/fragment", "/pub/form/door-form/schema", "/pub/forms.js", NULL
	};
	guint i;
	(void)unused;
	g_assert_true(venture_database_save(fixture->database, form, NULL, &error));
	g_assert_no_error(error);
	field = g_object_new(VENTURE_TYPE_FORM_FIELD, "organization-id", org, "form-id", venture_entity_get_id(form),
		"key", "name", "label", "Name", "required", TRUE, NULL);
	g_assert_true(venture_database_save(fixture->database, field, NULL, &error));
	g_assert_no_error(error);
	g_object_unref(venture_forms_publish(fixture->database, form, NULL, &error));
	g_assert_no_error(error);
	{
		/* Publishing saved the form; read the version the door will see. */
		gint64 id = venture_entity_get_id(form);
		g_clear_object(&form);
		form = venture_database_get(fixture->database, VENTURE_TYPE_FORM, id, NULL);
	}
	server_fixture_create_user(fixture, "door-outsider", "password", VENTURE_USER_ROLE_EDITOR, NULL);
	cookie = server_fixture_login(fixture, "door-outsider", "password");
	for (i = 0; gets[i] != NULL; i++)
	{
		g_assert_cmpuint(server_fixture_get_anonymous(fixture, gets[i]), ==, 200);
		g_assert_cmpuint(server_fixture_request(fixture, "GET", gets[i], cookie, NULL, NULL, NULL), ==, 200);
	}
	ticket = venture_forms_ticket_new(form, then);
	escaped = g_uri_escape_string(ticket, NULL, TRUE);
	body = g_strdup_printf("_vf_t=%s&name=Guest", escaped);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/pub/form/door-form", NULL, body, NULL, NULL), ==, 200);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/pub/form/door-form", cookie, body, NULL, NULL), ==, 200);
	/* Only the documented shapes are public. */
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/pub/form/door-form/anything"), !=, 200);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/pub/form/door-form/schema", NULL, body, NULL, NULL), !=, 200);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/pub/form/no-such-form"), ==, 404);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/book/no-page/manage/no-capability"), ==, 404);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/book/no-page/manage/no-capability", NULL, "operation=cancel", NULL, NULL), ==, 404);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/pub/form/door-form/resume/no-capability"), ==, 404);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/pub/form/door-form/resume/no-capability", NULL, "", NULL, NULL), ==, 404);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/pub/form/door-form/confirm/no-capability"), ==, 404);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/pub/form/door-form/confirm/no-capability", NULL, "", NULL, NULL), ==, 404);
}

static void
test_orgaccess_create_action(ServerFixture *fixture, gconstpointer user_data)
{
	const gchar *mode = user_data;
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_ACCOUNT);
	g_autoptr(GPtrArray) accounts = venture_database_find(fixture->database, query, NULL);
	g_autoptr(GPtrArray) pending = NULL;
	g_autofree gchar *cookie = NULL;
	g_autofree gchar *body = NULL;
	g_autofree gchar *input = NULL;
	g_autofree gchar *path = NULL;
	gint64 user, org = venture_context_get_default_organization_id(fixture->context);
	guint expected = !g_strcmp0(mode, "veto") ? 403 : !g_strcmp0(mode, "foreign") ? 404 : 202;
	g_assert_cmpuint(accounts->len, >=, 2);
	server_fixture_create_member(fixture, "action-finance", "password", VENTURE_USER_ROLE_EDITOR, &user);
	cookie = server_fixture_login(fixture, "action-finance", "password");
	if (!g_strcmp0(mode, "veto"))
		g_signal_connect(venture_database_get_access_policy(fixture->database), "decide", G_CALLBACK(orgaccess_proposal_veto), NULL);
	input = g_strdup_printf("{\"journal\":{\"organization_id\":%" G_GINT64_FORMAT ",\"source_type\":\"organization\",\"source_id\":%" G_GINT64_FORMAT ",\"currency\":\"USD\",\"occurred_at\":\"2026-01-10\",\"lines\":[{\"account_id\":%" G_GINT64_FORMAT ",\"side\":\"debit\",\"amount\":\"10 USD\"},{\"account_id\":%" G_GINT64_FORMAT ",\"side\":\"credit\",\"amount\":\"10 USD\"}]}}",
		!g_strcmp0(mode, "foreign") ? org + 10000 : org, org,
		venture_entity_get_id(g_ptr_array_index(accounts, 0)), venture_entity_get_id(g_ptr_array_index(accounts, 1)));
	g_assert_cmpuint(server_fixture_json(fixture, "POST", "/api/v1/journal/0/actions/create_and_post?stage=1", cookie, input, &body), ==, expected);
	pending = venture_confirmation_store_list_pending(venture_context_get_confirmations(fixture->context));
	g_assert_cmpuint(pending->len, ==, expected == 202 ? 1 : 0);
	if (expected != 202) return;
	path = g_strdup_printf("/api/v1/confirmations/%s/approve", venture_confirmation_get_id(g_ptr_array_index(pending, 0)));
	g_clear_pointer(&body, g_free);
	g_assert_cmpuint(server_fixture_json(fixture, "GET", "/api/v1/confirmations", cookie, NULL, &body), ==, 200);
	g_assert_nonnull(strstr(body, venture_confirmation_get_id(g_ptr_array_index(pending, 0))));
	if (!g_strcmp0(mode, "revoked"))
	{
		g_autoptr(VentureQuery) members = venture_query_new(VENTURE_TYPE_ORGANIZATION_MEMBERSHIP);
		g_autoptr(VentureEntity) member = NULL;
		venture_query_add_filter_int(members, "user-id", VENTURE_FILTER_OP_EQ, user, NULL);
		member = venture_database_find_one(fixture->database, members, NULL);
		g_object_set(member, "active", FALSE, NULL);
		g_assert_true(venture_database_save(fixture->database, member, NULL, NULL));
	}
	g_assert_cmpuint(server_fixture_json(fixture, "POST", path, cookie, "{}", NULL), ==, !g_strcmp0(mode, "revoked") ? 404 : 200);
	g_clear_object(&query);
	query = venture_query_new(VENTURE_TYPE_JOURNAL);
	g_assert_cmpint(venture_database_count(fixture->database, query, NULL), ==, !g_strcmp0(mode, "revoked") ? 0 : 1);
}

static GError *
orgaccess_action_veto(VentureActionRegistry *registry, VentureAction *action, VentureEntity *entity, gpointer unused)
{
	return g_error_new_literal(VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED, "Posting vetoed by action policy");
}

static void
test_orgaccess_journal_proposal(ServerFixture *fixture, gconstpointer user_data)
{
	g_autoptr(VentureEntity) member = NULL;
	g_autoptr(VentureEntity) journal = NULL;
	g_autoptr(VentureEntity) stored = NULL;
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_ACCOUNT);
	g_autoptr(GPtrArray) accounts = NULL;
	g_autoptr(GPtrArray) pending = NULL;
	g_autoptr(VentureMoney) amount = venture_money_new_for_currency(1000, "USD");
	g_autoptr(GDateTime) date = g_date_time_new_now_utc();
	g_autofree gchar *cookie = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *body = NULL;
	gint64 user;
	gint64 org = venture_context_get_default_organization_id(fixture->context);
	gint state;
	guint i;
	server_fixture_create_user(fixture, "journal-editor", "password", VENTURE_USER_ROLE_EDITOR, &user);
	member = g_object_new(VENTURE_TYPE_ORGANIZATION_MEMBERSHIP, "user-id", user, "organization-id", org,
		"role", VENTURE_ORGANIZATION_ROLE_EDITOR, "active", TRUE, NULL);
	g_assert_true(venture_database_save(fixture->database, member, NULL, NULL));
	journal = g_object_new(VENTURE_TYPE_JOURNAL, "memo", "Proposed journal", "organization-id", org,
		"source-type", "organization", "source-id", org, "currency", "USD", "occurred-at", date, NULL);
	g_assert_true(venture_database_save(fixture->database, journal, NULL, NULL));
	accounts = venture_database_find(fixture->database, query, NULL);
	g_assert_cmpuint(accounts->len, >=, 2);
	for (i = 0; i < 2; i++)
	{
		g_autoptr(VentureEntity) line = g_object_new(VENTURE_TYPE_JOURNAL_LINE,
			"organization-id", org, "journal-id", venture_entity_get_id(journal),
			"account-id", venture_entity_get_id(g_ptr_array_index(accounts, i)),
			"side", i == 0 ? VENTURE_LEDGER_SIDE_DEBIT : VENTURE_LEDGER_SIDE_CREDIT,
			"amount", amount, NULL);
		g_assert_true(venture_database_save(fixture->database, line, NULL, NULL));
	}
	cookie = server_fixture_login(fixture, "journal-editor", "password");
	path = g_strdup_printf("/api/v1/journals/%" G_GINT64_FORMAT "/post", venture_entity_get_id(journal));
	if (0 == g_strcmp0(user_data, "action") || 0 == g_strcmp0(user_data, "action-veto"))
	{
		g_free(path);
		path = g_strdup_printf("/api/v1/journal/%" G_GINT64_FORMAT "/actions/post", venture_entity_get_id(journal));
	}
	if (0 == g_strcmp0(user_data, "ai"))
	{
		g_autoptr(VentureAiService) ai = NULL;
		g_autoptr(AiToolUse) tool = NULL;
		g_autofree gchar *arguments = g_strdup_printf("{\"id\":%" G_GINT64_FORMAT "}", venture_entity_get_id(journal));
		g_autoptr(GError) error = NULL;
		VentureAuthPrincipal principal = { 0 };
		principal.authenticated = TRUE;
		principal.user_id = user;
		principal.role = VENTURE_USER_ROLE_EDITOR;
		g_object_set(fixture->config, "ai-enabled", TRUE, "ai-provider", "ollama", NULL);
		ai = venture_ai_service_new(fixture->context, &error);
		g_assert_no_error(error);
		tool = ai_tool_use_new_from_json_string("post", "venture_journal_post", arguments);
		body = venture_ai_service_execute_tool(ai, tool, &principal, &error);
		g_assert_no_error(error);
		g_assert_nonnull(body);
	}
	else if (0 == g_strcmp0(user_data, "cli"))
	{
		g_autoptr(VentureApiToken) token = venture_api_token_new();
		g_autoptr(GSubprocess) process = NULL;
		g_autofree gchar *secret = NULL;
		g_autofree gchar *url = g_strdup_printf("http://127.0.0.1:%u", fixture->port);
		g_autofree gchar *id = g_strdup_printf("%" G_GINT64_FORMAT, venture_entity_get_id(journal));
		gboolean done = FALSE;
		g_object_set(token, "name", "cli", "user-id", user, "role", VENTURE_USER_ROLE_EDITOR, NULL);
		secret = venture_api_token_generate(token);
		g_assert_true(venture_database_save(fixture->database, VENTURE_ENTITY(token), NULL, NULL));
		process = g_subprocess_new(G_SUBPROCESS_FLAGS_NONE, NULL, VENTURE_TEST_BIN_DIR "/venturectl",
			"--server", url, "--token", secret, "journal", "post", id, NULL);
		g_assert_nonnull(process);
		g_subprocess_wait_async(process, NULL, orgaccess_cli_wait, &done);
		while (!done)
			g_main_context_iteration(NULL, TRUE);
		g_assert_true(g_subprocess_get_successful(process));
	}
	else
		g_assert_cmpuint(server_fixture_json(fixture, "POST", path, cookie, "{}", &body), ==, 202);
	pending = venture_confirmation_store_list_pending(venture_context_get_confirmations(fixture->context));
	g_assert_cmpuint(pending->len, ==, 1);
	stored = venture_database_get(fixture->database, VENTURE_TYPE_JOURNAL, venture_entity_get_id(journal), NULL);
	g_object_get(stored, "state", &state, NULL);
	g_assert_cmpint(state, ==, VENTURE_JOURNAL_DRAFT);
	g_clear_pointer(&path, g_free);
	path = g_strdup_printf("/api/v1/confirmations/%s/approve", venture_confirmation_get_id(g_ptr_array_index(pending, 0)));
	g_assert_cmpuint(server_fixture_json(fixture, "POST", path, cookie, "{}", NULL), ==, 403);
	if (0 == g_strcmp0(user_data, "changed") || 0 == g_strcmp0(user_data, "refresh"))
	{
		g_autoptr(VentureQuery) lines = venture_query_new(VENTURE_TYPE_JOURNAL_LINE);
		g_autoptr(VentureEntity) line = NULL;
		venture_query_add_filter_int(lines, "journal-id", VENTURE_FILTER_OP_EQ, venture_entity_get_id(journal), NULL);
		line = venture_database_find_one(fixture->database, lines, NULL);
		g_object_set(line, "memo", "Changed after proposal", NULL);
		g_assert_true(venture_database_save(fixture->database, line, NULL, NULL));
		if (0 == g_strcmp0(user_data, "refresh"))
		{
			g_autofree gchar *post_path = g_strdup_printf("/api/v1/journals/%" G_GINT64_FORMAT "/post", venture_entity_get_id(journal));
			g_assert_cmpuint(server_fixture_json(fixture, "POST", post_path, cookie, "{}", NULL), ==, 202);
		}
	}
	if (0 == g_strcmp0(user_data, "action-veto"))
		g_signal_connect(venture_database_get_action_registry(fixture->database), "performing", G_CALLBACK(orgaccess_action_veto), NULL);
	if (0 == g_strcmp0(user_data, "header-changed"))
	{
		g_object_set(stored, "memo", "Header changed after proposal", NULL);
		g_assert_true(venture_database_save(fixture->database, stored, NULL, NULL));
	}
	server_fixture_create_member(fixture, "journal-finance", "password", VENTURE_USER_ROLE_EDITOR, NULL);
	g_clear_pointer(&cookie, g_free);
	cookie = server_fixture_login(fixture, "journal-finance", "password");
	g_assert_cmpuint(server_fixture_json(fixture, "POST", path, cookie, "{}", NULL), ==,
		0 == g_strcmp0(user_data, "action-veto") ? 403 : (0 == g_strcmp0(user_data, "changed") || 0 == g_strcmp0(user_data, "header-changed")) ? 409 : 200);
	g_clear_object(&stored);
	stored = venture_database_get(fixture->database, VENTURE_TYPE_JOURNAL, venture_entity_get_id(journal), NULL);
	g_object_get(stored, "state", &state, NULL);
	g_assert_cmpint(state, ==, (0 == g_strcmp0(user_data, "changed") || 0 == g_strcmp0(user_data, "header-changed") || 0 == g_strcmp0(user_data, "action-veto")) ? VENTURE_JOURNAL_DRAFT : VENTURE_JOURNAL_POSTED);

}

static void
test_orgaccess_token_revocation(ServerFixture *fixture, gconstpointer data)
{
	g_autoptr(VentureEntity) user = NULL;
	g_autoptr(VentureApiToken) token = venture_api_token_new();
	g_autoptr(VentureEntity) company = NULL;
	g_autofree gchar *secret = NULL;
	g_autofree gchar *path = NULL;
	gint64 id;
	server_fixture_create_user(fixture, "token-owner", "password", VENTURE_USER_ROLE_OWNER, &id);
	g_object_set(token, "name", "owner-token", "user-id", id, "role", VENTURE_USER_ROLE_OWNER, NULL);
	secret = venture_api_token_generate(token);
	g_assert_true(venture_database_save(fixture->database, VENTURE_ENTITY(token), NULL, NULL));
	company = g_object_new(VENTURE_TYPE_COMPANY, "name", "Token boundary", "organization-id",
		venture_context_get_default_organization_id(fixture->context), NULL);
	g_assert_true(venture_database_save(fixture->database, company, NULL, NULL));
	path = g_strdup_printf("/api/v1/company/%" G_GINT64_FORMAT, venture_entity_get_id(company));
	g_assert_cmpuint(server_fixture_request_ex(fixture, "GET", path, NULL, secret, NULL, NULL, NULL), ==, 200);
	user = venture_database_get(fixture->database, VENTURE_TYPE_USER, id, NULL);
	g_object_set(user, "role", VENTURE_USER_ROLE_EDITOR, NULL);
	g_assert_true(venture_database_save(fixture->database, user, NULL, NULL));
	g_assert_cmpuint(server_fixture_request_ex(fixture, "GET", path, NULL, secret, NULL, NULL, NULL), ==, 404);
	g_object_set(user, "active", FALSE, NULL);
	g_assert_true(venture_database_save(fixture->database, user, NULL, NULL));
	g_assert_cmpuint(server_fixture_request_ex(fixture, "GET", path, NULL, secret, NULL, NULL, NULL), ==, 401);
}

static void
test_orgaccess_wrong_role(ServerFixture *fixture, gconstpointer user_data)
{
	g_autoptr(VentureEntity) company = NULL;
	g_autoptr(VentureEntity) member = NULL;
	g_autofree gchar *cookie = NULL;
	g_autofree gchar *path = NULL;
	gint64 org;
	gint64 user;
	org = venture_context_get_default_organization_id(fixture->context);
	server_fixture_create_user(fixture, "viewer-member", "password", VENTURE_USER_ROLE_EDITOR, &user);
	member = g_object_new(VENTURE_TYPE_ORGANIZATION_MEMBERSHIP, "user-id", user,
		"organization-id", org, "role", VENTURE_ORGANIZATION_ROLE_VIEWER, "active", TRUE, NULL);
	g_assert_true(venture_database_save(fixture->database, member, NULL, NULL));
	company = g_object_new(VENTURE_TYPE_COMPANY, "name", "PrivateBoundaryMarker",
		"organization-id", org, "owner-user-id", user, NULL);
	g_assert_true(venture_database_save(fixture->database, company, NULL, NULL));
	cookie = server_fixture_login(fixture, "viewer-member", "password");
	path = g_strdup_printf("/api/v1/company/%" G_GINT64_FORMAT, venture_entity_get_id(company));
	g_assert_cmpuint(server_fixture_json(fixture, "PATCH", path, cookie,
		"{\"name\":\"Not permitted\"}", NULL), ==, 403);
}

/* Malformed equity input must return validation errors without crashing or posting. */
static void
test_auth_equity_input(ServerFixture *fixture, gconstpointer data)
{
	static const gchar *const invalid[] = {
		"{}", "[]", "{\"amount\":1}", "{\"kind\":\"bogus\",\"amount\":\"10 USD\"}"
	};
	g_autofree gchar *cookie = NULL;
	guint i;
	(void)data;
	server_fixture_create_member(fixture, "equity-owner", "equity-password",
		VENTURE_USER_ROLE_OWNER, NULL);
	cookie = server_fixture_login(fixture, "equity-owner", "equity-password");
	for (i = 0; i < G_N_ELEMENTS(invalid); i++)
	{
		g_autoptr(GBytes) body = g_bytes_new(invalid[i], strlen(invalid[i]));
		g_assert_cmpuint(server_fixture_post_raw(fixture, "/api/v1/equity/post", cookie,
			"application/json", body, NULL), ==, SOUP_STATUS_UNPROCESSABLE_ENTITY);
	}
}

/*
 * The customer health sweep reads a whole organisation's customers and
 * writes a next action for each red one, so it is judged in the
 * organisation it names: a global editor with no membership there is
 * refused, a member is not, and naming an organisation the member is not
 * in is refused too.
 */
static void
test_auth_health_sweep_is_judged_in_its_organization(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *outsider = NULL;
	g_autofree gchar *member = NULL;
	g_autofree gchar *path = NULL;

	(void)user_data;

	path = g_strdup_printf("/api/v1/customers/health/sweep?organization_id=%" G_GINT64_FORMAT,
		venture_context_get_default_organization_id(fixture->context));

	server_fixture_create_user(fixture, "oscar", "o-long-password",
	                           VENTURE_USER_ROLE_EDITOR, NULL);
	outsider = server_fixture_login(fixture, "oscar", "o-long-password");
	g_assert_nonnull(outsider);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", path, outsider,
	                                        "{}", NULL, NULL),
	                 ==, SOUP_STATUS_FORBIDDEN);

	server_fixture_create_member(fixture, "mira", "m-long-password",
	                             VENTURE_USER_ROLE_EDITOR, NULL);
	member = server_fixture_login(fixture, "mira", "m-long-password");
	g_assert_nonnull(member);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", path, member,
	                                        "{}", NULL, NULL),
	                 ==, SOUP_STATUS_OK);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/customers/health/sweep?organization_id=999999", member,
		"{}", NULL, NULL),
		==, SOUP_STATUS_FORBIDDEN);
}

/*
 * Calendar accounts follow the same explicit delegation as mail accounts.
 * A calendar_event link is the sync's memory of both sides; nobody edits it.
 */
static void
test_auth_calendar_account_delegation(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *editor = NULL;
	g_autofree gchar *owner = NULL;

	(void)user_data;

	server_fixture_create_member(fixture, "cal-editor", "e-long-password",
	                           VENTURE_USER_ROLE_EDITOR, NULL);
	editor = server_fixture_login(fixture, "cal-editor", "e-long-password");
	g_assert_nonnull(editor);

	g_assert_cmpuint(server_fixture_request(fixture, "GET",
	                                        "/api/v1/calendar_account", editor,
	                                        NULL, NULL, NULL),
	                 ==, SOUP_STATUS_OK);
	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/calendar_account", editor,
		"{\"url\":\"https://attacker.example/\",\"owner\":\"ben\",\"secret_env\":\"VENTURE_SMTP_PASSWORD\"}",
		NULL, NULL),
		==, SOUP_STATUS_FORBIDDEN);

	server_fixture_create_member(fixture, "cal-owner", "o-long-password",
	                           VENTURE_USER_ROLE_OWNER, NULL);
	owner = server_fixture_login(fixture, "cal-owner", "o-long-password");
	g_assert_nonnull(owner);

	g_assert_cmpuint(server_fixture_request(fixture, "GET",
	                                        "/api/v1/calendar_account", owner,
	                                        NULL, NULL, NULL),
	                 ==, SOUP_STATUS_OK);

	g_assert_cmpuint(server_fixture_request(fixture, "POST",
		"/api/v1/calendar_event", owner,
		"{\"uid\":\"x\",\"uid_key\":\"1:x\"}", NULL, NULL),
		==, SOUP_STATUS_FORBIDDEN);

	/* Booking pages are ordinary editor configuration. */
	g_assert_cmpuint(server_fixture_request(fixture, "GET",
	                                        "/api/v1/booking_page",
	                                        editor, NULL, NULL, NULL),
	                 ==, SOUP_STATUS_OK);
}

/*
 * The sidebar, as drawn, asks its questions in order right after the
 * overview, and every page it gathers appears once, under its question. A
 * heading the regrouping emptied (Sales pipelines, whose one row is now
 * under Growth; Money and Accounting, folded into Bank and Books) is not
 * drawn over nothing. Every heading after the overview folds, and the one
 * holding the current page is the one drawn open. With a module off, its
 * row goes -- exactly as before -- and the question keeps its heading as
 * long as another row answers it.
 */
/* Switching the view must not turn business modules off for the neighbor. */
static void
test_auth_household_member_forms(ServerFixture *fixture, gconstpointer user_data)
{
	g_autofree gchar *cookie = NULL, *page = NULL;
	gchar *start, *end;
	(void)user_data;
	server_fixture_create_member(fixture, "household-first", "fixture-password-one", VENTURE_USER_ROLE_EDITOR, NULL);
	server_fixture_create_member(fixture, "household-second", "fixture-password-two", VENTURE_USER_ROLE_EDITOR, NULL);
	cookie = server_fixture_login(fixture, "household-first", "fixture-password-one");
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/e/household_share/new", cookie, NULL, &page, NULL), ==, SOUP_STATUS_OK);
	start = strstr(page, "<select name=\"payer-id\"");
	g_assert_nonnull(start);
	end = strstr(start, "</select>");
	g_assert_nonnull(end);
	*end = '\0';
	g_assert_nonnull(strstr(start, "household-first"));
	g_assert_nonnull(strstr(start, "household-second"));
	g_clear_pointer(&page, g_free);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/e/account/new", cookie, NULL, &page, NULL), ==, SOUP_STATUS_OK);
	start = strstr(page, "<select name=\"private-owner-id\"");
	g_assert_nonnull(start);
	end = strstr(start, "</select>");
	g_assert_nonnull(end);
	*end = '\0';
	g_assert_nonnull(strstr(start, "household-first"));
	g_assert_null(strstr(start, "household-second"));
}

static void
test_auth_household_navigation(ServerFixture *fixture, gconstpointer user_data)
{
	g_autoptr(VentureVenture) home = venture_venture_new();
	g_autoptr(VentureVenture) business = venture_venture_new();
	g_autofree gchar *cookie = NULL;
	g_autofree gchar *chosen = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *view_cookie = NULL;
	g_autofree gchar *page = NULL;
	g_autofree gchar *palette = NULL;
	gint64 org;
	const gchar *nav;
	gchar *end;
	gsize i;
	static const gchar *const hidden[] = {
		"/e/invoice", "/quotes/compose", "/e/contact", "/e/company",
		"/payroll", "/tax", "/e/inventory_item", "/deals"
	};
	static const gchar *const labels[] = {
		"Money", "Income", "Spending", "Bills", "Budgets", "Goals", "Documents", "Reports",
		"Bank accounts", "Statement lines", "Category rules", "Transfers", "Due calendar", "Subscriptions", "Repeating bills"
	};
	(void)user_data;
	org = venture_context_get_default_organization_id(fixture->context);
	g_object_set(home, "name", "Maple home", "venture-type", "household", "organization-id", org, NULL);
	g_object_set(business, "name", "Maple workshop", "venture-type", "books", "organization-id", org, NULL);
	g_assert_true(venture_database_save(fixture->database, VENTURE_ENTITY(home), NULL, NULL));
	g_assert_true(venture_database_save(fixture->database, VENTURE_ENTITY(business), NULL, NULL));
	server_fixture_create_member(fixture, "rowan", "a-long-password", VENTURE_USER_ROLE_ADMIN, NULL);
	cookie = server_fixture_login(fixture, "rowan", "a-long-password");
	path = g_strdup_printf("/view/venture/%" G_GINT64_FORMAT, venture_entity_get_id(VENTURE_ENTITY(home)));
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, path), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", path, cookie, NULL, NULL, &view_cookie), ==, SOUP_STATUS_FOUND);
	g_assert_nonnull(view_cookie);
	end = strchr(view_cookie, ';');
	if (end != NULL) *end = '\0';
	chosen = g_strconcat(cookie, "; ", view_cookie, NULL);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/e/expense", chosen, NULL, &page, NULL), ==, SOUP_STATUS_OK);
	nav = strstr(page, "<nav class=\"sidebar\"");
	g_assert_nonnull(nav);
	end = strstr((gchar *)nav, "</nav>");
	g_assert_nonnull(end);
	*end = '\0';
	for (i = 0; i < G_N_ELEMENTS(labels); i++) g_assert_nonnull(strstr(nav, labels[i]));
	for (i = 0; i < G_N_ELEMENTS(hidden); i++) g_assert_null(strstr(nav, hidden[i]));
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/api/v1/palette", chosen, NULL, &palette, NULL), ==, SOUP_STATUS_OK);
	for (i = 0; i < G_N_ELEMENTS(hidden); i++) g_assert_null(strstr(palette, hidden[i]));
	g_assert_nonnull(strstr(palette, "Spending"));
	{
		g_autofree gchar *disabled = NULL;
		venture_config_set_module_enabled(fixture->config, "goals", FALSE);
		g_assert_cmpuint(server_fixture_request(fixture, "GET", "/e/expense", chosen, NULL, &disabled, NULL), ==, SOUP_STATUS_OK);
		g_assert_null(strstr(disabled, "href=\"/e/goal\""));
		g_assert_null(strstr(disabled, "class=\"nav-section\">Goals<"));
		venture_config_set_module_enabled(fixture->config, "goals", TRUE);
	}

	/* The household default is a rendered envelope report, with generated
	 * setup forms reachable from it; names remain text, never HTML. */
	{
		g_autoptr(VentureAccount) category = venture_account_new();
		g_autoptr(VentureBudget) budget = venture_budget_new();
		g_autoptr(VentureBudgetLine) line = venture_budget_line_new();
		g_autoptr(VentureMoney) money = venture_money_new_for_currency(10000, "USD");
		g_autofree gchar *html = NULL, *json = NULL;
		g_object_set(category, "organization-id", org, "code", "MAPLE-FOOD",
			"name", "Maple <food>", "kind", VENTURE_ACCOUNT_KIND_EXPENSE, NULL);
		g_assert_true(venture_database_save(fixture->database, VENTURE_ENTITY(category), NULL, NULL));
		g_object_set(budget, "organization-id", org, "name", "Maple monthly plan",
			"period", "2027-01", "currency", "USD", "status", "active", NULL);
		g_assert_true(venture_database_save(fixture->database, VENTURE_ENTITY(budget), NULL, NULL));
		g_object_set(line, "organization-id", org, "budget-id", venture_entity_get_id(VENTURE_ENTITY(budget)),
			"account-id", venture_entity_get_id(VENTURE_ENTITY(category)), "period", "2027-01",
			"amount", money, "envelope", TRUE, "rollover", TRUE, NULL);
		g_assert_true(venture_database_save(fixture->database, VENTURE_ENTITY(line), NULL, NULL));
		g_assert_cmpuint(server_fixture_request(fixture, "GET", "/budgets?period=2027-01", chosen, NULL, &html, NULL), ==, SOUP_STATUS_OK);
		g_assert_nonnull(strstr(html, "value=\"envelopes\" selected"));
		g_assert_nonnull(strstr(html, "Left to spend"));
		g_assert_nonnull(strstr(html, "On track"));
		g_assert_nonnull(strstr(html, "Maple &lt;food&gt;"));
		g_assert_null(strstr(html, "Maple <food>"));
		g_assert_nonnull(strstr(html, "href=\"/e/budget_line\""));
		g_assert_cmpuint(server_fixture_request(fixture, "GET",
			"/api/v1/budget_reports?kind=envelopes&period=2027-01", chosen, NULL, &json, NULL), ==, SOUP_STATUS_OK);
		g_assert_nonnull(strstr(json, "On track"));
		g_assert_cmpuint(server_fixture_request(fixture, "GET",
			"/api/v1/budget_reports?kind=envelopes&period=2027-13", chosen, NULL, NULL, NULL), ==, SOUP_STATUS_BAD_REQUEST);
	}

	/* Every offered household page has a real handler. */
	{
		static const gchar *const pages[] = { "/e/sale", "/e/account", "/bankfeed", "/e/vendor_bill", "/budgets", "/e/goal", "/e/document", "/reports",
			"/e/bank_account", "/e/bank_transaction", "/e/bank_rule", "/e/bank_transfer" };
		for (i = 0; i < G_N_ELEMENTS(pages); i++)
		{
			g_test_message("Household destination: %s", pages[i]);
			if (strstr(nav, pages[i]) != NULL)
				g_assert_cmpuint(server_fixture_request(fixture, "GET", pages[i], chosen, NULL, NULL, NULL), ==, SOUP_STATUS_OK);
		}
	}
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/view/venture/not-a-number", cookie, NULL, NULL, NULL), ==, SOUP_STATUS_BAD_REQUEST);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/view/venture/999999", cookie, NULL, NULL, NULL), ==, SOUP_STATUS_NOT_FOUND);

	g_clear_pointer(&page, g_free);
	g_clear_pointer(&path, g_free);
	path = g_strdup_printf("/view/venture/%" G_GINT64_FORMAT, venture_entity_get_id(VENTURE_ENTITY(business)));
	g_clear_pointer(&view_cookie, g_free);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", path, chosen, NULL, NULL, &view_cookie), ==, SOUP_STATUS_FOUND);
	end = strchr(view_cookie, ';');
	if (end != NULL) *end = '\0';
	g_clear_pointer(&chosen, g_free);
	chosen = g_strconcat(cookie, "; ", view_cookie, NULL);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/reports", chosen, NULL, &page, NULL), ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(page, "href=\"/e/invoice\""));
	g_assert_nonnull(strstr(page, "href=\"/deals\""));
}

/* A forged or stale view cookie must neither disclose nor select another
 * entity's household. A type change takes effect without logging in again. */
static void
test_auth_household_view_scope(ServerFixture *fixture, gconstpointer user_data)
{
	g_autoptr(VentureEntity) foreign = g_object_new(VENTURE_TYPE_ORGANIZATION, "name", "Pine home", NULL);
	g_autoptr(VentureVenture) home = venture_venture_new();
	g_autofree gchar *cookie = NULL;
	g_autofree gchar *chosen = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *page = NULL;
	gint64 org = venture_context_get_default_organization_id(fixture->context);
	gint64 id;
	(void)user_data;
	g_assert_true(venture_database_save(fixture->database, foreign, NULL, NULL));
	g_object_set(home, "name", "Private Pine", "venture-type", "household",
		"organization-id", venture_entity_get_id(foreign), NULL);
	g_assert_true(venture_database_save(fixture->database, VENTURE_ENTITY(home), NULL, NULL));
	id = venture_entity_get_id(VENTURE_ENTITY(home));
	server_fixture_create_member(fixture, "ash", "a-long-password", VENTURE_USER_ROLE_ADMIN, NULL);
	cookie = server_fixture_login(fixture, "ash", "a-long-password");
	{
		g_autofree gchar *limited_cookie = NULL;
		g_autofree gchar *budget_path = g_strdup_printf(
			"/api/v1/budget_reports?kind=envelopes&period=2027-01&organization_id=%" G_GINT64_FORMAT,
			venture_entity_get_id(foreign));
		server_fixture_create_member(fixture, "willow", "a-long-password", VENTURE_USER_ROLE_VIEWER, NULL);
		limited_cookie = server_fixture_login(fixture, "willow", "a-long-password");
		g_assert_cmpuint(server_fixture_request(fixture, "GET", budget_path, limited_cookie, NULL, NULL, NULL), ==, SOUP_STATUS_NOT_FOUND);
	}
	path = g_strdup_printf("/view/venture/%" G_GINT64_FORMAT, id);
	chosen = g_strdup_printf("%s; venture_view=%" G_GINT64_FORMAT, cookie, id);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", path, cookie, NULL, NULL, NULL), ==, SOUP_STATUS_NOT_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/e/expense", chosen, NULL, &page, NULL), ==, SOUP_STATUS_OK);
	g_assert_null(strstr(page, "Private Pine"));
	g_assert_nonnull(strstr(page, "href=\"/e/invoice\""));
	g_object_set(home, "organization-id", org, NULL);
	g_assert_true(venture_database_save(fixture->database, VENTURE_ENTITY(home), NULL, NULL));
	g_clear_pointer(&page, g_free);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/e/expense", chosen, NULL, &page, NULL), ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(page, "<h1>Spending</h1>"));
	g_assert_null(strstr(page, "href=\"/e/invoice\""));
	g_object_set(home, "venture-type", "general", NULL);
	g_assert_true(venture_database_save(fixture->database, VENTURE_ENTITY(home), NULL, NULL));
	g_clear_pointer(&page, g_free);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/e/expense", chosen, NULL, &page, NULL), ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(page, "href=\"/e/invoice\""));
	g_assert_null(strstr(page, "Venture view"));
}

static void
test_auth_sidebar_asks_the_five_questions(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	static const gchar *const headings[] = {
		"<div class=\"nav-section\">Overview</div>",
		"<summary class=\"nav-section\">Money</summary>",
		"<div class=\"nav-sub\">Money in</div>",
		"<div class=\"nav-sub\">Money out</div>",
		"<div class=\"nav-sub\">Bank</div>",
		"<div class=\"nav-sub\">Books</div>",
		"<summary class=\"nav-section\">Customers</summary>",
		"<summary class=\"nav-section\">Growth</summary>",
		"<summary class=\"nav-section\">Support</summary>",
		"<summary class=\"nav-section\">Operations</summary>",
		"<summary class=\"nav-section\">Trading</summary>",
		"<div class=\"nav-sub\">Your accounts</div>",
		"<div class=\"nav-sub\">Markets</div>",
		"<summary class=\"nav-section\">Build</summary>",
		"<summary class=\"nav-section\">Settings</summary>",
	};
	g_autofree gchar *cookie = NULL;
	g_autofree gchar *page = NULL;
	const gchar *at;
	const gchar *invoice;
	const gchar *money_in;
	const gchar *money_out;
	gsize i;

	(void)user_data;

	server_fixture_create_member(fixture, "adam", "a-long-password",
	                           VENTURE_USER_ROLE_ADMIN, NULL);
	cookie = server_fixture_login(fixture, "adam", "a-long-password");

	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/reports",
		cookie, NULL, &page, NULL), ==, SOUP_STATUS_OK);

	at = page;

	for (i = 0; i < G_N_ELEMENTS(headings); i++)
	{
		const gchar *next;

		next = strstr(at, headings[i]);

		if (NULL == next)
			g_error("%s is missing, or out of order", headings[i]);

		at = next + strlen(headings[i]);
	}

	/* A gathered row sits under its question, and only there. */
	money_in = strstr(page, headings[2]);
	money_out = strstr(page, headings[3]);
	invoice = strstr(page, "href=\"/e/invoice\"");
	g_assert_nonnull(invoice);
	g_assert_true(invoice > money_in);
	g_assert_true(invoice < money_out);
	g_assert_null(strstr(invoice + 1, "href=\"/e/invoice\""));

	/* The headings it left behind are gone. */
	g_assert_null(strstr(page, "class=\"nav-section\">Sales pipelines<"));
	g_assert_null(strstr(page, "class=\"nav-section\">Invoicing<"));
	g_assert_null(strstr(page, "class=\"nav-section\">Quotes<"));
	g_assert_null(strstr(page, "class=\"nav-section\">Activities<"));
	g_assert_null(strstr(page, "class=\"nav-section\">Relations<"));
	g_assert_null(strstr(page, "class=\"nav-section\">Accounting<"));
	g_assert_null(strstr(page, "class=\"nav-section\">Business<"));
	g_assert_nonnull(strstr(page, "href=\"/deals\""));

	/* Trading is the marketdata module's pages, on by default; with feeds
	 * off -- the default -- the feeds row is not among them. The account
	 * pages come first, under their own label, before the markets. */
	{
		const gchar *trading = strstr(page, headings[10]);
		const gchar *mine = strstr(page, headings[11]);
		const gchar *markets = strstr(page, headings[12]);
		const gchar *build = strstr(page, headings[13]);
		const gchar *overview = strstr(page, "href=\"/accounts\"");
		const gchar *inventory = strstr(page, "href=\"/accounts/inventory\"");
		const gchar *pnl = strstr(page, "href=\"/accounts/pnl\"");

		const gchar *browse = strstr(page, "href=\"/market/browse\"");
		const gchar *alerts = strstr(page, "href=\"/market/alerts\"");
		const gchar *trades = strstr(page, "href=\"/e/arbitrage_trade\"");
		const gchar *scan = strstr(page, "href=\"/arbitrage\"");
		const gchar *calc = strstr(page, "href=\"/arbitrage/calc\"");

		g_assert_nonnull(overview);
		g_assert_true((overview > mine) && (overview < markets));
		g_assert_true((inventory > overview) && (pnl > inventory) && (pnl < markets));
		g_assert_true(browse > markets);
		g_assert_nonnull(browse);
		g_assert_nonnull(alerts);
		g_assert_true((browse > trading) && (browse < build));
		g_assert_true((alerts > browse) && (alerts < build));
		/* Arbitrage trades, the arbitrage module's, after the market pages. */
		g_assert_nonnull(trades);
		g_assert_true((trades > alerts) && (trades < build));
		/* The scan and the calculators, between the alerts and the
		 * trades they record. */
		g_assert_nonnull(scan);
		g_assert_nonnull(calc);
		g_assert_true((scan > alerts) && (calc > scan) && (trades > calc));
		/* Crafting and the flip planner sit between the scan and the
		 * calculators. */
		g_assert_true((strstr(page, "href=\"/arbitrage/crafting\"") > scan) &&
		              (strstr(page, "href=\"/arbitrage/plan\"") > scan) &&
		              (strstr(page, "href=\"/arbitrage/plan\"") < calc));
		g_assert_null(strstr(page, "href=\"/feeds\""));
	}

	/* Reports is an overview page: no question is open over it. */
	g_assert_null(strstr(page, "<details class=\"nav-group\" data-nav-group=\"money\" open>"));
	g_clear_pointer(&page, g_free);

	/* On an invoice list, Money is the area drawn open. */
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/e/invoice",
		cookie, NULL, &page, NULL), ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(page, "<details class=\"nav-group\" data-nav-group=\"money\" open>"));
	g_assert_null(strstr(page, "<details class=\"nav-group\" data-nav-group=\"customers\" open>"));
	g_clear_pointer(&page, g_free);

	/* With feeds on, their page joins the market pages under Trading,
	 * which sits between Operations and Build. */
	g_object_set(fixture->config, "feeds-enabled", TRUE, NULL);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/reports",
		cookie, NULL, &page, NULL), ==, SOUP_STATUS_OK);
	{
		const gchar *operations = strstr(page, headings[9]);
		const gchar *trading = strstr(page, headings[10]);
		const gchar *build = strstr(page, headings[13]);
		const gchar *feeds = strstr(page, "href=\"/feeds\"");

		g_assert_nonnull(trading);
		g_assert_true(trading > operations);
		g_assert_true(trading < build);
		g_assert_true(feeds > trading);
		g_assert_true(feeds < build);
	}
	g_clear_pointer(&page, g_free);
	g_object_set(fixture->config, "feeds-enabled", FALSE, NULL);

	/* Module off: the row goes, the question stays. */
	venture_config_set_module_enabled(fixture->config, "quotes", FALSE);

	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/reports",
		cookie, NULL, &page, NULL), ==, SOUP_STATUS_OK);
	g_assert_null(strstr(page, "href=\"/quotes/compose\""));
	g_assert_nonnull(strstr(page, headings[1]));
	g_assert_nonnull(strstr(page, "href=\"/e/invoice\""));

	venture_config_set_module_enabled(fixture->config, "quotes", TRUE);
}

static void test_auth_mail_settings_administration(ServerFixture *fixture, gconstpointer unused)
{
	g_autofree gchar *editor = NULL, *owner = NULL;
	(void)unused;
	server_fixture_create_member(fixture, "mail-editor", "editor-long-password", VENTURE_USER_ROLE_EDITOR, NULL);
	editor = server_fixture_login(fixture, "mail-editor", "editor-long-password");
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/organizations/1/settings/mail", editor, NULL, NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/organizations/1/settings/mail", editor,
		"operation=disconnect&connection_id=1&version=1", NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);
	server_fixture_create_member(fixture, "mail-owner", "owner-long-password", VENTURE_USER_ROLE_OWNER, NULL);
	owner = server_fixture_login(fixture, "mail-owner", "owner-long-password");
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/organizations/1/settings/mail", owner, NULL, NULL, NULL), ==, SOUP_STATUS_OK);
}
static void test_auth_commerce_settings(ServerFixture *fixture, gconstpointer unused)
{
	g_autofree gchar *editor = NULL, *owner = NULL, *page = NULL, *form = NULL;
	g_autoptr(GBytes) key = g_bytes_new_static("fixture-key-32-bytes-for-tests!!!", 32);
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureIntegrationConnection) binding = NULL;
	gint64 id, version;
	(void)unused;
	g_object_set(fixture->config, "commerce-enabled", TRUE, NULL);
	g_assert_true(venture_integration_service_set_key(venture_integration_service_get(fixture->database), key, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/organizations/1/settings/commerce"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/organizations/1/settings/commerce", NULL, "operation=test", NULL, NULL), ==, SOUP_STATUS_FOUND);
	server_fixture_create_member(fixture, "commerce-editor", "editor-long-password", VENTURE_USER_ROLE_EDITOR, NULL);
	editor = server_fixture_login(fixture, "commerce-editor", "editor-long-password");
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/organizations/1/settings/commerce", editor, NULL, NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);
	server_fixture_create_member(fixture, "commerce-owner", "owner-long-password", VENTURE_USER_ROLE_OWNER, NULL);
	owner = server_fixture_login(fixture, "commerce-owner", "owner-long-password");
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/organizations/1/settings/commerce", owner,
		"operation=configure&connection_id=0&version=0&shop=fixture.myshopify.com&access_token=synthetic-commerce-secret", &page, NULL), ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(page, "fixture.myshopify.com"));
	g_assert_null(strstr(page, "synthetic-commerce-secret"));
	g_clear_pointer(&page, g_free);
	binding = venture_integration_service_find(venture_integration_service_get(fixture->database), 1, "commerce.shopify", &error);
	g_assert_no_error(error);
	g_assert_nonnull(binding);
	id = venture_entity_get_id(VENTURE_ENTITY(binding)); version = venture_entity_get_version(VENTURE_ENTITY(binding));
	form = g_strdup_printf("operation=configure&connection_id=%" G_GINT64_FORMAT "&version=%" G_GINT64_FORMAT "&shop=fixture.myshopify.com&access_token=rotated-commerce-secret", id, version);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/organizations/1/settings/commerce", owner, form, &page, NULL), ==, SOUP_STATUS_OK);
	g_assert_null(strstr(page, "rotated-commerce-secret"));
	g_clear_pointer(&page, g_free);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/organizations/1/settings/commerce", owner, form, NULL, NULL), ==, SOUP_STATUS_BAD_REQUEST);
	g_clear_pointer(&form, g_free);
	form = g_strdup_printf("operation=disconnect&connection_id=%" G_GINT64_FORMAT "&version=%" G_GINT64_FORMAT, id, version + 1);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/organizations/1/settings/commerce", owner, form, &page, NULL), ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(page, "No Shopify account"));
	g_clear_pointer(&page, g_free);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/organizations/1/settings/commerce", owner, NULL, &page, NULL), ==, SOUP_STATUS_OK);
	g_assert_null(strstr(page, "synthetic-commerce-secret"));
	g_assert_null(strstr(page, "rotated-commerce-secret"));
}
/* A transport that only counts. Cross-organization import must be refused
 * before any connector is built, so the count is the evidence. */
typedef struct { GObject parent; guint calls; } CountingTransport;
typedef struct { GObjectClass parent; } CountingTransportClass;
GType counting_transport_get_type(void);
static void counting_transport_iface(VentureBankFeedTransportInterface *iface);
G_DEFINE_TYPE_WITH_CODE(CountingTransport, counting_transport, G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(VENTURE_TYPE_BANK_FEED_TRANSPORT, counting_transport_iface))
G_DEFINE_AUTOPTR_CLEANUP_FUNC(CountingTransport, g_object_unref)
static gchar *
counting_transport_get(VentureBankFeedTransport *transport, const gchar *url, const gchar *authorization, GError **error)
{
	(void)url; (void)authorization; (void)error;
	((CountingTransport *)transport)->calls++;
	return g_strdup("{\"orders\":[]}");
}
static void counting_transport_iface(VentureBankFeedTransportInterface *iface) { iface->get = counting_transport_get; }
static void counting_transport_class_init(CountingTransportClass *klass) { (void)klass; }
static void counting_transport_init(CountingTransport *self) { (void)self; }

/* An editor who is a member of organization 1 names another organization in
 * the import body. The access policy refuses it as not found, and nothing
 * reaches the shop. */
static void test_auth_commerce_import_cross_organization(ServerFixture *fixture, gconstpointer unused)
{
	g_autofree gchar *editor = NULL, *body = NULL, *page = NULL;
	g_autoptr(GBytes) key = g_bytes_new_static("fixture-key-32-bytes-for-tests!!!", 32);
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) other = g_object_new(VENTURE_TYPE_ORGANIZATION, "name", "Other organization", "slug", "other", NULL);
	g_autoptr(CountingTransport) transport = g_object_new(counting_transport_get_type(), NULL);
	g_autoptr(VentureCommerceService) service = NULL;
	guint status;
	(void)unused;
	g_object_set(fixture->config, "commerce-enabled", TRUE, NULL);
	g_assert_true(venture_integration_service_set_key(venture_integration_service_get(fixture->database), key, &error));
	g_assert_no_error(error);
	g_assert_true(venture_database_save(fixture->database, other, NULL, &error));
	g_assert_no_error(error);
	g_assert_cmpint(venture_entity_get_id(other), !=, venture_context_get_default_organization_id(fixture->context));
	service = venture_commerce_service_new(fixture->database, venture_context_get_default_organization_id(fixture->context),
		VENTURE_BANK_FEED_TRANSPORT(transport), &error);
	g_assert_no_error(error); g_assert_nonnull(service);
	venture_context_set_commerce_service(fixture->context, service);
	server_fixture_create_member(fixture, "commerce-importer", "editor-long-password", VENTURE_USER_ROLE_EDITOR, NULL);
	editor = server_fixture_login(fixture, "commerce-importer", "editor-long-password");
	body = g_strdup_printf("{\"organization_id\":%" G_GINT64_FORMAT ",\"connector\":\"shopify\"}", venture_entity_get_id(other));
	status = server_fixture_request(fixture, "POST", "/api/v1/commerce/import", editor, body, &page, NULL);
	g_assert_cmpuint(status, ==, SOUP_STATUS_NOT_FOUND);
	g_assert_nonnull(strstr(page, "not_found"));
	g_assert_cmpuint(transport->calls, ==, 0);
}
static void test_auth_ai_settings(ServerFixture *fixture, gconstpointer unused)
{
	g_autofree gchar *editor = NULL, *owner = NULL, *page = NULL;
	g_autoptr(GBytes) key = g_bytes_new_static("fixture-key-32-bytes-for-tests!!!", 32);
	g_autoptr(GError) error = NULL;
	(void)unused;
	g_assert_true(venture_integration_service_set_key(venture_integration_service_get(fixture->database), key, &error)); g_assert_no_error(error);
	server_fixture_create_member(fixture, "ai-editor", "editor-long-password", VENTURE_USER_ROLE_EDITOR, NULL);
	editor = server_fixture_login(fixture, "ai-editor", "editor-long-password");
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/organizations/1/settings/ai", editor, NULL, NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/settings/ai/platform", editor, NULL, NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);
	server_fixture_create_member(fixture, "ai-owner", "owner-long-password", VENTURE_USER_ROLE_OWNER, NULL);
	owner = server_fixture_login(fixture, "ai-owner", "owner-long-password");
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/organizations/1/settings/ai", owner,
		"operation=configure&purpose=chat&version=0&provider=openai&model=fixture-model&base_url=https%3A%2F%2Fapi.openai.com&api_key=synthetic-write-only-ai-secret&monthly_requests=20&concurrency_limit=1", &page, NULL), ==, SOUP_STATUS_FOUND);
	g_clear_pointer(&page, g_free);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/organizations/1/settings/ai", owner, NULL, &page, NULL), ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(page, "Effective source: organization"));
	g_assert_null(strstr(page, "synthetic-write-only-ai-secret")); g_clear_pointer(&page, g_free);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/organizations/1/settings/ai", owner, NULL, &page, NULL), ==, SOUP_STATUS_OK);
	g_assert_null(strstr(page, "synthetic-write-only-ai-secret"));
	g_assert_nonnull(strstr(page, "name=\"api_key\" type=\"password\"")); g_clear_pointer(&page, g_free);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/organizations/1/settings/ai", owner,
		"operation=disable&purpose=chat&version=1", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/organizations/1/settings/ai", owner, NULL, &page, NULL), ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(page, "Effective source: disabled"));
}
/* An organization editor -- a member holding the EDITOR organization role,
 * not the FINANCE one the generic member helper grants -- is refused every
 * AI and mail settings page on both the read and the write, with the role
 * status rather than a redirect, since the session itself is valid. */
static void test_auth_settings_organization_editor(ServerFixture *fixture, gconstpointer unused)
{
	g_autoptr(VentureEntity) member = NULL;
	g_autofree gchar *editor = NULL;
	gint64 id;
	(void)unused;
	server_fixture_create_user(fixture, "org-editor", "editor-long-password", VENTURE_USER_ROLE_EDITOR, &id);
	member = g_object_new(VENTURE_TYPE_ORGANIZATION_MEMBERSHIP, "user-id", id,
		"organization-id", venture_context_get_default_organization_id(fixture->context),
		"role", VENTURE_ORGANIZATION_ROLE_EDITOR, "active", TRUE, NULL);
	g_assert_true(venture_database_save(fixture->database, member, NULL, NULL));
	editor = server_fixture_login(fixture, "org-editor", "editor-long-password");
	g_assert_nonnull(editor);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/organizations/1/settings/ai", editor, NULL, NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/organizations/1/settings/ai", editor,
		"operation=configure&purpose=chat&version=0&provider=openai&model=fixture-model&base_url=https%3A%2F%2Fapi.openai.com&api_key=editor-refused-ai-secret&monthly_requests=20&concurrency_limit=1", NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/organizations/1/settings/ai", editor,
		"operation=disable&purpose=chat&version=0", NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/settings/ai/platform", editor, NULL, NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/settings/ai/platform", editor,
		"operation=offer&purpose=chat&billing_organization_id=1&title=Editor%20offer&provider=openai&model=fixture-model&base_url=https%3A%2F%2Fapi.openai.com&api_key=editor-refused-platform-secret&version=0", NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/organizations/1/settings/mail", editor, NULL, NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/organizations/1/settings/mail", editor,
		"operation=configure&version=0&connection_id=0&host=smtp.example.invalid&from=billing%40example.invalid&username=editor&password=editor-refused-mail-secret", NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);
}
static void test_auth_bankfeed_settings(ServerFixture *fixture, gconstpointer unused)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) key = g_bytes_new_static("01234567890123456789012345678901", 32);
	g_autoptr(VentureBankAccount) bank = venture_bank_account_new();
	g_autoptr(VentureAccount) ledger = venture_account_new();
	g_autoptr(VentureBankConnection) connection = venture_bank_connection_new();
	g_autofree gchar *path = NULL, *editor = NULL, *owner = NULL, *page = NULL;
	g_object_set(fixture->config, "bankfeed-enabled", TRUE, NULL);
	/* The preceding fixture may have masked this optional module before
	 * setup migrated the repository. Enabling it must create its tables. */
	g_assert_true(venture_database_migrate(fixture->database, venture_entity_registry_get_default(), &error));
	g_assert_no_error(error);
	g_assert_true(venture_integration_service_set_key(venture_integration_service_get(fixture->database), key, &error));
	g_object_set(ledger, "organization-id", (gint64)1, "code", "UI-CASH", "name", "Settings cash",
		"kind", VENTURE_ACCOUNT_KIND_ASSET, "active", TRUE, NULL);
	g_assert_true(venture_database_save(fixture->database, VENTURE_ENTITY(ledger), NULL, &error));
	g_object_set(bank, "organization-id", (gint64)1, "name", "Settings bank", "currency", "USD",
		"account-id", venture_entity_get_id(VENTURE_ENTITY(ledger)), NULL);
	g_assert_true(venture_database_save(fixture->database, VENTURE_ENTITY(bank), NULL, &error));
	g_object_set(connection, "organization-id", (gint64)1, "name", "Settings feed", "provider", "teller",
		"provider-account-id", "acc_settings", "bank-account-id", venture_entity_get_id(VENTURE_ENTITY(bank)), NULL);
	g_assert_true(venture_database_save(fixture->database, VENTURE_ENTITY(connection), NULL, &error));
	g_assert_no_error(error);
	path = g_strdup_printf("/bankfeed/%" G_GINT64_FORMAT "/settings", venture_entity_get_id(VENTURE_ENTITY(connection)));
	server_fixture_create_member(fixture, "feed-editor", "editor-long-password", VENTURE_USER_ROLE_EDITOR, NULL);
	editor = server_fixture_login(fixture, "feed-editor", "editor-long-password");
	g_assert_cmpuint(server_fixture_request(fixture, "GET", path, editor, NULL, NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", path, editor, "operation=configure", NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);
	server_fixture_create_member(fixture, "feed-owner", "owner-long-password", VENTURE_USER_ROLE_OWNER, NULL);
	owner = server_fixture_login(fixture, "feed-owner", "owner-long-password");
	g_assert_cmpuint(server_fixture_request(fixture, "GET", path, owner, NULL, &page, NULL), ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(page, "<textarea"));
	g_clear_pointer(&page, g_free);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", path, owner,
		"operation=configure&binding_id=0&version=0&environment=sandbox&access_token=write-only-ui-token", &page, NULL), ==, SOUP_STATUS_OK);
	g_assert_null(strstr(page, "write-only-ui-token"));
	g_clear_pointer(&page, g_free);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", path, owner, NULL, &page, NULL), ==, SOUP_STATUS_OK);
	g_assert_null(strstr(page, "write-only-ui-token"));
	g_clear_pointer(&page, g_free);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", path, owner,
		"operation=configure&binding_id=0&version=0&environment=sandbox&access_token=stale-secret", &page, NULL), ==, SOUP_STATUS_BAD_REQUEST);
	g_assert_null(strstr(page, "stale-secret"));
}
#ifdef VENTURE_HAVE_SQLITE
/*
 * Market data feeds through the server: module-gated, sources written by
 * administrators only, runs written by nobody, credentials sealed.
 *
 * What breaks if this regresses: an editor points the server at a host of
 * their choosing, a run is rewritten to read as fine, a credential comes
 * back in a page, or the feeds pages answer while the module is off.
 */
static void test_auth_feeds(ServerFixture *fixture, gconstpointer unused)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) key = g_bytes_new_static("01234567890123456789012345678901", 32);
	g_autofree gchar *editor = NULL, *admin = NULL, *page = NULL, *path = NULL, *created = NULL;
	g_autoptr(JsonNode) node = NULL;
	gint64 id;
	(void)unused;
	server_fixture_create_member(fixture, "feeds-editor", "editor-long-password", VENTURE_USER_ROLE_EDITOR, NULL);
	editor = server_fixture_login(fixture, "feeds-editor", "editor-long-password");
	server_fixture_create_member(fixture, "feeds-admin", "admin-long-password", VENTURE_USER_ROLE_ADMIN, NULL);
	admin = server_fixture_login(fixture, "feeds-admin", "admin-long-password");

	/* Off by default: the pages are a module-off 404, not an error. */
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/feeds", admin, NULL, NULL, NULL), ==, SOUP_STATUS_NOT_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/api/v1/feeds", admin, NULL, NULL, NULL), ==, SOUP_STATUS_NOT_FOUND);
	g_assert_null(venture_context_get_feeds_service(fixture->context));

	g_object_set(fixture->config, "feeds-enabled", TRUE, NULL);
	g_assert_true(venture_database_migrate(fixture->database, venture_entity_registry_get_default(), &error));
	g_assert_no_error(error);
	g_assert_true(venture_integration_service_set_key(venture_integration_service_get(fixture->database), key, &error));

	/* Where the server fetches from is configuration: administrators. */
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/data_source", editor,
		"{\"name\":\"Editor's\",\"provider\":\"file_jsonl\",\"settings\":\"file: x.jsonl\",\"schedule\":\"manual\"}",
		NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/data_source", admin,
		"{\"name\":\"Prices\",\"provider\":\"file_jsonl\",\"settings\":\"file: x.jsonl\",\"schedule\":\"manual\"}",
		&created, NULL), ==, SOUP_STATUS_CREATED);
	node = json_from_string(created, &error);
	g_assert_no_error(error);
	id = json_object_get_int_member(json_node_get_object(node), "id");
	g_assert_true(json_object_get_boolean_member(json_node_get_object(node), "enabled"));

	/* A run is evidence: nobody writes one through the API. */
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/data_source_run", admin,
		"{\"data_source_id\":1,\"status\":\"ok\"}", NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);

	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/feeds", editor, NULL, &page, NULL), ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(page, "Prices"));
	g_clear_pointer(&page, g_free);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/api/v1/feeds", editor, NULL, &page, NULL), ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(page, "\"sources\""));
	g_clear_pointer(&page, g_free);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/api/v1/feeds/due", editor, NULL, NULL, NULL), ==, SOUP_STATUS_OK);

	/* A sync is queued and answered at once. */
	path = g_strdup_printf("/api/v1/feeds/%" G_GINT64_FORMAT "/sync", id);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", path, editor, "{}", &page, NULL), ==, 202);
	g_assert_nonnull(strstr(page, "\"queued\""));
	g_clear_pointer(&page, g_free);
	g_clear_pointer(&path, g_free);
	path = g_strdup_printf("/api/v1/feeds/%" G_GINT64_FORMAT "/runs", id);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", path, editor, NULL, NULL, NULL), ==, SOUP_STATUS_OK);
	g_clear_pointer(&path, g_free);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/api/v1/feeds/999999/runs", editor, NULL, NULL, NULL), ==, SOUP_STATUS_NOT_FOUND);

	/* Credentials: administrators of the organization, write-only. */
	path = g_strdup_printf("/feeds/%" G_GINT64_FORMAT "/credentials", id);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", path, editor, NULL, NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);

	/* Back off: gone again, and the worker with it. */
	g_object_set(fixture->config, "feeds-enabled", FALSE, NULL);
	g_assert_null(venture_context_get_feeds_service(fixture->context));
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/feeds", admin, NULL, NULL, NULL), ==, SOUP_STATUS_NOT_FOUND);
}

/* A push of @text as JSON lines to @path, as @cookie. */
static guint
push_call(
	ServerFixture	 *fixture,
	const gchar	 *cookie,
	const gchar	 *content_type,
	const gchar	 *text,
	gchar		**out_body,
	const gchar	 *path
){
	g_autoptr(GBytes) body = g_bytes_new(text, strlen(text));

	return server_fixture_post_raw(fixture, path, cookie, content_type, body, out_body);
}

/*
 * POST /api/v1/feeds/:id/push through the server: an editor of the
 * source's organization pushes JSON lines to a push source; everybody
 * else, every other source and every other shape of body is refused
 * before anything is queued. With wait=1 the answer is the run.
 *
 * What breaks if this regresses: a viewer (or a token of another
 * organization) writes into a store; a push lands in an http source's
 * history; a body past the cap is held in memory; or tsmctl, waiting for
 * its run, gets a 202 it cannot follow.
 */
static void
test_auth_feeds_push(
	ServerFixture	*fixture,
	gconstpointer	 unused
){
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) evermoor = NULL;
	g_autoptr(VentureEntity) home_push = NULL;
	g_autoptr(VentureEntity) other_push = NULL;
	g_autoptr(VentureEntity) lines = NULL;
	g_autoptr(JsonNode) node = NULL;
	g_autofree gchar *editor = NULL, *viewer = NULL, *body = NULL, *path = NULL, *big = NULL;
	JsonObject *run;
	gint64 home_org, other;
	static const gchar good[] =
		"{\"type\":\"account\",\"key\":\"Drgold-Thorium\",\"kind\":\"character\"}\n"
		"{\"type\":\"txn\",\"id\":\"k1\",\"account\":\"Drgold-Thorium\",\"kind\":\"sale\","
		"\"instrument\":\"2770\",\"quantity\":3,\"amount\":\"79.77\",\"at\":\"2026-10-03T18:53:54Z\"}\n";

	(void)unused;

	g_object_set(fixture->config, "feeds-enabled", TRUE, NULL);
	g_assert_true(venture_database_migrate(fixture->database, venture_entity_registry_get_default(), &error));
	g_assert_no_error(error);
	home_org = venture_context_get_default_organization_id(fixture->context);

	evermoor = VENTURE_ENTITY(venture_organization_new());
	g_object_set(evermoor, "name", "Evermoor Trading", "slug", "evermoor", NULL);
	g_assert_true(venture_database_save(fixture->database, evermoor, NULL, &error));
	other = venture_entity_get_id(evermoor);

	home_push = VENTURE_ENTITY(venture_data_source_new());
	venture_entity_set_organization_id(home_push, home_org);
	g_object_set(home_push, "name", "Characters", "provider", "push", "currency", "USD", NULL);
	g_assert_true(venture_database_save(fixture->database, home_push, NULL, &error));
	other_push = VENTURE_ENTITY(venture_data_source_new());
	venture_entity_set_organization_id(other_push, other);
	g_object_set(other_push, "name", "Evermoor characters", "provider", "push", "currency", "USD", NULL);
	g_assert_true(venture_database_save(fixture->database, other_push, NULL, &error));
	lines = VENTURE_ENTITY(venture_data_source_new());
	venture_entity_set_organization_id(lines, home_org);
	g_object_set(lines, "name", "Lines", "provider", "file_jsonl", "settings", "file: x.jsonl",
	             "schedule", "manual", "currency", "USD", NULL);
	g_assert_true(venture_database_save(fixture->database, lines, NULL, &error));
	g_assert_no_error(error);

	server_fixture_create_member(fixture, "push-editor", "editor-long-password", VENTURE_USER_ROLE_EDITOR, NULL);
	server_fixture_create_member(fixture, "push-viewer", "viewer-long-password", VENTURE_USER_ROLE_VIEWER, NULL);
	editor = server_fixture_login(fixture, "push-editor", "editor-long-password");
	viewer = server_fixture_login(fixture, "push-viewer", "viewer-long-password");

	path = g_strdup_printf("/api/v1/feeds/%" G_GINT64_FORMAT "/push",
	                       venture_entity_get_id(home_push));

	/* Anonymous, then a viewer: nothing is queued. */
	g_assert_cmpuint(push_call(fixture, NULL, "application/x-ndjson", good, NULL, path), ==,
	                 SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(push_call(fixture, viewer, "application/x-ndjson", good, NULL, path), ==,
	                 SOUP_STATUS_FORBIDDEN);

	/* Not JSON lines. */
	g_assert_cmpuint(push_call(fixture, editor, "application/json", "{}", NULL, path), ==,
	                 SOUP_STATUS_UNSUPPORTED_MEDIA_TYPE);

	/* Queued at once, without waiting. */
	g_assert_cmpuint(push_call(fixture, editor, "application/x-ndjson; charset=utf-8", good, &body, path),
	                 ==, 202);
	g_assert_nonnull(strstr(body, "\"queued\""));
	g_assert_nonnull(strstr(body, "\"push_id\""));
	g_clear_pointer(&body, g_free);
	g_clear_pointer(&path, g_free);

	/* Waiting: the run, recorded with trigger push. */
	path = g_strdup_printf("/api/v1/feeds/%" G_GINT64_FORMAT "/push?wait=1",
	                       venture_entity_get_id(home_push));
	g_assert_cmpuint(push_call(fixture, editor, "text/plain", good, &body, path), ==, SOUP_STATUS_OK);
	node = json_from_string(body, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(json_object_get_string_member(json_node_get_object(node), "status"), ==, "finished");
	run = json_object_get_object_member(json_node_get_object(node), "run");
	g_assert_nonnull(run);
	g_assert_cmpstr(json_object_get_string_member(run, "status"), ==, "ok");
	g_assert_cmpstr(json_object_get_string_member(run, "trigger"), ==, "push");
	g_clear_pointer(&node, json_node_unref);
	g_clear_pointer(&body, g_free);

	/* A venue's snapshot three hours old: stale by default, not past a day. */
	{
		g_autoptr(GDateTime) now = g_date_time_new_now_utc();
		g_autoptr(GDateTime) then = g_date_time_add_hours(now, -3);
		g_autofree gchar *taken = g_date_time_format(then, "%Y-%m-%dT%H:%M:%SZ");
		g_autofree gchar *snapshot = g_strdup_printf(
			"{\"type\":\"snapshot\",\"venue\":\"thorium\",\"taken_at\":\"%s\",\"complete\":true}\n"
			"{\"type\":\"listing\",\"venue\":\"thorium\",\"instrument\":\"2770\",\"price\":\"1.25\","
			"\"quantity\":20,\"id\":\"l1\"}\n", taken);
		g_autofree gchar *venues = NULL;
		JsonObject *answer;
		JsonObject *venue;

		g_assert_cmpuint(push_call(fixture, editor, "application/x-ndjson", snapshot, &body, path),
		                 ==, SOUP_STATUS_OK);
		g_clear_pointer(&body, g_free);

		venues = g_strdup_printf("/api/v1/feeds/%" G_GINT64_FORMAT "/venues",
		                         venture_entity_get_id(home_push));
		g_assert_cmpuint(server_fixture_request(fixture, "GET", venues, viewer, NULL, &body, NULL),
		                 ==, SOUP_STATUS_OK);
		node = json_from_string(body, &error);
		g_assert_no_error(error);
		answer = json_node_get_object(node);
		g_assert_cmpint(json_object_get_int_member(answer, "venue_count"), ==, 1);
		g_assert_cmpint(json_object_get_int_member(answer, "stale_count"), ==, 1);
		venue = json_array_get_object_element(json_object_get_array_member(answer, "venues"), 0);
		g_assert_cmpstr(json_object_get_string_member(venue, "key"), ==, "thorium");
		g_assert_true(json_object_get_boolean_member(venue, "stale"));
		g_assert_cmpint(json_object_get_int_member(venue, "age_seconds"), >=, 3 * 3600);
		g_clear_pointer(&node, json_node_unref);
		g_clear_pointer(&body, g_free);
		g_clear_pointer(&venues, g_free);

		venues = g_strdup_printf("/api/v1/feeds/%" G_GINT64_FORMAT "/venues?stale_after=86400",
		                         venture_entity_get_id(home_push));
		g_assert_cmpuint(server_fixture_request(fixture, "GET", venues, viewer, NULL, &body, NULL),
		                 ==, SOUP_STATUS_OK);
		node = json_from_string(body, &error);
		g_assert_no_error(error);
		g_assert_cmpint(json_object_get_int_member(json_node_get_object(node), "stale_count"), ==, 0);
		g_clear_pointer(&node, json_node_unref);
		g_clear_pointer(&body, g_free);
		g_clear_pointer(&venues, g_free);

		venues = g_strdup_printf("/api/v1/feeds/%" G_GINT64_FORMAT "/venues?stale_after=5",
		                         venture_entity_get_id(home_push));
		g_assert_cmpuint(server_fixture_request(fixture, "GET", venues, viewer, NULL, NULL, NULL),
		                 ==, SOUP_STATUS_BAD_REQUEST);
		g_assert_cmpuint(server_fixture_request(fixture, "GET", "/api/v1/feeds/999999/venues", viewer,
		                                        NULL, NULL, NULL), ==, SOUP_STATUS_NOT_FOUND);
	}

	/* A broken second line: the run failed, naming it. */
	g_assert_cmpuint(push_call(fixture, editor, "application/x-ndjson",
	                           "{\"type\":\"account\",\"key\":\"a\",\"kind\":\"character\"}\n"
	                           "{\"type\":\"txn\",\"id\":\"x\",\"account\":\"a\",\"kind\":\"gift\"}\n",
	                           &body, path), ==, SOUP_STATUS_OK);
	node = json_from_string(body, &error);
	run = json_object_get_object_member(json_node_get_object(node), "run");
	g_assert_cmpstr(json_object_get_string_member(run, "status"), ==, "failed");
	g_assert_nonnull(strstr(json_object_get_string_member(run, "error"), "Line 2"));
	g_clear_pointer(&node, json_node_unref);
	g_clear_pointer(&body, g_free);
	g_clear_pointer(&path, g_free);

	/* Past feeds.max_push_mb, under the transport's own cap. */
	g_object_set(fixture->config, "feeds-max-push-mb", (gint64)1, NULL);
	big = g_strnfill(1536 * 1024, ' ');
	path = g_strdup_printf("/api/v1/feeds/%" G_GINT64_FORMAT "/push", venture_entity_get_id(home_push));
	g_assert_cmpuint(push_call(fixture, editor, "application/x-ndjson", big, &body, path), ==,
	                 SOUP_STATUS_REQUEST_ENTITY_TOO_LARGE);
	g_assert_nonnull(strstr(body, "max_push_mb"));
	g_clear_pointer(&body, g_free);
	g_clear_pointer(&path, g_free);
	g_object_set(fixture->config, "feeds-max-push-mb", (gint64)32, NULL);

	/* A source that is not a push source. */
	path = g_strdup_printf("/api/v1/feeds/%" G_GINT64_FORMAT "/push", venture_entity_get_id(lines));
	g_assert_cmpuint(push_call(fixture, editor, "application/x-ndjson", good, NULL, path), ==,
	                 SOUP_STATUS_CONFLICT);
	g_clear_pointer(&path, g_free);

	/* Another organization's source: not there, by default or by name. */
	path = g_strdup_printf("/api/v1/feeds/%" G_GINT64_FORMAT "/push", venture_entity_get_id(other_push));
	g_assert_cmpuint(push_call(fixture, editor, "application/x-ndjson", good, NULL, path), ==,
	                 SOUP_STATUS_NOT_FOUND);
	g_clear_pointer(&path, g_free);
	path = g_strdup_printf("/api/v1/feeds/%" G_GINT64_FORMAT "/push?organization_id=%" G_GINT64_FORMAT,
	                       venture_entity_get_id(other_push), other);
	g_assert_cmpuint(push_call(fixture, editor, "application/x-ndjson", good, NULL, path), ==,
	                 SOUP_STATUS_NOT_FOUND);
	g_clear_pointer(&path, g_free);

	/* Feeds off: the module's 404. */
	g_object_set(fixture->config, "feeds-enabled", FALSE, NULL);
	path = g_strdup_printf("/api/v1/feeds/%" G_GINT64_FORMAT "/push", venture_entity_get_id(home_push));
	g_assert_cmpuint(push_call(fixture, editor, "application/x-ndjson", good, NULL, path), ==,
	                 SOUP_STATUS_NOT_FOUND);
}

/* A membership of @user_id in @organization_id with @role. */
static void
trading_membership(
	ServerFixture	*fixture,
	gint64		 user_id,
	gint64		 organization_id,
	gint		 role
){
	g_autoptr(VentureEntity) member = NULL;
	g_autoptr(GError) error = NULL;

	member = g_object_new(VENTURE_TYPE_ORGANIZATION_MEMBERSHIP, "user-id", user_id,
	                      "organization-id", organization_id, "role", role, "active", TRUE, NULL);
	g_assert_true(venture_database_save(fixture->database, member, NULL, &error));
	g_assert_no_error(error);
}

/* A manual file_jsonl source of @organization_id whose store knows one venue. */
static gint64
trading_source(
	ServerFixture	*fixture,
	gint64		 organization_id,
	const gchar	*name,
	const gchar	*venue_key
){
	g_autoptr(VentureEntity) source = NULL;
	g_autoptr(VentureSeriesStore) store = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = NULL;
	VentureSeriesVenue venue;

	source = VENTURE_ENTITY(venture_data_source_new());
	venture_entity_set_organization_id(source, organization_id);
	g_object_set(source, "name", name, "provider", "file_jsonl", "settings", "file: x.jsonl",
	             "schedule", "manual", "currency", "USD", NULL);
	g_assert_true(venture_database_save(fixture->database, source, NULL, &error));
	g_assert_no_error(error);

	dir = venture_feeds_store_dir(fixture->config, venture_entity_get_uuid(source));
	store = venture_series_store_open(dir, &error);
	g_assert_no_error(error);
	memset(&venue, 0, sizeof(venue));
	venue.key = venue_key;
	venue.name = venue_key;
	venue.kind = "auction_house";
	venue.group_key = "eu";
	venue.currency = "USD";
	g_assert_true(venture_series_store_upsert_venue(store, &venue, g_get_real_time() / G_USEC_PER_SEC,
	                                                &error));
	g_assert_no_error(error);

	return venture_entity_get_id(source);
}

/* GETs/POSTs @path and returns the status, keeping the body in @out_body. */
static guint
trading_call(
	ServerFixture	 *fixture,
	const gchar	 *method,
	const gchar	 *cookie,
	const gchar	 *json,
	gchar		**out_body,
	const gchar	 *format,
	...
) G_GNUC_PRINTF(6, 7);

static guint
trading_call(
	ServerFixture	 *fixture,
	const gchar	 *method,
	const gchar	 *cookie,
	const gchar	 *json,
	gchar		**out_body,
	const gchar	 *format,
	...
){
	g_autofree gchar *path = NULL;
	va_list args;

	va_start(args, format);
	path = g_strdup_vprintf(format, args);
	va_end(args);

	return server_fixture_json(fixture, method, path, cookie, json, out_body);
}

/*
 * Every Trading API -- /api/v1/feeds, /api/v1/market and /api/v1/arbitrage
 * -- answers for the organization its organization_id names, judged by
 * membership, and for the active one when it names none. A member of a
 * second organization reaches that organization's sources, venues, rules
 * and scans; a member of only the first is told NOT_FOUND, exactly what
 * reading the second's records tells them; and a viewer member there,
 * who reads only what is assigned to them, still sees no source and
 * cannot set a sync or an evaluation going.
 *
 * What breaks if this regresses: a second organization's market data is
 * unreachable from venturectl again (a token's active organization is
 * always the default one), or -- worse -- the parameter reads another
 * organization's series stores, which are files the record policy never
 * sees, for anybody who names it.
 */
static void
test_auth_trading_organization(
	ServerFixture	*fixture,
	gconstpointer	 unused
){
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureEntity) evermoor = NULL;
	g_autoptr(VentureEntity) rule = NULL;
	g_autofree gchar *both = NULL, *home = NULL, *reader = NULL, *body = NULL, *json = NULL;
	gint64 home_org, other, home_source, other_source, both_id, reader_id;

	(void)unused;

	g_object_set(fixture->config, "feeds-enabled", TRUE, NULL);
	g_assert_true(venture_database_migrate(fixture->database, venture_entity_registry_get_default(), &error));
	g_assert_no_error(error);
	home_org = venture_context_get_default_organization_id(fixture->context);

	evermoor = VENTURE_ENTITY(venture_organization_new());
	g_object_set(evermoor, "name", "Evermoor Trading", "slug", "evermoor", NULL);
	g_assert_true(venture_database_save(fixture->database, evermoor, NULL, &error));
	g_assert_no_error(error);
	other = venture_entity_get_id(evermoor);

	home_source = trading_source(fixture, home_org, "Home prices", "home-realm");
	other_source = trading_source(fixture, other, "Evermoor prices", "silverfen");
	rule = g_object_new(VENTURE_TYPE_ALERT_RULE, "organization-id", other, "name", "Evermoor undercuts",
	                    "kind", VENTURE_ALERT_KIND_UNDERCUT, NULL);
	g_assert_true(venture_database_save(fixture->database, rule, NULL, &error));
	g_assert_no_error(error);

	/* Global editors, none an administrator: membership is what decides. */
	server_fixture_create_member(fixture, "tr-both", "both-long-password", VENTURE_USER_ROLE_EDITOR, &both_id);
	trading_membership(fixture, both_id, other, VENTURE_ORGANIZATION_ROLE_FINANCE);
	server_fixture_create_member(fixture, "tr-home", "home-long-password", VENTURE_USER_ROLE_EDITOR, NULL);
	server_fixture_create_member(fixture, "tr-reader", "reader-long-password", VENTURE_USER_ROLE_EDITOR,
	                             &reader_id);
	trading_membership(fixture, reader_id, other, VENTURE_ORGANIZATION_ROLE_VIEWER);
	both = server_fixture_login(fixture, "tr-both", "both-long-password");
	home = server_fixture_login(fixture, "tr-home", "home-long-password");
	reader = server_fixture_login(fixture, "tr-reader", "reader-long-password");

	/* --- Feeds: the list, the runs, a sync --- */

	/* Default unchanged: the active organization's sources only. */
	g_assert_cmpuint(trading_call(fixture, "GET", both, NULL, &body, "/api/v1/feeds"), ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(body, "Home prices"));
	g_assert_null(strstr(body, "Evermoor prices"));
	g_clear_pointer(&body, g_free);
	g_assert_cmpuint(trading_call(fixture, "GET", both, NULL, NULL, "/api/v1/feeds/%" G_GINT64_FORMAT "/runs",
	                              other_source), ==, SOUP_STATUS_NOT_FOUND);

	g_assert_cmpuint(trading_call(fixture, "GET", both, NULL, &body, "/api/v1/feeds?organization_id=%"
	                              G_GINT64_FORMAT, other), ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(body, "Evermoor prices"));
	g_assert_null(strstr(body, "Home prices"));
	g_clear_pointer(&body, g_free);
	g_assert_cmpuint(trading_call(fixture, "GET", both, NULL, NULL, "/api/v1/feeds/due?organization_id=%"
	                              G_GINT64_FORMAT, other), ==, SOUP_STATUS_OK);
	g_assert_cmpuint(trading_call(fixture, "GET", both, NULL, NULL, "/api/v1/feeds/%" G_GINT64_FORMAT
	                              "/runs?organization_id=%" G_GINT64_FORMAT, other_source, other),
	                 ==, SOUP_STATUS_OK);
	/* The home source under the other organization's id is not there. */
	g_assert_cmpuint(trading_call(fixture, "GET", both, NULL, NULL, "/api/v1/feeds/%" G_GINT64_FORMAT
	                              "/runs?organization_id=%" G_GINT64_FORMAT, home_source, other),
	                 ==, SOUP_STATUS_NOT_FOUND);
	g_assert_cmpuint(trading_call(fixture, "POST", both, "{}", &body, "/api/v1/feeds/%" G_GINT64_FORMAT
	                              "/sync?organization_id=%" G_GINT64_FORMAT, other_source, other), ==, 202);
	g_assert_nonnull(strstr(body, "\"queued\""));
	g_clear_pointer(&body, g_free);

	/* A member of only the first organization: the second does not exist. */
	g_assert_cmpuint(trading_call(fixture, "GET", home, NULL, &body, "/api/v1/feeds?organization_id=%"
	                              G_GINT64_FORMAT, other), ==, SOUP_STATUS_NOT_FOUND);
	g_assert_null(strstr(body, "Evermoor"));
	g_clear_pointer(&body, g_free);
	g_assert_cmpuint(trading_call(fixture, "POST", home, "{}", NULL, "/api/v1/feeds/%" G_GINT64_FORMAT
	                              "/sync?organization_id=%" G_GINT64_FORMAT, other_source, other),
	                 ==, SOUP_STATUS_NOT_FOUND);
	g_assert_cmpuint(trading_call(fixture, "GET", home, NULL, NULL, "/api/v1/feeds?organization_id=999999"),
	                 ==, SOUP_STATUS_NOT_FOUND);
	g_assert_cmpuint(trading_call(fixture, "GET", home, NULL, NULL, "/api/v1/feeds?organization_id=two"),
	                 ==, SOUP_STATUS_BAD_REQUEST);

	/* A viewer there reads assigned records only, and a source is
	 * nobody's: the organization answers, its sources are not there, and
	 * a sync of one cannot be set going. */
	g_assert_cmpuint(trading_call(fixture, "GET", reader, NULL, &body, "/api/v1/feeds?organization_id=%"
	                              G_GINT64_FORMAT, other), ==, SOUP_STATUS_OK);
	g_assert_null(strstr(body, "Evermoor prices"));
	g_clear_pointer(&body, g_free);
	g_assert_cmpuint(trading_call(fixture, "POST", reader, "{}", NULL, "/api/v1/feeds/%" G_GINT64_FORMAT
	                              "/sync?organization_id=%" G_GINT64_FORMAT, other_source, other),
	                 ==, SOUP_STATUS_NOT_FOUND);

	/* --- Market: venues, quote, alerts, evaluate, promote --- */

	g_assert_cmpuint(trading_call(fixture, "GET", both, NULL, NULL, "/api/v1/market/venues?source=%"
	                              G_GINT64_FORMAT, other_source), ==, SOUP_STATUS_NOT_FOUND);
	g_assert_cmpuint(trading_call(fixture, "GET", both, NULL, &body, "/api/v1/market/venues?source=%"
	                              G_GINT64_FORMAT "&organization_id=%" G_GINT64_FORMAT, other_source, other),
	                 ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(body, "silverfen"));
	g_clear_pointer(&body, g_free);
	g_assert_cmpuint(trading_call(fixture, "GET", home, NULL, NULL, "/api/v1/market/venues?source=%"
	                              G_GINT64_FORMAT "&organization_id=%" G_GINT64_FORMAT, other_source, other),
	                 ==, SOUP_STATUS_NOT_FOUND);
	/* The price history reads the store an instrument page does, so it
	 * answers for the organization named like every other route. */
	{
		g_autoptr(VentureEntity) source = NULL;
		g_autoptr(VentureSeriesStore) store = NULL;
		g_autoptr(GError) store_error = NULL;
		g_autofree gchar *dir = NULL;
		VentureSeriesInstrument instrument;

		source = venture_database_get(fixture->database, VENTURE_TYPE_DATA_SOURCE, other_source, NULL);
		dir = venture_feeds_store_dir(fixture->config, venture_entity_get_uuid(source));
		store = venture_series_store_open(dir, &store_error);
		g_assert_no_error(store_error);
		memset(&instrument, 0, sizeof(instrument));
		instrument.key = "ore";
		instrument.name = "Ore";
		g_assert_true(venture_series_store_upsert_instrument(store, &instrument,
		                                                     g_get_real_time() / G_USEC_PER_SEC,
		                                                     NULL, NULL, &store_error));
		g_assert_no_error(store_error);
	}

	g_assert_cmpuint(trading_call(fixture, "GET", both, NULL, NULL, "/api/v1/market/history/%"
	                              G_GINT64_FORMAT "/ore", other_source), ==, SOUP_STATUS_NOT_FOUND);
	g_assert_cmpuint(trading_call(fixture, "GET", both, NULL, &body, "/api/v1/market/history/%"
	                              G_GINT64_FORMAT "/ore?organization_id=%" G_GINT64_FORMAT, other_source, other),
	                 ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(body, "\"Ore\""));
	g_clear_pointer(&body, g_free);
	g_assert_cmpuint(trading_call(fixture, "GET", home, NULL, NULL, "/api/v1/market/history/%"
	                              G_GINT64_FORMAT "/ore?organization_id=%" G_GINT64_FORMAT, other_source, other),
	                 ==, SOUP_STATUS_NOT_FOUND);
	g_assert_cmpuint(trading_call(fixture, "GET", both, NULL, NULL, "/api/v1/market/quote?product_id=999"
	                              "&organization_id=%" G_GINT64_FORMAT, other), ==, SOUP_STATUS_OK);
	g_assert_cmpuint(trading_call(fixture, "GET", home, NULL, NULL, "/api/v1/market/quote?product_id=999"
	                              "&organization_id=%" G_GINT64_FORMAT, other), ==, SOUP_STATUS_NOT_FOUND);

	g_assert_cmpuint(trading_call(fixture, "GET", both, NULL, &body, "/api/v1/market/alerts"),
	                 ==, SOUP_STATUS_OK);
	g_assert_null(strstr(body, "Evermoor undercuts"));
	g_clear_pointer(&body, g_free);
	g_assert_cmpuint(trading_call(fixture, "GET", both, NULL, &body, "/api/v1/market/alerts?organization_id=%"
	                              G_GINT64_FORMAT, other), ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(body, "Evermoor undercuts"));
	g_clear_pointer(&body, g_free);
	g_assert_cmpuint(trading_call(fixture, "GET", both, NULL, NULL, "/api/v1/market/watchlists?organization_id=%"
	                              G_GINT64_FORMAT, other), ==, SOUP_STATUS_OK);
	g_assert_cmpuint(trading_call(fixture, "GET", home, NULL, NULL, "/api/v1/market/alerts?organization_id=%"
	                              G_GINT64_FORMAT, other), ==, SOUP_STATUS_NOT_FOUND);

	g_assert_cmpuint(trading_call(fixture, "POST", both, "{}", NULL, "/api/v1/market/alerts/%" G_GINT64_FORMAT
	                              "/evaluate?record=false", venture_entity_get_id(rule)), ==, SOUP_STATUS_NOT_FOUND);
	g_assert_cmpuint(trading_call(fixture, "POST", both, "{}", NULL, "/api/v1/market/alerts/%" G_GINT64_FORMAT
	                              "/evaluate?record=false&organization_id=%" G_GINT64_FORMAT,
	                              venture_entity_get_id(rule), other), ==, SOUP_STATUS_OK);
	g_assert_cmpuint(trading_call(fixture, "POST", home, "{}", NULL, "/api/v1/market/alerts/%" G_GINT64_FORMAT
	                              "/evaluate?record=false&organization_id=%" G_GINT64_FORMAT,
	                              venture_entity_get_id(rule), other), ==, SOUP_STATUS_NOT_FOUND);
	/* Nor is a rule a viewer's to evaluate: it is not assigned to them. */
	g_assert_cmpuint(trading_call(fixture, "POST", reader, "{}", NULL, "/api/v1/market/alerts/%" G_GINT64_FORMAT
	                              "/evaluate?organization_id=%" G_GINT64_FORMAT,
	                              venture_entity_get_id(rule), other), ==, SOUP_STATUS_NOT_FOUND);

	/* Promotion files the record under the organization named. */
	json = g_strdup_printf("{\"data_source_id\":%" G_GINT64_FORMAT ",\"kind\":\"venue\",\"key\":\"silverfen\"}",
	                       other_source);
	g_assert_cmpuint(trading_call(fixture, "POST", both, json, NULL, "/api/v1/market/promote"),
	                 ==, SOUP_STATUS_NOT_FOUND);
	g_clear_pointer(&json, g_free);
	json = g_strdup_printf("{\"data_source_id\":%" G_GINT64_FORMAT ",\"kind\":\"venue\",\"key\":\"silverfen\","
	                       "\"organization_id\":%" G_GINT64_FORMAT "}", other_source, other);
	g_assert_cmpuint(trading_call(fixture, "POST", home, json, &body, "/api/v1/market/promote"),
	                 ==, SOUP_STATUS_NOT_FOUND);
	g_assert_null(strstr(body, "silverfen"));
	g_clear_pointer(&body, g_free);
	g_assert_cmpuint(trading_call(fixture, "POST", both, json, &body, "/api/v1/market/promote"),
	                 ==, SOUP_STATUS_OK);
	{
		g_autoptr(JsonNode) venue = json_from_string(body, &error);

		g_assert_no_error(error);
		g_assert_cmpint(json_object_get_int_member(json_node_get_object(venue), "organization_id"), ==, other);
		g_assert_cmpstr(json_object_get_string_member(json_node_get_object(venue), "key"), ==, "silverfen");
	}
	g_clear_pointer(&body, g_free);
	g_clear_pointer(&json, g_free);

	/* --- Accounts: the overview, an account, the inventory, the P&L --- */

	g_assert_cmpuint(trading_call(fixture, "GET", both, NULL, NULL, "/api/v1/accounts?source=%"
	                              G_GINT64_FORMAT, other_source), ==, SOUP_STATUS_NOT_FOUND);
	g_assert_cmpuint(trading_call(fixture, "GET", both, NULL, &body, "/api/v1/accounts?source=%"
	                              G_GINT64_FORMAT "&organization_id=%" G_GINT64_FORMAT, other_source, other),
	                 ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(body, "\"accounts\""));
	g_clear_pointer(&body, g_free);
	g_assert_cmpuint(trading_call(fixture, "GET", home, NULL, &body, "/api/v1/accounts?organization_id=%"
	                              G_GINT64_FORMAT, other), ==, SOUP_STATUS_NOT_FOUND);
	g_assert_null(strstr(body, "Evermoor"));
	g_clear_pointer(&body, g_free);
	g_assert_cmpuint(trading_call(fixture, "GET", both, NULL, NULL, "/api/v1/accounts/%" G_GINT64_FORMAT
	                              "/someone", other_source), ==, SOUP_STATUS_NOT_FOUND);
	g_assert_cmpuint(trading_call(fixture, "GET", home, NULL, NULL, "/api/v1/accounts/%" G_GINT64_FORMAT
	                              "/someone?organization_id=%" G_GINT64_FORMAT, other_source, other),
	                 ==, SOUP_STATUS_NOT_FOUND);
	g_assert_cmpuint(trading_call(fixture, "GET", both, NULL, NULL, "/api/v1/accounts/inventory?source=%"
	                              G_GINT64_FORMAT, other_source), ==, SOUP_STATUS_NOT_FOUND);
	g_assert_cmpuint(trading_call(fixture, "GET", both, NULL, NULL, "/api/v1/accounts/pnl?source=%"
	                              G_GINT64_FORMAT, other_source), ==, SOUP_STATUS_NOT_FOUND);
	g_assert_cmpuint(trading_call(fixture, "GET", both, NULL, NULL, "/api/v1/accounts/pnl?source=%"
	                              G_GINT64_FORMAT "&organization_id=%" G_GINT64_FORMAT, other_source, other),
	                 ==, SOUP_STATUS_OK);
	/* A viewer there sees no source at all: an empty overview. */
	g_assert_cmpuint(trading_call(fixture, "GET", reader, NULL, &body, "/api/v1/accounts?organization_id=%"
	                              G_GINT64_FORMAT, other), ==, SOUP_STATUS_OK);
	g_assert_null(strstr(body, "Evermoor prices"));
	g_clear_pointer(&body, g_free);

	/* --- Arbitrage: the scan, an export, a record --- */

	g_assert_cmpuint(trading_call(fixture, "GET", both, NULL, NULL, "/api/v1/arbitrage/scan?data_source_id=%"
	                              G_GINT64_FORMAT, other_source), ==, SOUP_STATUS_NOT_FOUND);
	g_assert_cmpuint(trading_call(fixture, "GET", both, NULL, &body, "/api/v1/arbitrage/scan?data_source_id=%"
	                              G_GINT64_FORMAT "&organization_id=%" G_GINT64_FORMAT, other_source, other),
	                 ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(body, "\"rows\""));
	g_clear_pointer(&body, g_free);
	g_assert_cmpuint(trading_call(fixture, "GET", home, NULL, NULL, "/api/v1/arbitrage/scan?organization_id=%"
	                              G_GINT64_FORMAT, other), ==, SOUP_STATUS_NOT_FOUND);
	g_assert_cmpuint(trading_call(fixture, "GET", both, NULL, NULL, "/api/v1/arbitrage/export?format=csv"
	                              "&organization_id=%" G_GINT64_FORMAT, other), ==, SOUP_STATUS_OK);
	g_assert_cmpuint(trading_call(fixture, "GET", home, NULL, NULL, "/api/v1/arbitrage/export?format=csv"
	                              "&organization_id=%" G_GINT64_FORMAT, other), ==, SOUP_STATUS_NOT_FOUND);
	g_assert_cmpuint(trading_call(fixture, "GET", both, NULL, NULL, "/api/v1/arbitrage/crafting"
	                              "?organization_id=%" G_GINT64_FORMAT, other), ==, SOUP_STATUS_OK);
	g_assert_cmpuint(trading_call(fixture, "GET", home, NULL, NULL, "/api/v1/arbitrage/crafting"
	                              "?organization_id=%" G_GINT64_FORMAT, other), ==, SOUP_STATUS_NOT_FOUND);
	g_assert_cmpuint(trading_call(fixture, "GET", both, NULL, NULL, "/api/v1/arbitrage/plan"
	                              "?organization_id=%" G_GINT64_FORMAT, other), ==, SOUP_STATUS_OK);
	g_assert_cmpuint(trading_call(fixture, "GET", home, NULL, NULL, "/api/v1/arbitrage/plan"
	                              "?organization_id=%" G_GINT64_FORMAT, other), ==, SOUP_STATUS_NOT_FOUND);

	/* A member's record reaches the scan (which has nothing to record);
	 * a stranger's stops at the organization. */
	json = g_strdup_printf("{\"key\":\"spread:none\",\"organization_id\":\"%" G_GINT64_FORMAT "\"}", other);
	g_assert_cmpuint(trading_call(fixture, "POST", both, json, &body, "/api/v1/arbitrage/record"),
	                 ==, SOUP_STATUS_NOT_FOUND);
	g_assert_nonnull(strstr(body, "no longer there"));
	g_clear_pointer(&body, g_free);
	g_assert_cmpuint(trading_call(fixture, "POST", home, json, &body, "/api/v1/arbitrage/record"),
	                 ==, SOUP_STATUS_NOT_FOUND);
	g_assert_nonnull(strstr(body, "There is no organization"));
	g_clear_pointer(&body, g_free);

	/* --- Lists: watchlists and recipe lists, read by any member,
	 * written by an editor, another organization's not found --- */
	g_assert_cmpuint(trading_call(fixture, "GET", both, NULL, NULL, "/api/v1/arbitrage/recipe-lists"
	                              "?organization_id=%" G_GINT64_FORMAT, other), ==, SOUP_STATUS_OK);
	g_assert_cmpuint(trading_call(fixture, "GET", home, NULL, NULL, "/api/v1/arbitrage/recipe-lists"
	                              "?organization_id=%" G_GINT64_FORMAT, other), ==, SOUP_STATUS_NOT_FOUND);
	json = g_strdup_printf("{\"data_source_id\":%" G_GINT64_FORMAT ",\"key\":\"x\",\"list\":\"Bags\","
	                       "\"organization_id\":%" G_GINT64_FORMAT "}", other_source, other);
	g_assert_cmpuint(trading_call(fixture, "POST", home, json, NULL, "/api/v1/market/watchlists/add"),
	                 ==, SOUP_STATUS_NOT_FOUND);
	g_clear_pointer(&json, g_free);
	{
		g_autofree gchar *viewer = NULL;

		/* A viewer reads the lists and every page they narrow, and
		 * writes none of them. */
		server_fixture_create_member(fixture, "tr-viewer", "viewer-long-password", VENTURE_USER_ROLE_VIEWER, NULL);
		viewer = server_fixture_login(fixture, "tr-viewer", "viewer-long-password");
		g_assert_cmpuint(trading_call(fixture, "GET", viewer, NULL, NULL, "/api/v1/arbitrage/recipe-lists"),
		                 ==, SOUP_STATUS_OK);
		g_assert_cmpuint(trading_call(fixture, "GET", viewer, NULL, NULL, "/api/v1/market/watchlists"),
		                 ==, SOUP_STATUS_OK);
		g_assert_cmpuint(trading_call(fixture, "POST", viewer, "{\"recipe_id\":1,\"list\":\"Bags\"}", NULL,
		                              "/api/v1/arbitrage/recipe-lists/add"), ==, SOUP_STATUS_FORBIDDEN);
		g_assert_cmpuint(trading_call(fixture, "POST", viewer, "{\"entry_id\":1}", NULL,
		                              "/api/v1/arbitrage/recipe-lists/remove"), ==, SOUP_STATUS_FORBIDDEN);
		json = g_strdup_printf("{\"data_source_id\":%" G_GINT64_FORMAT ",\"key\":\"x\",\"list\":\"Bags\"}",
		                       home_source);
		g_assert_cmpuint(trading_call(fixture, "POST", viewer, json, NULL, "/api/v1/market/watchlists/add"),
		                 ==, SOUP_STATUS_FORBIDDEN);
		g_assert_cmpuint(trading_call(fixture, "POST", viewer, "{\"entry_id\":1}", NULL,
		                              "/api/v1/market/watchlists/remove"), ==, SOUP_STATUS_FORBIDDEN);
		g_clear_pointer(&json, g_free);
	}

	/* --- Dashboards: a template or a definition filed under the
	 * organization named, judged like the rest. The Operations page is
	 * about a trading organization's accounts, and filed under the
	 * default one it would open there and show nothing. --- */
	{
		g_autoptr(VentureEntity) made = NULL;
		g_autoptr(JsonNode) parsed = NULL;
		gint64 made_id;

		json = g_strdup_printf("{\"template\":\"operations\",\"organization_id\":%" G_GINT64_FORMAT "}",
		                       other);
		g_assert_cmpuint(trading_call(fixture, "POST", both, json, &body, "/api/v1/dashboards/from-template"),
		                 ==, SOUP_STATUS_CREATED);
		parsed = json_from_string(body, &error);
		g_assert_no_error(error);
		made_id = json_object_get_int_member(json_node_get_object(parsed), "id");
		made = venture_database_get(fixture->database, VENTURE_TYPE_DASHBOARD, made_id, &error);
		g_assert_no_error(error);
		g_assert_cmpint(venture_entity_get_organization_id(made), ==, other);
		g_clear_pointer(&body, g_free);

		/* A stranger to it is told it does not exist; a bad id is a 400. */
		g_assert_cmpuint(trading_call(fixture, "POST", home, json, &body, "/api/v1/dashboards/from-template"),
		                 ==, SOUP_STATUS_NOT_FOUND);
		g_assert_nonnull(strstr(body, "There is no organization"));
		g_clear_pointer(&body, g_free);
		/* A viewer member reads the organization but may not build in it. */
		g_assert_cmpuint(trading_call(fixture, "POST", reader, json, NULL, "/api/v1/dashboards/from-template"),
		                 ==, SOUP_STATUS_FORBIDDEN);
		g_assert_cmpuint(trading_call(fixture, "POST", both, "{\"template\":\"operations\",\"organization_id\":\"two\"}",
		                              NULL, "/api/v1/dashboards/from-template"), ==, SOUP_STATUS_BAD_REQUEST);

		/* An import takes the organization in the query; the definition
		 * is the file's, whole. */
		g_assert_cmpuint(trading_call(fixture, "POST", both, "{\"name\":\"Evermoor desk\",\"widgets\":[]}", &body,
		                              "/api/v1/dashboards/import?organization_id=%" G_GINT64_FORMAT, other),
		                 ==, SOUP_STATUS_CREATED);
		g_clear_pointer(&parsed, json_node_unref);
		g_clear_object(&made);
		parsed = json_from_string(body, &error);
		g_assert_no_error(error);
		made = venture_database_get(fixture->database, VENTURE_TYPE_DASHBOARD,
		                            json_object_get_int_member(json_node_get_object(parsed), "id"), &error);
		g_assert_no_error(error);
		g_assert_cmpint(venture_entity_get_organization_id(made), ==, other);
		g_clear_pointer(&body, g_free);
		g_assert_cmpuint(trading_call(fixture, "POST", home, "{\"name\":\"Nope\",\"widgets\":[]}", NULL,
		                              "/api/v1/dashboards/import?organization_id=%" G_GINT64_FORMAT, other),
		                 ==, SOUP_STATUS_NOT_FOUND);

		/* None named: the default organization, as before. */
		g_assert_cmpuint(trading_call(fixture, "POST", both, "{\"template\":\"work\"}", &body,
		                              "/api/v1/dashboards/from-template"), ==, SOUP_STATUS_CREATED);
		g_clear_pointer(&parsed, json_node_unref);
		g_clear_object(&made);
		parsed = json_from_string(body, &error);
		g_assert_no_error(error);
		made = venture_database_get(fixture->database, VENTURE_TYPE_DASHBOARD,
		                            json_object_get_int_member(json_node_get_object(parsed), "id"), &error);
		g_assert_no_error(error);
		g_assert_cmpint(venture_entity_get_organization_id(made), ==, home_org);
		g_clear_pointer(&body, g_free);
		g_clear_pointer(&json, g_free);
	}

	g_object_set(fixture->config, "feeds-enabled", FALSE, NULL);
}
#endif
/*
 * The price oracle and promotion through the server: viewers may ask,
 * editors may promote, and both are gone with the module.
 *
 * What breaks if this regresses: a viewer creates records by promoting,
 * the quote route is swallowed by the generic /api/v1/:type routes, or the
 * routes answer with marketdata off.
 */
static void test_auth_marketdata(ServerFixture *fixture, gconstpointer unused)
{
	g_autofree gchar *viewer = NULL, *editor = NULL, *page = NULL, *member = NULL;
	(void)unused;
	server_fixture_create_user(fixture, "md-viewer", "viewer-long-password", VENTURE_USER_ROLE_VIEWER, NULL);
	viewer = server_fixture_login(fixture, "md-viewer", "viewer-long-password");
	server_fixture_create_member(fixture, "md-member", "member-long-password", VENTURE_USER_ROLE_VIEWER, NULL);
	member = server_fixture_login(fixture, "md-member", "member-long-password");
	server_fixture_create_member(fixture, "md-editor", "editor-long-password", VENTURE_USER_ROLE_EDITOR, NULL);
	editor = server_fixture_login(fixture, "md-editor", "editor-long-password");

	/* A product nothing names: asked, answered with nothing. */
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/api/v1/market/quote?product_id=999&basis=min",
		editor, NULL, &page, NULL), ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(page, "\"found\" : false"));
	g_assert_nonnull(strstr(page, "\"evidence\""));
	g_clear_pointer(&page, g_free);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/api/v1/market/quote?product_id=1&basis=cheapest",
		editor, NULL, NULL, NULL), ==, SOUP_STATUS_BAD_REQUEST);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/api/v1/market/quote?instrument_id=999",
		editor, NULL, NULL, NULL), ==, SOUP_STATUS_NOT_FOUND);

	/* Promotion creates records: not a viewer's. */
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/market/promote", viewer,
		"{\"data_source_id\":1,\"kind\":\"instrument\",\"key\":\"1\"}", NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/market/promote", editor,
		"{\"kind\":\"thing\"}", NULL, NULL), ==, SOUP_STATUS_UNPROCESSABLE_ENTITY);

	/* An account is a kind promotion takes; it reads a store, which the
	 * feeds module keeps, and the refusal says so (a configuration error,
	 * as for an instrument or a venue). */
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/market/promote", editor,
		"{\"data_source_id\":1,\"kind\":\"account\",\"key\":\"Drgold\"}", &page, NULL), ==,
		SOUP_STATUS_INTERNAL_SERVER_ERROR);
	g_assert_nonnull(strstr(page, "feeds module is off"));
	g_clear_pointer(&page, g_free);

	/* Alert rules are an editor's data; hits are evidence nobody writes. */
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/alert_rule", editor,
		"{\"name\":\"Undercuts\",\"kind\":\"undercut\"}", &page, NULL), ==, SOUP_STATUS_CREATED);
	g_assert_nonnull(strstr(page, "\"enabled\""));
	g_clear_pointer(&page, g_free);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/alert_rule", editor,
		"{\"name\":\"Cheap\",\"kind\":\"below\"}", NULL, NULL), ==, SOUP_STATUS_UNPROCESSABLE_ENTITY);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/alert_hit", editor,
		"{\"rule_id\":1,\"message\":\"made up\"}", NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);

	/*
	 * The Trading pages answer a viewer with feeds off -- "no data
	 * sources", not an error -- and the writes behind their buttons
	 * are an editor's: a viewer may neither promote nor evaluate.
	 */
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/market/browse", member, NULL, &page, NULL),
		==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(page, "No data sources"));
	g_clear_pointer(&page, g_free);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/api/v1/market/deals", member, NULL, &page, NULL),
		==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(page, "\"available\" : false"));
	g_clear_pointer(&page, g_free);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/market/alerts", member, NULL, &page, NULL),
		==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(page, "Undercuts"));
	g_clear_pointer(&page, g_free);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/market/i/1/2770", member, "action=promote", NULL, NULL),
		==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/market/alerts/1/evaluate", member, "{}",
		NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/api/v1/market/browse?sort=password", member, NULL,
		NULL, NULL), ==, SOUP_STATUS_BAD_REQUEST);

	/* Off: gone, not an error. */
	venture_config_set_module_enabled(fixture->config, "marketdata", FALSE);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/api/v1/market/quote?product_id=1",
		editor, NULL, NULL, NULL), ==, SOUP_STATUS_NOT_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/market/browse",
		editor, NULL, NULL, NULL), ==, SOUP_STATUS_NOT_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/api/v1/market/alerts",
		editor, NULL, NULL, NULL), ==, SOUP_STATUS_NOT_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/api/v1/instrument",
		editor, NULL, NULL, NULL), ==, SOUP_STATUS_NOT_FOUND);
	venture_config_set_module_enabled(fixture->config, "marketdata", TRUE);
}
static void test_auth_connector_settings(ServerFixture *fixture, gconstpointer unused)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) key = g_bytes_new_static("01234567890123456789012345678901", 32);
	g_autoptr(VentureEntity) user = NULL, account = NULL;
	g_autofree gchar *path = NULL, *alice = NULL, *bob = NULL, *page = NULL;
	g_object_set(fixture->config, "imap-allowed-endpoints", "imap.ui.test:993", NULL);
	g_assert_true(venture_integration_service_set_key(venture_integration_service_get(fixture->database), key, &error));
	server_fixture_create_member(fixture, "connector-alice", "alice-long-password", VENTURE_USER_ROLE_EDITOR, NULL);
	server_fixture_create_member(fixture, "connector-bob", "bob-long-password", VENTURE_USER_ROLE_EDITOR, NULL);
	{
		g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_USER);
		venture_query_add_filter_string(query, "username", VENTURE_FILTER_OP_EQ, "connector-alice", NULL);
		user = venture_database_find_one(fixture->database, query, &error);
	}
	g_assert_no_error(error); g_assert_nonnull(user);
	account = g_object_new(VENTURE_TYPE_MAIL_ACCOUNT, "organization-id", (gint64)1,
		"private-owner-id", venture_entity_get_id(user), "address", "private@ui.test", "imap-host", "imap.ui.test",
		"imap-port", (gint64)993, "imap-tls", "tls", "username", "private", "folders", "INBOX", NULL);
	g_assert_true(venture_database_save(fixture->database, account, NULL, &error));
	g_assert_no_error(error);
	path = g_strdup_printf("/connectors/mail_account/%" G_GINT64_FORMAT "/settings", venture_entity_get_id(account));
	alice = server_fixture_login(fixture, "connector-alice", "alice-long-password");
	bob = server_fixture_login(fixture, "connector-bob", "bob-long-password");
	g_assert_cmpuint(server_fixture_request(fixture, "GET", path, bob, NULL, NULL, NULL), ==, SOUP_STATUS_NOT_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", path, alice, NULL, &page, NULL), ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(page, "Private account"));
	g_assert_nonnull(strstr(page, "Last sync attempt: Never"));
	g_clear_pointer(&page, g_free);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", path, alice,
		"operation=configure&binding_id=0&version=0&password=PRIVATE_UI_PASSWORD", &page, NULL), ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(page, "Settings saved")); g_assert_null(strstr(page, "PRIVATE_UI_PASSWORD"));
	g_clear_pointer(&page, g_free);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", path, alice, NULL, &page, NULL), ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(page, "Configured")); g_assert_null(strstr(page, "PRIVATE_UI_PASSWORD"));
	g_clear_pointer(&page, g_free);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", path, alice,
		"operation=configure&binding_id=0&version=0&password=STALE_UI_PASSWORD", &page, NULL), ==, SOUP_STATUS_BAD_REQUEST);
	g_assert_null(strstr(page, "STALE_UI_PASSWORD"));
	g_assert_cmpuint(server_fixture_request(fixture, "POST", path, bob,
		"operation=configure&binding_id=0&version=0&password=OTHER_UI_PASSWORD", NULL, NULL), ==, SOUP_STATUS_NOT_FOUND);
}
/* the hosted platform provisions the same scoped mailbox for one business without
 * exposing its password in a normal mail_account record. Retrying must not
 * rotate the connector or create a second binding. */
static void test_auth_booking_reply_connector(ServerFixture *fixture, gconstpointer unused)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) key = g_bytes_new_static("01234567890123456789012345678901", 32);
	g_autoptr(VentureEntity) account = NULL;
	g_autoptr(VentureEntity) created_account = NULL;
	g_autoptr(VentureEntity) stored = NULL;
	g_autoptr(VentureConnectorSession) binding = NULL;
	g_autoptr(JsonNode) created_node = NULL;
	g_autofree gchar *owner = NULL, *editor = NULL, *path = NULL, *record_path = NULL, *answer = NULL, *observed_prefix = NULL;
	gint64 created_id;
	(void)unused;
	g_object_set(fixture->config, "imap-allowed-endpoints", "imap.reply.test:993", NULL);
	g_assert_true(venture_integration_service_set_key(venture_integration_service_get(fixture->database), key, &error));
	server_fixture_create_member(fixture, "reply-owner", "owner-long-password", VENTURE_USER_ROLE_OWNER, NULL);
	server_fixture_create_member(fixture, "reply-editor", "editor-long-password", VENTURE_USER_ROLE_EDITOR, NULL);
	owner = server_fixture_login(fixture, "reply-owner", "owner-long-password");
	editor = server_fixture_login(fixture, "reply-editor", "editor-long-password");
	/* Provisioning uses the ordinary record API before the private connector. */
	g_assert_cmpuint(server_fixture_json(fixture, "POST", "/api/v1/mail_account", owner,
		"{\"organization_id\":1,\"private_owner_id\":0,\"address\":\"replies@lightsite.app\",\"imap_host\":\"imap.reply.test\",\"imap_port\":993,\"imap_tls\":\"tls\",\"username\":\"replies@lightsite.app\",\"folders\":\"INBOX\",\"reply_alias_prefix\":\"r-fedcba9876543210fedcba98+\",\"internal_domains\":\"lightsite.app\",\"active\":false}", &answer), ==, SOUP_STATUS_CREATED);
	g_assert_nonnull(strstr(answer, "r-fedcba9876543210fedcba98+"));
	created_node = venture_json_parse(answer, NULL);
	created_id = json_object_get_int_member(json_node_get_object(created_node), "id");
	record_path = g_strdup_printf("/api/v1/mail_account/%" G_GINT64_FORMAT, created_id);
	/* The shared password stays bound to this alias; an owner must not
	 * retarget it to another business's alias after provisioning. */
	g_assert_cmpuint(server_fixture_json(fixture, "PATCH", record_path, owner,
		"{\"reply_alias_prefix\":\"r-another-business+\"}", NULL), ==, SOUP_STATUS_UNPROCESSABLE_ENTITY);
	created_account = venture_database_get(fixture->database, VENTURE_TYPE_MAIL_ACCOUNT, created_id, &error);
	g_assert_no_error(error);
	g_object_get(created_account, "reply-alias-prefix", &observed_prefix, NULL);
	g_assert_cmpstr(observed_prefix, ==, "r-fedcba9876543210fedcba98+");
	g_clear_pointer(&answer, g_free);
	account = g_object_new(VENTURE_TYPE_MAIL_ACCOUNT, "organization-id", (gint64)1,
		"private-owner-id", (gint64)0, "address", "replies@lightsite.app", "imap-host", "imap.reply.test",
		"imap-port", (gint64)993, "imap-tls", "tls", "username", "replies@lightsite.app",
		"reply-alias-prefix", "r-0123456789abcdef01234567+", "active", FALSE, NULL);
	g_assert_true(venture_database_save(fixture->database, account, NULL, &error));
	g_assert_no_error(error);
	path = g_strdup_printf("/api/v1/mail_accounts/%" G_GINT64_FORMAT "/connector", venture_entity_get_id(account));
	g_assert_cmpuint(server_fixture_json(fixture, "POST", path, NULL, "{\"password\":\"synthetic-mailbox-password\"}", NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_json(fixture, "POST", path, editor, "{\"password\":\"synthetic-mailbox-password\"}", NULL), ==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_json(fixture, "POST", path, owner, "{\"password\":\"synthetic-mailbox-password\"}", &answer), ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(answer, "\"configured\""));
	g_assert_nonnull(strstr(answer, "true"));
	g_assert_null(strstr(answer, "synthetic-mailbox-password"));
	binding = venture_connector_open(fixture->database, fixture->config, account, &error);
	g_assert_no_error(error);
	g_assert_nonnull(binding);
	g_assert_cmpstr(venture_connector_session_get_password(binding), ==, "synthetic-mailbox-password");
	g_assert_cmpuint(server_fixture_json(fixture, "POST", path, owner, "{\"password\":\"synthetic-mailbox-password\"}", NULL), ==, SOUP_STATUS_OK);
	g_assert_cmpuint(server_fixture_json(fixture, "POST", path, owner, "{\"password\":\"rotated-synthetic-password\"}", NULL), ==, SOUP_STATUS_OK);
	g_clear_object(&binding);
	binding = venture_connector_open(fixture->database, fixture->config, account, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(venture_connector_session_get_password(binding), ==, "rotated-synthetic-password");
	/* A privileged internal edit must not retarget an existing credential. */
	g_clear_object(&binding);
	g_object_set(account, "reply-alias-prefix", "r-another-business+", NULL);
	g_assert_false(venture_database_save(fixture->database, account, NULL, &error));
	g_assert_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION);
	g_clear_error(&error);
	stored = venture_database_get(fixture->database, VENTURE_TYPE_MAIL_ACCOUNT, venture_entity_get_id(account), &error);
	g_assert_no_error(error);
	g_clear_pointer(&observed_prefix, g_free);
	g_object_get(stored, "reply-alias-prefix", &observed_prefix, NULL);
	g_assert_cmpstr(observed_prefix, ==, "r-0123456789abcdef01234567+");
	binding = venture_connector_open(fixture->database, fixture->config, stored, &error);
	g_assert_no_error(error);
	g_assert_nonnull(binding);
}


/* Printer probes spend network authority, so a record reader may list
 * names but cannot query hardware or print an administrative test page. */
static void
test_auth_printer_roles(
	ServerFixture *fixture,
	gconstpointer data
){
	g_autofree gchar *cookie = NULL;
	(void)data;
	server_fixture_create_member(fixture, "printer-viewer", "printer-password", VENTURE_USER_ROLE_VIEWER, NULL);
	cookie = server_fixture_login(fixture, "printer-viewer", "printer-password");
	g_assert_cmpuint(server_fixture_json(fixture, "GET", "/api/v1/printers", cookie, NULL, NULL), ==, SOUP_STATUS_OK);
	g_assert_cmpuint(server_fixture_json(fixture, "GET", "/api/v1/printers/test/status", cookie, NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_json(fixture, "POST", "/api/v1/printers/test/test", cookie, "{}", NULL), ==, SOUP_STATUS_FORBIDDEN);
}

/* ==========================================================================
 * A plugin's web extension
 * ========================================================================== */

static HtmxResponse *
auth_probe_page(
	HtmxRequest	*request,
	GHashTable	*params,
	gpointer	 user_data
){
	VentureWebServer *server = user_data;
	HtmxResponse *refusal;

	(void)params;

	refusal = venture_web_server_require_page(server, request,
	                                          VENTURE_USER_ROLE_VIEWER);

	if (NULL != refusal)
		return refusal;

	return venture_web_server_render_page(server, request, "/x/auth-probe",
	                                      "Probe", "<p>extension page</p>");
}

static HtmxResponse *
auth_probe_admin_page(
	HtmxRequest	*request,
	GHashTable	*params,
	gpointer	 user_data
){
	VentureWebServer *server = user_data;
	HtmxResponse *refusal;

	(void)params;

	refusal = venture_web_server_require_page(server, request,
	                                          VENTURE_USER_ROLE_ADMIN);

	if (NULL != refusal)
		return refusal;

	return venture_web_server_render_page(server, request, NULL, "Probe",
	                                      "<p>admin only</p>");
}

static HtmxResponse *
auth_probe_api(
	HtmxRequest	*request,
	GHashTable	*params,
	gpointer	 user_data
){
	VentureWebServer *server = user_data;
	HtmxResponse *response;

	(void)params;

	response = venture_web_server_require_api(server, request,
	                                          VENTURE_USER_ROLE_VIEWER);

	if (NULL != response)
		return response;

	response = htmx_response_new_with_content("{\"probe\":true}");
	htmx_response_set_content_type(response, "application/json");

	return response;
}

/* Would shadow a built-in page, if extensions ran before the core. */
static HtmxResponse *
auth_probe_shadow(
	HtmxRequest	*request,
	GHashTable	*params,
	gpointer	 user_data
){
	(void)request;
	(void)params;
	(void)user_data;

	return htmx_response_new_with_content("shadowed by a plugin");
}

static gboolean
auth_probe_extension(
	VentureWebServer	 *server,
	gpointer		  user_data,
	GError			**error
){
	(void)user_data;

	venture_web_server_add_classified_route(server, HTMX_METHOD_GET,
		"/x/auth-probe", VENTURE_DATA_CLASS_TENANT, VENTURE_HOSTED_ROUTE_NONE,
		auth_probe_page, server);
	venture_web_server_add_classified_route(server, HTMX_METHOD_GET,
		"/x/auth-probe/admin", VENTURE_DATA_CLASS_TENANT,
		VENTURE_HOSTED_ROUTE_NONE, auth_probe_admin_page, server);
	venture_web_server_add_classified_route(server, HTMX_METHOD_GET,
		"/x/auth-probe/api", VENTURE_DATA_CLASS_TENANT,
		VENTURE_HOSTED_ROUTE_NONE, auth_probe_api, server);
	venture_web_server_add_classified_route(server, HTMX_METHOD_GET,
		"/reports", VENTURE_DATA_CLASS_TENANT, VENTURE_HOSTED_ROUTE_NONE,
		auth_probe_shadow, server);

	return venture_web_server_add_nav_link(server, "/x/auth-probe",
	                                       "Auth probe", "plug", NULL, error);
}

/*
 * A plugin's routes carry their own guards, like every built-in route:
 * an anonymous page request is sent to the login page, an anonymous API
 * request is a 401, a role short of the page's is a 403 -- and a plugin
 * cannot take over a built-in path, because its routes are added after.
 *
 * What breaks if this regresses: an extension route is invisible to the
 * route lists this file walks, so a guard it forgot would be a page open
 * to the internet that no other test notices; and a plugin registering
 * /reports before the core would replace the page every report links to.
 */
static void
test_auth_web_extension_routes(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *viewer = NULL;
	g_autofree gchar *page = NULL;
	g_autofree gchar *reports = NULL;
	g_autofree gchar *api = NULL;

	(void)user_data;

	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/x/auth-probe"),
	                 ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture,
	                                              "/x/auth-probe/admin"),
	                 ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture,
	                                              "/x/auth-probe/api"),
	                 ==, SOUP_STATUS_UNAUTHORIZED);

	server_fixture_create_member(fixture, "vera", "v-long-password",
	                             VENTURE_USER_ROLE_VIEWER, NULL);
	viewer = server_fixture_login(fixture, "vera", "v-long-password");
	g_assert_nonnull(viewer);

	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/x/auth-probe",
		viewer, NULL, &page, NULL), ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(page, "extension page"));

	/* The extension's row is in the sidebar it drew, under its heading. */
	g_assert_nonnull(strstr(page,
		"<summary class=\"nav-section\">Plugins</summary>"));
	g_assert_nonnull(strstr(page, "href=\"/x/auth-probe\""));

	g_assert_cmpuint(server_fixture_request(fixture, "GET",
		"/x/auth-probe/api", viewer, NULL, &api, NULL), ==, SOUP_STATUS_OK);
	g_assert_cmpuint(server_fixture_request(fixture, "GET",
		"/x/auth-probe/admin", viewer, NULL, NULL, NULL),
		==, SOUP_STATUS_FORBIDDEN);

	/* The built-in page, not the plugin's. */
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/reports",
		viewer, NULL, &reports, NULL), ==, SOUP_STATUS_OK);
	g_assert_null(strstr(reports, "shadowed by a plugin"));

	/* What the sidebar offers, the palette finds. */
	{
		g_autofree gchar *palette = NULL;

		g_assert_cmpuint(server_fixture_request(fixture, "GET",
			"/api/v1/palette?q=auth%20probe", viewer, NULL, &palette, NULL),
			==, SOUP_STATUS_OK);
		g_assert_nonnull(strstr(palette, "/x/auth-probe"));
	}
}

/* Lane 5, sales: every new route refuses the anonymous, a viewer cannot
 * drag a deal or decide an AI score, and a mailbox sign-in started by one
 * person cannot be finished by another. A missing guard looks exactly
 * like nothing, so each route is named. */
static void
test_auth_sales_routes(ServerFixture *fixture, gconstpointer unused)
{
	g_autofree gchar *viewer = NULL;
	g_autofree gchar *editor = NULL;
	g_autofree gchar *body = NULL;
	g_autofree gchar *path = NULL;
	g_autoptr(VentureDeal) deal = venture_deal_new();
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_PIPELINE_STAGE);
	g_autoptr(VentureEntity) stage = NULL;
	g_autoptr(VentureEntity) current = NULL;
	g_autoptr(GError) error = NULL;
	gint64 stage_id = 0;
	(void)unused;
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/deals/board.js"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/leads/1/ai_score", NULL, "", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/leads/1/ai_score", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/lead_score_proposals/1/accept", NULL, "", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/lead_score_proposals/1/dismiss", NULL, "", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/lead_score_proposals/1/accept", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/lead_score_proposals/1/dismiss", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/mail_accounts/1/oauth/start"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/mail/oauth/callback?state=x&code=y"), ==, SOUP_STATUS_FOUND);
	/* QuickBooks Connect (VENTURE #655): the page and both halves of the
	 * sign-in want a session before anything is read or sent to Intuit. */
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/books-import/quickbooks"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/books-import/quickbooks/connect"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/books-import/quickbooks/callback?state=x&code=y&realmId=1"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/mail_oauth_providers/1/client", NULL, "client_id=a&client_secret=b", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/interactions/1/reply", NULL, "body=hi", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/interactions/1/reply", NULL, "{\"body\":\"hi\"}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/lead_score_proposal"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/mail_oauth_provider"), ==, SOUP_STATUS_UNAUTHORIZED);

	/* A viewer reads the board but its drop is refused before the service. */
	server_fixture_create_member(fixture, "sales-viewer", "viewer-long-password", VENTURE_USER_ROLE_VIEWER, NULL);
	server_fixture_create_member(fixture, "sales-editor", "editor-long-password", VENTURE_USER_ROLE_EDITOR, NULL);
	viewer = server_fixture_login(fixture, "sales-viewer", "viewer-long-password");
	editor = server_fixture_login(fixture, "sales-editor", "editor-long-password");
	g_object_set(deal, "name", "Viewer drag", "organization-id", venture_context_get_default_organization_id(fixture->context), NULL);
	g_assert_true(venture_database_save(fixture->database, VENTURE_ENTITY(deal), NULL, &error));
	g_assert_no_error(error);
	venture_query_add_filter_int(query, "position", VENTURE_FILTER_OP_EQ, 1, NULL);
	stage = venture_database_find_one(fixture->database, query, &error);
	g_assert_nonnull(stage);
	path = g_strdup_printf("/deals/%" G_GINT64_FORMAT "/move", venture_entity_get_id(VENTURE_ENTITY(deal)));
	body = g_strdup_printf("stage_id=%" G_GINT64_FORMAT "&version=%" G_GINT64_FORMAT, venture_entity_get_id(stage),
		venture_entity_get_version(VENTURE_ENTITY(deal)));
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/deals/board.js", viewer, NULL, NULL, NULL), ==, SOUP_STATUS_OK);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", path, viewer, body, NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);
	current = venture_database_get(fixture->database, VENTURE_TYPE_DEAL, venture_entity_get_id(VENTURE_ENTITY(deal)), &error);
	g_object_get(current, "stage-id", &stage_id, NULL);
	g_assert_cmpint(stage_id, !=, venture_entity_get_id(stage));
	g_assert_cmpuint(server_fixture_request(fixture, "POST", path, editor, body, NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_clear_object(&current);
	current = venture_database_get(fixture->database, VENTURE_TYPE_DEAL, venture_entity_get_id(VENTURE_ENTITY(deal)), &error);
	g_object_get(current, "stage-id", &stage_id, NULL);
	g_assert_cmpint(stage_id, ==, venture_entity_get_id(stage));

	/* A viewer cannot ask for, accept or dismiss an AI score or send a
	 * reply; an unknown or foreign sign-in state is refused rather than
	 * redirected onward. */
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/lead_score_proposals/1/accept", viewer, "{}", NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/leads/1/ai_score", viewer, "{}", NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/interactions/1/reply", viewer, "{\"body\":\"hi\"}", NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/mail/oauth/callback?state=unknown&code=y", editor, NULL, NULL, NULL), ==, SOUP_STATUS_NOT_FOUND);
	/* A viewer is never sent on to Intuit, and an unknown QuickBooks state
	 * reads nothing: both stop here rather than redirecting onward. */
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/books-import/quickbooks/connect", viewer, NULL, NULL, NULL), !=, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/books-import/quickbooks/callback?state=unknown&code=y&realmId=1", editor, NULL, NULL, NULL), !=, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/books-import/quickbooks/callback?state=unknown&code=y&realmId=1", editor, NULL, NULL, NULL), !=, SOUP_STATUS_OK);
	/* Refusals from inside the two halves themselves: nothing is set up to
	 * connect with, and Intuit came back saying no. */
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/books-import/quickbooks/connect", editor, NULL, NULL, NULL), !=, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/books-import/quickbooks/callback?error=access_denied", editor, NULL, NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
}

/* Lane 6, phone and text: every route refuses the anonymous, a viewer can
 * neither dial nor text, and the webhook answers an unknown address token
 * with not found rather than a sign-in redirect. */
static void
test_auth_telephony_routes(ServerFixture *fixture, gconstpointer unused)
{
	g_autofree gchar *viewer = NULL;
	(void)unused;
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/organizations/1/settings/telephony"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/organizations/1/settings/telephony", NULL, "operation=connect", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/telephony/call", NULL, "contact_id=1", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/telephony/call", NULL, "{\"contact_id\":1}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/contacts/1/texts", NULL, "body=hi", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/contacts/1/texts", NULL, "{\"body\":\"hi\"}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/contacts/1/texts"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/contacts/1/text-consent", NULL, "evidence=yes", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/contacts/1/text-consent", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/telephony/run", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/telephony_account"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/text_message"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/hooks/telephony/not-a-real-token-not-a-real-token-xx", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_NOT_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/hooks/telephony/not-a-real-token-not-a-real-token-xx?message=hi"), ==, SOUP_STATUS_NOT_FOUND);

	server_fixture_create_member(fixture, "phone-viewer", "viewer-long-password", VENTURE_USER_ROLE_VIEWER, NULL);
	viewer = server_fixture_login(fixture, "phone-viewer", "viewer-long-password");
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/telephony/call", viewer, "{\"contact_id\":1}", NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/contacts/1/texts", viewer, "{\"body\":\"hi\"}", NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/contacts/1/text-consent", viewer, "{}", NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/organizations/1/settings/telephony", viewer, NULL, NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);
}

/* Lane 7, one inbox: the conversation pages and API refuse the anonymous,
 * a viewer can read but not assign, set a status or reply, the chat
 * settings are an administrator's, and the public chat answers an unknown
 * token with not found rather than a sign-in redirect. */
static void
test_auth_inbox_routes(ServerFixture *fixture, gconstpointer unused)
{
	g_autofree gchar *viewer = NULL;
	(void)unused;
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/conversations"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/conversations/1"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/contacts/1/conversation"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/conversations/1/assign", NULL, "owner_id=1", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/conversations/1/status", NULL, "status=closed", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/conversations/1/reply", NULL, "body=hi", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/conversations"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/conversations/1"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/contacts/1/conversation"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/conversations/1/assign", NULL, "{\"owner_id\":1}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/conversations/1/status", NULL, "{\"status\":\"closed\"}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/conversations/1/reply", NULL, "{\"body\":\"hi\"}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/organizations/1/settings/webchat"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/inbox_conversation"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/inbox_chat_message"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/webchat/not-a-real-token-not-a-real-token-xxxxxx"), ==, SOUP_STATUS_NOT_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/webchat/c/00000000000000000000000000000000000000000000000000000000000000aa"), ==, SOUP_STATUS_NOT_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/webchat/c/00000000000000000000000000000000000000000000000000000000000000aa", NULL, "message=hi", NULL, NULL), ==, SOUP_STATUS_NOT_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/webchat.js"), ==, SOUP_STATUS_OK);

	server_fixture_create_member(fixture, "inbox-viewer", "viewer-long-password", VENTURE_USER_ROLE_VIEWER, NULL);
	viewer = server_fixture_login(fixture, "inbox-viewer", "viewer-long-password");
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/api/v1/conversations", viewer, NULL, NULL, NULL), ==, SOUP_STATUS_OK);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/conversations/1/assign", viewer, "{\"owner_id\":1}", NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/conversations/1/status", viewer, "{\"status\":\"closed\"}", NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/conversations/1/reply", viewer, "{\"body\":\"hi\"}", NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/organizations/1/settings/webchat", viewer, NULL, NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);
}

/* Lane 8, AI on messages: drafts, approval, follow-ups and the rules page
 * refuse the anonymous; a viewer reads but cannot approve, discard, draft
 * or change rules; the rules page is an administrator's. */
static void
test_auth_ai_messages_routes(ServerFixture *fixture, gconstpointer unused)
{
	g_autofree gchar *viewer = NULL;
	(void)unused;
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/ai-messages/1/approve", NULL, "body=hi", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/ai-messages/1/discard", NULL, "", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/conversations/1/ai-draft", NULL, "", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/contacts/1/ai-follow-up", NULL, "channel=text", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/deals/1/ai-follow-up", NULL, "channel=text", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/organizations/1/settings/ai-messages"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/organizations/1/settings/ai-messages", NULL, "action=off", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/conversations/1/ai-messages"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/conversations/1/ai-draft", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/ai-messages/1/approve", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/ai-messages/1/discard", NULL, "{}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/contacts/1/ai-follow-up", NULL, "{\"channel\":\"text\"}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/deals/1/ai-follow-up", NULL, "{\"channel\":\"text\"}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/ai_message"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/ai_message_rule"), ==, SOUP_STATUS_UNAUTHORIZED);

	server_fixture_create_member(fixture, "aim-viewer", "viewer-long-password", VENTURE_USER_ROLE_VIEWER, NULL);
	viewer = server_fixture_login(fixture, "aim-viewer", "viewer-long-password");
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/ai-messages/1/approve", viewer, "{}", NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/ai-messages/1/discard", viewer, "{}", NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/conversations/1/ai-draft", viewer, "{}", NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/api/v1/contacts/1/ai-follow-up", viewer, "{\"channel\":\"text\"}", NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/organizations/1/settings/ai-messages", viewer, NULL, NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);
}

/* Lane 9, settings: the screen and the API refuse the anonymous; a viewer
 * cannot open the screen or change a setting. */
static void
test_auth_settings_routes(ServerFixture *fixture, gconstpointer unused)
{
	g_autofree gchar *viewer = NULL;
	(void)unused;
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/organizations/1/settings/workflows"), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_request(fixture, "POST", "/organizations/1/settings/workflows", NULL,
		"action=reset&key=telephony.quiet-hours", NULL, NULL), ==, SOUP_STATUS_FOUND);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/workflow-settings"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_get_anonymous(fixture, "/api/v1/workflow-settings/telephony.quiet-hours"), ==, SOUP_STATUS_UNAUTHORIZED);
	g_assert_cmpuint(server_fixture_request(fixture, "PUT", "/api/v1/workflow-settings/telephony.quiet-hours", NULL,
		"{\"value\":\"off\"}", NULL, NULL), ==, SOUP_STATUS_UNAUTHORIZED);

	server_fixture_create_member(fixture, "settings-viewer", "viewer-long-password", VENTURE_USER_ROLE_VIEWER, NULL);
	viewer = server_fixture_login(fixture, "settings-viewer", "viewer-long-password");
	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/organizations/1/settings/workflows", viewer, NULL, NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);
	g_assert_cmpuint(server_fixture_request(fixture, "PUT", "/api/v1/workflow-settings/telephony.quiet-hours", viewer,
		"{\"value\":\"off\"}", NULL, NULL), ==, SOUP_STATUS_FORBIDDEN);
}

/*
 * whoami, forge-repo resolve and one report each build a JsonNode in the
 * call to venture_web_json_response(). That helper only reads the node.
 * ASan with detect_leaks=1 fails this test while those trees are leaked
 * and passes once the caller frees them.
 */
static void
test_auth_json_response_nodes_freed(
	ServerFixture	*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureAccount) category = NULL;
	g_autoptr(VentureBudget) budget = NULL;
	g_autoptr(VentureBudgetLine) line = NULL;
	g_autoptr(VentureMoney) money = NULL;
	g_autofree gchar *editor = NULL;
	g_autofree gchar *whoami = NULL;
	g_autofree gchar *resolved = NULL;
	g_autofree gchar *report = NULL;
	gint64 editor_id = 0;
	gint64 home;
	gint64 forge;
	gint64 repo;

	(void)user_data;

	server_fixture_create_member(fixture, "json-agent", "a-long-password",
		VENTURE_USER_ROLE_EDITOR, &editor_id);
	server_fixture_set_organization_role(fixture, editor_id,
		VENTURE_ORGANIZATION_ROLE_EDITOR);
	editor = server_fixture_login(fixture, "json-agent", "a-long-password");

	g_assert_cmpuint(server_fixture_request(fixture, "GET", "/api/v1/whoami",
		editor, NULL, &whoami, NULL), ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(whoami, "\"actor\""));

	home = venture_context_get_default_organization_id(fixture->context);
	forge = auth_forge_create(fixture, home, "Our forge",
		"https://git.example.test");
	repo = auth_repo_create(fixture, home, forge, "acme/site", NULL);
	g_assert_cmpuint(server_fixture_request(fixture, "GET",
		"/api/v1/forge_repo/resolve?url=https%3A%2F%2Fgit.example.test%2Facme%2Fsite.git",
		editor, NULL, &resolved, NULL), ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(resolved, "\"clone_url\""));
	(void)repo;

	category = venture_account_new();
	budget = venture_budget_new();
	line = venture_budget_line_new();
	money = venture_money_new_for_currency(10000, "USD");
	g_object_set(category, "organization-id", home, "code", "JSON-FOOD",
		"name", "Food", "kind", VENTURE_ACCOUNT_KIND_EXPENSE, NULL);
	g_assert_true(venture_database_save(fixture->database,
		VENTURE_ENTITY(category), NULL, NULL));
	g_object_set(budget, "organization-id", home, "name", "Monthly",
		"period", "2027-01", "currency", "USD", "status", "active", NULL);
	g_assert_true(venture_database_save(fixture->database,
		VENTURE_ENTITY(budget), NULL, NULL));
	g_object_set(line, "organization-id", home, "budget-id",
		venture_entity_get_id(VENTURE_ENTITY(budget)), "account-id",
		venture_entity_get_id(VENTURE_ENTITY(category)), "period", "2027-01",
		"amount", money, "envelope", TRUE, "rollover", TRUE, NULL);
	g_assert_true(venture_database_save(fixture->database,
		VENTURE_ENTITY(line), NULL, NULL));
	g_assert_cmpuint(server_fixture_request(fixture, "GET",
		"/api/v1/budget_reports?kind=envelopes&period=2027-01",
		editor, NULL, &report, NULL), ==, SOUP_STATUS_OK);
	/* The envelope row is not required. The route still builds the
	 * report tree (title, columns, an empty rows array) and that is
	 * the allocation this test is here to free. */
	g_assert_nonnull(strstr(report, "Monthly envelopes"));
	g_assert_nonnull(strstr(report, "\"rows\""));
}

int
main(
	int	  argc,
	char	**argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add("/auth/printer-roles", ServerFixture, NULL, server_fixture_set_up, test_auth_printer_roles, server_fixture_tear_down);
	g_test_add("/auth/commerce-settings", ServerFixture, NULL, server_fixture_set_up, test_auth_commerce_settings, server_fixture_tear_down);
	g_test_add("/auth/commerce-import-cross-organization", ServerFixture, NULL, server_fixture_set_up, test_auth_commerce_import_cross_organization, server_fixture_tear_down);
	g_test_add("/auth/ai-settings", ServerFixture, NULL, server_fixture_set_up, test_auth_ai_settings, server_fixture_tear_down);
	g_test_add("/auth/equity-input", ServerFixture, NULL, server_fixture_set_up, test_auth_equity_input, server_fixture_tear_down);

#define ADD(path, func) \
	g_test_add(path, Fixture, NULL, fixture_set_up, func, fixture_tear_down)

	ADD("/auth/creates-owner-on-first-run",
	    test_auth_creates_owner_on_first_run);
	ADD("/auth/does-not-recreate-owner", test_auth_does_not_recreate_owner);

	ADD("/auth/login-succeeds", test_auth_login_succeeds);
	ADD("/auth/login-failures-are-indistinguishable",
	    test_auth_login_failures_are_indistinguishable);
	ADD("/auth/login-rejects-empty", test_auth_login_rejects_empty);
	ADD("/auth/login-rate-limits-an-address",
	    test_auth_login_rate_limits_an_address);

	ADD("/auth/role-ordering", test_auth_role_ordering);
	ADD("/auth/unauthenticated-is-refused", test_auth_unauthenticated_is_refused);
	ADD("/auth/actor-distinguishes-token-traffic",
	    test_auth_actor_distinguishes_token_traffic);

	ADD("/auth/token-stores-only-a-hash", test_auth_token_stores_only_a_hash);

	ADD("/auth/disabled-grants-owner", test_auth_disabled_grants_owner);

	ADD("/auth/password-known-answers", test_auth_password_known_answers);
	ADD("/auth/password-hashes-are-salted", test_auth_password_hashes_are_salted);
	ADD("/auth/password-iterations-are-floored",
	    test_auth_password_iterations_are_floored);
	ADD("/auth/password-verify-rejects-malformed",
	    test_auth_password_verify_rejects_malformed);
	ADD("/auth/constant-time-compare", test_auth_constant_time_compare);

	ADD("/auth/logout-invalidates-existing-sessions",
	    test_auth_logout_invalidates_existing_sessions);
	ADD("/auth/signing-back-in-immediately-works",
	    test_auth_signing_back_in_immediately_works);
	ADD("/auth/password-policy-enforces-length",
	    test_auth_password_policy_enforces_length);
	ADD("/auth/password-policy-counts-characters-not-bytes",
	    test_auth_password_policy_counts_characters_not_bytes);
	ADD("/auth/password-change-replaces-the-old-one",
	    test_auth_password_change_replaces_the_old_one);

	g_test_add("/auth/pages-refuse-anonymous-requests", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_pages_refuse_anonymous_requests,
	           server_fixture_tear_down);

	g_test_add("/auth/tokens-page-limits-member", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_tokens_page_limits_member,
	           server_fixture_tear_down);
	g_test_add("/auth/tokens-mint-form-not-inline", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_tokens_mint_form_not_inline,
	           server_fixture_tear_down);
	g_test_add("/auth/owner-mints-own-token", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_owner_mints_own_token,
	           server_fixture_tear_down);
	g_test_add("/auth/whoami", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_whoami,
	           server_fixture_tear_down);
	g_test_add("/auth/whoami-midnight-instant-roundtrip", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_whoami_midnight_instant_roundtrip,
	           server_fixture_tear_down);
	g_test_add("/auth/idempotency-key", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_idempotency_key,
	           server_fixture_tear_down);
	g_test_add("/auth/external-run-idempotency-key", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_external_run_idempotency_key,
	           server_fixture_tear_down);
	g_test_add("/auth/external-run-idempotency-race", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_external_run_idempotency_race,
	           server_fixture_tear_down);
	g_test_add("/auth/admin-mints-token-for-user", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_admin_mints_token_for_user,
	           server_fixture_tear_down);
	g_test_add("/auth/mint-for-user-refusals", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_mint_for_user_refusals,
	           server_fixture_tear_down);
	g_test_add("/auth/admin-mints-for-user-in-browser", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_admin_mints_for_user_in_browser,
	           server_fixture_tear_down);
	g_test_add("/auth/tokens-refuse-anonymous", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_tokens_refuse_anonymous,
	           server_fixture_tear_down);
	g_test_add("/auth/token-minted-in-browser-authenticates", ServerFixture,
	           NULL, server_fixture_set_up,
	           test_auth_token_minted_in_browser_authenticates,
	           server_fixture_tear_down);
	g_test_add("/auth/token-reveal-is-one-shot", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_token_reveal_is_one_shot,
	           server_fixture_tear_down);
	g_test_add("/auth/token-revoke-stops-it-working", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_token_revoke_stops_it_working,
	           server_fixture_tear_down);
	g_test_add("/auth/token-last-use-is-bounded", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_token_last_use_is_bounded,
	           server_fixture_tear_down);
	g_test_add("/auth/token-use-audit/entry-holds-only-the-time", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_token_use_audit_entry_holds_only_the_time,
	           server_fixture_tear_down);
	g_test_add("/auth/token-use-audit/same-minute-adds-none", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_token_use_audit_same_minute_adds_none,
	           server_fixture_tear_down);
	g_test_add("/auth/token-use-audit/hour-adds-fewer-than-minutes", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_token_use_audit_hour_adds_fewer_than_minutes,
	           server_fixture_tear_down);
	g_test_add("/auth/token-repeat-checks-live-state", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_token_repeated_checks_live_state,
	           server_fixture_tear_down);
	g_test_add("/auth/token-expiry-is-recorded", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_token_expiry_is_recorded,
	           server_fixture_tear_down);
	g_test_add("/auth/token-never-expires-by-default", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_token_never_expires_by_default,
	           server_fixture_tear_down);
	g_test_add("/auth/kb-import-rejects-urlencoded", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_kb_import_rejects_urlencoded,
	           server_fixture_tear_down);
	g_test_add("/auth/autojournal-refuses-anonymous", ServerFixture, NULL,
		server_fixture_set_up, test_auth_autojournal_refuses_anonymous, server_fixture_tear_down);
	g_test_add("/auth/kb-writes-refuse-anonymous", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_kb_writes_refuse_anonymous,
	           server_fixture_tear_down);
	g_test_add("/auth/kb-writes-need-the-editor-role", ServerFixture, NULL,
	           server_fixture_set_up,
	           test_auth_kb_writes_need_the_editor_role,
	           server_fixture_tear_down);
	g_test_add("/auth/sidebar-restores-its-scroll", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_sidebar_restores_its_scroll,
	           server_fixture_tear_down);
	g_test_add("/auth/look-switch-is-a-cookie", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_look_switch_is_a_cookie,
	           server_fixture_tear_down);
	g_test_add("/auth/sidebar-marks-the-active-entry", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_sidebar_marks_the_active_entry,
	           server_fixture_tear_down);
	g_test_add("/auth/public-errors-have-no-chrome", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_public_errors_have_no_chrome,
	           server_fixture_tear_down);
	g_test_add("/auth/redirect-notices-render", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_redirect_notices_render,
	           server_fixture_tear_down);
	g_test_add("/auth/browser-token-stores-only-a-hash", ServerFixture, NULL,
	           server_fixture_set_up,
	           test_auth_browser_token_stores_only_a_hash,
	           server_fixture_tear_down);

	g_test_add("/auth/currency-writes-are-admin-only", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_currency_writes_are_admin_only,
	           server_fixture_tear_down);
	g_test_add("/auth/forge-visible-to-members", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_forge_visible_to_members,
	           server_fixture_tear_down);
	g_test_add("/auth/create-keeps-uuid", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_create_keeps_uuid,
	           server_fixture_tear_down);
	g_test_add("/auth/clawtilla-contract", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_clawtilla_contract,
	           server_fixture_tear_down);
	g_test_add("/auth/external-runs-routes", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_external_runs_routes,
	           server_fixture_tear_down);
	g_test_add("/auth/forge-repo-resolve", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_forge_repo_resolve,
	           server_fixture_tear_down);
	g_test_add("/auth/json-response-nodes-freed", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_json_response_nodes_freed,
	           server_fixture_tear_down);
	g_test_add("/auth/forge-records-are-owner-only", ServerFixture, NULL,

	           server_fixture_set_up, test_auth_forge_records_are_owner_only,

	           server_fixture_tear_down);
	g_test_add("/auth/mail-account-delegation", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_mail_account_delegation,
	           server_fixture_tear_down);
	g_test_add("/auth/ticket-board-filters-compose", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_ticket_board_filters_compose,
	           server_fixture_tear_down);
	g_test_add("/auth/ticket-board-repo-chips", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_ticket_board_repo_chips,
	           server_fixture_tear_down);
	g_test_add("/auth/staged-write-changes-nothing", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_staged_write_changes_nothing,
	           server_fixture_tear_down);
	g_test_add("/auth/staged-write-can-be-rejected", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_staged_write_can_be_rejected,
	           server_fixture_tear_down);
	g_test_add("/auth/staging-needs-the-editor-role", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_staging_needs_the_editor_role,
	           server_fixture_tear_down);
	g_test_add("/auth/unknown-stage-value-is-refused", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_unknown_stage_value_is_refused,
	           server_fixture_tear_down);
	g_test_add("/auth/staged-delete-leaves-the-record", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_staged_delete_leaves_the_record,
	           server_fixture_tear_down);
	g_test_add("/auth/approving-respects-the-records-own-role", ServerFixture,
	           NULL, server_fixture_set_up,
	           test_auth_approving_respects_the_records_own_role,
	           server_fixture_tear_down);
	g_test_add("/auth/api-refuses-anonymous-requests", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_api_refuses_anonymous_requests,
	           server_fixture_tear_down);
	g_test_add("/auth/late-fee-routes-are-guarded", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_late_fee_routes_are_guarded,
	           server_fixture_tear_down);
	g_test_add("/auth/health-stays-public", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_health_stays_public,
	           server_fixture_tear_down);
	g_test_add("/auth/chat-threads-are-scoped-per-user", ServerFixture, NULL,
	           server_fixture_set_up,
	           test_auth_chat_threads_are_scoped_per_user,
	           server_fixture_tear_down);
	g_test_add("/auth/chat-rename-and-export", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_chat_rename_and_export,
	           server_fixture_tear_down);
	g_test_add("/auth/models-are-scoped-to-the-provider", ServerFixture, NULL,
	           server_fixture_set_up,
	           test_auth_models_are_scoped_to_the_provider,
	           server_fixture_tear_down);
	g_test_add("/auth/chat-stream-token-is-one-shot", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_chat_stream_token_is_one_shot,
	           server_fixture_tear_down);
	g_test_add("/auth/chat-complete-is-the-harness", ServerFixture,
	           NULL, server_fixture_set_up,
	           test_auth_chat_complete_is_the_harness,
	           server_fixture_tear_down);
	g_test_add("/auth/chat-reply-rendering", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_chat_reply_rendering,
	           server_fixture_tear_down);
	g_test_add("/auth/audit-log-refuses-writes", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_audit_log_refuses_writes,
	           server_fixture_tear_down);
	g_test_add("/auth/chat-upload-round-trip", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_chat_upload_round_trip,
	           server_fixture_tear_down);
	g_test_add("/auth/invoice-paid-creates-the-sale", ServerFixture, NULL,
	           server_fixture_set_up,
	           test_auth_invoice_paid_creates_the_sale,
	           server_fixture_tear_down);
	g_test_add("/auth/csv-selected-business", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_csv_selected_business, server_fixture_tear_down);
	g_test_add("/auth/csv-import-is-all-or-nothing", ServerFixture, NULL,
	           server_fixture_set_up,
	           test_auth_csv_import_is_all_or_nothing,
	           server_fixture_tear_down);
	g_test_add("/auth/screenshot-upload-is-an-image", ServerFixture, NULL,
	           server_fixture_set_up,
	           test_auth_screenshot_upload_is_an_image,
	           server_fixture_tear_down);

#undef ADD

	g_test_add("/auth/federation-owner-boundary", ServerFixture, NULL, server_fixture_set_up, test_federation_owner_boundary, server_fixture_tear_down);
	g_test_add("/orgaccess/surface/crm-attachment", ServerFixture, "crm-attachment", server_fixture_set_up, test_orgaccess_surface, server_fixture_tear_down);
	g_test_add("/orgaccess/surface/read", ServerFixture, "read", server_fixture_set_up, test_orgaccess_surface, server_fixture_tear_down);
	g_test_add("/orgaccess/surface/list", ServerFixture, "list", server_fixture_set_up, test_orgaccess_surface, server_fixture_tear_down);
	g_test_add("/orgaccess/surface/search", ServerFixture, "search", server_fixture_set_up, test_orgaccess_surface, server_fixture_tear_down);
	g_test_add("/orgaccess/surface/export", ServerFixture, "export", server_fixture_set_up, test_orgaccess_surface, server_fixture_tear_down);
	g_test_add("/orgaccess/surface/account", ServerFixture, "account", server_fixture_set_up, test_orgaccess_surface, server_fixture_tear_down);
	g_test_add("/orgaccess/wrong-role", ServerFixture, NULL, server_fixture_set_up, test_orgaccess_wrong_role, server_fixture_tear_down);
	g_test_add("/orgaccess/surface/report", ServerFixture, "report", server_fixture_set_up, test_orgaccess_surface, server_fixture_tear_down);
	g_test_add("/orgaccess/surface/widget", ServerFixture, NULL, server_fixture_set_up, test_orgaccess_widget, server_fixture_tear_down);
	g_test_add("/orgaccess/report-organization", ServerFixture, NULL, server_fixture_set_up, test_orgaccess_report_organization, server_fixture_tear_down);
	g_test_add("/orgaccess/journal-proposal", ServerFixture, NULL, server_fixture_set_up, test_orgaccess_journal_proposal, server_fixture_tear_down);
	g_test_add("/orgaccess/surface/queue", ServerFixture, "queue", server_fixture_set_up, test_orgaccess_surface, server_fixture_tear_down);
	g_test_add("/orgaccess/export-signal", ServerFixture, NULL, server_fixture_set_up, test_orgaccess_export_signal, server_fixture_tear_down);
	g_test_add("/orgaccess/account-only", ServerFixture, NULL, server_fixture_set_up, test_orgaccess_account_only, server_fixture_tear_down);
	g_test_add("/orgaccess/viewer-proposal", ServerFixture, NULL, server_fixture_set_up, test_orgaccess_viewer_proposal, server_fixture_tear_down);
	g_test_add("/orgaccess/token-revocation", ServerFixture, NULL, server_fixture_set_up, test_orgaccess_token_revocation, server_fixture_tear_down);
	g_test_add("/orgaccess/widget-type-role", ServerFixture, "user", server_fixture_set_up, test_orgaccess_widget, server_fixture_tear_down);
	g_test_add("/orgaccess/journal-changed", ServerFixture, "changed", server_fixture_set_up, test_orgaccess_journal_proposal, server_fixture_tear_down);
	g_test_add("/orgaccess/journal-refreshed", ServerFixture, "refresh", server_fixture_set_up, test_orgaccess_journal_proposal, server_fixture_tear_down);
	g_test_add("/orgaccess/journal-ai", ServerFixture, "ai", server_fixture_set_up, test_orgaccess_journal_proposal, server_fixture_tear_down);
	g_test_add("/orgaccess/journal-cli", ServerFixture, "cli", server_fixture_set_up, test_orgaccess_journal_proposal, server_fixture_tear_down);
	g_test_add("/orgaccess/proposal-veto", ServerFixture, "veto", server_fixture_set_up, test_orgaccess_viewer_proposal, server_fixture_tear_down);
	g_test_add("/orgaccess/journal-action", ServerFixture, "action", server_fixture_set_up, test_orgaccess_journal_proposal, server_fixture_tear_down);
	g_test_add("/orgaccess/action-create", ServerFixture, NULL, server_fixture_set_up, test_orgaccess_create_action, server_fixture_tear_down);
	g_test_add("/orgaccess/action-create-veto", ServerFixture, "veto", server_fixture_set_up, test_orgaccess_create_action, server_fixture_tear_down);
	g_test_add("/orgaccess/action-create-foreign", ServerFixture, "foreign", server_fixture_set_up, test_orgaccess_create_action, server_fixture_tear_down);
	g_test_add("/orgaccess/action-create-revoked", ServerFixture, "revoked", server_fixture_set_up, test_orgaccess_create_action, server_fixture_tear_down);
	g_test_add("/orgaccess/journal-action-veto", ServerFixture, "action-veto", server_fixture_set_up, test_orgaccess_journal_proposal, server_fixture_tear_down);
	g_test_add("/orgaccess/journal-header-changed", ServerFixture, "header-changed", server_fixture_set_up, test_orgaccess_journal_proposal, server_fixture_tear_down);
	g_test_add("/orgaccess/public-capabilities-session", ServerFixture, NULL, server_fixture_set_up, test_orgaccess_public_capabilities, server_fixture_tear_down);
	g_test_add("/auth/forms-public-door", ServerFixture, NULL, server_fixture_set_up, test_forms_public_door, server_fixture_tear_down);
	g_test_add("/auth/health-sweep-is-judged-in-its-organization", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_health_sweep_is_judged_in_its_organization,
	           server_fixture_tear_down);
	g_test_add("/auth/calendar-account-delegation", ServerFixture, NULL,
	           server_fixture_set_up, test_auth_calendar_account_delegation,
	           server_fixture_tear_down);
	g_test_add("/auth/household-view-scope", ServerFixture, NULL, server_fixture_set_up, test_auth_household_view_scope, server_fixture_tear_down);
	g_test_add("/auth/household-member-forms", ServerFixture, NULL, server_fixture_set_up, test_auth_household_member_forms, server_fixture_tear_down);
	g_test_add("/auth/household-navigation", ServerFixture, NULL, server_fixture_set_up, test_auth_household_navigation, server_fixture_tear_down);
	g_test_add("/auth/sidebar-asks-the-five-questions", ServerFixture, NULL, server_fixture_set_up, test_auth_sidebar_asks_the_five_questions, server_fixture_tear_down);
	g_test_add("/auth/web-extension-routes", ServerFixture, auth_extension_marker, server_fixture_set_up, test_auth_web_extension_routes, server_fixture_tear_down);
	g_test_add("/auth/mail-settings-administration", ServerFixture, NULL, server_fixture_set_up, test_auth_mail_settings_administration, server_fixture_tear_down);
	g_test_add("/auth/connector-settings", ServerFixture, NULL, server_fixture_set_up, test_auth_connector_settings, server_fixture_tear_down);
	g_test_add("/auth/booking-reply-connector", ServerFixture, NULL, server_fixture_set_up, test_auth_booking_reply_connector, server_fixture_tear_down);
	g_test_add("/auth/bankfeed-settings", ServerFixture, NULL, server_fixture_set_up, test_auth_bankfeed_settings, server_fixture_tear_down);
#ifdef VENTURE_HAVE_SQLITE
	g_test_add("/auth/feeds", ServerFixture, NULL, server_fixture_set_up, test_auth_feeds, server_fixture_tear_down);
	g_test_add("/auth/trading-organization", ServerFixture, NULL, server_fixture_set_up,
	           test_auth_trading_organization, server_fixture_tear_down);
	g_test_add("/auth/feeds-push", ServerFixture, NULL, server_fixture_set_up,
	           test_auth_feeds_push, server_fixture_tear_down);
#endif
	g_test_add("/auth/marketdata", ServerFixture, NULL, server_fixture_set_up, test_auth_marketdata, server_fixture_tear_down);
	g_test_add("/auth/settings-organization-editor", ServerFixture, NULL, server_fixture_set_up, test_auth_settings_organization_editor, server_fixture_tear_down);
	g_test_add("/auth/list-leaves-prototype-untouched", ServerFixture, NULL, server_fixture_set_up, test_orgaccess_list_leaves_prototype_untouched, server_fixture_tear_down);
	g_test_add("/auth/forms-upload-authority", ServerFixture, GINT_TO_POINTER(1), server_fixture_set_up, test_forms_upload_authority, server_fixture_tear_down);
	g_test_add("/auth/forms-upload-viewer", ServerFixture, NULL, server_fixture_set_up, test_forms_upload_authority, server_fixture_tear_down);
	g_test_add("/auth/forms-resume-session-authority", ServerFixture, NULL, server_fixture_set_up, test_forms_resume_session_authority, server_fixture_tear_down);
	g_test_add("/auth/sales-routes", ServerFixture, NULL, server_fixture_set_up, test_auth_sales_routes, server_fixture_tear_down);
	g_test_add("/auth/telephony-routes", ServerFixture, NULL, server_fixture_set_up, test_auth_telephony_routes, server_fixture_tear_down);
	g_test_add("/auth/inbox-routes", ServerFixture, NULL, server_fixture_set_up, test_auth_inbox_routes, server_fixture_tear_down);
	g_test_add("/auth/ai-messages-routes", ServerFixture, NULL, server_fixture_set_up, test_auth_ai_messages_routes, server_fixture_tear_down);
	g_test_add("/auth/password-change-ends-other-sessions", ServerFixture, NULL, server_fixture_set_up, test_auth_password_change_ends_other_sessions, server_fixture_tear_down);
	g_test_add("/auth/related-skips-sensitive-references", ServerFixture, NULL, server_fixture_set_up, test_auth_related_skips_sensitive_references, server_fixture_tear_down);
	g_test_add("/auth/bulk-refuses-unwritable-types", ServerFixture, NULL, server_fixture_set_up, test_auth_bulk_refuses_unwritable_types, server_fixture_tear_down);
	g_test_add("/auth/settings-routes", ServerFixture, NULL, server_fixture_set_up, test_auth_settings_routes, server_fixture_tear_down);
	return g_test_run();
}
