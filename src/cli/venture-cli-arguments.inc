/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * venture-cli-arguments.inc - what each venturectl command may be given
 *
 * An argument a command does not read is a mistake, and a client that drops
 * it and exits 0 says the opposite: `update invoice 5 status sent` used to
 * send an empty change and report success, and `list sale status=sent
 * --state open` listed as if the flag had been understood. So before a
 * command runs, main() holds its arguments against this table: how many
 * words it takes, whether name=value pairs may follow them, and which of the
 * one-command flags are its own. Anything else is a usage error, before a
 * request is made.
 *
 * Every command has a row, and one without is not a command: a new command
 * cannot forget to say what it takes. A command that reads its arguments
 * strictly itself says CLI_OWN_CHECK and names only its flags.
 */

/* The command refuses what it does not know by itself. */
#define CLI_OWN_CHECK (-1)

typedef struct
{
	const gchar	*command;	/* the first word */
	const gchar	*action;	/* the word at @action_at, or NULL for any */
	gint		 action_at;
	gint		 words;		/* the most plain words, the command's included */
	gboolean	 pairs;		/* name=value arguments may follow them */
	const gchar	*flags;		/* its one-command flags, space separated;
					 * a trailing "=" for one that takes a value */
} VentureCliShape;

/* The first row that fits is the command's: an action's before the rest. */
static const VentureCliShape venture_cli_shapes[] = {
	{ "list",		NULL,		0, 2, TRUE,  "" },
	{ "get",		NULL,		0, 3, FALSE, "" },
	{ "create",		NULL,		0, 2, TRUE,  "" },
	{ "update",		NULL,		0, 3, TRUE,  "" },
	{ "delete",		NULL,		0, 3, FALSE, "" },
	{ "restore",		NULL,		0, 3, FALSE, "" },
	{ "bulk",		NULL,		0, 3, TRUE,  "delete" },
	{ "act",		NULL,		0, CLI_OWN_CHECK, TRUE, "" },
	{ "types",		NULL,		0, 2, FALSE, "" },
	{ "schema",		NULL,		0, 2, FALSE, "" },
	{ "describe",		NULL,		0, 2, FALSE, "" },
	{ "query",		NULL,		0, CLI_OWN_CHECK, TRUE, "" },
	{ "report",		NULL,		0, CLI_OWN_CHECK, TRUE, "" },
	{ "health",		NULL,		0, 1, FALSE, "" },
	{ "modules",		NULL,		0, 1, FALSE, "" },
	{ "mcp",		NULL,		0, 1, FALSE, "" },
	{ "docs",		NULL,		0, CLI_OWN_CHECK, TRUE, "" },
	{ "plugins",		NULL,		0, CLI_OWN_CHECK, FALSE, "" },
	{ "token",		NULL,		0, CLI_OWN_CHECK, TRUE, "" },
	{ "user",		NULL,		0, 4, FALSE, "" },
	{ "settings",		NULL,		0, CLI_OWN_CHECK, TRUE, "" },
	{ "federation",		NULL,		0, CLI_OWN_CHECK, FALSE, "" },
	{ "forge",		NULL,		0, 3, FALSE, "" },

	/* Knowledge, links and dashboards. */
	{ "kb",			"search",	1, 3, FALSE, "kb= limit=" },
	{ "kb",			"sync",		1, 3, FALSE, "" },
	{ "kb",			"reindex",	1, 3, FALSE, "force" },
	{ "kb",			"export",	1, 3, FALSE, "format=" },
	{ "kb",			"crossref",	1, 4, FALSE, "" },
	{ "kb",			"article",	1, 4, FALSE, "kb=" },
	{ "kb",			NULL,		0, 2, FALSE, "" },
	{ "links",		NULL,		0, 3, FALSE, "" },
	{ "link",		NULL,		0, CLI_OWN_CHECK, TRUE, "" },
	{ "dashboards",		NULL,		0, 1, FALSE, "" },
	{ "dashboard",		"create",	1, CLI_OWN_CHECK, TRUE, "" },
	{ "dashboard",		"import",	1, CLI_OWN_CHECK, TRUE, "" },
	{ "dashboard",		"export",	1, 3, FALSE, "" },
	{ "dashboard",		NULL,		0, 2, FALSE, "" },

	/* The desk. */
	{ "ticket",		"macro",	2, 4, FALSE, "" },
	{ "ticket",		"draft",	2, 4, FALSE, "" },
	{ "ticket",		"worklog",	2, 5, FALSE, "" },
	{ "ticket",		"triage",	2, 3, FALSE, "apply" },
	{ "ticket",		NULL,		0, 3, FALSE, "" },
	{ "sprints",		NULL,		0, 2, FALSE, "" },
	{ "sprint",		NULL,		0, 2, FALSE, "" },
	{ "comments",		"list",		1, 4, FALSE, "" },
	{ "comments",		"add",		1, 5, FALSE, "" },
	{ "comments",		"reply",	1, 4, FALSE, "" },
	{ "comments",		"edit",		1, 4, FALSE, "" },
	{ "comments",		"help",		1, 2, FALSE, "" },
	{ "comments",		NULL,		0, 3, FALSE, "" },
	{ "watch",		NULL,		0, 3, FALSE, "" },
	{ "unwatch",		NULL,		0, 3, FALSE, "" },
	{ "activity",		"complete",	1, 3, TRUE,  "" },
	{ "activity",		NULL,		0, 3, FALSE, "" },
	{ "inbox",		"read",		1, 3, FALSE, "" },
	{ "inbox",		NULL,		0, 1, FALSE, "all" },
	{ "incident",		NULL,		0, 3, FALSE, "" },
	{ "support",		NULL,		0, CLI_OWN_CHECK, TRUE, "from= to= sort=" },
	{ "calendar",		"sync",		1, 2, TRUE,  "" },
	{ "calendar",		NULL,		0, CLI_OWN_CHECK, TRUE, "" },
	{ "roadmap",		NULL,		0, CLI_OWN_CHECK, TRUE, "" },

	/* The factory. */
	{ "factory",		NULL,		0, 2, FALSE, "" },
	{ "release",		"readiness",	1, 3, FALSE, "" },
	{ "release",		"deploy",	1, 5, FALSE, "" },
	{ "release",		"notes",	1, 4, FALSE, "" },
	{ "release",		NULL,		0, CLI_OWN_CHECK, FALSE, "" },
	{ "environment",	NULL,		0, 4, FALSE, "" },
	{ "milestone",		NULL,		0, 3, FALSE, "" },
	{ "build",		NULL,		0, 3, FALSE, "" },
	{ "runs",		NULL,		0, 1, FALSE, "state=" },
	{ "budgets",		NULL,		0, 1, FALSE, "" },
	{ "webhooks",		NULL,		0, 1, FALSE, "" },
	{ "webhook",		NULL,		0, 3, FALSE, "" },

	/* Selling. */
	{ "lead",		NULL,		0, CLI_OWN_CHECK, TRUE, "" },
	{ "leads",		NULL,		0, CLI_OWN_CHECK, TRUE, "" },
	{ "deal",		NULL,		0, 5, FALSE, "" },
	{ "quote",		NULL,		0, CLI_OWN_CHECK, TRUE, "" },
	{ "compose",		NULL,		0, 3, FALSE, "" },
	{ "sales-order",	NULL,		0, 3, TRUE,  "" },
	{ "commerce",		NULL,		0, 3, FALSE, "" },
	{ "sequence",		"run",		1, 2, TRUE,  "" },
	{ "sequence",		"enroll",	1, 3, TRUE,  "" },
	{ "sequence",		NULL,		0, 3, FALSE, "" },
	{ "customers",		NULL,		0, CLI_OWN_CHECK, TRUE, "" },
	{ "crm",		NULL,		0, CLI_OWN_CHECK, FALSE, "" },
	{ "dedupe",		"scan",		1, 2, TRUE,  "" },
	{ "dedupe",		NULL,		0, 3, TRUE,  "" },
	{ "mail",		"retry",	1, 3, TRUE,  "" },
	{ "mail",		"send",		1, 2, TRUE,  "html=" },
	{ "mail",		"deliver",	1, 2, TRUE,  "limit=" },
	{ "mail",		"preview",	1, CLI_OWN_CHECK, FALSE, "" },
	{ "mail",		"contact",	1, CLI_OWN_CHECK, FALSE, "" },
	{ "mail",		"dismiss",	1, CLI_OWN_CHECK, FALSE, "" },
	{ "mail",		NULL,		0, 2, TRUE,  "" },

	/* Money in and out. */
	{ "invoice",		NULL,		0, CLI_OWN_CHECK, FALSE, "" },
	{ "bill",		NULL,		0, 3, TRUE,  "" },
	{ "purchase",		NULL,		0, 3, TRUE,  "" },
	{ "supplier",		"invite",	1, 2, TRUE,  "" },
	{ "supplier",		NULL,		0, 3, FALSE, "" },
	{ "claim",		NULL,		0, 3, TRUE,  "" },
	{ "capture",		"ingest",	1, 2, TRUE,  "" },
	{ "capture",		NULL,		0, 3, TRUE,  "" },
	{ "payroll",		"import",	1, 2, TRUE,  "" },
	{ "payroll",		NULL,		0, 3, TRUE,  "" },
	{ "billing",		"start",	1, 2, TRUE,  "" },
	{ "billing",		"dunning",	1, 2, TRUE,  "" },
	{ "billing",		NULL,		0, 3, TRUE,  "" },
	{ "recurring",		NULL,		0, CLI_OWN_CHECK, TRUE, "" },
	{ "collections",	NULL,		0, CLI_OWN_CHECK, TRUE, "" },
	{ "batch",		NULL,		0, 2, TRUE,  "" },
	{ "dunning",		NULL,		0, 2, TRUE,  "" },
	{ "money",		NULL,		0, 2, FALSE, "from= to= kind=" },
	{ "print",		NULL,		0, CLI_OWN_CHECK, FALSE, "" },
	{ "printers",		NULL,		0, CLI_OWN_CHECK, FALSE, "" },

	/* The books. */
	{ "accounting",		NULL,		0, 1, FALSE, "" },
	{ "journal",		NULL,		0, CLI_OWN_CHECK, FALSE, "" },
	{ "post",		NULL,		0, CLI_OWN_CHECK, TRUE, "" },
	{ "equity",		NULL,		0, 3, TRUE,  "" },
	{ "group",		NULL,		0, 3, FALSE, "" },
	{ "budget",		NULL,		0, 3, FALSE, "" },
	{ "asset",		NULL,		0, 3, TRUE,  "" },
	{ "assets",		NULL,		0, 3, TRUE,  "dry-run" },
	{ "fields",		NULL,		0, 2, TRUE,  "" },
	{ "close",		"open",		1, 2, TRUE,  "" },
	{ "close",		"pack",		1, 3, FALSE, "" },
	{ "close",		NULL,		0, 3, TRUE,  "" },
	{ "bank",		NULL,		0, 4, FALSE, "" },
	{ "bankfeed",		NULL,		0, 4, FALSE, "" },
	{ "reconcile",		"suggest",	1, CLI_OWN_CHECK, FALSE, "matcher= threshold=" },
	{ "reconcile",		NULL,		0, CLI_OWN_CHECK, TRUE, "" },
	{ "tax-filing",		"prepare",	1, 2, TRUE,  "" },
	{ "tax-filing",		NULL,		0, 3, TRUE,  "" },
	{ "contractor-tax",	"prepare",	1, 2, TRUE,  "" },
	{ "contractor-tax",	"export",	1, 3, FALSE, "" },
	{ "contractor-tax",	NULL,		0, 3, TRUE,  "" },
	{ "sales-tax",		NULL,		0, CLI_OWN_CHECK, TRUE, "" },
	{ "cutover",		"csv",		1, 2, TRUE,  "" },
	{ "cutover",		NULL,		0, 3, FALSE, "" },
	{ "books",		NULL,		0, CLI_OWN_CHECK, TRUE, "" },
	{ "backup",		"restore-drill", 1, 2, TRUE,  "" },
	{ "backup",		NULL,		0, 3, TRUE,  "" },

	/* Trading. */
	{ "feeds",		NULL,		0, CLI_OWN_CHECK, TRUE, "" },
	{ "market",		"help",		1, 2, FALSE, "" },
	{ "market",		NULL,		0, CLI_OWN_CHECK, TRUE, "" },
	{ "accounts",		"help",		1, 2, FALSE, "" },
	{ "accounts",		NULL,		0, CLI_OWN_CHECK, TRUE, "" },
	{ "arbitrage",		"help",		1, 2, FALSE, "" },
	{ "arbitrage",		NULL,		0, CLI_OWN_CHECK, TRUE, "" }
};

/* The row @args fall under, or NULL when there is no such command. */
static const VentureCliShape *
venture_cli_shape_of(gchar **args)
{
	const gchar *command = args[0];
	guint i;

	/* `comment` is the same command, for whoever types it that way. */
	if (0 == g_strcmp0(command, "comment"))
		command = "comments";

	for (i = 0; i < G_N_ELEMENTS(venture_cli_shapes); i++)
	{
		const VentureCliShape *shape = &venture_cli_shapes[i];

		if (0 != g_strcmp0(command, shape->command))
			continue;

		if ((NULL == shape->action) ||
		    (((gint)g_strv_length(args) > shape->action_at) &&
		     (0 == g_strcmp0(args[shape->action_at], shape->action))))
			return shape;
	}

	return NULL;
}

/* Whether @flag (without its dashes) is one of @shape's, and if it takes a
 * value. */
static gboolean
venture_cli_shape_has_flag(
	const VentureCliShape	*shape,
	const gchar		*flag,
	gboolean		*out_takes_value
){
	g_auto(GStrv) flags = g_strsplit(shape->flags, " ", -1);
	guint i;

	for (i = 0; NULL != flags[i]; i++)
	{
		gboolean value = g_str_has_suffix(flags[i], "=");

		if (value)
			flags[i][strlen(flags[i]) - 1] = '\0';

		if (('\0' != flags[i][0]) && (0 == g_strcmp0(flags[i], flag)))
		{
			if (NULL != out_takes_value)
				*out_takes_value = value;

			return TRUE;
		}
	}

	return FALSE;
}

/*
 * Refuses a flag the command does not read, naming the ones that do. Such a
 * flag used to be ignored: `runs` never looked at --kind, so a filter
 * somebody relied on was not there.
 */
static gboolean
venture_cli_check_flag(
	const VentureCliShape	 *shape,
	const gchar		 *flag,
	GError			**error
){
	g_autoptr(GString) owners = NULL;
	guint i;

	if (venture_cli_shape_has_flag(shape, flag, NULL))
		return TRUE;

	owners = g_string_new(NULL);

	for (i = 0; i < G_N_ELEMENTS(venture_cli_shapes); i++)
	{
		const VentureCliShape *owner = &venture_cli_shapes[i];

		if (!venture_cli_shape_has_flag(owner, flag, NULL))
			continue;

		g_string_append_printf(owners, "%s%s%s%s", (owners->len > 0) ? ", " : "", owner->command,
		                       (NULL != owner->action) ? " " : "",
		                       (NULL != owner->action) ? owner->action : "");
	}

	g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
	            "--%s means nothing here; it belongs to %s", flag, owners->str);
	return FALSE;
}

/*
 * Holds @args against @shape: no more plain words than the command takes,
 * and after them only name=value, when it takes those at all. The command's
 * own flags may stand among them (`kb search -- WORDS --kb SLUG`, how they
 * had to be spelt once).
 */
static gboolean
venture_cli_check_args(
	const VentureCliShape	 *shape,
	gchar			**args,
	GError			**error
){
	gint words = 0;
	guint i;

	if (CLI_OWN_CHECK == shape->words)
		return TRUE;

	for (i = 0; NULL != args[i]; i++)
	{
		gboolean takes_value = FALSE;
		const gchar *equals;

		if (g_str_has_prefix(args[i], "--") &&
		    venture_cli_shape_has_flag(shape, args[i] + 2, &takes_value))
		{
			if (takes_value && (NULL == args[++i]))
			{
				g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
				            "%s needs a value", args[i - 1]);
				return FALSE;
			}

			continue;
		}

		if (words < shape->words)
		{
			words++;
			continue;
		}

		equals = strchr(args[i], '=');

		if (!shape->pairs)
		{
			g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
			            "%s%s%s does not take \"%s\"; nothing was sent. Quote a value that "
			            "has spaces in it. venturectl --help lists what each command takes",
			            shape->command, (NULL != shape->action) ? " " : "",
			            (NULL != shape->action) ? shape->action : "", args[i]);
			return FALSE;
		}

		if ((NULL == equals) || (equals == args[i]) || ('-' == args[i][0]))
		{
			g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
			            "\"%s\" is not name=value; nothing was sent. Quote a value that has "
			            "spaces in it, as name='two words'", args[i]);
			return FALSE;
		}
	}

	return TRUE;
}

/* Appends --@flag, and @value when it has one, to @args: the commands read
 * their own flags from the end of their arguments. */
static void
venture_cli_append_flag(
	gchar		***args,
	const gchar	  *flag,
	const gchar	  *value
){
	g_autoptr(GStrvBuilder) builder = g_strv_builder_new();
	g_autofree gchar *spelt = g_strconcat("--", flag, NULL);

	g_strv_builder_addv(builder, (const gchar **)*args);
	g_strv_builder_add(builder, spelt);

	if (NULL != value)
		g_strv_builder_add(builder, value);

	g_strfreev(*args);
	*args = g_strv_builder_end(builder);
}
