#include "config.h"

#include <libdex.h>

typedef struct
{
  guint cancelled_count;
} TimeoutTestState;

typedef struct
{
  GCancellable *cancellable;
} FinalizeTestState;

typedef struct
{
  int calls;
  int destroyed;
} DeferredCancelState;

typedef struct
{
  DexPromise *gate;
  GObject *resource;
  gboolean entered;
} FiberCancelState;

static DexFuture *
cancelled_fiber (gpointer data)
{
  FiberCancelState *state = data;
  GObject *resource = g_object_new (G_TYPE_OBJECT, NULL);
  GError *error = NULL;

  state->resource = resource;
  g_object_add_weak_pointer (resource, (gpointer *)&state->resource);
  state->entered = TRUE;

  g_assert_false (dex_await_boolean (dex_ref (state->gate), &error));
  g_assert_error (error, DEX_ERROR, DEX_ERROR_FIBER_CANCELLED);
  g_clear_error (&error);
  g_object_unref (resource);

  return dex_future_new_true ();
}

static void
test_task_group_cancel_waits_for_fiber (void)
{
  FiberCancelState state = { 0 };
  DexTaskGroup *group = dex_task_group_new (DEX_TASK_GROUP_FLAGS_NONE);
  DexTaskGroup *inner = dex_task_group_new (DEX_TASK_GROUP_FLAGS_NONE);
  DexFuture *fiber;
  GError *error = NULL;

  state.gate = dex_promise_new ();
  fiber = dex_scheduler_spawn (NULL, 0, cancelled_fiber, &state, NULL);
  g_assert_true (dex_task_group_add (inner, dex_ref (fiber)));
  g_assert_true (dex_task_group_add (group, dex_ref (DEX_FUTURE (inner))));

  while (!state.entered)
    g_main_context_iteration (NULL, TRUE);

  dex_task_group_cancel (group);
  g_assert_true (dex_future_is_pending (fiber));
  g_assert_true (dex_future_is_pending (DEX_FUTURE (inner)));
  g_assert_true (dex_future_is_pending (DEX_FUTURE (group)));
  g_assert_nonnull (state.resource);

  while (dex_future_is_pending (DEX_FUTURE (group)))
    g_main_context_iteration (NULL, TRUE);

  g_assert_null (state.resource);
  g_assert_true (dex_future_is_resolved (fiber));
  g_assert_true (dex_future_is_rejected (DEX_FUTURE (inner)));
  g_assert_null (dex_future_get_value (DEX_FUTURE (group), &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);

  g_clear_error (&error);
  dex_clear (&fiber);
  dex_clear (&state.gate);
  dex_clear (&inner);
  dex_clear (&group);
}

static void
test_task_group_cancel_on_error_waits_for_fiber (void)
{
  FiberCancelState state = { 0 };
  DexTaskGroup *group = dex_task_group_new (DEX_TASK_GROUP_FLAGS_CANCEL_ON_ERROR);
  DexPromise *failure = dex_promise_new ();
  DexFuture *fiber;
  GError *error = NULL;

  state.gate = dex_promise_new ();
  fiber = dex_scheduler_spawn (NULL, 0, cancelled_fiber, &state, NULL);
  g_assert_true (dex_task_group_add (group, dex_ref (fiber)));
  g_assert_true (dex_task_group_add (group, dex_ref (DEX_FUTURE (failure))));

  while (!state.entered)
    g_main_context_iteration (NULL, TRUE);

  dex_promise_reject (failure, g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "failed"));
  g_assert_true (dex_future_is_pending (fiber));
  g_assert_true (dex_future_is_pending (DEX_FUTURE (group)));
  g_assert_nonnull (state.resource);

  while (dex_future_is_pending (DEX_FUTURE (group)))
    g_main_context_iteration (NULL, TRUE);

  g_assert_null (state.resource);
  g_assert_true (dex_future_is_resolved (fiber));
  g_assert_null (dex_future_get_value (DEX_FUTURE (group), &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_FAILED);

  g_clear_error (&error);
  dex_clear (&fiber);
  dex_clear (&state.gate);
  dex_clear (&failure);
  dex_clear (&group);
}

static void
test_task_group_explicit_cancel_after_error (void)
{
  FiberCancelState state = { 0 };
  DexTaskGroup *group = dex_task_group_new (DEX_TASK_GROUP_FLAGS_CANCEL_ON_ERROR);
  DexPromise *failure = dex_promise_new ();
  DexFuture *fiber;
  GError *error = NULL;

  state.gate = dex_promise_new ();
  fiber = dex_scheduler_spawn (NULL, 0, cancelled_fiber, &state, NULL);
  g_assert_true (dex_task_group_add (group, dex_ref (fiber)));
  g_assert_true (dex_task_group_add (group, dex_ref (DEX_FUTURE (failure))));

  while (!state.entered)
    g_main_context_iteration (NULL, TRUE);

  dex_promise_reject (failure, g_error_new_literal (G_IO_ERROR,
                                                    G_IO_ERROR_FAILED,
                                                    "failed"));
  g_assert_true (dex_future_is_pending (fiber));
  g_assert_true (dex_future_is_pending (DEX_FUTURE (group)));
  g_assert_nonnull (state.resource);

  dex_task_group_cancel (group);

  while (dex_future_is_pending (DEX_FUTURE (group)))
    g_main_context_iteration (NULL, TRUE);

  g_assert_null (state.resource);
  g_assert_null (dex_future_get_value (DEX_FUTURE (group), &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);

  g_clear_error (&error);
  dex_clear (&fiber);
  dex_clear (&state.gate);
  dex_clear (&failure);
  dex_clear (&group);
}

static DexFuture *
deferred_cancel_callback (gpointer data)
{
  DeferredCancelState *state = data;

  state->calls++;
  return dex_future_new_for_int (42);
}

static void
deferred_cancel_destroy (gpointer data)
{
  DeferredCancelState *state = data;

  state->destroyed++;
}

static DexFuture *
timeout_task_group_fiber (gpointer data)
{
  TimeoutTestState *state = data;
  DexTaskGroup *group = dex_task_group_new (DEX_TASK_GROUP_FLAGS_NONE);
  DexPromise *first = dex_promise_new_cancellable ();
  DexPromise *second = dex_promise_new_cancellable ();
  DexFuture *timed;
  GError * error = NULL;
  GCancellable *first_cancellable = dex_promise_get_cancellable (first);
  GCancellable *second_cancellable = dex_promise_get_cancellable (second);

  g_assert_true (dex_task_group_add (group, dex_ref (DEX_FUTURE (first))));
  g_assert_true (dex_task_group_add (group, dex_ref (DEX_FUTURE (second))));

  timed = dex_future_with_timeout_msec (dex_task_group_close (group), 10);

  g_assert_false (dex_await_boolean (timed, &error));
  g_assert_error (error, DEX_ERROR, DEX_ERROR_TIMED_OUT);

  g_assert_true (g_cancellable_is_cancelled (first_cancellable));
  g_assert_true (g_cancellable_is_cancelled (second_cancellable));
  state->cancelled_count = 2;

  dex_clear (&first);
  dex_clear (&second);
  dex_clear (&group);

  return dex_future_new_true ();
}

static void
test_task_group_cancel (void)
{
  DexTaskGroup *group = dex_task_group_new (DEX_TASK_GROUP_FLAGS_NONE);
  DexPromise *promise = dex_promise_new_cancellable ();
  GCancellable *cancellable = dex_promise_get_cancellable (promise);
  GError * error = NULL;
  GValue value = G_VALUE_INIT;

  g_assert_true (dex_task_group_add (group, dex_ref (DEX_FUTURE (promise))));
  dex_task_group_cancel (group);

  g_assert_true (g_cancellable_is_cancelled (cancellable));

  g_value_init (&value, G_TYPE_INT);
  g_value_set_int (&value, 42);
  dex_promise_resolve (promise, &value);
  g_value_unset (&value);

  g_assert_true (dex_future_is_rejected (DEX_FUTURE (promise)));
  g_assert_false (dex_future_is_resolved (DEX_FUTURE (promise)));
  g_assert_null (dex_future_get_value (DEX_FUTURE (promise), &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  g_clear_error (&error);

  dex_clear (&promise);
  dex_clear (&group);
}

static void
test_task_group_cancel_deferred (void)
{
  DeferredCancelState state = { 0 };
  DexTaskGroup *group = dex_task_group_new (DEX_TASK_GROUP_FLAGS_NONE);
  DexFuture *deferred = dex_deferred_new (NULL,
                                          deferred_cancel_callback,
                                          &state,
                                          deferred_cancel_destroy);
  GError *error = NULL;

  g_assert_true (dex_task_group_add (group, dex_ref (DEX_FUTURE (deferred))));
  dex_task_group_cancel (group);

  while (g_main_context_pending (NULL))
    g_main_context_iteration (NULL, FALSE);

  g_assert_cmpint (state.calls, ==, 0);
  g_assert_cmpint (state.destroyed, ==, 1);
  g_assert_null (dex_future_get_value (DEX_FUTURE (deferred), &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);

  g_clear_error (&error);
  dex_clear (&deferred);
  dex_clear (&group);
}

static DexFuture *
cancel_block_callback (DexFuture *future,
                       gpointer   data)
{
  DeferredCancelState *state = data;

  state->calls++;
  return dex_future_new_true ();
}

static void
test_task_group_cancel_releases_children (void)
{
  DexTaskGroup *group = dex_task_group_new (DEX_TASK_GROUP_FLAGS_NONE);
  DexPromise *promise = dex_promise_new ();
  DeferredCancelState state = { 0 };

  g_assert_true (dex_task_group_add (group,
                                     dex_future_then (dex_ref (promise),
                                                      cancel_block_callback,
                                                      &state,
                                                      deferred_cancel_destroy)));
  dex_task_group_cancel (group);

  while (g_main_context_pending (NULL))
    g_main_context_iteration (NULL, FALSE);

  g_assert_cmpint (state.calls, ==, 0);
  g_assert_cmpint (state.destroyed, ==, 1);

  dex_clear (&promise);
  dex_clear (&group);
}

static void
test_task_group_close_all_resolved (void)
{
  DexTaskGroup *group = dex_task_group_new (DEX_TASK_GROUP_FLAGS_NONE);
  DexFuture *group_future;
  DexPromise *promise = dex_promise_new ();
  GError * error = NULL;
  const GValue *resolved;

  g_assert_true (dex_task_group_add (group, dex_ref (DEX_FUTURE (promise))));

  dex_promise_resolve_boolean (promise, TRUE);

  group_future = dex_task_group_close (group);
  resolved = dex_future_get_value (group_future, &error);
  g_assert_no_error (error);
  g_assert_nonnull (resolved);
  g_assert_true (G_VALUE_HOLDS_BOOLEAN (resolved));
  g_assert_true (g_value_get_boolean (resolved));

  dex_clear (&group_future);
  dex_clear (&promise);
  dex_clear (&group);
}

static void
test_task_group_cancel_on_error (void)
{
  DexTaskGroup *group = dex_task_group_new (DEX_TASK_GROUP_FLAGS_CANCEL_ON_ERROR);
  DexTaskGroup *group_future;
  DexPromise *first = dex_promise_new ();
  DexPromise *second = dex_promise_new_cancellable ();
  GCancellable *second_cancellable = dex_promise_get_cancellable (second);
  GError * error = NULL;

  g_assert_true (dex_task_group_add (group, dex_ref (DEX_FUTURE (first))));
  g_assert_true (dex_task_group_add (group, dex_ref (DEX_FUTURE (second))));

  dex_promise_reject (first, g_error_new_literal (G_IO_ERROR,
                                                  G_IO_ERROR_FAILED,
                                                  "first failed"));

  g_assert_true (g_cancellable_is_cancelled (second_cancellable));

  group_future = DEX_TASK_GROUP (dex_task_group_close (group));

  g_assert_true (dex_future_is_rejected (DEX_FUTURE (group_future)));
  g_assert_false (dex_future_is_resolved (DEX_FUTURE (group_future)));
  g_assert_null (dex_future_get_value (DEX_FUTURE (group_future), &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_FAILED);
  g_clear_error (&error);

  dex_clear (&group_future);
  dex_clear (&group);
  dex_clear (&second);
  dex_clear (&first);
}

static void
test_task_group_reject_duplicate_child (void)
{
  DexTaskGroup *first_group = dex_task_group_new (DEX_TASK_GROUP_FLAGS_NONE);
  DexTaskGroup *second_group = dex_task_group_new (DEX_TASK_GROUP_FLAGS_NONE);
  DexPromise *promise = dex_promise_new ();
  DexFuture *first_result;
  DexFuture *second_result;
  GError *error = NULL;

  g_assert_true (dex_task_group_add (first_group, dex_ref (DEX_FUTURE (promise))));
  g_assert_false (dex_task_group_add (first_group, dex_ref (DEX_FUTURE (promise))));
  g_assert_false (dex_task_group_add (second_group, dex_ref (DEX_FUTURE (promise))));

  first_result = dex_task_group_close (first_group);
  second_result = dex_task_group_close (second_group);
  dex_promise_resolve_boolean (promise, TRUE);

  g_assert_true (dex_await_boolean (first_result, &error));
  g_assert_no_error (error);
  g_assert_true (dex_await_boolean (second_result, &error));
  g_assert_no_error (error);

  dex_clear (&promise);
  dex_clear (&first_group);
  dex_clear (&second_group);
}

static void
test_task_group_cancel_on_error_multiple_children (void)
{
  DexTaskGroup *group = dex_task_group_new (DEX_TASK_GROUP_FLAGS_CANCEL_ON_ERROR);
  DexPromise *first = dex_promise_new ();
  DexPromise *second = dex_promise_new_cancellable ();
  DexPromise *third = dex_promise_new_cancellable ();
  GCancellable *second_cancellable = g_object_ref (dex_promise_get_cancellable (second));
  GCancellable *third_cancellable = g_object_ref (dex_promise_get_cancellable (third));

  g_assert_true (dex_task_group_add (group, DEX_FUTURE (first)));
  g_assert_true (dex_task_group_add (group, DEX_FUTURE (second)));
  g_assert_true (dex_task_group_add (group, DEX_FUTURE (third)));

  dex_promise_reject (first, g_error_new_literal (G_IO_ERROR,
                                                  G_IO_ERROR_FAILED,
                                                  "first failed"));

  g_assert_true (g_cancellable_is_cancelled (second_cancellable));
  g_assert_true (g_cancellable_is_cancelled (third_cancellable));

  g_clear_object (&second_cancellable);
  g_clear_object (&third_cancellable);
  dex_clear (&group);
}

static void
test_task_group_timeout_cancels_children (void)
{
  GMainContext *context = g_main_context_default ();
  TimeoutTestState state = {0};
  DexFuture *future;
  GError * error = NULL;
  const GValue *value;

  future = dex_scheduler_spawn (NULL,
                                0,
                                timeout_task_group_fiber,
                                &state,
                                NULL);

  while (dex_future_is_pending (future))
    g_main_context_iteration (context, TRUE);

  value = dex_future_get_value (future, &error);
  g_assert_no_error (error);
  g_assert_nonnull (value);
  g_assert_true (G_VALUE_HOLDS_BOOLEAN (value));
  g_assert_true (g_value_get_boolean (value));
  g_assert_cmpuint (state.cancelled_count, ==, 2);

  dex_clear (&future);
}

static void
test_task_group_nested_cancellation (void)
{
  DexTaskGroup *outer = dex_task_group_new (DEX_TASK_GROUP_FLAGS_NONE);
  DexTaskGroup *middle = dex_task_group_new (DEX_TASK_GROUP_FLAGS_NONE);
  DexTaskGroup *inner = dex_task_group_new (DEX_TASK_GROUP_FLAGS_NONE);
  DexPromise *leaf = dex_promise_new_cancellable ();
  GCancellable *leaf_cancellable = dex_promise_get_cancellable (leaf);

  g_assert_true (dex_task_group_add (inner, dex_ref (DEX_FUTURE (leaf))));
  g_assert_true (dex_task_group_add (middle, dex_ref (DEX_FUTURE (inner))));
  g_assert_true (dex_task_group_add (outer, dex_ref (DEX_FUTURE (middle))));

  dex_task_group_cancel (outer);

  g_assert_true (g_cancellable_is_cancelled (leaf_cancellable));
  g_assert_true (dex_future_is_rejected (DEX_FUTURE (leaf)));
  g_assert_true (dex_future_is_rejected (DEX_FUTURE (inner)));
  g_assert_true (dex_future_is_rejected (DEX_FUTURE (middle)));
  g_assert_true (dex_future_is_rejected (DEX_FUTURE (outer)));

  dex_clear (&outer);
  dex_clear (&middle);
  dex_clear (&inner);
  dex_clear (&leaf);
}

static void
test_task_group_null_uses_thread_default (void)
{
  DexTaskGroup *group = dex_task_group_new (DEX_TASK_GROUP_FLAGS_NONE);
  DexPromise *promise = dex_promise_new_cancellable ();
  GCancellable *cancellable = dex_promise_get_cancellable (promise);
  GError * error = NULL;

  dex_task_group_push_thread_default (group);
  g_assert_true (dex_task_group_add (NULL, dex_ref (DEX_FUTURE (promise))));
  dex_task_group_pop_thread_default (group);

  dex_task_group_cancel (group);

  g_assert_true (g_cancellable_is_cancelled (cancellable));
  g_assert_true (dex_future_is_rejected (DEX_FUTURE (promise)));
  g_assert_null (dex_future_get_value (DEX_FUTURE (promise), &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  g_clear_error (&error);

  dex_clear (&promise);
  dex_clear (&group);
}

static void
test_task_group_thread_default_nesting (void)
{
  DexTaskGroup *outer = dex_task_group_new (DEX_TASK_GROUP_FLAGS_NONE);
  DexTaskGroup *inner = dex_task_group_new (DEX_TASK_GROUP_FLAGS_NONE);
  DexPromise *outer_promise = dex_promise_new_cancellable ();
  DexPromise *inner_promise = dex_promise_new_cancellable ();
  DexPromise *restored_promise = dex_promise_new_cancellable ();
  GCancellable *inner_cancellable = dex_promise_get_cancellable (inner_promise);
  GCancellable *restored_cancellable = dex_promise_get_cancellable (restored_promise);

  dex_task_group_push_thread_default (outer);
  g_assert_true (dex_task_group_add (NULL, dex_ref (DEX_FUTURE (outer_promise))));
  g_assert_true (dex_task_group_add (NULL, dex_ref (DEX_FUTURE (inner))));

  dex_task_group_push_thread_default (inner);
  g_assert_true (dex_task_group_add (NULL, dex_ref (DEX_FUTURE (inner_promise))));

  dex_task_group_pop_thread_default (inner);
  g_assert_true (dex_task_group_add (NULL, dex_ref (DEX_FUTURE (restored_promise))));

  dex_task_group_pop_thread_default (outer);

  dex_task_group_cancel (outer);

  g_assert_true (g_cancellable_is_cancelled (dex_promise_get_cancellable (outer_promise)));
  g_assert_true (g_cancellable_is_cancelled (inner_cancellable));
  g_assert_true (g_cancellable_is_cancelled (restored_cancellable));

  dex_clear (&restored_promise);
  dex_clear (&inner_promise);
  dex_clear (&outer_promise);
  dex_clear (&inner);
  dex_clear (&outer);
}

static void
test_task_group_finalize_cancels_children (void)
{
  DexPromise *promise = dex_promise_new_cancellable ();
  FinalizeTestState state = {
    .cancellable = dex_promise_get_cancellable (promise),
  };

  {
    DexTaskGroup *group = dex_task_group_new (DEX_TASK_GROUP_FLAGS_NONE);

    g_assert_true (dex_task_group_add (group, dex_ref (DEX_FUTURE (promise))));

    dex_unref (group);
  }

  g_assert_true (g_cancellable_is_cancelled (state.cancellable));

  dex_clear (&promise);
}

int
main (int   argc,
      char *argv[])
{
  dex_init ();
  g_test_init (&argc, &argv, NULL);

  g_test_add_func ("/dex/task-group/cancel", test_task_group_cancel);
  g_test_add_func ("/dex/task-group/cancel-waits-for-fiber", test_task_group_cancel_waits_for_fiber);
  g_test_add_func ("/dex/task-group/cancel-releases-children", test_task_group_cancel_releases_children);
  g_test_add_func ("/dex/task-group/cancel-deferred", test_task_group_cancel_deferred);
  g_test_add_func ("/dex/task-group/close-all-resolved", test_task_group_close_all_resolved);
  g_test_add_func ("/dex/task-group/cancel-on-error", test_task_group_cancel_on_error);
  g_test_add_func ("/dex/task-group/cancel-on-error-waits-for-fiber", test_task_group_cancel_on_error_waits_for_fiber);
  g_test_add_func ("/dex/task-group/explicit-cancel-after-error", test_task_group_explicit_cancel_after_error);
  g_test_add_func ("/dex/task-group/cancel-on-error-multiple-children", test_task_group_cancel_on_error_multiple_children);
  g_test_add_func ("/dex/task-group/reject-duplicate-child", test_task_group_reject_duplicate_child);
  g_test_add_func ("/dex/task-group/timeout-cancels-children", test_task_group_timeout_cancels_children);
  g_test_add_func ("/dex/task-group/nested-cancellation", test_task_group_nested_cancellation);
  g_test_add_func ("/dex/task-group/null-uses-thread-default", test_task_group_null_uses_thread_default);
  g_test_add_func ("/dex/task-group/thread-default-nesting", test_task_group_thread_default_nesting);
  g_test_add_func ("/dex/task-group/finalize-cancels-children", test_task_group_finalize_cancels_children);

  return g_test_run ();
}
