/* dex-fiber.c
 *
 * Copyright 2022 Christian Hergert <christian@sourceandstack.com>
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as
 * published by the Free Software Foundation; either version 2.1 of the
 * License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program.  If not, see <http://www.gnu.org/licenses/>.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "config.h"

#include <glib.h>
#ifdef __linux__
# include <sys/syscall.h>
# include <unistd.h>
#endif

#include "dex-compat-private.h"
#include "dex-error.h"
#include "dex-fiber-private.h"
#include "dex-object-private.h"
#include "dex-platform.h"
#include "dex-profiler.h"
#include "dex-thread-storage-private.h"

/**
 * DexFiber:
 *
 * `DexFiber` is a fiber (a stack-based coroutine) which itself is a
 * [class@Dex.Future].
 *
 * When the fiber completes execution it will either resolve or reject the
 * with the result or error.
 *
 * You may treat a `DexFiber` like any other `DexFuture` which makes it simple
 * to integrate fibers into other processing chains.
 *
 * `DexFiber` are provided their own stack separate from a thread's main stack,
 * and are automatically scheduled as necessary.
 *
 * Use [method@Dex.Future.await] and similar functions to await the result of
 * another future within the fiber and the fiber will be suspended allowing
 * another fiber to run and/or the rest of the application's main loop.
 *
 * Once a fiber is created, it is pinned to that scheduler. Use
 * [method@Dex.Scheduler.spawn] to create a fiber on a specific scheduler.
 */

typedef struct _DexFiberClass
{
  DexFutureClass parent_class;
} DexFiberClass;

DEX_DEFINE_FINAL_TYPE (DexFiber, dex_fiber, DEX_TYPE_FUTURE)

#undef DEX_TYPE_FIBER
#define DEX_TYPE_FIBER dex_fiber_type

typedef struct _DexYield
{
  DexFuture parent_instance;
} DexYield;

typedef struct _DexYieldClass
{
  DexFutureClass parent_class;
} DexYieldClass;

GType dex_yield_get_type (void);
DEX_DEFINE_FINAL_TYPE (DexYield, dex_yield, DEX_TYPE_FUTURE)

#undef DEX_TYPE_YIELD
#define DEX_TYPE_YIELD dex_yield_type

static void          dex_fiber_start         (DexFiber  *fiber);
static const GValue *dex_fiber_yield_current (DexFiber  *fiber,
                                              GError   **error);

static DexFuture *cancelled_future;
static DexFuture *yield_future;
static GValue yield_value = G_VALUE_INIT;

#ifdef HAVE_SYSPROF
static gint next_fiber_profiler_id;
#endif

#ifdef HAVE_SYSPROF
/* A run mark is written after switching out, so include the kernel thread ID
 * for Sysprof to resolve CPU migrations from scheduler marks.
 */
static void
dex_fiber_mark_state (DexFiber *fiber,
                      gint64    begin_time,
                      gint64    end_time,
                      gboolean  running)
{
  const char *label;

  if (begin_time <= 0 || end_time <= begin_time || !DEX_PROFILER_ACTIVE)
    return;

  /* Runnable transitions can happen while the future's lock is held. */
  if (!running)
    {
      if (fiber->profiler_runnable_label == NULL)
        fiber->profiler_runnable_label = g_strdup_printf ("fiber [%p#%u]",
                                                          fiber, fiber->profiler_id);

      label = fiber->profiler_runnable_label;
    }
  else
    {
      const char *name = dex_future_get_name (DEX_FUTURE (fiber));

      if (fiber->profiler_run_label == NULL || name != fiber->profiler_name)
        {
          g_free (fiber->profiler_run_label);
#ifdef __linux__
          fiber->profiler_run_label = g_strdup_printf ("tid=%ld;%s [%p#%u]", syscall (SYS_gettid),
                                                       name != NULL ? name : "fiber", fiber, fiber->profiler_id);
#else
          fiber->profiler_run_label = g_strdup_printf ("%s [%p#%u]", name != NULL ? name : "fiber",
                                                       fiber, fiber->profiler_id);
#endif
          fiber->profiler_name = name;
        }

      label = fiber->profiler_run_label;
    }

  sysprof_collector_mark (begin_time, end_time - begin_time,
                          "libdex.fibers",
                          running ? "fiber.run" : "fiber.runnable",
                          label);
}
#endif

static void
dex_yield_class_init (DexYieldClass *yield_class)
{
}

static void
dex_yield_init (DexYield *yield)
{
}

static void
dex_fiber_scheduler_set_queue (DexFiberScheduler *scheduler,
                               DexFiber          *fiber,
                               guint              queue)
{
  g_assert (scheduler != NULL);
  g_assert (fiber != NULL);
  g_assert (queue < LAST_QUEUE);

  if (fiber->queue == queue)
    return;

#ifdef HAVE_SYSPROF
  if (fiber->queue == QUEUE_RUNNABLE && fiber->runnable_begin_time > 0)
    {
      dex_fiber_mark_state (fiber, fiber->runnable_begin_time,
                            DEX_PROFILER_CURRENT_TIME, FALSE);
      fiber->runnable_begin_time = 0;
    }
#endif

  if (fiber->queue == QUEUE_RUNNABLE)
    g_queue_unlink (&scheduler->runnable, &fiber->link);
  else if (fiber->queue == QUEUE_BLOCKED)
    g_queue_unlink (&scheduler->blocked, &fiber->link);

  fiber->queue = queue;

  if (queue == QUEUE_RUNNABLE)
    {
      g_queue_push_tail_link (&scheduler->runnable, &fiber->link);
#ifdef HAVE_SYSPROF
      if (!fiber->running && DEX_PROFILER_ACTIVE)
        fiber->runnable_begin_time = DEX_PROFILER_CURRENT_TIME;
#endif
    }
  else if (queue == QUEUE_BLOCKED)
    g_queue_push_tail_link (&scheduler->blocked, &fiber->link);
}

static void
dex_fiber_cancel (DexFuture    *future,
                  const GError *error)
{
  dex_future_abandon (future);
}

static void
dex_fiber_discard (DexFuture *future)
{
  DexFiber *fiber = DEX_FIBER (future);
  GSource *source = NULL;

  g_assert (DEX_IS_FIBER (fiber));

  dex_object_lock (fiber);
  g_mutex_lock (&fiber->fiber_scheduler->mutex);

  if (!fiber->cancelled && !fiber->exited)
    {
      fiber->cancelled = TRUE;

      if (!fiber->runnable)
        {
          dex_fiber_scheduler_set_queue (fiber->fiber_scheduler, fiber, QUEUE_RUNNABLE);

          if (dex_thread_storage_get ()->fiber_scheduler != fiber->fiber_scheduler)
            source = g_source_ref ((GSource *)fiber->fiber_scheduler);
        }
    }

  g_mutex_unlock (&fiber->fiber_scheduler->mutex);
  dex_object_unlock (fiber);

  if (source != NULL)
    {
      g_main_context_wakeup (g_source_get_context (source));
      g_source_unref (source);
    }
}

static gboolean
dex_fiber_propagate (DexFuture *future,
                     DexFuture *completed)
{
  DexFiber *fiber = DEX_FIBER (future);
  GSource *source = NULL;

  g_assert (DEX_IS_FIBER (fiber));
  g_assert (DEX_IS_FUTURE (completed));

  dex_object_lock (fiber);

  /* If there is no fiber scheduler, the fiber must have been
   * cancelled before propagation could complete.
   */
  if (fiber->fiber_scheduler == NULL)
    {
      dex_object_unlock (fiber);
      return FALSE;
    }

  g_mutex_lock (&fiber->fiber_scheduler->mutex);

  g_assert (!fiber->runnable);
  g_assert (!fiber->exited);

  fiber->runnable = TRUE;

  dex_fiber_scheduler_set_queue (fiber->fiber_scheduler, fiber, QUEUE_RUNNABLE);

  if (dex_thread_storage_get ()->fiber_scheduler != fiber->fiber_scheduler)
    source = g_source_ref ((GSource *)fiber->fiber_scheduler);

  g_mutex_unlock (&fiber->fiber_scheduler->mutex);
  dex_object_unlock (fiber);

  if (source != NULL)
    {
      g_main_context_wakeup (g_source_get_context (source));
      g_source_unref (source);
    }

  return TRUE;
}

static void
dex_fiber_finalize (DexObject *object)
{
  DexFiber *fiber = DEX_FIBER (object);

  g_assert (fiber->queue == QUEUE_NONE);
  g_assert (fiber->fiber_scheduler == NULL);
  g_assert (fiber->link.data == fiber);
  g_assert (fiber->link.prev == NULL);
  g_assert (fiber->link.next == NULL);
  g_assert (fiber->stack == NULL);

  g_clear_pointer (&fiber->thunk, dex_thunk_unref);
  dex_fiber_context_clear (&fiber->context);
#ifdef HAVE_SYSPROF
  g_free (fiber->profiler_run_label);
  g_free (fiber->profiler_runnable_label);
#endif

  DEX_OBJECT_CLASS (dex_fiber_parent_class)->finalize (object);
}

static void
dex_fiber_class_init (DexFiberClass *fiber_class)
{
  DexObjectClass *object_class = DEX_OBJECT_CLASS (fiber_class);
  DexFutureClass *future_class = DEX_FUTURE_CLASS (fiber_class);

  object_class->finalize = dex_fiber_finalize;

  future_class->discard = dex_fiber_discard;
  future_class->cancel = dex_fiber_cancel;
  future_class->propagate = dex_fiber_propagate;

  if (cancelled_future == NULL)
    cancelled_future = dex_future_new_reject (DEX_ERROR,
                                              DEX_ERROR_FIBER_CANCELLED,
                                              "The fiber was cancelled");

  if (yield_future == NULL)
    {
      g_value_init (&yield_value, G_TYPE_BOOLEAN);
      g_value_set_boolean (&yield_value, TRUE);

      yield_future = DEX_FUTURE (dex_object_create_instance (dex_yield_get_type ()));
      dex_future_set_static_name (yield_future, "[dex-yield]");
    }
}

static void
dex_fiber_init (DexFiber *fiber)
{
  fiber->link.data = fiber;
  fiber->hook.func = (GHookFunc)dex_fiber_start;
  fiber->hook.data = fiber;
}

static void
dex_fiber_start (DexFiber *fiber)
{
  DexFuture *future;

#ifdef HAVE_SYSPROF
  fiber->begin_time = DEX_PROFILER_CURRENT_TIME;
#endif

  future = dex_thunk_invoke (fiber->thunk);

  g_assert (future != (DexFuture *)fiber);

  /* Await any future returned from the fiber */
  if (future != NULL)
    {
      dex_await_borrowed (future, NULL);
      dex_future_complete_from (DEX_FUTURE (fiber), future);
      dex_unref (future);
    }
  else
    {
      const char *name = dex_future_get_name (DEX_FUTURE (fiber));
      GError *error;

      if (name == NULL)
        error = g_error_new (DEX_ERROR,
                             DEX_ERROR_FIBER_EXITED,
                             "The fiber exited without a result");
      else
        error = g_error_new (DEX_ERROR,
                             DEX_ERROR_FIBER_EXITED,
                             "The fiber %s exited without a result",
                             name);

      dex_future_complete (DEX_FUTURE (fiber), NULL, g_steal_pointer (&error));
    }

  /* Mark the fiber as exited */
  fiber->exited = TRUE;

#ifdef HAVE_SYSPROF
  if (DEX_PROFILER_ACTIVE)
    {
      char *formatted_name = NULL;
      const char *name = dex_future_get_name (DEX_FUTURE (fiber));
      const char *mark_name = "fiber";
      gint64 duration = DEX_PROFILER_CURRENT_TIME - fiber->begin_time;
      gint64 wall_duration = DEX_PROFILER_CURRENT_TIME - fiber->registration_time;
      char *label;

      if (name != NULL && name[0] != 0)
        {
          formatted_name = g_strconcat ("fiber.", name, NULL);
          mark_name = formatted_name;
        }

      DEX_PROFILER_MARK_AT_TIME (fiber->begin_time, duration, mark_name, "lifetime");

#ifdef __linux__
      label = g_strdup_printf ("tid=%ld;%s [%p#%u]", syscall (SYS_gettid),
                               name != NULL ? name : "fiber", fiber, fiber->profiler_id);
#else
      label = g_strdup_printf ("%s [%p#%u]", name != NULL ? name : "fiber",
                               fiber, fiber->profiler_id);
#endif
      if (wall_duration > 0)
        sysprof_collector_mark (fiber->registration_time, wall_duration,
                                "libdex.fibers", "fiber.lifetime", label);
      g_free (label);

      g_free (formatted_name);
    }
#endif

  g_clear_pointer (&fiber->thunk, dex_thunk_unref);

  /* Now suspend, resuming the scheduler */
  dex_fiber_context_switch (&fiber->context, &fiber->fiber_scheduler->context);
}

DexFiber *
dex_fiber_new (DexFiberFunc   func,
               gpointer       func_data,
               GDestroyNotify func_data_destroy,
               gsize          stack_size)
{
  DexFiber *fiber;

  g_return_val_if_fail (func != NULL, NULL);

  fiber = (DexFiber *)dex_object_create_instance (DEX_TYPE_FIBER);
  fiber->thunk = dex_thunk_new (G_CALLBACK (func), func_data, func_data_destroy, NULL);
  fiber->stack_size = stack_size;

#ifdef HAVE_SYSPROF
  fiber->profiler_id = g_atomic_int_add (&next_fiber_profiler_id, 1) + 1;
#endif

  return fiber;
}

static void
dex_fiber_ensure_stack (DexFiber          *fiber,
                        DexFiberScheduler *fiber_scheduler)
{
  g_assert (DEX_IS_FIBER (fiber));
  g_assert (fiber_scheduler != NULL);

  if (fiber->stack == NULL)
    {
      if (!fiber_scheduler->has_initialized)
        {
          fiber_scheduler->has_initialized = TRUE;
          dex_fiber_context_init_main (&fiber_scheduler->context);
        }

      if (fiber->stack_size == 0 ||
          fiber->stack_size == fiber_scheduler->stack_pool->stack_size)
        fiber->stack = dex_stack_pool_acquire (fiber_scheduler->stack_pool);
      else
        fiber->stack = dex_stack_new (fiber->stack_size);

      dex_fiber_context_init (&fiber->context, fiber->stack, &fiber->hook);
    }
}

static gboolean
dex_fiber_scheduler_check (GSource *source)
{
  DexFiberScheduler *fiber_scheduler = (DexFiberScheduler *)source;
  gboolean ret;

  g_mutex_lock (&fiber_scheduler->mutex);

  g_assert (fiber_scheduler->runnable.length == 0 || fiber_scheduler->runnable.head != NULL);
  g_assert (fiber_scheduler->runnable.length > 0 || fiber_scheduler->runnable.head == NULL);

  ret = fiber_scheduler->runnable.head != NULL;

  g_mutex_unlock (&fiber_scheduler->mutex);

  return ret;
}

static gboolean
dex_fiber_scheduler_prepare (GSource *source,
                             int     *timeout)
{
  gboolean ret;

  *timeout = -1;

  ret = dex_fiber_scheduler_check (source);

  return ret;
}

static gboolean
dex_fiber_scheduler_iteration (DexFiberScheduler *fiber_scheduler)
{
  DexFiber *fiber = NULL;
  gboolean ret;
#ifdef HAVE_SYSPROF
  gint64 run_begin_time = 0;
  gint64 run_end_time;
#endif

  g_assert (fiber_scheduler != NULL);

  g_mutex_lock (&fiber_scheduler->mutex);
  if ((fiber = g_queue_peek_head (&fiber_scheduler->runnable)))
    {
      dex_ref (fiber);

      g_assert (fiber->fiber_scheduler == fiber_scheduler);
      g_assert (fiber->link.data == fiber);

#ifdef HAVE_SYSPROF
      run_begin_time = DEX_PROFILER_CURRENT_TIME;
      if (fiber->runnable_begin_time > 0)
        {
          dex_fiber_mark_state (fiber, fiber->runnable_begin_time,
                                run_begin_time, FALSE);
          fiber->runnable_begin_time = 0;
        }
#endif
      fiber->running = TRUE;
      fiber_scheduler->running = fiber;

      dex_fiber_ensure_stack (fiber, fiber_scheduler);
    }

  g_mutex_unlock (&fiber_scheduler->mutex);

  if (fiber == NULL)
    return FALSE;

  dex_fiber_context_switch (&fiber_scheduler->context, &fiber->context);

#ifdef HAVE_SYSPROF
  run_end_time = DEX_PROFILER_CURRENT_TIME;
  dex_fiber_mark_state (fiber, run_begin_time, run_end_time, TRUE);
#endif

  g_mutex_lock (&fiber_scheduler->mutex);
  fiber->running = FALSE;
  fiber_scheduler->running = NULL;
#ifdef HAVE_SYSPROF
  if (!fiber->exited && fiber->queue == QUEUE_RUNNABLE && DEX_PROFILER_ACTIVE)
    fiber->runnable_begin_time = run_end_time;
#endif
  if (!fiber->released && fiber->exited)
    {
      dex_fiber_scheduler_set_queue (fiber->fiber_scheduler, fiber, QUEUE_NONE);

      if (fiber->stack->size == fiber_scheduler->stack_pool->stack_size)
        dex_stack_pool_release (fiber_scheduler->stack_pool,
                                g_steal_pointer (&fiber->stack));
      else
        g_clear_pointer (&fiber->stack, dex_stack_free);

      fiber->fiber_scheduler = NULL;
      fiber->released = TRUE;

      dex_unref (fiber);
    }
  ret = fiber_scheduler->runnable.length > 0;
  g_mutex_unlock (&fiber_scheduler->mutex);

  dex_unref (fiber);

  return ret;
}

static gboolean
dex_fiber_scheduler_dispatch (GSource     *source,
                              GSourceFunc  callback,
                              gpointer     user_data)
{
  DexFiberScheduler *fiber_scheduler = (DexFiberScheduler *)source;
  DexThreadStorage *thread_storage;
  DexFiberScheduler *previous_scheduler;
  guint max_iterations;

  g_assert (fiber_scheduler != NULL);

  /* Only process up to as many fibers that are currently in
   * the queue so that we don't exhaust the main loop endlessly
   * processing completed fibers w/o yielding to other GSource.
   */
  max_iterations = MAX (1, fiber_scheduler->runnable.length);

  thread_storage = dex_thread_storage_get ();
  previous_scheduler = thread_storage->fiber_scheduler;
  thread_storage->fiber_scheduler = fiber_scheduler;
  while (max_iterations && dex_fiber_scheduler_iteration (fiber_scheduler))
    max_iterations--;
  thread_storage->fiber_scheduler = previous_scheduler;

  return G_SOURCE_CONTINUE;
}

static void
dex_fiber_scheduler_finalize (GSource *source)
{
  DexFiberScheduler *fiber_scheduler = (DexFiberScheduler *)source;

  g_clear_pointer (&fiber_scheduler->stack_pool, dex_stack_pool_free);
  g_mutex_clear (&fiber_scheduler->mutex);

  if (fiber_scheduler->has_initialized)
    {
      fiber_scheduler->has_initialized = FALSE;
      dex_fiber_context_clear_main (&fiber_scheduler->context);
    }
}

/**
 * dex_fiber_scheduler_new: (skip)
 *
 * Creates a `DexFiberScheduler`.
 *
 * `DexFiberScheduler` is a sub-scheduler to a `DexScheduler` that can swap
 * into and schedule runnable `DexFiber`.
 *
 * A `DexScheduler` should have one of these `GSource` attached to its
 * `GMainContext` so that fibers can be executed there. When a thread
 * exits, its fibers may need to be migrated. Currently that is not
 * implemented as we do not yet destroy `DexThreadPoolWorker`.
 *
 * Stability: Private
 */
DexFiberScheduler *
dex_fiber_scheduler_new (void)
{
  DexFiberScheduler *fiber_scheduler;
  static GSourceFuncs funcs = {
    .check = dex_fiber_scheduler_check,
    .prepare = dex_fiber_scheduler_prepare,
    .dispatch = dex_fiber_scheduler_dispatch,
    .finalize = dex_fiber_scheduler_finalize,
  };

  fiber_scheduler = (DexFiberScheduler *)g_source_new (&funcs, sizeof *fiber_scheduler);
  _g_source_set_static_name ((GSource *)fiber_scheduler, "[dex-fiber-scheduler]");
  g_mutex_init (&fiber_scheduler->mutex);
  fiber_scheduler->stack_pool = dex_stack_pool_new (0, 0, 0);

  return fiber_scheduler;
}

void
dex_fiber_scheduler_register (DexFiberScheduler *fiber_scheduler,
                              DexFiber          *fiber)
{
  g_assert (fiber_scheduler != NULL);
  g_assert (DEX_IS_FIBER (fiber));

  dex_ref (fiber);

  g_mutex_lock (&fiber_scheduler->mutex);

  g_assert (fiber->link.data == fiber);
  g_assert (fiber->fiber_scheduler == NULL);
  g_assert (fiber->exited == FALSE);
  g_assert (fiber->running == FALSE);
  g_assert (fiber->runnable == FALSE);
  g_assert (fiber->released == FALSE);

  fiber->fiber_scheduler = fiber_scheduler;
  fiber->runnable = TRUE;

#ifdef HAVE_SYSPROF
  fiber->registration_time = DEX_PROFILER_CURRENT_TIME;
#endif

  dex_fiber_scheduler_set_queue (fiber_scheduler, fiber, QUEUE_RUNNABLE);

  g_mutex_unlock (&fiber_scheduler->mutex);

  if (dex_thread_storage_get ()->fiber_scheduler != fiber_scheduler)
    g_main_context_wakeup (g_source_get_context ((GSource *)fiber_scheduler));
}

static DexFiber *
dex_fiber_current (void)
{
  DexFiberScheduler *fiber_scheduler = dex_thread_storage_get ()->fiber_scheduler;
  return fiber_scheduler ? fiber_scheduler->running : NULL;
}

static const GValue *
dex_fiber_yield_current (DexFiber  *fiber,
                         GError   **error)
{
  DexFiberScheduler *fiber_scheduler = fiber->fiber_scheduler;
  const GValue *ret = NULL;

  g_assert (DEX_IS_FIBER (fiber));
  g_assert (fiber_scheduler != NULL);

  g_mutex_lock (&fiber_scheduler->mutex);
  g_assert (fiber->running);
  g_assert (fiber->queue == QUEUE_RUNNABLE);

  g_queue_unlink (&fiber_scheduler->runnable, &fiber->link);
  g_queue_push_tail_link (&fiber_scheduler->runnable, &fiber->link);
  g_mutex_unlock (&fiber_scheduler->mutex);

  dex_fiber_context_switch (&fiber->context, &fiber_scheduler->context);

  dex_object_lock (fiber);
  if (fiber->cancelled)
    {
      g_clear_error (error);

      if (error != NULL)
        g_set_error_literal (error,
                             DEX_ERROR,
                             DEX_ERROR_FIBER_CANCELLED,
                             "Fiber cancelled");
    }
  else
    {
      ret = &yield_value;
    }
  dex_object_unlock (fiber);

  return ret;
}

static inline void
dex_fiber_await (DexFiber  *fiber,
                 DexFuture *future)
{
  DexFiberScheduler *fiber_scheduler = fiber->fiber_scheduler;
  gboolean cancelled;

  g_assert (DEX_IS_FIBER (fiber));

  /* Move fiber from runnable to blocked queue */
  g_mutex_lock (&fiber_scheduler->mutex);
  fiber->runnable = FALSE;
  cancelled = fiber->cancelled;
  dex_fiber_scheduler_set_queue (fiber_scheduler, fiber, QUEUE_BLOCKED);
  g_mutex_unlock (&fiber_scheduler->mutex);

  /* Now request the future notify us of completion */
  if (cancelled)
    dex_future_chain (cancelled_future, DEX_FUTURE (fiber));
  else
    dex_future_chain (future, DEX_FUTURE (fiber));

  /* Swap to the scheduler to continue processing fibers */
  dex_fiber_context_switch (&fiber->context, &fiber_scheduler->context);

  /* If we awaited (e.g. !cancelled _before_ swapping to scheduler)
   * and that future is still pending, then we got cancelled while
   * we were not actively running. Discard that future now.
   */
  if (!cancelled && dex_future_is_pending (future))
    dex_future_discard (future,  DEX_FUTURE (fiber));
}

const GValue *
dex_await_borrowed (DexFuture  *future,
                    GError    **error)
{
  DexFiber *fiber;
  const GValue *ret;

  g_return_val_if_fail (DEX_IS_FUTURE (future), NULL);

  if (future == yield_future)
    {
      if G_UNLIKELY (!(fiber = dex_fiber_current ()))
        {
          g_set_error_literal (error,
                               DEX_ERROR,
                               DEX_ERROR_NO_FIBER,
                               "Not running on a fiber, cannot yield");
          return NULL;
        }

      dex_ref (fiber);
      ret = dex_fiber_yield_current (fiber, error);
      dex_unref (fiber);

      return ret;
    }

  /* If the future is ready then return immediately without yielding
   * to the scheduler. This allows using the dex_await() functions when
   * you know the future has completed and also avoids round-tripping
   * through the scheduler when results are already available.
   */
  if (dex_future_get_status (future) != DEX_FUTURE_STATUS_PENDING)
    return dex_future_get_value (future, error);

  /* Called on a regular thread, not a fiber, error out instead of
   * trying to swap out of our non-existant fiber stack.
   */
  if G_UNLIKELY (!(fiber = dex_fiber_current ()))
    {
      g_set_error_literal (error,
                           DEX_ERROR,
                           DEX_ERROR_NO_FIBER,
                           "Not running on a fiber, cannot await");
      return NULL;
    }

  dex_ref (fiber);

  dex_fiber_await (fiber, future);

  ret = dex_future_get_value (future, error);

  /* If we were cancelled via discard then the future we awaited
   * on might not be done yet (causing an error from get_value()).
   * Additionally, we want to ensure we give the right error to the
   * fiber so they are aware they are getting torn down and awaits
   * may not continue to occur.
   */
  dex_object_lock (fiber);
  if (fiber->cancelled)
    {
      g_clear_error (error);
      ret = NULL;

      if (error != NULL)
        g_set_error_literal (error,
                             DEX_ERROR,
                             DEX_ERROR_FIBER_CANCELLED,
                             "Fiber cancelled");
    }
  dex_object_unlock (fiber);

  dex_unref (fiber);

  return ret;
}

/**
 * dex_await: (method)
 * @future: (transfer full): a [class@Dex.Future]
 * @error: a location for a [struct@GLib.Error], or %NULL
 *
 * Suspends the current [class@Dex.Fiber] and resumes when @future has completed.
 *
 * If @future is completed when this function is called, the fiber will handle
 * the result immediately.
 *
 * This function may only be called within a `DexFiber`. To do otherwise will
 * return %FALSE and @error set to %DEX_ERROR_NO_FIBER.
 *
 * It is an error to call this function in a way that would cause
 * intermediate code to become invalid when resuming the stack. For example,
 * if a foreach-style function taking a callback was to suspend from the
 * callback, undefined behavior may occur such as thread-local-storage
 * having changed.
 *
 * Returns: %TRUE if the future resolved, otherwise %FALSE
 *   and @error is set.
 */
gboolean
dex_await (DexFuture  *future,
           GError    **error)
{
  const GValue *value = dex_await_borrowed (future, error);
  dex_unref (future);
  return value != NULL;
}

/**
 * dex_fiber_yield:
 * @error: a location for a [struct@GLib.Error], or %NULL
 *
 * Cooperatively yields execution back to the current scheduler.
 *
 * This may only be called from within a [class@Dex.Fiber]. If it is called
 * from any other context, @error is set to %DEX_ERROR_NO_FIBER.
 *
 * Returns: %TRUE if execution was yielded and the fiber resumed successfully;
 *   otherwise %FALSE and @error is set.
 *
 * Since: 1.2
 */
gboolean
dex_fiber_yield (GError **error)
{
  DexFiber *fiber;
  gboolean ret;

  if G_UNLIKELY (!(fiber = dex_fiber_current ()))
    {
      g_set_error_literal (error,
                           DEX_ERROR,
                           DEX_ERROR_NO_FIBER,
                           "Not running on a fiber, cannot yield");
      return FALSE;
    }

  g_return_val_if_fail (yield_future != NULL, FALSE);

  dex_ref (yield_future);
  ret = dex_await_borrowed (yield_future, error) != NULL;
  dex_unref (yield_future);

  return ret;
}
