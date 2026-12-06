/* test-future.c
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

#include <libdex.h>

#include <gio/gio.h>

#include "dex-future-private.h"
#include "dex-async-pair-private.h"
#include "dex-thread-storage-private.h"

#define ASSERT_STATUS(f,status) g_assert_cmpint(status, ==, dex_future_get_status(DEX_FUTURE(f)))
#define ASSERT_INSTANCE_TYPE(obj,type) \
  G_STMT_START { \
    if (!G_TYPE_CHECK_INSTANCE_TYPE((obj), (type))) \
      g_error ("%s: %s is not a %s", \
               G_STRLOC, \
               (obj) ? G_OBJECT_TYPE_NAME((obj)) \
                     : "NULL", g_type_name(type)); \
  } G_STMT_END

typedef struct
{
  guint catch;
  guint destroy;
  guint finally;
  guint then;
} TestInfo;

static DexFuture *
catch_cb (DexFuture *future,
          gpointer   user_data)
{
  TestInfo *info = user_data;
  g_atomic_int_inc (&info->catch);
  return DEX_FUTURE (dex_future_new_for_string ("123"));
}

static DexFuture *
then_cb (DexFuture *future,
         gpointer   user_data)
{
  TestInfo *info = user_data;
  const GValue *value;
  GError *error = NULL;

  g_atomic_int_inc (&info->then);

  value = dex_future_get_value (future, &error);
  g_assert_no_error (error);
  g_assert_nonnull (value);
  g_assert_true (G_VALUE_HOLDS_STRING (value));
  g_assert_cmpstr (g_value_get_string (value), ==, "123");

  return DEX_FUTURE (dex_future_new_for_int (123));
}

static DexFuture *
finally_cb (DexFuture *future,
            gpointer   user_data)
{
  TestInfo *info = user_data;
  const GValue *value;
  GError *error = NULL;

  g_atomic_int_inc (&info->finally);

  value = dex_future_get_value (future, &error);
  g_assert_no_error (error);
  g_assert_nonnull (value);
  g_assert_true (G_VALUE_HOLDS_INT (value));
  g_assert_cmpint (g_value_get_int (value), ==, 123);

  return NULL;
}

static void
destroy_cb (gpointer data)
{
  TestInfo *info = data;
  g_atomic_int_inc (&info->destroy);
}

static void
test_future_then (void)
{
  DexCancellable *cancellable;
  const GValue *resolved;
  DexFuture *future;
  GError *error = NULL;
  TestInfo info = {0};

  cancellable = dex_cancellable_new ();
  g_assert_cmpint (dex_future_get_status (DEX_FUTURE (cancellable)), ==, DEX_FUTURE_STATUS_PENDING);

  dex_cancellable_cancel (cancellable);
  g_assert_cmpint (dex_future_get_status (DEX_FUTURE (cancellable)), ==, DEX_FUTURE_STATUS_REJECTED);

  future = dex_future_catch (dex_ref (cancellable), catch_cb, &info, destroy_cb);
  g_assert_cmpint (dex_future_get_status (future), ==, DEX_FUTURE_STATUS_RESOLVED);

  future = dex_future_then (future, then_cb, &info, destroy_cb);
  g_assert_cmpint (dex_future_get_status (future), ==, DEX_FUTURE_STATUS_RESOLVED);

  future = dex_future_finally (future, finally_cb, &info, destroy_cb);
  g_assert_cmpint (dex_future_get_status (future), ==, DEX_FUTURE_STATUS_RESOLVED);

  resolved = dex_future_get_value (future, &error);
  g_assert_no_error (error);
  g_assert_nonnull (resolved);
  g_assert_true (G_VALUE_HOLDS_INT (resolved));
  g_assert_cmpint (g_value_get_int (resolved), ==, 123);

  dex_unref (future);
  dex_unref (cancellable);

  g_assert_cmpint (info.catch, ==, 1);
  g_assert_cmpint (info.finally, ==, 1);
  g_assert_cmpint (info.then, ==, 1);
  while (g_main_context_pending (NULL))
    g_main_context_iteration (NULL, FALSE);
  g_assert_cmpint (info.destroy, ==, 3);
}

static void
test_cancellable_cancel (void)
{
  DexCancellable *future = dex_cancellable_new ();
  g_assert_cmpint (dex_future_get_status (DEX_FUTURE (future)), ==, DEX_FUTURE_STATUS_PENDING);
  dex_cancellable_cancel (future);
  g_assert_cmpint (dex_future_get_status (DEX_FUTURE (future)), ==, DEX_FUTURE_STATUS_REJECTED);
  dex_unref (future);
}

static DexFuture *
on_timed_out (DexFuture *future,
              gpointer   user_data)
{
  g_main_loop_quit (user_data);
  return NULL;
}

static void
test_timeout (void)
{
  GMainLoop *main_loop = g_main_loop_new (NULL, FALSE);
  DexFuture *timeout = dex_timeout_new_deadline (g_get_monotonic_time ());
  DexFuture *future = dex_future_catch (dex_ref (timeout), on_timed_out, main_loop, NULL);

  g_assert_cmpint (dex_future_get_status (DEX_FUTURE (timeout)), ==, DEX_FUTURE_STATUS_PENDING);
  g_assert_cmpint (dex_future_get_status (future), ==, DEX_FUTURE_STATUS_PENDING);

  g_main_loop_run (main_loop);

  g_assert_cmpint (dex_future_get_status (DEX_FUTURE (timeout)), ==, DEX_FUTURE_STATUS_REJECTED);
  g_assert_cmpint (dex_future_get_status (future), ==, DEX_FUTURE_STATUS_REJECTED);

  dex_clear (&future);
  dex_clear (&timeout);

  g_main_loop_unref (main_loop);
}

static void
test_future_with_cancellable_cancels (void)
{
  GCancellable *cancellable = g_cancellable_new ();
  DexPromise *promise = dex_promise_new_cancellable ();
  DexFuture *future = NULL;
  GError *error = NULL;

  future = dex_future_with_cancellable (dex_ref (promise), cancellable);
  g_cancellable_cancel (cancellable);
  g_assert_null (dex_future_get_value (future, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  g_assert_true (g_cancellable_is_cancelled (dex_promise_get_cancellable (promise)));

  g_clear_error (&error);
  dex_clear (&future);
  dex_clear (&promise);
  g_clear_object (&cancellable);
}

static void
test_future_with_cancellable_null (void)
{
  DexFuture *future = dex_future_new_for_int (42);
  DexFuture *wrapped = NULL;

  wrapped = dex_future_with_cancellable (dex_ref (future), NULL);
  g_assert_true (wrapped == future);

  dex_clear (&wrapped);
  dex_clear (&future);
}

static void
test_future_with_timeout_resolves (void)
{
  GError * error = NULL;
  DexFuture *future;
  const GValue *value;

  future = dex_future_with_timeout (dex_future_new_for_int (123), G_USEC_PER_SEC);

  g_assert_cmpint (dex_future_get_status (future), ==, DEX_FUTURE_STATUS_RESOLVED);

  value = dex_future_get_value (future, &error);
  g_assert_no_error (error);
  g_assert_nonnull (value);
  g_assert_true (G_VALUE_HOLDS_INT (value));
  g_assert_cmpint (g_value_get_int (value), ==, 123);

  dex_clear (&future);
}

static void
test_future_with_timeout_rejects (void)
{
  GError * error = NULL;
  DexFuture *future;

  future = dex_future_with_timeout (dex_future_new_reject (DEX_ERROR,
                                                           DEX_ERROR_DEPENDENCY_FAILED,
                                                           "Failed"),
                                    G_USEC_PER_SEC);

  g_assert_cmpint (dex_future_get_status (future), ==, DEX_FUTURE_STATUS_REJECTED);
  g_assert_null (dex_future_get_value (future, &error));
  g_assert_error (error, DEX_ERROR, DEX_ERROR_DEPENDENCY_FAILED);
  g_clear_error (&error);

  dex_clear (&future);
}

static void
test_future_with_timeout_times_out (void)
{
  GMainLoop *main_loop = g_main_loop_new (NULL, FALSE);
  GError * error = NULL;
  DexFuture *future;

  future = dex_future_with_deadline (dex_future_new_infinite (), g_get_monotonic_time ());
  future = dex_future_catch (future, on_timed_out, main_loop, NULL);

  g_assert_cmpint (dex_future_get_status (future), ==, DEX_FUTURE_STATUS_PENDING);

  g_main_loop_run (main_loop);

  g_assert_cmpint (dex_future_get_status (future), ==, DEX_FUTURE_STATUS_REJECTED);
  g_assert_null (dex_future_get_value (future, &error));
  g_assert_error (error, DEX_ERROR, DEX_ERROR_TIMED_OUT);
  g_clear_error (&error);

  dex_clear (&future);

  g_main_loop_unref (main_loop);
}

static void
test_promise_type (void)
{
  g_assert_true (dex_promise_get_type() != G_TYPE_INVALID);
  g_assert_true (G_TYPE_IS_INSTANTIATABLE (dex_promise_get_type()));
  g_assert_false (G_TYPE_IS_ABSTRACT (dex_promise_get_type()));
  g_assert_true (G_TYPE_IS_FINAL (dex_promise_get_type()));
}

#if !defined (_MSC_VER) && !defined (__clang__)
static void
test_promise_autoptr (void)
{
  G_GNUC_UNUSED DexPromise * promise = NULL;
}
#endif

static void
test_promise_new (void)
{
  DexPromise *promise;

  promise = dex_promise_new ();
  g_assert_cmpint (dex_future_get_status (DEX_FUTURE (promise)), ==, DEX_FUTURE_STATUS_PENDING);
  g_assert_nonnull (promise);
  g_assert_true (DEX_IS_FUTURE (promise));
  dex_clear (&promise);
}

static void
test_static_future_new (void)
{
  DexFuture *future;

  future = dex_future_new_for_string ("123");
  g_assert_true (DEX_IS_STATIC_FUTURE (future));
  g_assert_cmpint (dex_future_get_status (DEX_FUTURE (future)), ==, DEX_FUTURE_STATUS_RESOLVED);
  dex_clear (&future);

  future = dex_future_new_for_int (123);
  g_assert_true (DEX_IS_STATIC_FUTURE (future));
  g_assert_cmpint (dex_future_get_status (DEX_FUTURE (future)), ==, DEX_FUTURE_STATUS_RESOLVED);
  dex_clear (&future);

  future = dex_future_new_for_boolean (TRUE);
  g_assert_true (DEX_IS_STATIC_FUTURE (future));
  g_assert_cmpint (dex_future_get_status (DEX_FUTURE (future)), ==, DEX_FUTURE_STATUS_RESOLVED);
  dex_clear (&future);

  future = dex_future_new_for_error (g_error_new_literal (G_IO_ERROR, G_IO_ERROR_PENDING, "pending"));
  g_assert_true (DEX_IS_STATIC_FUTURE (future));
  g_assert_cmpint (dex_future_get_status (DEX_FUTURE (future)), ==, DEX_FUTURE_STATUS_REJECTED);
  dex_clear (&future);
}

typedef struct
{
  DexFuture *futures[2];
} BooleanFutureThreadResult;

static gpointer
boolean_future_thread (gpointer data)
{
  BooleanFutureThreadResult *result = data;

  g_assert_null (dex_thread_storage_peek ());

  result->futures[FALSE] = dex_future_new_false ();
  result->futures[TRUE] = dex_future_new_true ();

  g_assert_null (dex_thread_storage_peek ());

  return NULL;
}

static void
test_boolean_future_cache (void)
{
  BooleanFutureThreadResult threads[2] = {0};
  DexFuture *scheduled_false;
  DexFuture *scheduled_true;
  DexFuture *repeated;
  GThread *thread;

  g_assert_nonnull (dex_thread_storage_peek ());
  g_assert_nonnull (dex_thread_storage_peek ()->scheduler);

  scheduled_false = dex_future_new_false ();
  scheduled_true = dex_future_new_true ();

  repeated = dex_future_new_false ();
  g_assert_true (repeated == scheduled_false);
  dex_unref (repeated);

  repeated = dex_future_new_true ();
  g_assert_true (repeated == scheduled_true);
  dex_unref (repeated);

  thread = g_thread_new ("boolean-future-0", boolean_future_thread, &threads[0]);
  g_thread_join (thread);
  thread = g_thread_new ("boolean-future-1", boolean_future_thread, &threads[1]);
  g_thread_join (thread);

  for (guint i = FALSE; i <= TRUE; i++)
    {
      const GValue *value = dex_future_get_value (threads[0].futures[i], NULL);

      g_assert_true (threads[0].futures[i] == threads[1].futures[i]);
      g_assert_true (threads[0].futures[i] != (i ? scheduled_true : scheduled_false));
      g_assert_nonnull (value);
      g_assert_true (G_VALUE_HOLDS_BOOLEAN (value));
      g_assert_cmpint (g_value_get_boolean (value), ==, i);

      dex_unref (threads[0].futures[i]);
      dex_unref (threads[1].futures[i]);
    }

  dex_unref (scheduled_false);
  dex_unref (scheduled_true);
}

static void
test_promise_resolve (void)
{
  DexPromise *promise = dex_promise_new ();
  GValue value = G_VALUE_INIT;
  const GValue *resolved;
  GError *error = NULL;

  g_assert_cmpint (dex_future_get_status (DEX_FUTURE (promise)), ==, DEX_FUTURE_STATUS_PENDING);

  g_value_init (&value, G_TYPE_BOOLEAN);
  g_value_set_boolean (&value, TRUE);
  dex_promise_resolve (promise, &value);

  g_assert_cmpint (dex_future_get_status (DEX_FUTURE (promise)), ==, DEX_FUTURE_STATUS_RESOLVED);

  resolved = dex_future_get_value (DEX_FUTURE (promise), &error);
  g_assert_no_error (error);
  g_assert_cmpint (G_VALUE_TYPE (resolved), ==, G_VALUE_TYPE (&value));
  g_assert_cmpint (g_value_get_boolean (resolved), ==, g_value_get_boolean (&value));

  g_value_unset (&value);
  dex_unref (promise);
}

#define ASYNC_TEST(T, TYPE, NAME, propagate, gvalue, res, cmp) \
typedef struct G_PASTE (_Test, T) G_PASTE (Test, T); \
static void \
G_PASTE (test_async_, T) (G_PASTE (Test, T)   *instance, \
                          GCancellable        *cancellable, \
                          GAsyncReadyCallback  callback, \
                          gpointer             user_data) \
{ \
  GTask *task = g_task_new (instance, cancellable, callback, user_data); \
  g_assert_true (G_IS_OBJECT (instance)); \
  g_assert_true (!cancellable || G_IS_CANCELLABLE (cancellable)); \
  g_assert_true (callback != NULL); \
  G_PASTE (g_task_return_, propagate)(task, res); \
  g_object_unref (task); \
} \
static T \
G_PASTE (test_finish_, T)(G_PASTE (Test, T) *instance, GAsyncResult *result, GError **error) \
{ \
  g_assert_true (G_IS_TASK (result)); \
  g_assert_true (G_IS_OBJECT (instance)); \
  return G_PASTE (g_task_propagate_, propagate) (G_TASK (result), error); \
} \
static DexFuture * \
G_PASTE (test_complete_, T) (DexFuture *future, gpointer user_data) \
{ \
  GMainLoop *main_loop = user_data; \
  GError *error = NULL; \
  const GValue *value = dex_future_get_value (future, &error); \
  g_assert_cmpint (dex_future_get_status (future), ==, DEX_FUTURE_STATUS_RESOLVED); \
  g_assert_no_error (error); \
  g_assert_true (G_PASTE (G_VALUE_HOLDS_, NAME)(value)); \
  G_PASTE (g_assert_, cmp) (G_PASTE (g_value_get_, gvalue) (value), ==, res); \
  g_main_loop_quit (main_loop); \
  return NULL; \
} \
static void \
G_PASTE (test_async_pair_, T) (void) \
{ \
  GMainLoop *main_loop = g_main_loop_new (NULL, FALSE); \
  GObject *object = G_OBJECT (g_menu_new ()); \
  DexFuture *future = dex_async_pair_new (object, \
                                          &DEX_ASYNC_PAIR_INFO (G_PASTE (test_async_, T), G_PASTE (test_finish_, T), TYPE)); \
  future = dex_future_finally (future, G_PASTE (test_complete_, T), main_loop, NULL); \
  g_main_loop_run (main_loop); \
  dex_unref (future); \
  g_clear_object (&object); \
  g_main_loop_unref (main_loop); \
}

ASYNC_TEST (gboolean, G_TYPE_BOOLEAN, BOOLEAN, boolean, boolean, TRUE, cmpint)
ASYNC_TEST (int, G_TYPE_INT, INT, int, int, 123, cmpint)
ASYNC_TEST (guint, G_TYPE_UINT, UINT, int, uint, 321, cmpint)
ASYNC_TEST (gint64, G_TYPE_INT64, INT64, int, int64, -123123123L, cmpint)
ASYNC_TEST (guint64, G_TYPE_UINT64, UINT64, int, uint64, 123123123L, cmpint)
ASYNC_TEST (glong, G_TYPE_LONG, LONG, int, long, -123123, cmpint)
ASYNC_TEST (gulong, G_TYPE_ULONG, ULONG, int, ulong, 123123, cmpint)
ASYNC_TEST (DexFutureStatus, DEX_TYPE_FUTURE_STATUS, ENUM, int, enum, DEX_FUTURE_STATUS_REJECTED, cmpint)
ASYNC_TEST (GSubprocessFlags, G_TYPE_SUBPROCESS_FLAGS, FLAGS, int, flags, (G_SUBPROCESS_FLAGS_STDIN_PIPE|G_SUBPROCESS_FLAGS_STDOUT_PIPE), cmpint)

#define ASYNC_TEST_PTR(T, NAME, propagate, gvalue, res, cmp, copyfunc, freefunc) \
typedef struct G_PASTE (_Test, T) G_PASTE (Test, T); \
static void \
G_PASTE (test_async_, T) (G_PASTE (Test, T)   *instance, \
                          GCancellable        *cancellable, \
                          GAsyncReadyCallback  callback, \
                          gpointer             user_data) \
{ \
  GTask *task = g_task_new (instance, cancellable, callback, user_data); \
  g_assert_true (G_IS_OBJECT (instance)); \
  g_assert_true (!cancellable || G_IS_CANCELLABLE (cancellable)); \
  g_assert_true (callback != NULL); \
  G_PASTE (g_task_return_, propagate)(task, copyfunc, (GDestroyNotify)freefunc); \
  g_object_unref (task); \
} \
static T * \
G_PASTE (test_finish_, T)(G_PASTE (Test, T) *instance, GAsyncResult *result, GError **error) \
{ \
  g_assert_true (G_IS_TASK (result)); \
  g_assert_true (G_IS_OBJECT (instance)); \
  return G_PASTE (g_task_propagate_, propagate) (G_TASK (result), error); \
} \
static DexFuture * \
G_PASTE (test_complete_, T) (DexFuture *future, gpointer user_data) \
{ \
  gpointer *state = user_data; \
  GMainLoop *main_loop = state[0]; \
  G_GNUC_UNUSED gpointer instance = state[1]; \
  GError *error = NULL; \
  const GValue *value = dex_future_get_value (future, &error); \
  const T *ret = G_PASTE (g_value_get_, gvalue) (value); \
  g_assert_cmpint (dex_future_get_status (future), ==, DEX_FUTURE_STATUS_RESOLVED); \
  g_assert_no_error (error); \
  g_assert_true (G_PASTE (G_VALUE_HOLDS_, NAME)(value)); \
  g_assert_true (cmp(ret,res)); \
  g_main_loop_quit (main_loop); \
  return NULL; \
} \
static void \
G_PASTE (test_async_pair_, T) (void) \
{ \
  GMainLoop *main_loop = g_main_loop_new (NULL, FALSE); \
  GObject *instance = G_OBJECT (g_menu_new ()); \
  gpointer state[2] = { main_loop, instance }; \
  DexFuture *future = dex_async_pair_new (instance, \
                                          &G_PASTE (DEX_ASYNC_PAIR_INFO_, NAME) (G_PASTE (test_async_, T), \
                                                                                 G_PASTE (test_finish_, T))); \
  future = dex_future_finally (future, G_PASTE (test_complete_, T), state, NULL); \
  g_main_loop_run (main_loop); \
  dex_unref (future); \
  g_clear_object (&instance); \
  g_main_loop_unref (main_loop); \
}

ASYNC_TEST_PTR (char, STRING, pointer, string, "string-test", g_str_equal, g_strdup("string-test"), g_free)

static void ptr_free (gpointer p) { }
static gboolean cmpptr (gconstpointer a, gconstpointer b) { return a == b; }
ASYNC_TEST_PTR (gpointer, POINTER, pointer, pointer, "a-pointer", cmpptr, (gpointer)"a-pointer", ptr_free)

ASYNC_TEST_PTR (GObject, OBJECT, pointer, object, instance, cmpptr, g_object_ref(instance), g_object_unref)

#define ASYNC_TEST_ERROR(T, NAME, propagate) \
typedef struct G_PASTE (_Test, T) G_PASTE (Test, T); \
static void \
G_PASTE (test_async_, T) (G_PASTE (Test, T)   *instance, \
                          GCancellable        *cancellable, \
                          GAsyncReadyCallback  callback, \
                          gpointer             user_data) \
{ \
  GTask *task = g_task_new (instance, cancellable, callback, user_data); \
  g_assert_true (G_IS_OBJECT (instance)); \
  g_assert_true (!cancellable || G_IS_CANCELLABLE (cancellable)); \
  g_assert_true (callback != NULL); \
  g_task_return_new_error (task, DEX_ERROR, DEX_ERROR_DEPENDENCY_FAILED, "Failed"); \
  g_object_unref (task); \
} \
static T * \
G_PASTE (test_finish_, T)(G_PASTE (Test, T) *instance, GAsyncResult *result, GError **error) \
{ \
  g_assert_true (G_IS_TASK (result)); \
  g_assert_true (G_IS_OBJECT (instance)); \
  return G_PASTE (g_task_propagate_, propagate) (G_TASK (result), error); \
} \
static DexFuture * \
G_PASTE (test_complete_, T) (DexFuture *future, gpointer user_data) \
{ \
  GMainLoop *main_loop = user_data; \
  GError *error = NULL; \
  const GValue *value = dex_future_get_value (future, &error); \
  g_assert_cmpint (dex_future_get_status (future), ==, DEX_FUTURE_STATUS_REJECTED); \
  g_assert_error (error, DEX_ERROR, DEX_ERROR_DEPENDENCY_FAILED); \
  g_assert_null (value); \
  g_main_loop_quit (main_loop); \
  g_error_free (error); \
  return NULL; \
} \
static void \
G_PASTE (test_async_pair_, T) (void) \
{ \
  GMainLoop *main_loop = g_main_loop_new (NULL, FALSE); \
  GObject *instance = G_OBJECT (g_menu_new ()); \
  DexFuture *future = dex_async_pair_new (instance, \
                                          &G_PASTE (DEX_ASYNC_PAIR_INFO_, NAME) (G_PASTE (test_async_, T), \
                                                                                 G_PASTE (test_finish_, T))); \
  future = dex_future_finally (future, G_PASTE (test_complete_, T), main_loop, NULL); \
  g_main_loop_run (main_loop); \
  dex_unref (future); \
  g_clear_object (&instance); \
  g_main_loop_unref (main_loop); \
}

typedef GObject ErrorTest;
ASYNC_TEST_ERROR (ErrorTest, OBJECT, pointer)

static void
test_future_set_first_preresolved (void)
{
  DexFuture *promise1 = dex_future_new_for_int (123);
  DexFuture *promise2 = dex_future_new_for_int (321);
  DexFuture *future = dex_future_first (DEX_FUTURE (promise1), promise2, NULL);
  GError *error = NULL;
  const GValue *value = dex_future_get_value (future, &error);
  g_assert_no_error (error);
  g_assert_nonnull (value);
  g_assert_true (G_VALUE_HOLDS_INT (value));
  g_assert_cmpint (g_value_get_int (value), ==, 123);
  dex_unref (future);
}

static void
test_future_set_all_race_preresolved (void)
{
  DexFuture *promise1 = dex_future_new_for_int (123);
  DexFuture *promise2 = dex_future_new_for_int (321);
  DexFuture *future = dex_future_all_race (DEX_FUTURE (promise1), promise2, NULL);
  GError *error = NULL;
  const GValue *value = dex_future_get_value (future, &error);
  g_assert_no_error (error);
  g_assert_nonnull (value);
  g_assert_true (G_VALUE_HOLDS_BOOLEAN (value));
  g_assert_cmpint (g_value_get_boolean (value), ==, TRUE);
  dex_unref (future);
}

static void
test_future_set_any_preresolved (void)
{
  DexFuture *promise1 = dex_future_new_for_int (123);
  DexFuture *promise2 = dex_future_new_for_int (321);
  DexFuture *future = dex_future_any (DEX_FUTURE (promise1), promise2, NULL);
  GError *error = NULL;
  const GValue *value = dex_future_get_value (future, &error);
  g_assert_no_error (error);
  g_assert_nonnull (value);
  g_assert_true (G_VALUE_HOLDS_INT (value));
  g_assert_cmpint (g_value_get_int (value), ==, 123);
  dex_unref (future);
}

static void
assert_empty_future_set (DexFuture *future,
                         gboolean   resolves)
{
  const GValue *value;
  GError *error = NULL;

  g_assert_true (DEX_IS_FUTURE_SET (future));
  g_assert_cmpuint (dex_future_set_get_size (DEX_FUTURE_SET (future)), ==, 0);

  value = dex_future_get_value (future, &error);

  if (resolves)
    {
      ASSERT_STATUS (future, DEX_FUTURE_STATUS_RESOLVED);
      g_assert_no_error (error);
      g_assert_nonnull (value);
      g_assert_true (G_VALUE_HOLDS_BOOLEAN (value));
      g_assert_true (g_value_get_boolean (value));
    }
  else
    {
      ASSERT_STATUS (future, DEX_FUTURE_STATUS_REJECTED);
      g_assert_null (value);
      g_assert_error (error, DEX_ERROR, DEX_ERROR_NO_RESULT);
    }

  g_clear_error (&error);
  dex_unref (future);
}

static void
test_future_set_empty (void)
{
  assert_empty_future_set (dex_future_all (NULL, NULL), TRUE);
  assert_empty_future_set (dex_future_allv (NULL, 0), TRUE);
  assert_empty_future_set (dex_future_all_race (NULL, NULL), TRUE);
  assert_empty_future_set (dex_future_all_racev (NULL, 0), TRUE);
  assert_empty_future_set (dex_future_any (NULL, NULL), FALSE);
  assert_empty_future_set (dex_future_anyv (NULL, 0), FALSE);
  assert_empty_future_set (dex_future_first (NULL, NULL), FALSE);
  assert_empty_future_set (dex_future_firstv (NULL, 0), FALSE);
}

typedef struct
{
  guint calls;
  guint destroyed;
} DeferredRaceState;

static DexFuture *
deferred_race_cb (gpointer data)
{
  DeferredRaceState *state = data;

  state->calls++;

  return dex_future_new_for_int (42);
}

static void
deferred_race_destroy (gpointer data)
{
  DeferredRaceState *state = data;

  state->destroyed++;
}

static void
deferred_race_flush (gpointer data)
{
  DexPromise *promise = data;

  dex_promise_resolve_boolean (promise, TRUE);
  dex_unref (promise);
}

static void
test_future_set_deferred (void)
{
  const struct
  {
    DexFuture *(*variadic) (DexFuture *, ...);
    DexFuture *(*vector) (DexFuture * const *, guint);
    gboolean reject;
  } constructors[] = {
    { dex_future_first, dex_future_firstv, FALSE },
    { dex_future_any, dex_future_anyv, FALSE },
    { dex_future_all_race, dex_future_all_racev, TRUE },
  };

  for (guint i = 0; i < G_N_ELEMENTS (constructors); i++)
    for (guint use_vector = 0; use_vector < 2; use_vector++)
      for (guint deferred_first = 0; deferred_first < 2; deferred_first++)
        {
          DeferredRaceState state = { 0 };
          DexFuture *deferred = dex_deferred_new (NULL,
                                                  deferred_race_cb,
                                                  &state,
                                                  deferred_race_destroy);
          DexPromise *flushed = dex_promise_new ();
          DexPromise *eager = dex_promise_new_cancellable ();
          DexFuture *inputs[3];
          DexFuture *winner;
          DexFuture *race;
          GError *error = NULL;

          if (constructors[i].reject)
            winner = dex_future_new_reject (G_IO_ERROR,
                                            G_IO_ERROR_FAILED,
                                            "Race failed");
          else
            winner = dex_future_new_for_int (7);

          inputs[deferred_first ? 0 : 1] = DEX_FUTURE (deferred);
          inputs[deferred_first ? 1 : 0] = winner;
          inputs[2] = DEX_FUTURE (eager);

          if (use_vector)
            race = constructors[i].vector (inputs, G_N_ELEMENTS (inputs));
          else
            race = constructors[i].variadic (dex_ref (inputs[0]), dex_ref (inputs[1]), dex_ref (inputs[2]), NULL);

          if (constructors[i].reject)
            ASSERT_STATUS (race, DEX_FUTURE_STATUS_REJECTED);
          else
            ASSERT_STATUS (race, DEX_FUTURE_STATUS_RESOLVED);

          /* Give any queued deferred work a chance to run while holding the set. */
          dex_scheduler_push (dex_scheduler_get_thread_default (),
                               deferred_race_flush, dex_ref (flushed));
          g_assert_true (dex_await_boolean (DEX_FUTURE (flushed), &error));
          g_assert_no_error (error);
          g_assert_cmpuint (state.calls, ==, 0);

          dex_clear (&race);
          dex_clear (&winner);

          /* Eager work after the winner still needs cancellation, even when
           * an unused deferred precedes it in the input array.
           */
          g_assert_true (g_cancellable_is_cancelled (dex_promise_get_cancellable (eager)));
          dex_clear (&eager);

          if (!deferred_first)
            {
              /* An input we never observed must still be usable elsewhere. */
              g_assert_cmpuint (state.destroyed, ==, 0);
              g_assert_cmpint (dex_await_int (dex_ref (DEX_FUTURE (deferred)), &error), ==, 42);
              g_assert_no_error (error);
              g_assert_cmpuint (state.calls, ==, 1);
            }

          dex_clear (&deferred);
          while (state.destroyed == 0)
            g_assert_true (dex_fiber_yield (NULL));
          g_assert_cmpuint (state.destroyed, ==, 1);
        }
}

static void
test_future_set_eager_other_observer (void)
{
  DexPromise *eager = dex_promise_new_cancellable ();
  DexFuture *observer;
  DexFuture *race;

  observer = dex_future_all (dex_ref (eager), NULL);
  race = dex_future_first (dex_future_new_true (), dex_ref (eager), NULL);
  dex_clear (&race);

  /* Discard only the race's interest in work shared with another observer. */
  g_assert_false (g_cancellable_is_cancelled (dex_promise_get_cancellable (eager)));
  dex_clear (&observer);
  g_assert_true (g_cancellable_is_cancelled (dex_promise_get_cancellable (eager)));
  dex_clear (&eager);
}

static void
test_future_set_all_preresolved (void)
{
  DexFuture *promise1 = dex_future_new_for_int (123);
  DexFuture *promise2 = dex_future_new_for_int (321);
  DexFuture *future = dex_future_all (DEX_FUTURE (promise1), promise2, NULL);
  GError *error = NULL;
  const GValue *value = dex_future_get_value (future, &error);
  g_assert_no_error (error);
  g_assert_nonnull (value);
  g_assert_true (G_VALUE_HOLDS_BOOLEAN (value));
  g_assert_cmpint (g_value_get_boolean (value), ==, TRUE);
  dex_unref (future);
}

static void
test_future_set_all_preresolved_error (void)
{
  DexFuture *promise1 = dex_future_new_for_int (123);
  DexCancellable *cancel1 = dex_cancellable_new ();
  DexFuture *future;
  GError *error = NULL;
  const GValue *value;

  dex_cancellable_cancel (cancel1);

  future = dex_future_all (DEX_FUTURE (promise1), cancel1, NULL);
  value = dex_future_get_value (future, &error);

  g_assert_null (value);
  g_assert_error (error, DEX_ERROR, DEX_ERROR_DEPENDENCY_FAILED);

  g_clear_error (&error);
  dex_unref (future);
}

static void
test_future_set_all_error_before_last_completion (void)
{
  DexPromise *first = dex_promise_new ();
  DexPromise *last = dex_promise_new ();
  DexFuture *future = dex_future_all (DEX_FUTURE (first), DEX_FUTURE (last), NULL);
  GError *error = NULL;

  dex_promise_reject (first,
                      g_error_new_literal (G_IO_ERROR,
                                           G_IO_ERROR_FAILED,
                                           "Failed"));
  ASSERT_STATUS (future, DEX_FUTURE_STATUS_PENDING);

  dex_promise_resolve_int (last, 42);
  ASSERT_STATUS (future, DEX_FUTURE_STATUS_REJECTED);
  g_assert_null (dex_future_get_value (future, &error));
  g_assert_error (error, DEX_ERROR, DEX_ERROR_DEPENDENCY_FAILED);

  g_clear_error (&error);
  dex_unref (future);
}

static void
test_future_set_any_preresolved_error (void)
{
  DexPromise *promise1 = dex_promise_new ();
  DexCancellable *cancel1 = dex_cancellable_new ();
  DexFuture *future;
  GError *error = NULL;
  const GValue *value;

  dex_cancellable_cancel (cancel1);

  future = dex_future_any (DEX_FUTURE (promise1), cancel1, NULL);
  ASSERT_STATUS (cancel1, DEX_FUTURE_STATUS_REJECTED);
  ASSERT_STATUS (promise1, DEX_FUTURE_STATUS_PENDING);
  ASSERT_STATUS (future, DEX_FUTURE_STATUS_PENDING);

  dex_promise_resolve_int (promise1, 123);
  ASSERT_STATUS (cancel1, DEX_FUTURE_STATUS_REJECTED);
  ASSERT_STATUS (promise1, DEX_FUTURE_STATUS_RESOLVED);
  ASSERT_STATUS (future, DEX_FUTURE_STATUS_RESOLVED);

  value = dex_future_get_value (future, &error);
  g_assert_nonnull (value);
  g_assert_true (G_VALUE_HOLDS_INT (value));
  g_assert_cmpint (g_value_get_int (value), ==, 123);

  g_clear_error (&error);
  dex_unref (future);
}

static void
test_future_all (void)
{
  DexCancellable *cancel1 = dex_cancellable_new ();
  DexCancellable *cancel2 = dex_cancellable_new ();
  DexCancellable *cancel3 = dex_cancellable_new ();
  const GValue *value;
  DexFuture *future;
  GError *error = NULL;

  future = dex_future_all (dex_ref (cancel1), dex_ref (cancel2), dex_ref (cancel3), NULL);
  ASSERT_STATUS (cancel1, DEX_FUTURE_STATUS_PENDING);
  ASSERT_STATUS (cancel2, DEX_FUTURE_STATUS_PENDING);
  ASSERT_STATUS (cancel3, DEX_FUTURE_STATUS_PENDING);
  ASSERT_STATUS (future, DEX_FUTURE_STATUS_PENDING);

  dex_cancellable_cancel (cancel1);
  ASSERT_STATUS (cancel1, DEX_FUTURE_STATUS_REJECTED);
  ASSERT_STATUS (cancel2, DEX_FUTURE_STATUS_PENDING);
  ASSERT_STATUS (cancel3, DEX_FUTURE_STATUS_PENDING);
  ASSERT_STATUS (future, DEX_FUTURE_STATUS_PENDING);

  dex_cancellable_cancel (cancel2);
  ASSERT_STATUS (cancel1, DEX_FUTURE_STATUS_REJECTED);
  ASSERT_STATUS (cancel2, DEX_FUTURE_STATUS_REJECTED);
  ASSERT_STATUS (cancel3, DEX_FUTURE_STATUS_PENDING);
  ASSERT_STATUS (future, DEX_FUTURE_STATUS_PENDING);

  dex_cancellable_cancel (cancel3);
  ASSERT_STATUS (cancel1, DEX_FUTURE_STATUS_REJECTED);
  ASSERT_STATUS (cancel2, DEX_FUTURE_STATUS_REJECTED);
  ASSERT_STATUS (cancel3, DEX_FUTURE_STATUS_REJECTED);
  ASSERT_STATUS (future, DEX_FUTURE_STATUS_REJECTED);
  value = dex_future_get_value (future, &error);
  g_assert_null (value);
  g_assert_error (error, DEX_ERROR, DEX_ERROR_DEPENDENCY_FAILED);
  g_clear_error (&error);

  g_assert_true (DEX_IS_FUTURE_SET (future));
  g_assert_cmpint (dex_future_set_get_size (DEX_FUTURE_SET (future)), ==, 3);

  for (guint i = 0; i < dex_future_set_get_size (DEX_FUTURE_SET (future)); i++)
    {
      DexFuture *dep = dex_future_set_get_future_at (DEX_FUTURE_SET (future), i);
      value = dex_future_get_value (dep, &error);
      g_assert_null (value);
      g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
      g_clear_error (&error);
    }

  dex_clear (&cancel1);
  dex_clear (&cancel2);
  dex_clear (&cancel3);
  dex_clear (&future);
}

static void
test_future_all_race (void)
{
  DexCancellable *cancel1 = dex_cancellable_new ();
  DexCancellable *cancel2 = dex_cancellable_new ();
  DexCancellable *cancel3 = dex_cancellable_new ();
  const GValue *value;
  DexFuture *future;
  GError *error = NULL;

  future = dex_future_all_race (dex_ref (cancel1), dex_ref (cancel2), dex_ref (cancel3), NULL);
  ASSERT_STATUS (cancel1, DEX_FUTURE_STATUS_PENDING);
  ASSERT_STATUS (cancel2, DEX_FUTURE_STATUS_PENDING);
  ASSERT_STATUS (cancel3, DEX_FUTURE_STATUS_PENDING);
  ASSERT_STATUS (future, DEX_FUTURE_STATUS_PENDING);

  dex_cancellable_cancel (cancel1);
  ASSERT_STATUS (cancel1, DEX_FUTURE_STATUS_REJECTED);
  ASSERT_STATUS (cancel2, DEX_FUTURE_STATUS_PENDING);
  ASSERT_STATUS (cancel3, DEX_FUTURE_STATUS_PENDING);
  ASSERT_STATUS (future, DEX_FUTURE_STATUS_REJECTED);

  dex_cancellable_cancel (cancel2);
  ASSERT_STATUS (cancel1, DEX_FUTURE_STATUS_REJECTED);
  ASSERT_STATUS (cancel2, DEX_FUTURE_STATUS_REJECTED);
  ASSERT_STATUS (cancel3, DEX_FUTURE_STATUS_PENDING);
  ASSERT_STATUS (future, DEX_FUTURE_STATUS_REJECTED);

  dex_cancellable_cancel (cancel3);
  ASSERT_STATUS (cancel1, DEX_FUTURE_STATUS_REJECTED);
  ASSERT_STATUS (cancel2, DEX_FUTURE_STATUS_REJECTED);
  ASSERT_STATUS (cancel3, DEX_FUTURE_STATUS_REJECTED);
  ASSERT_STATUS (future, DEX_FUTURE_STATUS_REJECTED);
  value = dex_future_get_value (future, &error);
  g_assert_null (value);
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  g_clear_error (&error);

  g_assert_true (DEX_IS_FUTURE_SET (future));

  g_assert_cmpint (dex_future_set_get_size (DEX_FUTURE_SET (future)), ==, 3);
  for (guint i = 0; i < dex_future_set_get_size (DEX_FUTURE_SET (future)); i++)
    {
      DexFuture *dep = dex_future_set_get_future_at (DEX_FUTURE_SET (future), i);
      value = dex_future_get_value (dep, &error);
      g_assert_null (value);
      g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
      g_clear_error (&error);
    }

  dex_clear (&cancel1);
  dex_clear (&cancel2);
  dex_clear (&cancel3);
  dex_clear (&future);
}

static void
test_future_any (void)
{
  DexCancellable *cancel1 = dex_cancellable_new ();
  DexCancellable *cancel2 = dex_cancellable_new ();
  DexCancellable *cancel3 = dex_cancellable_new ();
  const GValue *value;
  DexFuture *future;
  GError *error = NULL;

  future = dex_future_any (dex_ref (cancel1), dex_ref (cancel2), dex_ref (cancel3), NULL);
  ASSERT_STATUS (cancel1, DEX_FUTURE_STATUS_PENDING);
  ASSERT_STATUS (cancel2, DEX_FUTURE_STATUS_PENDING);
  ASSERT_STATUS (cancel3, DEX_FUTURE_STATUS_PENDING);
  ASSERT_STATUS (future, DEX_FUTURE_STATUS_PENDING);

  dex_cancellable_cancel (cancel1);
  ASSERT_STATUS (cancel1, DEX_FUTURE_STATUS_REJECTED);
  ASSERT_STATUS (cancel2, DEX_FUTURE_STATUS_PENDING);
  ASSERT_STATUS (cancel3, DEX_FUTURE_STATUS_PENDING);
  ASSERT_STATUS (future, DEX_FUTURE_STATUS_PENDING);

  dex_cancellable_cancel (cancel2);
  ASSERT_STATUS (cancel1, DEX_FUTURE_STATUS_REJECTED);
  ASSERT_STATUS (cancel2, DEX_FUTURE_STATUS_REJECTED);
  ASSERT_STATUS (cancel3, DEX_FUTURE_STATUS_PENDING);
  ASSERT_STATUS (future, DEX_FUTURE_STATUS_PENDING);

  dex_cancellable_cancel (cancel3);
  ASSERT_STATUS (cancel1, DEX_FUTURE_STATUS_REJECTED);
  ASSERT_STATUS (cancel2, DEX_FUTURE_STATUS_REJECTED);
  ASSERT_STATUS (cancel3, DEX_FUTURE_STATUS_REJECTED);
  ASSERT_STATUS (future, DEX_FUTURE_STATUS_REJECTED);
  value = dex_future_get_value (future, &error);
  g_assert_null (value);
  g_assert_error (error, DEX_ERROR, DEX_ERROR_DEPENDENCY_FAILED);
  g_clear_error (&error);

  g_assert_true (DEX_IS_FUTURE_SET (future));

  g_assert_cmpint (dex_future_set_get_size (DEX_FUTURE_SET (future)), ==, 3);
  for (guint i = 0; i < dex_future_set_get_size (DEX_FUTURE_SET (future)); i++)
    {
      DexFuture *dep = dex_future_set_get_future_at (DEX_FUTURE_SET (future), i);
      value = dex_future_get_value (dep, &error);
      g_assert_null (value);
      g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
      g_clear_error (&error);
    }

  dex_clear (&cancel1);
  dex_clear (&cancel2);
  dex_clear (&cancel3);
  dex_clear (&future);
}

static void
test_future_first (void)
{
  DexCancellable *cancel1 = dex_cancellable_new ();
  DexCancellable *cancel2 = dex_cancellable_new ();
  DexCancellable *cancel3 = dex_cancellable_new ();
  const GValue *value;
  DexFuture *future;
  GError *error = NULL;

  future = dex_future_first (dex_ref (cancel1), dex_ref (cancel2), dex_ref (cancel3), NULL);
  ASSERT_STATUS (cancel1, DEX_FUTURE_STATUS_PENDING);
  ASSERT_STATUS (cancel2, DEX_FUTURE_STATUS_PENDING);
  ASSERT_STATUS (cancel3, DEX_FUTURE_STATUS_PENDING);
  ASSERT_STATUS (future, DEX_FUTURE_STATUS_PENDING);

  dex_cancellable_cancel (cancel1);
  ASSERT_STATUS (cancel1, DEX_FUTURE_STATUS_REJECTED);
  ASSERT_STATUS (cancel2, DEX_FUTURE_STATUS_PENDING);
  ASSERT_STATUS (cancel3, DEX_FUTURE_STATUS_PENDING);
  ASSERT_STATUS (future, DEX_FUTURE_STATUS_REJECTED);

  dex_cancellable_cancel (cancel2);
  ASSERT_STATUS (cancel1, DEX_FUTURE_STATUS_REJECTED);
  ASSERT_STATUS (cancel2, DEX_FUTURE_STATUS_REJECTED);
  ASSERT_STATUS (cancel3, DEX_FUTURE_STATUS_PENDING);
  ASSERT_STATUS (future, DEX_FUTURE_STATUS_REJECTED);

  dex_cancellable_cancel (cancel3);
  ASSERT_STATUS (cancel1, DEX_FUTURE_STATUS_REJECTED);
  ASSERT_STATUS (cancel2, DEX_FUTURE_STATUS_REJECTED);
  ASSERT_STATUS (cancel3, DEX_FUTURE_STATUS_REJECTED);
  ASSERT_STATUS (future, DEX_FUTURE_STATUS_REJECTED);
  value = dex_future_get_value (future, &error);
  g_assert_null (value);
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  g_clear_error (&error);

  g_assert_true (DEX_IS_FUTURE_SET (future));

  g_assert_cmpint (dex_future_set_get_size (DEX_FUTURE_SET (future)), ==, 3);
  for (guint i = 0; i < dex_future_set_get_size (DEX_FUTURE_SET (future)); i++)
    {
      DexFuture *dep = dex_future_set_get_future_at (DEX_FUTURE_SET (future), i);
      value = dex_future_get_value (dep, &error);
      g_assert_null (value);
      g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
      g_clear_error (&error);
    }

  dex_clear (&cancel1);
  dex_clear (&cancel2);
  dex_clear (&cancel3);
  dex_clear (&future);
}

static void
discard_async (GMenu               *menu,
               GCancellable        *cancellable,
               GAsyncReadyCallback  callback,
               gpointer             user_data)
{
  GTask *task;

  g_print ("Discard async\n");

  ASSERT_INSTANCE_TYPE (menu, G_TYPE_MENU);
  ASSERT_INSTANCE_TYPE (cancellable, G_TYPE_CANCELLABLE);

  task = g_task_new (menu, cancellable, callback, user_data);
  g_task_set_check_cancellable (task, TRUE);
  g_task_set_return_on_cancel (task, TRUE);
}

static gboolean
discard_finish (GMenu         *menu,
                GAsyncResult  *result,
                GError       **error)
{
  GTask *task = G_TASK (result);
  gboolean ret;
  ASSERT_INSTANCE_TYPE (menu, G_TYPE_MENU);
  g_task_return_error_if_cancelled (task);
  ret = g_task_propagate_boolean (task, error);
  g_object_unref (task);
  return ret;
}

static void
test_future_discard_cancelled (GCancellable *cancellable,
                               gpointer      user_data)
{
  gboolean *was_cancelled = user_data;
  *was_cancelled = TRUE;
}

static GTask *disown_discard_task;

static void
disown_discard_async (GMenu               *menu,
                      GCancellable        *cancellable,
                      GAsyncReadyCallback  callback,
                      gpointer             user_data)
{
  ASSERT_INSTANCE_TYPE (menu, G_TYPE_MENU);
  ASSERT_INSTANCE_TYPE (cancellable, G_TYPE_CANCELLABLE);
  g_assert_null (disown_discard_task);

  disown_discard_task = g_task_new (menu, cancellable, callback, user_data);
  g_task_set_check_cancellable (disown_discard_task, TRUE);
  g_task_set_return_on_cancel (disown_discard_task, TRUE);
}

static gboolean
disown_discard_finish (GMenu         *menu,
                       GAsyncResult  *result,
                       GError       **error)
{
  GTask *task = G_TASK (result);
  gboolean ret;

  ASSERT_INSTANCE_TYPE (menu, G_TYPE_MENU);

  ret = g_task_propagate_boolean (task, error);

  return ret;
}

static void
test_future_discard (void)
{
  GMenu *menu = g_menu_new ();
  DexFuture *call = dex_async_pair_new (menu, &DEX_ASYNC_PAIR_INFO (discard_async, discard_finish, G_TYPE_BOOLEAN));
  DexCancellable *cancel1;
  DexFuture *any;
  gboolean was_cancelled = FALSE;

  ASSERT_INSTANCE_TYPE (call, DEX_TYPE_ASYNC_PAIR);
  ASSERT_INSTANCE_TYPE (DEX_ASYNC_PAIR (call)->instance, G_TYPE_MENU);
  ASSERT_INSTANCE_TYPE (DEX_ASYNC_PAIR (call)->cancellable, G_TYPE_CANCELLABLE);

  cancel1 = dex_cancellable_new ();
  ASSERT_INSTANCE_TYPE (cancel1, DEX_TYPE_CANCELLABLE);

  any = dex_future_first (call, cancel1, NULL);
  ASSERT_INSTANCE_TYPE (any, DEX_TYPE_FUTURE_SET);

  g_signal_connect (DEX_ASYNC_PAIR (call)->cancellable,
                    "cancelled",
                    G_CALLBACK (test_future_discard_cancelled),
                    &was_cancelled);

  dex_cancellable_cancel (cancel1);

  ASSERT_STATUS (cancel1, DEX_FUTURE_STATUS_REJECTED);
  ASSERT_STATUS (call, DEX_FUTURE_STATUS_PENDING);
  ASSERT_STATUS (any, DEX_FUTURE_STATUS_REJECTED);

  g_assert_true (was_cancelled);

  ASSERT_STATUS (cancel1, DEX_FUTURE_STATUS_REJECTED);
  ASSERT_STATUS (call, DEX_FUTURE_STATUS_PENDING);
  ASSERT_STATUS (any, DEX_FUTURE_STATUS_REJECTED);

  g_clear_object (&menu);
  dex_clear (&any);
}

static void
test_future_with_timeout_disowned (void)
{
  GMainLoop *main_loop = g_main_loop_new (NULL, FALSE);
  GError * error = NULL;
  GMenu *menu = g_menu_new ();
  DexFuture *call;
  DexFuture *future;
  GTask *task;
  gboolean was_cancelled = FALSE;

  call = dex_async_pair_new (menu,
                             &DEX_ASYNC_PAIR_INFO (disown_discard_async,
                                                   disown_discard_finish,
                                                   G_TYPE_BOOLEAN));

  ASSERT_INSTANCE_TYPE (call, DEX_TYPE_ASYNC_PAIR);
  ASSERT_INSTANCE_TYPE (DEX_ASYNC_PAIR (call)->cancellable, G_TYPE_CANCELLABLE);

  g_signal_connect (DEX_ASYNC_PAIR (call)->cancellable,
                    "cancelled",
                    G_CALLBACK (test_future_discard_cancelled),
                    &was_cancelled);

  dex_future_disown (dex_ref (call));

  future = dex_future_with_deadline (call, g_get_monotonic_time ());
  future = dex_future_catch (future, on_timed_out, main_loop, NULL);

  g_main_loop_run (main_loop);

  g_assert_cmpint (dex_future_get_status (future), ==, DEX_FUTURE_STATUS_REJECTED);
  g_assert_null (dex_future_get_value (future, &error));
  g_assert_error (error, DEX_ERROR, DEX_ERROR_TIMED_OUT);
  g_clear_error (&error);
  g_assert_false (was_cancelled);
  g_assert_nonnull (disown_discard_task);

  task = g_steal_pointer (&disown_discard_task);
  g_task_return_boolean (task, TRUE);
  g_object_unref (task);

  while (g_main_context_pending (NULL))
    g_main_context_iteration (NULL, FALSE);

  dex_clear (&future);
  g_clear_object (&menu);
  g_main_loop_unref (main_loop);
}

typedef struct
{
  GThread  *thread;
  gboolean  finalized;
} DisownFinalizeState;

typedef struct
{
  DexPromise *promise;
  GObject    *object;
} DisownResolveState;

static void
disown_object_finalized (gpointer  data,
                         GObject  *where_the_object_was)
{
  DisownFinalizeState *state = data;

  g_assert_true (g_thread_self () == state->thread);
  state->finalized = TRUE;
}

static gpointer
disown_resolve_on_worker (gpointer data)
{
  DisownResolveState *state = data;

  dex_promise_resolve_object (state->promise, state->object);
  dex_unref (state->promise);

  return NULL;
}

static void
test_future_disown_finalizes_on_caller (void)
{
  DisownFinalizeState finalize = { g_thread_self (), FALSE };
  DisownResolveState resolve = { dex_promise_new (), g_object_new (G_TYPE_OBJECT, NULL) };
  GThread *thread;

  g_object_weak_ref (resolve.object, disown_object_finalized, &finalize);
  dex_future_disown (dex_ref (resolve.promise));

  thread = g_thread_new ("disown-resolve", disown_resolve_on_worker, &resolve);
  g_thread_join (thread);

  g_assert_false (finalize.finalized);

  while (g_main_context_pending (NULL))
    g_main_context_iteration (NULL, FALSE);

  g_assert_true (finalize.finalized);
}

#ifdef G_OS_UNIX
static void
test_unix_signal_sigusr2 (void)
{
  DexFuture *future = dex_unix_signal_new (SIGUSR2);
  const GValue *value;
  GError *error = NULL;

  kill (getpid (), SIGUSR2);

  while (dex_future_get_status (future) == DEX_FUTURE_STATUS_PENDING)
    g_main_context_iteration (g_main_context_default (), TRUE);

  ASSERT_STATUS (future, DEX_FUTURE_STATUS_RESOLVED);
  value = dex_future_get_value (future, &error);
  g_assert_no_error (error);
  g_assert_nonnull (value);
  g_assert_true (G_VALUE_HOLDS_INT (value));
  g_assert_cmpint (SIGUSR2, ==, g_value_get_int (value));

  dex_unref (future);
}
#endif

static void
test_delayed_simple (void)
{
  DexFuture *result = dex_future_new_for_int (123);
  DexFuture *delayed = dex_delayed_new (result);

  ASSERT_STATUS (result, DEX_FUTURE_STATUS_RESOLVED);
  ASSERT_STATUS (delayed, DEX_FUTURE_STATUS_PENDING);

  dex_delayed_release (DEX_DELAYED (delayed));
  ASSERT_STATUS (delayed, DEX_FUTURE_STATUS_RESOLVED);

  dex_clear (&delayed);
  dex_clear (&result);
}

static void
test_delayed_release_before_completion (void)
{
  DexPromise *promise = dex_promise_new ();
  DexFuture *delayed = dex_delayed_new (DEX_FUTURE (promise));
  const GValue *value;
  GError *error = NULL;

  ASSERT_STATUS (DEX_FUTURE (promise), DEX_FUTURE_STATUS_PENDING);
  ASSERT_STATUS (delayed, DEX_FUTURE_STATUS_PENDING);

  dex_delayed_release (DEX_DELAYED (delayed));

  ASSERT_STATUS (DEX_FUTURE (promise), DEX_FUTURE_STATUS_PENDING);
  ASSERT_STATUS (delayed, DEX_FUTURE_STATUS_PENDING);

  dex_promise_resolve_int (promise, 123);

  ASSERT_STATUS (DEX_FUTURE (promise), DEX_FUTURE_STATUS_RESOLVED);
  ASSERT_STATUS (delayed, DEX_FUTURE_STATUS_RESOLVED);

  value = dex_future_get_value (delayed, &error);
  g_assert_no_error (error);
  g_assert_nonnull (value);
  g_assert_true (G_VALUE_HOLDS_INT (value));
  g_assert_cmpint (g_value_get_int (value), ==, 123);

  dex_clear (&delayed);
  dex_clear (&promise);
}

static void
test_future_name (void)
{
  DexFuture *future = DEX_FUTURE (dex_promise_new ());
  dex_future_set_static_name (future, "futuristic programming");
  g_assert_cmpstr ("futuristic programming", ==, dex_future_get_name (future));
  dex_unref (future);
}

static void
test_infinite_simple (void)
{
  DexFuture *future = dex_future_new_infinite ();
  ASSERT_STATUS (future, DEX_FUTURE_STATUS_PENDING);
  dex_unref (future);
}

static DexFuture *
then_cb_returns_null (DexFuture *future,
                      gpointer   user_data)
{
  GMainLoop *main_loop = user_data;
  const GValue *value;
  GError *error = NULL;

  value = dex_future_get_value (future, &error);
  g_assert_no_error (error);
  g_assert_nonnull (value);
  g_assert_true (G_VALUE_HOLDS_INT (value));
  g_assert_cmpint (g_value_get_int (value), ==, 42);

  g_main_loop_quit (main_loop);

  return NULL;
}

static void
test_then_callback_returns_null (void)
{
  GMainLoop *main_loop = g_main_loop_new (NULL, FALSE);
  DexFuture *future;
  DexFuture *chained_future;
  const GValue *value;
  GError *error = NULL;

  future = dex_future_new_for_int (42);
  chained_future = dex_future_then (dex_ref (future),
                                    then_cb_returns_null,
                                    g_main_loop_ref (main_loop),
                                    (GDestroyNotify) g_main_loop_unref);

  if (dex_future_is_pending (chained_future))
    g_main_loop_run (main_loop);

  g_assert_cmpint (dex_future_get_status (future), ==, DEX_FUTURE_STATUS_RESOLVED);
  g_assert_cmpint (dex_future_get_status (chained_future), ==, DEX_FUTURE_STATUS_RESOLVED);

  value = dex_future_get_value (chained_future, &error);
  g_assert_no_error (error);
  g_assert_nonnull (value);
  g_assert_true (G_VALUE_HOLDS_INT (value));
  g_assert_cmpint (g_value_get_int (value), ==, 42);

  dex_unref (chained_future);
  dex_unref (future);

  g_main_loop_unref (main_loop);
}

static void
test_future_weak_object (void)
{
  GObject *object = g_object_new (G_TYPE_OBJECT, NULL);
  DexFuture *future = dex_future_new_for_weak_object (object);
  GObject *result;
  GError *error = NULL;

  g_object_unref (object);
  g_assert_true (dex_future_is_pending (future));

  result = dex_await_object (future, &error);
  g_assert_null (result);
  g_assert_error (error, DEX_ERROR, DEX_ERROR_OBJECT_DISPOSED);

  g_clear_error (&error);
}

static void
test_future_weak_object_catch (void)
{
  GObject *object = g_object_new (G_TYPE_OBJECT, NULL);
  GObject *result;
  GError *error = NULL;

  result = dex_await_object (dex_future_catch_future (dex_future_new_reject (DEX_ERROR,
                                                                             DEX_ERROR_TIMED_OUT,
                                                                             "Timed out"),
                                                      dex_future_new_for_weak_object (object)),
                             &error);
  g_assert_no_error (error);
  g_assert_true (result == object);

  g_object_unref (result);
  g_object_unref (object);
}

int
main (int   argc,
      char *argv[])
{
  dex_init ();
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/Dex/TestSuite/Future/name", test_future_name);
  g_test_add_func ("/Dex/TestSuite/Block/then", test_future_then);
  g_test_add_func ("/Dex/TestSuite/Cancellable/cancel", test_cancellable_cancel);
  g_test_add_func ("/Dex/TestSuite/StaticFuture/new", test_static_future_new);
  dex_test_add_func ("/Dex/TestSuite/Future/weak-object/dead", test_future_weak_object);
  dex_test_add_func ("/Dex/TestSuite/Future/weak-object/catch", test_future_weak_object_catch);
  g_test_add_func ("/Dex/TestSuite/StaticFuture/boolean-cache", test_boolean_future_cache);
  g_test_add_func ("/Dex/TestSuite/Promise/type", test_promise_type);
#if !defined (_MSC_VER) && !defined (__clang__)
  g_test_add_func ("/Dex/TestSuite/Promise/autoptr", test_promise_autoptr);
#endif
  g_test_add_func ("/Dex/TestSuite/Promise/new", test_promise_new);
  g_test_add_func ("/Dex/TestSuite/Promise/resolve", test_promise_resolve);
  g_test_add_func ("/Dex/TestSuite/Timeout/timed-out", test_timeout);
  g_test_add_func ("/Dex/TestSuite/Future/with-cancellable/cancels", test_future_with_cancellable_cancels);
  g_test_add_func ("/Dex/TestSuite/Future/with-cancellable/null", test_future_with_cancellable_null);
  g_test_add_func ("/Dex/TestSuite/Future/with-timeout/resolves",
                   test_future_with_timeout_resolves);
  g_test_add_func ("/Dex/TestSuite/Future/with-timeout/rejects", test_future_with_timeout_rejects);
  g_test_add_func ("/Dex/TestSuite/Future/with-timeout/times-out",
                   test_future_with_timeout_times_out);
  g_test_add_func ("/Dex/TestSuite/Future/with-timeout/disowned",
                   test_future_with_timeout_disowned);
  g_test_add_func ("/Dex/TestSuite/Future/disown/finalizes-on-caller",
                   test_future_disown_finalizes_on_caller);
  g_test_add_func ("/Dex/TestSuite/AsyncPair/boolean", test_async_pair_gboolean);
  g_test_add_func ("/Dex/TestSuite/AsyncPair/int", test_async_pair_int);
  g_test_add_func ("/Dex/TestSuite/AsyncPair/uint", test_async_pair_guint);
  g_test_add_func ("/Dex/TestSuite/AsyncPair/long", test_async_pair_glong);
  g_test_add_func ("/Dex/TestSuite/AsyncPair/ulong", test_async_pair_gulong);
  g_test_add_func ("/Dex/TestSuite/AsyncPair/int64", test_async_pair_gint64);
  g_test_add_func ("/Dex/TestSuite/AsyncPair/uint64", test_async_pair_guint64);
  g_test_add_func ("/Dex/TestSuite/AsyncPair/string", test_async_pair_char);
  g_test_add_func ("/Dex/TestSuite/AsyncPair/object", test_async_pair_GObject);
  g_test_add_func ("/Dex/TestSuite/AsyncPair/pointer", test_async_pair_gpointer);
  g_test_add_func ("/Dex/TestSuite/AsyncPair/flags", test_async_pair_GSubprocessFlags);
  g_test_add_func ("/Dex/TestSuite/AsyncPair/enums", test_async_pair_DexFutureStatus);
  g_test_add_func ("/Dex/TestSuite/AsyncPair/GError", test_async_pair_ErrorTest);
  g_test_add_func ("/Dex/TestSuite/Future/first_preresolved", test_future_set_first_preresolved);
  g_test_add_func ("/Dex/TestSuite/Future/all_race_preresolved", test_future_set_all_race_preresolved);
  g_test_add_func ("/Dex/TestSuite/Future/any_preresolved", test_future_set_any_preresolved);
  g_test_add_func ("/Dex/TestSuite/Future/empty", test_future_set_empty);
  dex_test_add_func ("/Dex/TestSuite/Future/deferred_race", test_future_set_deferred);
  g_test_add_func ("/Dex/TestSuite/Future/eager_other_observer", test_future_set_eager_other_observer);
  g_test_add_func ("/Dex/TestSuite/Future/all_preresolved", test_future_set_all_preresolved);
  g_test_add_func ("/Dex/TestSuite/Future/all_preresolved_error", test_future_set_all_preresolved_error);
  g_test_add_func ("/Dex/TestSuite/Future/all_error_before_last_completion", test_future_set_all_error_before_last_completion);
  g_test_add_func ("/Dex/TestSuite/Future/any_preresolved_error", test_future_set_any_preresolved_error);
  g_test_add_func ("/Dex/TestSuite/Future/all", test_future_all);
  g_test_add_func ("/Dex/TestSuite/Future/all_race", test_future_all_race);
  g_test_add_func ("/Dex/TestSuite/Future/any", test_future_any);
  g_test_add_func ("/Dex/TestSuite/Future/first", test_future_first);
  g_test_add_func ("/Dex/TestSuite/Future/discard", test_future_discard);
  g_test_add_func ("/Dex/TestSuite/Delayed/simple", test_delayed_simple);
  g_test_add_func ("/Dex/TestSuite/Delayed/release_before_completion",
                   test_delayed_release_before_completion);
  g_test_add_func ("/Dex/TestSuite/Infinite/simple", test_infinite_simple);
  g_test_add_func ("/Dex/TestSuite/Future/then_callback_returns_null", test_then_callback_returns_null);
#ifdef G_OS_UNIX
  g_test_add_func ("/Dex/TestSuite/UnixSignal/sigusr2", test_unix_signal_sigusr2);
#endif
  return g_test_run ();
}
