/*
 * test-cli-arguments.c - What venturectl does with every argument it is given
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of VENTURE.
 *
 * The real binary against a stub server that writes down what it was asked.
 * An argument is either in the request or refused: exit 2 and nothing sent.
 */

#include <venture.h>
#include <libsoup/soup.h>
#include <string.h>
#include "venture-test-util.h"

static gchar *client_path;

typedef struct
{
	SoupServer	*server;
	gchar		*origin;
	guint		 requests;
	gchar		*asked;		/* "METHOD path?query body", the last one */
} Fixture;

static void
stub_request(
	SoupServer		*server,
	SoupServerMessage	*message,
	const gchar		*path,
	GHashTable		*query,
	gpointer		 data
){
	Fixture *fixture = data;
	SoupMessageBody *body = soup_server_message_get_request_body(message);
	const gchar *text = g_uri_get_query(soup_server_message_get_uri(message));

	(void)server;
	(void)query;

	fixture->requests++;
	g_free(fixture->asked);
	fixture->asked = g_strdup_printf("%s %s%s%s%s%.*s", soup_server_message_get_method(message), path,
	                                 (NULL != text) ? "?" : "", (NULL != text) ? text : "",
	                                 (body->length > 0) ? " " : "", (gint)body->length,
	                                 (body->length > 0) ? body->data : "");
	soup_server_message_set_status(message, 200, NULL);
	soup_server_message_set_response(message, "application/json", SOUP_MEMORY_STATIC,
	                                 "{\"status\":\"ok\"}", 15);
}

static void
fixture_set_up(
	Fixture		*fixture,
	gconstpointer	 data
){
	g_autoptr(GError) error = NULL;
	GSList *uris;

	(void)data;

	fixture->server = soup_server_new(NULL, NULL);
	soup_server_add_handler(fixture->server, NULL, stub_request, fixture, NULL);
	g_assert_true(soup_server_listen_local(fixture->server, 0, SOUP_SERVER_LISTEN_IPV4_ONLY, &error));
	g_assert_no_error(error);
	uris = soup_server_get_uris(fixture->server);
	fixture->origin = g_strdup_printf("http://127.0.0.1:%d", g_uri_get_port(uris->data));
	g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);
}

static void
fixture_tear_down(
	Fixture		*fixture,
	gconstpointer	 data
){
	(void)data;

	soup_server_disconnect(fixture->server);
	g_clear_object(&fixture->server);
	g_free(fixture->origin);
	g_free(fixture->asked);
}

static void
client_done(
	GObject		*source,
	GAsyncResult	*result,
	gpointer	 data
){
	gboolean *done = data;
	g_autoptr(GError) error = NULL;

	g_subprocess_wait_finish(G_SUBPROCESS(source), result, &error);
	g_assert_no_error(error);
	*done = TRUE;
}

/* Runs venturectl with @line (shell quoting) and answers its exit code. */
static gint
run_client(
	Fixture		*fixture,
	const gchar	*line
){
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	g_autoptr(GSubprocess) child = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *command = NULL;
	g_auto(GStrv) argv = NULL;
	gboolean done = FALSE;

	command = g_strdup_printf("'%s' -s %s %s", client_path, fixture->origin, line);
	g_assert_true(g_shell_parse_argv(command, NULL, &argv, &error));
	g_assert_no_error(error);

	launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_SILENCE);
	g_subprocess_launcher_unsetenv(launcher, "VENTURE_TOKEN");
	g_subprocess_launcher_unsetenv(launcher, "VENTURE_SERVER");
	/* The stub's answer is not what most commands print: their complaints
	 * about it are beside the point. */
	g_subprocess_launcher_unsetenv(launcher, "G_DEBUG");
	child = g_subprocess_launcher_spawnv(launcher, (const gchar *const *)argv, &error);
	g_assert_no_error(error);
	g_subprocess_wait_async(child, NULL, client_done, &done);

	while (!done)
		g_main_context_iteration(NULL, TRUE);

	g_assert_true(g_subprocess_get_if_exited(child));

	return g_subprocess_get_exit_status(child);
}

/*
 * A documented flag works where the manual puts it, with no "--" before it,
 * and the older spelling with one still does.
 *
 * What breaks if this regresses: `bulk ticket 1,2 --delete`, copied from the
 * manual, is "Unknown option --delete".
 */
static void
test_documented_flags(
	Fixture		*fixture,
	gconstpointer	 data
){
	static const struct { const gchar *line; const gchar *asked; } cases[] = {
		{ "bulk ticket 1,2 --delete", "\"delete\":true" },
		{ "bulk ticket 1,2 -- --delete", "\"delete\":true" },
		{ "ticket 7 triage --apply", "POST /api/v1/tickets/7/triage {\"apply\":true}" },
		{ "ticket 7 triage -- --apply", "{\"apply\":true}" },
		{ "ticket 7 triage", "{\"apply\":false}" },
		{ "kb search 'how to' --kb venture_docs --limit 5",
		  "GET /api/v1/kb/search?q=how%20to&kb=venture_docs&limit=5" },
		{ "kb search 'how to' -- --kb venture_docs", "?q=how%20to&kb=venture_docs" },
		{ "kb reindex 3 --force", "POST /api/v1/kb/3/reindex?force=true" },
		{ "kb reindex --force", "POST /api/v1/kb/0/reindex?force=true" },
		{ "kb reindex", "POST /api/v1/kb/0/reindex" },
		{ "kb article ticket 7 --kb 3", "POST /api/v1/kb/from/ticket/7 {\"kb_id\":3}" },
		{ "kb export 3 --format tar.gz", "GET /api/v1/kb/3/export?format=tar.gz" },
		{ "inbox --all", "GET /api/v1/inbox?unread=0" },
		{ "inbox -- --all", "GET /api/v1/inbox?unread=0" },
		{ "runs --state failed", "GET /api/v1/runs?state=failed" },
		{ "runs", "GET /api/v1/runs?state=all" },
		{ "assets run-period 2026-01 organization_id=1 --dry-run", "\"dry_run\":true" },
		{ "assets run-period 2026-01 -- --dry-run", "\"dry_run\":true" },
		{ "mail deliver --limit 4", "\"limit\":4" },
		{ "reconcile suggest payment 4 --matcher exact --threshold 60", "\"threshold\":60" },
		{ "reconcile suggest payment 4", "\"threshold\":80" },
		{ "money calendar --from 2026-01-01 --to 2026-01-31 --kind bill",
		  "period=2026-01-01..2026-01-31&kind=bill" },
		{ "support rollup --from 2026-01-01 --to 2026-01-31 --sort -tickets", "sort=-tickets" }
	};
	guint i;

	(void)data;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		guint before = fixture->requests;
		gint status = run_client(fixture, cases[i].line);

		if ((0 != status) || (before == fixture->requests) ||
		    (NULL == strstr(fixture->asked, cases[i].asked)))
			g_error("venturectl %s: exit %d, asked \"%s\", want \"%s\"", cases[i].line, status,
			        (before == fixture->requests) ? "nothing" : fixture->asked, cases[i].asked);
	}
}

/*
 * What a command does not read it refuses, before it sends anything.
 *
 * What breaks if this regresses: `update invoice 5 status sent` sends an
 * empty change and exits 0, and a script goes on as if it had been made.
 */
static void
test_stray_arguments_are_refused(
	Fixture		*fixture,
	gconstpointer	 data
){
	static const gchar *const lines[] = {
		/* Pairs that are none. */
		"update invoice 5 status sent",
		"update invoice 5 status=sent now",
		"update invoice 5",
		"update invoice 5 -- --status=sent",
		"create expense description Cover amount=1.00",
		"create expense =1.00",
		"list sale status sent",
		"bulk ticket 1,2 status done",
		"bulk ticket 1,2 --delete status=done",
		"bulk ticket 1,2 -- --delete status=done",
		"asset dispose 4 proceeds 100",
		"assets run-period 2026-01 organization_id 1",
		"bill approve 4 now", "bill pay-bulk 1,2 transfer", "purchase receive 4 all",
		"sales-order ship 4 all", "supplier invite company_id=1 bob@example.org",
		"fields define ticket", "close open 2026-01", "close sign 4 me", "capture ingest file",
		"capture convert 4 bill", "claim submit 4 now", "payroll import file", "payroll disburse 4 now",
		"tax-filing prepare 2026", "contractor-tax prepare 2026", "cutover csv accounts",
		"calendar sync 1", "mail sync 1", "mail send bob", "mail retry 4 now", "mail list sent",
		"billing start 5x", "billing renew now", "billing cancel 5 now",
		"sequence run now", "sequence enroll 4 9", "batch invoice csv", "dunning sweep now",
		"dedupe scan company", "backup run 4 now", "backup restore-drill 4",
		"equity draw 100 'a memo'", "activity complete 4 outcome=done well",

		/* More words than the command has. */
		"get invoice 5 6", "delete invoice 5 6", "restore invoice 5 6", "types sale expense",
		"describe sale expense", "health now", "modules on", "links ticket 4 5", "forge verify 4 5",
		"kb search one two", "kb sync 3 4", "kb reindex 3 all", "kb crossref ticket 4 5",
		"kb article ticket 4 3", "kb export 3 zip", "dashboards all", "dashboard work home",
		"dashboard export work home", "dashboard kinds all", "factory actions all",
		"release readiness 4 5", "release deploy 4 5 notes more", "release notes 4 people more",
		"environment 4 rollback it broke", "milestone 4 forecast now", "build 4 triage now",
		"incident 4 ticket now", "runs failed", "budgets all", "ticket 4 sla now",
		"ticket 4 triage apply", "ticket 4 macro one two", "ticket 4 worklog 2 a note",
		"ticket 4 draft be kind", "sprint 4 5", "watch ticket 4 5", "activity ticket 4 5",
		"inbox all", "inbox read 4 5", "comments list ticket 4 5", "comments add invoice 4 two words",
		"comments reply 4 two words", "comments get 4 5", "webhooks all", "webhook test 4 5",
		"deal move 4 5 a note", "compose invoice {} {}", "commerce import {} {}", "supplier revoke 4 5",
		"accounting home", "budget forecast 2026-01 2026-02", "group income this_month 4",
		"group incomes", "bank match AUTO 4 5", "bankfeed sync 4 {} {}", "close pack 4 5",
		"contractor-tax export 4 5", "cutover template accounts csv", "sequence status 4 5",
		"money calendar 2026 --from 2026-01-01 --to 2026-01-31", "user mfa reset bob now",
		"settings get tickets.key now", "settings reset tickets.key now", "settings list all",
		"mcp serve", "journal post 4 5", "market help me",

		/* The commands that read their own arguments strictly. */
		"feeds sync 1 2", "feeds due now", "feeds runs 1 2", "feeds push 1 - more", "market browse now",
		"market promote 1 venue k more", "accounts show 1 k more", "accounts attention now",
		"arbitrage plan remove 4 5", "arbitrage scan spread more", 
		"plugins list all", "invoice checkout 4 5", "printers test a b", "print payment 4 a b",
		"release publish 4 now", "quote send 4 now", "lead convert 4 now", "leads rescore 4 now",
		"token mint name", "report pnl this_month more", "report packs deliver 4 5", "docs build out",
		"books import 4 5", "books preview a b", "crm activate 4 5", "calendar show now",
		"calendar remind now", "roadmap now", "customers health-sweep now", "sales-tax export now",
		"support rollup now --from 2026-01-01 --to 2026-01-31", "link ticket 4 ticket 5 blocks",
		"post backfill now", "federation {} {}", "recurring run now", "collections run now",
		"reconcile suggest payment 4 5", "reconcile auto now", "query x y",
		"billing usage 4 quantity=3 more", "mail preview invoice 4 5", "mail contact 4 5",
		"dashboard create factory more",

		/* A flag on a command that does not read it. */
		"list sale --state open", "list sale --limit 5", "report pnl --from 2026-01-01",
		"runs --kind coding", "inbox --state read", "ticket 4 summary --apply", "kb sync 3 --force",
		"kb article ticket 4 --kb 3 --limit 5", "delete ticket 4 --force", "get ticket 4 --all",
		"update ticket 4 status=done --delete", "health --sort name", "mail list --limit 5",
		"mail deliver --html /dev/null", "reconcile auto --threshold 50", "list sale --html x",
		"asset place 4 --dry-run", "list sale --nonsense",
		"kb export 3 --format json", "kb search x --format zip",
		"nonsense"
	};
	guint i;

	(void)data;

	for (i = 0; i < G_N_ELEMENTS(lines); i++)
	{
		gint status = run_client(fixture, lines[i]);

		if ((2 != status) || (0 != fixture->requests))
			g_error("venturectl %s: exit %d, asked \"%s\"", lines[i], status,
			        (0 != fixture->requests) ? fixture->asked : "nothing");
	}
}

/*
 * Every command still takes the words it is documented with. The stub's
 * answer means nothing to most of them, so what counts is the request.
 */
static void
test_documented_words_are_sent(
	Fixture		*fixture,
	gconstpointer	 data
){
	static const struct { const gchar *line; const gchar *asked; } cases[] = {
		{ "list sale status__eq=active limit=10", "GET /api/v1/sale?status__eq=active&limit=10" },
		{ "get sale 4", "GET /api/v1/sale/4" },
		{ "create expense description='Cover art = two' amount=250.00", "\"description\":\"Cover art = two\"" },
		{ "create venture name=x attributes.size=2", "\"attributes\":{\"size\":\"2\"}" },
		{ "update venture 3 status=", "PATCH /api/v1/venture/3 {\"status\":\"\"}" },
		{ "bulk ticket 1,2 status=done", "\"status\":\"done\"" },
		{ "delete sale 4", "DELETE /api/v1/sale/4" },
		{ "restore sale 4", "POST /api/v1/sale/4/restore" },
		{ "types", "GET /api/v1/schema" }, { "describe sale", "GET /api/v1/schema/sale" },
		{ "schema sale", "GET /api/v1/schema/sale" },
		{ "act sale 4 refund", "/api/v1/" },
		{ "query 'fetch ticket' organization_id=2", "POST /api/v1/query?organization_id=2" },
		{ "report", "GET /api/v1/reports" },
		{ "report pnl this_quarter venture_id=3", "period=this_quarter&venture_id=3" },
		{ "report pnl venture_id=3", "period=this_month&venture_id=3" },
		{ "report packs deliver 4", "POST /api/v1/report_pack/4/deliver" },
		{ "health", "GET /api/v1/health" }, { "modules", "GET /api/v1/" },
		{ "plugins list", "GET /api/v1/plugins" }, { "federation '{\"action\":\"identity\"}'", "/federation" },
		{ "token mint name=n user=bob expires_in_days=3", "\"expires_in_days\":3" },
		{ "user mfa reset 4", "/users/4/actions/mfa_reset" },
		{ "settings", "GET /api/v1/workflow-settings" }, { "settings list", "GET /api/v1/workflow-settings" },
		{ "settings get a.b organization_id=2", "/a.b?organization_id=2" },
		{ "settings set a.b x=y", "\"value\":\"x=y\"" }, { "settings reset a.b", "\"reset\":true" },
		{ "forge verify 4", "POST /api/v1/forge/4/verify" },
		{ "kb sync 3", "POST /api/v1/kb/3/sync" }, { "kb crossref ticket 4", "/kb/crossref/ticket/4" },
		{ "kb export 3", "format=zip" },
		{ "links ticket 4", "GET /api/v1/links/ticket/4" },
		{ "link ticket 4 ticket 5 kind=blocks note='a b'", "\"note\":\"a b\"" },
		{ "dashboards", "GET /api/v1/dashboards" }, { "dashboard work", "GET /api/v1/dashboards/work" },
		{ "dashboard export work", "/dashboards/work/export" },
		{ "dashboard create factory organization_id=2", "\"organization_id\":2" },
		{ "dashboard templates", "/dashboard-templates" }, { "dashboard kinds", "/widget-kinds" },
		{ "ticket 4 sla", "/tickets/4/sla" }, { "ticket 4 activity", "/activity/ticket/4" },
		{ "ticket 4 macro 'close it'", "\"macro\":\"close it\"" },
		{ "ticket 4 worklog 1.5 'a note'", "\"note\":\"a note\"" }, { "ticket 4 worklog 2", "/worklog" },
		{ "ticket 4 summary", "/tickets/4/summary" }, { "ticket 4 draft 'be kind'", "\"be kind\"" },
		{ "sprints", "GET /api/v1/sprints" }, { "sprint 4", "GET /api/v1/sprints/4" },
		{ "comments list invoice 4", "subject_type=invoice&subject_id=4" },
		{ "comment add invoice 4 'a = b'", "a = b" }, { "comments get 4", "GET /api/v1/comments/4" },
		{ "comments edit 4 'new words'", "PATCH /api/v1/comments/4" },
		{ "comments delete 4", "DELETE /api/v1/comments/4" },
		{ "watch ticket 4", "/watch" }, { "unwatch ticket 4", "/watch" },
		{ "activity ticket 4", "/activity/ticket/4" }, { "activity list mine", "queue=mine" },
		{ "activity complete 4 outcome='went well'", "\"outcome\":\"went well\"" },
		{ "inbox", "GET /api/v1/inbox" }, { "inbox read all", "\"id\":0" },
		{ "incident 4 postmortem", "/incidents/4/postmortem" },
		{ "calendar sync organization_id=2", "/calendar/sync?organization_id=2" },
		{ "calendar show view=week", "view=week" }, { "calendar remind", "/calendar/reminders" },
		{ "roadmap goal_id=2", "/roadmap?goal_id=2" },
		{ "factory actions", "/factory/actions" },
		{ "release deploy 4 5 'went out'", "\"notes\":\"went out\"" },
		{ "release notes 4 customers", "\"audience\":\"customers\"" },
		{ "release changelog 4 --replace", "\"replace\":true" },
		{ "release publish 4 --prerelease", "\"prerelease\":true" },
		{ "environment 4 rollback 'it broke'", "it broke" }, { "milestone 4 forecast", "/milestones/4/forecast" },
		{ "build 4 ticket", "/builds/4/ticket" }, { "webhook test 4", "/webhooks/4/test" },
		{ "lead convert 4 deal=yes", "\"deal\":true" }, { "leads rescore 4", "/leads/4/rescore" },
		{ "deal move 4 5 'a note'", "\"note\":\"a note\"" }, { "deal quote 4", "/deals/4/quote" },
		{ "quote decline 4 reason='too dear'", "\"reason\":\"too dear\"" },
		{ "compose invoice '{\"company_id\":1}'", "/invoices/compose" },
		{ "sales-order ship 4 carrier=x", "/sales_order/4/ship" },
		{ "commerce import", "/commerce/import" }, { "commerce import '{\"organization_id\":1}'", "organization_id" },
		{ "sequence run organization_id=2 --as-of 2026-01-01", "\"as_of\":\"2026-01-01\"" },
		{ "sequence enroll 4 contact_id=9", "/sequence/4/enroll" },
		{ "customers health-sweep limit=2", "?limit=2" }, { "crm activate 4", "/crm_imports/4/activate" },
		{ "dedupe scan kind=company", "/duplicate_candidate" }, { "dedupe dismiss 4", "/duplicate_candidate" },
		{ "mail list state=uncertain", "GET /api/v1/mail_message?state=uncertain" },
		{ "mail sync account_id=2", "/mail_accounts/2/sync" }, { "mail retry 4", "/mail_messages/4/retry" },
		{ "mail send to=a@example.org subject=s body='x y'", "\"text_body\":\"x y\"" },
		{ "mail preview invoice 4", "/mail/preview/invoice/4" },
		{ "invoice checkout 4", "/invoices/4/checkout" }, { "bill pay 4 date=2026-01-01", "/vendor_bill/4/pay" },
		{ "bill pay-bulk 1,2 adapter=transfer", "\"adapter\":\"transfer\"" },
		{ "purchase receive 4 note=x", "/purchase_order/4/receive" },
		{ "supplier invite company_id=1 email=a@example.org", "/supplier_portal/invite" },
		{ "supplier revoke 4", "/supplier_portal_access/4" }, { "claim pay 4", "/expense_claim/4/pay" },
		{ "capture ingest name=x", "POST /api/v1/capture" }, { "capture reject 4 reason=x", "/capture/4/reject" },
		{ "payroll import name=x", "/payroll/import" }, { "payroll reverse 4", "/payroll_run/4/reverse" },
		{ "billing start company_id=1 plan_price_id=2", "/billing/start" },
		{ "billing change 4 plan_price=2", "/customer_subscriptions/4/change" },
		{ "billing renew --dry-run", "/billing/renew-sweep" }, { "billing dunning", "/billing/dunning-sweep" },
		{ "billing usage 4 quantity=3", "\"quantity\":3" },
		{ "recurring run organization_id=2 --dry-run", "/recurring_schedule/0/actions/run" },
		{ "collections run", "/collection_policy/0/actions/run" },
		{ "batch expense format=csv payload='a,b'", "/expense/0/actions/batch_create" },
		{ "dunning sweep organization_id=2", "\"organization_id\":2" },
		{ "printers", "GET /api/v1/printers" }, { "printers status desk", "/printers/desk/status" },
		{ "print payment 4 desk", "/" },
		{ "accounting", "/accounting/home" }, { "journal post 4", "/journals/4/post" },
		{ "post backfill --dry-run", "\"dry_run\":true" }, { "equity draw 100 memo='for me'", "\"memo\":\"for me\"" },
		{ "group trial last_month", "period=last_month&report=consolidated_trial_balance" },
		{ "budget forecast 2026-01", "period=2026-01&kind=forecast" },
		{ "asset dispose 4 proceeds=100", "\"disposal_proceeds\":\"100\"" },
		{ "assets run-tax-period 2026-01 organization_id=1", "/assets/run-tax-period" },
		{ "fields define record_type=ticket name=x", "/accounting_custom_field" },
		{ "close open period=2026-01", "/close/open" }, { "close pack 4", "GET /api/v1/close/4/pack" },
		{ "close sign 4 by=me", "/close/4/sign" },
		{ "bank match AUTO 4", "/bank_statements/4/auto" }, { "bank import 4 '{\"a\":\"b=c\"}'", "b=c" },
		{ "bankfeed sync 4 {}", "/bankfeed/4/sync" }, { "reconcile auto dry_run=true", "/reconciliation/auto" },
		{ "tax-filing prepare period=2026", "/tax-filings/prepare" }, { "tax-filing submit 4 by=me", "/tax-filings/4/submit" },
		{ "contractor-tax export 4", "/contractor-tax/4/export" },
		{ "sales-tax export period=2026-Q1", "?period=2026-Q1" },
		{ "cutover template accounts", "/template/accounts" }, { "cutover csv source=x cutoff=2026-01-01", "\"source\":\"x\"" },
		{ "books import 4", "/books_imports/4/import" }, { "backup run 4 as_of=2026-01-01", "/backup_schedule/4" },
		{ "backup restore-drill run_id=4", "\"run_id\":4" },
		{ "feeds due", "/feeds/due" }, { "market quote 4 basis=min", "/market/quote" },
		{ "accounts attention", "/accounts" }, { "arbitrage plan", "/arbitrage/plan" }
	};
	guint i;

	(void)data;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		guint before = fixture->requests;
		gint status = run_client(fixture, cases[i].line);

		if ((2 == status) || (before == fixture->requests) ||
		    (NULL == strstr(fixture->asked, cases[i].asked)))
			g_error("venturectl %s: exit %d, asked \"%s\", want \"%s\"", cases[i].line, status,
			        (before == fixture->requests) ? "nothing" : fixture->asked, cases[i].asked);
	}
}

int
main(
	int	  argc,
	char	**argv
){
	g_autofree gchar *directory = NULL;
	g_autofree gchar *parent = NULL;
	g_autofree gchar *path = NULL;

	g_test_init(&argc, &argv, NULL);
	directory = g_path_get_dirname(argv[0]);
	parent = g_path_get_dirname(directory);
	client_path = path = g_build_filename(parent, "venturectl", NULL);

	g_test_add("/cli-arguments/documented-flags", Fixture, NULL, fixture_set_up,
	           test_documented_flags, fixture_tear_down);
	g_test_add("/cli-arguments/stray-arguments-are-refused", Fixture, NULL, fixture_set_up,
	           test_stray_arguments_are_refused, fixture_tear_down);
	g_test_add("/cli-arguments/documented-words-are-sent", Fixture, NULL, fixture_set_up,
	           test_documented_words_are_sent, fixture_tear_down);

	return g_test_run();
}
