/*
 * venture-fiber.c - Work on the main thread that can wait without
 * holding the main loop
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * VENTURE's database, registries and signal handlers belong to the main
 * thread, and its provider clients are synchronous. A request that waits
 * on Stripe therefore has to wait on the main thread, and a nested main
 * loop lets others in only at the price of nesting: the first waiter is
 * answered after the last, however long the last one takes.
 *
 * A fiber is that work on a stack of its own, still on the main thread.
 * When it has to wait it yields, the main loop goes back to what it was
 * doing, and whoever it was waiting on wakes it from the main loop when
 * the answer is in. Waits therefore end in the order their answers come,
 * and nothing runs beside main-thread code: there is still one thread,
 * which runs one stack at a time.
 *
 * What one stack leaves in shared state -- the access policy's actor, the
 * tenant service's request scope -- is the fiber's alone. Its owner gives
 * a swap function, called on the way in and again on the way out, that
 * exchanges the live state with the fiber's own copy, so a fiber that
 * yields leaves the main loop as it found it and finds its own state as
 * it left it.
 *
 * Fibers run on the thread venture_fiber_init() named, and only there.
 * That thread is fixed once, before any other thread can ask: the Stripe
 * transport asks venture_fiber_current() from whichever thread calls it.
 *
 * Built with AddressSanitizer (gcc defines __SANITIZE_ADDRESS__ under
 * -fsanitize=address), every switch is announced to it, so it tracks the
 * stack actually in use instead of reporting the fiber's as overflow.
 */

#include "venture.h"
#include "core/venture-fiber-private.h"
#include "db/venture-database-context-private.h"

#include <errno.h>
#include <ucontext.h>
#include <sys/mman.h>
#include <unistd.h>

#if defined(__SANITIZE_ADDRESS__)
#define VENTURE_FIBER_ASAN (1)
#include <sanitizer/common_interface_defs.h>
#endif

/* The main thread's own default; VENTURE's handlers were written for it. */
#define VENTURE_FIBER_STACK_SIZE (8u * 1024u * 1024u)

/* Below the stack, never mapped readable: an overflow faults here instead
 * of writing into whatever mapping lies beneath. One page is too little:
 * a frame with a large local array steps clean over it. */
#define VENTURE_FIBER_GUARD_SIZE (64u * 1024u)

/*
 * Stacks kept for the next fiber instead of unmapped. Every request runs
 * on a fiber of its own (VENTURE #98 step 4a), and a fresh mapping costs
 * three system calls and a page fault for every stack page the request
 * touches again: about 7% of a small page's throughput, measured. A kept
 * stack keeps its guard and the pages it has touched, so at most this
 * many stacks' worth of touched pages stay resident. Not under
 * AddressSanitizer, whose stack poisoning a reused stack would carry over.
 */
#define VENTURE_FIBER_POOL_MAX (32u)

struct _VentureFiber
{
	ucontext_t		 context;
	ucontext_t		 caller;
	guchar			*mapping;	/* guard, then stack */
	gsize			 mapping_size;
	VentureFiberFunc	 func;
	VentureFiberFunc	 done_func;
	VentureFiberFunc	 swap;
	gpointer		 data;
	VentureFiber		*outer;		/* running when this one was woken */
	gint			 depth;		/* g_main_depth() it was woken at */
	guint64			 statements;	/* sent on this fiber's own turns */
	guint64			 streamed_rows;	/* built by find_each() on them */
	gboolean		 started;
	gboolean		 done;
#ifdef VENTURE_FIBER_ASAN
	void			*fake_stack;	/* the switched-away stack's */
	const void		*caller_bottom;	/* the waker's stack, for the way back */
	gsize			 caller_size;
#endif
};

static GThread			*fiber_thread;		/* atomic: read from any thread */
static VentureFiber		*fiber_current;
static VentureFiber		*fiber_starting;
static guint			 fiber_live;		/* main thread only */
static VentureFiberStackHook	 stack_hook;
static gpointer			 stack_hook_data;
static guchar			*fiber_pool[VENTURE_FIBER_POOL_MAX];	/* main thread only */
static guint			 fiber_pool_len;

/* --- Sanitizer bookkeeping ----------------------------------------------- */

/* Each switch is told to ASan before it happens (start) and confirmed by the
 * stack it lands on (finish). Without them, ASan sees a stack pointer far
 * outside the thread's stack and reports the first fiber frame it checks. */

#ifdef VENTURE_FIBER_ASAN
static void
fiber_asan_enter(VentureFiber *self, void **save)
{
	__sanitizer_start_switch_fiber(save, self->mapping + VENTURE_FIBER_GUARD_SIZE, VENTURE_FIBER_STACK_SIZE);
}

static void
fiber_asan_entered(VentureFiber *self)
{
	__sanitizer_finish_switch_fiber(self->fake_stack, &self->caller_bottom, &self->caller_size);
}

static void
fiber_asan_leave(VentureFiber *self, gboolean finished)
{
	/* A finished fiber's stack is about to be unmapped: no fake stack. */
	__sanitizer_start_switch_fiber(finished ? NULL : &self->fake_stack, self->caller_bottom, self->caller_size);
}

static void
fiber_asan_left(void *save)
{
	__sanitizer_finish_switch_fiber(save, NULL, NULL);
}
#else
#define fiber_asan_enter(self, save) ((void)(self), (void)(save))
#define fiber_asan_entered(self) ((void)(self))
#define fiber_asan_leave(self, finished) ((void)(self), (void)(finished))
#define fiber_asan_left(save) ((void)(save))
#endif

/* --- Life cycle ------------------------------------------------------------ */

static GThread *
fiber_owner(void)
{
	return (GThread *)g_atomic_pointer_get(&fiber_thread);
}

void
venture_fiber_init(void)
{
	/* The first caller wins; a second server in the same process (the
	 * tests start several) finds it already set. */
	(void)g_atomic_pointer_compare_and_exchange(&fiber_thread, NULL, g_thread_self());
}

guint
venture_fiber_count(void)
{
	return fiber_live;
}

static void
fiber_entry(void)
{
	VentureFiber *self = fiber_starting;

	fiber_starting = NULL;
	fiber_asan_entered(self);
	self->func(self->data);
	self->done = TRUE;
	fiber_asan_leave(self, TRUE);
	swapcontext(&self->context, &self->caller);
	g_assert_not_reached();
}

static void
fiber_free(VentureFiber *self)
{
	/* The switch back already restored the outer stack. Drop this
	 * fiber's database context before the stack is unmapped. */
	venture_database_fiber_disposed(self);
#ifndef VENTURE_FIBER_ASAN
	if (fiber_pool_len < VENTURE_FIBER_POOL_MAX)
		fiber_pool[fiber_pool_len++] = self->mapping;
	else
#endif
		munmap(self->mapping, self->mapping_size);
	g_free(self);
	fiber_live--;
}

VentureFiber *
venture_fiber_new(
	VentureFiberFunc	 func,
	VentureFiberFunc	 done,
	VentureFiberFunc	 swap,
	gpointer		 data
){
	VentureFiber *self;

	g_return_val_if_fail(NULL != func, NULL);
	g_return_val_if_fail(NULL != fiber_owner(), NULL);
	g_return_val_if_fail(g_thread_self() == fiber_owner(), NULL);

	self = g_new0(VentureFiber, 1);
	self->mapping_size = VENTURE_FIBER_GUARD_SIZE + VENTURE_FIBER_STACK_SIZE;
	/* A kept stack is already mapped and guarded. */
	if (fiber_pool_len > 0)
	{
		self->mapping = fiber_pool[--fiber_pool_len];
		self->func = func;
		self->done_func = done;
		self->swap = swap;
		self->data = data;
		fiber_live++;
		return self;
	}
	self->mapping = mmap(NULL, self->mapping_size, PROT_READ | PROT_WRITE,
	                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_STACK, -1, 0);
	if (MAP_FAILED == self->mapping)
	{
		/* Out of address space or over a limit: this request is refused,
		 * the server goes on. */
		g_warning("Cannot map a fiber stack: %s", g_strerror(errno));
		g_free(self);
		return NULL;
	}
	/* Stacks grow down on every architecture VENTURE builds for (x86_64,
	 * aarch64), so the guard is the mapping's lowest part. A stack that
	 * cannot be guarded is not used: an overflow would land unseen. */
	if (0 != mprotect(self->mapping, VENTURE_FIBER_GUARD_SIZE, PROT_NONE))
	{
		g_warning("Cannot guard a fiber stack: %s", g_strerror(errno));
		munmap(self->mapping, self->mapping_size);
		g_free(self);
		return NULL;
	}
	self->func = func;
	self->done_func = done;
	self->swap = swap;
	self->data = data;
	fiber_live++;
	return self;
}

/*
 * The tallies. Counted where the database counts its own (on the stack
 * that sends the statement, before it is sent), against the fiber that
 * is running: venture_fiber_current(), so not a nested main loop's work
 * on a fiber's stack, and never another thread's. A request's cost is
 * then its own, however much background work -- a timer's fiber, another
 * request -- runs while it is parked on a statement (ticket #143).
 */
void
venture_fiber_count_statement(void)
{
	VentureFiber *self = venture_fiber_current();

	if (NULL != self)
		self->statements++;
}

void
venture_fiber_count_streamed_row(void)
{
	VentureFiber *self = venture_fiber_current();

	if (NULL != self)
		self->streamed_rows++;
}

guint64
venture_fiber_get_statement_count(VentureFiber *self)
{
	g_return_val_if_fail(NULL != self, 0);

	return self->statements;
}

guint64
venture_fiber_get_streamed_row_count(VentureFiber *self)
{
	g_return_val_if_fail(NULL != self, 0);

	return self->streamed_rows;
}

/*
 * Runs @self until it yields or finishes. A finished fiber's done function
 * runs here, on the waker's stack, and the fiber is freed.
 */
void
venture_fiber_wake(VentureFiber *self)
{
	void *save = NULL;

	g_return_if_fail(NULL != self);
	g_return_if_fail(g_thread_self() == fiber_owner());
	g_return_if_fail(!self->done && self != fiber_current);

	self->outer = fiber_current;
	self->depth = g_main_depth();
	{
		VentureFiber *leaving = fiber_current;

		fiber_current = self;
		/* Even when this fiber brought no swap of its own. The
		 * database context follows the stack, not the caller's swap. */
		if (NULL != stack_hook)
			stack_hook(leaving, self, stack_hook_data);
	}
	if (NULL != self->swap)
		self->swap(self->data);
	if (!self->started)
	{
		getcontext(&self->context);
		self->context.uc_stack.ss_sp = self->mapping + VENTURE_FIBER_GUARD_SIZE;
		self->context.uc_stack.ss_size = VENTURE_FIBER_STACK_SIZE;
		self->context.uc_link = NULL;
		makecontext(&self->context, fiber_entry, 0);
		fiber_starting = self;
		self->started = TRUE;
	}
	fiber_asan_enter(self, &save);
	swapcontext(&self->caller, &self->context);
	fiber_asan_left(save);
	if (NULL != self->swap)
		self->swap(self->data);
	{
		VentureFiber *leaving = self;

		fiber_current = self->outer;
		if (NULL != stack_hook)
			stack_hook(leaving, self->outer, stack_hook_data);
	}

	if (self->done)
	{
		if (NULL != self->done_func)
			self->done_func(self->data);
		fiber_free(self);
	}
}

/*
 * The fiber running on this thread, or %NULL on a plain stack or on any
 * other thread.
 *
 * A main loop the fiber runs itself (a nested wait on its own stack) is a
 * plain stack too: what it dispatches did not start the fiber, and a yield
 * from there would leave that loop's dispatch suspended on the fiber's
 * stack while the outer loop dispatches on.
 */
VentureFiber *
venture_fiber_current(void)
{
	if (g_thread_self() != fiber_owner() || NULL == fiber_current)
		return NULL;
	return (g_main_depth() == fiber_current->depth) ? fiber_current : NULL;
}

VentureFiber *
venture_fiber_stack(void)
{
	if (g_thread_self() != fiber_owner())
		return NULL;
	return fiber_current;
}

void
venture_fiber_set_stack_hook(
	VentureFiberStackHook	 hook,
	gpointer		 data
){
	stack_hook = hook;
	stack_hook_data = data;
}

/* Gives the thread back to whoever woke the running fiber. */
void
venture_fiber_yield(void)
{
	VentureFiber *self = venture_fiber_current();

	g_return_if_fail(NULL != self);
	fiber_asan_leave(self, FALSE);
	swapcontext(&self->context, &self->caller);
	fiber_asan_entered(self);
}

/*
 * Holds: one stack at a time for whatever a key names.
 *
 * Two fibers may each be part-way through the same piece of work -- two
 * Checkouts for one customer, say -- because each yields while it waits
 * on Stripe and the other runs meanwhile. Before fibers the second could
 * not start until the first had finished. A hold puts that back for the
 * work that needs it: whoever holds a key goes on, and a fiber that asks
 * for it meanwhile yields until the holder lets go, then holds it in turn,
 * in the order they asked.
 *
 * A plain stack takes a free key as a fiber does, and while it holds one
 * nothing else runs: it blocks rather than yields. It is never made to
 * wait for a key a yielded fiber holds -- waiting would mean a nested main
 * loop, which VENTURE does not run -- and goes on unguarded, as it would
 * have without holds. So does anything off the fibers' thread.
 *
 * The stack that holds a key may take it again; each take is released.
 */
typedef struct
{
	VentureFiber		*fiber;
	VentureDatabase		*database;	/* (owned): resumed outside its transaction */
	gulong			 finished;	/* waiting for that transaction's end */
} HoldWaiter;	/* on the waiting fiber's stack, mapped until it is woken */

struct _VentureFiberHold
{
	gchar			*key;
	VentureFiber		*owner;		/* %NULL: a plain stack */
	gint			 depth;		/* a plain owner's g_main_depth() */
	guint			 count;
	GQueue			 waiters;	/* HoldWaiter, first asked first */
};

static GHashTable	*fiber_holds;

/* Whether the calling stack is the one holding @hold. */
static gboolean
hold_is_mine(const VentureFiberHold *hold)
{
	VentureFiber *self = venture_fiber_current();

	if (NULL != hold->owner)
		return hold->owner == self;
	return NULL == self && NULL == fiber_current && hold->depth == g_main_depth();
}

static gboolean hold_wake(gpointer data);

/* Resumes @waiter from the main loop, not from the caller's stack. At the
 * default priority, as requests are, so a busy loop cannot starve it. */
static void
hold_schedule(HoldWaiter *waiter)
{
	GSource *source = g_idle_source_new();

	g_source_set_priority(source, G_PRIORITY_DEFAULT);
	g_source_set_callback(source, hold_wake, waiter, NULL);
	g_source_set_static_name(source, "venture-fiber-hold");
	g_source_attach(source, g_main_context_default());
	g_source_unref(source);
}

/* The database's transaction-finished: asked again once it has ended. */
static void
hold_transaction_finished(VentureDatabase *database, gboolean committed, gpointer data)
{
	HoldWaiter *waiter = data;

	(void)committed;
	g_signal_handler_disconnect(database, waiter->finished);
	waiter->finished = 0;
	hold_schedule(waiter);
}

static gboolean
hold_wake(gpointer data)
{
	HoldWaiter *waiter = data;

	/* A nested loop inside a transaction may be dispatching this: wait
	 * for the transaction to end, which the database says. */
	if (NULL != waiter->database && venture_database_has_transaction(waiter->database))
	{
		waiter->finished = g_signal_connect(waiter->database, "transaction-finished",
			G_CALLBACK(hold_transaction_finished), waiter);
		return G_SOURCE_REMOVE;
	}
	venture_fiber_wake(waiter->fiber);
	return G_SOURCE_REMOVE;
}

/*
 * Takes @key for the calling stack. A fiber waits for it as above; once
 * handed it, it is resumed from the main loop, and only while no
 * transaction is open on @database (if given): one that is open when it
 * is due is waited out, and the waiter resumed when the database says
 * it has finished. Returns the hold to give venture_fiber_release(), or
 * %NULL where the caller cannot have it (and so goes on unguarded).
 * Never call it with a transaction open: a fiber that waits here yields,
 * and whatever runs meanwhile would write inside it.
 */
VentureFiberHold *
venture_fiber_hold(const gchar *key, VentureDatabase *database)
{
	VentureFiberHold *hold;
	VentureFiber *self;

	g_return_val_if_fail(NULL != key, NULL);
	if (NULL == fiber_owner() || g_thread_self() != fiber_owner())
		return NULL;
	if (NULL == fiber_holds)
		fiber_holds = g_hash_table_new(g_str_hash, g_str_equal);

	self = venture_fiber_current();
	hold = g_hash_table_lookup(fiber_holds, key);
	if (NULL != hold && hold_is_mine(hold))
	{
		hold->count++;
		return hold;
	}
	if (NULL != hold)
	{
		HoldWaiter waiter;

		/* A plain stack, or a fiber's nested frame: no waiting. */
		if (NULL == self)
			return NULL;
		/* venture_fiber_release() hands it over, then wakes this. The
		 * database is kept for as long as the waiter may be scheduled or
		 * connected to it: a stop that finalizes it meanwhile would
		 * otherwise leave hold_wake() reading a freed object. A waiter
		 * a stop never wakes keeps it: a reference left at exit rather
		 * than a use after free. */
		waiter.fiber = self;
		waiter.database = (NULL != database) ? g_object_ref(database) : NULL;
		waiter.finished = 0;
		g_queue_push_tail(&hold->waiters, &waiter);
		venture_fiber_yield();
		g_clear_object(&waiter.database);
		g_warn_if_fail(hold->owner == self);
		return hold;
	}

	hold = g_new0(VentureFiberHold, 1);
	hold->key = g_strdup(key);
	hold->owner = self;
	hold->depth = g_main_depth();
	hold->count = 1;
	g_queue_init(&hold->waiters);
	g_hash_table_insert(fiber_holds, hold->key, hold);
	return hold;
}

/*
 * How many fibers are waiting for @key, not counting its holder. For
 * tests: a race is set up by waiting until the second stack is queued
 * here, which is the one moment that proves it is waiting -- a count of
 * live fibers says only that it exists.
 */
guint
venture_fiber_hold_waiting(const gchar *key)
{
	VentureFiberHold *hold;

	g_return_val_if_fail(NULL != key, 0);
	if (NULL == fiber_holds)
		return 0;
	hold = g_hash_table_lookup(fiber_holds, key);
	return (NULL != hold) ? g_queue_get_length(&hold->waiters) : 0;
}

/*
 * Whether a stack other than the calling one holds @key: what a caller
 * venture_fiber_hold() answered %NULL asks to tell "there is nothing to
 * hold here" (no fibers, a transaction open) from "somebody else is part
 * way through this". A plain stack that meets a fiber's hold cannot wait
 * for it, but it can leave the work for later rather than run beside it.
 * FALSE off the fibers' thread, where no hold is ever taken.
 */
gboolean
venture_fiber_hold_busy(const gchar *key)
{
	VentureFiberHold *hold;

	g_return_val_if_fail(NULL != key, FALSE);
	if (NULL == fiber_holds || NULL == fiber_owner() || g_thread_self() != fiber_owner())
		return FALSE;
	hold = g_hash_table_lookup(fiber_holds, key);
	return NULL != hold && !hold_is_mine(hold);
}

/*
 * Whether the calling stack holds any key that starts with @prefix: for a
 * caller that takes two kinds of hold in a fixed order to check, cheaply,
 * that it is not taking the first kind while it already has the second.
 * A stack holds a handful of keys at most, so the walk costs nothing.
 */
gboolean
venture_fiber_holds_prefixed(const gchar *prefix)
{
	GHashTableIter iter;
	gpointer value;

	g_return_val_if_fail(NULL != prefix, FALSE);
	if (NULL == fiber_holds || NULL == fiber_owner() || g_thread_self() != fiber_owner())
		return FALSE;
	g_hash_table_iter_init(&iter, fiber_holds);
	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
		VentureFiberHold *hold = value;

		if (g_str_has_prefix(hold->key, prefix) && hold_is_mine(hold))
			return TRUE;
	}
	return FALSE;
}

/* Lets @hold go: to the first fiber waiting for it, if one is. */
void
venture_fiber_release(VentureFiberHold *hold)
{
	HoldWaiter *next;

	if (NULL == hold)
		return;
	g_return_if_fail(hold->count > 0);
	if (--hold->count > 0)
		return;

	next = g_queue_pop_head(&hold->waiters);
	if (NULL != next)
	{
		/* Woken from the main loop, not from here: the releaser may be
		 * deep in its own stack, and the next holder starts its turn. */
		hold->owner = next->fiber;
		hold->count = 1;
		hold_schedule(next);
		return;
	}
	g_hash_table_remove(fiber_holds, hold->key);
	g_free(hold->key);
	g_free(hold);
}

/*
 * Waits: one asynchronous call, waited for by whoever made it.
 *
 * A request handler that has to have an answer before it returns -- a
 * Test button, a push waited on -- used to run a nested main loop until
 * the call called back. That loop is the main loop's own, entered from
 * inside a dispatch: every wait under it ends only after the waits it
 * starts in turn, the read workers' gate stays shut for the whole of it
 * (venture-parallel.c lets go only from the outermost loop), and
 * libsoup's listener, still dispatching, accepts nobody new.
 *
 * A wait does it the fiber's way instead. On a fiber it yields, and the
 * callback wakes it from the main loop -- not while a transaction is
 * open, which the database says has finished, as for a hold. On a plain
 * stack (a command-line tool, a test, work a fiber's own nested main loop
 * dispatches) and on a fiber with a transaction open there is nothing to
 * yield to, so the call is made on a private context the caller iterates
 * alone. (A request under a support scope used to be such a stack; since
 * #98 step 4a it runs on its own fiber, scope and all, and yields.) It
 * blocks, as a synchronous call does, but nothing else of the main
 * loop's -- no request, no automation -- runs nested inside it, and the
 * gate's and the listener's accounting is untouched. That loop is the
 * only one VENTURE runs on behalf of a request, and it is here, once.
 *
 * Every call a wait is given must call back by itself, in bounded time:
 * its own timeout, not the waiter's, is what ends it.
 */
struct _VentureFiberWait
{
	gint			 refs;
	VentureFiber		*fiber;		/* %NULL: a plain stack */
	VentureDatabase		*database;	/* (owned) (nullable) */
	GMainContext		*context;	/* the private one, plain stacks only */
	GAsyncResult		*result;	/* (owned) once ready */
	gulong			 finished;	/* waiting for a transaction's end */
	gboolean		 ready;
	gboolean		 parked;	/* the fiber is yielded in _end() */
	gboolean		 wake_pending;
	gboolean		 popped;
};

static void
wait_unref(VentureFiberWait *wait)
{
	if (--wait->refs > 0)
		return;
	if (0 != wait->finished)
		g_signal_handler_disconnect(wait->database, wait->finished);
	g_clear_object(&wait->result);
	g_clear_object(&wait->database);
	g_clear_pointer(&wait->context, g_main_context_unref);
	g_free(wait);
}

static void wait_schedule(VentureFiberWait *wait);

static void
wait_transaction_finished(VentureDatabase *database, gboolean committed, gpointer data)
{
	VentureFiberWait *wait = data;

	(void)committed;
	g_signal_handler_disconnect(database, wait->finished);
	wait->finished = 0;
	wait_schedule(wait);
	/* The reference the handler held passes to the source just made. */
	wait_unref(wait);
}

/* The fiber, resumed from the main loop once no transaction is open. */
static gboolean
wait_wake(gpointer data)
{
	VentureFiberWait *wait = data;

	if (NULL != wait->database && venture_database_has_transaction(wait->database))
	{
		wait->refs++;
		wait->finished = g_signal_connect(wait->database, "transaction-finished",
			G_CALLBACK(wait_transaction_finished), wait);
		return G_SOURCE_REMOVE;
	}
	wait->wake_pending = FALSE;
	if (wait->parked)
		venture_fiber_wake(wait->fiber);
	return G_SOURCE_REMOVE;
}

/* At the default priority, as requests are, so a busy loop cannot starve
 * it as an idle would. The source holds a reference. */
static void
wait_schedule(VentureFiberWait *wait)
{
	GSource *source = g_idle_source_new();

	wait->refs++;
	g_source_set_priority(source, G_PRIORITY_DEFAULT);
	g_source_set_callback(source, wait_wake, wait, (GDestroyNotify)wait_unref);
	g_source_set_static_name(source, "venture-fiber-wait");
	g_source_attach(source, g_main_context_default());
	g_source_unref(source);
}

/*
 * venture_fiber_wait_begin:
 * @database: (nullable): the database whose open transaction a fiber is
 *   never resumed inside
 *
 * Starts waiting for one asynchronous call. Make the call after this and
 * before venture_fiber_wait_end(), with venture_fiber_wait_ready() as its
 * callback and the wait as its data; anything that binds to the thread's
 * default context (a #SoupSession, a #GTask, a timeout source attached to
 * g_main_context_get_thread_default()) is made after this too, so that on
 * a plain stack it binds to the private context.
 *
 * A fiber with a transaction open on @database waits as a plain stack:
 * whatever ran while it yielded would write inside the transaction.
 *
 * Returns: (transfer full): the wait, for venture_fiber_wait_end()
 */
VentureFiberWait *
venture_fiber_wait_begin(VentureDatabase *database)
{
	VentureFiberWait *wait = g_new0(VentureFiberWait, 1);

	/* One for the caller, given back by _end(); one for the callback,
	 * given back by _ready(). */
	wait->refs = 2;
	wait->fiber = venture_fiber_current();
	wait->database = (NULL != database) ? g_object_ref(database) : NULL;
	if (NULL != wait->fiber && NULL != database && venture_database_has_transaction(database))
		wait->fiber = NULL;
	if (NULL == wait->fiber)
	{
		wait->context = g_main_context_new();
		g_main_context_push_thread_default(wait->context);
	}
	return wait;
}

/*
 * venture_fiber_wait_yields:
 * @wait: a wait
 *
 * Returns: %TRUE when @wait yields its fiber, %FALSE when it blocks a
 *   plain stack on a private context
 */
gboolean
venture_fiber_wait_yields(const VentureFiberWait *wait)
{
	g_return_val_if_fail(NULL != wait, FALSE);

	return NULL != wait->fiber;
}

/*
 * venture_fiber_wait_ready:
 * @source: (nullable): the call's source object
 * @result: the call's result
 * @data: the #VentureFiberWait
 *
 * A #GAsyncReadyCallback for the call a wait was begun for. Keeps
 * @result for venture_fiber_wait_end() and wakes the fiber, if one waits.
 * Runs on the thread the wait was begun on, as every callback of a call
 * made there does.
 */
void
venture_fiber_wait_ready(GObject *source, GAsyncResult *result, gpointer data)
{
	VentureFiberWait *wait = data;

	(void)source;
	g_return_if_fail(NULL != wait);

	if (!wait->ready)
	{
		wait->result = g_object_ref(result);
		wait->ready = TRUE;
		if (wait->parked && !wait->wake_pending)
		{
			wait->wake_pending = TRUE;
			wait_schedule(wait);
		}
	}
	wait_unref(wait);
}

/* Hands back the thread-default context a plain wait pushed. */
static void
wait_pop(VentureFiberWait *wait)
{
	if (NULL != wait->context && !wait->popped)
	{
		g_main_context_pop_thread_default(wait->context);
		wait->popped = TRUE;
	}
}

/*
 * venture_fiber_wait_end:
 * @wait: (transfer full): what venture_fiber_wait_begin() returned
 *
 * Waits until the call has called back: yielding the fiber, or iterating
 * the private context on a plain stack. Then the thread-default context
 * is the caller's again.
 *
 * Returns: (transfer full): the call's result, for its finish function
 */
GAsyncResult *
venture_fiber_wait_end(VentureFiberWait *wait)
{
	GAsyncResult *result;

	g_return_val_if_fail(NULL != wait, NULL);

	if (NULL != wait->fiber)
	{
		/* Only this wait's own wake resumes the fiber while it is parked
		 * here; the loop is for a wake that finds it not yet ready. */
		wait->parked = TRUE;
		while (!wait->ready)
			venture_fiber_yield();
		wait->parked = FALSE;
	}
	else
	{
		/* A private context: it dispatches the call and its own timers,
		 * nothing of the default context's (see above). */
		while (!wait->ready)
			g_main_context_iteration(wait->context, TRUE);
		wait_pop(wait);
	}

	result = g_steal_pointer(&wait->result);
	wait_unref(wait);
	return result;
}

/*
 * venture_fiber_wait_abandon:
 * @wait: (transfer full): what venture_fiber_wait_begin() returned
 *
 * Gives up a wait whose call was never made (its arguments were refused
 * before it started). The callback's reference is dropped too, since no
 * callback is coming.
 */
void
venture_fiber_wait_abandon(VentureFiberWait *wait)
{
	g_return_if_fail(NULL != wait);
	g_return_if_fail(!wait->parked);

	wait_pop(wait);
	if (!wait->ready)
		wait_unref(wait);
	wait_unref(wait);
}

/*
 * Detached work: a fiber nobody is waiting on.
 *
 * Work the main thread does by itself -- a timer, an automation handler --
 * that has to wait on a far end must not wait in place either: there is no
 * request to answer later, so it runs as a fiber of its own, started from
 * the main loop a moment later, and its waits yield like a request's do.
 *
 * Between turns the fiber keeps its own reader state and tenant request
 * scope (it starts with none: no actor, no organization pin, no support
 * scope), exactly as a request answered later does, so nothing it enters
 * leaks to whatever runs while it is parked, and nothing of theirs leaks
 * into it.
 */
typedef struct
{
	VentureDatabase			*database;	/* (owned) */
	VentureFiberFunc		 func;
	gpointer			 data;
	GDestroyNotify			 destroy;
	VentureAccessState		*access;
	VentureTenantSupportScope	*support;	/* not a reference */
	guint				 maintenance_depth;
	VentureFiber			*fiber;		/* until it is started */
} VentureFiberSpawn;

static void
spawn_free(VentureFiberSpawn *spawn)
{
	if (NULL != spawn->destroy)
		spawn->destroy(spawn->data);
	g_clear_pointer(&spawn->access, venture_access_state_free);
	g_clear_object(&spawn->database);
	g_free(spawn);
}

/* Puts the fiber's own state in place, or takes it out again. */
static void
spawn_swap(gpointer data)
{
	VentureFiberSpawn *spawn = data;

	venture_access_policy_exchange(venture_database_get_access_policy(spawn->database), spawn->access);
	venture_tenant_service_exchange_request(venture_tenant_service_get(spawn->database),
		&spawn->support, &spawn->maintenance_depth);
}

static void
spawn_run(gpointer data)
{
	VentureFiberSpawn *spawn = data;

	spawn->func(spawn->data);
}

static void
spawn_done(gpointer data)
{
	spawn_free(data);
}

/* How long a spawned fiber waits before it looks at a held turn again. */
#define VENTURE_FIBER_SPAWN_RETRY_MS (10u)

static gboolean
spawn_start(gpointer data)
{
	VentureFiberSpawn *spawn = data;
	VentureFiber *fiber = spawn->fiber;

	/*
	 * Somebody holds the writer turn across a return to the loop: a
	 * nested main loop inside a transaction is dispatching this, or a
	 * yielded fiber has a scope open. Its first statement would meet a
	 * turn it cannot have (another stack on this thread), so it is not
	 * started yet; it looks again shortly, as the query waker does. Work
	 * on a plain stack used to skip a tick for the same reason
	 * (venture_database_has_transaction() in every timer).
	 */
	if (venture_database_turn_is_held(spawn->database))
	{
		GSource *again = g_timeout_source_new(VENTURE_FIBER_SPAWN_RETRY_MS);

		g_source_set_priority(again, G_PRIORITY_DEFAULT);
		g_source_set_callback(again, spawn_start, spawn, NULL);
		g_source_set_static_name(again, "venture-fiber-spawn");
		g_source_attach(again, g_main_context_default());
		g_source_unref(again);
		return G_SOURCE_REMOVE;
	}

	/* The fiber may finish, and free @spawn, before this returns. */
	spawn->fiber = NULL;
	venture_fiber_wake(fiber);
	return G_SOURCE_REMOVE;
}

/*
 * venture_fiber_spawn:
 * @database: the database whose reader state and tenant scope the work
 *   keeps apart from everybody else's
 * @func: the work
 * @data: for @func
 * @destroy: (nullable): frees @data once @func has returned
 *
 * Runs @func on a fiber of its own, started from the main loop at the
 * default priority after the caller returns, so that every wait in it
 * yields (venture_fiber_wait_begin()) instead of holding the main loop.
 *
 * Where no fiber can be had -- fibers were never set up in this process
 * (a command-line tool), the caller is not on the thread they run on, or
 * a stack cannot be mapped -- @func runs here and now on the caller's
 * stack, where its waits block on a private context as any plain stack's
 * do.
 *
 * Returns: %TRUE when @func was handed to a fiber, %FALSE when it already
 *   ran on the caller's stack
 */
gboolean
venture_fiber_spawn(
	VentureDatabase		*database,
	VentureFiberFunc	 func,
	gpointer		 data,
	GDestroyNotify		 destroy
){
	VentureFiberSpawn *spawn;
	GSource *source;

	g_return_val_if_fail(VENTURE_IS_DATABASE(database), FALSE);
	g_return_val_if_fail(NULL != func, FALSE);

	spawn = g_new0(VentureFiberSpawn, 1);
	spawn->database = g_object_ref(database);
	spawn->func = func;
	spawn->data = data;
	spawn->destroy = destroy;

	if (NULL != fiber_owner() && g_thread_self() == fiber_owner())
		spawn->fiber = venture_fiber_new(spawn_run, spawn_done, spawn_swap, spawn);
	if (NULL == spawn->fiber)
	{
		func(data);
		spawn_free(spawn);
		return FALSE;
	}
	spawn->access = venture_access_state_new();

	source = g_idle_source_new();
	g_source_set_priority(source, G_PRIORITY_DEFAULT);
	g_source_set_callback(source, spawn_start, spawn, NULL);
	g_source_set_static_name(source, "venture-fiber-spawn");
	g_source_attach(source, g_main_context_default());
	g_source_unref(source);
	return TRUE;
}

/*
 * Background work (VENTURE #98, conversion step 4b/4c).
 *
 * Every main-loop entry point that can reach the database runs on a fiber:
 * requests (the pipeline), timers, and the completions of asynchronous
 * calls that end in a write. Statements still block in this step; what
 * changes is that each piece of background work is a stack of its own,
 * with its own database context and reader state, so the next step can
 * make every statement yield without touching these entry points again.
 *
 * Three shapes, each a thin layer over venture_fiber_spawn():
 *
 * - A tick (VentureFiberTick): a timer's work. One fiber at a time; a tick
 *   that finds the last one still alive is skipped, never queued, so a
 *   slow run never piles up runs behind it.
 * - A serial queue (VentureFiberSerial): completions that must be applied
 *   in the order they arrived (a coding run's progress updates). One fiber
 *   drains them; work pushed while it is alive joins its queue.
 * - A ready callback (venture_fiber_ready()): an asynchronous call's
 *   callback, run on a fiber of its own.
 *
 * All three defer to a fiber only from the default main context's own
 * dispatch (venture_fiber_defer()). A callback dispatched by a plain
 * stack's private wait context runs where it is, as before: that stack is
 * blocked iterating its own context, and a fiber started from the default
 * context would never run while it waits -- the wait would never end.
 */

/*
 * Whether background work may be handed to a fiber here: on the fibers'
 * thread, not already on a fiber's stack (work there is a fiber's work
 * already), and dispatched from the default main context rather than a
 * private context somebody is blocked on.
 *
 * A process that never started the web server (a command-line tool's
 * loop, most test binaries) has not named the fibers' thread yet. The
 * thread dispatching the default main context is that thread by
 * definition, so the first such dispatch names it here; without this the
 * work ran on the dispatch's plain stack, which is what strict mode
 * reports.
 */
static gboolean
fiber_may_defer(void)
{
	GMainContext *context;
	gboolean is_default;

	if (NULL == fiber_owner() && g_main_depth() > 0
	    && g_main_context_is_owner(g_main_context_default()))
		venture_fiber_init();
	if (NULL == fiber_owner() || g_thread_self() != fiber_owner())
		return FALSE;
	if (NULL != fiber_current)
		return FALSE;
	context = g_main_context_ref_thread_default();
	is_default = (context == g_main_context_default());
	g_main_context_unref(context);
	return is_default;
}

/**
 * venture_fiber_defer:
 * @database: the database the work uses
 * @func: the work
 * @data: for @func
 * @destroy: (nullable): frees @data once @func has returned
 *
 * Runs @func on a fiber of its own (venture_fiber_spawn()) when called from
 * the default main context's dispatch on a plain stack; anywhere else --
 * already on a fiber, inside a plain stack's private wait context, on
 * another thread, or where fibers were never set up -- @func runs here and
 * now.
 *
 * Returns: %TRUE when @func was handed to a fiber, %FALSE when it already
 *   ran on the caller's stack
 */
gboolean
venture_fiber_defer(
	VentureDatabase		*database,
	VentureFiberFunc	 func,
	gpointer		 data,
	GDestroyNotify		 destroy
){
	g_return_val_if_fail(VENTURE_IS_DATABASE(database), FALSE);
	g_return_val_if_fail(NULL != func, FALSE);

	if (!fiber_may_defer())
	{
		func(data);
		if (NULL != destroy)
			destroy(data);
		return FALSE;
	}
	return venture_fiber_spawn(database, func, data, destroy);
}

/* --- Ticks ---------------------------------------------------------------- */

struct _VentureFiberTick
{
	gint			 refs;
	gchar			*name;
	VentureFiberFunc	 func;
	gboolean		 running;	/* a fiber of this tick is alive */
	guint			 started;
	guint			 skipped;
};

typedef struct
{
	VentureFiberTick	*tick;		/* (owned) */
	gpointer		 data;
	GDestroyNotify		 destroy;
} TickRun;

/**
 * venture_fiber_tick_new:
 * @name: what the timer is, for logs
 * @func: the timer's work, given the data each venture_fiber_tick_fire()
 *   passes
 *
 * Returns: (transfer full): a tick, owned by whatever owns the timer; a
 *   fiber still running keeps its own reference
 */
VentureFiberTick *
venture_fiber_tick_new(
	const gchar		*name,
	VentureFiberFunc	 func
){
	VentureFiberTick *tick;

	g_return_val_if_fail(NULL != func, NULL);

	tick = g_new0(VentureFiberTick, 1);
	tick->refs = 1;
	tick->name = g_strdup((NULL != name) ? name : "tick");
	tick->func = func;
	return tick;
}

/**
 * venture_fiber_tick_ref:
 * @tick: a tick
 *
 * Returns: (transfer full): @tick
 */
VentureFiberTick *
venture_fiber_tick_ref(VentureFiberTick *tick)
{
	g_return_val_if_fail(NULL != tick, NULL);

	tick->refs++;
	return tick;
}

/**
 * venture_fiber_tick_unref:
 * @tick: (transfer full): a tick
 */
void
venture_fiber_tick_unref(VentureFiberTick *tick)
{
	if (NULL == tick)
		return;
	if (--tick->refs > 0)
		return;
	g_free(tick->name);
	g_free(tick);
}

static void
tick_run(gpointer data)
{
	TickRun *run = data;

	run->tick->func(run->data);
}

/* After the work, on the fiber's done (or here and now, when it ran in
 * place): the next tick may start a run again. */
static void
tick_run_free(gpointer data)
{
	TickRun *run = data;

	run->tick->running = FALSE;
	if (NULL != run->destroy)
		run->destroy(run->data);
	venture_fiber_tick_unref(run->tick);
	g_free(run);
}

/**
 * venture_fiber_tick_fire:
 * @tick: the timer's tick
 * @database: the database the work uses
 * @data: (transfer full): for the tick's function, typically a reference
 *   to the timer's owner, so the owner outlives a run that outlives the
 *   timer
 * @destroy: (nullable): frees @data, always (also when the tick is skipped)
 *
 * Call from the timer's source function. Starts the work on a fiber
 * (venture_fiber_defer()) unless the last run is still alive, in which
 * case this tick is skipped.
 *
 * Returns: %TRUE when the work was started (or ran in place), %FALSE when
 *   the tick was skipped
 */
gboolean
venture_fiber_tick_fire(
	VentureFiberTick	*tick,
	VentureDatabase		*database,
	gpointer		 data,
	GDestroyNotify		 destroy
){
	TickRun *run;

	g_return_val_if_fail(NULL != tick, FALSE);
	g_return_val_if_fail(VENTURE_IS_DATABASE(database), FALSE);

	if (tick->running)
	{
		tick->skipped++;
		g_debug("%s: skipped, the last run is still going", tick->name);
		if (NULL != destroy)
			destroy(data);
		return FALSE;
	}

	run = g_new0(TickRun, 1);
	run->tick = venture_fiber_tick_ref(tick);
	run->data = data;
	run->destroy = destroy;
	tick->running = TRUE;
	tick->started++;
	venture_fiber_defer(database, tick_run, run, tick_run_free);
	return TRUE;
}

/**
 * venture_fiber_tick_is_running:
 * @tick: a tick
 *
 * Returns: %TRUE while a run of @tick is alive (started or waiting to)
 */
gboolean
venture_fiber_tick_is_running(VentureFiberTick *tick)
{
	g_return_val_if_fail(NULL != tick, FALSE);

	return tick->running;
}

/**
 * venture_fiber_tick_get_started:
 * @tick: a tick
 *
 * Returns: how many runs @tick has started
 */
guint
venture_fiber_tick_get_started(VentureFiberTick *tick)
{
	g_return_val_if_fail(NULL != tick, 0);

	return tick->started;
}

/**
 * venture_fiber_tick_get_skipped:
 * @tick: a tick
 *
 * Returns: how many ticks were skipped because a run was alive
 */
guint
venture_fiber_tick_get_skipped(VentureFiberTick *tick)
{
	g_return_val_if_fail(NULL != tick, 0);

	return tick->skipped;
}

/* --- Serial queues -------------------------------------------------------- */

struct _VentureFiberSerial
{
	gint			 refs;
	gchar			*name;
	GQueue			 items;		/* SerialItem, oldest first */
	gboolean		 running;	/* a drain is alive */
};

typedef struct
{
	VentureFiberFunc	 func;
	gpointer		 data;
	GDestroyNotify		 destroy;
} SerialItem;

static void
serial_item_free(SerialItem *item)
{
	if (NULL != item->destroy)
		item->destroy(item->data);
	g_free(item);
}

/**
 * venture_fiber_serial_new:
 * @name: what the queue is, for logs
 *
 * Returns: (transfer full): an empty queue
 */
VentureFiberSerial *
venture_fiber_serial_new(const gchar *name)
{
	VentureFiberSerial *serial = g_new0(VentureFiberSerial, 1);

	serial->refs = 1;
	serial->name = g_strdup((NULL != name) ? name : "serial");
	g_queue_init(&serial->items);
	return serial;
}

/**
 * venture_fiber_serial_ref:
 * @serial: a queue
 *
 * Returns: (transfer full): @serial
 */
VentureFiberSerial *
venture_fiber_serial_ref(VentureFiberSerial *serial)
{
	g_return_val_if_fail(NULL != serial, NULL);

	serial->refs++;
	return serial;
}

/**
 * venture_fiber_serial_unref:
 * @serial: (transfer full): a queue
 *
 * Work still queued when the last reference goes is dropped unrun: its
 * destroy functions are called.
 */
void
venture_fiber_serial_unref(VentureFiberSerial *serial)
{
	if (NULL == serial)
		return;
	if (--serial->refs > 0)
		return;
	g_queue_clear_full(&serial->items, (GDestroyNotify)serial_item_free);
	g_free(serial->name);
	g_free(serial);
}

/* The drain: everything queued, in order, including what is pushed while
 * it runs. Nothing runs between its last pop and serial_drain_free(), so
 * work pushed later finds it finished and starts a drain of its own. */
static void
serial_drain(gpointer data)
{
	VentureFiberSerial *serial = data;
	SerialItem *item;

	while (NULL != (item = g_queue_pop_head(&serial->items)))
	{
		item->func(item->data);
		serial_item_free(item);
	}
}

static void
serial_drain_free(gpointer data)
{
	VentureFiberSerial *serial = data;

	serial->running = FALSE;
	venture_fiber_serial_unref(serial);
}

/**
 * venture_fiber_serial_push:
 * @serial: a queue
 * @database: the database the work uses
 * @func: the work
 * @data: (transfer full): for @func
 * @destroy: (nullable): frees @data after @func, or when it is dropped
 *
 * Queues @func behind everything pushed before it and starts a drain
 * (venture_fiber_defer()) unless one is alive.
 */
void
venture_fiber_serial_push(
	VentureFiberSerial	*serial,
	VentureDatabase		*database,
	VentureFiberFunc	 func,
	gpointer		 data,
	GDestroyNotify		 destroy
){
	SerialItem *item;

	g_return_if_fail(NULL != serial);
	g_return_if_fail(VENTURE_IS_DATABASE(database));
	g_return_if_fail(NULL != func);

	item = g_new0(SerialItem, 1);
	item->func = func;
	item->data = data;
	item->destroy = destroy;
	g_queue_push_tail(&serial->items, item);
	if (serial->running)
		return;
	serial->running = TRUE;
	venture_fiber_defer(database, serial_drain, venture_fiber_serial_ref(serial),
	                    serial_drain_free);
}

/* --- Ready callbacks ------------------------------------------------------ */

typedef struct
{
	VentureDatabase		*database;	/* (owned) */
	GAsyncReadyCallback	 callback;
	gpointer		 data;
	GObject			*source;	/* (owned) (nullable) */
	GAsyncResult		*result;	/* (owned) */
} FiberReady;

static void
ready_free(gpointer data)
{
	FiberReady *ready = data;

	g_clear_object(&ready->database);
	g_clear_object(&ready->source);
	g_clear_object(&ready->result);
	g_free(ready);
}

static void
ready_run(gpointer data)
{
	FiberReady *ready = data;

	ready->callback(ready->source, ready->result, ready->data);
}

/**
 * venture_fiber_ready_new:
 * @database: the database @callback writes to
 * @callback: the call's real callback
 * @data: for @callback
 *
 * Returns: (transfer full): the user data to give the asynchronous call
 *   together with venture_fiber_ready() as its callback
 */
gpointer
venture_fiber_ready_new(
	VentureDatabase		*database,
	GAsyncReadyCallback	 callback,
	gpointer		 data
){
	FiberReady *ready;

	g_return_val_if_fail(VENTURE_IS_DATABASE(database), NULL);
	g_return_val_if_fail(NULL != callback, NULL);

	ready = g_new0(FiberReady, 1);
	ready->database = g_object_ref(database);
	ready->callback = callback;
	ready->data = data;
	return ready;
}

/**
 * venture_fiber_ready:
 * @source: (nullable): the call's source object
 * @result: the call's result
 * @ready: (transfer full): what venture_fiber_ready_new() returned
 *
 * A #GAsyncReadyCallback that runs the real callback on a fiber of its own
 * (venture_fiber_defer()), with @source and @result kept alive until it
 * has run.
 */
void
venture_fiber_ready(
	GObject		*source,
	GAsyncResult	*result,
	gpointer	 ready
){
	FiberReady *self = ready;

	g_return_if_fail(NULL != self);

	self->source = (NULL != source) ? g_object_ref(source) : NULL;
	self->result = g_object_ref(result);
	venture_fiber_defer(self->database, ready_run, self, ready_free);
}
