/* test-thunk.c
 *
 * Copyright 2026 Christian Hergert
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

#include <libdex.h>

#include "dex-block-private.h"
#include "dex-thunk-private.h"

typedef struct
{
  GThread    *expected_thread;
  DexFuture  *completion;
  DexThunk   *owner;
  DexPromise *release;
  GMutex      mutex;
  GCond       cond;
  gboolean    running;
  gboolean    proceed;
  int         called;
  int         destroyed;
} State;

static void
state_destroy (gpointer data)
{
  State *state = data;

  g_assert_true (g_thread_self () == state->expected_thread);
  if (state->completion != NULL)
    g_assert_true (dex_future_is_pending (state->completion));
  g_atomic_int_inc (&state->destroyed);
}

static DexFuture *
invoke (gpointer data)
{
  State *state = data;

  g_atomic_int_inc (&state->called);
  return dex_future_new_for_int (42);
}

static DexFuture *
invoke_callback (DexFuture *completed,
                 gpointer   data)
{
  return invoke (data);
}

static void
wait_destroyed (State *state)
{
  gint64 deadline = g_get_monotonic_time () + 5 * G_USEC_PER_SEC;

  while (g_atomic_int_get (&state->destroyed) == 0 && g_get_monotonic_time () < deadline)
    {
      while (g_main_context_pending (NULL))
        g_main_context_iteration (NULL, FALSE);
      g_usleep (100);
    }
  g_assert_cmpint (g_atomic_int_get (&state->destroyed), ==, 1);
}

static gpointer
release_thunk (gpointer data)
{
  dex_thunk_unref (data);
  return NULL;
}

static gpointer
release_object (gpointer data)
{
  dex_unref (data);
  return NULL;
}

static void
test_direct (void)
{
  State state = { .expected_thread = g_thread_self () };
  DexThunk *thunk = dex_thunk_new (G_CALLBACK (invoke), &state, state_destroy, NULL);
  DexFuture *completion = dex_thunk_dup_completion (thunk);
  DexFuture *again = dex_thunk_dup_completion (thunk);

  state.completion = completion;
  g_assert_true (completion == again);
  g_assert_cmpint (dex_await_int (dex_thunk_invoke (thunk), NULL), ==, 42);
  dex_thunk_ref (thunk);
  dex_thunk_unref (thunk);
  g_assert_cmpint (state.destroyed, ==, 0);
  dex_thunk_unref (thunk);
  g_assert_cmpint (state.destroyed, ==, 1);
  g_assert_true (dex_await_boolean (completion, NULL));
  dex_unref (again);
}

static DexFuture *
release_during_invoke (gpointer data)
{
  State *state = data;

  g_clear_pointer (&state->owner, dex_thunk_unref);
  g_assert_cmpint (state->destroyed, ==, 0);
  return dex_future_new_for_int (42);
}

static void
test_invocation_lease (void)
{
  State state = { .expected_thread = g_thread_self () };

  state.owner = dex_thunk_new (G_CALLBACK (release_during_invoke), &state, state_destroy, NULL);
  g_assert_cmpint (dex_await_int (dex_thunk_invoke (state.owner), NULL), ==, 42);
  g_assert_null (state.owner);
  g_assert_cmpint (state.destroyed, ==, 1);
}

static void
test_scheduled (void)
{
  for (guint foreign = 0; foreign < 2; foreign++)
    {
      State state = { .expected_thread = g_thread_self () };
      DexThunk *thunk = dex_thunk_new (G_CALLBACK (invoke),
                                       &state,
                                       state_destroy,
                                       dex_scheduler_get_default ());
      DexFuture *completion = dex_thunk_dup_completion (thunk);

      state.completion = completion;
      if (foreign)
        g_thread_join (g_thread_new ("thunk-release", release_thunk, thunk));
      else
        dex_thunk_unref (thunk);
      g_assert_cmpint (state.destroyed, ==, 0);
      g_assert_true (dex_future_is_pending (completion));
      wait_destroyed (&state);
      g_assert_true (dex_await_boolean (completion, NULL));
      g_assert_cmpint (state.called, ==, 0);
    }
}

static void
test_concurrent_release (void)
{
  State state = { .expected_thread = g_thread_self () };
  DexThunk *thunk = dex_thunk_new (G_CALLBACK (invoke),
                                   &state,
                                   state_destroy,
                                   dex_scheduler_get_default ());
  GThread *threads[16];

  for (guint i = 0; i < G_N_ELEMENTS (threads); i++)
    threads[i] = g_thread_new ("thunk-release", release_thunk, dex_thunk_ref (thunk));
  for (guint i = 0; i < G_N_ELEMENTS (threads); i++)
    g_thread_join (threads[i]);
  g_assert_cmpint (state.destroyed, ==, 0);
  dex_thunk_unref (thunk);
  wait_destroyed (&state);
}

static void
test_block_release (void)
{
  for (guint mode = 0; mode < 3; mode++)
    {
      State state = { .expected_thread = g_thread_self () };
      DexPromise *promise = dex_promise_new ();
      DexFuture *block = dex_block_new (dex_ref (promise),
                                        dex_scheduler_get_default (),
                                        DEX_BLOCK_KIND_THEN,
                                        invoke_callback,
                                        &state,
                                        state_destroy);

      if (mode == 1)
        dex_promise_reject (promise,
                            g_error_new_literal (G_IO_ERROR,
                                                 G_IO_ERROR_FAILED,
                                                 "skip"));
      else if (mode == 2)
        dex_promise_resolve_boolean (promise, TRUE);

      if (mode != 0)
        while (dex_future_is_pending (block))
          g_main_context_iteration (NULL, TRUE);
      g_thread_join (g_thread_new ("block-release", release_object, block));
      wait_destroyed (&state);
      g_assert_cmpint (state.called, ==, mode == 2);
      dex_unref (promise);
    }
}

int
main (int argc, char *argv[])
{
  dex_init ();
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/thunk/direct", test_direct);
  g_test_add_func ("/thunk/invocation-lease", test_invocation_lease);
  g_test_add_func ("/thunk/scheduled", test_scheduled);
  g_test_add_func ("/thunk/concurrent-release", test_concurrent_release);
  g_test_add_func ("/thunk/block-release", test_block_release);
  return g_test_run ();
}
