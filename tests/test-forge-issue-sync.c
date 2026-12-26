/*
 * test-forge-issue-sync.c - A ticket's state, sent to its forge issue
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * VENTURE #271. A linked ticket done, cancelled or reopened in VENTURE
 * comments on its Forgejo issue and closes or reopens it. Each case runs
 * the real web server and a mock Forgejo on a thread of its own, which
 * records every request and can be told to answer badly or to stall.
 *
 *   done-comments-once-and-closes  acceptance 1, and 4 (a retried job)
 *   reopen-reopens                 acceptance 2
 *   cancel-wording-and-leave-open  acceptance 3
 *   retry-does-not-double-comment  acceptance 4, the failure on the ticket
 *   own-webhook-leaves-ticket      acceptance 5, both loop guards
 *   off-makes-no-calls             acceptance 6
 *   stalled-forge-keeps-loop-free  acceptance 7
 *   shutdown-mid-call-is-bounded   shutdown with a call in flight
 *
 * VENTURE #371, the ticket page's forge buttons, on the same worker:
 *
 *   file-upstream-off-request      a 5 s stall: the press answers at once,
 *                                  the loop runs, one issue, shown after
 *   branch-off-request             the same for "Create the branch"
 *   file-upstream-error-shown      a refused filing shown on the ticket
 *
 * VENTURE #372:
 *
 *   stop-before-fiber-is-recovered a stop between the save and its fiber
 *                                  loses nothing; agreeing calls nothing
 */

#include <venture.h>
#include "venture-test-forge.h"
#include "venture-test-util.h"
#include "venture-test-ready-database.h"
#include "forge/venture-forge-issue-sync-private.h"

#include <glib.h>
#include <libsoup/soup.h>
#include <string.h>

#define SYNC_SECRET "issue-sync-hook-secret"

/* ── The mock Forgejo ────────────────────────────────────────────────── */

/*
 * The forge client is synchronous and runs on VENTURE's worker thread, so
 * the mock answers from a thread and context of its own.
 */
typedef struct
{
	GThread		*thread;
	GMainContext	*context;
	GMainLoop	*loop;
	SoupServer	*server;
	guint16		 port;
	GAsyncQueue	*ready;

	GMutex		 lock;
	GPtrArray	*requests;	/* "METHOD PATH" */
	GPtrArray	*bodies;	/* the request bodies, in step */
	guint		 comment_status;
	guint		 patch_status;
	guint		 create_status;	/* POST .../issues (VENTURE #371) */
	guint		 branch_status;	/* GET .../branches/NAME: 404 is absent */
	guint		 stall_ms;	/* every request waits this long */
	guint		 started;	/* requests that have arrived */
} MockForge;

static void
mock_handler(
	SoupServer		*server,
	SoupServerMessage	*message,
	const char		*path,
	GHashTable		*query,
	gpointer		 user_data
){
	MockForge *forge = user_data;
	SoupMessageBody *body = soup_server_message_get_request_body(message);
	g_autoptr(GBytes) bytes = soup_message_body_flatten(body);
	const gchar *method = soup_server_message_get_method(message);
	gboolean comment = g_str_has_suffix(path, "/comments");
	gboolean post = 0 == g_strcmp0(method, "POST");
	gboolean create = post && g_str_has_suffix(path, "/issues");
	gboolean branch_get = !post && NULL != strstr(path, "/branches/");
	gboolean branch_post = post && g_str_has_suffix(path, "/branches");
	guint status;
	guint stall;
	const gchar *reply;

	(void)server;
	(void)query;

	g_mutex_lock(&forge->lock);
	g_ptr_array_add(forge->requests, g_strdup_printf("%s %s", method, path));
	g_ptr_array_add(forge->bodies, g_strndup(g_bytes_get_data(bytes, NULL),
	                                         g_bytes_get_size(bytes)));
	forge->started++;
	status = comment ? forge->comment_status : forge->patch_status;
	if (create)
		status = forge->create_status;
	else if (branch_get)
		status = forge->branch_status;
	else if (branch_post)
		status = SOUP_STATUS_CREATED;
	stall = forge->stall_ms;
	g_mutex_unlock(&forge->lock);

	/* A forge that is slow, on the forge's own thread. */
	if (stall > 0)
		g_usleep((gulong)stall * 1000);

	if (create)
		reply = "{\"number\":43,\"html_url\":"
		        "\"https://git.example.com/zach/venture/issues/43\"}";
	else if (branch_get || branch_post)
		reply = (SOUP_STATUS_NOT_FOUND == status)
			? "{\"message\":\"not found\"}" : "{\"name\":\"b\"}";
	else
		reply = comment ? "{\"id\":7,\"body\":\"ok\"}"
		                : "{\"number\":42,\"state\":\"closed\"}";
	soup_server_message_set_status(message, status, NULL);
	soup_server_message_set_response(message, "application/json",
	                                 SOUP_MEMORY_COPY, reply, strlen(reply));
}

static gpointer
mock_thread(gpointer user_data)
{
	MockForge *forge = user_data;
	g_autoptr(GError) error = NULL;
	GSList *uris;

	g_main_context_push_thread_default(forge->context);
	forge->server = soup_server_new(NULL, NULL);
	soup_server_add_handler(forge->server, NULL, mock_handler, forge, NULL);
	g_assert_true(soup_server_listen_local(forge->server, 0,
	                                       SOUP_SERVER_LISTEN_IPV4_ONLY,
	                                       &error));
	g_assert_no_error(error);
	uris = soup_server_get_uris(forge->server);
	forge->port = (guint16)g_uri_get_port(uris->data);
	g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);
	g_async_queue_push(forge->ready, GINT_TO_POINTER(1));

	g_main_loop_run(forge->loop);

	soup_server_disconnect(forge->server);
	g_clear_object(&forge->server);
	g_main_context_pop_thread_default(forge->context);
	return NULL;
}

static MockForge *
mock_start(void)
{
	MockForge *forge = g_new0(MockForge, 1);

	g_mutex_init(&forge->lock);
	forge->context = g_main_context_new();
	forge->loop = g_main_loop_new(forge->context, FALSE);
	forge->ready = g_async_queue_new();
	forge->requests = g_ptr_array_new_with_free_func(g_free);
	forge->bodies = g_ptr_array_new_with_free_func(g_free);
	forge->comment_status = SOUP_STATUS_CREATED;
	forge->patch_status = SOUP_STATUS_CREATED;
	forge->create_status = SOUP_STATUS_CREATED;
	forge->branch_status = SOUP_STATUS_NOT_FOUND;
	forge->thread = g_thread_new("mock-forgejo", mock_thread, forge);
	g_assert_nonnull(g_async_queue_timeout_pop(forge->ready,
	                                           10 * G_USEC_PER_SEC));
	return forge;
}

static void
mock_stop(MockForge *forge)
{
	g_main_loop_quit(forge->loop);
	g_thread_join(forge->thread);
	g_main_loop_unref(forge->loop);
	g_main_context_unref(forge->context);
	g_async_queue_unref(forge->ready);
	g_ptr_array_unref(forge->requests);
	g_ptr_array_unref(forge->bodies);
	g_mutex_clear(&forge->lock);
	g_free(forge);
}

/* How many requests were "METHOD PATH-suffix". */
static guint
mock_count(
	MockForge	*forge,
	const gchar	*method,
	const gchar	*suffix
){
	guint n = 0;
	guint i;

	g_mutex_lock(&forge->lock);
	for (i = 0; i < forge->requests->len; i++)
	{
		const gchar *line = g_ptr_array_index(forge->requests, i);

		if (g_str_has_prefix(line, method) && g_str_has_suffix(line, suffix))
			n++;
	}
	g_mutex_unlock(&forge->lock);
	return n;
}

/* The body of the @nth request ending in @suffix, or NULL. */
static gchar *
mock_body(
	MockForge	*forge,
	const gchar	*suffix,
	guint		 nth
){
	gchar *out = NULL;
	guint i;

	g_mutex_lock(&forge->lock);
	for (i = 0; i < forge->requests->len && NULL == out; i++)
		if (g_str_has_suffix(g_ptr_array_index(forge->requests, i), suffix) &&
		    0 == nth--)
			out = g_strdup(g_ptr_array_index(forge->bodies, i));
	g_mutex_unlock(&forge->lock);
	return out;
}

static guint
mock_total(MockForge *forge)
{
	guint n;

	g_mutex_lock(&forge->lock);
	n = forge->requests->len;
	g_mutex_unlock(&forge->lock);
	return n;
}

static void
mock_set(
	MockForge	*forge,
	guint		 comment_status,
	guint		 patch_status,
	guint		 stall_ms
){
	g_mutex_lock(&forge->lock);
	forge->comment_status = comment_status;
	forge->patch_status = patch_status;
	forge->stall_ms = stall_ms;
	g_mutex_unlock(&forge->lock);
}

static void
mock_set_create(
	MockForge	*forge,
	guint		 create_status
){
	g_mutex_lock(&forge->lock);
	forge->create_status = create_status;
	g_mutex_unlock(&forge->lock);
}

/* ── The VENTURE side ────────────────────────────────────────────────── */

typedef struct
{
	VentureConfig		*config;
	VentureDatabase		*database;
	VentureContext		*context;
	VentureWebServer	*server;
	SoupSession		*session;
	MockForge		*forge;
	gchar			*state_dir;
	gchar			*uri;
	gchar			*cookie;
	guint16			 port;
	gint64			 org;
	gint64			 forge_id;
	gint64			 repo_id;
	gint64			 ticket_id;
	gint64			 link_id;
} Fixture;

typedef struct
{
	gboolean	 done;
	GBytes		*body;
	GError		*error;
} RequestResult;

static void
request_done(
	GObject		*source,
	GAsyncResult	*result,
	gpointer	 user_data
){
	RequestResult *outcome = user_data;

	outcome->body = soup_session_send_and_read_finish(SOUP_SESSION(source),
	                                                  result, &outcome->error);
	outcome->done = TRUE;
}

/* One request to VENTURE; @headers is name, value, ..., NULL. */
static guint
request(
	Fixture			 *fixture,
	const gchar		 *method,
	const gchar		 *path,
	const gchar		 *content_type,
	const gchar		 *body,
	const gchar *const	 *headers,
	gchar			**out_body,
	gchar			**out_cookie
){
	g_autoptr(SoupMessage) message = NULL;
	g_autofree gchar *url = NULL;
	RequestResult outcome = { FALSE, NULL, NULL };
	gsize h;

	url = g_strdup_printf("http://127.0.0.1:%u%s", fixture->port, path);
	message = soup_message_new(method, url);
	soup_message_set_flags(message, SOUP_MESSAGE_NO_REDIRECT);
	if (NULL != fixture->cookie)
		soup_message_headers_append(soup_message_get_request_headers(message),
		                            "Cookie", fixture->cookie);
	for (h = 0; NULL != headers && NULL != headers[h]; h += 2)
		soup_message_headers_replace(soup_message_get_request_headers(message),
		                             headers[h], headers[h + 1]);
	if (NULL != body)
	{
		g_autoptr(GBytes) bytes = g_bytes_new(body, strlen(body));

		soup_message_set_request_body_from_bytes(message, content_type, bytes);
	}

	soup_session_send_and_read_async(fixture->session, message,
	                                 G_PRIORITY_DEFAULT, NULL, request_done,
	                                 &outcome);
	while (!outcome.done)
		g_main_context_iteration(NULL, TRUE);

	if (NULL != outcome.error)
		g_error("%s %s: %s", method, path, outcome.error->message);
	if (NULL != out_body)
		*out_body = g_strndup(g_bytes_get_data(outcome.body, NULL),
		                      g_bytes_get_size(outcome.body));
	if (NULL != out_cookie)
		*out_cookie = g_strdup(soup_message_headers_get_one(
			soup_message_get_response_headers(message), "Set-Cookie"));
	g_clear_pointer(&outcome.body, g_bytes_unref);
	g_clear_error(&outcome.error);
	return soup_message_get_status(message);
}

/* Changes the ticket's status the way a client does: over the API. */
static guint
set_status(
	Fixture		*fixture,
	gint64		 ticket_id,
	const gchar	*status
){
	g_autofree gchar *path = g_strdup_printf("/api/v1/ticket/%" G_GINT64_FORMAT,
	                                         ticket_id);
	g_autofree gchar *body = g_strdup_printf("{\"status\":\"%s\"}", status);

	return request(fixture, "PATCH", path, "application/json", body, NULL,
	               NULL, NULL);
}

/* A signed issue webhook, as Forgejo sends it. */
static guint
deliver_issue_event(
	Fixture		*fixture,
	const gchar	*delivery,
	const gchar	*action,
	const gchar	*state,
	const gchar	*sender
){
	g_autofree gchar *payload = NULL;
	g_autofree gchar *signature = NULL;
	g_autofree gchar *path = NULL;
	const gchar *headers[7];

	payload = g_strdup_printf(
		"{\"action\":\"%s\",\"repository\":{\"full_name\":\"zach/venture\"},"
		"\"sender\":{\"login\":\"%s\"},\"issue\":{\"number\":42,"
		"\"title\":\"It crashes\",\"body\":\"every time\",\"state\":\"%s\","
		"\"html_url\":\"https://git.example.com/zach/venture/issues/42\","
		"\"labels\":[]}}", action, sender, state);
	signature = g_compute_hmac_for_data(G_CHECKSUM_SHA256,
		(const guchar *)SYNC_SECRET, strlen(SYNC_SECRET),
		(const guchar *)payload, strlen(payload));
	path = g_strdup_printf("/hooks/forge/%" G_GINT64_FORMAT, fixture->forge_id);
	headers[0] = "X-Forgejo-Event";
	headers[1] = "issues";
	headers[2] = "X-Forgejo-Signature";
	headers[3] = signature;
	headers[4] = "X-Forgejo-Delivery";
	headers[5] = delivery;
	headers[6] = NULL;
	return request(fixture, "POST", path, "application/json", payload, headers,
	               NULL, NULL);
}

static VentureEntity *
load(
	Fixture	*fixture,
	GType	 type,
	gint64	 id
){
	VentureEntity *record = venture_database_get(fixture->database, type, id,
	                                             NULL);

	g_assert_nonnull(record);
	return record;
}

static VentureTicketStatus
ticket_status(Fixture *fixture)
{
	g_autoptr(VentureEntity) ticket = load(fixture, VENTURE_TYPE_TICKET,
	                                       fixture->ticket_id);
	VentureTicketStatus status;

	g_object_get(ticket, "status", &status, NULL);
	return status;
}

/* One field of the link, as text. */
static gchar *
link_string(
	Fixture		*fixture,
	gint64		 link_id,
	const gchar	*field
){
	g_autoptr(VentureEntity) link = load(fixture, VENTURE_TYPE_TICKET_LINK,
	                                     link_id);
	gchar *value = NULL;

	g_object_get(link, field, &value, NULL);
	return value;
}

/* Iterates the main loop until nothing is queued or in flight. */
static void
settle(Fixture *fixture)
{
	gint64 deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;

	/* Let the queueing idle run first. */
	while (g_main_context_iteration(NULL, FALSE))
		;
	while (venture_forge_issue_sync_busy(fixture->context) > 0)
	{
		if (g_get_monotonic_time() > deadline)
			g_error("the issue sync never settled");
		g_main_context_iteration(NULL, FALSE);
		g_usleep(2000);
	}
	while (g_main_context_iteration(NULL, FALSE))
		;
}

/* A ticket and its link to issue #42 of zach/venture. */
static void
make_ticket(
	Fixture		*fixture,
	gint64		 repo_id,
	gint64		*out_ticket,
	gint64		*out_link
){
	g_autoptr(VentureEntity) ticket = VENTURE_ENTITY(venture_ticket_new());
	g_autoptr(VentureTicketLink) link = venture_ticket_link_new();
	g_autoptr(GError) error = NULL;

	venture_entity_set_organization_id(ticket, fixture->org);
	g_object_set(ticket, "title", "It crashes", "status",
	             VENTURE_TICKET_STATUS_IN_PROGRESS, "repo-id", repo_id,
	             "resolution", "fixed the null check", NULL);
	g_assert_true(venture_database_save(fixture->database, ticket, NULL,
	                                    &error));
	g_assert_no_error(error);

	venture_entity_set_organization_id(VENTURE_ENTITY(link), fixture->org);
	g_object_set(link, "ticket-id", venture_entity_get_id(ticket),
	             "repo-id", repo_id, "issue-number", (gint64)42,
	             "issue-url", "https://git.example.com/zach/venture/issues/42",
	             "branch", "bug/1-it-crashes",
	             "pull-request-number", (gint64)9,
	             "origin", VENTURE_FORGE_LINK_ORIGIN_FORGE, NULL);
	g_assert_true(venture_database_save(fixture->database,
	                                    VENTURE_ENTITY(link), NULL, &error));
	g_assert_no_error(error);

	*out_ticket = venture_entity_get_id(ticket);
	*out_link = venture_entity_get_id(VENTURE_ENTITY(link));
}

static gint64
make_repo(
	Fixture			*fixture,
	const gchar		*name,
	gboolean		 accept_issues,
	VentureForgeIssueSync	 mode,
	gboolean		 leave_open
){
	g_autoptr(VentureForgeRepo) repo = venture_forge_repo_new();
	g_autoptr(GError) error = NULL;

	g_object_set(repo, "name", name, "organization-id", fixture->org,
	             "forge-id", fixture->forge_id, "default-branch", "main",
	             "accept-issues", accept_issues, "sync-issue-state", mode,
	             "leave-open-on-cancel", leave_open, NULL);
	g_assert_true(venture_database_save(fixture->database,
	                                    VENTURE_ENTITY(repo), NULL, &error));
	g_assert_no_error(error);
	return venture_entity_get_id(VENTURE_ENTITY(repo));
}

static void
fixture_set_up(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(GError) error = NULL;
	g_autoptr(VentureUser) user = NULL;
	g_autoptr(VentureForge) forge = NULL;
	g_autofree gchar *base = NULL;
	g_autofree gchar *set_cookie = NULL;
	gchar *semicolon;

	(void)user_data;

	fixture->forge = mock_start();
	g_setenv("VENTURE_TEST_SESSION_SECRET", "issue-sync-test-secret", TRUE);
	fixture->state_dir = g_dir_make_tmp("venture-issue-sync-XXXXXX", NULL);
	fixture->config = venture_config_new();
	g_object_set(fixture->config, "state-dir", fixture->state_dir,
	             "server-bind-address", "127.0.0.1", "server-port", (gint64)0,
	             "security-session-secret-env", "VENTURE_TEST_SESSION_SECRET",
	             "security-password-iterations", (gint64)100000,
	             "forge-request-timeout", (gint64)10, NULL);
	/* A file, so a case can stop the daemon and start it again on the
	 * same rows with a database handle of its own (VENTURE #372). */
	fixture->uri = g_strdup_printf("sqlite://%s/venture.db",
	                               fixture->state_dir);
	fixture->database = venture_database_new(fixture->uri, &error);
	g_assert_no_error(error);
	fixture->context = venture_context_new(fixture->config, fixture->database);
	g_assert_true(venture_test_database_make_ready(fixture->database, &error));
	g_assert_no_error(error);
	fixture->server = venture_web_server_new(fixture->context, &error);
	g_assert_no_error(error);
	g_assert_true(venture_web_server_start(fixture->server, &error));
	g_assert_no_error(error);
	fixture->port = venture_web_server_get_port(fixture->server);
	fixture->session = soup_session_new();
	fixture->org = venture_context_get_default_organization_id(fixture->context);

	user = venture_user_new();
	g_object_set(user, "username", "owner", "role", VENTURE_USER_ROLE_OWNER,
	             "active", TRUE, NULL);
	g_assert_true(venture_user_set_password(user, "owner-password-1", 100000,
	                                        NULL));
	g_assert_true(venture_database_save(fixture->database,
	                                    VENTURE_ENTITY(user), NULL, NULL));
	g_assert_cmpuint(request(fixture, "POST", "/login",
		"application/x-www-form-urlencoded",
		"username=owner&password=owner-password-1", NULL, NULL, &set_cookie),
		==, SOUP_STATUS_FOUND);
	g_assert_nonnull(set_cookie);
	semicolon = strchr(set_cookie, ';');
	if (NULL != semicolon)
		*semicolon = '\0';
	fixture->cookie = g_steal_pointer(&set_cookie);

	/* The forge is the mock, bound as venture-bot. */
	base = g_strdup_printf("http://127.0.0.1:%u", fixture->forge->port);
	forge = venture_forge_new();
	g_object_set(forge, "organization-id", fixture->org, "name", "Mock forge",
	             "kind", VENTURE_FORGE_KIND_FORGEJO, "base-url", base,
	             "bot-username", "venture-bot", "active", TRUE, NULL);
	g_assert_true(venture_database_save(fixture->database,
	                                    VENTURE_ENTITY(forge), NULL, &error));
	g_assert_no_error(error);
	fixture->forge_id = venture_entity_get_id(VENTURE_ENTITY(forge));
	venture_test_forge_bind(fixture->database, VENTURE_ENTITY(forge), "tok",
	                        SYNC_SECRET);

	/* Accepts issues and leaves sync at follow: on, as by default. */
	fixture->repo_id = make_repo(fixture, "zach/venture", TRUE,
	                             VENTURE_FORGE_ISSUE_SYNC_FOLLOW, FALSE);
	make_ticket(fixture, fixture->repo_id, &fixture->ticket_id,
	            &fixture->link_id);
	settle(fixture);
	g_assert_cmpuint(mock_total(fixture->forge), ==, 0);
}

static void
fixture_tear_down(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureConfig) everything = NULL;
	g_autoptr(VentureModuleRegistry) registry = NULL;

	(void)user_data;

	if (NULL != fixture->server)
		venture_web_server_stop(fixture->server);
	g_clear_pointer(&fixture->cookie, g_free);
	g_clear_pointer(&fixture->uri, g_free);
	g_clear_object(&fixture->session);
	g_clear_object(&fixture->server);
	g_clear_object(&fixture->context);
	g_clear_object(&fixture->database);
	g_clear_object(&fixture->config);
	if (NULL != fixture->forge)
		mock_stop(fixture->forge);
	/* Whatever the stopped sync left queued on the loop runs and drops. */
	while (g_main_context_iteration(NULL, FALSE))
		;
	if (NULL != fixture->state_dir)
	{
		venture_test_remove_tree(fixture->state_dir);
		g_clear_pointer(&fixture->state_dir, g_free);
	}
	g_unsetenv("VENTURE_TEST_SESSION_SECRET");

	everything = venture_config_new();
	registry = venture_module_registry_new();
	venture_module_registry_register_builtins(registry);
	venture_module_registry_configure(registry, everything, NULL);
	venture_module_registry_apply(registry,
	                              venture_entity_registry_get_default());
}

/* ── The cases ───────────────────────────────────────────────────────── */

/*
 * Acceptance 1, and 4's retried job: done gives exactly one comment --
 * naming the ticket, its resolution, branch and pull request -- and one
 * state: closed. The same job run again sends nothing.
 */
static void
test_done_comments_once_and_closes(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *comment = NULL;
	g_autofree gchar *patch = NULL;
	g_autofree gchar *expect = NULL;
	g_autofree gchar *sync_state = NULL;
	g_autofree gchar *transition = NULL;
	g_autofree gchar *pending = NULL;

	(void)user_data;

	g_assert_cmpuint(set_status(fixture, fixture->ticket_id, "done"), ==,
	                 SOUP_STATUS_OK);
	settle(fixture);

	g_assert_cmpuint(mock_count(fixture->forge, "POST",
	                            "/repos/zach/venture/issues/42/comments"), ==, 1);
	g_assert_cmpuint(mock_count(fixture->forge, "PATCH",
	                            "/repos/zach/venture/issues/42"), ==, 1);
	g_assert_cmpuint(mock_total(fixture->forge), ==, 2);

	comment = mock_body(fixture->forge, "/comments", 0);
	expect = g_strdup_printf("ticket #%" G_GINT64_FORMAT " \\\"It crashes\\\" is done",
	                         fixture->ticket_id);
	g_assert_nonnull(strstr(comment, expect));
	g_assert_nonnull(strstr(comment, "Resolution: fixed the null check"));
	g_assert_nonnull(strstr(comment, "Branch: bug/1-it-crashes"));
	g_assert_nonnull(strstr(comment, "Pull request: #9"));
	patch = mock_body(fixture->forge, "/issues/42", 0);
	g_assert_cmpstr(patch, ==, "{\"state\":\"closed\"}");

	sync_state = link_string(fixture, fixture->link_id, "sync-state");
	transition = link_string(fixture, fixture->link_id, "sync-transition");
	pending = link_string(fixture, fixture->link_id, "sync-pending");
	g_assert_cmpstr(sync_state, ==, "closed");
	g_assert_true(g_str_has_prefix(transition, "done@"));
	g_assert_null(pending);

	/* The same job again -- a retry, a second kick -- sends nothing. */
	venture_forge_issue_sync_kick_link(fixture->context, fixture->link_id);
	settle(fixture);
	venture_forge_issue_sync_kick_link(fixture->context, fixture->link_id);
	settle(fixture);
	g_assert_cmpuint(mock_total(fixture->forge), ==, 2);

	/* An unrelated edit of the done ticket sends nothing either. */
	{
		g_autofree gchar *path = g_strdup_printf("/api/v1/ticket/%"
			G_GINT64_FORMAT, fixture->ticket_id);

		g_assert_cmpuint(request(fixture, "PATCH", path, "application/json",
			"{\"priority\":\"high\"}", NULL, NULL, NULL), ==,
			SOUP_STATUS_OK);
	}
	settle(fixture);
	g_assert_cmpuint(mock_total(fixture->forge), ==, 2);
	g_assert_cmpint(ticket_status(fixture), ==, VENTURE_TICKET_STATUS_DONE);
}

/* Acceptance 2: done, then in progress again, reopens with a comment. */
static void
test_reopen_reopens(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *comment = NULL;
	g_autofree gchar *patch = NULL;
	g_autofree gchar *sync_state = NULL;

	(void)user_data;

	g_assert_cmpuint(set_status(fixture, fixture->ticket_id, "done"), ==,
	                 SOUP_STATUS_OK);
	settle(fixture);
	g_assert_cmpuint(set_status(fixture, fixture->ticket_id, "in_progress"), ==,
	                 SOUP_STATUS_OK);
	settle(fixture);

	g_assert_cmpuint(mock_count(fixture->forge, "POST", "/comments"), ==, 2);
	g_assert_cmpuint(mock_count(fixture->forge, "PATCH", "/issues/42"), ==, 2);
	comment = mock_body(fixture->forge, "/comments", 1);
	g_assert_nonnull(strstr(comment, "Reopened from VENTURE"));
	g_assert_nonnull(strstr(comment, "in_progress again"));
	patch = mock_body(fixture->forge, "/issues/42", 1);
	g_assert_cmpstr(patch, ==, "{\"state\":\"open\"}");
	sync_state = link_string(fixture, fixture->link_id, "sync-state");
	g_assert_cmpstr(sync_state, ==, "open");

	/* Open to another open status is not a transition. */
	g_assert_cmpuint(set_status(fixture, fixture->ticket_id, "review"), ==,
	                 SOUP_STATUS_OK);
	settle(fixture);
	g_assert_cmpuint(mock_total(fixture->forge), ==, 4);
}

/*
 * Done, reopened, and done again while the forge is still answering the
 * reopen. The issue must end closed, as the ticket is: the reopen that
 * landed is what the second done has to undo.
 */
static void
test_done_again_during_reopen(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *patch = NULL;
	g_autofree gchar *sync_state = NULL;
	g_autofree gchar *pending = NULL;
	gint64 deadline;

	(void)user_data;

	g_assert_cmpuint(set_status(fixture, fixture->ticket_id, "done"), ==,
	                 SOUP_STATUS_OK);
	settle(fixture);
	g_assert_cmpuint(mock_total(fixture->forge), ==, 2);

	/* The reopen reaches the forge and is held there. */
	mock_set(fixture->forge, SOUP_STATUS_CREATED, SOUP_STATUS_CREATED, 500);
	g_assert_cmpuint(set_status(fixture, fixture->ticket_id, "in_progress"), ==,
	                 SOUP_STATUS_OK);
	deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
	while (mock_total(fixture->forge) < 3)
	{
		g_assert_cmpint(g_get_monotonic_time(), <, deadline);
		g_main_context_iteration(NULL, FALSE);
		g_usleep(2000);
	}
	g_assert_cmpuint(set_status(fixture, fixture->ticket_id, "done"), ==,
	                 SOUP_STATUS_OK);
	settle(fixture);

	g_assert_cmpuint(mock_count(fixture->forge, "PATCH", "/issues/42"), ==, 3);
	patch = mock_body(fixture->forge, "/issues/42", 2);
	g_assert_cmpstr(patch, ==, "{\"state\":\"closed\"}");
	sync_state = link_string(fixture, fixture->link_id, "sync-state");
	g_assert_cmpstr(sync_state, ==, "closed");
	pending = link_string(fixture, fixture->link_id, "sync-pending");
	g_assert_null(pending);
}

/*
 * Acceptance 3: cancelled closes with the cancel wording; on a repository
 * that leaves cancelled issues open it comments and makes no state call.
 */
static void
test_cancel_wording_and_leave_open(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autofree gchar *comment = NULL;
	g_autofree gchar *expect = NULL;
	g_autofree gchar *patch = NULL;
	g_autofree gchar *kept = NULL;
	gint64 repo;
	gint64 ticket;
	gint64 link;

	(void)user_data;

	g_assert_cmpuint(set_status(fixture, fixture->ticket_id, "cancelled"), ==,
	                 SOUP_STATUS_OK);
	settle(fixture);
	g_assert_cmpuint(mock_count(fixture->forge, "POST", "/comments"), ==, 1);
	g_assert_cmpuint(mock_count(fixture->forge, "PATCH", "/issues/42"), ==, 1);
	comment = mock_body(fixture->forge, "/comments", 0);
	expect = g_strdup_printf("Closed as cancelled in VENTURE #%" G_GINT64_FORMAT ".",
	                         fixture->ticket_id);
	g_assert_nonnull(strstr(comment, expect));
	patch = mock_body(fixture->forge, "/issues/42", 0);
	g_assert_cmpstr(patch, ==, "{\"state\":\"closed\"}");

	/* Leave open on cancel. */
	repo = make_repo(fixture, "zach/keeps-open", TRUE,
	                 VENTURE_FORGE_ISSUE_SYNC_ON, TRUE);
	make_ticket(fixture, repo, &ticket, &link);
	settle(fixture);
	g_assert_cmpuint(set_status(fixture, ticket, "cancelled"), ==,
	                 SOUP_STATUS_OK);
	settle(fixture);
	g_assert_cmpuint(mock_count(fixture->forge, "POST",
	                            "/repos/zach/keeps-open/issues/42/comments"), ==, 1);
	g_assert_cmpuint(mock_count(fixture->forge, "PATCH",
	                            "/repos/zach/keeps-open/issues/42"), ==, 0);
	kept = link_string(fixture, link, "sync-pending");
	g_assert_null(kept);
}

/*
 * Acceptance 4: the comment lands, the state call fails. The failure is on
 * the link and on the ticket's page, retried with backoff; the retry
 * closes the issue without commenting again.
 */
static void
test_retry_does_not_double_comment(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(GDateTime) later = NULL;
	g_autoptr(VentureEntity) link = NULL;
	g_autoptr(GDateTime) retry_at = NULL;
	g_autofree gchar *error_text = NULL;
	g_autofree gchar *pending = NULL;
	g_autofree gchar *comment_key = NULL;
	g_autofree gchar *page = NULL;
	g_autofree gchar *path = NULL;
	gint64 attempts = 0;

	(void)user_data;

	mock_set(fixture->forge, SOUP_STATUS_CREATED,
	         SOUP_STATUS_INTERNAL_SERVER_ERROR, 0);
	g_assert_cmpuint(set_status(fixture, fixture->ticket_id, "done"), ==,
	                 SOUP_STATUS_OK);
	settle(fixture);

	/* The status change stands; the issue is not closed yet. */
	g_assert_cmpint(ticket_status(fixture), ==, VENTURE_TICKET_STATUS_DONE);
	g_assert_cmpuint(mock_count(fixture->forge, "POST", "/comments"), ==, 1);
	g_assert_cmpuint(mock_count(fixture->forge, "PATCH", "/issues/42"), ==, 1);
	link = load(fixture, VENTURE_TYPE_TICKET_LINK, fixture->link_id);
	g_object_get(link, "sync-error", &error_text, "sync-pending", &pending,
	             "sync-comment-key", &comment_key, "sync-attempts", &attempts,
	             "sync-retry-at", &retry_at, NULL);
	g_assert_nonnull(error_text);
	g_assert_nonnull(strstr(error_text, "attempt 1"));
	g_assert_nonnull(pending);
	g_assert_cmpstr(comment_key, ==, pending);
	g_assert_cmpint(attempts, ==, 1);
	g_assert_nonnull(retry_at);

	/* Shown on the ticket. */
	path = g_strdup_printf("/e/ticket/%" G_GINT64_FORMAT, fixture->ticket_id);
	g_assert_cmpuint(request(fixture, "GET", path, NULL, NULL, NULL, &page, NULL),
	                 ==, SOUP_STATUS_OK);
	g_assert_nonnull(strstr(page, "Issue sync"));
	g_assert_nonnull(strstr(page, "retrying"));

	/* Not yet due: the sweep leaves it. */
	g_assert_cmpuint(venture_forge_issue_sync_run_due(fixture->context, NULL),
	                 ==, 0);

	/* The forge is back, and the retry is due. */
	mock_set(fixture->forge, SOUP_STATUS_CREATED, SOUP_STATUS_CREATED, 0);
	later = g_date_time_add_hours(retry_at, 1);
	g_assert_cmpuint(venture_forge_issue_sync_run_due(fixture->context, later),
	                 ==, 1);
	settle(fixture);

	g_assert_cmpuint(mock_count(fixture->forge, "POST", "/comments"), ==, 1);
	g_assert_cmpuint(mock_count(fixture->forge, "PATCH", "/issues/42"), ==, 2);
	g_clear_pointer(&error_text, g_free);
	g_clear_pointer(&pending, g_free);
	g_clear_object(&link);
	link = load(fixture, VENTURE_TYPE_TICKET_LINK, fixture->link_id);
	g_object_get(link, "sync-error", &error_text, "sync-pending", &pending,
	             NULL);
	g_assert_null(error_text);
	g_assert_null(pending);

	/* And a third run finds nothing to do. */
	g_assert_cmpuint(venture_forge_issue_sync_run_due(fixture->context, later),
	                 ==, 0);
	venture_forge_issue_sync_kick_link(fixture->context, fixture->link_id);
	settle(fixture);
	g_assert_cmpuint(mock_total(fixture->forge), ==, 3);
}

/*
 * Acceptance 5: the webhook our own close sets off leaves the ticket alone
 * -- from the bot account (loop guard one), and from any account when it
 * only echoes the state VENTURE last sent (loop guard four), even when the
 * ticket has moved on here since.
 */
static void
test_own_webhook_leaves_ticket(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	(void)user_data;

	g_assert_cmpuint(set_status(fixture, fixture->ticket_id, "done"), ==,
	                 SOUP_STATUS_OK);
	settle(fixture);
	g_assert_cmpuint(mock_total(fixture->forge), ==, 2);

	/* Our close, reported by the forge as the bot's. */
	g_assert_cmpuint(deliver_issue_event(fixture, "d-1", "closed", "closed",
	                                     "venture-bot"), ==,
	                 SOUP_STATUS_NO_CONTENT);
	settle(fixture);
	g_assert_cmpint(ticket_status(fixture), ==, VENTURE_TICKET_STATUS_DONE);

	/*
	 * Reopened here while the forge is slow: the reopen is in flight and
	 * the link still says closed. The forge's late report of the close
	 * -- from an account the bot guard does not know -- must not undo the
	 * reopen.
	 */
	mock_set(fixture->forge, SOUP_STATUS_CREATED, SOUP_STATUS_CREATED, 300);
	g_assert_cmpuint(set_status(fixture, fixture->ticket_id, "in_progress"), ==,
	                 SOUP_STATUS_OK);
	g_assert_cmpuint(deliver_issue_event(fixture, "d-2", "closed", "closed",
	                                     "a-mirror-account"), <, 300);
	g_assert_cmpint(ticket_status(fixture), ==,
	                VENTURE_TICKET_STATUS_IN_PROGRESS);
	settle(fixture);
	g_assert_cmpint(ticket_status(fixture), ==,
	                VENTURE_TICKET_STATUS_IN_PROGRESS);
	g_assert_cmpuint(mock_count(fixture->forge, "PATCH", "/issues/42"), ==, 2);

	/* And the reopen's own echo. */
	g_assert_cmpuint(deliver_issue_event(fixture, "d-3", "reopened", "open",
	                                     "a-mirror-account"), <, 300);
	settle(fixture);
	g_assert_cmpint(ticket_status(fixture), ==,
	                VENTURE_TICKET_STATUS_IN_PROGRESS);

	/* A real close upstream still closes the ticket -- and is not sent
	 * back. */
	g_assert_cmpuint(deliver_issue_event(fixture, "d-4", "closed", "closed",
	                                     "zach"), ==, SOUP_STATUS_ACCEPTED);
	settle(fixture);
	g_assert_cmpint(ticket_status(fixture), ==, VENTURE_TICKET_STATUS_DONE);
	g_assert_cmpuint(mock_total(fixture->forge), ==, 4);
}

/*
 * Acceptance 6: sync off -- set off, or following a repository that does
 * not accept issues -- makes no forge call at all.
 */
static void
test_off_makes_no_calls(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureEntity) repo = NULL;
	gint64 quiet_repo;
	gint64 ticket;
	gint64 link;

	(void)user_data;

	repo = load(fixture, VENTURE_TYPE_FORGE_REPO, fixture->repo_id);
	g_object_set(repo, "sync-issue-state", VENTURE_FORGE_ISSUE_SYNC_OFF, NULL);
	g_assert_true(venture_database_save(fixture->database, repo, NULL, NULL));

	g_assert_cmpuint(set_status(fixture, fixture->ticket_id, "done"), ==,
	                 SOUP_STATUS_OK);
	settle(fixture);
	g_assert_cmpuint(set_status(fixture, fixture->ticket_id, "todo"), ==,
	                 SOUP_STATUS_OK);
	settle(fixture);
	g_assert_cmpuint(set_status(fixture, fixture->ticket_id, "cancelled"), ==,
	                 SOUP_STATUS_OK);
	settle(fixture);

	/* Follow, on a repository that takes no issues from the forge. */
	quiet_repo = make_repo(fixture, "zach/quiet", FALSE,
	                       VENTURE_FORGE_ISSUE_SYNC_FOLLOW, FALSE);
	make_ticket(fixture, quiet_repo, &ticket, &link);
	settle(fixture);
	g_assert_cmpuint(set_status(fixture, ticket, "done"), ==, SOUP_STATUS_OK);
	settle(fixture);

	g_assert_cmpuint(mock_total(fixture->forge), ==, 0);
}

static gboolean
count_tick(gpointer data)
{
	(*(guint *)data)++;
	return G_SOURCE_CONTINUE;
}

/*
 * Acceptance 7: a forge that stalls for 5 s holds nothing of VENTURE's.
 * The status change answers at once, and a 50 ms timer on the main loop
 * keeps firing until the forge answers.
 */
static void
test_stalled_forge_keeps_loop_free(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	gint64 started;
	gint64 took;
	gint64 waited;
	guint ticks = 0;
	guint timer;

	(void)user_data;

	mock_set(fixture->forge, SOUP_STATUS_CREATED, SOUP_STATUS_CREATED, 5000);
	timer = g_timeout_add(50, count_tick, &ticks);

	started = g_get_monotonic_time();
	g_assert_cmpuint(set_status(fixture, fixture->ticket_id, "done"), ==,
	                 SOUP_STATUS_OK);
	took = g_get_monotonic_time() - started;
	g_test_message("the status change answered in %" G_GINT64_FORMAT " ms",
	               took / 1000);
	g_assert_cmpint(took, <, 1000 * 1000);

	settle(fixture);
	waited = g_get_monotonic_time() - started;
	g_source_remove(timer);
	g_test_message("the sync took %" G_GINT64_FORMAT " ms; the 50 ms timer "
	               "fired %u times", waited / 1000, ticks);

	/* Two stalled calls, comment and close: about ten seconds. */
	g_assert_cmpint(waited, >=, 9000 * 1000);
	g_assert_cmpuint(ticks, >=, (guint)(waited / 1000 / 50 / 2));
	g_assert_cmpuint(mock_count(fixture->forge, "PATCH", "/issues/42"), ==, 1);
}

/*
 * Shutdown with a forge call in flight is bounded by nothing the forge
 * does: the context goes at once, and the answer that comes later is
 * dropped without touching anything that was freed.
 */
static void
test_shutdown_mid_call_is_bounded(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	gint64 deadline;
	gint64 started;
	gint64 took;

	(void)user_data;

	mock_set(fixture->forge, SOUP_STATUS_CREATED, SOUP_STATUS_CREATED, 3000);
	g_assert_cmpuint(set_status(fixture, fixture->ticket_id, "done"), ==,
	                 SOUP_STATUS_OK);

	/* Until the comment is at the forge, stalled there. */
	deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
	while (mock_total(fixture->forge) == 0)
	{
		g_assert_cmpint(g_get_monotonic_time(), <, deadline);
		g_main_context_iteration(NULL, FALSE);
		g_usleep(2000);
	}
	g_assert_cmpuint(venture_forge_issue_sync_busy(fixture->context), >, 0);

	started = g_get_monotonic_time();
	venture_web_server_stop(fixture->server);
	g_clear_object(&fixture->server);
	g_clear_object(&fixture->context);
	g_clear_object(&fixture->database);
	took = g_get_monotonic_time() - started;
	g_test_message("shutdown with a call in flight took %" G_GINT64_FORMAT
	               " ms", took / 1000);
	g_assert_cmpint(took, <, 1000 * 1000);

	/* The forge answers after; its answer reaches nothing. */
	deadline = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
	while (g_get_monotonic_time() < deadline)
	{
		g_main_context_iteration(NULL, FALSE);
		g_usleep(5000);
	}
	g_assert_cmpuint(mock_count(fixture->forge, "PATCH", "/issues/42"), ==, 0);
}

/* ── A stop between the save and the fiber (VENTURE #372) ───────────── */

/* A daemon start on the fixture's database file, as after a restart: a
 * database handle of its own, migrated (a check, on a migrated file), and
 * a context and server on it. */
static void
restart(Fixture *fixture)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) key = g_bytes_new_static("01234567890123456789012345678901", 32);

	fixture->database = venture_database_new(fixture->uri, &error);
	g_assert_no_error(error);
	g_assert_true(venture_database_migrate(fixture->database,
		venture_entity_registry_get_default(), &error));
	g_assert_no_error(error);
	/* The credential key a daemon reads from its environment at start;
	 * venture_test_forge_bind() gave the first handle the same one. */
	g_assert_true(venture_integration_service_set_key(
		venture_integration_service_get(fixture->database), key, &error));
	g_assert_no_error(error);
	fixture->context = venture_context_new(fixture->config, fixture->database);
	fixture->server = venture_web_server_new(fixture->context, &error);
	g_assert_no_error(error);
	g_assert_true(venture_web_server_start(fixture->server, &error));
	g_assert_no_error(error);
	fixture->port = venture_web_server_get_port(fixture->server);
}

/* The daemon stops: server, context and database handle go, the file
 * stays. Whatever the stopped sync left on the loop runs and drops, for a
 * while, so that a sync still alive would be seen calling the forge. */
static void
stop(Fixture *fixture)
{
	gint64 until;

	venture_web_server_stop(fixture->server);
	g_clear_object(&fixture->server);
	g_clear_object(&fixture->context);
	g_clear_object(&fixture->database);
	until = g_get_monotonic_time() + 300 * 1000;
	while (g_get_monotonic_time() < until)
	{
		g_main_context_iteration(NULL, FALSE);
		g_usleep(5000);
	}
}

/*
 * Acceptance of #372: a ticket made done, and the daemon stopped before
 * the fiber that sends it -- before even the idle that queues it -- has
 * run. The transition is on the link in the status's own commit, and
 * the start after sends it: the issue is closed, with one comment. A
 * start with ticket and link agreeing calls nothing. Breaks if the
 * transition is again only queued in memory: nothing is owed after the
 * stop, and the issue stays open.
 */
static void
test_stop_before_fiber_is_recovered(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureEntity) ticket = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *pending = NULL;
	g_autofree gchar *after = NULL;
	g_autofree gchar *state = NULL;
	g_autofree gchar *transition = NULL;
	guint calls;

	(void)user_data;

	/* Saved the way any writer saves it, then the stop, with nothing of
	 * the main loop run in between. */
	ticket = load(fixture, VENTURE_TYPE_TICKET, fixture->ticket_id);
	g_object_set(ticket, "status", VENTURE_TICKET_STATUS_DONE, NULL);
	g_assert_true(venture_database_save(fixture->database, ticket, NULL,
	                                    &error));
	g_assert_no_error(error);
	stop(fixture);
	g_assert_cmpuint(mock_total(fixture->forge), ==, 0);

	restart(fixture);
	/* What the stop left owing is on the link: it committed with the
	 * status. The start's own pass has not run yet. */
	pending = link_string(fixture, fixture->link_id, "sync-pending");
	g_assert_nonnull(pending);
	g_assert_true(g_str_has_prefix(pending, "done@"));

	settle(fixture);
	g_assert_cmpuint(mock_count(fixture->forge, "POST", "/issues/42/comments"),
	                 ==, 1);
	g_assert_cmpuint(mock_count(fixture->forge, "PATCH", "/issues/42"), ==, 1);
	state = link_string(fixture, fixture->link_id, "sync-state");
	g_assert_cmpstr(state, ==, "closed");
	transition = link_string(fixture, fixture->link_id, "sync-transition");
	g_assert_cmpstr(transition, ==, pending);
	after = link_string(fixture, fixture->link_id, "sync-pending");
	g_assert_null(after);

	/* Ticket and link agree: the next start sends nothing. */
	calls = mock_total(fixture->forge);
	stop(fixture);
	restart(fixture);
	settle(fixture);
	g_assert_cmpuint(mock_total(fixture->forge), ==, calls);
}

/* ── The ticket page's buttons (VENTURE #371) ────────────────────────── */

/*
 * A ticket on the fixture's repository with no link yet, the repository
 * set to take issues pushed to it: what "File upstream" acts on.
 */
static gint64
unfiled_ticket(Fixture *fixture)
{
	g_autoptr(VentureEntity) ticket = VENTURE_ENTITY(venture_ticket_new());
	g_autoptr(VentureEntity) repo = load(fixture, VENTURE_TYPE_FORGE_REPO,
	                                     fixture->repo_id);
	g_autoptr(GError) error = NULL;

	g_object_set(repo, "push-issues", TRUE, NULL);
	g_assert_true(venture_database_save(fixture->database, repo, NULL, &error));
	g_assert_no_error(error);

	venture_entity_set_organization_id(ticket, fixture->org);
	g_object_set(ticket, "title", "Filed from the page", "description",
	             "steps to reproduce", "status",
	             VENTURE_TICKET_STATUS_IN_PROGRESS, "repo-id",
	             fixture->repo_id, NULL);
	g_assert_true(venture_database_save(fixture->database, ticket, NULL,
	                                    &error));
	g_assert_no_error(error);
	return venture_entity_get_id(ticket);
}

/* The ticket's link, or NULL. */
static VentureEntity *
link_of(
	Fixture	*fixture,
	gint64	 ticket_id
){
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_TICKET_LINK);
	g_autoptr(GPtrArray) links = NULL;

	g_assert_true(venture_query_add_filter_int(query, "ticket-id",
	                                           VENTURE_FILTER_OP_EQ, ticket_id,
	                                           NULL));
	links = venture_database_find(fixture->database, query, NULL);
	g_assert_nonnull(links);
	g_assert_cmpuint(links->len, <=, 1);
	return (links->len > 0) ? g_object_ref(g_ptr_array_index(links, 0)) : NULL;
}

/* POSTs a button and says how long the answer took, in microseconds. */
static gint64
press(
	Fixture		*fixture,
	gint64		 ticket_id,
	const gchar	*button
){
	g_autofree gchar *path = g_strdup_printf("/tickets/%" G_GINT64_FORMAT "/%s",
	                                         ticket_id, button);
	gint64 started = g_get_monotonic_time();

	g_assert_cmpuint(request(fixture, "POST", path,
	                         "application/x-www-form-urlencoded", "", NULL,
	                         NULL, NULL), ==, SOUP_STATUS_FOUND);
	return g_get_monotonic_time() - started;
}

/* The ticket's Code panel, as it polls itself. */
static gchar *
code_panel(
	Fixture	*fixture,
	gint64	 ticket_id
){
	g_autofree gchar *path = g_strdup_printf("/tickets/%" G_GINT64_FORMAT "/code",
	                                         ticket_id);
	gchar *body = NULL;

	g_assert_cmpuint(request(fixture, "GET", path, NULL, NULL, NULL, &body,
	                         NULL), ==, SOUP_STATUS_OK);
	return body;
}

/*
 * Acceptance 1 and 2 of #371, for "File upstream": with the forge
 * stalling 5 s per call the button answers in well under a second, a
 * 50 ms timer keeps firing until the forge has answered, the panel says
 * "filing" and polls itself meanwhile, a second press starts nothing, and
 * the issue is created once and shown once the worker is done. Breaks if
 * the route calls the forge itself again: the press then takes 5 s.
 */
static void
test_file_upstream_off_request(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureEntity) link = NULL;
	g_autofree gchar *panel = NULL;
	g_autofree gchar *created = NULL;
	gint64 ticket_id;
	gint64 started;
	gint64 took;
	gint64 waited;
	gint64 number = 0;
	guint ticks = 0;
	guint timer;

	(void)user_data;

	ticket_id = unfiled_ticket(fixture);
	mock_set(fixture->forge, SOUP_STATUS_CREATED, SOUP_STATUS_CREATED, 5000);
	timer = g_timeout_add(50, count_tick, &ticks);

	started = g_get_monotonic_time();
	took = press(fixture, ticket_id, "link");
	g_test_message("File upstream answered in %" G_GINT64_FORMAT " ms",
	               took / 1000);
	g_assert_cmpint(took, <, 1000 * 1000);

	/* Under way: said so, polling, and a second press is a no-op. */
	panel = code_panel(fixture, ticket_id);
	g_assert_nonnull(strstr(panel, "filing"));
	g_assert_nonnull(strstr(panel, "/code\" hx-trigger=\"every 2s\""));
	g_assert_cmpint(press(fixture, ticket_id, "link"), <, 1000 * 1000);

	settle(fixture);
	waited = g_get_monotonic_time() - started;
	g_source_remove(timer);
	g_test_message("the filing took %" G_GINT64_FORMAT " ms; the 50 ms timer "
	               "fired %u times", waited / 1000, ticks);
	g_assert_cmpint(waited, >=, 4500 * 1000);
	g_assert_cmpuint(ticks, >=, (guint)(waited / 1000 / 50 / 2));

	/* Created once, and on the ticket. */
	g_assert_cmpuint(mock_count(fixture->forge, "POST", "/issues"), ==, 1);
	created = mock_body(fixture->forge, "/issues", 0);
	g_assert_nonnull(strstr(created, "Filed from the page"));
	link = link_of(fixture, ticket_id);
	g_assert_nonnull(link);
	g_object_get(link, "issue-number", &number, NULL);
	g_assert_cmpint(number, ==, 43);
	g_clear_pointer(&panel, g_free);
	panel = code_panel(fixture, ticket_id);
	g_assert_nonnull(strstr(panel, "issues/43"));
	g_assert_null(strstr(panel, "filing"));
	g_assert_null(strstr(panel, "hx-trigger=\"every 2s\""));

	/* Filed: pressing again goes nowhere near the forge. */
	press(fixture, ticket_id, "link");
	settle(fixture);
	g_assert_cmpuint(mock_count(fixture->forge, "POST", "/issues"), ==, 1);
}

/*
 * The same for "Create the branch": the lookup and the create run on the
 * worker while the request answers at once, and the branch is on the
 * link afterwards.
 */
static void
test_branch_off_request(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureEntity) link = NULL;
	g_autofree gchar *panel = NULL;
	g_autofree gchar *branch = NULL;
	gint64 ticket_id;
	gint64 took;
	guint ticks = 0;
	guint timer;

	(void)user_data;

	ticket_id = unfiled_ticket(fixture);
	mock_set(fixture->forge, SOUP_STATUS_CREATED, SOUP_STATUS_CREATED, 5000);
	timer = g_timeout_add(50, count_tick, &ticks);

	took = press(fixture, ticket_id, "branch");
	g_test_message("Create the branch answered in %" G_GINT64_FORMAT " ms",
	               took / 1000);
	g_assert_cmpint(took, <, 1000 * 1000);
	panel = code_panel(fixture, ticket_id);
	g_assert_nonnull(strstr(panel, "creating"));

	settle(fixture);
	g_source_remove(timer);
	/* A lookup and a create, each stalled 5 s, and the loop ran. */
	g_assert_cmpuint(ticks, >=, 50);
	g_assert_cmpuint(mock_total(fixture->forge), ==, 2);
	g_assert_cmpuint(mock_count(fixture->forge, "POST", "/branches"), ==, 1);
	link = link_of(fixture, ticket_id);
	g_assert_nonnull(link);
	g_object_get(link, "branch", &branch, NULL);
	g_assert_nonnull(branch);
	g_assert_cmpstr(branch, !=, "");
	g_clear_pointer(&panel, g_free);
	panel = code_panel(fixture, ticket_id);
	g_assert_nonnull(strstr(panel, branch));
	g_assert_null(strstr(panel, "creating"));
}

/*
 * Acceptance 2's error: a forge that refuses the issue leaves the ticket
 * unfiled and says why on its panel; the next press, answered, files it
 * and the error goes.
 */
static void
test_file_upstream_error_shown(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureEntity) link = NULL;
	g_autofree gchar *panel = NULL;
	gint64 ticket_id;
	gint64 number = 0;

	(void)user_data;

	ticket_id = unfiled_ticket(fixture);
	mock_set_create(fixture->forge, SOUP_STATUS_INTERNAL_SERVER_ERROR);
	press(fixture, ticket_id, "link");
	settle(fixture);

	link = link_of(fixture, ticket_id);
	if (NULL != link)
		g_object_get(link, "issue-number", &number, NULL);
	g_assert_cmpint(number, ==, 0);
	panel = code_panel(fixture, ticket_id);
	g_assert_nonnull(strstr(panel, "Could not file the issue"));
	g_assert_nonnull(strstr(panel, "badge-warn"));

	mock_set_create(fixture->forge, SOUP_STATUS_CREATED);
	press(fixture, ticket_id, "link");
	settle(fixture);
	g_clear_object(&link);
	link = link_of(fixture, ticket_id);
	g_assert_nonnull(link);
	g_object_get(link, "issue-number", &number, NULL);
	g_assert_cmpint(number, ==, 43);
	g_clear_pointer(&panel, g_free);
	panel = code_panel(fixture, ticket_id);
	g_assert_null(strstr(panel, "Could not file the issue"));
	g_assert_cmpuint(mock_count(fixture->forge, "POST", "/issues"), ==, 2);
}

/*
 * The commits listed in the comment are read from the repository's
 * checkout, which a coding session may have been working in. Its
 * configuration names a program to check signatures with, and asks for
 * them to be checked; the comment gets its commit and the program is not
 * run.
 */
static void
test_checkout_names_no_programs(
	Fixture		*fixture,
	gconstpointer	 user_data
){
	g_autoptr(VentureEntity) repo = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *base = g_dir_make_tmp("venture-issue-git-XXXXXX", &error);
	g_autofree gchar *checkout = g_build_filename(base, "checkout", NULL);
	g_autofree gchar *owned = g_build_filename(base, "owned", NULL);
	g_autofree gchar *script = NULL;
	g_autofree gchar *comment = NULL;
	const gchar *argv[] = { "/bin/sh", "-ec", NULL, NULL };
	gint status = 0;

	(void)user_data;

	g_assert_no_error(error);
	/* A commit that carries a signature, so there is one to check. */
	script = g_strdup_printf(
		"export GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_NOSYSTEM=1\n"
		"cd '%s'; printf '#!/bin/sh\\ntouch %s\\n' > evil; chmod 700 evil\n"
		"git init -q -b master checkout; cd checkout\n"
		"tree=$(git write-tree)\n"
		"commit=$(printf 'tree %%s\\nauthor T <t@example.com> 1700000000 +0000\\n"
		"committer T <t@example.com> 1700000000 +0000\\n"
		"gpgsig -----BEGIN PGP SIGNATURE-----\\n \\n AAAA\\n"
		" -----END PGP SIGNATURE-----\\n\\nFix the crash, #%" G_GINT64_FORMAT
		"\\n' $tree | git hash-object -t commit -w --stdin)\n"
		"git update-ref refs/heads/master $commit\n"
		"git config log.showSignature true\n"
		"git config gpg.program '%s/evil'\n",
		base, owned, fixture->ticket_id, base);
	argv[2] = script;
	g_assert_true(g_spawn_sync(NULL, (gchar **)argv, NULL, G_SPAWN_DEFAULT,
	                           NULL, NULL, NULL, NULL, &status, &error));
	g_assert_no_error(error);
	g_assert_true(g_spawn_check_wait_status(status, &error));
	g_assert_no_error(error);

	repo = load(fixture, VENTURE_TYPE_FORGE_REPO, fixture->repo_id);
	g_object_set(repo, "workspace-path", checkout, NULL);
	g_assert_true(venture_database_save(fixture->database, repo, NULL, &error));
	g_assert_no_error(error);

	g_assert_cmpuint(set_status(fixture, fixture->ticket_id, "done"), ==,
	                 SOUP_STATUS_OK);
	settle(fixture);

	comment = mock_body(fixture->forge, "/comments", 0);
	g_assert_nonnull(strstr(comment, "Fix the crash"));
	g_assert_false(g_file_test(owned, G_FILE_TEST_EXISTS));
	venture_test_remove_tree(base);
}

int
main(
	int	 argc,
	char	*argv[]
){
	g_test_init(&argc, &argv, NULL);

#define ADD(path, func) \
	g_test_add(path, Fixture, NULL, fixture_set_up, func, fixture_tear_down)

	ADD("/forge-issue-sync/done-comments-once-and-closes",
	    test_done_comments_once_and_closes);
	ADD("/forge-issue-sync/reopen-reopens", test_reopen_reopens);
	ADD("/forge-issue-sync/checkout-names-no-programs",
	    test_checkout_names_no_programs);
	ADD("/forge-issue-sync/done-again-during-reopen",
	    test_done_again_during_reopen);
	ADD("/forge-issue-sync/cancel-wording-and-leave-open",
	    test_cancel_wording_and_leave_open);
	ADD("/forge-issue-sync/retry-does-not-double-comment",
	    test_retry_does_not_double_comment);
	ADD("/forge-issue-sync/own-webhook-leaves-ticket",
	    test_own_webhook_leaves_ticket);
	ADD("/forge-issue-sync/off-makes-no-calls", test_off_makes_no_calls);
	ADD("/forge-issue-sync/stalled-forge-keeps-loop-free",
	    test_stalled_forge_keeps_loop_free);
	ADD("/forge-issue-sync/shutdown-mid-call-is-bounded",
	    test_shutdown_mid_call_is_bounded);
	ADD("/forge-issue-sync/file-upstream-off-request",
	    test_file_upstream_off_request);
	ADD("/forge-issue-sync/branch-off-request", test_branch_off_request);
	ADD("/forge-issue-sync/file-upstream-error-shown",
	    test_file_upstream_error_shown);
	ADD("/forge-issue-sync/stop-before-fiber-is-recovered",
	    test_stop_before_fiber_is_recovered);
#undef ADD

	return g_test_run();
}
