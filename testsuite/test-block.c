/* test-block.c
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

#include <libdex.h>

#include "dex-block-private.h"

typedef struct
{
  GThread      *main_thread;
  DexScheduler *scheduler;
  DexScheduler *destroy_scheduler;
  DexFuture    *input;
  DexPromise   *destroyed;
  DexBlockKind  kind;
  gboolean      full;
  int           called;
  int           destroy_count;
} State;

static void
check_thread (State        *state,
              DexScheduler *scheduler)
{
  if (scheduler == dex_scheduler_get_default ())
    g_assert_true (g_thread_self () == state->main_thread);
  else
    g_assert_true (g_thread_self () != state->main_thread);
}

static void
destroy_cb (gpointer data)
{
  State *state = data;

  check_thread (state, state->destroy_scheduler);
  g_assert_cmpint (g_atomic_int_add (&state->destroy_count, 1), ==, 0);
  dex_promise_resolve_boolean (state->destroyed, TRUE);
}

static DexFuture *
block_cb (DexFuture *completed,
          gpointer   data)
{
  State *state = data;

  check_thread (state, state->scheduler);
  g_assert_cmpint (g_atomic_int_get (&state->destroy_count), ==, 0);

  if (g_atomic_int_add (&state->called, 1) == 0)
    return dex_future_new_for_int (42);

  return NULL;
}

static gpointer
create_block (gpointer data)
{
  State *state = data;

  g_assert_null (dex_scheduler_get_thread_default ());

  if (state->kind & DEX_BLOCK_KIND_LOOP)
    return _dex_block_new_full (g_steal_pointer (&state->input),
                                state->scheduler,
                                state->full ? state->destroy_scheduler : NULL,
                                state->kind,
                                block_cb,
                                state,
                                destroy_cb);

  if (state->full)
    return dex_block_new_full (g_steal_pointer (&state->input),
                               state->scheduler,
                               state->destroy_scheduler,
                               state->kind,
                               block_cb,
                               state,
                               destroy_cb);

  return dex_block_new (g_steal_pointer (&state->input),
                        state->scheduler,
                        state->kind,
                        block_cb,
                        state,
                        destroy_cb);
}

static void
test_schedulers (void)
{
  const DexBlockKind kinds[] = {
    DEX_BLOCK_KIND_THEN,
    DEX_BLOCK_KIND_CATCH,
    DEX_BLOCK_KIND_FINALLY,
    (DEX_BLOCK_KIND_THEN | DEX_BLOCK_KIND_LOOP),
    (DEX_BLOCK_KIND_CATCH | DEX_BLOCK_KIND_LOOP),
    (DEX_BLOCK_KIND_FINALLY | DEX_BLOCK_KIND_LOOP),
  };
  DexScheduler *main_scheduler = dex_scheduler_get_default ();
  DexScheduler *pool_scheduler = dex_thread_pool_scheduler_get_default ();

  for (guint full = 0; full < 2; full++)
    {
      for (guint pool = 0; pool < 2; pool++)
        {
          for (guint reject = 0; reject < 2; reject++)
            {
              for (guint i = 0; i < G_N_ELEMENTS (kinds); i++)
                {
                  State state = {
                    .main_thread = g_thread_self (),
                    .scheduler = pool ? pool_scheduler : main_scheduler,
                    .kind = kinds[i],
                    .full = full,
                    .destroyed = dex_promise_new (),
                  };
                  DexFuture *block;
                  GError *error = NULL;
                  gboolean handles;
                  int expected_calls;

                  state.destroy_scheduler = full ? (pool ? main_scheduler : pool_scheduler) : state.scheduler;
                  state.input = reject ? dex_future_new_reject (G_IO_ERROR,
                                                                G_IO_ERROR_FAILED,
                                                                "rejected")
                                       : dex_future_new_for_int (7);

                  block = g_thread_join (g_thread_new ("create-block", create_block, &state));
                  g_assert_true (DEX_IS_BLOCK (block));
                  g_assert_true (dex_block_get_scheduler (DEX_BLOCK (block)) == state.scheduler);
                  g_assert_cmpint (dex_block_get_kind (DEX_BLOCK (block)), ==, state.kind);

                  handles = (state.kind & (reject ? DEX_BLOCK_KIND_CATCH : DEX_BLOCK_KIND_THEN)) != 0;
                  expected_calls = handles ? 1 : 0;

                  if (handles && (state.kind & DEX_BLOCK_KIND_LOOP) && (state.kind & DEX_BLOCK_KIND_THEN))
                    expected_calls++;

                  if (reject && !handles)
                    {
                      g_assert_false (dex_await (block, &error));
                      g_assert_error (error, G_IO_ERROR, G_IO_ERROR_FAILED);
                      g_clear_error (&error);
                    }
                  else
                    {
                      g_assert_cmpint (dex_await_int (block, &error), ==, handles ? 42 : 7);
                      g_assert_no_error (error);
                    }

                  g_assert_true (dex_await_boolean (dex_ref (state.destroyed), NULL));
                  g_assert_cmpint (g_atomic_int_get (&state.called), ==, expected_calls);
                  g_assert_cmpint (g_atomic_int_get (&state.destroy_count), ==, 1);
                  dex_unref (state.destroyed);
                }
            }
        }
    }
}

static void
test_discard (void)
{
  State state = {
    .main_thread = g_thread_self (),
    .scheduler = dex_thread_pool_scheduler_get_default (),
    .destroy_scheduler = dex_scheduler_get_default (),
    .kind = DEX_BLOCK_KIND_FINALLY,
    .full = TRUE,
    .destroyed = dex_promise_new (),
  };
  DexPromise *input = dex_promise_new ();
  DexFuture *block;

  state.input = dex_ref (input);
  block = g_thread_join (g_thread_new ("create-block", create_block, &state));
  dex_unref (block);
  g_assert_true (dex_await_boolean (dex_ref (state.destroyed), NULL));
  dex_promise_resolve_boolean (input, TRUE);
  g_assert_cmpint (state.called, ==, 0);
  g_assert_cmpint (state.destroy_count, ==, 1);
  dex_unref (input);
  dex_unref (state.destroyed);
}

static void
test_defaults (void)
{
  for (guint full = 0; full < 2; full++)
    {
      State state = {
        .main_thread = g_thread_self (),
        .scheduler = dex_scheduler_get_thread_default (),
        .destroy_scheduler = dex_scheduler_get_thread_default (),
        .destroyed = dex_promise_new (),
      };
      DexFuture *block;

      if (full)
        block = dex_block_new_full (dex_future_new_true (), NULL, NULL,
                                    DEX_BLOCK_KIND_THEN, block_cb, &state, destroy_cb);
      else
        block = dex_block_new (dex_future_new_true (), NULL,
                               DEX_BLOCK_KIND_THEN, block_cb, &state, destroy_cb);

      g_assert_true (dex_block_get_scheduler (DEX_BLOCK (block)) == state.scheduler);
      g_assert_cmpint (dex_await_int (block, NULL), ==, 42);
      g_assert_true (dex_await_boolean (dex_ref (state.destroyed), NULL));
      g_assert_cmpint (state.called, ==, 1);
      g_assert_cmpint (state.destroy_count, ==, 1);
      dex_unref (state.destroyed);
    }
}

static void
test_loop_kind_rejected (void)
{
  DexFuture *future = dex_future_new_true ();
  DexBlockKind kind = (DEX_BLOCK_KIND_THEN | DEX_BLOCK_KIND_LOOP);

  g_assert_true (G_TYPE_IS_ENUM (dex_block_kind_get_type ()));

  g_test_expect_message ("Dex", G_LOG_LEVEL_CRITICAL, "*kind == DEX_BLOCK_KIND_THEN*");
  g_assert_null (dex_block_new (future, NULL, kind, block_cb, NULL, NULL));
  g_test_assert_expected_messages ();

  g_test_expect_message ("Dex", G_LOG_LEVEL_CRITICAL, "*kind == DEX_BLOCK_KIND_THEN*");
  g_assert_null (dex_block_new_full (future, NULL, NULL, kind, block_cb, NULL, NULL));
  g_test_assert_expected_messages ();

  dex_unref (future);
}

int
main (int   argc,
      char *argv[])
{
  dex_init ();
  g_test_init (&argc, &argv, NULL);
  dex_test_add_func ("/block/schedulers", test_schedulers);
  dex_test_add_func ("/block/discard", test_discard);
  dex_test_add_func ("/block/defaults", test_defaults);
  dex_test_add_func ("/block/loop-kind-rejected", test_loop_kind_rejected);
  return g_test_run ();
}
