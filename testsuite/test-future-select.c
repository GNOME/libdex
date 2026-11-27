/* test-future-select.c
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

static void
test_select_order (void)
{
  const guint orders[][3] = {
    { 0, 1, 2 },
    { 0, 2, 1 },
    { 1, 0, 2 },
    { 1, 2, 0 },
    { 2, 0, 1 },
    { 2, 1, 0 },
  };

  for (guint i = 0; i < G_N_ELEMENTS (orders); i++)
    {
      for (guint position = 0; position < 3; position++)
        {
          DexPromise *inputs[] = { dex_promise_new (), dex_promise_new (), dex_promise_new () };
          DexFuture *selected;
          GError *error = NULL;

          selected = dex_future_select (dex_future_all (dex_ref (inputs[0]),
                                                        dex_ref (inputs[1]),
                                                        dex_ref (inputs[2]),
                                                        NULL),
                                        position);

          for (guint j = 0; j < 3; j++)
            {
              guint index = orders[i][j];

              g_assert_true (dex_future_is_pending (selected));
              dex_promise_resolve_int (inputs[index], 100 + index);
            }

          g_assert_true (dex_future_is_resolved (selected));
          g_assert_cmpint (dex_await_int (dex_ref (selected), &error), ==, 100 + position);
          g_assert_no_error (error);

          dex_unref (selected);
          for (guint j = 0; j < 3; j++)
            dex_unref (inputs[j]);
        }
    }
}

static void
test_select_preresolved (void)
{
  DexFuture *selected;
  GError *error = NULL;
  const GValue *value;

  selected = dex_future_select (dex_future_all (dex_future_new_for_int (1),
                                                dex_future_new_for_string ("selected"),
                                                dex_future_new_true (),
                                                NULL),
                                1);

  value = dex_future_get_value (selected, &error);
  g_assert_no_error (error);
  g_assert_nonnull (value);
  g_assert_cmpstr (g_value_get_string (value), ==, "selected");
  dex_unref (selected);
}

static void
test_select_set_rejected (void)
{
  DexFuture *selected;
  GError *error = NULL;

  selected = dex_future_select (dex_future_all (dex_future_new_for_int (42),
                                                dex_future_new_reject (G_IO_ERROR,
                                                                       G_IO_ERROR_FAILED,
                                                                       "Other input failed"),
                                                NULL),
                                0);

  g_assert_null (dex_future_get_value (selected, &error));
  g_assert_error (error, DEX_ERROR, DEX_ERROR_DEPENDENCY_FAILED);
  g_clear_error (&error);
  dex_unref (selected);
}

static void
test_select_set_rejected_early (void)
{
  DexPromise *input = dex_promise_new ();
  DexFuture *selected;
  GError *error = NULL;

  selected = dex_future_select (dex_future_all_race (dex_ref (input),
                                                     dex_future_new_reject (G_IO_ERROR,
                                                                            G_IO_ERROR_FAILED,
                                                                            "Other input failed"),
                                                     NULL),
                                0);

  g_assert_true (dex_future_is_pending (DEX_FUTURE (input)));
  g_assert_null (dex_future_get_value (selected, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_FAILED);
  g_assert_cmpstr (error->message, ==, "Other input failed");
  g_clear_error (&error);
  dex_unref (selected);
  dex_unref (input);
}

static void
test_select_pending_child (void)
{
  for (guint reject = 0; reject < 2; reject++)
    {
      DexPromise *gate = dex_promise_new ();
      DexPromise *input = dex_promise_new_cancellable ();
      DexFuture *selected;
      GError *error = NULL;

      selected = dex_future_select (dex_future_any (dex_ref (gate), dex_ref (input), NULL), 1);
      dex_promise_resolve_boolean (gate, TRUE);

      g_assert_true (dex_future_is_pending (selected));
      g_assert_false (g_cancellable_is_cancelled (dex_promise_get_cancellable (input)));

      if (reject)
        {
          dex_promise_reject (input,
                              g_error_new_literal (G_IO_ERROR,
                                                   G_IO_ERROR_NOT_FOUND,
                                                   "Selected input failed"));
          g_assert_null (dex_future_get_value (selected, &error));
          g_assert_error (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
          g_assert_cmpstr (error->message, ==, "Selected input failed");
        }
      else
        {
          dex_promise_resolve_int (input, 42);
          g_assert_cmpint (dex_await_int (dex_ref (selected), &error), ==, 42);
          g_assert_no_error (error);
        }

      g_clear_error (&error);
      dex_unref (selected);
      dex_unref (input);
      dex_unref (gate);
    }
}

static void
test_select_discard (void)
{
  for (guint complete_gate = 0; complete_gate < 2; complete_gate++)
    {
      DexPromise *gate = dex_promise_new_cancellable ();
      DexPromise *input = dex_promise_new_cancellable ();
      DexFuture *selected;
      DexFuture *observer;

      selected = dex_future_select (dex_future_any (dex_ref (gate), dex_ref (input), NULL), 1);
      observer = dex_future_all (dex_ref (selected), NULL);

      if (complete_gate)
        dex_promise_resolve_boolean (gate, TRUE);

      g_assert_false (g_cancellable_is_cancelled (dex_promise_get_cancellable (input)));
      dex_clear (&observer);
      g_assert_true (g_cancellable_is_cancelled (dex_promise_get_cancellable (input)));

      if (!complete_gate)
        g_assert_true (g_cancellable_is_cancelled (dex_promise_get_cancellable (gate)));

      dex_unref (selected);
      dex_unref (input);
      dex_unref (gate);
    }
}

static void
test_select_finalize (void)
{
  DexPromise *input = dex_promise_new_cancellable ();
  DexFuture *selected;

  selected = dex_future_select (dex_future_all (dex_ref (input), NULL), 0);
  dex_unref (selected);

  g_assert_true (g_cancellable_is_cancelled (dex_promise_get_cancellable (input)));
  dex_unref (input);
}

static void
test_select_invalid (void)
{
  DexFuture *input = dex_future_new_true ();
  DexFuture *set = dex_future_all (dex_ref (input), NULL);
  DexFuture *selected;
  GError *error = NULL;

  selected = dex_future_select (input, 0);
  g_assert_null (dex_future_get_value (selected, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_INVAL);
  g_clear_error (&error);
  dex_unref (selected);

  selected = dex_future_select (set, 1);
  g_assert_null (dex_future_get_value (selected, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_INVAL);
  g_clear_error (&error);
  dex_unref (selected);

  dex_unref (set);
  dex_unref (input);
}

static gpointer
select_thread (gpointer data)
{
  g_assert_null (dex_scheduler_get_thread_default ());
  test_select_order ();
  test_select_pending_child ();
  return NULL;
}

static void
test_select_thread (void)
{
  GThread *thread = g_thread_new ("select", select_thread, NULL);

  g_thread_join (thread);
}

int
main (int   argc,
      char *argv[])
{
  dex_init ();
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/Dex/Future/select/order", test_select_order);
  g_test_add_func ("/Dex/Future/select/preresolved", test_select_preresolved);
  g_test_add_func ("/Dex/Future/select/set-rejected", test_select_set_rejected);
  g_test_add_func ("/Dex/Future/select/set-rejected-early", test_select_set_rejected_early);
  g_test_add_func ("/Dex/Future/select/pending-child", test_select_pending_child);
  g_test_add_func ("/Dex/Future/select/discard", test_select_discard);
  g_test_add_func ("/Dex/Future/select/finalize", test_select_finalize);
  g_test_add_func ("/Dex/Future/select/invalid", test_select_invalid);
  g_test_add_func ("/Dex/Future/select/thread", test_select_thread);
  return g_test_run ();
}
