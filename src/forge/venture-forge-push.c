/*
 * venture-forge-push.c - Pushed commits that name tickets (VENTURE #649)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A team that tracks its code work in VENTURE tickets, not in forge
 * issues, closed every ticket by hand: the forge webhook dropped every push.
 * For a repository that opts in (`close-tickets-on-push`), a push records
 * each commit on every ticket its message names, and a closing keyword on
 * a closing branch closes the ticket.
 *
 * The reference is the organization's prefix and the ticket's number,
 * "T-12" by default. A bare "#12" stays the forge's own issue number, so
 * the two never clash. Only the repository's own organization's tickets
 * are touched: a number is a ticket id, and ids are global, so a reference
 * to another organization's ticket must do nothing at all.
 */

#include "venture.h"

#include <string.h>

/* A ticket number past this many digits is not a ticket number. */
#define FORGE_PUSH_MAX_DIGITS 15

/* The object member @name of @object, or NULL when absent or not one. */
static JsonObject *
push_object_member(
	JsonObject	*object,
	const gchar	*name
){
	JsonNode *node;

	if ((NULL == object) || !json_object_has_member(object, name))
		return NULL;
	node = json_object_get_member(object, name);
	return JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : NULL;
}

/* --- Reading a message ---------------------------------------------------- */

/* Whether @c is part of a word, for telling "T-12" from "XT-12" or "T-12a". */
static gboolean
push_word_char(gchar c)
{
	return g_ascii_isalnum(c) || '_' == c;
}

/* Whether @word (lower case, @length bytes) is one of @keywords. */
static gboolean
push_is_keyword(
	const gchar		*word,
	gsize			 length,
	gchar *const		*keywords
){
	guint i;

	for (i = 0; NULL != keywords[i]; i++)
		if ((strlen(keywords[i]) == length) &&
		    (0 == strncmp(keywords[i], word, length)))
			return TRUE;
	return FALSE;
}

/*
 * The word just before position @at in @text, skipping a colon and spaces:
 * "Closes T-1", "fix: T-1", "Resolved:T-1". Returns its start and length.
 */
static gboolean
push_word_before(
	const gchar	*text,
	gsize		 at,
	gsize		*out_start,
	gsize		*out_length
){
	gsize end = at;
	gsize start;

	while ((end > 0) && ((' ' == text[end - 1]) || ('\t' == text[end - 1]) ||
	                     (':' == text[end - 1])))
		end--;
	start = end;
	while ((start > 0) && g_ascii_isalpha(text[start - 1]))
		start--;
	if (start == end)
		return FALSE;
	*out_start = start;
	*out_length = end - start;
	return TRUE;
}

GArray *
venture_forge_push_references(
	const gchar	*message,
	const gchar	*prefix,
	const gchar	*keywords
){
	GArray *found = g_array_new(FALSE, FALSE, sizeof(VentureForgePushReference));
	g_autofree gchar *text = NULL;
	g_autofree gchar *needle = NULL;
	g_auto(GStrv) words = NULL;
	gsize needle_length;
	const gchar *cursor;
	guint i;

	if (venture_string_is_empty(message))
		return found;

	/* Everything is compared in lower case: "Closes t-12" closes T-12. */
	text = g_ascii_strdown(message, -1);
	needle = g_ascii_strdown(venture_string_is_empty(prefix)
		? VENTURE_FORGE_PUSH_DEFAULT_PREFIX : prefix, -1);
	needle_length = strlen(needle);
	words = g_strsplit(venture_string_is_empty(keywords)
		? VENTURE_FORGE_PUSH_DEFAULT_KEYWORDS : keywords, ",", -1);
	for (i = 0; NULL != words[i]; i++)
	{
		gchar *lower = g_ascii_strdown(g_strstrip(words[i]), -1);

		g_free(words[i]);
		words[i] = lower;
	}

	for (cursor = strstr(text, needle); NULL != cursor;
	     cursor = strstr(cursor + 1, needle))
	{
		gsize at = (gsize)(cursor - text);
		const gchar *digits = cursor + needle_length;
		gsize n = 0;
		gsize word_start;
		gsize word_length;
		gint64 ticket_id;
		gboolean closes = FALSE;
		gboolean merged = FALSE;
		guint j;

		/* The prefix stands on its own: not the tail of a longer word. */
		if ((at > 0) && push_word_char(text[at - 1]) && push_word_char(needle[0]))
			continue;
		while (g_ascii_isdigit(digits[n]))
			n++;
		/* A number, and nothing after it that would make it a word. */
		if ((0 == n) || (n > FORGE_PUSH_MAX_DIGITS) || push_word_char(digits[n]))
			continue;
		ticket_id = g_ascii_strtoll(digits, NULL, 10);
		if (ticket_id <= 0)
			continue;
		if (push_word_before(text, at, &word_start, &word_length))
			closes = push_is_keyword(text + word_start, word_length, words);

		/* A ticket named twice is one reference; either can close it. */
		for (j = 0; j < found->len; j++)
		{
			VentureForgePushReference *seen = &g_array_index(found, VentureForgePushReference, j);

			if (seen->ticket_id == ticket_id)
			{
				seen->closes = seen->closes || closes;
				merged = TRUE;
				break;
			}
		}
		if (!merged)
		{
			VentureForgePushReference reference;

			reference.ticket_id = ticket_id;
			reference.closes = closes;
			g_array_append_val(found, reference);
		}
	}
	return found;
}

/* --- Applying a push ------------------------------------------------------ */

/* Whether @branch is one of the comma-separated @list. */
static gboolean
push_branch_listed(
	const gchar	*list,
	const gchar	*branch
){
	g_auto(GStrv) names = g_strsplit(list, ",", -1);
	guint i;

	for (i = 0; NULL != names[i]; i++)
		if (0 == g_strcmp0(g_strstrip(names[i]), branch))
			return TRUE;
	return FALSE;
}

/* Whether a push to @branch may close tickets: the repository's own
 * list, else its default branch, else the default the forge reports. */
static gboolean
push_branch_closes(
	VentureForgeRepo	*repo,
	JsonObject		*repository,
	const gchar		*branch
){
	g_autofree gchar *listed = NULL;
	g_autofree gchar *default_branch = NULL;

	g_object_get(repo, "closing-branches", &listed, "default-branch", &default_branch, NULL);
	if (!venture_string_is_empty(listed))
		return push_branch_listed(listed, branch);
	if (!venture_string_is_empty(default_branch))
		return 0 == g_strcmp0(default_branch, branch);
	if (NULL != repository)
		return 0 == g_strcmp0(venture_json_object_get_string(repository, "default_branch", NULL), branch);
	return FALSE;
}

/*
 * The commit already recorded on @ticket_id from @repo_id, or NULL -- with
 * no error when there is none. A deleted record counts: whoever deleted it
 * did not ask for the next delivery to put it back.
 */
static VentureEntity *
push_commit_recorded(
	VentureDatabase	 *database,
	gint64		  ticket_id,
	gint64		  repo_id,
	const gchar	 *sha,
	GError		**error
){
	g_autoptr(VentureQuery) query = venture_query_new(VENTURE_TYPE_TICKET_COMMIT);

	venture_query_add_filter_int(query, "ticket-id", VENTURE_FILTER_OP_EQ, ticket_id, NULL);
	venture_query_add_filter_int(query, "repo-id", VENTURE_FILTER_OP_EQ, repo_id, NULL);
	venture_query_add_filter_string(query, "sha", VENTURE_FILTER_OP_EQ, sha, NULL);
	venture_query_set_include_deleted(query, TRUE);
	return venture_database_find_one(database, query, error);
}

/* The first line of a commit message, bounded. */
static gchar *
push_summary(const gchar *message)
{
	const gchar *end;
	gsize length;

	if (NULL == message)
		return g_strdup("");
	end = strchr(message, '\n');
	length = (NULL != end) ? (gsize)(end - message) : strlen(message);
	if (length > 0 && '\r' == message[length - 1])
		length--;
	return g_utf8_make_valid(message, (gssize)MIN(length, 400));
}

/* Who wrote the commit, as the forge names them. */
static const gchar *
push_author(JsonObject *commit)
{
	JsonObject *author = push_object_member(commit, "author");

	if (NULL == author)
		return "";
	if (!venture_string_is_empty(venture_json_object_get_string(author, "username", NULL)))
		return venture_json_object_get_string(author, "username", "");
	return venture_json_object_get_string(author, "name", "");
}

/*
 * One reference of one commit: record it on the ticket and, if it closes on
 * this branch, close the ticket.
 */
static gboolean
push_apply_reference(
	VentureDatabase			 *database,
	const VentureActor		 *actor,
	VentureForgeRepo		 *repo,
	JsonObject			 *commit,
	const gchar			 *branch,
	gboolean			  closing_branch,
	const gchar			 *delivery_id,
	const VentureForgePushReference	 *reference,
	VentureForgePushResult		 *result,
	GError				**error
){
	g_autoptr(VentureEntity) ticket = NULL;
	g_autoptr(VentureTicketCommit) record = NULL;
	g_autoptr(VentureEntity) recorded = NULL;
	g_autoptr(GError) local = NULL;
	g_autofree gchar *summary = NULL;
	const gchar *sha = venture_json_object_get_string(commit, "id", "");
	gint64 organization = venture_entity_get_organization_id(VENTURE_ENTITY(repo));
	gint64 repo_id = venture_entity_get_id(VENTURE_ENTITY(repo));
	gboolean closes = reference->closes && closing_branch;
	VentureTicketStatus status = VENTURE_TICKET_STATUS_TRIAGE;

	ticket = venture_database_get(database, VENTURE_TYPE_TICKET, reference->ticket_id, &local);
	if (NULL != local && !g_error_matches(local, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND))
	{
		g_propagate_error(error, g_steal_pointer(&local));
		return FALSE;
	}

	/* No such ticket, or another organization's: nothing happens, and
	 * nothing tells the pusher which it was. */
	if ((NULL == ticket) || (venture_entity_get_organization_id(ticket) != organization))
	{
		result->ignored++;
		return TRUE;
	}

	recorded = push_commit_recorded(database, reference->ticket_id, repo_id, sha, &local);
	if (NULL != local)
	{
		g_propagate_error(error, g_steal_pointer(&local));
		return FALSE;
	}
	if (NULL != recorded)
	{
		gboolean closed_already = FALSE;

		/*
		 * Already recorded: a redelivery, or the same commit pushed to a
		 * second branch. It never links again, and never closes twice --
		 * a ticket somebody reopened since stays open.
		 *
		 * The one thing left to do is the close the first delivery could
		 * not make: the commit arrived on a feature branch, which only
		 * links, and is now on a branch that closes. The record is
		 * marked as having closed, so the delivery after this one is a
		 * repeat like any other.
		 */
		g_object_get(recorded, "closes", &closed_already, NULL);
		if (!closes || closed_already || venture_entity_is_deleted(recorded))
		{
			result->ignored++;
			return TRUE;
		}
		g_object_set(recorded, "closes", TRUE, "branch", branch,
		             "delivery-id", (NULL != delivery_id) ? delivery_id : "", NULL);
		if (!venture_database_save(database, recorded, actor, error))
			return FALSE;
	}
	else
	{
		summary = push_summary(venture_json_object_get_string(commit, "message", ""));
		record = venture_ticket_commit_new();
		venture_entity_set_organization_id(VENTURE_ENTITY(record), organization);
		g_object_set(record, "ticket-id", reference->ticket_id, "repo-id", repo_id,
		             "sha", sha, "branch", branch,
		             "url", venture_json_object_get_string(commit, "url", ""),
		             "summary", summary, "author", push_author(commit),
		             "closes", closes,
		             "delivery-id", (NULL != delivery_id) ? delivery_id : "", NULL);
		if (!venture_database_save(database, VENTURE_ENTITY(record), actor, error))
			return FALSE;
		result->linked++;
	}

	/* A closed ticket stays as it is: done is done, and cancelled is a
	 * decision somebody made that a commit does not overturn. */
	g_object_get(ticket, "status", &status, NULL);
	if (!closes || (VENTURE_TICKET_STATUS_DONE == status) ||
	    (VENTURE_TICKET_STATUS_CANCELLED == status))
		return TRUE;
	g_object_set(ticket, "status", VENTURE_TICKET_STATUS_DONE, NULL);
	if (!venture_database_save(database, ticket, actor, error))
		return FALSE;
	result->closed++;
	return TRUE;
}

gboolean
venture_forge_push_apply(
	VentureContext		 *context,
	VentureForgeRepo	 *repo,
	JsonNode		 *payload,
	const gchar		 *delivery_id,
	VentureForgePushResult	 *result,
	GError			**error
){
	VentureDatabase *database;
	g_autoptr(VentureEntity) organization = NULL;
	g_autofree gchar *prefix = NULL;
	g_autofree gchar *keywords = NULL;
	VentureForgePushResult counts = { 0, 0, 0 };
	VentureActor actor;
	JsonObject *root;
	JsonObject *repository;
	JsonArray *commits;
	const gchar *ref;
	const gchar *branch;
	gboolean closing_branch;
	guint i;

	g_return_val_if_fail(VENTURE_IS_CONTEXT(context), FALSE);
	g_return_val_if_fail(VENTURE_IS_FORGE_REPO(repo), FALSE);

	if (NULL != result)
		*result = counts;
	if ((NULL == payload) || !JSON_NODE_HOLDS_OBJECT(payload))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_INVALID_ARGUMENT,
		                    "A push delivery is a JSON object");
		return FALSE;
	}
	root = json_node_get_object(payload);
	ref = venture_json_object_get_string(root, "ref", "");

	/* A tag push names no branch and closes nothing. */
	if (!g_str_has_prefix(ref, "refs/heads/"))
		return TRUE;
	branch = ref + strlen("refs/heads/");
	repository = push_object_member(root, "repository");
	commits = json_object_has_member(root, "commits") &&
	          JSON_NODE_HOLDS_ARRAY(json_object_get_member(root, "commits"))
		? json_object_get_array_member(root, "commits") : NULL;
	if ((NULL == commits) || (0 == json_array_get_length(commits)))
		return TRUE;
	closing_branch = push_branch_closes(repo, repository, branch);

	database = venture_context_get_database(context);
	organization = venture_database_get(database, VENTURE_TYPE_ORGANIZATION,
		venture_entity_get_organization_id(VENTURE_ENTITY(repo)), NULL);
	if (NULL != organization)
		g_object_get(organization, "forge-ticket-prefix", &prefix,
		             "forge-closing-keywords", &keywords, NULL);

	/* Attributed to the forge automation, as an issue the forge raised is. */
	actor.kind = VENTURE_ACTOR_KIND_AUTOMATION;
	actor.name = "forge";
	actor.prompt = NULL;
	actor.request_id = NULL;
	actor.approved_by = NULL;

	if (!venture_database_begin(database, error))
		return FALSE;
	for (i = 0; i < json_array_get_length(commits); i++)
	{
		JsonNode *node = json_array_get_element(commits, i);
		JsonObject *commit;
		g_autoptr(GArray) references = NULL;
		guint j;

		if ((NULL == node) || !JSON_NODE_HOLDS_OBJECT(node))
			continue;
		commit = json_node_get_object(node);
		if (venture_string_is_empty(venture_json_object_get_string(commit, "id", NULL)))
			continue;
		references = venture_forge_push_references(
			venture_json_object_get_string(commit, "message", ""), prefix, keywords);
		for (j = 0; j < references->len; j++)
			if (!push_apply_reference(database, &actor, repo, commit, branch,
			                          closing_branch, delivery_id,
			                          &g_array_index(references, VentureForgePushReference, j),
			                          &counts, error))
			{
				venture_database_rollback(database);
				return FALSE;
			}
	}
	if (!venture_database_commit(database, error))
		return FALSE;
	if (NULL != result)
		*result = counts;
	return TRUE;
}

/* --- The settings --------------------------------------------------------- */

/* A prefix is short, has a letter in it, and is letters, digits, - or _:
 * never "#", which is the forge's own issue number. */
static gboolean
push_prefix_valid(const gchar *value, GError **error)
{
	gboolean letter = FALSE;
	const gchar *p;

	if ((NULL == value) || ('\0' == *value) || (strlen(value) > 16))
		goto refuse;
	for (p = value; '\0' != *p; p++)
	{
		if (g_ascii_isalpha(*p))
			letter = TRUE;
		else if (!g_ascii_isdigit(*p) && ('-' != *p) && ('_' != *p))
			goto refuse;
	}
	if (letter)
		return TRUE;
refuse:
	g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
		"A ticket prefix is 1 to 16 letters, digits, - or _, with at least one letter, for example T- or VEN-");
	return FALSE;
}

/* Keywords are words of letters, comma-separated. */
static gboolean
push_keywords_valid(const gchar *value, GError **error)
{
	g_auto(GStrv) words = NULL;
	guint i;
	guint n = 0;

	if (venture_string_is_empty(value))
		goto refuse;
	words = g_strsplit(value, ",", -1);
	for (i = 0; NULL != words[i]; i++)
	{
		const gchar *word = g_strstrip(words[i]);
		const gchar *p;

		if (('\0' == *word) || (strlen(word) > 32))
			goto refuse;
		for (p = word; '\0' != *p; p++)
			if (!g_ascii_isalpha(*p))
				goto refuse;
		n++;
	}
	if ((n > 0) && (n <= 32))
		return TRUE;
refuse:
	g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
		"Closing keywords are 1 to 32 words of letters, comma-separated, for example closes,fixes");
	return FALSE;
}

static const VentureSettingInfo forge_settings[] = {
	{ "forge.ticket-prefix", "Code", "forge", "Ticket reference prefix",
	  "What a commit message writes before a ticket's number to name it, for example T- in \"closes T-12\". "
	  "A bare #12 is always the forge's own issue number.",
	  VENTURE_SETTING_TEXT, VENTURE_FORGE_PUSH_DEFAULT_PREFIX, 0, 0, NULL, VENTURE_SETTING_PERMISSION_ADMIN,
	  "organization: forge-ticket-prefix", "forge-ticket-prefix", "", NULL, NULL, push_prefix_valid },
	{ "forge.closing-keywords", "Code", "forge", "Closing keywords",
	  "The words that close the ticket they stand before in a pushed commit's message, comma-separated. "
	  "A reference without one only links the commit.",
	  VENTURE_SETTING_TEXT, VENTURE_FORGE_PUSH_DEFAULT_KEYWORDS, 0, 0, NULL, VENTURE_SETTING_PERMISSION_ADMIN,
	  "organization: forge-closing-keywords", "forge-closing-keywords", "", NULL, NULL, push_keywords_valid }
};

void
venture_forge_settings_register(void)
{
	gsize i;

	for (i = 0; i < G_N_ELEMENTS(forge_settings); i++)
		venture_settings_register(&forge_settings[i]);
}
