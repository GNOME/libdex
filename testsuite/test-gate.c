/* test-gate.c
 *
 * Copyright 2026 Christian Hergert <christian@sourceandstack.com>
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see <http://www.gnu.org/licenses/>.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "config.h"

#include <libdex.h>

typedef DexFuture *(*GateFunc) (DexFuture *prerequisite,
                                DexFuture *next);

static GateFunc constructors[] = {
  dex_future_then_future,
  dex_future_catch_future,
  dex_future_finally_future,
};

static DexFuture *
new_result (gboolean rejected,
            int      value)
{
  if (rejected)
    return dex_future_new_reject (G_IO_ERROR,
                                  G_IO_ERROR_NOT_FOUND,
                                  "Failure %d",
                                  value);

  return dex_future_new_for_int (value);
}

static void
assert_result (DexFuture *future,
               gboolean   rejected,
               int        expected)
{
  GError *error = NULL;
  int value = dex_await_int (dex_ref (future), &error);

  if (rejected)
    {
      char *message = g_strdup_printf ("Failure %d", expected);

      g_assert_error (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
      g_assert_cmpstr (error->message, ==, message);
      g_free (message);
      g_clear_error (&error);
    }
  else
    {
      g_assert_no_error (error);
      g_assert_cmpint (value, ==, expected);
    }
}

static void
assert_cancelled (DexFuture *future)
{
  GError *error = NULL;

  g_assert_null (dex_future_get_value (future, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  g_clear_error (&error);
}

static void
test_outcomes (void)
{
  for (guint kind = 0; kind < G_N_ELEMENTS (constructors); kind++)
    {
      for (guint first_rejected = 0; first_rejected < 2; first_rejected++)
        {
          for (guint next_rejected = 0; next_rejected < 2; next_rejected++)
            {
              gboolean selected = constructors[kind] == dex_future_finally_future ||
                                  (constructors[kind] == dex_future_catch_future) == first_rejected;

              DexFuture *gate = constructors[kind] (new_result (first_rejected, 11),
                                                    new_result (next_rejected, 22));

              assert_result (gate,
                             selected ? next_rejected : first_rejected,
                             selected ? 22 : 11);
              dex_unref (gate);
            }
        }
    }
}

static DexFuture *
return_value (gpointer data)
{
  int *calls = data;

  (*calls)++;
  return dex_future_new_for_int (22);
}

static void
test_deferred (void)
{
  for (guint kind = 0; kind < G_N_ELEMENTS (constructors); kind++)
    for (guint rejected = 0; rejected < 2; rejected++)
      {
        int first_calls = 0;
        int next_calls = 0;
        DexFuture *first = DEX_FUTURE (dex_deferred_new (NULL, return_value, &first_calls, NULL));
        DexFuture *next = DEX_FUTURE (dex_deferred_new (NULL, return_value, &next_calls, NULL));
        DexFuture *gate;
        gboolean selected = constructors[kind] != dex_future_catch_future;

        if (rejected)
          {
            first = dex_future_then_future (first, new_result (TRUE, 11));
            selected = constructors[kind] != dex_future_then_future;
          }

        gate = constructors[kind] (first, next);
        g_assert_true (dex_future_is_pending (gate));
        g_assert_null (dex_future_get_value (gate, NULL));
        g_assert_cmpint (first_calls, ==, 0);
        g_assert_cmpint (next_calls, ==, 0);

        assert_result (gate, rejected && !selected, rejected && !selected ? 11 : 22);
        g_assert_cmpint (first_calls, ==, 1);
        g_assert_cmpint (next_calls, ==, selected);
        dex_unref (gate);
      }
}

static void
test_pending (void)
{
  DexPromise *first = dex_promise_new ();
  DexPromise *next = dex_promise_new ();
  DexFuture *gate = dex_future_then_future (dex_ref (first), dex_ref (next));
  DexFuture *observer = dex_future_all (dex_ref (gate), NULL);

  g_assert_true (dex_future_is_pending (gate));
  dex_promise_resolve_int (first, 11);
  g_assert_true (dex_future_is_pending (gate));
  dex_promise_resolve_int (next, 22);
  assert_result (gate, FALSE, 22);

  dex_unref (observer);
  dex_unref (gate);
  dex_unref (first);
  dex_unref (next);
}

static void
test_discard (void)
{
  for (guint next_active = 0; next_active < 2; next_active++)
    {
      DexPromise *first = dex_promise_new_cancellable ();
      DexPromise *next = dex_promise_new_cancellable ();
      DexFuture *gate = dex_future_then_future (dex_ref (first), dex_ref (next));
      DexFuture *observer = dex_future_all (dex_ref (gate), NULL);

      if (next_active)
        dex_promise_resolve_int (first, 11);

      dex_clear (&observer);
      assert_cancelled (gate);
      g_assert_true (g_cancellable_is_cancelled (dex_promise_get_cancellable (next_active ? next : first)));
      g_assert_false (g_cancellable_is_cancelled (dex_promise_get_cancellable (next_active ? first : next)));

      dex_promise_resolve_int (next_active ? next : first, 22);
      assert_cancelled (gate);
      dex_unref (gate);
      dex_unref (first);
      dex_unref (next);
    }
}

static void
test_shared (void)
{
  DexPromise *first = dex_promise_new_cancellable ();
  DexFuture *gate = dex_future_then_future (dex_ref (first), dex_future_new_for_int (22));
  DexFuture *observer = dex_future_all (dex_ref (gate), NULL);
  DexFuture *other = dex_future_all (dex_ref (gate), NULL);
  DexFuture *shared = dex_future_all (dex_ref (first), NULL);

  dex_clear (&observer);
  g_assert_true (dex_future_is_pending (gate));
  dex_clear (&other);
  assert_cancelled (gate);
  g_assert_false (g_cancellable_is_cancelled (dex_promise_get_cancellable (first)));

  dex_promise_resolve_int (first, 11);
  g_assert_true (dex_future_is_resolved (shared));
  assert_result (DEX_FUTURE (first), FALSE, 11);
  dex_unref (shared);
  dex_unref (gate);
  dex_unref (first);
}

static void
test_cancelled_input (void)
{
  for (guint kind = 0; kind < G_N_ELEMENTS (constructors); kind++)
    {
      DexFuture *gate;
      GError *error = NULL;
      int value;

      gate = constructors[kind] (dex_future_new_reject (G_IO_ERROR,
                                                        G_IO_ERROR_CANCELLED,
                                                        "Input cancelled"),
                                 dex_future_new_for_int (22));
      value = dex_await_int (gate, &error);

      if (constructors[kind] == dex_future_then_future)
        g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
      else
        {
          g_assert_no_error (error);
          g_assert_cmpint (value, ==, 22);
        }

      g_clear_error (&error);
    }
}

static void
test_chain (void)
{
  for (guint kind = 0; kind < G_N_ELEMENTS (constructors); kind++)
    for (guint direction = 0; direction < 2; direction++)
      {
        gboolean rejected = constructors[kind] == dex_future_catch_future;

        DexFuture *chain = new_result (rejected, 0);

        for (guint i = 1; i <= 1000; i++)
          {
            DexFuture *next = new_result (rejected, i);

            if (direction == 0)
              chain = constructors[kind] (chain, next);
            else
              chain = constructors[kind] (next, chain);
          }

        assert_result (chain, rejected, direction == 0 ? 1000 : 0);
        dex_unref (chain);
      }
}

typedef struct
{
  DexThreadPool *pool;
  int            children;
  int            passes;
} PoolState;

static DexFuture *
child_work (gpointer data)
{
  PoolState *state = data;

  g_assert_null (dex_scheduler_get_thread_default ());
  g_atomic_int_inc (&state->children);

  return dex_future_new_true ();
}

static DexFuture *
next_pass (gpointer data)
{
  PoolState *state = data;

  g_assert_null (dex_scheduler_get_thread_default ());
  g_assert_cmpint (g_atomic_int_get (&state->children), ==, 3);
  g_atomic_int_inc (&state->passes);

  return dex_future_new_for_int (42);
}

static DexFuture *
parent_work (gpointer data)
{
  PoolState *state = data;
  DexFuture *children[3];
  DexFuture *gate;
  DexDeferred *next;

  g_assert_null (dex_scheduler_get_thread_default ());

  for (guint i = 0; i < G_N_ELEMENTS (children); i++)
    children[i] = dex_thread_pool_submit (state->pool, "child", child_work, state, NULL);

  next = dex_deferred_new_on_thread_pool (state->pool, "next", next_pass, state, NULL);
  gate = dex_future_then_future (dex_future_allv (children, G_N_ELEMENTS (children)),
                                 DEX_FUTURE (next));

  for (guint i = 0; i < G_N_ELEMENTS (children); i++)
    dex_unref (children[i]);

  return gate;
}

static void
test_thread_pool (void)
{
  for (guint n_threads = 1; n_threads <= 3; n_threads += 2)
    {
      PoolState state = { .pool = dex_thread_pool_new (n_threads) };
      DexFuture *work = dex_thread_pool_submit (state.pool, "parent", parent_work, &state, NULL);
      GError *error = NULL;

      assert_result (work, FALSE, 42);
      g_assert_cmpint (g_atomic_int_get (&state.passes), ==, 1);
      g_assert_true (dex_await (dex_thread_pool_close (state.pool, DEX_THREAD_POOL_SHUTDOWN_DRAIN), &error));
      g_assert_no_error (error);

      dex_unref (work);
      dex_unref (state.pool);
    }
}

int
main (int   argc,
      char *argv[])
{
  dex_init ();
  g_test_init (&argc, &argv, NULL);
  dex_test_add_func ("/Dex/Gate/outcomes", test_outcomes);
  dex_test_add_func ("/Dex/Gate/deferred", test_deferred);
  dex_test_add_func ("/Dex/Gate/pending", test_pending);
  dex_test_add_func ("/Dex/Gate/discard", test_discard);
  dex_test_add_func ("/Dex/Gate/shared", test_shared);
  dex_test_add_func ("/Dex/Gate/cancelled-input", test_cancelled_input);
  dex_test_add_func ("/Dex/Gate/chain", test_chain);
  dex_test_add_func ("/Dex/Gate/thread-pool", test_thread_pool);
  return g_test_run ();
}
