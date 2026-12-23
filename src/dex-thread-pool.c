/* dex-thread-pool.c
 *
 * Copyright 2026 Christian Hergert <christian@sourceandstack.com>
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
 * You should have received a copy of the GNU Lesser General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "config.h"

#include "dex-error.h"
#include "dex-future-private.h"
#include "dex-thunk-private.h"
#include "dex-object-private.h"
#include "dex-profiler.h"
#include "dex-promise.h"
#include "dex-thread-pool.h"
#include "dex-thread-storage-private.h"

/**
 * DexThreadPool:
 *
 * `DexThreadPool` is a thread pool for managing native OS threads similar
 * to [struct@GLib.ThreadPool].
 *
 * The threads managed by `DexThreadPool` do not contain a
 * [class@Dex.Scheduler] which means that you cannot await futures.
 *
 * Use [ctor@Dex.Block.new] to create a block on a thread-pool
 * thread when necessary so that you may specify a scheduler instead
 * of using [ctor@Dex.Future.then], [ctor@Dex.Future.catch],
 * [ctor@Dex.Future.finally] or similar.
 *
 * Threads are created up-front from [ctor@Dex.ThreadPool.new].
 *
 * Releasing the last pool reference begins a non-blocking drain. Use
 * [method@Dex.ThreadPool.close] to wait for shutdown to complete.
 *
 * `DexThreadPool` primarily exists for situations where you are
 * using blocking external libraries and want to avoid calling
 * [func@Dex.thread_spawn] without any sort of queuing or restriction
 * on the permitted concurrency.
 *
 * Before 1.3, a thread-pool worker would wait for the returned
 * [class@Dex.Future] from the worker to complete before yielding
 * the thread back to the pool. Since 1.3, the worker becomes immediately
 * available but [method@Dex.ThreadPool.close] with a request to drain
 * will continue to wait for those futures to complete.
 *
 * Since: 1.2
 */

typedef enum
{
  DEX_THREAD_POOL_STATE_RUNNING,
  DEX_THREAD_POOL_STATE_DRAINING,
  DEX_THREAD_POOL_STATE_CANCEL_QUEUED,
  DEX_THREAD_POOL_STATE_CLOSED,
} DexThreadPoolState;

typedef struct
{
  gatomicrefcount     refs;
  GAsyncQueue        *queue;
  DexPromise         *close_promise;
  GMutex              mutex;
  DexThreadPoolState  state;
  guint               n_threads;
  guint               active_workers;
  guint               pending;
} DexThreadPoolShared;

typedef struct
{
  DexFuture            parent_instance;
  DexThreadPoolShared *shared;
  DexThunk            *thunk;
  DexFuture           *result;
  DexFuture           *completed;
  GList                completion_link;
  guint                started : 1;
  guint                cancelled : 1;
} DexThreadPoolJob;

typedef struct
{
  DexFutureClass parent_class;
} DexThreadPoolJobClass;

struct _DexThreadPool
{
  DexObject            parent_instance;
  DexThreadPoolShared *shared;
};

typedef struct _DexThreadPoolClass
{
  DexObjectClass parent_class;
} DexThreadPoolClass;

static GType dex_thread_pool_job_get_type (void);

DEX_DEFINE_FINAL_TYPE (DexThreadPoolJob, dex_thread_pool_job, DEX_TYPE_FUTURE)
DEX_DEFINE_FINAL_TYPE (DexThreadPool, dex_thread_pool, DEX_TYPE_OBJECT)

#undef DEX_TYPE_THREAD_POOL
#define DEX_TYPE_THREAD_POOL dex_thread_pool_type
#define DEX_TYPE_THREAD_POOL_JOB dex_thread_pool_job_type

static const char stop_addr;

static DexThreadPoolShared *
dex_thread_pool_shared_ref (DexThreadPoolShared *shared)
{
  g_assert (shared != NULL);

  g_atomic_ref_count_inc (&shared->refs);

  return shared;
}

static void
dex_thread_pool_shared_unref (DexThreadPoolShared *shared)
{
  g_assert (shared != NULL);

  if (!g_atomic_ref_count_dec (&shared->refs))
    return;

  g_assert (shared->pending == 0);
  g_assert (shared->active_workers == 0);
  g_assert (shared->state == DEX_THREAD_POOL_STATE_CLOSED);

  dex_clear (&shared->close_promise);
  g_clear_pointer (&shared->queue, g_async_queue_unref);
  g_mutex_clear (&shared->mutex);
  g_free (shared);
}

static DexPromise *
dex_thread_pool_shared_complete_locked (DexThreadPoolShared *shared)
{
  g_assert (shared != NULL);

  if ((shared->state == DEX_THREAD_POOL_STATE_DRAINING ||
       shared->state == DEX_THREAD_POOL_STATE_CANCEL_QUEUED) &&
      shared->active_workers == 0 &&
      shared->pending == 0)
    {
      shared->state = DEX_THREAD_POOL_STATE_CLOSED;
      return dex_ref (shared->close_promise);
    }

  return NULL;
}

static void
dex_thread_pool_job_finish (DexThreadPoolJob *job,
                            DexFuture        *completed)
{
  DexThreadPoolShared *shared = g_steal_pointer (&job->shared);

  dex_future_complete_from (DEX_FUTURE (job), completed);
  dex_clear (&job->result);
  g_clear_pointer (&job->thunk, dex_thunk_unref);

  if (shared != NULL)
    {
      DexPromise *closed;

      g_mutex_lock (&shared->mutex);
      g_assert (shared->pending > 0);
      shared->pending--;
      closed = dex_thread_pool_shared_complete_locked (shared);
      g_mutex_unlock (&shared->mutex);

      if (closed != NULL)
        {
          dex_promise_resolve_boolean (closed, TRUE);
          dex_unref (closed);
        }

      dex_thread_pool_shared_unref (shared);
    }

  dex_unref (job);
}

static void
dex_thread_pool_job_complete (DexThreadPoolJob *job,
                              DexFuture        *completed)
{
  DexThreadStorage *storage = dex_thread_storage_get ();
  GQueue local_queue = G_QUEUE_INIT;
  GList *link;

  g_assert (job != NULL);
  g_assert (DEX_IS_FUTURE (completed));
  g_assert (job->completed == NULL);

  job->completed = dex_ref (completed);

  if (storage->thread_pool_queue != NULL)
    {
      g_queue_push_tail_link (storage->thread_pool_queue, &job->completion_link);
      return;
    }

  storage->thread_pool_queue = &local_queue;
  g_queue_push_tail_link (&local_queue, &job->completion_link);

  while ((link = g_queue_pop_head_link (&local_queue)))
    {
      DexThreadPoolJob *queued = link->data;
      DexFuture *result = g_steal_pointer (&queued->completed);

      dex_thread_pool_job_finish (queued, result);
      dex_unref (result);
    }

  storage->thread_pool_queue = NULL;
}

static gboolean
dex_thread_pool_job_propagate (DexFuture *future,
                               DexFuture *completed)
{
  dex_thread_pool_job_complete ((DexThreadPoolJob *)future, completed);

  return TRUE;
}

static void
dex_thread_pool_job_cancel (DexFuture    *future,
                            const GError *error)
{
  DexThreadPoolJob *job = (DexThreadPoolJob *)future;
  gboolean cancelled = FALSE;

  dex_object_lock (job);
  if (!job->started && !job->cancelled)
    {
      job->cancelled = TRUE;
      dex_ref (job);
      cancelled = TRUE;
    }
  dex_object_unlock (job);

  if (cancelled)
    {
      DexFuture *rejected = dex_future_new_for_error (g_error_copy (error));

      dex_thread_pool_job_complete (job, rejected);
      dex_unref (rejected);
    }
}

static void
dex_thread_pool_job_discard (DexFuture *future)
{
  GError *error = g_error_new_literal (G_IO_ERROR,
                                       G_IO_ERROR_CANCELLED,
                                       "Thread pool job was discarded");

  dex_thread_pool_job_cancel (future, error);
  g_error_free (error);
}

static void
dex_thread_pool_job_class_init (DexThreadPoolJobClass *klass)
{
  DexFutureClass *future_class = DEX_FUTURE_CLASS (klass);

  future_class->propagate = dex_thread_pool_job_propagate;
  future_class->cancel = dex_thread_pool_job_cancel;
  future_class->discard = dex_thread_pool_job_discard;
}

static void
dex_thread_pool_job_init (DexThreadPoolJob *job)
{
  job->completion_link.data = job;
}

static void
dex_thread_pool_job_reject (DexThreadPoolJob *job)
{
  DexFuture *rejected;

  dex_object_lock (job);
  job->started = TRUE;
  if (job->cancelled)
    {
      dex_object_unlock (job);
      dex_unref (job);
      return;
    }
  dex_object_unlock (job);

  rejected = dex_future_new_reject (DEX_ERROR,
                                    DEX_ERROR_SEMAPHORE_CLOSED,
                                    "Thread pool is closed");
  dex_thread_pool_job_complete (job, rejected);
  dex_unref (rejected);
}

static gpointer
dex_thread_pool_worker (gpointer data)
{
  DexThreadPoolShared *shared = data;
  DexPromise *closed;

  for (;;)
    {
      DexThreadPoolJob *job = g_async_queue_pop (shared->queue);

      if ((gpointer)job == &stop_addr)
        break;

      dex_object_lock (job);
      job->started = TRUE;
      if (job->cancelled)
        {
          dex_object_unlock (job);
          dex_unref (job);
          continue;
        }
      dex_object_unlock (job);

      dex_ref (job);
      DEX_PROFILER_BEGIN_MARK;
      job->result = dex_thunk_invoke (job->thunk);
      DEX_PROFILER_END_MARK ("DexThreadPoolJob.run",
                             dex_future_get_name (DEX_FUTURE (job)));
      if (job->result == NULL)
        job->result = dex_future_new_true ();
      dex_future_chain (job->result, DEX_FUTURE (job));
      dex_unref (job);
    }

  g_mutex_lock (&shared->mutex);
  g_assert (shared->active_workers > 0);
  shared->active_workers--;
  closed = dex_thread_pool_shared_complete_locked (shared);
  g_mutex_unlock (&shared->mutex);

  if (closed != NULL)
    {
      dex_promise_resolve_boolean (closed, TRUE);
      dex_unref (closed);
    }

  dex_thread_pool_shared_unref (shared);

  return NULL;
}

static DexFuture *
dex_thread_pool_shared_close (DexThreadPoolShared       *shared,
                              DexThreadPoolShutdownMode  mode)
{
  GQueue queued = G_QUEUE_INIT;
  DexFuture *closed;
  DexPromise *completed;

  g_mutex_lock (&shared->mutex);

  if (shared->state == DEX_THREAD_POOL_STATE_RUNNING)
    {
      shared->state = mode == DEX_THREAD_POOL_SHUTDOWN_CANCEL_QUEUED
                    ? DEX_THREAD_POOL_STATE_CANCEL_QUEUED
                    : DEX_THREAD_POOL_STATE_DRAINING;
      shared->close_promise = dex_promise_new ();

      if (shared->state == DEX_THREAD_POOL_STATE_CANCEL_QUEUED)
        {
          DexThreadPoolJob *job;

          g_async_queue_lock (shared->queue);
          while ((job = g_async_queue_try_pop_unlocked (shared->queue)))
            g_queue_push_tail (&queued, job);
          g_async_queue_unlock (shared->queue);
        }

      for (guint i = 0; i < shared->n_threads; i++)
        g_async_queue_push (shared->queue, (gpointer)&stop_addr);
    }

  completed = dex_thread_pool_shared_complete_locked (shared);
  closed = dex_ref (shared->close_promise);

  g_mutex_unlock (&shared->mutex);

  while (!g_queue_is_empty (&queued))
    dex_thread_pool_job_reject (g_queue_pop_head (&queued));

  if (completed != NULL)
    {
      dex_promise_resolve_boolean (completed, TRUE);
      dex_unref (completed);
    }

  return closed;
}

static void
dex_thread_pool_finalize (DexObject *object)
{
  DexThreadPool *self = (DexThreadPool *)object;

  dex_unref (dex_thread_pool_shared_close (self->shared, DEX_THREAD_POOL_SHUTDOWN_DRAIN));
  g_clear_pointer (&self->shared, dex_thread_pool_shared_unref);

  DEX_OBJECT_CLASS (dex_thread_pool_parent_class)->finalize (object);
}

static void
dex_thread_pool_class_init (DexThreadPoolClass *klass)
{
  DexObjectClass *object_class = DEX_OBJECT_CLASS (klass);

  object_class->finalize = dex_thread_pool_finalize;

  g_type_ensure (dex_thread_pool_job_get_type ());
}

static void
dex_thread_pool_init (DexThreadPool *self)
{
  self->shared = g_new0 (DexThreadPoolShared, 1);
  g_atomic_ref_count_init (&self->shared->refs);
  g_mutex_init (&self->shared->mutex);
  self->shared->queue = g_async_queue_new ();
}

/**
 * dex_thread_pool_new:
 * @n_threads: the number of threads to create
 *
 * Creates a fixed-size pool of reusable operating system threads.
 *
 * Returns: (transfer full): a new `DexThreadPool`
 *
 * Since: 1.2
 */
DexThreadPool *
dex_thread_pool_new (guint n_threads)
{
  DexThreadPool *self;
  DexThreadPoolShared *shared;
  GThread **threads;

  g_return_val_if_fail (n_threads > 0, NULL);

  self = (DexThreadPool *)dex_object_create_instance (dex_thread_pool_type);
  shared = self->shared;
  threads = g_new0 (GThread *, n_threads);

  for (guint i = 0; i < n_threads; i++)
    {
      threads[i] = g_thread_try_new ("dex-thread-pool",
                                     dex_thread_pool_worker,
                                     dex_thread_pool_shared_ref (shared),
                                     NULL);

      if (threads[i] == NULL)
        {
          dex_thread_pool_shared_unref (shared);

          dex_unref (dex_thread_pool_shared_close (shared, DEX_THREAD_POOL_SHUTDOWN_DRAIN));

          for (guint j = 0; j < shared->n_threads; j++)
            g_thread_join (g_steal_pointer (&threads[j]));

          g_free (threads);
          dex_unref (self);
          return NULL;
        }

      shared->n_threads++;
      shared->active_workers++;
    }

  for (guint i = 0; i < n_threads; i++)
    g_thread_unref (threads[i]);
  g_free (threads);

  return self;
}

/**
 * dex_thread_pool_get_n_threads:
 * @pool: a `DexThreadPool`
 *
 * Gets the fixed number of threads owned by the pool.
 *
 * Returns: the number of threads in the pool
 *
 * Since: 1.2
 */
guint
dex_thread_pool_get_n_threads (DexThreadPool *pool)
{
  g_return_val_if_fail (DEX_IS_THREAD_POOL (pool), 0);

  return pool->shared->n_threads;
}

/**
 * dex_thread_pool_submit:
 * @pool: a `DexThreadPool`
 * @thread_name: (nullable): the name to use for debugging the returned future
 * @thread_func: the function to run on a pooled thread
 * @user_data: closure data for @thread_func
 * @user_data_destroy: destroy notify for @user_data
 *
 * Queues blocking work to run on one of the pool's reusable threads.
 *
 * The returned future adopts the value or error of the future returned by
 * @thread_func. Returning %NULL resolves to %TRUE. The worker can run another
 * job as soon as @thread_func returns, without waiting for its future.
 *
 * [method@Dex.TaskGroup.cancel] and discarding the last dependent cancel jobs
 * that have not started. Once a worker claims a job, it completes with the
 * worker's value or error.
 *
 * Callback data remains alive until the returned result completes, even if the
 * submission future is dropped or discarded. It is freed on the submitting
 * thread's scheduler, or the default scheduler if there is none. Destruction
 * may happen after the submission future completes.
 *
 * The provided @thread_name is applied to the returned future using
 * `dex_future_set_static_name()` so that tracing and debugging tools can
 * identify the work item. It does not rename the underlying OS worker thread.
 *
 * Returns: (transfer full): a future that resolves when the work completes
 *
 * Since: 1.2
 */
DexFuture *
dex_thread_pool_submit (DexThreadPool  *pool,
                        const char     *thread_name,
                        DexThreadFunc   thread_func,
                        gpointer        user_data,
                        GDestroyNotify  user_data_destroy)
{
  DexThreadPoolJob *job;
  DexThreadPoolShared *shared;
  DexThreadStorage *storage;
  DexScheduler *scheduler;

  dex_return_error_if_fail (DEX_IS_THREAD_POOL (pool));
  dex_return_error_if_fail (thread_func != NULL);

  if (thread_name != NULL)
    thread_name = g_intern_string (thread_name);
  else
    thread_name = "[dex-thread-pool]";

  shared = pool->shared;
  storage = dex_thread_storage_peek ();
  scheduler = storage != NULL && storage->scheduler != NULL
            ? storage->scheduler : dex_scheduler_get_default ();

  job = (DexThreadPoolJob *)dex_object_create_instance (DEX_TYPE_THREAD_POOL_JOB);
  job->thunk = dex_thunk_new (G_CALLBACK (thread_func), user_data, user_data_destroy, scheduler);
  dex_future_set_static_name (DEX_FUTURE (job), thread_name);
  dex_ref (job);

  g_mutex_lock (&shared->mutex);
  if (shared->state != DEX_THREAD_POOL_STATE_RUNNING)
    {
      g_mutex_unlock (&shared->mutex);
      dex_thread_pool_job_reject (job);
      return DEX_FUTURE (job);
    }

  job->shared = dex_thread_pool_shared_ref (shared);
  shared->pending++;
  g_async_queue_push (shared->queue, job);
  g_mutex_unlock (&shared->mutex);

  return DEX_FUTURE (job);
}

/**
 * dex_thread_pool_close:
 * @pool: a `DexThreadPool`
 * @mode: shutdown policy for queued work
 *
 * Begins shutting down the pool and prevents new submissions.
 *
 * %DEX_THREAD_POOL_SHUTDOWN_DRAIN runs all accepted callbacks.
 * %DEX_THREAD_POOL_SHUTDOWN_CANCEL_QUEUED rejects callbacks still in the queue
 * with %DEX_ERROR_SEMAPHORE_CLOSED. Already claimed callbacks continue in
 * either mode.
 *
 * Shutdown waits for started callbacks and their returned futures to complete.
 *
 * The first close request determines the policy. Further calls return the same
 * future even after shutdown completes.
 *
 * Returns: (transfer full): a future that resolves when shutdown completes
 */
DexFuture *
dex_thread_pool_close (DexThreadPool             *pool,
                       DexThreadPoolShutdownMode  mode)
{
  dex_return_error_if_fail (DEX_IS_THREAD_POOL (pool));

  return dex_thread_pool_shared_close (pool->shared, mode);
}
