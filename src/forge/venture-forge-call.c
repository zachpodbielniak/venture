/*
 * venture-forge-call.c - A request's forge call, off the main loop
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * See venture-forge-call-private.h for why. The shape is the one the
 * webhook Test and the federation client use (VENTURE #98): begin the
 * wait, make the task after it so it reports to the context the wait
 * runs, run the synchronous client on GTask's pool, and end the wait.
 */

#include "venture.h"
#include "core/venture-fiber-private.h"
#include "forge/venture-forge-call-private.h"

typedef enum
{
	FORGE_CALL_WHOAMI,
	FORGE_CALL_CREATE_RELEASE
} ForgeCallKind;

/*
 * One call. Owned by the task, so the worker never reaches into the
 * waiting caller's stack, and freed with the task whether or not anybody
 * reads the answer.
 */
typedef struct
{
	ForgeCallKind		 kind;
	VentureForgeClient	*client;	/* (owned) */
	gchar			*repo;
	gchar			*tag;
	gchar			*target;
	gchar			*name;
	gchar			*body;
	gboolean		 draft;
	gboolean		 prerelease;
	/* outcome */
	gboolean		 ok;
	gchar			*login;
	gint64			 id;
	gchar			*url;
	GError			*error;
} ForgeCall;

static void
forge_call_free(gpointer data)
{
	ForgeCall *call = data;

	g_clear_object(&call->client);
	g_free(call->repo);
	g_free(call->tag);
	g_free(call->target);
	g_free(call->name);
	g_free(call->body);
	g_free(call->login);
	g_free(call->url);
	g_clear_error(&call->error);
	g_free(call);
}

/* On a worker: the client is synchronous by design. */
static void
forge_call_thread(
	GTask		*task,
	gpointer	 source,
	gpointer	 data,
	GCancellable	*cancellable
){
	ForgeCall *call = data;

	(void)source;
	(void)cancellable;

	switch (call->kind)
	{
	case FORGE_CALL_WHOAMI:
		call->login = venture_forge_client_whoami(call->client, &call->error);
		call->ok = (NULL != call->login);
		break;
	case FORGE_CALL_CREATE_RELEASE:
		call->ok = venture_forge_client_create_release(call->client,
			call->repo, call->tag, call->target, call->name, call->body,
			call->draft, call->prerelease, &call->id, &call->url,
			&call->error);
		break;
	}

	/* A failure without a reason would read as success further up. */
	if (!call->ok && NULL == call->error)
		g_set_error_literal(&call->error, VENTURE_ERROR, VENTURE_ERROR_NETWORK,
		                    "The forge call failed without saying why");

	g_task_return_boolean(task, TRUE);
}

/*
 * Runs @call on a worker and waits for it without holding the loop.
 * Takes @call; the returned result holds it as its task data, so the
 * caller reads the outcome there and drops the result to free it.
 */
static GAsyncResult *
forge_call_run(
	ForgeCall	*call,
	VentureDatabase	*database
){
	VentureFiberWait *wait;
	GTask *task;

	/* Begun first, so the task reports to the context the wait runs:
	 * the main one on a fiber, a private one on a plain stack. */
	wait = venture_fiber_wait_begin(database);
	task = g_task_new(NULL, NULL, venture_fiber_wait_ready, wait);
	g_task_set_source_tag(task, forge_call_run);
	g_task_set_static_name(task, "venture-forge-call");
	g_task_set_task_data(task, call, forge_call_free);
	g_task_run_in_thread(task, forge_call_thread);
	g_object_unref(task);

	return venture_fiber_wait_end(wait);
}

gchar *
venture_forge_call_whoami(
	VentureForgeClient	 *client,
	VentureDatabase		 *database,
	GError			**error
){
	g_autoptr(GAsyncResult) result = NULL;
	ForgeCall *call;

	g_return_val_if_fail(VENTURE_IS_FORGE_CLIENT(client), NULL);

	call = g_new0(ForgeCall, 1);
	call->kind = FORGE_CALL_WHOAMI;
	call->client = g_object_ref(client);

	result = forge_call_run(call, database);
	call = g_task_get_task_data(G_TASK(result));

	if (!call->ok)
	{
		g_propagate_error(error, g_steal_pointer(&call->error));
		return NULL;
	}

	return g_steal_pointer(&call->login);
}

gboolean
venture_forge_call_create_release(
	VentureForgeClient	 *client,
	VentureDatabase		 *database,
	const gchar		 *repo_full_name,
	const gchar		 *tag,
	const gchar		 *target,
	const gchar		 *name,
	const gchar		 *body,
	gboolean		  draft,
	gboolean		  prerelease,
	gint64			 *out_id,
	gchar			**out_url,
	GError			**error
){
	g_autoptr(GAsyncResult) result = NULL;
	ForgeCall *call;

	g_return_val_if_fail(VENTURE_IS_FORGE_CLIENT(client), FALSE);

	call = g_new0(ForgeCall, 1);
	call->kind = FORGE_CALL_CREATE_RELEASE;
	call->client = g_object_ref(client);
	call->repo = g_strdup(repo_full_name);
	call->tag = g_strdup(tag);
	call->target = g_strdup(target);
	call->name = g_strdup(name);
	call->body = g_strdup(body);
	call->draft = draft;
	call->prerelease = prerelease;

	result = forge_call_run(call, database);
	call = g_task_get_task_data(G_TASK(result));

	if (!call->ok)
	{
		g_propagate_error(error, g_steal_pointer(&call->error));
		return FALSE;
	}

	if (NULL != out_id)
		*out_id = call->id;
	if (NULL != out_url)
		*out_url = g_steal_pointer(&call->url);

	return TRUE;
}
