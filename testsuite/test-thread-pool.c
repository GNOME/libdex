/* test-thread-pool.c
 *
 * Copyright 2026 Christian Hergert
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published by
 * the Free Software Foundation; either version 2.1 of the License, or (at your
 * option) any later version.
 *
 * This library is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE. See the GNU Lesser General Public License
 * for more details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "config.h"

#include <libdex.h>

#include "dex-waiter-private.h"

typedef struct
{
  DexThreadPool *pool;
  DexFuture     *result;
  DexPromise    *destroyed_signal;
  GAsyncQueue   *entered;
  GAsyncQueue   *release;
  GThread       *owner;
  int            called;
  int            destroyed;
} JobState;

static gboolean
in_subprocess (void)
{
  if (g_test_subprocess ())
    return TRUE;

  g_test_trap_subprocess (NULL, 10 * G_TIME_SPAN_SECOND, 0);
  g_test_trap_assert_passed ();

  return FALSE;
}

static void
wait_future (DexFuture *future)
{
  DexWaiter *waiter = dex_waiter_new (future);

  dex_waiter_wait (waiter);
  dex_unref (waiter);
}

static void
assert_closed (DexFuture *future)
{
  GError *error = NULL;

  wait_future (future);
  g_assert_null (dex_future_get_value (future, &error));
  g_assert_error (error, DEX_ERROR, DEX_ERROR_SEMAPHORE_CLOSED);
  g_clear_error (&error);
}

static void
close_pool (DexThreadPool *pool)
{
  DexFuture *closed = dex_thread_pool_close (pool, DEX_THREAD_POOL_SHUTDOWN_DRAIN);

  wait_future (closed);
  g_assert_true (dex_await_boolean (closed, NULL));
}

static void
destroy_job (gpointer data)
{
  JobState *state = data;

  g_assert_true (g_thread_self () == state->owner);
  g_assert_cmpint (state->destroyed, ==, 0);
  state->destroyed++;
  if (state->destroyed_signal != NULL)
    dex_promise_resolve_boolean (state->destroyed_signal, TRUE);
}

static void
wait_destroyed (JobState *state)
{
  while (state->destroyed == 0)
    g_main_context_iteration (NULL, TRUE);

  g_assert_cmpint (state->destroyed, ==, 1);
}

static DexFuture *
run_job (gpointer data)
{
  JobState *state = data;

  g_assert_null (dex_scheduler_get_thread_default ());
  g_atomic_int_inc (&state->called);
  if (state->entered != NULL)
    g_async_queue_push (state->entered, state);
  if (state->release != NULL)
    g_async_queue_pop (state->release);

  return state->result != NULL ? dex_ref (state->result) : NULL;
}

typedef struct
{
  DexThreadPool *pool;
  DexPromise    *promise;
  GAsyncQueue   *ready;
  guint          remaining;
} DeepChain;

static DexFuture *
submit_descendant (gpointer data)
{
  DeepChain *chain = data;

  if (--chain->remaining > 0)
    return dex_thread_pool_submit (chain->pool, NULL, submit_descendant, chain, NULL);

  g_async_queue_push (chain->ready, chain);

  return dex_ref (chain->promise);
}

static DexFuture *
complete_deep_chain (gpointer data)
{
  DeepChain *chain = data;

  dex_promise_resolve_int (chain->promise, 42);

  return dex_future_new_true ();
}

static void
test_nested (void)
{
  DeepChain chain = { 0 };
  DexFuture *root;
  DexFuture *completion;
  DexFuture *closed;

  if (!in_subprocess ())
    return;

  chain.pool = dex_thread_pool_new (1);
  chain.promise = dex_promise_new ();
  chain.ready = g_async_queue_new ();
  chain.remaining = 15000;
  root = dex_thread_pool_submit (chain.pool, NULL, submit_descendant, &chain, NULL);
  g_async_queue_pop (chain.ready);
  closed = dex_thread_pool_close (chain.pool, DEX_THREAD_POOL_SHUTDOWN_DRAIN);
  g_assert_true (dex_future_is_pending (root));
  g_assert_true (dex_future_is_pending (closed));

  /* We just need a fiber with a short stack we can try to overflow with
   * deep recursion to ensure the threadpool propagation doesn't exhuast
   * stack on its own. Use threadpool since we dont have to drive it.
   */
  completion = dex_scheduler_spawn (dex_thread_pool_scheduler_get_default (),
                                    0,
                                    complete_deep_chain,
                                    &chain,
                                    NULL);
  wait_future (completion);
  g_assert_true (dex_await_boolean (completion, NULL));

  wait_future (root);
  g_assert_cmpint (dex_await_int (root, NULL), ==, 42);
  wait_future (closed);
  g_assert_true (dex_await_boolean (closed, NULL));

  dex_unref (chain.promise);
  dex_unref (chain.pool);
  g_async_queue_unref (chain.ready);
}

static void
test_results (void)
{
  DexThreadPool *pool;

  if (!in_subprocess ())
    return;

  pool = dex_thread_pool_new (1);
  g_assert_cmpuint (dex_thread_pool_get_n_threads (pool), ==, 1);

  for (guint outcome = 0; outcome < 3; outcome++)
    {
      JobState state = { .owner = g_thread_self () };
      DexFuture *future;
      GError *error = NULL;

      if (outcome == 0)
        state.result = dex_future_new_for_int (42);
      else if (outcome == 1)
        state.result = dex_future_new_reject (G_IO_ERROR,
                                              G_IO_ERROR_FAILED,
                                              "job failed");

      future = dex_thread_pool_submit (pool, "named-job", run_job, &state, destroy_job);
      g_assert_cmpstr (dex_future_get_name (future), ==, "named-job");
      wait_future (future);

      if (outcome == 0)
        g_assert_cmpint (dex_await_int (dex_ref (future), &error), ==, 42);
      else if (outcome == 1)
        {
          g_assert_null (dex_future_get_value (future, &error));
          g_assert_error (error, G_IO_ERROR, G_IO_ERROR_FAILED);
          g_clear_error (&error);
        }
      else
        g_assert_true (dex_await_boolean (dex_ref (future), &error));
      g_assert_no_error (error);

      wait_destroyed (&state);
      g_assert_cmpint (state.called, ==, 1);
      dex_unref (future);
      dex_clear (&state.result);
    }

  close_pool (pool);
  dex_unref (pool);
}

static void
test_dropped (void)
{
  if (!in_subprocess ())
    return;

  for (guint discard = 0; discard < 2; discard++)
    {
      DexThreadPool *pool = dex_thread_pool_new (1);
      DexPromise *promise = dex_promise_new ();
      JobState state = {
        .owner = g_thread_self (),
        .result = DEX_FUTURE (promise),
        .entered = g_async_queue_new (),
        .release = g_async_queue_new (),
      };
      DexFuture *future = dex_thread_pool_submit (pool, NULL, run_job, &state, destroy_job);
      JobState next = { 0 };
      DexFuture *following;
      DexFuture *closed;
      DexWeakRef weak;

      g_async_queue_pop (state.entered);
      dex_weak_ref_init (&weak, future);
      if (discard)
        dex_unref (dex_future_all (dex_ref (future), NULL));
      dex_unref (future);
      while (g_main_context_iteration (NULL, FALSE));
      g_assert_cmpint (state.destroyed, ==, 0);
      g_async_queue_push (state.release, &state);
      following = dex_thread_pool_submit (pool, NULL, run_job, &next, NULL);
      wait_future (following);
      dex_unref (following);
      while (g_main_context_iteration (NULL, FALSE));
      g_assert_cmpint (state.destroyed, ==, 0);

      closed = dex_thread_pool_close (pool, DEX_THREAD_POOL_SHUTDOWN_DRAIN);
      g_assert_true (dex_future_is_pending (closed));
      dex_promise_resolve_int (promise, 42);
      wait_future (closed);
      wait_destroyed (&state);
      g_assert_null (dex_weak_ref_get (&weak));
      dex_weak_ref_clear (&weak);
      dex_unref (closed);
      dex_unref (pool);
      dex_unref (promise);
      g_async_queue_unref (state.entered);
      g_async_queue_unref (state.release);
    }
}

static void
test_discard_queued (void)
{
  DexThreadPool *pool;
  DexFuture *pending;
  GError *error = NULL;
  JobState running = { 0 };
  JobState queued = { .owner = g_thread_self () };
  DexFuture *first;
  DexFuture *last;

  if (!in_subprocess ())
    return;

  pool = dex_thread_pool_new (1);
  running.entered = g_async_queue_new ();
  running.release = g_async_queue_new ();
  dex_unref (dex_thread_pool_submit (pool, NULL, run_job, &running, NULL));
  g_async_queue_pop (running.entered);

  pending = dex_thread_pool_submit (pool, NULL, run_job, &queued, destroy_job);
  first = dex_future_all (dex_ref (pending), NULL);
  last = dex_future_all (dex_ref (pending), NULL);

  dex_unref (first);
  g_assert_true (dex_future_is_pending (pending));
  dex_unref (last);
  g_assert_null (dex_future_get_value (pending, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  wait_destroyed (&queued);

  g_async_queue_push (running.release, &running);
  close_pool (pool);
  g_assert_cmpint (queued.called, ==, 0);
  g_clear_error (&error);
  dex_unref (pending);
  dex_unref (pool);
  g_async_queue_unref (running.entered);
  g_async_queue_unref (running.release);
}

static void
test_task_group_cancel (void)
{
  DexThreadPool *pool;
  DexTaskGroup *group;
  DexPromise *promise;
  JobState running = { .owner = g_thread_self () };
  JobState queued = { .owner = g_thread_self () };
  DexFuture *active;
  DexFuture *pending;
  GError *error = NULL;

  if (!in_subprocess ())
    return;

  pool = dex_thread_pool_new (1);
  group = dex_task_group_new (DEX_TASK_GROUP_FLAGS_NONE);
  promise = dex_promise_new ();
  running.result = DEX_FUTURE (promise);
  running.entered = g_async_queue_new ();
  running.release = g_async_queue_new ();
  active = dex_thread_pool_submit (pool, NULL, run_job, &running, destroy_job);
  g_async_queue_pop (running.entered);
  pending = dex_thread_pool_submit (pool, NULL, run_job, &queued, destroy_job);
  g_assert_true (dex_task_group_add (group, dex_ref (active)));
  g_assert_true (dex_task_group_add (group, dex_ref (pending)));

  dex_task_group_cancel (group);
  g_assert_true (dex_future_is_pending (DEX_FUTURE (group)));
  g_assert_true (dex_future_is_pending (active));
  g_assert_null (dex_future_get_value (pending, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  g_clear_error (&error);
  wait_destroyed (&queued);
  g_assert_cmpint (queued.called, ==, 0);
  g_assert_cmpint (running.destroyed, ==, 0);

  g_async_queue_push (running.release, &running);
  dex_promise_resolve_int (promise, 42);
  close_pool (pool);
  g_assert_cmpint (dex_await_int (active, NULL), ==, 42);
  g_assert_true (dex_future_is_rejected (DEX_FUTURE (group)));
  wait_destroyed (&running);
  g_assert_cmpint (running.called, ==, 1);
  g_assert_cmpint (queued.called, ==, 0);

  dex_unref (pending);
  dex_unref (promise);
  dex_unref (group);
  dex_unref (pool);
  g_async_queue_unref (running.entered);
  g_async_queue_unref (running.release);
}

static DexFuture *
captured_scheduler_fiber (gpointer data)
{
  DexThreadPool *pool = dex_thread_pool_new (1);
  DexPromise *promise = dex_promise_new ();
  JobState state = {
    .owner = g_thread_self (),
    .result = DEX_FUTURE (promise),
    .destroyed_signal = dex_promise_new (),
  };
  JobState next = { 0 };
  DexFuture *future;
  DexFuture *closed;

  g_assert_true (g_thread_self () != data);
  future = dex_thread_pool_submit (pool, NULL, run_job, &state, destroy_job);
  dex_unref (future);
  future = dex_thread_pool_submit (pool, NULL, run_job, &next, NULL);
  g_assert_true (dex_await_boolean (future, NULL));
  g_assert_cmpint (state.destroyed, ==, 0);
  closed = dex_thread_pool_close (pool, DEX_THREAD_POOL_SHUTDOWN_DRAIN);
  dex_promise_resolve_boolean (promise, TRUE);
  g_assert_true (dex_await_boolean (closed, NULL));
  g_assert_true (dex_await_boolean (DEX_FUTURE (state.destroyed_signal), NULL));
  g_assert_cmpint (state.destroyed, ==, 1);
  dex_unref (promise);
  dex_unref (pool);

  return dex_future_new_true ();
}

static void
test_captured_scheduler (void)
{
  DexFuture *fiber;

  if (!in_subprocess ())
    return;

  fiber = dex_scheduler_spawn (dex_thread_pool_scheduler_get_default (),
                               0,
                               captured_scheduler_fiber,
                               g_thread_self (),
                               NULL);
  wait_future (fiber);
  g_assert_true (dex_await_boolean (fiber, NULL));
}

typedef struct
{
  DexThreadPool             *pool;
  GAsyncQueue               *ready;
  GAsyncQueue               *start;
  DexThreadPoolShutdownMode  mode;
} CloseState;

static gpointer
concurrent_close (gpointer data)
{
  CloseState *state = data;

  g_async_queue_push (state->ready, state);
  g_async_queue_pop (state->start);

  return dex_thread_pool_close (state->pool, state->mode);
}

static void
test_shutdown (void)
{
  if (!in_subprocess ())
    return;

  for (guint cancel = 0; cancel < 2; cancel++)
    {
      DexThreadPool *pool = dex_thread_pool_new (1);
      DexPromise *promise = dex_promise_new ();
      JobState running = {
        .owner = g_thread_self (),
        .result = DEX_FUTURE (promise),
        .entered = g_async_queue_new (),
        .release = g_async_queue_new (),
      };
      JobState queued = { .owner = g_thread_self () };
      JobState rejected = { .owner = g_thread_self () };
      DexThreadPoolShutdownMode other_mode = cancel
                                           ? DEX_THREAD_POOL_SHUTDOWN_DRAIN
                                           : DEX_THREAD_POOL_SHUTDOWN_CANCEL_QUEUED;
      DexFuture *active;
      DexFuture *pending;
      DexFuture *closed;
      DexFuture *again;
      DexFuture *late;

      active = dex_thread_pool_submit (pool, NULL, run_job, &running, destroy_job);
      g_async_queue_pop (running.entered);
      pending = dex_thread_pool_submit (pool, NULL, run_job, &queued, destroy_job);
      closed = dex_thread_pool_close (pool,
                                      cancel
                                        ? DEX_THREAD_POOL_SHUTDOWN_CANCEL_QUEUED
                                        : DEX_THREAD_POOL_SHUTDOWN_DRAIN);

      again = dex_thread_pool_close (pool, other_mode);
      g_assert_true (again == closed);
      dex_unref (again);

      late = dex_thread_pool_submit (pool, NULL, run_job, &rejected, destroy_job);
      assert_closed (late);
      wait_destroyed (&rejected);
      g_assert_cmpint (rejected.called, ==, 0);
      g_assert_true (dex_future_is_pending (closed));

      if (cancel)
        assert_closed (pending);
      else
        g_assert_true (dex_future_is_pending (pending));

      g_async_queue_push (running.release, &running);
      wait_future (pending);
      wait_destroyed (&queued);
      g_assert_cmpint (queued.called, ==, !cancel);
      g_assert_true (dex_future_is_pending (active));
      g_assert_true (dex_future_is_pending (closed));
      g_assert_cmpint (running.destroyed, ==, 0);

      dex_promise_reject (promise,
                          g_error_new_literal (G_IO_ERROR,
                                               G_IO_ERROR_FAILED,
                                               "failed"));
      wait_future (closed);
      g_assert_true (dex_future_is_resolved (closed));
      g_assert_true (dex_future_is_rejected (active));
      again = dex_thread_pool_close (pool, other_mode);
      g_assert_true (again == closed);
      wait_destroyed (&running);

      dex_unref (again);
      dex_unref (closed);
      dex_unref (late);
      dex_unref (pending);
      dex_unref (active);
      dex_unref (promise);
      dex_unref (pool);
      g_async_queue_unref (running.entered);
      g_async_queue_unref (running.release);
    }
}

static void
test_concurrent_close (void)
{
  CloseState state = { 0 };
  JobState job = { 0 };
  DexPromise *promise;
  DexFuture *future;
  DexFuture *closed = NULL;
  GThread *threads[8];

  if (!in_subprocess ())
    return;

  promise = dex_promise_new ();
  job.result = DEX_FUTURE (promise);
  state.pool = dex_thread_pool_new (2);
  state.ready = g_async_queue_new ();
  state.start = g_async_queue_new ();
  state.mode = DEX_THREAD_POOL_SHUTDOWN_DRAIN;
  future = dex_thread_pool_submit (state.pool, NULL, run_job, &job, NULL);

  for (guint i = 0; i < G_N_ELEMENTS (threads); i++)
    threads[i] = g_thread_new ("close", concurrent_close, &state);

  for (guint i = 0; i < G_N_ELEMENTS (threads); i++)
    g_async_queue_pop (state.ready);

  for (guint i = 0; i < G_N_ELEMENTS (threads); i++)
    g_async_queue_push (state.start, &state);

  for (guint i = 0; i < G_N_ELEMENTS (threads); i++)
    {
      DexFuture *result = g_thread_join (threads[i]);

      if (closed == NULL)
        {
          closed = result;
        }
      else
        {
          g_assert_true (result == closed);
          dex_unref (result);
        }
    }

  g_assert_true (dex_future_is_pending (closed));
  dex_promise_resolve_boolean (promise, TRUE);
  wait_future (closed);
  g_assert_true (dex_future_is_resolved (future));
  dex_unref (future);
  dex_unref (closed);
  dex_unref (promise);
  dex_unref (state.pool);
  g_async_queue_unref (state.ready);
  g_async_queue_unref (state.start);
}

static DexFuture *
release_pool (gpointer data)
{
  JobState *state = data;

  g_async_queue_pop (state->release);
  dex_clear (&state->pool);
  g_async_queue_push (state->entered, state);

  return dex_ref (state->result);
}

static void
test_finalize_worker (void)
{
  JobState state = { .owner = g_thread_self () };
  JobState queued = { .owner = g_thread_self () };
  DexPromise *promise;
  DexFuture *active;
  DexFuture *pending;
  DexWeakRef weak;

  if (!in_subprocess ())
    return;

  promise = dex_promise_new ();
  state.pool = dex_thread_pool_new (1);
  state.result = DEX_FUTURE (promise);
  state.entered = g_async_queue_new ();
  state.release = g_async_queue_new ();
  dex_weak_ref_init (&weak, state.pool);
  active = dex_thread_pool_submit (state.pool, NULL, release_pool, &state, destroy_job);
  pending = dex_thread_pool_submit (state.pool, NULL, run_job, &queued, destroy_job);
  g_async_queue_push (state.release, &state);
  g_async_queue_pop (state.entered);
  g_assert_null (dex_weak_ref_get (&weak));
  wait_future (pending);
  g_assert_true (dex_future_is_resolved (pending));
  g_assert_true (dex_future_is_pending (active));
  dex_promise_resolve_boolean (promise, TRUE);
  wait_future (active);
  wait_destroyed (&state);
  wait_destroyed (&queued);
  dex_weak_ref_clear (&weak);
  dex_unref (promise);
  dex_unref (pending);
  dex_unref (active);
  g_async_queue_unref (state.entered);
  g_async_queue_unref (state.release);
}

static DexFuture *
release_pool_cb (DexFuture *completed,
                 gpointer   data)
{
  JobState *state = data;

  dex_clear (&state->pool);

  return NULL;
}

static void
test_finalize_completion (void)
{
  JobState state = { .owner = g_thread_self () };
  JobState pending = { .owner = g_thread_self () };
  DexPromise *promise;
  DexFuture *active;
  DexFuture *completion;
  DexFuture *other;
  DexWeakRef weak;

  if (!in_subprocess ())
    return;

  promise = dex_promise_new ();
  state.pool = dex_thread_pool_new (1);
  pending.result = DEX_FUTURE (promise);
  dex_weak_ref_init (&weak, state.pool);
  other = dex_thread_pool_submit (state.pool, NULL, run_job, &pending, destroy_job);
  active = dex_thread_pool_submit (state.pool, NULL, run_job, &state, destroy_job);
  completion = dex_future_then (active, release_pool_cb, &state, NULL);
  while (dex_future_is_pending (completion))
    g_main_context_iteration (NULL, TRUE);
  g_assert_null (dex_weak_ref_get (&weak));
  g_assert_true (dex_future_is_pending (other));
  dex_promise_resolve_boolean (promise, TRUE);
  wait_future (other);
  wait_destroyed (&pending);
  wait_destroyed (&state);
  dex_weak_ref_clear (&weak);
  dex_unref (completion);
  dex_unref (other);
  dex_unref (promise);
}

int
main (int   argc,
      char *argv[])
{
  dex_init ();
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/Dex/ThreadPool/nested", test_nested);
  g_test_add_func ("/Dex/ThreadPool/results", test_results);
  g_test_add_func ("/Dex/ThreadPool/dropped", test_dropped);
  g_test_add_func ("/Dex/ThreadPool/discard-queued", test_discard_queued);
  g_test_add_func ("/Dex/ThreadPool/task-group-cancel", test_task_group_cancel);
  g_test_add_func ("/Dex/ThreadPool/captured-scheduler", test_captured_scheduler);
  g_test_add_func ("/Dex/ThreadPool/shutdown", test_shutdown);
  g_test_add_func ("/Dex/ThreadPool/concurrent-close", test_concurrent_close);
  g_test_add_func ("/Dex/ThreadPool/finalize-worker", test_finalize_worker);
  g_test_add_func ("/Dex/ThreadPool/finalize-completion", test_finalize_completion);
  return g_test_run ();
}
