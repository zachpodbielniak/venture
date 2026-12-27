/*
 * venture-database.c - Storage and record persistence
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/* dladdr() and Dl_info, for strict mode's call sites. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "venture.h"
#include "core/venture-fiber-private.h"
#include "db/venture-database-context-private.h"
#include "goods/venture-stock-engine.h"
#include "core/venture-business-events-private.h"
#include "db/venture-database-snapshot-private.h"
#include "db/venture-database-test-private.h"
#include "sequences/venture-sequence-service-private.h"
#include "ledger/venture-ledger-private.h"
#include "db/venture-migrations.h"
#include "activities/venture-activity-private.h"
#include "pipelines/venture-pipelines-private.h"
#include "report/venture-headline-private.h"
#include "sales/venture-sales-private.h"

#include <string.h>
#include <unistd.h>
#include <dlfcn.h>
#include <stdio.h>
#include <execinfo.h>

static gboolean
stripe_owned(VentureEntity *entity)
{
	GType type = G_OBJECT_TYPE(entity);
	return type == venture_stripe_payment_link_get_type() ||
		type == venture_stripe_prepayment_get_type() ||
		type == venture_stripe_authorization_get_type() ||
		type == venture_stripe_customer_link_get_type() ||
		type == venture_stripe_checkout_get_type() ||
		type == venture_stripe_event_get_type() ||
		type == venture_processor_payout_get_type() ||
		type == venture_processor_payout_item_get_type() ||
		type == venture_processor_dispute_get_type() ||
		type == venture_processor_exception_get_type();
}

struct _VentureDatabase
{
	GObject parent_instance;

	OrmEngine		*engine;
	OrmConnection		*connection;
	VentureDatabaseBackend	 backend;
	gchar			*uri;

	/*
	 * The writer turn. The recursive mutex still blocks another thread.
	 * turn_owner is the stack that holds it (a fiber, or a plain stack's
	 * token), because two fibers share a thread and a thread-owned mutex
	 * would let the second one in. turn_depth is how many levels this
	 * stack has taken. Both move only on that stack. An unlocked read
	 * is safe because only the owning stack can match its own key.
	 */
	GRecMutex		 lock;
	gpointer		 turn_owner;
	gint			 turn_depth;
	/* Fibers waiting for the turn, oldest first (VentureFiber *), and
	 * whether a wake is already scheduled. Under waiters_mu: a turn can
	 * be let go on another thread. */
	GMutex			 waiters_mu;
	GQueue			 turn_waiters;
	gboolean		 wake_scheduled;

	/* Stack key to VentureDbContext. Not the turn: a reader on another
	 * stack looks its own context up while this one holds the turn. */
	GMutex			 contexts_mu;
	GHashTable		*contexts;

	/*
	 * Forms and stripe install a context weak ref once, on the stack
	 * that built the database. A request fiber has its own context and
	 * still has to see those two. Write-guard permits stay on the
	 * stack. Both arrays move under contexts_mu.
	 */
	/* 12 is VENTURE_DB_CONTEXT_PERMITS. Only the installed two are used. */
	gpointer		 installed_permit[12];
	GDestroyNotify		 installed_destroy[12];

	VentureMailOutbox *mail_outbox;

	/* Statements sent, for venture_database_get_statement_count(). */
	guint64			 statements;

	/* Fibers parked on a statement of this database now (atomic): what
	 * venture_database_wait_idle() waits out. */
	gint			 statements_parked;

	/* Rows find_each() built, for venture_database_get_streamed_row_count(). */
	guint64			 streamed_rows;

	/*
	 * Test hook: milliseconds every statement sleeps before it is sent
	 * (venture_database_set_statement_delay()). Read without the lock,
	 * because a read worker's leased path never takes it. 0 in production.
	 */
	guint			 statement_delay_ms;
	/* Test hook: the delay applies to the primary connection only
	 * (venture_database_set_statement_delay_writer_only()). */
	gint			 statement_delay_writer_only;	/* atomic */

	/*
	 * Test hook: called on the thread that sends each statement
	 * (venture_database_set_statement_hook()). Set while nothing is
	 * running and read on the connection's worker, which only ever sees
	 * it through orm-glib's queue hand-off, so a plain pair of fields is
	 * enough. NULL in production.
	 */
	VentureDatabaseStatementHook	 statement_hook;
	gpointer			 statement_hook_data;

	/*
	 * What the last venture_database_execute() on the primary connection
	 * changed, read on the worker in the same job as the statement so no
	 * other statement can come between them. Written and read under the
	 * lock.
	 */
	gint64			 last_changes;
	gint64			 last_insert_rowid;

	/* Opened on "sqlite://:memory:" (as a shared memdb, see _new()). */
	gboolean		 in_memory;

	/* A transaction is open on the primary connection (atomic). memdb
	 * has no WAL: while one is, a read connection waits for its lock,
	 * which venture_database_read() keeps a plain stack from doing on the
	 * fibers' thread. */
	gint			 tx_open;

	/*
	 * Read-only connections (venture_database_enable_parallel_reads(),
	 * VENTURE #98 step 5). A read from a stack that does not hold the
	 * writer turn is sent on one of these instead of the primary
	 * connection, on that connection's own worker thread, and sees
	 * committed rows only. The pool opened them; every one stays
	 * acquired from it until the database is finalized, and each read
	 * picks the one with the fewest statements in flight
	 * (reader_load, atomic). NULL when parallel reads are off: reads then
	 * go through the writer under the turn.
	 */
	OrmConnectionPool	*read_pool;
	GPtrArray		*readers;
	gint			*reader_load;

	/*
	 * What a new PostgreSQL session is given before it is used in the
	 * place of one the server ended (db_session_ready(), VENTURE #1057):
	 * the readers' and the writer's settings, and a query that takes what
	 * only one session may hold and must answer 1 -- the process lease's
	 * advisory lock, which ends with its session. NULL for none. Set while
	 * the connection they are for is idle, read on its worker.
	 */
	gchar			*reader_session_sql;
	gchar			*writer_session_sql;
	gchar			*writer_claim_sql;
	/* The writer's session is gone and no new one is in its place
	 * (atomic): venture_database_check_reachable() asks it too. */
	gint			 writer_away;

	/*
	 * The thread that made the database, which is the only one that may
	 * write through it. The lock keeps two threads from interleaving one
	 * statement, but not from what a write sets off: entity-saved runs
	 * the automation engine, the inbox and webhooks, all of which belong
	 * to the main loop. Coding runs, mail and bank-feed transports and
	 * the feeds worker each hand their results back as plain data; this
	 * is what says so loudly if one ever stops.
	 */
	GThread			*home_thread;

	/*
	 * Save validators, run inside the lock before a write. A record type
	 * whose invariants span rows -- a link whose both ends must exist --
	 * cannot check them from venture_entity_validate(), which has no
	 * database, so it registers one of these instead. Every writer goes
	 * through venture_database_save(), so every writer gets the check.
	 */
	GPtrArray		*validators;

	/*
	 * Save steps (venture_database_add_save_step()): the same shape, run
	 * inside the save's own transaction, after the row is written. What
	 * a change owes somebody else -- the forge issue a ticket's status
	 * must reach (VENTURE #372) -- is recorded here so that it commits
	 * with the change or not at all.
	 */
	GPtrArray		*save_steps;
	VentureAssetService *asset_service;
	VentureAccessPolicy *access_policy;
	VentureBillingService *billing;
	VentureQuoteService *quote_service;
	VentureLeadService *lead_service;
	VentureActivityService *activities;
	VenturePayablesService *payables;
	VentureBankMatchService *bank_match_service;
	VentureDealService *deal_service;
	VentureSequenceService *sequence_service;
	VentureActionRegistry *actions;
};

typedef struct
{
	GType			 entity_type;
	VentureSaveValidator	 validate;
	gpointer		 user_data;
	GDestroyNotify		 destroy;
} VentureDatabaseValidator;

typedef struct _VentureDbContext VentureDbContext;
static void venture_database_drop_contexts(VentureDatabase *self);
static void venture_database_context_open(VentureDatabase *self);
static VentureDbContext *venture_database_context(VentureDatabase *self);
#define DB_TX(db) (venture_database_context((db)))

static void
venture_database_validator_free(gpointer data)
{
	VentureDatabaseValidator *validator;

	validator = data;

	if (NULL != validator->destroy)
		validator->destroy(validator->user_data);

	g_free(validator);
}

enum
{
	SIGNAL_ENTITY_SAVED,
	SIGNAL_ENTITY_DELETED,
	SIGNAL_AUDIT,
	SIGNAL_TRANSACTION_FINISHED,
	N_SIGNALS
};

static guint venture_database_signals[N_SIGNALS] = { 0 };

G_DEFINE_FINAL_TYPE(VentureDatabase, venture_database, G_TYPE_OBJECT)

static void
venture_database_finalize(GObject *object)
{
	VentureDatabase *self;

	self = VENTURE_DATABASE(object);
	g_clear_object(&self->mail_outbox);
	g_clear_pointer(&self->reader_session_sql, g_free);
	g_clear_pointer(&self->writer_session_sql, g_free);
	g_clear_pointer(&self->writer_claim_sql, g_free);

	g_clear_object(&self->access_policy);
	g_clear_object(&self->quote_service);
	g_clear_object(&self->payables);
	g_clear_object(&self->bank_match_service);
	g_clear_object(&self->deal_service);
	g_clear_object(&self->sequence_service);
	g_clear_object(&self->actions);
	g_clear_object(&self->billing);
	g_clear_object(&self->lead_service);

	/* Transactions live in the per-stack contexts. Release them before
	 * the connection they were opened on is closed. */
	venture_database_drop_contexts(self);

	if (NULL != self->read_pool)
	{
		guint r;

		/* Release takes each reference back and closes anything left
		 * open on the connection. */
		for (r = 0; NULL != self->readers && r < self->readers->len; r++)
			orm_connection_pool_release(self->read_pool,
				g_ptr_array_index(self->readers, r));
		g_clear_pointer(&self->readers, g_ptr_array_unref);
		g_clear_pointer(&self->reader_load, g_free);
		orm_connection_pool_close(self->read_pool);
		g_clear_object(&self->read_pool);
	}

	if (NULL != self->connection)
	{
		orm_connection_close(self->connection);
		g_clear_object(&self->connection);
	}

	g_clear_object(&self->engine);
	g_clear_pointer(&self->uri, g_free);
	g_rec_mutex_clear(&self->lock);
	g_queue_clear(&self->turn_waiters);
	g_mutex_clear(&self->waiters_mu);
	g_clear_pointer(&self->validators, g_ptr_array_unref);
	g_clear_pointer(&self->save_steps, g_ptr_array_unref);
	g_clear_object(&self->asset_service);
	g_clear_object(&self->activities);

	G_OBJECT_CLASS(venture_database_parent_class)->finalize(object);
}

static void
venture_database_get_property(GObject *object, guint id, GValue *value, GParamSpec *spec)
{
	if (1 == id)
		g_value_set_object(value, venture_database_get_action_registry(VENTURE_DATABASE(object)));
	else if (2 == id)
		g_value_set_object(value, venture_billing_service_get(VENTURE_DATABASE(object)));
	else
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, spec);
}

VentureBillingService *
venture_billing_service_get(VentureDatabase *database)
{
	if (database->billing == NULL)
		database->billing = g_object_new(VENTURE_TYPE_BILLING_SERVICE, "database", database, NULL);
	return database->billing;
}

static void
venture_database_class_init(VentureDatabaseClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = venture_database_finalize;
	G_OBJECT_CLASS(klass)->get_property = venture_database_get_property;
	g_object_class_install_property(G_OBJECT_CLASS(klass), 2,
		g_param_spec_object("billing-service", "Billing service", "Subscription lifecycle authority",
			VENTURE_TYPE_BILLING_SERVICE, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS));
	g_object_class_install_property(G_OBJECT_CLASS(klass), 1,
		g_param_spec_object("action-registry", "Action registry", "Shared record actions",
			VENTURE_TYPE_ACTION_REGISTRY, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS));

	/**
	 * VentureDatabase::entity-saved:
	 * @self: the database
	 * @entity: the record that was written
	 * @created: %TRUE if it was inserted rather than updated
	 *
	 * Emitted after a successful write. The automation engine listens for
	 * this to fire record-change events, which is how "when a sale is
	 * recorded, do X" works without the write path knowing about
	 * automations at all.
	 */
	venture_database_signals[SIGNAL_ENTITY_SAVED] =
		g_signal_new("entity-saved", G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		             G_TYPE_NONE, 2, VENTURE_TYPE_ENTITY, G_TYPE_BOOLEAN);

	/**
	 * VentureDatabase::entity-deleted:
	 * @self: the database
	 * @entity: the record that was removed
	 */
	venture_database_signals[SIGNAL_ENTITY_DELETED] =
		g_signal_new("entity-deleted", G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		             G_TYPE_NONE, 1, VENTURE_TYPE_ENTITY);

	/**
	 * VentureDatabase::audit:
	 * @self: the database
	 * @entry: the audit record just written
	 */
	venture_database_signals[SIGNAL_AUDIT] =
		g_signal_new("audit", G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		             G_TYPE_NONE, 1, VENTURE_TYPE_ENTITY);

	/**
	 * VentureDatabase::transaction-finished:
	 * @self: the database
	 * @committed: TRUE only after a successful outermost commit
	 *
	 * An inner rollback emits FALSE immediately, and the outermost end
	 * of that transaction emits FALSE again, once none is open; an inner
	 * commit emits nothing. Services use this to publish committed
	 * effects only.
	 */
	venture_database_signals[SIGNAL_TRANSACTION_FINISHED] =
		g_signal_new("transaction-finished", G_TYPE_FROM_CLASS(klass),
			G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_BOOLEAN);
}

static void
venture_database_init(VentureDatabase *self)
{
	/* Recursive, because a write inside a transaction re-enters through
	 * the same lock and a plain mutex would deadlock on itself. */
	g_rec_mutex_init(&self->lock);
	g_mutex_init(&self->waiters_mu);
	g_queue_init(&self->turn_waiters);
	venture_database_context_open(self);
	self->home_thread = g_thread_self();
	self->validators = g_ptr_array_new_with_free_func(
		venture_database_validator_free);
	self->save_steps = g_ptr_array_new_with_free_func(
		venture_database_validator_free);
	self->activities = venture_activity_service_new(self);
	venture_headline_install_validators(self);
	venture_mail_sync_install_validators(self);
	venture_stripe_install_validators(self);
	venture_document_install_validators(self);
	venture_avatar_install(self);
	venture_household_yearend_install(self);
	venture_account_code_install(self);
	venture_bankfeed_install_validators(self);
	venture_connector_install(self);
	venture_marketing_install(self);
	venture_attribution_install(self);
	venture_referrals_install(self);
	venture_sequence_journeys_install(self);
	venture_jobs_install(self);
	venture_company_roles_install(self);
	venture_payment_plan_install(self);
}

VentureQuoteService *
venture_database_get_quote_service(VentureDatabase *self)
{
	if (self->quote_service == NULL)
		self->quote_service = g_object_new(VENTURE_TYPE_QUOTE_SERVICE, "database", self, NULL);
	return self->quote_service;
}

/* --- The executor -------------------------------------------------------- */

static void venture_database_statement_delay(VentureDatabase *self, OrmConnection *connection);

/*
 * VENTURE #98, conversion step 2. Every statement the database layer sends
 * on its primary connection is handed to that connection's orm-glib worker
 * thread, and the calling thread waits for it there exactly as it used to
 * wait inside SQLite or libpq. Nothing a caller can see changes: the same
 * statements, in the same order, under the same lock. What changes is the
 * thread the backend handle is used on, which is the groundwork for the
 * later steps, where the caller stops waiting.
 *
 * Rows are read into memory on the worker (orm_result_buffer()) before
 * the result crosses back, so reading it never reaches for the connection
 * again and a result held across a later statement is not a cursor still
 * open on it.
 */

/* The worker's start-up job: there is nothing to do but exist. */
static gboolean
venture_database_worker_noop(
	OrmConnection	 *connection,
	gpointer	  user_data,
	GCancellable	 *cancellable,
	GError		**error
){
	return TRUE;
}

typedef struct
{
	GAsyncResult	*result;
} WorkerStart;

static void
venture_database_worker_started(
	GObject		*source,
	GAsyncResult	*result,
	gpointer	 user_data
){
	WorkerStart *start = user_data;

	start->result = g_object_ref(result);
}

/*
 * Starts @connection's worker thread. orm-glib makes it on the first
 * asynchronous call and from then on runs the synchronous API on it too,
 * in order; it has no public call that only starts it, so this queues a
 * job that does nothing and waits for its answer on a private context,
 * which keeps the caller's own main context (and every source on it)
 * out of the wait.
 */
static gboolean
venture_database_start_worker(
	OrmConnection	 *connection,
	GError		**error
){
	g_autoptr(GMainContext) context = g_main_context_new();
	WorkerStart start = { NULL };
	gboolean ok;

	g_main_context_push_thread_default(context);
	orm_connection_run_async(connection, venture_database_worker_noop,
	                         NULL, NULL, NULL,
	                         venture_database_worker_started, &start);
	while (NULL == start.result)
		g_main_context_iteration(context, TRUE);
	g_main_context_pop_thread_default(context);

	ok = orm_connection_run_finish(connection, start.result, error);
	g_object_unref(start.result);
	return ok;
}

typedef enum
{
	VENTURE_STATEMENT_EXECUTE,
	VENTURE_STATEMENT_QUERY,
	VENTURE_STATEMENT_BEGIN,
	VENTURE_STATEMENT_BEGIN_SERIALIZABLE,
	VENTURE_STATEMENT_COMMIT,
	VENTURE_STATEMENT_ROLLBACK,
	VENTURE_STATEMENT_QUERY_RECORDS,
	VENTURE_STATEMENT_BUILD_CHUNK
} VentureStatementKind;

/*
 * How many records venture_database_find_each() builds per job on the
 * connection's thread (VENTURE #98 step 5 addendum). A walk that stops
 * early has built at most this many past where it stopped; a whole walk
 * costs one hop to the connection per chunk.
 */
#define VENTURE_DATABASE_BUILD_CHUNK (256)

/*
 * How long a plain stack outside any dispatch runs the loop waiting for a
 * parked fiber to give the writer turn back before it is answered BUSY
 * (writer_turn_lock()).
 */
#define VENTURE_DB_PLAIN_WAIT_SECONDS (60)

/*
 * One statement for the worker, on the waiting caller's stack: the caller
 * is blocked in orm_connection_run() for as long as the worker can see it.
 */
typedef struct
{
	VentureDatabase		*database;
	VentureStatementKind	 kind;
	const gchar		*sql;		/* For the hook; NULL for begin/end */
	GList			*params;

	/* In for commit and rollback, out for the begins. */
	OrmTransaction		*transaction;

	/* Out: a buffered result, and what an execute changed. */
	OrmResult		*result;
	gint64			 changes;
	gint64			 last_insert_rowid;

	/* In: no transaction is open on the connection, so a session the
	 * server ended may be replaced before this is sent. */
	gboolean		 may_reconnect;
	/* In: only reads, in a session that can do nothing else: may be sent
	 * again when the session was lost under it. Never set for a write. */
	gboolean		 may_resend;
	/* Out: it failed because the server is away, and whether it had been
	 * sent by then. */
	gboolean		 lost;
	gboolean		 sent;

	/* Records built from the rows on the connection's thread
	 * (VENTURE_STATEMENT_QUERY_RECORDS): in, their type; out, the array. */
	GType			 entity_type;
	GPtrArray		*records;

	/* In: gives the statement up when cancelled, or NULL. Only for a
	 * read on a read connection. Owned by the caller, or by the DbYield
	 * the statement was copied into. */
	GCancellable		*cancellable;
} VentureStatement;

/* The text the hook is given for a statement that has none of its own. */
static const gchar *
venture_statement_label(VentureStatement *statement)
{
	switch (statement->kind)
	{
	case VENTURE_STATEMENT_BEGIN:
		return "BEGIN";
	case VENTURE_STATEMENT_BEGIN_SERIALIZABLE:
		return "BEGIN SERIALIZABLE";
	case VENTURE_STATEMENT_COMMIT:
		return "COMMIT";
	case VENTURE_STATEMENT_ROLLBACK:
		return "ROLLBACK";
	case VENTURE_STATEMENT_EXECUTE:
	case VENTURE_STATEMENT_QUERY:
	default:
		return statement->sql;
	}
}

/* Records built on the connections' threads, for tests. */
static guint64 db_records_built_off_main;	/* atomic */

/*
 * Builds up to @max records of @entity_type from the next rows of the
 * buffered @result (VENTURE #98 step 5 addendum). Runs on a connection's
 * worker thread: it reads only the frozen metadata of @entity_type
 * (venture_entity_type_ensure_frozen() ran on the main thread before the
 * job was queued), the row, and -- for a legacy money column with no
 * exponent -- the currency registry under its own lock. A fresh record
 * has one reference, held by the returned array, no signal handler, no
 * toggle or weak reference and no source: the array is handed to the
 * main thread whole. A cancelled @cancellable stops it short; the caller
 * looks at it again before the array is used.
 */
static GPtrArray *
db_build_records(
	VentureDatabase	*self,
	GType		 entity_type,
	OrmResult	*result,
	guint		 max,
	GCancellable	*cancellable
){
	GPtrArray *records;

	records = g_ptr_array_new_with_free_func(g_object_unref);
	while (records->len < max && !g_cancellable_is_cancelled(cancellable) &&
	       orm_result_next(result))
	{
		VentureEntity *entity;

		entity = g_object_new(entity_type, NULL);
		venture_schema_populate_entity(entity, orm_result_get_row(result));
		g_ptr_array_add(records, entity);
	}
	if (g_thread_self() != self->home_thread)
		__atomic_add_fetch(&db_records_built_off_main, records->len, __ATOMIC_RELAXED);
	return records;
}

/*
 * Runs on the connection's worker (an OrmConnectionRunFunc). The
 * synchronous orm-glib calls below see they are already on the worker and
 * run inline. It touches nothing but @connection, the statement and, to
 * build records, frozen type metadata: no registry that changes, no
 * signal, no access policy, all of which belong to the main thread.
 */
static gboolean
db_statement_send_once(
	OrmConnection		 *connection,
	VentureStatement	 *statement,
	GError			**error
){
	VentureDatabase *self = statement->database;

	/* Building a chunk sends nothing: no hook, no delay. */
	if (VENTURE_STATEMENT_BUILD_CHUNK != statement->kind)
	{
		if (NULL != self->statement_hook)
			self->statement_hook(self, venture_statement_label(statement),
			                     self->statement_hook_data);
		venture_database_statement_delay(self, connection);
	}

	switch (statement->kind)
	{
	case VENTURE_STATEMENT_EXECUTE:
		if (!((NULL != statement->params)
			? orm_connection_execute_with_params(connection, statement->sql,
			                                     statement->params, error)
			: orm_connection_execute(connection, statement->sql, error)))
			return FALSE;
		statement->changes = orm_connection_get_changes(connection);
		statement->last_insert_rowid =
			orm_connection_get_last_insert_rowid(connection);
		return TRUE;

	case VENTURE_STATEMENT_QUERY:
		statement->result = (NULL != statement->params)
			? orm_connection_query_with_params(connection, statement->sql,
			                                   statement->params, error)
			: orm_connection_query(connection, statement->sql, error);
		if (NULL == statement->result)
			return FALSE;
		if (g_cancellable_set_error_if_cancelled(statement->cancellable, error))
		{
			g_clear_object(&statement->result);
			return FALSE;
		}
		/* Every row is read here, so the result leaves the worker as
		 * plain memory. A result that cannot be read whole is closed
		 * and reported. */
		if (!orm_result_buffer(statement->result, error))
		{
			g_clear_object(&statement->result);
			return FALSE;
		}
		return TRUE;

	case VENTURE_STATEMENT_QUERY_RECORDS:
		/* The rows, then the records, where the rows were read. */
		{
			g_autoptr(OrmResult) rows = NULL;

			rows = (NULL != statement->params)
				? orm_connection_query_with_params(connection, statement->sql,
				                                   statement->params, error)
				: orm_connection_query(connection, statement->sql, error);
			/* The first row is read by the buffering: an interrupt
			 * before it would find nothing running, so it is looked
			 * for here, and again once the rows are in. */
			if (NULL == rows ||
			    g_cancellable_set_error_if_cancelled(statement->cancellable, error) ||
			    !orm_result_buffer(rows, error))
				return FALSE;
			statement->records = db_build_records(self, statement->entity_type,
			                                      rows, G_MAXUINT, statement->cancellable);
			if (g_cancellable_set_error_if_cancelled(statement->cancellable, error))
			{
				g_clear_pointer(&statement->records, g_ptr_array_unref);
				return FALSE;
			}
		}
		return TRUE;

	case VENTURE_STATEMENT_BUILD_CHUNK:
		/* No statement: the next chunk of a buffered result the stack
		 * already holds (venture_database_find_each()). */
		statement->records = db_build_records(self, statement->entity_type,
			statement->result, VENTURE_DATABASE_BUILD_CHUNK, NULL);
		return TRUE;

	case VENTURE_STATEMENT_BEGIN:
		statement->transaction =
			orm_connection_begin_transaction(connection, error);
		return NULL != statement->transaction;

	case VENTURE_STATEMENT_BEGIN_SERIALIZABLE:
		statement->transaction =
			orm_connection_begin_transaction_with_isolation(connection,
				ORM_ISOLATION_SERIALIZABLE, error);
		return NULL != statement->transaction;

	case VENTURE_STATEMENT_COMMIT:
		return orm_transaction_commit(statement->transaction, error);

	case VENTURE_STATEMENT_ROLLBACK:
		return orm_transaction_rollback(statement->transaction, error);

	default:
		g_assert_not_reached();
	}
	return FALSE;
}

/* --- A server that was restarted ----------------------------------------- */

/*
 * VENTURE #1057. PostgreSQL ends every session when it is restarted, and
 * each connection here is kept for the life of the process: the dead ones
 * used to fail every statement until VENTURE itself was restarted, while
 * the sign-in check read the failure as "no such token".
 *
 * Before a statement is sent, its connection's session is asked whether it
 * is still there -- a look at the socket, not a round trip. If not, a new
 * one takes its place, unless a transaction is open: the server rolled
 * that back, and the rest of it must not run outside one. A statement
 * whose session ends under it fails; only a read is sent again.
 *
 * All of it runs on the connection's worker.
 */

/* The first wait after a failed try, and the longest. A try that hangs is
 * followed by a wait of twice its length, so that a server which answers
 * nothing holds the callers for a third of the time at most. */
#define VENTURE_DB_RECONNECT_WAIT_MIN (G_TIME_SPAN_SECOND)
#define VENTURE_DB_RECONNECT_WAIT_MAX (15 * G_TIME_SPAN_SECOND)

/* What a connection's worker keeps of its session's state. */
typedef struct
{
	gboolean	 away;
	gint64		 retry_at;	/* monotonic; no try before it */
	gchar		*why;		/* the last try's error */
} DbSession;

static void
db_session_free(gpointer data)
{
	DbSession *session = data;

	g_free(session->why);
	g_free(session);
}

static DbSession *
db_session_of(OrmConnection *connection)
{
	DbSession *session;

	session = g_object_get_data(G_OBJECT(connection), "venture-db-session");
	if (NULL == session)
	{
		session = g_new0(DbSession, 1);
		g_object_set_data_full(G_OBJECT(connection), "venture-db-session",
		                       session, db_session_free);
	}
	return session;
}

static void
db_session_lost(
	VentureDatabase	*self,
	OrmConnection	*connection,
	DbSession	*session
){
	if (session->away)
		return;
	session->away = TRUE;
	session->retry_at = 0;
	if (connection == self->connection)
	{
		g_atomic_int_set(&self->writer_away, 1);
		g_message("The connection to PostgreSQL was lost; it is made again when it is next needed");
	}
}

/* A new session in the place of the old one, with its settings and its
 * claim. Without the claim another server may be writing: the session is
 * not used then, and is tried again later. */
static gboolean
db_session_open(
	VentureDatabase	 *self,
	OrmConnection	 *connection,
	GError		**error
){
	gboolean writer = connection == self->connection;
	const gchar *sql = writer ? self->writer_session_sql : self->reader_session_sql;

	if (!orm_connection_reconnect(connection, error))
		return FALSE;
	if (NULL != sql && !orm_connection_execute(connection, sql, error))
		return FALSE;
	if (writer && NULL != self->writer_claim_sql)
	{
		g_autoptr(OrmResult) claim = NULL;

		claim = orm_connection_query(connection, self->writer_claim_sql, error);
		if (NULL == claim)
			return FALSE;
		if (!orm_result_next(claim) ||
		    1 != orm_row_get_integer(orm_result_get_row(claim), 0))
		{
			g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT,
				"Another server or maintenance process holds this database");
			return FALSE;
		}
	}
	return TRUE;
}

/*
 * Whether @statement can be sent on @connection: its session is there, or
 * a new one was put in its place.
 */
static gboolean
db_session_ready(
	VentureDatabase		 *self,
	OrmConnection		 *connection,
	VentureStatement	 *statement,
	GError			**error
){
	DbSession *session;
	g_autoptr(GError) local_error = NULL;
	gint64 started, now;

	session = db_session_of(connection);
	if (!session->away && orm_connection_is_alive(connection))
		return TRUE;
	db_session_lost(self, connection, session);

	if (!statement->may_reconnect)
	{
		/* The end of a transaction the server already rolled back is
		 * still handed to orm-glib, whose record of it ends there; the
		 * dead connection refuses it at once. */
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_DATABASE,
			"The connection was lost during the transaction");
		return FALSE;
	}

	started = g_get_monotonic_time();
	if (started < session->retry_at)
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_DATABASE, "%s", session->why);
		return FALSE;
	}
	if (db_session_open(self, connection, &local_error))
	{
		session->away = FALSE;
		g_clear_pointer(&session->why, g_free);
		if (connection == self->connection)
		{
			g_atomic_int_set(&self->writer_away, 0);
			g_message("Connected to PostgreSQL again");
		}
		return TRUE;
	}
	now = g_get_monotonic_time();
	session->retry_at = now + CLAMP(2 * (now - started),
		VENTURE_DB_RECONNECT_WAIT_MIN, VENTURE_DB_RECONNECT_WAIT_MAX);
	g_free(session->why);
	session->why = g_strdup(local_error->message);
	g_propagate_error(error, g_steal_pointer(&local_error));
	return FALSE;
}

static gboolean
venture_database_statement_send(
	OrmConnection	 *connection,
	gpointer	  user_data,
	GCancellable	 *cancellable,
	GError		**error
){
	VentureStatement *statement = user_data;
	VentureDatabase *self = statement->database;
	gboolean again;

	(void)cancellable;
	/* SQLite has no server to lose, and building a chunk asks none. */
	if (VENTURE_DATABASE_BACKEND_POSTGRES != self->backend ||
	    VENTURE_STATEMENT_BUILD_CHUNK == statement->kind)
		return db_statement_send_once(connection, statement, error);

	for (again = statement->may_resend; ; again = FALSE)
	{
		g_autoptr(GError) local_error = NULL;

		if (!db_session_ready(self, connection, statement, &local_error))
		{
			statement->lost = TRUE;
			if (VENTURE_STATEMENT_COMMIT == statement->kind ||
			    VENTURE_STATEMENT_ROLLBACK == statement->kind)
				(void)db_statement_send_once(connection, statement, NULL);
			g_propagate_error(error, g_steal_pointer(&local_error));
			return FALSE;
		}
		if (db_statement_send_once(connection, statement, &local_error))
			return TRUE;
		if (orm_connection_is_alive(connection))
		{
			g_propagate_error(error, g_steal_pointer(&local_error));
			return FALSE;
		}
		db_session_lost(self, connection, db_session_of(connection));
		if (!again || g_cancellable_is_cancelled(statement->cancellable))
		{
			statement->lost = TRUE;
			statement->sent = TRUE;
			g_propagate_error(error, g_steal_pointer(&local_error));
			return FALSE;
		}
	}
}

/*
 * VENTURE #98 step 5: a statement sent from a fiber yields.
 *
 * The statement is copied into a DbYield on the heap and queued on the
 * connection's worker with orm_connection_run_async(); the fiber yields
 * until the completion, dispatched on the main context, wakes it. The
 * main loop answers other requests meanwhile. A fiber that holds the
 * writer turn keeps it across this yield (db_on_stack() reads
 * db_yield_for_statement and does not park it), which is what keeps one
 * request's statements in order and its transaction its own.
 *
 * Two references: the waiting stack's, and the one orm-glib gives back
 * through func_data_free when the task is finalized -- which is why the
 * stack lets go of the task as soon as it has finished it. The heap copy
 * is what the worker writes into, so nothing it touches lives on a
 * fiber's stack.
 *
 * Giving a read up (VENTURE #935). orm-glib interrupts whatever the
 * connection is running when a task's cancellable is cancelled, and a read
 * connection is shared: a statement cancelled while it waits in line would
 * stop another request's read. So the task is given @interrupt, which only
 * db_yield_cancelled() cancels, and only while @running says the
 * connection is on this very statement; @lock is held across both, so the
 * statement cannot end, and the next begin, in between. One cancelled
 * before it began is not sent at all (db_yield_send()).
 */
typedef struct
{
	gint			 refs;		/* atomic */
	GMutex			 lock;		/* @running and @interrupt's cancel */
	gboolean		 running;
	GCancellable		*interrupt;	/* NULL: cannot be given up */
	VentureFiber		*fiber;		/* parked here until done */
	gboolean		 done;
	GAsyncResult		*result;
	VentureStatement	 statement;
} DbYield;

/* Main thread only: fibers live there. Set by a fiber just before it
 * yields for its own statement, read and cleared by db_on_stack() as the
 * fiber is left. */
static gboolean db_yield_for_statement;

/* How many statements fibers have yielded for, for tests. */
static guint db_statement_yields;	/* atomic */

/* How many DbYield records are allocated and not yet freed, for tests: it
 * returns to its idle value once every yielded statement is over. */
static gint db_yields_live;	/* atomic */

static void
db_yield_unref(gpointer data)
{
	DbYield *yield = data;

	if (!g_atomic_int_dec_and_test(&yield->refs))
		return;
	g_atomic_int_add(&db_yields_live, -1);
	g_clear_object(&yield->result);
	/* A result the waiting stack never took (it cannot happen while the
	 * stack waits, but keeps the struct honest) is closed here. */
	g_clear_object(&yield->statement.result);
	g_clear_object(&yield->statement.transaction);
	g_clear_pointer(&yield->statement.records, g_ptr_array_unref);
	g_clear_object(&yield->statement.cancellable);
	g_clear_object(&yield->interrupt);
	g_mutex_clear(&yield->lock);
	g_free(yield);
}

/*
 * On the connection's worker: the statement a DbYield carries. The
 * DbYield itself is the task data, so the func_data_free orm-glib calls
 * (db_yield_unref()) is given the record it frees.
 */
static gboolean
db_yield_send(
	OrmConnection	 *connection,
	gpointer	  user_data,
	GCancellable	 *cancellable,
	GError		**error
){
	DbYield *yield = user_data;
	gboolean ok;

	if (NULL == yield->interrupt)
		return venture_database_statement_send(connection, &yield->statement,
		                                       cancellable, error);

	g_mutex_lock(&yield->lock);
	if (g_cancellable_set_error_if_cancelled(yield->statement.cancellable, error))
	{
		g_mutex_unlock(&yield->lock);
		return FALSE;
	}
	yield->running = TRUE;
	g_mutex_unlock(&yield->lock);

	ok = venture_database_statement_send(connection, &yield->statement,
	                                     cancellable, error);

	g_mutex_lock(&yield->lock);
	yield->running = FALSE;
	g_mutex_unlock(&yield->lock);
	return ok;
}

/* The caller's cancellable was cancelled, on whichever thread: the
 * statement is interrupted if its connection is on it, and otherwise finds
 * the cancellation itself when its turn comes. */
static void
db_yield_cancelled(
	GCancellable	*cancellable,
	gpointer	 data
){
	DbYield *yield = data;

	(void)cancellable;
	g_mutex_lock(&yield->lock);
	if (yield->running)
		g_cancellable_cancel(yield->interrupt);
	g_mutex_unlock(&yield->lock);
}

/* On the main context: the worker has finished; wake the fiber. */
static void
db_yield_ready(
	GObject		*source,
	GAsyncResult	*result,
	gpointer	 data
){
	DbYield *yield = data;
	VentureFiber *fiber;

	(void)source;
	yield->result = g_object_ref(result);
	yield->done = TRUE;
	fiber = g_steal_pointer(&yield->fiber);
	if (NULL != fiber)
		venture_fiber_wake(fiber);
}

/*
 * Whether a statement sent now may yield: on a fiber, on the fibers'
 * thread, whose thread-default context is the default one (a fiber is
 * only ever woken from the default context, so a completion queued
 * anywhere else would never come back to it).
 */
static gboolean
db_may_yield(VentureDatabase *self)
{
	GMainContext *context;

	if (NULL == venture_fiber_current())
		return FALSE;
	if (g_thread_self() != self->home_thread)
		return FALSE;
	context = g_main_context_get_thread_default();
	return NULL == context || context == g_main_context_default();
}

/*
 * Sends @statement on @connection's worker: yielding a fiber, blocking a
 * plain stack exactly as before. The caller holds the turn when
 * @connection is the primary one, and nothing when it is a reader.
 */
static gboolean
venture_database_send_on(
	VentureDatabase		 *self,
	OrmConnection		 *connection,
	VentureStatement	 *statement,
	GError			**error
){
	DbYield *yield;
	gulong cancelled = 0;
	gboolean ok;

	statement->database = self;
	if (!db_may_yield(self))
		return orm_connection_run(connection,
		                          venture_database_statement_send, statement,
		                          NULL, error);

	yield = g_new0(DbYield, 1);
	yield->refs = 2;
	yield->fiber = venture_fiber_current();
	yield->statement = *statement;
	g_mutex_init(&yield->lock);
	if (NULL != statement->cancellable)
	{
		g_object_ref(yield->statement.cancellable);
		yield->interrupt = g_cancellable_new();
	}
	g_atomic_int_inc(&db_yields_live);
	g_atomic_int_inc(&db_statement_yields);
	g_atomic_int_inc(&self->statements_parked);
	/* The DbYield, not its statement, is the task data: db_yield_unref()
	 * must be given the record whose references it counts. Handing it
	 * &yield->statement counted down a pointer inside the statement and
	 * never freed the DbYield (VENTURE #98 step 5, round 2). */
	orm_connection_run_async(connection, db_yield_send,
	                         yield, db_yield_unref, yield->interrupt,
	                         db_yield_ready, yield);
	if (NULL != yield->interrupt)
		cancelled = g_cancellable_connect(yield->statement.cancellable,
		                                  G_CALLBACK(db_yield_cancelled), yield, NULL);
	while (!yield->done)
	{
		db_yield_for_statement = TRUE;
		venture_fiber_yield();
		db_yield_for_statement = FALSE;
		/* Woken by anything but db_yield_ready(): wait on. A stray
		 * wake would be a bug elsewhere, but must not return a
		 * statement that has not run. */
		if (!yield->done)
			yield->fiber = venture_fiber_current();
	}
	(void)g_atomic_int_dec_and_test(&self->statements_parked);
	if (0 != cancelled)
		g_cancellable_disconnect(yield->statement.cancellable, cancelled);
	ok = orm_connection_run_finish(connection, yield->result, error);
	/*
	 * Let the task go now. orm-glib frees the task data -- this DbYield,
	 * through db_yield_unref() -- only when the task is finalized, and the
	 * task is only finalized once nobody holds it: a DbYield that kept its
	 * reference until its own last unref would keep the task, and the
	 * task the DbYield, for ever (VENTURE #98 step 5, round 2).
	 */
	g_clear_object(&yield->result);
	/* Hand the outputs back to the caller's statement. */
	statement->result = g_steal_pointer(&yield->statement.result);
	statement->transaction = (VENTURE_STATEMENT_BEGIN == statement->kind ||
	                          VENTURE_STATEMENT_BEGIN_SERIALIZABLE == statement->kind)
		? g_steal_pointer(&yield->statement.transaction) : statement->transaction;
	yield->statement.transaction = NULL;
	statement->records = g_steal_pointer(&yield->statement.records);
	statement->changes = yield->statement.changes;
	statement->last_insert_rowid = yield->statement.last_insert_rowid;
	statement->lost = yield->statement.lost;
	statement->sent = yield->statement.sent;
	db_yield_unref(yield);
	return ok;
}

/*
 * Sends @statement on the primary connection's worker and waits for it.
 * The caller holds the turn, as it did when it called the backend itself.
 */
static gboolean
venture_database_send(
	VentureDatabase		 *self,
	VentureStatement	 *statement,
	GError			**error
){
	return venture_database_send_on(self, self->connection, statement, error);
}

/**
 * venture_database_get_statement_yields:
 *
 * Test hook (venture-database-test-private.h): how many statements a
 * fiber has yielded for in this process.
 *
 * Returns: the count
 */
guint
venture_database_get_statement_yields(void)
{
	return g_atomic_int_get(&db_statement_yields);
}

/**
 * venture_database_get_live_statement_yields:
 *
 * Test hook (venture-database-test-private.h): how many yielded
 * statements still have their record allocated. Zero once every
 * statement a fiber yielded for is over and its task is gone.
 *
 * Returns: the count
 */
gint
venture_database_get_live_statement_yields(void)
{
	return g_atomic_int_get(&db_yields_live);
}

/* --- Opening ------------------------------------------------------------- */

VentureDatabase *
venture_database_new(
	const gchar	 *uri,
	GError		**error
){
	g_autoptr(VentureDatabase) self = NULL;
	g_autoptr(GError) local_error = NULL;
	g_autofree gchar *safe_uri = NULL;

	g_return_val_if_fail(NULL != uri, NULL);

	self = g_object_new(VENTURE_TYPE_DATABASE, NULL);
	self->uri = g_strdup(uri);

	/*
	 * Every message below names the URI, and a connection failure is
	 * precisely when someone copies that message into a bug report or a
	 * chat window. The password must not travel with it.
	 */
	safe_uri = venture_string_redact_uri(uri);

	if (g_str_has_prefix(uri, "sqlite://"))
	{
		const gchar *path;

		self->backend = VENTURE_DATABASE_BACKEND_SQLITE;
		path = uri + strlen("sqlite://");

		/* Create the containing directory rather than failing on a
		 * fresh install where only the parent exists. */
		if ((0 != g_strcmp0(path, ":memory:")) && g_path_is_absolute(path))
		{
			g_autofree gchar *directory = NULL;

			directory = g_path_get_dirname(path);
			g_mkdir_with_parents(directory, 0700);
		}

		/*
		 * A private ":memory:" database belongs to its one connection;
		 * a second connection opened on the same engine would see a
		 * different, empty database. Name it instead, in SQLite's memdb
		 * VFS, so every connection this process opens on the engine
		 * shares it (VENTURE #98). The name is unique per database
		 * object, so two databases opened on ":memory:" stay as apart
		 * as they always were, and the memory is freed when the last
		 * connection to it closes. orm-glib opens every SQLite handle
		 * with SQLITE_OPEN_URI and a 5 s busy timeout, so a connection
		 * that meets another's write lock waits rather than fails.
		 */
		if (0 == g_strcmp0(path, ":memory:"))
		{
			static gint memory_serial = 0;
			g_autofree gchar *memdb = NULL;

			memdb = g_strdup_printf("file:/venture-%d-%d?vfs=memdb",
			                        (gint)getpid(),
			                        g_atomic_int_add(&memory_serial, 1));
			self->engine = orm_engine_new_sqlite(memdb, &local_error);
			self->in_memory = TRUE;
		}
		else
			self->engine = orm_engine_new_sqlite(path, &local_error);
	}
	else
	{
		self->backend = VENTURE_DATABASE_BACKEND_POSTGRES;
		self->engine = orm_engine_new(uri, &local_error);
	}

	if (NULL == self->engine)
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_DATABASE,
		            "Cannot open %s: %s", safe_uri,
		            (NULL != local_error) ? local_error->message
		                                  : "unknown failure");
		return NULL;
	}

	self->connection = orm_engine_connect(self->engine, &local_error);

	if (NULL == self->connection)
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_DATABASE,
		            "Cannot connect to %s: %s", safe_uri,
		            (NULL != local_error) ? local_error->message
		                                  : "unknown failure");
		return NULL;
	}

	/*
	 * Give the connection its worker thread before the first statement,
	 * so every statement it ever sends -- these pragmas, migrations,
	 * every read and write -- runs there and none on the thread that
	 * opened it (VENTURE #98, "Thread model").
	 */
	if (!venture_database_start_worker(self->connection, &local_error))
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_DATABASE,
		            "Cannot start the database thread for %s: %s", safe_uri,
		            (NULL != local_error) ? local_error->message
		                                  : "unknown failure");
		return NULL;
	}

	if (VENTURE_DATABASE_BACKEND_SQLITE == self->backend)
	{
		/* Write-ahead logging lets a reader run while a write is in
		 * flight, which matters because the web UI polls while an
		 * import or an automation is writing. Foreign keys are off by
		 * default in SQLite and have to be asked for. A memdb database
		 * keeps its own journal mode and ignores the first. */
		orm_connection_execute(self->connection, "PRAGMA journal_mode=WAL",
		                       NULL);
		orm_connection_execute(self->connection, "PRAGMA foreign_keys=ON",
		                       NULL);
		orm_connection_execute(self->connection, "PRAGMA synchronous=NORMAL",
		                       NULL);
	}

	return g_steal_pointer(&self);
}

/*
 * Inserts the password from the environment into @uri's authority, so that
 * `postgres://venture@host/db` becomes `postgres://venture:secret@host/db`.
 *
 * Returns: (transfer full) (nullable): the rewritten URI, or %NULL if there
 *   is nothing to do -- no variable named, nothing in it, or a password
 *   already present
 */
static gchar *
venture_database_uri_apply_password(
	const gchar	*uri,
	VentureConfig	*config
){
	g_autofree gchar *variable = NULL;
	g_autofree gchar *escaped = NULL;
	const gchar *password;
	const gchar *scheme_end;
	const gchar *authority;
	const gchar *at;

	g_object_get(config, "database-password-env", &variable, NULL);

	if (venture_string_is_empty(variable))
		return NULL;

	password = g_getenv(variable);

	if (venture_string_is_empty(password))
		return NULL;

	scheme_end = strstr(uri, "://");

	if (NULL == scheme_end)
		return NULL;

	authority = scheme_end + 3;
	at = strchr(authority, '@');

	/* No userinfo at all: there is no user to attach a password to, and
	 * inventing one would connect as somebody unexpected. */
	if (NULL == at)
		return NULL;

	/* A colon before the @ means a password is already spelled out. */
	if (NULL != memchr(authority, ':', (gsize)(at - authority)))
		return NULL;

	/* The password may contain characters that are not legal in a URI --
	 * `openssl rand -base64` happily produces `/` and `+`. */
	escaped = g_uri_escape_string(password, NULL, FALSE);

	return g_strdup_printf("%.*s:%s%s",
	                       (int)(at - uri), uri, escaped, at);
}

gchar *
venture_database_build_uri(VentureConfig *config)
{
	g_autofree gchar *uri = NULL;
	const gchar *configured;

	g_return_val_if_fail(VENTURE_IS_CONFIG(config), NULL);

	configured = venture_config_get_database_uri(config);

	/* A relative SQLite path is resolved against the state directory, so
	 * the default configuration works from any working directory. */
	if (g_str_has_prefix(configured, "sqlite://"))
	{
		const gchar *path;

		path = configured + strlen("sqlite://");

		if ((0 != g_strcmp0(path, ":memory:")) && !g_path_is_absolute(path))
		{
			g_autofree gchar *resolved = NULL;

			resolved = venture_config_resolve_path(config, path);
			uri = g_strconcat("sqlite://", resolved, NULL);
		}
	}

	if (NULL == uri)
		uri = g_strdup(configured);

	/*
	 * The password comes from the environment variable named by
	 * database.password_env, never from the configuration file. This is
	 * the whole point of that setting: a URI in a file that is in git
	 * must not carry a credential, and a URI in `podman inspect` output
	 * must not either.
	 *
	 * A password already present in the URI wins, so someone who
	 * deliberately spelled one out is not overridden by a stray variable
	 * in their environment.
	 */
	if (!g_str_has_prefix(uri, "sqlite://"))
	{
		g_autofree gchar *with_password = NULL;

		with_password = venture_database_uri_apply_password(uri, config);

		if (NULL != with_password)
		{
			g_free(uri);
			uri = g_steal_pointer(&with_password);
		}
	}

	return g_steal_pointer(&uri);
}

VentureDatabase *
venture_database_new_for_config(
	VentureConfig	 *config,
	GError		**error
){
	g_autofree gchar *uri = NULL;

	g_return_val_if_fail(VENTURE_IS_CONFIG(config), NULL);

	uri = venture_database_build_uri(config);

	return venture_database_new(uri, error);
}

void
venture_database_add_save_validator(
	VentureDatabase		*self,
	GType			 entity_type,
	VentureSaveValidator	 validate,
	gpointer		 user_data,
	GDestroyNotify		 destroy
){
	VentureDatabaseValidator *validator;

	g_return_if_fail(VENTURE_IS_DATABASE(self));
	g_return_if_fail(g_type_is_a(entity_type, VENTURE_TYPE_ENTITY));
	g_return_if_fail(NULL != validate);

	validator = g_new0(VentureDatabaseValidator, 1);
	validator->entity_type = entity_type;
	validator->validate = validate;
	validator->user_data = user_data;
	validator->destroy = destroy;

	g_ptr_array_add(self->validators, validator);
}

void
venture_database_add_save_step(
	VentureDatabase		*self,
	GType			 entity_type,
	VentureSaveValidator	 step,
	gpointer		 user_data,
	GDestroyNotify		 destroy
){
	VentureDatabaseValidator *entry;

	g_return_if_fail(VENTURE_IS_DATABASE(self));
	g_return_if_fail(g_type_is_a(entity_type, VENTURE_TYPE_ENTITY));
	g_return_if_fail(NULL != step);

	entry = g_new0(VentureDatabaseValidator, 1);
	entry->entity_type = entity_type;
	entry->validate = step;
	entry->user_data = user_data;
	entry->destroy = destroy;

	g_ptr_array_add(self->save_steps, entry);
}

VentureDatabaseBackend
venture_database_get_backend(VentureDatabase *self)
{
	g_return_val_if_fail(VENTURE_IS_DATABASE(self),
	                     VENTURE_DATABASE_BACKEND_SQLITE);

	return self->backend;
}

/* --- Per-stack context and the writer turn (VENTURE #98 step 3) -------- */

#define VENTURE_DB_CONTEXT_PERMITS (12)

struct _VentureDbContext
{
	guint			 depth;
	GThread			*owner;
	OrmTransaction		*transaction;
	VentureEntity		*stripe_write_permit;
	gpointer		 permits[VENTURE_DB_CONTEXT_PERMITS];
	GDestroyNotify		 permit_destroy[VENTURE_DB_CONTEXT_PERMITS];
	/* Levels of the turn given back while this fiber is suspended
	 * (db_park_turns()), taken again when it resumes. */
	gint			 parked_turn;
	/* How many times this stack took the turn for a write or a begin
	 * (venture_database_stack_writes()). */
	guint			 writes;
	/* What gives up this stack's reads on a read connection, or NULL
	 * (venture_database_set_read_cancellable()). Borrowed. */
	GCancellable		*read_cancellable;
	/* Statements of this stack that failed because the server is away,
	 * and changes it kept or may have kept
	 * (venture_database_stack_away()). */
	guint			 away;
	guint			 kept;
};

static void plain_stack_key_free(gpointer key);
static void writer_turn_wake_next(VentureDatabase *self);

static GMutex			 live_mu;
static GSList			*live_databases;
static __thread VentureFiber	*db_tls_fiber;
static GPrivate			 plain_stack_key = G_PRIVATE_INIT(plain_stack_key_free);
static VentureDbContext		 fallen_context;

static void
venture_database_context_free(gpointer data)
{
	VentureDbContext *ctx = data;
	guint i;

	/* Switching stacks does not come through here. A free means the
	 * fiber is gone, or the database is. An open transaction then has
	 * nobody left to commit it. */
	if (0 != ctx->depth)
		g_critical("A stack was dropped with a transaction still open");
	g_clear_object(&ctx->transaction);
	for (i = 0; i < VENTURE_DB_CONTEXT_PERMITS; i++)
	{
		if (NULL != ctx->permit_destroy[i] && NULL != ctx->permits[i])
			ctx->permit_destroy[i](ctx->permits[i]);
		ctx->permits[i] = NULL;
		ctx->permit_destroy[i] = NULL;
	}
	g_free(ctx);
}

/*
 * A fiber that leaves its stack while it holds the writer turn, and has no
 * transaction open, gives every level of it back here and takes them again
 * in db_resume_turns() when it is resumed (VENTURE #98 step 4a). A request
 * that writes takes the turn for its whole run; when it yields for a
 * provider, a hold or a wait, the turn must not stay with a stack that is
 * not running, or the next fiber to write on this thread would find it
 * held by a fiber it cannot wait for. Those yields are the points where
 * another writer could already run between two statements of one request,
 * so nothing interleaves that did not before. A fiber with a transaction
 * open keeps the turn: its yields block instead (venture_fiber_wait_begin(),
 * the Stripe transport), and a hold is never taken inside one.
 *
 * Called on the fibers' thread, with db_tls_fiber still naming @stack.
 */
static void
db_park_turns(gpointer stack)
{
	GSList *l;

	g_mutex_lock(&live_mu);
	for (l = live_databases; NULL != l; l = l->next)
	{
		VentureDatabase *db = l->data;
		VentureDbContext *ctx;
		gint depth;

		if (g_atomic_pointer_get(&db->turn_owner) != stack)
			continue;
		depth = g_atomic_int_get(&db->turn_depth);
		if (depth <= 0)
			continue;
		g_mutex_lock(&db->contexts_mu);
		ctx = (NULL != db->contexts) ? g_hash_table_lookup(db->contexts, stack) : NULL;
		if (NULL != ctx && ctx->depth > 0)
		{
			/* A transaction is open: it keeps the turn. */
			g_mutex_unlock(&db->contexts_mu);
			continue;
		}
		if (NULL == ctx && NULL != db->contexts)
		{
			ctx = g_new0(VentureDbContext, 1);
			g_hash_table_insert(db->contexts, stack, ctx);
		}
		if (NULL != ctx)
			ctx->parked_turn = depth;
		g_mutex_unlock(&db->contexts_mu);
		g_atomic_int_set(&db->turn_depth, 0);
		g_atomic_pointer_set(&db->turn_owner, NULL);
		while (depth-- > 0)
			g_rec_mutex_unlock(&db->lock);
		writer_turn_wake_next(db);
	}
	g_mutex_unlock(&live_mu);
}

/*
 * Takes back the levels db_park_turns() gave up for @stack. The databases
 * are collected first and the turn taken outside live_mu: another thread
 * holding a turn makes this wait, and must not find live_mu held while it
 * does. A database this stack parked a turn on is alive for as long as
 * the stack's request is, which outlasts this call.
 */
static void
db_resume_turns(gpointer stack)
{
	g_autoptr(GPtrArray) parked = NULL;
	g_autoptr(GArray) levels = NULL;
	GSList *l;
	guint i;

	g_mutex_lock(&live_mu);
	for (l = live_databases; NULL != l; l = l->next)
	{
		VentureDatabase *db = l->data;
		VentureDbContext *ctx;
		gint depth = 0;

		g_mutex_lock(&db->contexts_mu);
		ctx = (NULL != db->contexts) ? g_hash_table_lookup(db->contexts, stack) : NULL;
		if (NULL != ctx)
		{
			depth = ctx->parked_turn;
			ctx->parked_turn = 0;
		}
		g_mutex_unlock(&db->contexts_mu);
		if (depth <= 0)
			continue;
		if (NULL == parked)
		{
			parked = g_ptr_array_new();
			levels = g_array_new(FALSE, FALSE, sizeof(gint));
		}
		g_ptr_array_add(parked, db);
		g_array_append_val(levels, depth);
	}
	g_mutex_unlock(&live_mu);
	if (NULL == parked)
		return;

	for (i = 0; i < parked->len; i++)
	{
		VentureDatabase *db = g_ptr_array_index(parked, i);
		gint depth = g_array_index(levels, gint, i);
		gint taken;

		g_rec_mutex_lock(&db->lock);
		if (g_atomic_int_get(&db->turn_depth) > 0 &&
		    g_atomic_pointer_get(&db->turn_owner) != stack)
		{
			VentureDbContext *ctx;

			/* Another stack on this thread holds it: since VENTURE
			 * #98 step 5 a fiber parked on its own statement keeps
			 * the turn. This stack cannot wait here, inside the
			 * switch: its levels stay parked, and its next call
			 * that needs the turn takes them back, in line
			 * (db_reclaim_parked()). */
			g_rec_mutex_unlock(&db->lock);
			g_mutex_lock(&db->contexts_mu);
			ctx = (NULL != db->contexts) ? g_hash_table_lookup(db->contexts, stack) : NULL;
			if (NULL != ctx)
				ctx->parked_turn = depth;
			g_mutex_unlock(&db->contexts_mu);
			continue;
		}
		for (taken = 1; taken < depth; taken++)
			g_rec_mutex_lock(&db->lock);
		g_atomic_pointer_set(&db->turn_owner, stack);
		g_atomic_int_set(&db->turn_depth, depth);
	}
}

static void
db_on_stack(VentureFiber *leaving, VentureFiber *entering, gpointer data)
{
	/* Consumed by the first switch after it is set, which is the yield
	 * of the fiber that set it: no other stack may inherit it. */
	gboolean for_statement = db_yield_for_statement;

	db_yield_for_statement = FALSE;
	(void)data;
	/* A plain stack never parks: it cannot be suspended, and a fiber it
	 * wakes from inside its turn is refused as before. A fiber leaving
	 * to wait for its own statement keeps its turn (VENTURE #98 step 5):
	 * the statement is part of what it holds the turn for. */
	if (NULL != leaving && !for_statement)
		db_park_turns(leaving);
	db_tls_fiber = entering;
	if (NULL != entering)
		db_resume_turns(entering);
}

static void
db_install_stack_hook_once(void)
{
	static gsize once = 0;

	if (g_once_init_enter(&once))
	{
		venture_fiber_set_stack_hook(db_on_stack, NULL);
		db_tls_fiber = venture_fiber_stack();
		g_once_init_leave(&once, 1);
	}
}

static gpointer
db_stack_key(void)
{
	gpointer key;
	VentureFiber *fiber;

	db_install_stack_hook_once();
	if (NULL != db_tls_fiber)
		return db_tls_fiber;
	/* Entered this fiber before the hook existed: the switch that
	 * got us here did not record it. The next switch will. */
	fiber = venture_fiber_stack();
	if (NULL != fiber)
	{
		db_tls_fiber = fiber;
		return fiber;
	}
	key = g_private_get(&plain_stack_key);
	if (NULL == key)
	{
		key = g_new(gint, 1);
		g_private_set(&plain_stack_key, key);
	}
	return key;
}

static VentureDbContext *
venture_database_context(VentureDatabase *self)
{
	gpointer key;
	VentureDbContext *ctx;

	key = db_stack_key();
	g_mutex_lock(&self->contexts_mu);
	if (NULL == self->contexts)
	{
		g_mutex_unlock(&self->contexts_mu);
		g_critical("The database context was used after it was dropped");
		return &fallen_context;
	}
	ctx = g_hash_table_lookup(self->contexts, key);
	if (NULL == ctx)
	{
		ctx = g_new0(VentureDbContext, 1);
		g_hash_table_insert(self->contexts, key, ctx);
	}
	g_mutex_unlock(&self->contexts_mu);
	return ctx;
}

static void
venture_database_context_open(VentureDatabase *self)
{
	g_mutex_init(&self->contexts_mu);
	self->contexts = g_hash_table_new_full(g_direct_hash, g_direct_equal,
		NULL, venture_database_context_free);
	g_mutex_lock(&live_mu);
	live_databases = g_slist_prepend(live_databases, self);
	g_mutex_unlock(&live_mu);
	db_install_stack_hook_once();
}

static void
venture_database_drop_contexts(VentureDatabase *self)
{
	guint i;

	g_mutex_lock(&live_mu);
	live_databases = g_slist_remove(live_databases, self);
	g_mutex_lock(&self->contexts_mu);
	/* The installed refs are not in any stack context, so the hash
	 * destroy does not free them. Their notifies only clear a weak
	 * ref; they do not take this mutex again. */
	for (i = 0; i < VENTURE_DB_CONTEXT_PERMITS; i++)
	{
		if (NULL != self->installed_destroy[i] &&
		    NULL != self->installed_permit[i])
			self->installed_destroy[i](self->installed_permit[i]);
		self->installed_permit[i] = NULL;
		self->installed_destroy[i] = NULL;
	}
	if (NULL != self->contexts)
	{
		g_hash_table_destroy(self->contexts);
		self->contexts = NULL;
	}
	g_mutex_unlock(&self->contexts_mu);
	g_mutex_unlock(&live_mu);
	g_mutex_clear(&self->contexts_mu);
}

/* --- Strict mode (VENTURE #98 step 4) ------------------------------------ */

/*
 * Every main-loop entry point that can reach the database runs on a fiber
 * (conversion step 4); step 8 makes a call that does not an error. Until
 * then strict mode finds them: a test-only switch under which a stack
 * that takes the writer turn from a main-loop dispatch, on a plain stack,
 * is reported with where it was called from.
 *
 * "From a main-loop dispatch" is g_main_depth() > 0 while this thread owns
 * the default main context. Start-up, migrations and the command-line
 * tools run before or without a main loop (depth 0) and are never
 * reported; neither is a test body, which is not dispatched. A fiber's
 * stack, including a nested loop it runs, is never reported.
 *
 * The switch is the environment variable VENTURE_DB_STRICT, read once:
 * "1" or "critical" logs a g_critical() for each one (fatal in a test),
 * "log" appends a line to the file named by VENTURE_DB_STRICT_LOG (or
 * standard error) and goes on, which is how `make strict-check` counts the
 * whole suite. venture_database_set_strict() overrides it, for tests.
 */

#define VENTURE_DB_STRICT_FRAMES (64)

static gint	db_strict_mode = -1;	/* atomic; -1: not read yet */
static guint	db_strict_reports;	/* atomic */

static VentureDatabaseStrict
db_strict_get(void)
{
	gint mode = g_atomic_int_get(&db_strict_mode);

	if (mode < 0)
	{
		const gchar *env = g_getenv("VENTURE_DB_STRICT");

		mode = VENTURE_DATABASE_STRICT_OFF;
		if (0 == g_strcmp0(env, "1") || 0 == g_strcmp0(env, "critical"))
			mode = VENTURE_DATABASE_STRICT_CRITICAL;
		else if (0 == g_strcmp0(env, "log"))
			mode = VENTURE_DATABASE_STRICT_LOG;
		(void)g_atomic_int_compare_and_exchange(&db_strict_mode, -1, mode);
		mode = g_atomic_int_get(&db_strict_mode);
	}
	return (VentureDatabaseStrict)mode;
}

/**
 * venture_database_set_strict:
 * @mode: how a plain-stack database call from a main-loop dispatch is
 *   reported
 *
 * Test-only: overrides VENTURE_DB_STRICT for the whole process.
 */
void
venture_database_set_strict(VentureDatabaseStrict mode)
{
	g_atomic_int_set(&db_strict_mode, (gint)mode);
}

/**
 * venture_database_get_strict_reports:
 *
 * Returns: how many calls strict mode has reported in this process
 */
guint
venture_database_get_strict_reports(void)
{
	return g_atomic_int_get(&db_strict_reports);
}

/*
 * The call chain above the database layer, one frame per entry: a symbol
 * and its library where the dynamic linker knows one (exported names of
 * shared libraries), else the object and its offset, which
 * tools/db-strict-report.sh turns into a function name with addr2line.
 */
static gchar *
db_strict_call_site(void)
{
	gpointer frames[VENTURE_DB_STRICT_FRAMES];
	GString *text = g_string_new(NULL);
	gint count;
	gint i;

	count = backtrace(frames, VENTURE_DB_STRICT_FRAMES);
	/* 0 is this function, 1 the check, 2 the turn lock. */
	for (i = 3; i < count; i++)
	{
		Dl_info info;

		if (text->len > 0)
			g_string_append_c(text, ' ');
		if (0 != dladdr(frames[i], &info) && NULL != info.dli_fname)
		{
			if (NULL != info.dli_sname)
			{
				const gchar *base = strrchr(info.dli_fname, '/');

				g_string_append_printf(text, "%s+0x%lx(%s)", info.dli_sname,
					(gulong)((guintptr)frames[i] - (guintptr)info.dli_saddr),
					(NULL != base) ? base + 1 : info.dli_fname);
			}
			else
				g_string_append_printf(text, "%s+0x%lx", info.dli_fname,
					(gulong)((guintptr)frames[i] - (guintptr)info.dli_fbase));
		}
		else
			g_string_append_printf(text, "%p", frames[i]);
	}
	return g_string_free(text, FALSE);
}

/* Called by a stack about to take the turn it does not hold yet. */
static void
db_strict_check(VentureDatabase *self)
{
	VentureDatabaseStrict mode = db_strict_get();
	g_autofree gchar *site = NULL;
	GSource *source;
	const gchar *source_name;

	(void)self;
	if (VENTURE_DATABASE_STRICT_OFF == mode)
		return;
	if (g_main_depth() <= 0 || NULL != venture_fiber_stack())
		return;
	if (!g_main_context_is_owner(g_main_context_default()))
		return;

	g_atomic_int_inc(&db_strict_reports);
	source = g_main_current_source();
	source_name = (NULL != source) ? g_source_get_name(source) : NULL;
	site = db_strict_call_site();

	if (VENTURE_DATABASE_STRICT_CRITICAL == mode)
	{
		g_critical("A database call from a main-loop dispatch outside a fiber "
		           "(source \"%s\"): %s",
		           (NULL != source_name) ? source_name : "unnamed", site);
		return;
	}

	{
		const gchar *path = g_getenv("VENTURE_DB_STRICT_LOG");
		g_autofree gchar *line = g_strdup_printf("STRICT\t%s\t%s\n",
			(NULL != source_name) ? source_name : "unnamed", site);

		if (NULL != path && '\0' != *path)
		{
			FILE *out = fopen(path, "a");

			if (NULL != out)
			{
				fputs(line, out);
				fclose(out);
				return;
			}
		}
		g_printerr("%s", line);
	}
}

void
venture_database_strict_undeclared_write(const gchar *route)
{
	VentureDatabaseStrict mode = db_strict_get();

	g_return_if_fail(NULL != route);

	if (VENTURE_DATABASE_STRICT_OFF == mode)
		return;
	g_atomic_int_inc(&db_strict_reports);

	if (VENTURE_DATABASE_STRICT_CRITICAL == mode)
	{
		g_critical("%s wrote without being declared writing: add it to "
		           "venture_web_writing_gets (src/web/venture-web-later.inc)", route);
		return;
	}

	/* One line per request, as a plain-stack dispatch is: the report
	 * counts them and names each route once. */
	{
		const gchar *path = g_getenv("VENTURE_DB_STRICT_LOG");
		g_autofree gchar *line = g_strdup_printf("UNDECLARED\t%s\n", route);

		if (NULL != path && '\0' != *path)
		{
			FILE *out = fopen(path, "a");

			if (NULL != out)
			{
				fputs(line, out);
				fclose(out);
				return;
			}
		}
		g_printerr("%s", line);
	}
}

/**
 * venture_database_turn_is_held:
 * @self: a database
 *
 * Returns: %TRUE when any stack holds the writer turn
 */
gboolean
venture_database_turn_is_held(VentureDatabase *self)
{
	g_return_val_if_fail(VENTURE_IS_DATABASE(self), FALSE);

	return g_atomic_int_get(&self->turn_depth) > 0;
}

static gboolean writer_turn_take(VentureDatabase *self, GError **error);

/*
 * Takes back, in line, the levels of the turn this fiber held when it
 * last yielded and could not have back when it resumed: a fiber parked on
 * its own statement had it then (db_resume_turns()). Every call that
 * needs or asks about the turn comes through here first, so the levels
 * are this stack's again before anything relies on them. Only a fiber
 * parks levels.
 */
static gboolean
db_reclaim_parked(VentureDatabase *self, GError **error)
{
	VentureDbContext *ctx;
	gint depth;
	gint taken;

	if (NULL == db_tls_fiber)
		return TRUE;
	ctx = venture_database_context(self);
	depth = ctx->parked_turn;
	if (depth <= 0)
		return TRUE;
	ctx->parked_turn = 0;
	if (!writer_turn_take(self, error))
	{
		ctx->parked_turn = depth;
		return FALSE;
	}
	for (taken = 1; taken < depth; taken++)
		g_rec_mutex_lock(&self->lock);
	g_atomic_int_set(&self->turn_depth, depth);
	return TRUE;
}

static gboolean
writer_turn_held(VentureDatabase *self)
{
	(void)db_reclaim_parked(self, NULL);
	/* Unlocked: only the owning stack can match its own key. */
	return g_atomic_int_get(&self->turn_depth) > 0
		&& g_atomic_pointer_get(&self->turn_owner) == db_stack_key();
}

static gboolean
writer_turn_lock(VentureDatabase *self, GError **error)
{
	if (!db_reclaim_parked(self, error))
		return FALSE;
	return writer_turn_take(self, error);
}

static gboolean
writer_turn_take(VentureDatabase *self, GError **error)
{
	gpointer stack;
	gint depth;
	gpointer owner;
	gint64 plain_wait_deadline = 0;

	stack = db_stack_key();
	/* Unlocked: only the owning stack can match its own key. */
	depth = g_atomic_int_get(&self->turn_depth);
	owner = g_atomic_pointer_get(&self->turn_owner);
	if (depth > 0 && owner == stack)
	{
		g_atomic_int_set(&self->turn_depth, depth + 1);
		g_rec_mutex_lock(&self->lock);
		return TRUE;
	}

	/* A fresh take: the one place a call enters the database. */
	db_strict_check(self);

	for (;;)
	{
		VentureFiber *fiber;

		g_rec_mutex_lock(&self->lock);
		depth = g_atomic_int_get(&self->turn_depth);
		owner = g_atomic_pointer_get(&self->turn_owner);
		if (depth <= 0 || owner == stack)
			break;
		/* Same thread, another stack holds it: the recursive mutex let
		 * this stack in. Give back only the level just taken. That
		 * holder is a fiber suspended with a transaction open (any
		 * other yield parks the turn, db_park_turns()). A fiber waits
		 * for it, in the order it asked, and is woken from the main
		 * loop when the holder lets go. A plain stack cannot wait: the
		 * holder needs the loop it is holding. */
		g_rec_mutex_unlock(&self->lock);
		fiber = venture_fiber_current();
		/*
		 * A plain stack that is not inside any dispatch -- start-up, a
		 * command-line tool, a test body between two iterations of its
		 * loop -- is the loop's outermost caller, holding nothing the
		 * fiber needs: it runs the default context itself until the
		 * holder, parked on its own statements, lets go (VENTURE #98
		 * step 5). Bounded, so a holder that never ends is still
		 * reported below rather than hanging.
		 */
		if (NULL == fiber && g_main_depth() == 0 &&
		    g_thread_self() == self->home_thread)
		{
			if (0 == plain_wait_deadline)
				plain_wait_deadline = g_get_monotonic_time() +
					VENTURE_DB_PLAIN_WAIT_SECONDS * G_TIME_SPAN_SECOND;
			if (g_get_monotonic_time() < plain_wait_deadline &&
			    g_main_context_acquire(NULL))
			{
				g_main_context_iteration(NULL, TRUE);
				g_main_context_release(NULL);
				continue;
			}
		}
		if (NULL == fiber || (gpointer)fiber != stack)
		{
			/* VENTURE #98 step 5: by now every main-loop entry point
			 * is a fiber, so a plain stack meeting a held turn is a
			 * bug for the tests to find, answered BUSY rather than
			 * left to deadlock on a fiber that needs this loop. */
			g_critical("The writer turn is held by another fiber on this thread");
			g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_BUSY,
			                    "The database is busy with another request's write");
			return FALSE;
		}
		g_mutex_lock(&self->waiters_mu);
		g_queue_push_tail(&self->turn_waiters, fiber);
		g_mutex_unlock(&self->waiters_mu);
		venture_fiber_yield();
	}
	g_atomic_pointer_set(&self->turn_owner, stack);
	g_atomic_int_set(&self->turn_depth, 1);
	return TRUE;
}

/* From the main loop: the oldest waiter, if the turn is free. */
static gboolean
writer_turn_wake_cb(gpointer data)
{
	VentureDatabase *self = data;
	VentureFiber *fiber = NULL;

	g_mutex_lock(&self->waiters_mu);
	self->wake_scheduled = FALSE;
	if (0 == g_atomic_int_get(&self->turn_depth))
		fiber = g_queue_pop_head(&self->turn_waiters);
	g_mutex_unlock(&self->waiters_mu);
	/* Still held (somebody took it first): its release schedules the
	 * next wake. The woken fiber asks again; held once more, it queues
	 * again behind whoever arrived since. */
	if (NULL != fiber)
		venture_fiber_wake(fiber);
	return G_SOURCE_REMOVE;
}

/* After the turn is let go: wakes the oldest waiting fiber from the main
 * loop, at the default priority as requests are. Any thread. */
static void
writer_turn_wake_next(VentureDatabase *self)
{
	GSource *source;

	g_mutex_lock(&self->waiters_mu);
	if (self->wake_scheduled || g_queue_is_empty(&self->turn_waiters))
	{
		g_mutex_unlock(&self->waiters_mu);
		return;
	}
	self->wake_scheduled = TRUE;
	g_mutex_unlock(&self->waiters_mu);
	source = g_idle_source_new();
	g_source_set_priority(source, G_PRIORITY_DEFAULT);
	g_source_set_callback(source, writer_turn_wake_cb, g_object_ref(self), g_object_unref);
	g_source_set_static_name(source, "venture-writer-turn");
	g_source_attach(source, NULL);
	g_source_unref(source);
}

/* writer_turn_lock() for a write or a begin: counted for the stack
 * (venture_database_stack_writes()). */
static gboolean
writer_turn_lock_write(VentureDatabase *self, GError **error)
{
	venture_database_context(self)->writes++;
	return writer_turn_lock(self, error);
}

static void
writer_turn_unlock(VentureDatabase *self)
{
	gpointer stack;
	gint depth;

	/* A level still parked is taken back before it is let go. */
	(void)db_reclaim_parked(self, NULL);
	stack = db_stack_key();
	depth = g_atomic_int_get(&self->turn_depth);
	if (g_atomic_pointer_get(&self->turn_owner) != stack || 0 == depth)
	{
		g_critical("The writer turn is not held by this stack");
		return;
	}
	depth--;
	g_atomic_int_set(&self->turn_depth, depth);
	if (0 == depth)
		g_atomic_pointer_set(&self->turn_owner, NULL);
	g_rec_mutex_unlock(&self->lock);
	if (0 == depth)
		writer_turn_wake_next(self);
}

struct _VentureDatabaseTurn
{
	VentureDatabase	*database;
	gboolean	 held;
};

static VentureDatabaseTurn *
venture_database_turn_acquire(VentureDatabase *self, GError **error)
{
	VentureDatabaseTurn *turn;

	if (!writer_turn_lock(self, error))
		return NULL;
	turn = g_new0(VentureDatabaseTurn, 1);
	turn->database = self;
	turn->held = TRUE;
	return turn;
}

void
venture_database_turn_free(VentureDatabaseTurn *turn)
{
	if (NULL == turn)
		return;
	if (turn->held)
		writer_turn_unlock(turn->database);
	g_free(turn);
}

gboolean
venture_database_wait_idle(
	VentureDatabase	*self,
	guint		 seconds
){
	gint64 deadline;

	g_return_val_if_fail(VENTURE_IS_DATABASE(self), FALSE);

	/* Only the loop's outermost caller on the fibers' thread may run the
	 * loop; anywhere else there is nothing it can wait out. */
	if (g_thread_self() != self->home_thread || g_main_depth() > 0 ||
	    NULL != venture_fiber_current())
		return 0 == g_atomic_int_get(&self->statements_parked) &&
		       0 == g_atomic_int_get(&self->turn_depth);
	deadline = g_get_monotonic_time() + (gint64)seconds * G_TIME_SPAN_SECOND;
	while ((0 != g_atomic_int_get(&self->statements_parked) ||
	        0 != g_atomic_int_get(&self->turn_depth)) &&
	       g_get_monotonic_time() < deadline)
	{
		if (!g_main_context_acquire(NULL))
			break;
		g_main_context_iteration(NULL, FALSE);
		g_main_context_release(NULL);
		g_usleep(1000);
	}
	return 0 == g_atomic_int_get(&self->statements_parked) &&
	       0 == g_atomic_int_get(&self->turn_depth);
}

void
venture_database_turn_take(VentureDatabase *self)
{
	g_return_if_fail(VENTURE_IS_DATABASE(self));
	(void)writer_turn_lock(self, NULL);
}

void
venture_database_turn_give(VentureDatabase *self)
{
	g_return_if_fail(VENTURE_IS_DATABASE(self));
	/* Nothing to give when the take was refused: this stack holds no
	 * level then (a take nested in a held turn is never refused). */
	if (writer_turn_held(self))
		writer_turn_unlock(self);
}

guint
venture_database_stack_writes(VentureDatabase *self)
{
	g_return_val_if_fail(VENTURE_IS_DATABASE(self), 0);
	return venture_database_context(self)->writes;
}

gboolean
venture_database_turn_is_mine(VentureDatabase *self)
{
	g_return_val_if_fail(VENTURE_IS_DATABASE(self), FALSE);
	return writer_turn_held(self);
}

guint
venture_database_get_turn_waiters(VentureDatabase *self)
{
	guint n;

	g_return_val_if_fail(VENTURE_IS_DATABASE(self), 0);
	g_mutex_lock(&self->waiters_mu);
	n = g_queue_get_length(&self->turn_waiters);
	g_mutex_unlock(&self->waiters_mu);
	return n;
}

gint
venture_database_get_turn_depth(VentureDatabase *self)
{
	g_return_val_if_fail(VENTURE_IS_DATABASE(self), 0);
	return g_atomic_int_get(&self->turn_depth);
}

/* Set once at install, read from whatever stack handles the request. */
static gboolean
permit_is_installed(gint permit)
{
	return permit == VENTURE_DB_PERMIT_FORMS_PAYMENT
		|| permit == VENTURE_DB_PERMIT_STRIPE_ACTION;
}

void
venture_database_permit_set_full(
	VentureDatabase	*self,
	gint		 permit,
	gpointer	 value,
	GDestroyNotify	 destroy
){
	VentureDbContext *ctx;

	g_return_if_fail(VENTURE_IS_DATABASE(self));
	g_return_if_fail(permit >= 0 && permit < VENTURE_DB_CONTEXT_PERMITS);
	if (permit_is_installed(permit))
	{
		g_mutex_lock(&self->contexts_mu);
		if (self->installed_permit[permit] != value &&
		    NULL != self->installed_destroy[permit] &&
		    NULL != self->installed_permit[permit])
			self->installed_destroy[permit](
				self->installed_permit[permit]);
		self->installed_permit[permit] = value;
		self->installed_destroy[permit] =
			(NULL == value) ? NULL : destroy;
		g_mutex_unlock(&self->contexts_mu);
		return;
	}
	ctx = venture_database_context(self);
	if (ctx->permits[permit] != value &&
	    NULL != ctx->permit_destroy[permit] &&
	    NULL != ctx->permits[permit])
		ctx->permit_destroy[permit](ctx->permits[permit]);
	ctx->permits[permit] = value;
	ctx->permit_destroy[permit] = (NULL == value) ? NULL : destroy;
}

void
venture_database_permit_set(
	VentureDatabase	*self,
	gint		 permit,
	gpointer	 value
){
	venture_database_permit_set_full(self, permit, value, NULL);
}

gpointer
venture_database_permit_get(
	VentureDatabase	*self,
	gint		 permit
){
	gpointer value;

	g_return_val_if_fail(VENTURE_IS_DATABASE(self), NULL);
	g_return_val_if_fail(permit >= 0 && permit < VENTURE_DB_CONTEXT_PERMITS, NULL);
	if (permit_is_installed(permit))
	{
		g_mutex_lock(&self->contexts_mu);
		value = self->installed_permit[permit];
		g_mutex_unlock(&self->contexts_mu);
		return value;
	}

	return venture_database_context(self)->permits[permit];
}

static void
db_drop_stack_key(gpointer key)
{
	GSList *link;

	if (NULL == key)
		return;
	g_mutex_lock(&live_mu);
	for (link = live_databases; NULL != link; link = link->next)
	{
		VentureDatabase *database = link->data;

		g_mutex_lock(&database->contexts_mu);
		if (NULL != database->contexts)
			g_hash_table_remove(database->contexts, key);
		g_mutex_unlock(&database->contexts_mu);
	}
	g_mutex_unlock(&live_mu);
}

/* The thread is gone. Drop every context that key named, then the key. */
static void
plain_stack_key_free(gpointer key)
{
	db_drop_stack_key(key);
	g_free(key);
}

void
venture_database_fiber_disposed(gpointer fiber)
{
	db_drop_stack_key(fiber);
}

gboolean
venture_database_run_on_writer(
	VentureDatabase			 *self,
	VentureDatabaseWriterFunc	  func,
	gpointer			  user_data,
	GError				**error
){
	g_autoptr(VentureDatabaseTurn) turn = NULL;

	g_return_val_if_fail(VENTURE_IS_DATABASE(self), FALSE);
	g_return_val_if_fail(NULL != func, FALSE);
	turn = venture_database_turn_acquire(self, error);
	if (NULL == turn)
		return FALSE;
	return func(self, self->connection, user_data, error);
}

typedef struct
{
	const gchar	*table;
	GHashTable	*columns;
} WriterColumns;

static gboolean
writer_columns_cb(
	VentureDatabase	 *database,
	OrmConnection	 *connection,
	gpointer	  data,
	GError		**error
){
	WriterColumns *call = data;

	(void)database;
	call->columns = venture_schema_get_existing_columns(connection, call->table, error);
	return NULL != call->columns;
}

GHashTable *
venture_database_writer_columns(
	VentureDatabase	 *self,
	const gchar	 *table,
	GError		**error
){
	WriterColumns call;

	call.table = table;
	call.columns = NULL;
	if (!venture_database_run_on_writer(self, writer_columns_cb, &call, error))
		return NULL;
	return call.columns;
}

static gboolean
writer_inspector_cb(
	VentureDatabase	 *database,
	OrmConnection	 *connection,
	gpointer	  data,
	GError		**error
){
	OrmInspector **inspector = data;

	(void)database;
	*inspector = orm_inspector_new(connection, error);
	return NULL != *inspector;
}

OrmInspector *
venture_database_writer_inspector(
	VentureDatabase	 *self,
	GError		**error
){
	OrmInspector *inspector = NULL;

	if (!venture_database_run_on_writer(self, writer_inspector_cb, &inspector, error))
		return NULL;
	return inspector;
}

/*
 * The schema's tables, through the statement path rather than an
 * OrmInspector (VENTURE #365). An inspector runs its catalogue queries on
 * the calling thread; this sends one read like any other, so a fiber
 * yields while it runs. Base tables only -- what an optional module's
 * migration makes.
 */
static const gchar *
venture_database_tables_sql(VentureDatabase *self, gboolean one)
{
	if (VENTURE_DATABASE_BACKEND_POSTGRES == self->backend)
		return one
			? "SELECT c.relname::text FROM pg_catalog.pg_class c "
			  "JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace "
			  "WHERE c.relkind IN ('r', 'p') "
			  "AND n.nspname = current_schema() AND c.relname = $1"
			: "SELECT c.relname::text FROM pg_catalog.pg_class c "
			  "JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace "
			  "WHERE c.relkind IN ('r', 'p') "
			  "AND n.nspname = current_schema()";
	return one
		? "SELECT name FROM sqlite_master WHERE type = 'table' AND name = ?"
		: "SELECT name FROM sqlite_master WHERE type = 'table'";
}

GHashTable *
venture_database_list_tables(
	VentureDatabase	 *self,
	GError		**error
){
	g_autoptr(OrmResult) result = NULL;
	GHashTable *tables;

	g_return_val_if_fail(VENTURE_IS_DATABASE(self), NULL);

	result = venture_database_query_raw(self,
		venture_database_tables_sql(self, FALSE), NULL, error);
	if (NULL == result)
		return NULL;
	tables = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	while (orm_result_next(result))
	{
		const gchar *name = orm_row_get_string(orm_result_get_row(result), 0);

		if (NULL != name)
			g_hash_table_add(tables, g_strdup(name));
	}
	return tables;
}

gboolean
venture_database_has_table(
	VentureDatabase	 *self,
	const gchar	 *table,
	gboolean	 *exists,
	GError		**error
){
	g_autoptr(OrmResult) result = NULL;
	GList *params;

	g_return_val_if_fail(VENTURE_IS_DATABASE(self), FALSE);
	g_return_val_if_fail(NULL != table, FALSE);
	g_return_val_if_fail(NULL != exists, FALSE);

	*exists = FALSE;
	params = g_list_append(NULL, orm_value_new_string(table));
	result = venture_database_query_raw(self,
		venture_database_tables_sql(self, TRUE), params, error);
	g_list_free_full(params, (GDestroyNotify)orm_value_free);
	if (NULL == result)
		return FALSE;
	*exists = orm_result_next(result);
	return TRUE;
}

typedef struct
{
	GType type;
} WriterType;

static gboolean
writer_create_table_cb(
	VentureDatabase	 *database,
	OrmConnection	 *connection,
	gpointer	  data,
	GError		**error
){
	WriterType *call = data;

	(void)database;
	return venture_schema_create_table(connection, call->type, error);
}

gboolean
venture_database_writer_create_table(
	VentureDatabase	 *self,
	GType		  type,
	GError		**error
){
	WriterType call;

	call.type = type;
	return venture_database_run_on_writer(self, writer_create_table_cb, &call, error);
}

static gboolean
writer_in_transaction_cb(
	VentureDatabase	 *database,
	OrmConnection	 *connection,
	gpointer	  data,
	GError		**error
){
	gboolean *active = data;

	(void)database;
	(void)error;
	*active = orm_connection_in_transaction(connection);
	return TRUE;
}

gboolean
venture_database_writer_in_transaction(VentureDatabase *self)
{
	gboolean active = FALSE;

	if (!venture_database_run_on_writer(self, writer_in_transaction_cb, &active, NULL))
		return FALSE;
	return active;
}

/* --- end of the turn ---------------------------------------------------- */

OrmConnection *
venture_database_get_connection(VentureDatabase *self)
{
	g_return_val_if_fail(VENTURE_IS_DATABASE(self), NULL);
	g_return_val_if_fail(writer_turn_held(self), NULL);

	return self->connection;
}

static OrmDialectType
venture_database_dialect(VentureDatabase *self)
{
	return (VENTURE_DATABASE_BACKEND_POSTGRES == self->backend)
		? ORM_DIALECT_POSTGRES : ORM_DIALECT_SQLITE;
}

/* --- Raw access ---------------------------------------------------------- */

/*
 * A write from the wrong thread is a g_critical, which the test harness
 * makes fatal: the bug it catches -- a worker saving a record and running
 * the main loop's handlers on its own thread -- shows up nowhere near the
 * call otherwise. Reads (count, find) are not checked; a read under the
 * lock does nothing that belongs to another thread, and a test probes the
 * lock from a second thread on purpose.
 */
static void
venture_database_check_thread(
	VentureDatabase	*self,
	const gchar	*what
){
	if (G_UNLIKELY(g_thread_self() != self->home_thread))
		g_critical("%s called on a thread other than the one that opened the "
		           "database; hand the result to the main thread instead", what);
}

/* --- Parallel reads ------------------------------------------------------ */

/*
 * Sleeps for the test hook's delay, on whichever thread is sending the
 * statement: the main thread under the primary connection's lock, or a
 * read worker on its leased connection. A slow database is then slow
 * exactly where a real one would be (VENTURE #98).
 */
static void
venture_database_statement_delay(VentureDatabase *self, OrmConnection *connection)
{
	guint delay_ms;

	if (connection != self->connection &&
	    0 != g_atomic_int_get(&self->statement_delay_writer_only))
		return;
	delay_ms = __atomic_load_n(&self->statement_delay_ms, __ATOMIC_RELAXED);
	if (delay_ms > 0)
		g_usleep((gulong)delay_ms * G_TIME_SPAN_MILLISECOND);
}

/*
 * venture_database_set_statement_delay:
 * @self: a #VentureDatabase
 * @delay_ms: milliseconds each statement sleeps before it is sent; 0 for none
 *
 * Test hook for VENTURE #98: makes every statement sent through @self --
 * on the primary connection or a read worker's leased one -- take at least
 * @delay_ms longer, so a test can tell work that waits on the database
 * from work that does not. Declared in venture-database-test-private.h,
 * which is neither installed nor introspected.
 */
void
venture_database_set_statement_delay(
	VentureDatabase	*self,
	guint		 delay_ms
){
	g_return_if_fail(VENTURE_IS_DATABASE(self));

	__atomic_store_n(&self->statement_delay_ms, delay_ms, __ATOMIC_RELAXED);
}

/*
 * venture_database_set_statement_delay_writer_only:
 * @self: a #VentureDatabase
 * @writer_only: %TRUE to delay only statements on the primary connection
 *
 * Test hook for VENTURE #98 step 5: a test that holds the writer slow and
 * asks how fast everything else is answered sets this, so the read
 * connections are not slowed by the same delay.
 */
void
venture_database_set_statement_delay_writer_only(
	VentureDatabase	*self,
	gboolean	 writer_only
){
	g_return_if_fail(VENTURE_IS_DATABASE(self));

	g_atomic_int_set(&self->statement_delay_writer_only, writer_only ? 1 : 0);
}

/*
 * venture_database_get_records_built_off_main:
 *
 * Test hook for the step 5 addendum: how many records have been built on
 * a thread other than their database's own, in this process.
 *
 * Returns: the count
 */
guint64
venture_database_get_records_built_off_main(void)
{
	return __atomic_load_n(&db_records_built_off_main, __ATOMIC_RELAXED);
}

/*
 * venture_database_test_build_records:
 * @self: a #VentureDatabase
 * @entity_type: a frozen record type
 * @rows: a buffered result
 *
 * Test hook for the step 5 addendum: builds records of @entity_type from
 * every remaining row of @rows on the calling thread, exactly as a
 * connection's thread does, so a test can build on several threads at
 * once under a race detector.
 *
 * Returns: (transfer full): the records
 */
GPtrArray *
venture_database_test_build_records(
	VentureDatabase	*self,
	GType		 entity_type,
	OrmResult	*rows
){
	g_return_val_if_fail(VENTURE_IS_DATABASE(self), NULL);
	g_return_val_if_fail(venture_entity_type_is_frozen(entity_type), NULL);

	return db_build_records(self, entity_type, rows, G_MAXUINT, NULL);
}

/*
 * venture_database_set_statement_hook:
 * @self: a #VentureDatabase
 * @hook: (nullable) (scope notified): called with each statement, on the
 *   thread that sends it; %NULL to stop
 * @user_data: (closure hook): data for @hook
 *
 * Test hook for VENTURE #98: lets a test see which thread every statement
 * the database layer sends runs on. Set it while no statement is running.
 * Declared in venture-database-test-private.h, which is neither installed
 * nor introspected.
 */
void
venture_database_set_statement_hook(
	VentureDatabase			*self,
	VentureDatabaseStatementHook	 hook,
	gpointer			 user_data
){
	g_return_if_fail(VENTURE_IS_DATABASE(self));

	self->statement_hook = hook;
	self->statement_hook_data = user_data;
}

/*
 * What each read connection runs before its first statement: it is made
 * read-only, and on PostgreSQL it takes the primary connection's
 * search_path. That setting belongs to one session, so a primary connection
 * put on another schema with SET would otherwise write to one set of tables
 * while the readers looked for them in another -- and a reader that cannot
 * find "users" answers a signed-in owner 403, not an error that names the
 * schema.
 *
 * Returns: (transfer full) (nullable): the SQL, or %NULL with @error set
 */
static gchar *
venture_database_reader_init_sql(
	VentureDatabase	 *self,
	GError		**error
){
	g_autoptr(OrmResult) result = NULL;
	g_autoptr(GString) path = NULL;
	const gchar *value = NULL;

	if (VENTURE_DATABASE_BACKEND_POSTGRES != self->backend)
		return g_strdup("PRAGMA query_only = 1");

	/* There are no readers yet, so this is the primary's own setting. */
	result = venture_database_query_raw(self,
		"SELECT current_setting('search_path')", NULL, error);
	if (NULL == result)
		return NULL;
	if (orm_result_next(result))
		value = orm_row_get_string(orm_result_get_row(result), 0);

	/* The value is a list of names already quoted as the server wants
	 * them; set_config() takes it whole, as one string literal. */
	path = g_string_new((NULL != value) ? value : "");
	g_string_replace(path, "'", "''", 0);
	return g_strdup_printf(
		"SET SESSION CHARACTERISTICS AS TRANSACTION READ ONLY; "
		"SELECT set_config('search_path', '%s', false)", path->str);
}

/*
 * Every read connection is read-only at the database, not just by
 * convention: a write slipping onto one is an error from SQLite or
 * PostgreSQL, before anything here could notice it.
 *
 * VENTURE #98 step 5: the connections are opened here, once, and kept.
 * Each gets its orm-glib worker thread before its first statement, as the
 * primary connection does, so every read sent on it -- from a fiber,
 * which yields, or a plain stack, which waits -- runs on that thread.
 * An in-memory database is a named memdb shared by every connection of
 * this process (venture_database_new()), so it takes readers too.
 */
gboolean
venture_database_enable_parallel_reads(
	VentureDatabase	 *self,
	guint		  connections,
	GError		**error
){
	g_autoptr(GError) local_error = NULL;
	g_autoptr(GPtrArray) readers = NULL;
	g_autofree gchar *init_sql = NULL;
	OrmConnectionPool *pool;
	guint i;

	g_return_val_if_fail(VENTURE_IS_DATABASE(self), FALSE);
	g_return_val_if_fail(connections > 0, FALSE);
	venture_database_check_thread(self, "venture_database_enable_parallel_reads()");

	if (NULL != self->read_pool)
		return TRUE;

	pool = orm_connection_pool_new(self->engine, connections, &local_error);
	if (NULL == pool)
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_DATABASE,
		            "Parallel reads are not available: %s",
		            (NULL != local_error) ? local_error->message : "no pool");
		return FALSE;
	}
	init_sql = venture_database_reader_init_sql(self, &local_error);
	if (NULL == init_sql)
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_DATABASE,
		            "Parallel reads are not available: %s",
		            (NULL != local_error) ? local_error->message
		                                  : "no search path");
		orm_connection_pool_close(pool);
		g_object_unref(pool);
		return FALSE;
	}
	orm_connection_pool_set_init_sql(pool, init_sql);
	/* A session that replaces one of these, or the writer's, starts with
	 * the same settings. */
	g_free(self->reader_session_sql);
	self->reader_session_sql = g_strdup(init_sql);
	if (VENTURE_DATABASE_BACKEND_POSTGRES == self->backend)
	{
		g_free(self->writer_session_sql);
		self->writer_session_sql = g_strdup(strstr(init_sql, "SELECT set_config("));
	}

	/* Take every connection now and never give one back until the end:
	 * a read picks the least busy of them, so none is ever waited for. */
	readers = g_ptr_array_new();
	for (i = 0; i < connections; i++)
	{
		OrmConnection *connection;

		connection = orm_connection_pool_acquire(pool, NULL, &local_error);
		if (NULL == connection ||
		    !venture_database_start_worker(connection, &local_error))
		{
			guint r;

			if (NULL != connection)
				g_ptr_array_add(readers, connection);
			for (r = 0; r < readers->len; r++)
				orm_connection_pool_release(pool, g_ptr_array_index(readers, r));
			orm_connection_pool_close(pool);
			g_object_unref(pool);
			g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_DATABASE,
			            "Parallel reads are not available: %s",
			            (NULL != local_error) ? local_error->message
			                                  : "no read connection");
			return FALSE;
		}
		g_ptr_array_add(readers, connection);
	}

	self->reader_load = g_new0(gint, connections);
	self->readers = g_steal_pointer(&readers);
	self->read_pool = pool;
	return TRUE;
}

gboolean
venture_database_has_parallel_reads(VentureDatabase *self)
{
	g_return_val_if_fail(VENTURE_IS_DATABASE(self), FALSE);

	return NULL != self->read_pool;
}

/*
 * The read connection with the fewest statements in flight, its load
 * counted up; give it back with reader_done(). NULL when there are no
 * read connections. A connection is shared by whoever picks it: its
 * worker runs their statements one after another, each in autocommit, so
 * none of them holds a snapshot another could see.
 */
static guint
reader_pick(VentureDatabase *self)
{
	guint best = 0;
	gint best_load = G_MAXINT;
	guint i;

	for (i = 0; i < self->readers->len; i++)
	{
		gint load = g_atomic_int_get(&self->reader_load[i]);

		if (load < best_load)
		{
			best = i;
			best_load = load;
			if (0 == load)
				break;
		}
	}
	g_atomic_int_inc(&self->reader_load[best]);
	return best;
}

static void
reader_done(
	VentureDatabase	*self,
	guint		 index
){
	(void)g_atomic_int_dec_and_test(&self->reader_load[index]);
}

/*
 * Whether @sql only reads, judged by its first keyword. A read goes to a
 * read connection only when this says so; anything else -- an INSERT ...
 * RETURNING sent through query_raw(), a PRAGMA, a WITH that may hide a
 * write on PostgreSQL -- keeps the writer and its turn, as before.
 */
static gboolean
sql_is_select(const gchar *sql)
{
	while (g_ascii_isspace(*sql) || '(' == *sql)
		sql++;
	return 0 == g_ascii_strncasecmp(sql, "SELECT", 6) &&
		!g_ascii_isalnum(sql[6]) && '_' != sql[6];
}

/*
 * Whether a read by the calling stack goes to a read connection: there
 * are some, the stack does not hold the writer turn (the holder reads its
 * own uncommitted writes through the writer), and the statement reads.
 */
static gboolean
read_goes_to_reader(
	VentureDatabase	*self,
	const gchar	*sql
){
	return NULL != self->readers && !writer_turn_held(self) && sql_is_select(sql);
}

/*
 * Reports a failed statement: @fallback and @local_error's message, or --
 * when the server is away -- words and a code a caller can act on. Not
 * sent, or part of a transaction the server rolled back, is BUSY: nothing
 * of it was kept, and it may be tried again. A change that was on its way
 * when the connection went is neither done nor undone as far as anybody
 * here can tell, and says so; nothing sends it again.
 */
static void
db_statement_failed(
	VentureDatabase		 *self,
	const VentureStatement	 *statement,
	gboolean		  changes,
	const gchar		 *fallback,
	const GError		 *local_error,
	GError			**error
){
	const gchar *message = (NULL != local_error) ? local_error->message : "failed";
	VentureDbContext *context;

	if (!statement->lost)
	{
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_DATABASE,
		            "%s%s", fallback, message);
		return;
	}

	context = venture_database_context(self);
	context->away++;
	if (changes && statement->sent)
	{
		context->kept++;
		g_warning("The connection to PostgreSQL was lost while a change was being saved: %s", message);
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_DATABASE,
			"The connection to the database was lost while the change was being saved. "
			"It may or may not have been saved: look before you send it again");
		return;
	}
	g_debug("PostgreSQL is away: %s", message);
	g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_BUSY,
	                    "The database cannot be reached right now");
}

gboolean
venture_database_execute(
	VentureDatabase	 *self,
	const gchar	 *sql,
	GList		 *params,
	GError		**error
){
	g_autoptr(GError) local_error = NULL;
	VentureStatement statement = { NULL };
	gboolean alone;
	gboolean ok;

	g_return_val_if_fail(VENTURE_IS_DATABASE(self), FALSE);
	g_return_val_if_fail(NULL != sql, FALSE);

	venture_database_check_thread(self, "venture_database_execute()");

	if (!writer_turn_lock_write(self, error))
		return FALSE;

	/* A failed nested post rolled back the outer transaction too. Never let
	 * its caller's remaining writes escape into implicit autocommit. */
	if (DB_TX(self)->depth > 0 && NULL == DB_TX(self)->transaction)
	{
		writer_turn_unlock(self);
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_DATABASE,
			"The transaction was already rolled back");
		return FALSE;
	}

	__atomic_add_fetch(&self->statements, 1, __ATOMIC_RELAXED);
	venture_fiber_count_statement();
	statement.kind = VENTURE_STATEMENT_EXECUTE;
	statement.sql = sql;
	statement.params = params;
	/* Outside a transaction the statement is one: sent is saved. */
	alone = NULL == DB_TX(self)->transaction;
	statement.may_reconnect = alone;
	ok = venture_database_send(self, &statement, &local_error);
	if (ok)
	{
		if (alone)
			DB_TX(self)->kept++;
		self->last_changes = statement.changes;
		self->last_insert_rowid = statement.last_insert_rowid;
	}

	writer_turn_unlock(self);

	if (!ok)
	{
		db_statement_failed(self, &statement, alone, "", local_error, error);
		return FALSE;
	}

	return TRUE;
}

/*
 * Sends a read (VENTURE_STATEMENT_QUERY or _QUERY_RECORDS): on a read
 * connection when the calling stack does not hold the writer turn and
 * there are some (read_goes_to_reader()), else on the writer under the
 * turn, as every read went before step 5. Either way a fiber yields while
 * the connection's thread runs it and a plain stack waits.
 */
static gboolean
venture_database_read(
	VentureDatabase		 *self,
	VentureStatement	 *statement,
	GError			**error
){
	g_autoptr(GError) local_error = NULL;
	gboolean changes = FALSE;
	gboolean ok;

	if (read_goes_to_reader(self, statement->sql))
	{
		guint reader;

		/*
		 * In memory there is no WAL: a read connection waits while
		 * another stack's write transaction holds memdb's lock. A plain
		 * stack on the fibers' thread would wait there with the main
		 * loop in its hands -- and the fiber that holds the transaction
		 * needs that loop to end it. As the loop's outermost caller it
		 * runs the loop instead until the transaction is over, bounded
		 * like the writer turn's wait (VENTURE #98 step 5). A fiber
		 * waits on the read connection's thread and yields meanwhile.
		 */
		if (self->in_memory && NULL == venture_fiber_current() &&
		    g_thread_self() == self->home_thread && 0 == g_main_depth())
		{
			gint64 deadline = g_get_monotonic_time() +
				VENTURE_DB_PLAIN_WAIT_SECONDS * G_TIME_SPAN_SECOND;

			while (0 != g_atomic_int_get(&self->tx_open) &&
			       g_get_monotonic_time() < deadline &&
			       g_main_context_acquire(NULL))
			{
				g_main_context_iteration(NULL, TRUE);
				g_main_context_release(NULL);
			}
		}
		/* A read connection only: the writer's statement may be inside
		 * a transaction, which PostgreSQL would then abort. */
		statement->cancellable = venture_database_context(self)->read_cancellable;
		statement->may_reconnect = TRUE;
		statement->may_resend = TRUE;
		reader = reader_pick(self);

		__atomic_add_fetch(&self->statements, 1, __ATOMIC_RELAXED);
		venture_fiber_count_statement();
		ok = venture_database_send_on(self,
			g_ptr_array_index(self->readers, reader), statement, &local_error);
		reader_done(self, reader);
		if (!ok && g_cancellable_is_cancelled(statement->cancellable))
		{
			g_clear_object(&statement->result);
			g_clear_pointer(&statement->records, g_ptr_array_unref);
			g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_TIMEOUT,
			                    "The read was given up: nobody waits for it any more");
			return FALSE;
		}
	}
	else
	{
		if (!writer_turn_lock(self, error))
			return FALSE;

		/* PostgreSQL inserts use RETURNING through this path as well. */
		if (DB_TX(self)->depth > 0 && NULL == DB_TX(self)->transaction)
		{
			writer_turn_unlock(self);
			g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_DATABASE,
				"The transaction was already rolled back");
			return FALSE;
		}

		__atomic_add_fetch(&self->statements, 1, __ATOMIC_RELAXED);
		venture_fiber_count_statement();
		statement->may_reconnect = NULL == DB_TX(self)->transaction;
		changes = statement->may_reconnect && !sql_is_select(statement->sql);
		ok = venture_database_send(self, statement, &local_error);
		if (ok && changes)
			DB_TX(self)->kept++;
		writer_turn_unlock(self);
	}

	if (!ok)
	{
		g_clear_object(&statement->result);
		g_clear_pointer(&statement->records, g_ptr_array_unref);
		db_statement_failed(self, statement, changes, "", local_error, error);
		return FALSE;
	}
	return TRUE;
}

void
venture_database_stack_away(
	VentureDatabase	*self,
	guint		*out_away,
	guint		*out_kept
){
	VentureDbContext *context;

	g_return_if_fail(VENTURE_IS_DATABASE(self));

	context = venture_database_context(self);
	*out_away = context->away;
	*out_kept = context->kept;
}

void
venture_database_set_writer_claim(
	VentureDatabase	*self,
	const gchar	*sql
){
	g_return_if_fail(VENTURE_IS_DATABASE(self));

	g_free(self->writer_claim_sql);
	self->writer_claim_sql = g_strdup(sql);
}

gboolean
venture_database_check_reachable(
	VentureDatabase	 *self,
	GError		**error
){
	g_autoptr(OrmResult) result = NULL;

	g_return_val_if_fail(VENTURE_IS_DATABASE(self), FALSE);

	result = venture_database_query_raw(self, "SELECT 1", NULL, error);
	if (NULL == result)
		return FALSE;

	/* The reads are back; a writer known to be away is asked itself,
	 * which is also what brings it back while nobody writes. */
	if (0 != g_atomic_int_get(&self->writer_away))
	{
		g_clear_object(&result);
		if (!writer_turn_lock(self, error))
			return FALSE;
		result = venture_database_query_raw(self, "SELECT 1", NULL, error);
		writer_turn_unlock(self);
	}
	return NULL != result;
}

GCancellable *
venture_database_set_read_cancellable(
	VentureDatabase	*self,
	GCancellable	*cancellable
){
	VentureDbContext *context;
	GCancellable *previous;

	g_return_val_if_fail(VENTURE_IS_DATABASE(self), NULL);
	context = venture_database_context(self);
	previous = context->read_cancellable;
	context->read_cancellable = cancellable;
	return previous;
}

OrmResult *
venture_database_query_raw(
	VentureDatabase	 *self,
	const gchar	 *sql,
	GList		 *params,
	GError		**error
){
	VentureStatement statement = { NULL };

	g_return_val_if_fail(VENTURE_IS_DATABASE(self), NULL);
	g_return_val_if_fail(NULL != sql, NULL);

	statement.kind = VENTURE_STATEMENT_QUERY;
	statement.sql = sql;
	statement.params = params;
	if (!venture_database_read(self, &statement, error))
		return NULL;
	return g_steal_pointer(&statement.result);
}

/* --- Transactions -------------------------------------------------------- */

gboolean
venture_database_begin(
	VentureDatabase	 *self,
	GError		**error
){
	g_autoptr(GError) local_error = NULL;
	VentureStatement statement = { NULL };

	g_return_val_if_fail(VENTURE_IS_DATABASE(self), FALSE);

	venture_database_check_thread(self, "venture_database_begin()");

	if (!writer_turn_lock_write(self, error))
		return FALSE;

	if (DB_TX(self)->depth > 0 && NULL == DB_TX(self)->transaction)
	{
		writer_turn_unlock(self);
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_DATABASE,
			"The transaction was already rolled back");
		return FALSE;
	}

	DB_TX(self)->depth++;

	if (DB_TX(self)->depth > 1)
	{
		/* Nested transactions are not attempted: a nested begin joins
		 * the one already running so the outermost commit stays in
		 * charge. The lock taken above is released by this begin's own
		 * matching commit or rollback, which is what keeps the
		 * recursive count balanced. */
		return TRUE;
	}

	DB_TX(self)->owner = g_thread_self();

	statement.kind = VENTURE_STATEMENT_BEGIN;
	statement.may_reconnect = TRUE;
	if (venture_database_send(self, &statement, &local_error))
		DB_TX(self)->transaction = g_steal_pointer(&statement.transaction);
	g_atomic_int_set(&self->tx_open, NULL != DB_TX(self)->transaction);
	g_clear_object(&statement.transaction);

	if (NULL == DB_TX(self)->transaction)
	{
		DB_TX(self)->depth--;
		DB_TX(self)->owner = NULL;
		writer_turn_unlock(self);
		db_statement_failed(self, &statement, FALSE, "Cannot begin a transaction: ",
		                    local_error, error);
		return FALSE;
	}

	return TRUE;
}

gboolean
venture_database_begin_serializable(VentureDatabase *self, GError **error)
{
	g_autoptr(GError) local_error = NULL;
	VentureStatement statement = { NULL };

	venture_database_check_thread(self, "venture_database_begin_serializable()");

	if (!writer_turn_lock_write(self, error))
		return FALSE;
	if (DB_TX(self)->depth != 0)
	{
		writer_turn_unlock(self);
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_PERMISSION_DENIED,
			"A serializable operation must begin outside an enclosing business transaction");
		return FALSE;
	}
	statement.kind = VENTURE_STATEMENT_BEGIN_SERIALIZABLE;
	statement.may_reconnect = TRUE;
	if (venture_database_send(self, &statement, &local_error))
		DB_TX(self)->transaction = g_steal_pointer(&statement.transaction);
	g_atomic_int_set(&self->tx_open, NULL != DB_TX(self)->transaction);
	g_clear_object(&statement.transaction);
	if (DB_TX(self)->transaction == NULL)
	{
		writer_turn_unlock(self);
		db_statement_failed(self, &statement, FALSE, "", local_error, error);
		return FALSE;
	}
	DB_TX(self)->depth = 1;
	DB_TX(self)->owner = g_thread_self();
	return TRUE;
}

/*
 * The outermost level of a transaction an inner level already rolled
 * back has ended. That rollback said FALSE while the outer level was
 * still open; this says it again now that none is, for whoever waits
 * for the transaction to be over (core/venture-fiber.c). Listeners that
 * drop their pending work on FALSE have nothing left to drop.
 */
static void
venture_database_finished_abandoned(VentureDatabase *self)
{
	g_autoptr(VentureAccessScope) internal = venture_access_policy_enter(venture_database_get_access_policy(self), NULL);

	g_signal_emit(self, venture_database_signals[SIGNAL_TRANSACTION_FINISHED], 0, FALSE);
}

gboolean
venture_database_commit(
	VentureDatabase	 *self,
	GError		**error
){
	g_autoptr(GError) local_error = NULL;
	VentureStatement statement = { NULL };
	gboolean ok;

	g_return_val_if_fail(VENTURE_IS_DATABASE(self), FALSE);

	/* A commit with no begin of its own does nothing. The owner check is
	 * what makes that safe rather than merely quiet: another thread may
	 * legitimately hold a transaction, and releasing a level on its
	 * behalf would unlock a mutex this thread never took. */
	if ((0 == DB_TX(self)->depth) ||
	    (g_thread_self() != DB_TX(self)->owner))
		return TRUE;

	DB_TX(self)->depth--;

	if (DB_TX(self)->depth > 0)
	{
		/* An inner commit. Only the outermost one decides. */
		writer_turn_unlock(self);
		return TRUE;
	}

	/*
	 * An inner level already rolled back, so there is nothing left to
	 * commit and reporting success would be a lie: the caller would
	 * carry on believing its writes landed. Once any level has rolled
	 * back, the outermost commit fails.
	 */
	if (NULL == DB_TX(self)->transaction)
	{
		DB_TX(self)->owner = NULL;
		writer_turn_unlock(self);
		venture_database_finished_abandoned(self);
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_DATABASE,
		                    "The transaction was already rolled back");
		return FALSE;
	}

	statement.kind = VENTURE_STATEMENT_COMMIT;
	statement.transaction = DB_TX(self)->transaction;
	ok = venture_database_send(self, &statement, &local_error);
	if (ok)
		DB_TX(self)->kept++;
	g_clear_object(&DB_TX(self)->transaction);
	g_atomic_int_set(&self->tx_open, 0);
	DB_TX(self)->owner = NULL;
	writer_turn_unlock(self);

	{
		g_autoptr(VentureAccessScope) internal = venture_access_policy_enter(venture_database_get_access_policy(self), NULL);
		g_signal_emit(self, venture_database_signals[SIGNAL_TRANSACTION_FINISHED], 0, ok);
	}

	if (!ok)
	{
		db_statement_failed(self, &statement, TRUE, "Cannot commit: ", local_error, error);
		return FALSE;
	}

	return TRUE;
}

void
venture_database_rollback(VentureDatabase *self)
{
	gboolean abandoned;

	g_return_if_fail(VENTURE_IS_DATABASE(self));

	if ((0 == DB_TX(self)->depth) ||
	    (g_thread_self() != DB_TX(self)->owner))
		return;

	DB_TX(self)->depth--;
	abandoned = (0 == DB_TX(self)->depth) && (NULL == DB_TX(self)->transaction);

	/*
	 * An inner rollback abandons the whole transaction rather than just
	 * its own level -- a nested begin joined the outer one, so there is
	 * nothing smaller to undo. The outer commit then finds no
	 * transaction and returns without committing, which is the point:
	 * once any level has rolled back, the outermost must not succeed.
	 */
	if (NULL != DB_TX(self)->transaction)
	{
		g_autoptr(VentureAccessScope) internal = venture_access_policy_enter(venture_database_get_access_policy(self), NULL);
		VentureStatement statement = { NULL };

		statement.kind = VENTURE_STATEMENT_ROLLBACK;
		statement.transaction = DB_TX(self)->transaction;
		(void)venture_database_send(self, &statement, NULL);
		g_clear_object(&DB_TX(self)->transaction);
		g_atomic_int_set(&self->tx_open, 0);
		g_signal_emit(self, venture_database_signals[SIGNAL_TRANSACTION_FINISHED], 0, FALSE);
	}

	if (0 == DB_TX(self)->depth)
		DB_TX(self)->owner = NULL;

	writer_turn_unlock(self);

	if (abandoned)
		venture_database_finished_abandoned(self);
}

/* --- Audit --------------------------------------------------------------- */

/*
 * Writes the audit record for a change.
 *
 * Audit failures are logged but never propagated: refusing a legitimate save
 * because the audit insert failed would be the wrong trade. The signal fires
 * regardless so an automation still sees the change.
 */
static void
venture_database_record_audit(
	VentureDatabase		*self,
	VentureAuditAction	 action,
	VentureEntity		*target,
	JsonNode		*diff,
	const VentureActor	*actor
){
	g_autoptr(VentureAuditEntry) entry = NULL;
	g_autoptr(VentureAccessScope) internal = NULL;
	g_autoptr(GError) local_error = NULL;

	/* Audit records cannot recurse; disposable working copies are not events. */
	if (VENTURE_IS_AUDIT_ENTRY(target) || venture_entity_is_working_copy(target))
		return;

	entry = venture_audit_entry_new_for_change(action,
		(NULL != actor) ? actor->kind : VENTURE_ACTOR_KIND_SYSTEM,
		(NULL != actor) ? actor->name : NULL,
		target, diff);

	if ((NULL != actor) && (NULL != actor->prompt))
		g_object_set(entry, "prompt", actor->prompt, NULL);

	if ((NULL != actor) && (NULL != actor->request_id))
		g_object_set(entry, "request-id", actor->request_id, NULL);

	/* Only a change that came out of the confirmation queue has one, so
	 * its presence is what separates a staged-then-approved write from a
	 * direct one without anybody having to read the actor kind and guess. */
	if ((NULL != actor) && (NULL != actor->approved_by))
		g_object_set(entry, "approved-by", actor->approved_by, NULL);

	g_object_set(entry, "source", "database", NULL);

	internal = venture_access_policy_enter(venture_database_get_access_policy(self), NULL);
	if (!venture_database_save(self, VENTURE_ENTITY(entry), NULL,
	                           &local_error))
	{
		g_warning("Cannot record an audit entry for %s: %s",
		          venture_entity_get_entity_name(target),
		          local_error->message);
		return;
	}

	/* Historical CRM rows retain their audit trail without becoming new
	 * business events for notification, webhook or sending automations. */
	if (NULL != venture_database_permit_get(self, VENTURE_DB_PERMIT_CRM_IMPORT_QUIET))
		return;

	/* Notifications, outbound webhooks and automation are trusted service
	 * reactions to an already-authorized write, including other recipients. */
	venture_accounting_operation_suspend(self);
	g_signal_emit(self, venture_database_signals[SIGNAL_AUDIT], 0, entry);
	venture_accounting_operation_resume(self);
}

/*
 * Whether this save only moves an API token's time of last use within a day
 * (UTC) the audit log already has a use of it for. A token in steady use saves
 * that time every minute; one entry a day says it was used, which is what
 * finds a leaked or an idle token, and the exact time stays on the token. Any
 * other change to a token, alone or beside this one, is audited as ever.
 */
static gboolean
venture_database_is_repeat_token_use(
	VentureEntity	*entity,
	VentureEntity	*previous,
	JsonNode	*diff
){
	g_autoptr(GDateTime) before = NULL;
	g_autoptr(GDateTime) now = NULL;
	g_autoptr(GDateTime) before_utc = NULL;
	g_autoptr(GDateTime) now_utc = NULL;
	JsonObject *changes;

	if (!VENTURE_IS_API_TOKEN(entity) || (NULL == previous) || (NULL == diff))
		return FALSE;
	changes = json_node_get_object(diff);
	if ((1 != json_object_get_size(changes)) ||
	    !json_object_has_member(changes, "last_used_at"))
		return FALSE;
	g_object_get(previous, "last-used-at", &before, NULL);
	g_object_get(entity, "last-used-at", &now, NULL);
	if ((NULL == before) || (NULL == now))
		return FALSE;
	before_utc = g_date_time_to_utc(before);
	now_utc = g_date_time_to_utc(now);
	return (g_date_time_get_year(before_utc) == g_date_time_get_year(now_utc)) &&
	       (g_date_time_get_day_of_year(before_utc) == g_date_time_get_day_of_year(now_utc));
}

/* --- Writing ------------------------------------------------------------- */

static gboolean
venture_database_insert(
	VentureDatabase	 *self,
	VentureEntity	 *entity,
	GError		**error
){
	g_autoptr(GPtrArray) columns = NULL;
	g_autoptr(GString) sql = NULL;
	g_autofree gchar *table = NULL;
	GList *values = NULL;
	OrmDialectType dialect;
	gboolean ok;
	guint i;

	dialect = venture_database_dialect(self);
	venture_schema_bind_entity(entity, &columns, &values, FALSE);

	table = venture_schema_quote_identifier(
		venture_entity_get_table_name(entity));

	sql = g_string_new(NULL);
	g_string_append_printf(sql, "INSERT INTO %s (", table);

	for (i = 0; i < columns->len; i++)
	{
		g_autofree gchar *quoted = NULL;

		if (i > 0)
			g_string_append(sql, ", ");

		quoted = venture_schema_quote_identifier(
			g_ptr_array_index(columns, i));
		g_string_append(sql, quoted);
	}

	g_string_append(sql, ") VALUES (");

	for (i = 0; i < columns->len; i++)
	{
		if (i > 0)
			g_string_append(sql, ", ");

		if (ORM_DIALECT_POSTGRES == dialect)
			g_string_append_printf(sql, "$%u", i + 1);
		else
			g_string_append_c(sql, '?');
	}

	g_string_append_c(sql, ')');

	/* PostgreSQL will not report a rowid, so the generated key is asked
	 * for as part of the statement. */
	if (ORM_DIALECT_POSTGRES == dialect)
		g_string_append(sql, " RETURNING \"id\"");

	if (ORM_DIALECT_POSTGRES == dialect)
	{
		g_autoptr(OrmResult) result = NULL;

		result = venture_database_query_raw(self, sql->str, values, error);

		if (NULL != result)
		{
			if (orm_result_next(result))
			{
				venture_entity_set_id(entity,
					orm_row_get_integer(orm_result_get_row(result), 0));
			}

			ok = TRUE;
		}
		else
		{
			ok = FALSE;
		}
	}
	else
	{
		ok = venture_database_execute(self, sql->str, values, error);

		if (ok)
		{
			venture_entity_set_id(entity, self->last_insert_rowid);
		}
	}

	g_list_free_full(values, (GDestroyNotify)orm_value_free);

	return ok;
}

static gboolean
venture_database_update(
	VentureDatabase	 *self,
	VentureEntity	 *entity,
	gint64		  expected_version,
	GError		**error
){
	g_autoptr(GPtrArray) columns = NULL;
	g_autoptr(GString) sql = NULL;
	g_autofree gchar *table = NULL;
	GList *values = NULL;
	OrmDialectType dialect;
	gboolean ok;
	gint64 changes;
	guint i;
	guint placeholder;

	dialect = venture_database_dialect(self);
	venture_schema_bind_entity(entity, &columns, &values, FALSE);

	table = venture_schema_quote_identifier(
		venture_entity_get_table_name(entity));

	sql = g_string_new(NULL);
	g_string_append_printf(sql, "UPDATE %s SET ", table);

	placeholder = 1;

	for (i = 0; i < columns->len; i++)
	{
		g_autofree gchar *quoted = NULL;

		if (i > 0)
			g_string_append(sql, ", ");

		quoted = venture_schema_quote_identifier(
			g_ptr_array_index(columns, i));

		if (ORM_DIALECT_POSTGRES == dialect)
			g_string_append_printf(sql, "%s = $%u", quoted, placeholder);
		else
			g_string_append_printf(sql, "%s = ?", quoted);

		placeholder++;
	}

	/*
	 * The WHERE clause carries the version the caller last saw. If
	 * another writer has changed the row since, no row matches and the
	 * update affects nothing -- which is how a conflict is detected
	 * without locking the row for the duration of an edit.
	 */
	if (ORM_DIALECT_POSTGRES == dialect)
	{
		g_string_append_printf(sql, " WHERE \"id\" = $%u AND \"version\" = $%u",
		                       placeholder, placeholder + 1);
	}
	else
	{
		g_string_append(sql, " WHERE \"id\" = ? AND \"version\" = ?");
	}

	values = g_list_append(values,
		orm_value_new_integer(venture_entity_get_id(entity)));
	values = g_list_append(values, orm_value_new_integer(expected_version));

	ok = venture_database_execute(self, sql->str, values, error);
	changes = self->last_changes;

	g_list_free_full(values, (GDestroyNotify)orm_value_free);

	if (!ok)
		return FALSE;

	if (0 == changes)
	{
		g_autofree gchar *label = NULL;

		label = venture_entity_get_display_name(entity);

		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT,
		            "%s was changed by someone else since you loaded it. "
		            "Reload and reapply your change.", label);
		return FALSE;
	}

	return TRUE;
}

gboolean
venture_database_snapshot_insert(VentureDatabase *self, VentureEntity *record, GError **error)
{
	g_return_val_if_fail(DB_TX(self)->depth > 0 && DB_TX(self)->owner == g_thread_self(), FALSE);
	return venture_database_insert(self, record, error);
}

gboolean
venture_database_snapshot_update(VentureDatabase *self, VentureEntity *record, gint64 expected_version, GError **error)
{
	g_return_val_if_fail(DB_TX(self)->depth > 0 && DB_TX(self)->owner == g_thread_self(), FALSE);
	return venture_database_update(self, record, expected_version, error);
}

/*
 * A reference flagged SAME_PARENT must point at a record under the same
 * parent as this one: an invoice's "Attention of" is somebody at the
 * invoice's customer, never somebody at another. Checked when either end
 * of the pair is written, so a record whose contact has since moved to
 * another company stays editable.
 */
static gboolean
venture_database_check_same_parent(
	VentureDatabase	 *self,
	VentureEntity	 *entity,
	VentureEntity	 *previous,
	GError		**error
){
	VentureEntityClass *klass;
	g_autofree GParamSpec **properties = NULL;
	guint n_properties;
	guint i;

	klass = VENTURE_ENTITY_GET_CLASS(entity);
	properties = venture_entity_class_list_persistent_properties(klass, &n_properties);

	for (i = 0; i < n_properties; i++)
	{
		g_autoptr(VentureEntity) target = NULL;
		g_autoptr(GError) missing = NULL;
		const gchar *name = properties[i]->name;
		const gchar *parent;
		GType target_type;
		gint64 target_id = 0, parent_id = 0, theirs = 0;

		if (0 == (venture_entity_class_get_column_flags(klass, name) & VENTURE_COLUMN_FLAG_SAME_PARENT))
			continue;
		parent = venture_entity_class_get_shared_parent(klass, name);
		if (NULL == parent)
			continue;

		g_object_get(entity, name, &target_id, parent, &parent_id, NULL);
		/* No parent named is nothing to share: an internal ticket raised
		 * by a customer's contact names no company, and the form offers
		 * everybody until one is chosen. */
		if (0 == target_id || 0 == parent_id)
			continue;
		if (NULL != previous)
		{
			gint64 old_target = 0, old_parent = 0;

			g_object_get(previous, name, &old_target, parent, &old_parent, NULL);
			if (old_target == target_id && old_parent == parent_id)
				continue;
		}

		target_type = venture_entity_registry_lookup_any(venture_entity_registry_get_default(),
			venture_entity_class_get_reference(klass, name));
		target = venture_database_get(self, target_type, target_id, &missing);
		/* A target that is not there is the reference check's refusal. */
		if (NULL == target)
			continue;
		g_object_get(target, parent, &theirs, NULL);
		/* Somebody filed under no company is not somebody at another:
		 * an imported deal names its account and a person the import
		 * matched before anyone said where they work. */
		if (theirs == parent_id || 0 == theirs)
			continue;

		{
			g_autoptr(GPtrArray) specs = venture_entity_get_field_specs(entity);
			g_autofree gchar *type_label = NULL, *owner = NULL;
			const gchar *field = name;
			guint j;

			for (j = 0; NULL != specs && j < specs->len; j++)
			{
				VentureFieldSpec *spec = g_ptr_array_index(specs, j);

				if (0 == g_strcmp0(venture_field_spec_get_name(spec), name))
					field = venture_field_spec_get_label(spec);
			}
			type_label = venture_entity_type_dup_label(
				venture_entity_registry_lookup_any(venture_entity_registry_get_default(),
					venture_entity_class_get_reference(klass, parent)), FALSE);
			owner = g_ascii_strdown(type_label, -1);
			g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
				"\"%s\" must be someone at this %s", field, owner);
		}
		return FALSE;
	}

	return TRUE;
}

/*
 * Refuses a save whose reference fields would point at rows that are not
 * there. The declaration in the field table is the contract; without this,
 * `create expense venture_id=99999` succeeds and the dangling row surfaces
 * later as a report that quietly misses it.
 *
 * Only references being *written* are checked -- on an update, a field that
 * still holds the value it held before is left alone. A record that has
 * long pointed at a since-deleted venture can still have its notes
 * corrected; what is refused is writing a dangling pointer, not keeping an
 * old one.
 */
static gboolean
venture_database_check_references(
	VentureDatabase	 *self,
	VentureEntity	 *entity,
	VentureEntity	 *previous,
	GError		**error
){
	VentureEntityClass *klass;
	g_autofree GParamSpec **properties = NULL;
	guint n_properties;
	guint i;

	klass = VENTURE_ENTITY_GET_CLASS(entity);
	properties = venture_entity_class_list_persistent_properties(
		klass, &n_properties);

	for (i = 0; i < n_properties; i++)
	{
		g_autoptr(VentureEntity) target = NULL;
		g_autofree gchar *column = NULL;
		GParamSpec *pspec;
		const gchar *target_name;
		GType target_type;
		gint64 target_id;

		pspec = properties[i];
		target_name = venture_entity_class_get_reference(klass,
		                                                 pspec->name);

		if (NULL == target_name)
			continue;

		if (G_TYPE_INT64 != G_PARAM_SPEC_VALUE_TYPE(pspec))
			continue;

		target_id = 0;
		g_object_get(entity, pspec->name, &target_id, NULL);

		/* An empty reference is not a dangling one; whether the field
		 * may be empty is the NOT_NULL flag's question. */
		if (0 == target_id)
			continue;

		if (NULL != previous)
		{
			gint64 previous_id;

			previous_id = 0;
			g_object_get(previous, pspec->name, &previous_id, NULL);

			if (previous_id == target_id)
				continue;
		}

		target_type = venture_entity_registry_lookup(
			venture_entity_registry_get_default(), target_name);

		if (G_TYPE_INVALID == target_type)
		{
			/*
			 * Registered but hidden means the target's module is off,
			 * and a reference written now cannot be checked -- so it
			 * is refused, with the switch named. A field keeping the
			 * value it already had was skipped above, which is what
			 * keeps a record editable after the module it points into
			 * is turned off.
			 */
			if (!venture_entity_registry_is_type_enabled(
				venture_entity_registry_get_default(), target_name) &&
			    (G_TYPE_INVALID != venture_entity_registry_lookup_any(
				venture_entity_registry_get_default(), target_name)))
			{
				g_autoptr(GError) why = NULL;

				venture_entity_registry_set_unknown_type_error(
					venture_entity_registry_get_default(), target_name,
					&why);
				column = venture_entity_property_to_column(pspec->name);
				g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
				            "%s.%s cannot be set: %s",
				            venture_entity_get_entity_name(entity), column,
				            why->message);
				return FALSE;
			}

			/* A reference declared against a name nothing registered
			 * is a bug in the declaration, not in the record being
			 * saved. */
			continue;
		}

		column = venture_entity_property_to_column(pspec->name);
		target = venture_database_get(self, target_type, target_id, NULL);

		if ((NULL == target) || venture_entity_is_deleted(target))
		{
			g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
			            "%s.%s points at %s #%" G_GINT64_FORMAT
			            ", which %s",
			            venture_entity_get_entity_name(entity), column,
			            target_name, target_id,
			            (NULL == target) ? "does not exist"
			                             : "has been deleted");
			return FALSE;
		}
	}

	return TRUE;
}

/* Continue a service-wrapped write after the dispatch hooks.  This callback is
 * private so callers cannot bypass a service's single-use authorization. */
static gboolean database_save_unwrapped(VentureDatabase *self, VentureEntity *entity,
	const VentureActor *actor, GError **error);

/* Every lifecycle entry point uses the same subsystem guard set. Each
 * guard owns its record types; adding a feature must not leave restore or
 * purge as an unguarded alternate writer. */
static gboolean
check_subsystem_write(VentureDatabase *self, VentureEntity *entity, gboolean removal, GError **error)
{
	typedef gboolean (*WriteGuard)(VentureDatabase *, VentureEntity *, gboolean, GError **);
	static const WriteGuard guards[] = {
		venture_business_events_check_write,
		venture_bank_check_write,
		venture_cutover_check_write,
		venture_setup_check_write,
		venture_progress_check_write,
		venture_portal_check_write,
		venture_supplier_portal_check_write,
		venture_backup_check_write,
		venture_tax_filing_check_write,
		venture_accounting_approval_check_write,
		venture_claims_check_write,
		venture_payroll_check_write,
		venture_goods_check_write,
		venture_budget_check_write,
		venture_equity_check_write,
		venture_group_check_write,
		venture_dunning_check_write,
		venture_late_fee_check_write,
		venture_sales_tax_check_write,
		venture_backup_schedule_check_write,
		venture_crm_import_check_write,
		venture_books_import_check_write,
		venture_integration_check_write,
		venture_commerce_check_write,
		venture_ai_provider_check_write,
		venture_sales_check_write,
		venture_projects_check_write,
		venture_oidc_check_write,
		venture_forge_check_write,
		venture_sessions_check_write,
		venture_holdings_check_write,
		venture_arbitrage_books_check_write,
		venture_forms_check_write
	};
	guint i;
	for (i = 0; i < G_N_ELEMENTS(guards); i++)
		if (!guards[i](self, entity, removal, error))
			return FALSE;
	return TRUE;
}

static gboolean
database_save_after_sales(VentureDatabase *self, VentureEntity *entity, const VentureActor *actor, GError **error)
{
	gboolean handled = FALSE;
	gboolean ok = venture_sequences_save_hook(self, entity, actor, database_save_unwrapped, &handled, error);
	if (handled || !ok) return ok;
	if (VENTURE_IS_TICKET_COMMENT(entity))
		return venture_mail_support_save_comment(self, entity, actor,
			                                     database_save_unwrapped, error);
	return database_save_unwrapped(self, entity, actor, error);
}

static gboolean
database_save_dispatch(
	VentureDatabase		 *self,
	VentureEntity		 *entity,
	const VentureActor	 *actor,
	GError			**error
){
	g_return_val_if_fail(VENTURE_IS_DATABASE(self), FALSE);
	g_return_val_if_fail(VENTURE_IS_ENTITY(entity), FALSE);
	if (!venture_access_policy_check_write(venture_database_get_access_policy(self), entity, "write", error)) return FALSE;
	if (!venture_orgaccess_prepare(self, entity, error)) return FALSE;

	if (stripe_owned(entity))
	{
		if (DB_TX(self)->stripe_write_permit != entity)
		{
			g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
				"Stripe evidence must be written through VentureStripeService");
			return FALSE;
		}
		DB_TX(self)->stripe_write_permit = NULL;
	}
	{
		gboolean handled;
		gboolean ok = venture_payables_expense_hook(self, entity, actor, &handled, error);
		if (!ok || handled)
			return ok;
		ok = venture_bank_account_ledger_hook(self, entity, actor, &handled, error);
		if (!ok || handled)
			return ok;
	}
	if (!check_subsystem_write(self, entity, FALSE, error))
		return FALSE;

	VENTURE_AUTOJOURNAL_SAVE_HOOK(self, entity, actor, error);
	{
		gboolean handled = FALSE;
		gboolean ok = venture_goods_save_hook(self, entity, actor, &handled, error);
		if (handled || !ok)
			return ok;
	}
	/* Source and posting share a transaction, whichever surface saved it. */
	{
		gboolean handled = FALSE;
		gboolean ok = venture_assets_save(self, entity, actor, &handled, error);
		if (handled || !ok)
			return ok;
	}
	if (!venture_payables_is_projection_write(self, entity) && venture_ledger_wrap_source(self, entity))
		return venture_ledger_save_source(self, entity, actor, error);
	{
		gboolean handled;
		gboolean ok = venture_periods_save(self, entity, actor, &handled, error);
		if (handled || !ok)
			return ok;
	}
	{
		gboolean handled;
		gboolean ok = venture_close_save_hook(self, entity, actor, &handled, error);
		if (handled || !ok)
			return ok;
	}
	{
		gboolean handled;
		gboolean ok = venture_tax_filing_save_hook(self, entity, actor, &handled, error);
		if (handled || !ok)
			return ok;
	}
	{
		gboolean handled;
		gboolean ok = venture_capture_save_hook(self, entity, actor, &handled, error);
		if (handled || !ok)
			return ok;
	}
	{
		gboolean handled;
		gboolean ok = venture_claims_save_hook(self, entity, actor, &handled, error);
		if (handled || !ok)
			return ok;
	}
	{
		gboolean handled;
		gboolean ok = venture_payroll_save_hook(self, entity, actor, &handled, error);
		if (handled || !ok)
			return ok;
	}

	if (VENTURE_IS_MAIL_MESSAGE(entity)) venture_database_get_mail_outbox(self);
	if (VENTURE_IS_USER(entity)) {
		gboolean handled;
		gboolean ok = venture_mail_save_user(venture_database_get_mail_outbox(self), entity, actor, &handled, error);
		if (handled || !ok) return ok;
	}

	{
		gboolean handled;
		gboolean ok = venture_lead_service_save_hook(venture_database_get_lead_service(self), entity, actor, &handled, error);
		if (handled || !ok) return ok;
	}

	{
		gboolean handled;
		gboolean ok = venture_pipelines_save(self, entity, actor, &handled, error);
		if (handled || !ok)
			return ok;
		ok = venture_sales_save_hook(self, entity, actor, database_save_after_sales, &handled, error);
		if (handled || !ok)
			return ok;
	}

	return database_save_after_sales(self, entity, actor, error);
}

/* Only hooks that can post need a whole-operation boundary here. Draft
 * edits remain ordinary writes; they invalidate consent through the snapshot.
 * AR/AP and other services establish their own scopes at their handled branch. */
static gboolean
accounting_save_needs_scope(VentureDatabase *database, VentureEntity *entity)
{
	g_autofree gchar *operation = NULL;
	if (VENTURE_IS_SALE(entity))
	{
		g_autoptr(VentureMoney) gross = NULL;
		g_autoptr(VentureMoney) refunded = NULL;
		gint64 product_id = 0;
		g_object_get(entity, "gross", &gross, "refunded", &refunded, "product-id", &product_id, NULL);
		/* Product-backed sales may issue inventory before their ordinary save;
		 * a refund cleared to zero may reverse an existing refund journal. */
		return gross != NULL || refunded != NULL || product_id > 0;
	}
	if (VENTURE_IS_EXPENSE(entity))
	{
		g_autoptr(VentureMoney) amount = NULL;
		g_object_get(entity, "amount", &amount, NULL);
		return amount != NULL;
	}
	if (VENTURE_IS_DEFERRAL(entity))
	{
		if (!venture_entity_is_persisted(entity))
			return TRUE;
		g_object_get(entity, "operation", &operation, NULL);
		return g_strcmp0(operation, "settle") == 0;
	}
	if (VENTURE_IS_FIXED_ASSET(entity))
	{
		g_object_get(entity, "operation", &operation, NULL);
		return g_strcmp0(operation, "place") == 0 || g_strcmp0(operation, "dispose") == 0 ||
			g_strcmp0(operation, "write-off") == 0 || (operation != NULL && g_str_has_prefix(operation, "run-period:"));
	}
	if (VENTURE_IS_QUOTE_ACTION(entity))
	{
		g_autoptr(VentureEntity) quote = NULL;
		g_autofree gchar *mode = NULL;
		gint64 quote_id = 0;
		g_object_get(entity, "action", &operation, "quote-id", &quote_id, NULL);
		if (g_strcmp0(operation, "accept") != 0)
			return FALSE;
		quote = venture_database_get(database, VENTURE_TYPE_QUOTE, quote_id, NULL);
		/* A missing/unreadable source is refused by the service; never infer
		 * the nonposting progress branch from a failed lookup. */
		if (quote == NULL)
			return TRUE;
		g_object_get(quote, "billing-mode", &mode, NULL);
		/* Progress and after-the-work acceptance issue nothing. */
		return g_strcmp0(mode, "progress") != 0 && g_strcmp0(mode, "after_work") != 0;
	}
	return FALSE;
}

/*
 * The currency a record's own "currency" field names, if the type declares
 * one as text and it is set. A vendor bill, a quote, a payroll run or a
 * budget says which money its amounts are in.
 */
static gchar *
venture_database_document_currency(VentureEntity *entity)
{
	GParamSpec *pspec;
	gchar *currency = NULL;

	pspec = g_object_class_find_property(G_OBJECT_GET_CLASS(entity), "currency");
	if (NULL == pspec || G_TYPE_STRING != G_PARAM_SPEC_VALUE_TYPE(pspec))
		return NULL;
	g_object_get(entity, "currency", &currency, NULL);
	if (!venture_currency_is_valid(currency))
	{
		g_free(currency);
		return NULL;
	}
	return currency;
}

/*
 * What a bare amount on @entity is in. A document that names its currency
 * decides for its own amounts, and for the amounts of a record that
 * references it -- a bill line or a payment against the bill, a quote
 * line, a pay line -- found through the field table's references, never a
 * list of types. Anything else is in its organization's book currency.
 */
static gchar *
venture_database_bare_currency(VentureDatabase *self, VentureEntity *entity)
{
	VentureEntityClass *klass;
	g_autofree GParamSpec **properties = NULL;
	gchar *currency;
	guint n_properties;
	guint i;

	currency = venture_database_document_currency(entity);
	if (NULL != currency)
		return currency;
	klass = VENTURE_ENTITY_GET_CLASS(entity);
	properties = venture_entity_class_list_persistent_properties(klass, &n_properties);
	for (i = 0; i < n_properties; i++)
	{
		g_autoptr(VentureEntity) target = NULL;
		const gchar *target_name;
		GType target_type;
		gint64 target_id = 0;

		target_name = venture_entity_class_get_reference(klass, properties[i]->name);
		if (NULL == target_name || G_TYPE_INT64 != G_PARAM_SPEC_VALUE_TYPE(properties[i]))
			continue;
		g_object_get(entity, properties[i]->name, &target_id, NULL);
		target_type = venture_entity_registry_lookup(venture_entity_registry_get_default(), target_name);
		if (target_id <= 0 || G_TYPE_INVALID == target_type)
			continue;
		{
			GObjectClass *target_class = g_type_class_ref(target_type);
			gboolean has_currency = NULL != g_object_class_find_property(target_class, "currency");

			g_type_class_unref(target_class);
			if (!has_currency)
				continue;
		}
		/* A missing target is the reference check's refusal to make. */
		target = venture_database_get(self, target_type, target_id, NULL);
		if (NULL == target)
			continue;
		currency = venture_database_document_currency(target);
		if (NULL != currency)
			return currency;
	}
	return venture_database_get_book_currency(self, venture_entity_get_organization_id(entity));
}

gboolean
venture_database_resolve_bare_money(VentureDatabase *self, VentureEntity *entity, GError **error)
{
	g_autofree gchar *currency = NULL;

	g_return_val_if_fail(VENTURE_IS_DATABASE(self), FALSE);
	g_return_val_if_fail(VENTURE_IS_ENTITY(entity), FALSE);
	if (!venture_entity_has_bare_money(entity))
		return TRUE;
	/* The organization the record is being written to: whatever the body
	 * or the stored row set, or the one each generic writer has placed it
	 * in by now. An organization of 0 reads as the install's default,
	 * which is exactly what the decoder already used. */
	currency = venture_database_bare_currency(self, entity);
	return venture_entity_resolve_bare_money(entity, currency, error);
}

/* The generic writer is itself a business command: source hooks can generate
 * postings before the ordinary row save. Scope it before dispatching any hook. */
/*
 * A save the database refused for a unique index -- an identifier already
 * used in the organization, an external reference already mirrored -- is
 * "that already exists", not a database failure. The drivers report every
 * refusal alike, so it is recognised by the two engines' own words and
 * turned into VENTURE_ERROR_ALREADY_EXISTS, which a client reads as 409
 * and may act on (find the existing record) instead of 500, which says
 * the server is broken. The engine's text stays in the message.
 */
static void
reclassify_unique_violation(VentureEntity *entity, GError **error)
{
	GError *refused;

	if (NULL == error || NULL == *error)
		return;

	refused = *error;

	if (refused->domain != VENTURE_ERROR ||
	    refused->code != VENTURE_ERROR_DATABASE ||
	    (NULL == strstr(refused->message, "UNIQUE constraint failed") &&
	     NULL == strstr(refused->message,
	                    "duplicate key value violates unique constraint")))
		return;

	*error = g_error_new(VENTURE_ERROR, VENTURE_ERROR_ALREADY_EXISTS,
	                     "A %s with that value already exists (%s)",
	                     venture_entity_get_entity_name(entity),
	                     refused->message);
	g_error_free(refused);
}

/*
 * Who made and who last changed a record (VENTURE #659), as the audit log
 * names the actor: a person's username, "API token #N", an automation's
 * name. An approved change names its approver beside the proposer, so an
 * automatic or proposed write always shows the person behind it. With no
 * actor at all the work is the server's own: "system".
 */
static void
venture_database_stamp_actor(VentureEntity *entity, const VentureActor *actor, gboolean inserting)
{
	g_autofree gchar *who = NULL;

	if (NULL == actor || NULL == actor->name || '\0' == actor->name[0])
		who = g_strdup("system");
	else if (NULL != actor->approved_by && '\0' != actor->approved_by[0] &&
	         0 != g_strcmp0(actor->approved_by, actor->name))
		who = g_strdup_printf("%s (approved by %s)", actor->name, actor->approved_by);
	else
		who = g_strdup(actor->name);
	if (inserting)
		g_object_set(entity, "recorded-by", who, NULL);
	g_object_set(entity, "changed-by", who, NULL);
}

gboolean
venture_database_save(VentureDatabase *self, VentureEntity *entity,
	const VentureActor *actor, GError **error)
{
	g_autoptr(VentureAccountingOperation) operation = NULL;
	gboolean ok;
	g_return_val_if_fail(VENTURE_IS_DATABASE(self), FALSE);
	g_return_val_if_fail(VENTURE_IS_ENTITY(entity), FALSE);
	venture_database_check_thread(self, "venture_database_save()");
	/* A failed child poisons the enclosing transaction. SQL after its
	 * rollback would otherwise run in autocommit and escape the operation. */
	if (!writer_turn_lock_write(self, error))
		return FALSE;
	if (DB_TX(self)->depth != 0 && DB_TX(self)->transaction == NULL)
	{
		writer_turn_unlock(self);
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_DATABASE, "The transaction was already rolled back");
		return FALSE;
	}
	writer_turn_unlock(self);
	/* Before anything reads an amount: a validator, a hook or a posting
	 * must see "12.50" as the organization's money, not the install's. */
	if (!venture_database_resolve_bare_money(self, entity, error))
		return FALSE;
	if (!venture_access_policy_check_write(venture_database_get_access_policy(self), entity, "write", error) ||
		!venture_orgaccess_prepare(self, entity, error))
		return FALSE;
	if (!venture_accounting_operation_guard_write(self, entity, actor, error))
		return FALSE;
	if (accounting_save_needs_scope(self, entity))
	{
		operation = venture_accounting_operation_begin(self, "record.save", entity, NULL, NULL,
			venture_entity_get_organization_id(entity), actor, error);
		if (operation == NULL)
			return FALSE;
	}
	{
		GError *local = NULL;

		ok = database_save_dispatch(self, entity, actor, &local) &&
			(operation == NULL || venture_accounting_operation_finish(operation, &local));
		/* Every refusal must say why. A check that returns FALSE without
		 * an error is a bug in that check; it used to reach a person as
		 * "Unknown error". Name the record, and warn so a test catches the
		 * check that did it. */
		if (!ok && NULL == local)
		{
			g_warning("Saving %s #%" G_GINT64_FORMAT " failed without saying why",
			          venture_entity_get_entity_name(entity), venture_entity_get_id(entity));
			g_set_error(&local, VENTURE_ERROR, VENTURE_ERROR_FAILED,
			            "Saving the %s failed without saying why; this is a bug, and the record was not saved",
			            venture_entity_get_entity_name(entity));
		}
		if (ok)
			g_clear_error(&local);
		else
		{
			reclassify_unique_violation(entity, &local);
			g_propagate_error(error, local);
		}
		return ok;
	}
}

static gboolean
database_save_unwrapped(VentureDatabase *self, VentureEntity *entity,
	const VentureActor *actor, GError **error)
{
	g_autoptr(VentureEntity) previous = NULL;
	g_autoptr(JsonNode) diff = NULL;
	gint64 expected_version;
	gboolean created;
	gboolean ledger_authorized;
	gboolean settlement_authorized = FALSE;

	/* A service continuation can refine the record after the public entry
	 * check. Recheck that exact proposed organization and ownership before
	 * validation and persistence, without rerunning one-use service hooks. */
	if (!venture_access_policy_check_write(venture_database_get_access_policy(self), entity, "write", error)) return FALSE;
	if (!venture_orgaccess_prepare(self, entity, error)) return FALSE;

	/* Validation happens before anything is written, never after: a
	 * half-written invalid record is worse than a rejected one. */
	venture_custom_fields_derive_key(entity);
	if (!venture_entity_validate(entity, error))
		return FALSE;
	if (!venture_custom_fields_validate(self, entity, error))
		return FALSE;

	if (!venture_entity_before_save(entity, error))
		return FALSE;

	{
		gboolean handled;
		gboolean ok = venture_quotes_save_hook(self, entity, actor, &handled, error);
		if (handled || !ok) return ok;
	}

	created = !venture_entity_is_persisted(entity);

	if (!writer_turn_lock(self, error))
		return FALSE;

	/* Before the empty-diff fast path: identity edits must not bypass this. */
	if (!venture_ledger_check_write(self, entity, NULL, FALSE, &ledger_authorized, error))
	{
		writer_turn_unlock(self);
		return FALSE;
	}
	/* Financial records dispatch before the ordinary write, so receipts,
	 * invoice state and ledger batches share one encompassing transaction. */
	{
		gboolean handled;
		gboolean ok;

		ok = venture_receivables_save_hook(self, entity, actor, &handled, &settlement_authorized, error);
		if (!ok || handled)
		{
			writer_turn_unlock(self);
			return ok;
		}
	}

	{
		gboolean handled;
		gboolean ok = venture_billing_save_hook(self, entity, actor, &handled, error);
		if (!ok || handled)
		{
			writer_turn_unlock(self);
			return ok;
		}
	}

	{
		gboolean handled;
		gboolean ok = venture_projects_save_hook(self, entity, actor, &handled, error);
		if (!ok || handled)
		{
			writer_turn_unlock(self);
			return ok;
		}
	}

	{
		gboolean handled;
		gboolean authorized;
		gboolean ok = venture_payables_save_hook(self, entity, actor, &handled, &authorized, error);
		settlement_authorized = settlement_authorized || authorized;
		if (!ok || handled)
		{
			writer_turn_unlock(self);
			return ok;
		}
	}

	if (!created)
	{
		/* Fetch the stored row first, both to detect a conflict and to
		 * produce a diff for the audit trail. */
		previous = venture_database_get(self, G_OBJECT_TYPE(entity),
		                                venture_entity_get_id(entity), NULL);

		if (NULL == previous)
		{
			writer_turn_unlock(self);
			g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND,
			            "%s #%" G_GINT64_FORMAT " no longer exists",
			            venture_entity_get_entity_name(entity),
			            venture_entity_get_id(entity));
			return FALSE;
		}

		diff = venture_entity_diff(previous, entity);

		/* Nothing actually changed, so there is nothing to write and
		 * nothing worth auditing. */
		if (0 == json_object_get_size(json_node_get_object(diff)))
		{
			writer_turn_unlock(self);
			return TRUE;
		}
	}

	/* Inside the lock, so the row a reference was checked against cannot
	 * vanish before the write that relies on it. */
	if (!venture_database_check_references(self, entity, previous, error) ||
	    !venture_database_check_same_parent(self, entity, previous, error))
	{
		writer_turn_unlock(self);
		return FALSE;
	}

	/* Likewise the validators, for the same reason. */
	if (!settlement_authorized && !venture_periods_validate_financial(self, entity, previous, error))
	{
		writer_turn_unlock(self);
		return FALSE;
	}

	{
		guint v;

		for (v = 0; v < self->validators->len; v++)
		{
			VentureDatabaseValidator *validator;

			validator = g_ptr_array_index(self->validators, v);

			if (!g_type_is_a(G_OBJECT_TYPE(entity), validator->entity_type))
				continue;

			if (!validator->validate(self, entity, previous,
			                         validator->user_data, error))
			{
				writer_turn_unlock(self);
				return FALSE;
			}
		}
	}

	/* Privacy last: the specific reference and scope errors above win, and
	 * whatever they let through still fails closed here. */
	if (!venture_access_policy_validate_privacy(self, entity, previous, error))
	{
		writer_turn_unlock(self);
		return FALSE;
	}

	/* Validators may fill ordinary defaults, but cannot grant a generic
	 * writer the service's authority to post or move protected lines. */
	if (!ledger_authorized &&
		!venture_ledger_check_write(self, entity, previous, FALSE, NULL, error))
	{
		writer_turn_unlock(self);
		return FALSE;
	}

	expected_version = venture_entity_get_version(entity);
	venture_database_stamp_actor(entity, actor, !venture_entity_is_persisted(entity));
	venture_entity_touch(entity);

	{
		/* Balance a nested level too: an outbox refusal must poison an
		 * enclosing operation even if its caller ignores the save error. */
		if (!venture_database_begin(self, error))
		{
			writer_turn_unlock(self);
			return FALSE;
		}
		if (created)
		{
			if (!venture_database_insert(self, entity, error))
			{
				venture_database_rollback(self);
				writer_turn_unlock(self);
				return FALSE;
			}
		}
		else if (!venture_database_update(self, entity, expected_version, error))
		{
			venture_database_rollback(self);
			writer_turn_unlock(self);
			return FALSE;
		}
		if (!venture_custom_fields_sync(self, entity, actor, error))
		{
			venture_database_rollback(self);
			writer_turn_unlock(self);
			return FALSE;
		}
		{
			guint v;

			for (v = 0; v < self->save_steps->len; v++)
			{
				VentureDatabaseValidator *step;

				step = g_ptr_array_index(self->save_steps, v);
				if (!g_type_is_a(G_OBJECT_TYPE(entity), step->entity_type))
					continue;
				if (!step->validate(self, entity, previous,
				                    step->user_data, error))
				{
					venture_database_rollback(self);
					writer_turn_unlock(self);
					return FALSE;
				}
			}
		}
		if (!venture_business_events_capture(self, entity, previous, error))
		{
			venture_database_rollback(self);
			writer_turn_unlock(self);
			return FALSE;
		}
		if (!venture_database_commit(self, error))
		{
			writer_turn_unlock(self);
			return FALSE;
		}
	}

	writer_turn_unlock(self);

	if (created || !venture_database_is_repeat_token_use(entity, previous, diff))
		venture_database_record_audit(self,
			created ? VENTURE_AUDIT_ACTION_CREATE : VENTURE_AUDIT_ACTION_UPDATE,
			entity, diff, actor);

	{
		g_autoptr(VentureAccessScope) internal = venture_access_policy_enter(venture_database_get_access_policy(self), NULL);
		venture_accounting_operation_suspend(self);
		if (!venture_entity_is_working_copy(entity))
			g_signal_emit(self, venture_database_signals[SIGNAL_ENTITY_SAVED], 0,
			              entity, created);
		venture_accounting_operation_resume(self);
	}
	return TRUE;
}

/* --- Reading ------------------------------------------------------------- */

/*
 * Runs a statement and materialises the rows as records. Since VENTURE #98
 * step 5 the records are built on the thread of the connection that read
 * the rows (VENTURE_STATEMENT_QUERY_RECORDS): a read connection's for a
 * stack without the writer turn, the writer's for its holder. The type is
 * frozen here, on the main thread, before any job for it leaves it.
 */
static GPtrArray *
venture_database_fetch(
	VentureDatabase	 *self,
	GType		  entity_type,
	const gchar	 *sql,
	GList		 *params,
	GError		**error
){
	VentureStatement statement = { NULL };

	venture_entity_type_ensure_frozen(entity_type);
	statement.kind = VENTURE_STATEMENT_QUERY_RECORDS;
	statement.sql = sql;
	statement.params = params;
	statement.entity_type = entity_type;
	if (!venture_database_read(self, &statement, error))
		return NULL;
	return g_steal_pointer(&statement.records);
}

/*
 * The next chunk of a find_each() walk, built from @rows on a connection's
 * thread: a read connection's when there are any, else the writer's. No
 * statement is sent and the turn is not needed: the rows were buffered by
 * the walk's one query, so a chunk sees exactly what that query saw,
 * whatever the walk's callback has written since.
 */
static GPtrArray *
venture_database_build_chunk(
	VentureDatabase	*self,
	GType		 entity_type,
	OrmResult	*rows
){
	VentureStatement statement = { NULL };
	g_autoptr(GError) local_error = NULL;
	gboolean ok;

	statement.kind = VENTURE_STATEMENT_BUILD_CHUNK;
	statement.entity_type = entity_type;
	statement.result = rows;	/* borrowed */
	if (NULL != self->readers)
	{
		guint reader = reader_pick(self);

		ok = venture_database_send_on(self, g_ptr_array_index(self->readers, reader),
		                              &statement, &local_error);
		reader_done(self, reader);
	}
	else
		ok = venture_database_send_on(self, self->connection, &statement, &local_error);
	statement.result = NULL;
	if (!ok)
	{
		g_warning("Cannot build records of %s: %s", g_type_name(entity_type),
		          (NULL != local_error) ? local_error->message : "failed");
		g_clear_pointer(&statement.records, g_ptr_array_unref);
	}
	return statement.records;
}

VentureEntity *
venture_database_get(
	VentureDatabase	 *self,
	GType		  entity_type,
	gint64		  id,
	GError		**error
){
	g_autoptr(VentureEntity) prototype = NULL;
	g_autoptr(GPtrArray) entities = NULL;
	g_autofree gchar *sql = NULL;
	g_autofree gchar *table = NULL;
	GList *params = NULL;

	g_return_val_if_fail(VENTURE_IS_DATABASE(self), NULL);
	g_return_val_if_fail(g_type_is_a(entity_type, VENTURE_TYPE_ENTITY), NULL);

	prototype = g_object_new(entity_type, NULL);
	table = venture_schema_quote_identifier(
		venture_entity_get_table_name(prototype));

	sql = g_strdup_printf("SELECT * FROM %s WHERE \"id\" = %s", table,
		(VENTURE_DATABASE_BACKEND_POSTGRES == self->backend) ? "$1" : "?");

	params = g_list_append(params, orm_value_new_integer(id));
	entities = venture_database_fetch(self, entity_type, sql, params, error);
	g_list_free_full(params, (GDestroyNotify)orm_value_free);

	if ((NULL == entities) || (0 == entities->len))
		return NULL;

	if (!venture_access_policy_check_read(venture_database_get_access_policy(self), g_ptr_array_index(entities, 0), error)) return NULL;
	return g_object_ref(g_ptr_array_index(entities, 0));
}

VentureEntity *
venture_database_get_existing(
	VentureDatabase	 *self,
	GType		  entity_type,
	gint64		  id,
	GError		**error
){
	g_autoptr(VentureEntity) prototype = NULL;
	g_autoptr(GError) local_error = NULL;
	VentureEntity *entity;

	entity = venture_database_get(self, entity_type, id, &local_error);

	if (NULL != entity)
		return entity;

	/* A read that failed or was refused says so already; only an absent
	 * row comes back with nothing to say. */
	if (NULL != local_error)
	{
		g_propagate_error(error, g_steal_pointer(&local_error));
		return NULL;
	}

	g_return_val_if_fail(g_type_is_a(entity_type, VENTURE_TYPE_ENTITY), NULL);

	prototype = g_object_new(entity_type, NULL);
	g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND,
	            "There is no %s with id %" G_GINT64_FORMAT,
	            venture_entity_get_entity_name(prototype), id);

	return NULL;
}

VentureEntity *
venture_database_get_by_uuid(
	VentureDatabase	 *self,
	GType		  entity_type,
	const gchar	 *uuid,
	GError		**error
){
	g_autoptr(VentureEntity) prototype = NULL;
	g_autoptr(GPtrArray) entities = NULL;
	g_autofree gchar *sql = NULL;
	g_autofree gchar *table = NULL;
	GList *params = NULL;

	g_return_val_if_fail(VENTURE_IS_DATABASE(self), NULL);
	g_return_val_if_fail(NULL != uuid, NULL);

	prototype = g_object_new(entity_type, NULL);
	table = venture_schema_quote_identifier(
		venture_entity_get_table_name(prototype));

	sql = g_strdup_printf("SELECT * FROM %s WHERE \"uuid\" = %s", table,
		(VENTURE_DATABASE_BACKEND_POSTGRES == self->backend) ? "$1" : "?");

	params = g_list_append(params, orm_value_new_string(uuid));
	entities = venture_database_fetch(self, entity_type, sql, params, error);
	g_list_free_full(params, (GDestroyNotify)orm_value_free);

	if ((NULL == entities) || (0 == entities->len))
		return NULL;

	if (!venture_access_policy_check_read(venture_database_get_access_policy(self), g_ptr_array_index(entities, 0), error)) return NULL;
	return g_object_ref(g_ptr_array_index(entities, 0));
}

GPtrArray *
venture_database_find(
	VentureDatabase	 *self,
	VentureQuery	 *query,
	GError		**error
){
	g_autofree gchar *sql = NULL;
	GPtrArray *entities;
	GList *params = NULL;

	g_return_val_if_fail(VENTURE_IS_DATABASE(self), NULL);
	g_return_val_if_fail(VENTURE_IS_QUERY(query), NULL);

	if (NULL != venture_access_policy_get_actor(venture_database_get_access_policy(self)) || venture_access_policy_get_organization(self->access_policy) != 0) return venture_access_policy_find(self->access_policy, query, error);

	sql = venture_query_to_sql(query, venture_database_dialect(self), FALSE,
	                           &params);
	entities = venture_database_fetch(self,
		venture_query_get_entity_type(query), sql, params, error);
	g_list_free_full(params, (GDestroyNotify)orm_value_free);

	return entities;
}

/*
 * One record at a time, from one cursor, so a reader that needs only the
 * first N rows that pass a test stops reading at the Nth instead of
 * building every row of the table first. The access policy pages a list
 * this way: it judges each row itself, which is why this refuses to run
 * while an actor or an organization is in scope -- it would hand back
 * rows nobody had judged.
 */
gboolean
venture_database_find_each(
	VentureDatabase		 *self,
	VentureQuery		 *query,
	VentureDatabaseEachFunc	  func,
	gpointer		  user_data,
	GError			**error
){
	g_autoptr(OrmResult) result = NULL;
	g_autofree gchar *sql = NULL;
	GType entity_type;
	GList *params = NULL;

	g_return_val_if_fail(VENTURE_IS_DATABASE(self), FALSE);
	g_return_val_if_fail(VENTURE_IS_QUERY(query), FALSE);
	g_return_val_if_fail(NULL != func, FALSE);

	if (NULL != venture_access_policy_get_actor(self->access_policy) ||
	    0 != venture_access_policy_get_organization(self->access_policy))
	{
		g_critical("venture_database_find_each() called inside an access scope; "
		           "it would return rows the policy never judged");
		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_FAILED,
		            "Streaming reads run only in the internal scope");
		return FALSE;
	}

	entity_type = venture_query_get_entity_type(query);
	venture_entity_type_ensure_frozen(entity_type);
	sql = venture_query_to_sql(query, venture_database_dialect(self), FALSE,
	                           &params);
	result = venture_database_query_raw(self, sql, params, error);
	g_list_free_full(params, (GDestroyNotify)orm_value_free);

	if (NULL == result)
		return FALSE;

	/* Records are built VENTURE_DATABASE_BUILD_CHUNK at a time on a
	 * connection's thread (step 5 addendum), handed to @func one by one
	 * here; a walk that stops has built at most one chunk past it. */
	for (;;)
	{
		g_autoptr(GPtrArray) chunk = NULL;
		gboolean go_on = TRUE;
		guint i;

		/* The rows are in memory, but building and judging them is most
		 * of a long walk: given up between chunks as well. */
		if (g_cancellable_is_cancelled(venture_database_context(self)->read_cancellable))
		{
			g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_TIMEOUT,
			                    "The read was given up: nobody waits for it any more");
			return FALSE;
		}
		chunk = venture_database_build_chunk(self, entity_type, result);
		if (NULL == chunk || 0 == chunk->len)
			break;
		for (i = 0; i < chunk->len && go_on; i++)
		{
			__atomic_add_fetch(&self->streamed_rows, 1, __ATOMIC_RELAXED);
			venture_fiber_count_streamed_row();
			go_on = func(g_ptr_array_index(chunk, i), user_data);
		}
		if (!go_on || chunk->len < VENTURE_DATABASE_BUILD_CHUNK)
			break;
	}

	/* A half-read cursor holds SQLite's read snapshot until it is
	 * finalized; the autoptr closes it here, before anything else runs. */
	return TRUE;
}

VentureEntity *
venture_database_find_one(
	VentureDatabase	 *self,
	VentureQuery	 *query,
	GError		**error
){
	g_autoptr(GPtrArray) entities = NULL;

	g_return_val_if_fail(VENTURE_IS_DATABASE(self), NULL);
	g_return_val_if_fail(VENTURE_IS_QUERY(query), NULL);

	venture_query_set_limit(query, 1);
	entities = venture_database_find(self, query, error);

	if ((NULL == entities) || (0 == entities->len))
		return NULL;

	return g_object_ref(g_ptr_array_index(entities, 0));
}

gint64
venture_database_count(
	VentureDatabase	 *self,
	VentureQuery	 *query,
	GError		**error
){
	g_autoptr(OrmResult) result = NULL;
	g_autofree gchar *sql = NULL;
	GList *params = NULL;
	gint64 count;

	g_return_val_if_fail(VENTURE_IS_DATABASE(self), -1);
	g_return_val_if_fail(VENTURE_IS_QUERY(query), -1);

	if (NULL != venture_access_policy_get_actor(venture_database_get_access_policy(self)) || venture_access_policy_get_organization(self->access_policy) != 0) return venture_access_policy_count(self->access_policy, query, error);

	sql = venture_query_to_sql(query, venture_database_dialect(self), TRUE,
	                           &params);
	result = venture_database_query_raw(self, sql, params, error);
	g_list_free_full(params, (GDestroyNotify)orm_value_free);

	if (NULL == result)
		return -1;

	count = orm_result_next(result)
		? orm_row_get_integer(orm_result_get_row(result), 0)
		: 0;

	return count;
}

/* --- Deleting ------------------------------------------------------------ */

gboolean
venture_database_delete(
	VentureDatabase		 *self,
	VentureEntity		 *entity,
	const VentureActor	 *actor,
	GError			**error
){
	g_autoptr(GDateTime) now = NULL;
	g_autoptr(VentureDatabaseTurn) ledger_lock = NULL;
	gint64 expected_version;

	g_return_val_if_fail(VENTURE_IS_DATABASE(self), FALSE);
	g_return_val_if_fail(VENTURE_IS_ENTITY(entity), FALSE);
	if (!venture_accounting_operation_guard_write(self, entity, actor, error))
		return FALSE;
	if (!venture_access_policy_check_write(venture_database_get_access_policy(self), entity, "delete", error)) return FALSE;
	if (!venture_pipelines_check_removal(entity, error))
		return FALSE;
	/* The default business is where records with no other home are filed;
	 * hiding it hides them all. Make another business the default first. */
	if (VENTURE_IS_ORGANIZATION(entity) && !venture_entity_is_deleted(entity))
	{
		gboolean is_default = FALSE;

		g_object_get(entity, "is-default", &is_default, NULL);
		if (is_default)
		{
			venture_set_error_validation(error, "organization",
				"The default business can't be deleted; make another business the default first");
			return FALSE;
		}
	}

	{
		gboolean handled;
		gboolean result = venture_quotes_remove_hook(self, entity, 0, actor, &handled, error);
		if (handled || !result) return result;
	}

	venture_database_context(self)->writes++;
	ledger_lock = venture_database_turn_acquire(self, error);
	if (NULL == ledger_lock)
		return FALSE;
	if (!venture_ledger_check_write(self, entity, NULL, TRUE, NULL, error))
		return FALSE;
	if (stripe_owned(entity))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
			"Stripe evidence is retained by VentureStripeService");
		return FALSE;
	}
	if (!venture_billing_check_removal(self, entity, error))
		return FALSE;
	if (!check_subsystem_write(self, entity, TRUE, error) ||
		!venture_payables_check_removal(self, entity, error) ||
		!venture_receivables_check_removal(self, entity, error))
		return FALSE;
	if (!venture_sequences_check_removal(entity, error))
		return FALSE;
	if (!venture_periods_check_removal(self, entity, error))
		return FALSE;
	if (!venture_assets_check_removal(self, entity, error))
		return FALSE;
	if (!venture_attribution_check_removal(entity, error) || !venture_marketing_check_removal(entity, error) ||
	    !venture_referrals_check_removal(entity, error))
		return FALSE;
	if (!venture_mail_check_removal(entity, error))
		return FALSE;
	if (!venture_quotes_check_removal(self, entity, error))
		return FALSE;
	{
		gboolean handled;
		gboolean result = venture_pipelines_remove_hook(self, entity, 0, actor, &handled, error);
		if (handled || !result) return result;
	}

	if (!venture_entity_is_persisted(entity))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_NOT_FOUND,
		                    "That record has never been saved");
		return FALSE;
	}

	if (venture_entity_is_deleted(entity))
		return TRUE;

	/*
	 * Soft deletion, always. An expense that appeared in a filed return
	 * has to stay reconstructable, and a report over a past period must
	 * still produce the number it produced then.
	 */
	now = venture_time_now();
	g_object_set(entity, "deleted-at", now, NULL);

	/* Bump the version before writing, not after: the UPDATE writes every
	 * column including this one, so touching afterwards would leave the
	 * object one ahead of the row and make the next save look like a
	 * conflict with itself. */
	expected_version = venture_entity_get_version(entity);
	venture_database_stamp_actor(entity, actor, FALSE);
	venture_entity_touch(entity);

	if (!venture_database_update(self, entity, expected_version, error))
		return FALSE;

	venture_database_record_audit(self, VENTURE_AUDIT_ACTION_DELETE, entity,
	                              NULL, actor);

	{
		g_autoptr(VentureAccessScope) internal = venture_access_policy_enter(venture_database_get_access_policy(self), NULL);
		venture_accounting_operation_suspend(self);
		if (!venture_entity_is_working_copy(entity))
			g_signal_emit(self, venture_database_signals[SIGNAL_ENTITY_DELETED], 0,
		              entity);
		venture_accounting_operation_resume(self);
	}

	return TRUE;
}


gboolean
venture_database_restore(
	VentureDatabase		 *self,
	VentureEntity		 *entity,
	const VentureActor	 *actor,
	GError			**error
){
	gint64 expected_version;
	g_autoptr(VentureDatabaseTurn) ledger_lock = NULL;

	g_return_val_if_fail(VENTURE_IS_DATABASE(self), FALSE);
	g_return_val_if_fail(VENTURE_IS_ENTITY(entity), FALSE);
	if (!venture_accounting_operation_guard_write(self, entity, actor, error))
		return FALSE;
	if (!venture_access_policy_check_write(venture_database_get_access_policy(self), entity, "write", error)) return FALSE;
	if (!venture_pipelines_check_removal(entity, error))
		return FALSE;

	{
		gboolean handled;
		gboolean result = venture_quotes_remove_hook(self, entity, 1, actor, &handled, error);
		if (handled || !result) return result;
	}

	venture_database_context(self)->writes++;
	ledger_lock = venture_database_turn_acquire(self, error);
	if (NULL == ledger_lock)
		return FALSE;
	if (!venture_ledger_check_write(self, entity, NULL, TRUE, NULL, error))
		return FALSE;
	if (stripe_owned(entity))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
			"Stripe evidence is retained by VentureStripeService");
		return FALSE;
	}
	if (!venture_billing_check_removal(self, entity, error))
		return FALSE;
	if (!check_subsystem_write(self, entity, TRUE, error) ||
		!venture_payables_check_removal(self, entity, error) ||
		!venture_receivables_check_removal(self, entity, error))
		return FALSE;
	if (!venture_sequences_check_removal(entity, error))
		return FALSE;
	if (!venture_periods_check_removal(self, entity, error))
		return FALSE;
	if (!venture_assets_check_removal(self, entity, error))
		return FALSE;
	if (!venture_attribution_check_removal(entity, error) || !venture_marketing_check_removal(entity, error) ||
	    !venture_referrals_check_removal(entity, error))
		return FALSE;
	if (!venture_mail_check_removal(entity, error))
		return FALSE;
	if (!venture_quotes_check_removal(self, entity, error))
		return FALSE;
	{
		gboolean handled;
		gboolean result = venture_pipelines_remove_hook(self, entity, 1, actor, &handled, error);
		if (handled || !result) return result;
	}

	if (!venture_entity_is_deleted(entity))
		return TRUE;

	g_object_set(entity, "deleted-at", NULL, NULL);

	expected_version = venture_entity_get_version(entity);
	venture_database_stamp_actor(entity, actor, FALSE);
	venture_entity_touch(entity);

	if (!venture_database_update(self, entity, expected_version, error))
		return FALSE;

	venture_database_record_audit(self, VENTURE_AUDIT_ACTION_UPDATE, entity,
	                              NULL, actor);

	return TRUE;
}

gboolean
venture_database_purge(
	VentureDatabase		 *self,
	VentureEntity		 *entity,
	const VentureActor	 *actor,
	GError			**error
){
	g_autofree gchar *sql = NULL;
	g_autofree gchar *table = NULL;
	GList *params = NULL;
	gboolean ok;
	g_autoptr(VentureDatabaseTurn) ledger_lock = NULL;

	g_return_val_if_fail(VENTURE_IS_DATABASE(self), FALSE);
	g_return_val_if_fail(VENTURE_IS_ENTITY(entity), FALSE);
	if (!venture_accounting_operation_guard_write(self, entity, actor, error))
		return FALSE;
	if (!venture_access_policy_check_write(venture_database_get_access_policy(self), entity, "delete", error)) return FALSE;
	if (!venture_sales_check_purge(self, entity, error)) return FALSE;
	if (!venture_pipelines_check_removal(entity, error))
		return FALSE;

	{
		gboolean handled;
		gboolean result = venture_quotes_remove_hook(self, entity, 2, actor, &handled, error);
		if (handled || !result) return result;
	}

	venture_database_context(self)->writes++;
	ledger_lock = venture_database_turn_acquire(self, error);
	if (NULL == ledger_lock)
		return FALSE;
	if (!venture_ledger_check_write(self, entity, NULL, TRUE, NULL, error))
		return FALSE;
	if (stripe_owned(entity))
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
			"Stripe evidence is retained by VentureStripeService");
		return FALSE;
	}
	if (!venture_billing_check_removal(self, entity, error))
		return FALSE;
	if (!check_subsystem_write(self, entity, TRUE, error) ||
		!venture_payables_check_removal(self, entity, error) ||
		!venture_receivables_check_removal(self, entity, error))
		return FALSE;
	if (!venture_sequences_check_removal(entity, error))
		return FALSE;
	if (!venture_periods_check_removal(self, entity, error))
		return FALSE;
	if (!venture_assets_check_removal(self, entity, error))
		return FALSE;
	if (!venture_attribution_check_removal(entity, error) || !venture_marketing_check_removal(entity, error) ||
	    !venture_referrals_check_removal(entity, error))
		return FALSE;
	if (!venture_mail_check_removal(entity, error))
		return FALSE;
	if (!venture_quotes_check_removal(self, entity, error))
		return FALSE;
	{
		gboolean handled;
		gboolean result = venture_pipelines_remove_hook(self, entity, 2, actor, &handled, error);
		if (handled || !result) return result;
	}

	if (!venture_entity_is_persisted(entity))
		return TRUE;

	/* Audited before the row goes, since afterwards there is nothing left
	 * to describe. */
	venture_database_record_audit(self, VENTURE_AUDIT_ACTION_DELETE, entity,
	                              NULL, actor);

	table = venture_schema_quote_identifier(
		venture_entity_get_table_name(entity));
	sql = g_strdup_printf("DELETE FROM %s WHERE \"id\" = %s", table,
		(VENTURE_DATABASE_BACKEND_POSTGRES == self->backend) ? "$1" : "?");

	params = g_list_append(params,
		orm_value_new_integer(venture_entity_get_id(entity)));
	ok = venture_database_execute(self, sql, params, error);
	g_list_free_full(params, (GDestroyNotify)orm_value_free);

	if (ok)
		venture_entity_set_id(entity, 0);

	return ok;
}

/* --- Ledger -------------------------------------------------------------- */

gboolean
venture_database_save_ledger_transaction(
	VentureDatabase		 *self,
	GPtrArray		 *entries,
	const VentureActor	 *actor,
	GError			**error
){
	g_autoptr(VentureMoney) debits = NULL;
	g_autoptr(VentureMoney) credits = NULL;
	guint i;

	g_return_val_if_fail(VENTURE_IS_DATABASE(self), FALSE);
	g_return_val_if_fail(NULL != entries, FALSE);

	if (0 == entries->len)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_VALIDATION,
		                    "A ledger transaction needs at least one line");
		return FALSE;
	}

	debits = venture_money_new_zero(NULL);
	credits = venture_money_new_zero(NULL);

	for (i = 0; i < entries->len; i++)
	{
		g_autoptr(VentureMoney) amount = NULL;
		g_autoptr(VentureMoney) total = NULL;
		VentureEntity *entry;
		VentureLedgerSide side;

		entry = g_ptr_array_index(entries, i);

		if (!VENTURE_IS_LEDGER_ENTRY(entry))
		{
			g_set_error_literal(error, VENTURE_ERROR,
			                    VENTURE_ERROR_INVALID_ARGUMENT,
			                    "A ledger transaction may only contain "
			                    "ledger entries");
			return FALSE;
		}

		g_object_get(entry, "amount", &amount, "side", &side, NULL);

		if (NULL == amount)
			continue;

		if (VENTURE_LEDGER_SIDE_DEBIT == side)
		{
			total = venture_money_add(debits, amount, error);

			if (NULL == total)
				return FALSE;

			g_clear_pointer(&debits, venture_money_free);
			debits = g_steal_pointer(&total);
		}
		else
		{
			total = venture_money_add(credits, amount, error);

			if (NULL == total)
				return FALSE;

			g_clear_pointer(&credits, venture_money_free);
			credits = g_steal_pointer(&total);
		}
	}

	/*
	 * Refuse the whole set rather than write part of it. A half-posted
	 * transaction leaves the books wrong in a way nothing downstream can
	 * detect, which is far worse than an error the operator can see.
	 */
	if (!venture_money_equal(debits, credits))
	{
		g_autofree gchar *debit_text = NULL;
		g_autofree gchar *credit_text = NULL;

		debit_text = venture_money_to_string(debits);
		credit_text = venture_money_to_string(credits);

		g_set_error(error, VENTURE_ERROR, VENTURE_ERROR_BALANCE,
		            "This transaction does not balance: debits total %s "
		            "but credits total %s", debit_text, credit_text);
		return FALSE;
	}

	/* Compatibility callers still cross the same journal posting boundary. */
	return venture_ledger_post_legacy(self, entries, actor, error);
}

/* --- Aggregation --------------------------------------------------------- */

VentureMoney *
venture_database_sum_money(
	VentureDatabase	 *self,
	VentureQuery	 *query,
	const gchar	 *field,
	GError		**error
){
	g_autoptr(OrmResult) result = NULL;
	g_autofree gchar *base_sql = NULL;
	g_autofree gchar *sql = NULL;
	g_autofree gchar *amount_column = NULL;
	g_autofree gchar *currency_column = NULL;
	g_autofree gchar *column_base = NULL;
	const gchar *where;
	GList *params = NULL;
	VentureMoney *total = NULL;

	g_return_val_if_fail(VENTURE_IS_DATABASE(self), NULL);
	g_return_val_if_fail(VENTURE_IS_QUERY(query), NULL);
	g_return_val_if_fail(NULL != field, NULL);

	column_base = venture_entity_property_to_column(field);
	amount_column = g_strconcat(column_base,
		VENTURE_SCHEMA_MONEY_AMOUNT_SUFFIX, NULL);
	currency_column = g_strconcat(column_base,
		VENTURE_SCHEMA_MONEY_CURRENCY_SUFFIX, NULL);

	/* Reuse the query compiler for the WHERE clause so filters, scoping
	 * and soft deletion behave identically to a normal fetch, then splice
	 * the aggregate over the top. */
	base_sql = venture_query_to_sql(query, venture_database_dialect(self),
	                                TRUE, &params);
	where = strstr(base_sql, " WHERE ");

	{
		g_autoptr(VentureEntity) prototype = NULL;
		g_autofree gchar *table = NULL;
		g_autofree gchar *quoted_amount = NULL;
		g_autofree gchar *quoted_currency = NULL;

		prototype = g_object_new(venture_query_get_entity_type(query), NULL);
		table = venture_schema_quote_identifier(
			venture_entity_get_table_name(prototype));
		quoted_amount = venture_schema_quote_identifier(amount_column);
		quoted_currency = venture_schema_quote_identifier(currency_column);

		/*
		 * Grouped by currency and ordered by row count, so the first
		 * row is the currency most records are in. Adding across
		 * currencies without a rate would produce a confidently wrong
		 * number, so the minority ones are reported separately rather
		 * than folded in.
		 */
		/*
		 * The SUM is cast back to an integer explicitly.
		 *
		 * SQLite returns SUM(integer) as an integer, but PostgreSQL
		 * widens SUM(bigint) to numeric -- so the typed accessor below
		 * asserted on PostgreSQL while every SQLite run passed. Money
		 * is integer minor units on both, and the cast says so once
		 * rather than making the reader of every total wonder which
		 * backend produced it.
		 */
		sql = g_strdup_printf(
			"SELECT CAST(SUM(%s) AS BIGINT), %s, MAX(%s), COUNT(*) "
			"FROM %s%s GROUP BY %s ORDER BY COUNT(*) DESC",
			quoted_amount, quoted_currency,
			venture_schema_quote_identifier(
				g_strconcat(column_base,
				            VENTURE_SCHEMA_MONEY_EXPONENT_SUFFIX,
				            NULL)),
			table,
			(NULL != where) ? where : "",
			quoted_currency);
	}

	result = venture_database_query_raw(self, sql, params, error);
	g_list_free_full(params, (GDestroyNotify)orm_value_free);

	if (NULL == result)
		return NULL;

	if (orm_result_next(result))
	{
		OrmRow *row;

		row = orm_result_get_row(result);

		if (!orm_row_is_null(row, 0))
		{
			total = venture_money_new(orm_row_get_integer(row, 0),
			                          orm_row_get_string(row, 1),
			                          (guint8)orm_row_get_integer(row, 2));
		}
	}

	/* An empty set totals to zero rather than to an error: a month with
	 * no sales should report 0.00. */
	if (NULL == total)
		total = venture_money_new_zero(NULL);

	return total;
}

/* --- Migration and seeding ----------------------------------------------- */

gint64
venture_database_get_schema_version(VentureDatabase *self)
{
	g_autoptr(OrmResult) result = NULL;

	g_return_val_if_fail(VENTURE_IS_DATABASE(self), 0);

	result = venture_database_query_raw(self,
		"SELECT version FROM venture_schema_version LIMIT 1", NULL, NULL);

	if ((NULL == result) || !orm_result_next(result))
		return 0;

	return orm_row_get_integer(orm_result_get_row(result), 0);
}

/*
 * Creates the row a fresh install needs, if the table is empty. Returns the
 * identifier of the record, whether it was just made or already existed.
 */
static gint64
venture_database_seed_default_organization(
	VentureDatabase	 *self,
	GError		**error
){
	g_autoptr(VentureQuery) query = NULL;
	g_autoptr(VentureEntity) existing = NULL;
	g_autoptr(VentureOrganization) organization = NULL;

	query = venture_query_new(VENTURE_TYPE_ORGANIZATION);
	existing = venture_database_find_one(self, query, NULL);

	if (NULL != existing)
		return venture_entity_get_id(existing);

	organization = venture_organization_new();
	g_object_set(organization,
	             "name", "Default",
	             "slug", "default",
	             "kind", VENTURE_ORGANIZATION_KIND_SOLE_PROPRIETOR,
	             "default-currency", venture_money_get_default_currency(),
	             "fiscal-year-start-month", (gint64)1,
	             "is-default", TRUE,
	             "active", TRUE,
	             NULL);

	if (!venture_database_save(self, VENTURE_ENTITY(organization), NULL, error))
		return 0;

	return venture_entity_get_id(VENTURE_ENTITY(organization));
}

/*
 * Whether a seed may write @type_name's rows. A seed belongs to a module's
 * type, and a hidden type's table is never created by reconciliation: on
 * an install that never had the module on, counting its rows is a query
 * against a table that does not exist and startup refuses. Skipping is
 * what makes the seed happen later rather than never -- the start that
 * finds the module on has just created the table empty, and the seed's own
 * empty-table test fills it then.
 */
static gboolean
venture_database_seed_wanted(
	VentureEntityRegistry	*registry,
	const gchar		*type_name
){
	return venture_entity_registry_is_type_enabled(registry, type_name);
}

/*
 * A minimal chart of accounts. Enough to post a sale and an expense without
 * the operator having to invent an accounting structure before recording
 * anything, and conventional enough that an accountant will recognise it.
 */
static gboolean
venture_database_seed_accounts(
	VentureDatabase		 *self,
	VentureEntityRegistry	 *registry,
	gint64			  organization_id,
	GError			**error
){
	static const struct
	{
		const gchar		*code;
		const gchar		*name;
		VentureAccountKind	 kind;
	} accounts[] = {
		{ "1000", "Cash",                  VENTURE_ACCOUNT_KIND_ASSET },
		{ "1050", "Processor clearing",    VENTURE_ACCOUNT_KIND_ASSET },
		{ "1100", "Accounts receivable",   VENTURE_ACCOUNT_KIND_ASSET },
		{ "1200", "Inventory",             VENTURE_ACCOUNT_KIND_ASSET },
		{ "1300", "Recoverable tax",       VENTURE_ACCOUNT_KIND_ASSET },
		{ "2000", "Accounts payable",      VENTURE_ACCOUNT_KIND_LIABILITY },
		{ "2100", "Sales tax payable",     VENTURE_ACCOUNT_KIND_LIABILITY },
		{ "2200", "Deferred revenue",      VENTURE_ACCOUNT_KIND_LIABILITY },
		{ "2500", "Notes payable",         VENTURE_ACCOUNT_KIND_LIABILITY },
		{ "3000", "Owner's equity",        VENTURE_ACCOUNT_KIND_EQUITY },
		{ "3100", "Owner's draw",          VENTURE_ACCOUNT_KIND_EQUITY },
		{ "4000", "Sales",                 VENTURE_ACCOUNT_KIND_INCOME },
		{ "4100", "Shipping income",       VENTURE_ACCOUNT_KIND_INCOME },
		{ "5000", "Cost of goods sold",    VENTURE_ACCOUNT_KIND_EXPENSE },
		{ "6000", "Platform fees",         VENTURE_ACCOUNT_KIND_EXPENSE },
		{ "6100", "Shipping expense",      VENTURE_ACCOUNT_KIND_EXPENSE },
		{ "6200", "Advertising",           VENTURE_ACCOUNT_KIND_EXPENSE },
		{ "6300", "Software and services", VENTURE_ACCOUNT_KIND_EXPENSE },
		{ "6400", "Supplies",              VENTURE_ACCOUNT_KIND_EXPENSE },
		{ "6500", "Professional fees",     VENTURE_ACCOUNT_KIND_EXPENSE },
		{ "6600", "Home office",           VENTURE_ACCOUNT_KIND_EXPENSE },
		{ "6700", "Travel",                VENTURE_ACCOUNT_KIND_EXPENSE },
		{ "6800", "Bad debt",              VENTURE_ACCOUNT_KIND_EXPENSE },
		{ "6900", "General expenses",      VENTURE_ACCOUNT_KIND_EXPENSE },
		{ "7600", "Exchange gain/loss",    VENTURE_ACCOUNT_KIND_EXPENSE }
	};
	g_autoptr(VentureQuery) query = NULL;
	gint64 existing;
	gsize i;

	if (!venture_database_seed_wanted(registry, "account"))
		return TRUE;

	query = venture_query_new(VENTURE_TYPE_ACCOUNT);
	existing = venture_database_count(self, query, error);

	/* A failed count must stop the seed, not stand in for "none": treating
	 * the error as an empty table would duplicate the whole chart of
	 * accounts on the next successful start. */
	if (existing < 0)
		return FALSE;

	/* Seeding is only for a genuinely empty install; re-running must not
	 * resurrect accounts the operator deliberately removed. */
	if (existing > 0)
		return TRUE;

	for (i = 0; i < G_N_ELEMENTS(accounts); i++)
	{
		g_autoptr(VentureAccount) account = NULL;

		account = venture_account_new();
		g_object_set(account,
		             "code", accounts[i].code,
		             "name", accounts[i].name,
		             "kind", accounts[i].kind,
		             "active", TRUE,
		             NULL);
		venture_entity_set_organization_id(VENTURE_ENTITY(account),
		                                   organization_id);

		if (!venture_database_save(self, VENTURE_ENTITY(account), NULL, error))
			return FALSE;
	}

	return TRUE;
}

/*
 * Common deduction categories. Every one defaults to REVIEW rather than a
 * deduction percentage, because the categories that are actually
 * contentious -- meals, home office, vehicle -- are exactly the ones where a
 * confident default would be doing the operator a disservice.
 */
static gboolean
venture_database_seed_tax_categories(
	VentureDatabase		 *self,
	VentureEntityRegistry	 *registry,
	gint64			  organization_id,
	GError			**error
){
	static const struct
	{
		const gchar		*code;
		const gchar		*name;
		VentureDeductibility	 deductibility;
		gint64			 business_use;
	} categories[] = {
		{ "ADVERTISING", "Advertising and promotion",
		  VENTURE_DEDUCTIBILITY_FULL, 100 },
		{ "SUPPLIES", "Supplies and materials",
		  VENTURE_DEDUCTIBILITY_FULL, 100 },
		{ "SOFTWARE", "Software and subscriptions",
		  VENTURE_DEDUCTIBILITY_FULL, 100 },
		{ "FEES", "Platform and payment fees",
		  VENTURE_DEDUCTIBILITY_FULL, 100 },
		{ "SHIPPING", "Shipping and postage",
		  VENTURE_DEDUCTIBILITY_FULL, 100 },
		{ "PROFESSIONAL", "Professional services",
		  VENTURE_DEDUCTIBILITY_FULL, 100 },
		{ "EDUCATION", "Education and training",
		  VENTURE_DEDUCTIBILITY_FULL, 100 },
		{ "HOME_OFFICE", "Home office",
		  VENTURE_DEDUCTIBILITY_PARTIAL, 0 },
		{ "VEHICLE", "Vehicle and mileage",
		  VENTURE_DEDUCTIBILITY_PARTIAL, 0 },
		{ "MEALS", "Meals",
		  VENTURE_DEDUCTIBILITY_PARTIAL, 50 },
		{ "TRAVEL", "Travel",
		  VENTURE_DEDUCTIBILITY_REVIEW, 0 },
		{ "EQUIPMENT", "Equipment",
		  VENTURE_DEDUCTIBILITY_CAPITAL, 0 },
		{ "PERSONAL", "Personal, not deductible",
		  VENTURE_DEDUCTIBILITY_NONE, 0 }
	};
	g_autoptr(VentureQuery) query = NULL;
	gint64 existing;
	gsize i;

	if (!venture_database_seed_wanted(registry, "tax_category"))
		return TRUE;

	query = venture_query_new(VENTURE_TYPE_TAX_CATEGORY);
	existing = venture_database_count(self, query, error);

	if (existing < 0)
		return FALSE;

	if (existing > 0)
		return TRUE;

	for (i = 0; i < G_N_ELEMENTS(categories); i++)
	{
		g_autoptr(VentureTaxCategory) category = NULL;

		category = venture_tax_category_new();
		g_object_set(category,
		             "code", categories[i].code,
		             "name", categories[i].name,
		             "deductibility", categories[i].deductibility,
		             "default-business-use-percent", categories[i].business_use,
		             NULL);
		venture_entity_set_organization_id(VENTURE_ENTITY(category),
		                                   organization_id);

		if (!venture_database_save(self, VENTURE_ENTITY(category), NULL,
		                           error))
			return FALSE;
	}

	return TRUE;
}

gboolean
venture_database_migrate(
	VentureDatabase *self,
	VentureEntityRegistry *registry,
	GError **error
){
	g_autoptr(VentureDatabaseTurn) lock = NULL;
	g_autoptr(OrmMigrator) migrator = NULL;
	g_autoptr(GArray) applied = NULL;
	g_autoptr(GArray) pending = NULL;
	gint64 organization_id;

	g_return_val_if_fail(VENTURE_IS_DATABASE(self), FALSE);
	g_return_val_if_fail(VENTURE_IS_ENTITY_REGISTRY(registry), FALSE);
	lock = venture_database_turn_acquire(self, error);
	if (NULL == lock)
		return FALSE;
	if (DB_TX(self)->depth != 0)
	{
		g_set_error_literal(error, VENTURE_ERROR, VENTURE_ERROR_CONFLICT,
			"Startup migrations require an idle database connection");
		return FALSE;
	}
	migrator = venture_migrations_new(self->connection, self->backend, error);
	/* Refuse changed or unknown history before touching application tables. */
	if (migrator == NULL || !orm_migrator_status(migrator, &applied, &pending, error))
		return FALSE;
	if (!venture_schema_create_all(self->connection, registry, error) ||
		!orm_migrator_up(migrator, 0, error))
		return FALSE;

	organization_id = venture_database_seed_default_organization(self, error);
	if (organization_id == 0 ||
		!venture_database_seed_accounts(self, registry, organization_id, error) ||
		!venture_database_seed_tax_categories(self, registry, organization_id, error) ||
		!venture_setup_seed_defaults(self, organization_id, NULL, error) ||
		!venture_pipelines_migrate(self, error))
		return FALSE;
	/* The currency table exists now, whatever state it was in when the
	 * context was built; every stored amount in a user-defined currency
	 * must display correctly from the first request. */
	if (!venture_currency_database_migrated(self, error))
		return FALSE;
	/* The stock engine's tables, and every inventory item it has not met
	 * yet brought in from its rows -- after the currencies, whose
	 * exponents its costs need. */
	return venture_stock_engine_migrate(self, error);
}

/* A one-use permit is consumed before callbacks can re-enter a generic save. */
gboolean
venture_stripe_save_owned(VentureDatabase *database, VentureEntity *entity,
	const VentureActor *actor, GError **error)
{
	gboolean ok;
	g_autoptr(VentureDatabaseTurn) locker = venture_database_turn_acquire(database, error);

	if (NULL == locker)
		return FALSE;
	DB_TX(database)->stripe_write_permit = entity;
	ok = venture_database_save(database, entity, actor, error);
	DB_TX(database)->stripe_write_permit = NULL;
	return ok;
}

VentureAssetService *
venture_asset_service_get(VentureDatabase *database)
{
	if (database->asset_service == NULL)
		database->asset_service = g_object_new(VENTURE_TYPE_ASSET_SERVICE, "database", database, NULL);
	return database->asset_service;
}

VentureAccessPolicy *
venture_database_get_access_policy(VentureDatabase *self)
{
	if (NULL == self->access_policy)
		self->access_policy = venture_access_policy_new(self);
	return self->access_policy;
}

gboolean venture_database_has_transaction(VentureDatabase *self)
{
	g_return_val_if_fail(VENTURE_IS_DATABASE(self), FALSE);

	/* Not the turn. The other stack in test (c), and the idle that
	 * waits out a transaction, both ask while the holder still has it. */
	return DB_TX(self)->depth != 0;
}

VentureMailOutbox *venture_database_get_mail_outbox(VentureDatabase *self)
{
	if (!self->mail_outbox)
		self->mail_outbox = g_object_new(VENTURE_TYPE_MAIL_OUTBOX, "database", self, NULL);
	return self->mail_outbox;
}

VentureLeadService *
venture_database_get_lead_service(VentureDatabase *self)
{
	g_return_val_if_fail(VENTURE_IS_DATABASE(self), NULL);
	if (!writer_turn_lock(self, NULL))
		return NULL;
	if (self->lead_service == NULL)
		self->lead_service = g_object_new(VENTURE_TYPE_LEAD_SERVICE, "database", self, NULL);
	writer_turn_unlock(self);
	return self->lead_service;
}

VentureActivityService *
venture_database_get_activity_service(VentureDatabase *database)
{
	return database->activities;
}

VenturePayablesService *
venture_database_get_payables_service(VentureDatabase *database)
{
	g_return_val_if_fail(VENTURE_IS_DATABASE(database), NULL);
	if (database->payables == NULL)
		database->payables = g_object_new(VENTURE_TYPE_PAYABLES_SERVICE, "database", database, NULL);
	return database->payables;
}

VentureBankMatchService *
venture_database_get_bank_match_service(VentureDatabase *database)
{
	g_return_val_if_fail(VENTURE_IS_DATABASE(database), NULL);
	if (database->bank_match_service == NULL)
		database->bank_match_service = g_object_new(VENTURE_TYPE_BANK_MATCH_SERVICE,
			"database", database, NULL);
	return database->bank_match_service;
}

VentureDealService *
venture_database_get_deal_service(VentureDatabase *self)
{
	g_return_val_if_fail(VENTURE_IS_DATABASE(self), NULL);
	if (NULL == self->deal_service)
		self->deal_service = g_object_new(VENTURE_TYPE_DEAL_SERVICE, "database", self, NULL);
	return self->deal_service;
}

VentureSequenceService *
venture_sequence_service_get(VentureDatabase *database)
{
	g_return_val_if_fail(VENTURE_IS_DATABASE(database), NULL);
	if (database->sequence_service == NULL)
	{
		database->sequence_service = g_object_new(VENTURE_TYPE_SEQUENCE_SERVICE, "database", database, NULL);
		venture_sequence_mail_install(database->sequence_service, database);
	}
	return database->sequence_service;
}

VentureActionRegistry *
venture_database_get_action_registry(VentureDatabase *self)
{
	if (NULL == self->actions)
	{
		self->actions = g_object_new(VENTURE_TYPE_ACTION_REGISTRY, "database", self, NULL);
		venture_tenant_actions_register(self);
		venture_journal_actions_register(self);
		venture_cutover_actions_register(self);
		venture_setup_actions_register(self);
		venture_recurring_register_actions(self);
		venture_progress_actions_register(self);
		venture_portal_actions_register(self);
		venture_supplier_portal_actions_register(self);
		venture_backup_actions_register(self);
		venture_tax_filing_actions_register(self);
		venture_dunning_actions_register(self);
		venture_payment_plan_actions_register(self);
		venture_late_fee_actions_register(self);
		venture_backup_schedule_actions_register(self);
		venture_crm_import_actions_register(self);
		venture_books_import_actions_register(self);
		venture_dedupe_actions_register(self);
		venture_mfa_actions_register(self);
		venture_ocr_actions_register(self);
		venture_projects_actions_register(self);
		venture_activity_actions_register(self);
		venture_commerce_actions_register(self);
		venture_stripe_actions_register(self);
		venture_ai_provider_actions_register(self);
		venture_marketing_actions_register(self);
		venture_attribution_actions_register(self);
		venture_referrals_actions_register(self);
		venture_jobs_actions_register(self);
		venture_close_actions_register(self);
		venture_tags_actions_register(self);
		venture_work_actions_register(self);
	}
	return self->actions;
}

VentureDatabaseTurn *
venture_database_lock_scope(VentureDatabase *self)
{
	g_return_val_if_fail(VENTURE_IS_DATABASE(self), NULL);

	return venture_database_turn_acquire(self, NULL);
}

guint64
venture_database_get_statement_count(
	VentureDatabase	 *self
){
	g_return_val_if_fail(VENTURE_IS_DATABASE(self), 0);

	return __atomic_load_n(&self->statements, __ATOMIC_RELAXED);
}

guint64
venture_database_get_streamed_row_count(
	VentureDatabase	 *self
){
	g_return_val_if_fail(VENTURE_IS_DATABASE(self), 0);

	return __atomic_load_n(&self->streamed_rows, __ATOMIC_RELAXED);
}
