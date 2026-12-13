Title: How-to Guides

These are practical guides to using Libdex in applications and libraries.
The examples use C with `<libdex.h>` included and `dex_init()` called from
`main()`. Code which awaits pending futures runs in a fiber while its main
context is being iterated. See [Schedulers](schedulers.html) for getting started.

## Core Topics

### Designing a Future-Returning API

Return a [class@Dex.Future] for the result of an operation. Document the type
of value it resolves to and the errors it can reject with. The caller owns
the returned future, even when the result is already available.

For example, this function reads a file and returns its SHA-256 checksum as
a string. Reading errors become rejections of the returned future.

```c
static DexFuture *
checksum_file_fiber (gpointer user_data)
{
  GFile *file = user_data;
  g_autoptr(GBytes) bytes = NULL;
  g_autoptr(GError) error = NULL;

  g_assert (G_IS_FILE (file));

  if (!(bytes = dex_await_boxed (dex_file_load_contents_bytes (file), &error)))
    return dex_future_new_for_error (g_steal_pointer (&error));

  return dex_future_new_take_string (g_compute_checksum_for_bytes (G_CHECKSUM_SHA256, bytes));
}

DexFuture *
checksum_file (GFile *file)
{
  dex_return_error_if_fail (G_IS_FILE (file));

  return dex_scheduler_spawn (NULL,
                              0,
                              checksum_file_fiber,
                              g_object_ref (file),
                              g_object_unref);
}
```

The fiber owns a reference to `file`, so the caller may release its reference
after calling `checksum_file()`. The future owns the checksum string.
`dex_await_string()` gives the caller a copy to free.

This is straightforward for small files. Awaiting the read suspends the fiber,
allowing its scheduler to run other work. Hashing is synchronous, though, and
blocks the scheduler's thread until it finishes. For large inputs on the main
thread, this can make the application unresponsive.

To move hashing to a worker thread, prepare a [class@Dex.Deferred] on a
shared thread pool and use `dex_future_then_future()` to start it after the
read succeeds. This version needs no fiber.

```c
static DexFuture *
checksum_bytes (gpointer user_data)
{
  DexFuture *read = user_data;
  const GValue *value;
  GBytes *bytes;

  g_assert (DEX_IS_FUTURE (read));
  g_assert (G_VALUE_HOLDS (value, G_TYPE_BYTES));

  value = dex_future_get_value (read, NULL);
  bytes = g_value_get_boxed (value);

  return dex_future_new_take_string (g_compute_checksum_for_bytes (G_CHECKSUM_SHA256, bytes));
}

DexFuture *
checksum_file_on_pool (GFile         *file,
                       DexThreadPool *pool)
{
  DexFuture *read;
  DexFuture *checksum;

  dex_return_error_if_fail (G_IS_FILE (file));
  dex_return_error_if_fail (DEX_IS_THREAD_POOL (pool));

  read = dex_file_load_contents_bytes (file);
  checksum = dex_deferred_new_on_thread_pool (pool,
                                              "checksum",
                                              checksum_bytes,
                                              dex_ref (read),
                                              dex_unref);

  return dex_future_then_future (read, checksum);
}
```

The read starts immediately. Observing the returned future allows the checksum
job to be submitted once the read succeeds. If the read fails, its error
propagates without starting the checksum job.

`dex_future_then_future()` takes ownership of both futures and controls their
ordering. It does not pass the read's value to the deferred. We give the
deferred its own reference to `read` as callback data, then retrieve the
completed value with `dex_future_get_value()`. That reference keeps the
borrowed `GBytes` alive until hashing finishes, without waiting on the worker.

This adds a deferred and a thread pool submission, but keeps hashing off the
scheduler's thread and limits concurrent checksum jobs to the pool's worker
count. See [Threads for Blocking APIs](threads.html) for pool shutdown and
[Deferred Work](deferred.html) for activation and cancellation.

See [Terminology](terminology.html) for result types and ownership, and
[Integrating GAsyncResult](integration.html) for exposing a callback API
for `GAsyncReadyCallback` use when necessary.

### Bridging Existing Async APIs

Use [class@Dex.Promise] when an existing library provides an async/finish pair.
Start the operation with a reference to the promise as callback data, then
resolve or reject it from the finish callback.

This wraps `g_file_read_async()` as a future resolving to a `GFileInputStream`.
Libdex already provides `dex_file_read()`; the wrapper shows how to adapt
other APIs in the same manner.

```c
static void
read_cb (GObject      *object,
         GAsyncResult *result,
         gpointer      user_data)
{
  g_autoptr(DexPromise) promise = user_data;
  GFileInputStream *stream;
  GError *error = NULL;

  if ((stream = g_file_read_finish (G_FILE (object), result, &error)))
    dex_promise_resolve_object (promise, stream);
  else
    dex_promise_reject (promise, error);
}

static DexFuture *
read_file (GFile *file)
{
  DexPromise *promise = dex_promise_new_cancellable ();

  g_file_read_async (file,
                     G_PRIORITY_DEFAULT,
                     dex_promise_get_cancellable (promise),
                     read_cb,
                     dex_ref (promise));

  return DEX_FUTURE (promise);
}
```

`dex_promise_resolve_object()` takes ownership of the stream. The callback's
promise reference keeps its data alive until the operation finishes.

Creating a cancellable promise connects discard of the future to the
operation's `GCancellable`. That ensures `g_cancellable_cancel()` will
be called when the last observer of the `DexFuture` is dropped.

For the other direction, use [class@Dex.AsyncResult] to implement an
async/finish pair using futures. See [Integrating GAsyncResult](integration.html).

### Running Blocking APIs on Threads

Submit blocking calls to a [class@Dex.ThreadPool]. Its workers are native
threads without a scheduler, so the callback must not await pending futures.
Return a resolved or rejected future containing the result.

```c
static DexFuture *
read_file_blocking (gpointer user_data)
{
  const char *path = user_data;
  g_autoptr(GError) error = NULL;
  char *contents = NULL;
  gsize length = 0;

  g_assert (path != NULL);

  if (!g_file_get_contents (path, &contents, &length, &error))
    return dex_future_new_for_error (g_steal_pointer (&error));

  return dex_future_new_take_boxed (G_TYPE_BYTES, g_bytes_new_take (contents, length));
}
```

Here a fiber submits one job, closes the pool to further submissions, and
waits for its workers to finish before retrieving the result.

```c
g_autoptr(DexThreadPool) pool = dex_thread_pool_new (4);
g_autoptr(DexFuture) read = NULL;
g_autoptr(GBytes) bytes = NULL;
g_autoptr(GError) error = NULL;

read = dex_thread_pool_submit (pool, "read-file", read_file_blocking,
                               g_strdup (path), g_free);

if (!dex_await (dex_thread_pool_close (pool, DEX_THREAD_POOL_SHUTDOWN_DRAIN), &error))
  return dex_future_new_for_error (g_steal_pointer (&error));

if (!(bytes = dex_await_boxed (g_steal_pointer (&read), &error)))
  return dex_future_new_for_error (g_steal_pointer (&error));
```

Reuse the pool for repeated work and close it during shutdown. `DRAIN` runs
queued jobs before stopping; `CANCEL_QUEUED` rejects queued jobs while allowing
running calls to finish. Cancelling a future cannot interrupt a blocking C
call already running on a worker.

See [Threads for Blocking APIs](threads.html).

### Managing Service Lifetimes

Services can be a helpful design within applications so that you may separate
problem domains in a structured manner. Service dependency and lifecycle
naturally become the next problem.

```c
struct _MyServiceClass
{
  GObject parent_instance;

  DexFuture *(* start) (MyService *service);
  DexFuture *(* stop)  (MyService *service);
};

DexFuture *my_service_start      (MyService *service);
DexFuture *my_service_stop       (MyService *service);
DexFuture *my_service_when_ready (MyService *service);
```

Use a service class with start/stop virtual methods. With this, you can manage
the lifecycle of all services from a service manager using `[ctor@Dex.Future.all]`.

```c
g_autoptr(GPtrArray) startup = g_ptr_array_new_with_free_func (dex_unref);

for (guint i = 0; i < n_services; i++)
  g_ptr_array_add (startup, my_service_start (services[i]));

dex_await (dex_future_allv ((DexFuture **)startup->pdata, startup->len), NULL);
```

You can implement `when_ready()` internally in your service base class with a
[class@Dex.Promise] that resolves after `start()` completes. Additionally, you
might make `when_ready()` return a rejected future once `stop()` has been
called.

Combined, this lets you also manage service dependencies as services can await
`when_ready()` of other services.

If deadlocks via services waiting for each other is a concern, use
[struct@Dex.GraphBuilder] to define the dependency graph and check for cycles.

### Coordinating Dependent Operations

For a fixed sequence, await each prerequisite before starting the next step.
When preparing work ahead of time, wrap it in [class@Dex.Deferred] so creating
the future does not start the operation.

Here `load_config()` and `refresh_index()` are callbacks taking `user_data`
and returning futures. Refreshing the index starts only after configuration
loads successfully.

```c
DexFuture *config;
DexFuture *index;
DexFuture *ready;

config = dex_deferred_new (NULL, load_config, g_object_ref (service), g_object_unref);
index = dex_deferred_new (NULL, refresh_index, g_object_ref (service), g_object_unref);
ready = dex_future_then_future (config, index);

return ready;
```

`dex_future_then_future()` takes ownership of both inputs. Observing `ready`
starts the configuration load, then observes `index` if configuration succeeds.
A rejection skips the second operation and propagates to `ready`. Deferred
callbacks cannot await pending work; use `dex_deferred_new_fiber()` when needed.

For several operations sharing prerequisites, use [struct@Dex.GraphBuilder]
with deferred nodes. Add each dependency with the waiting node first and its
prerequisite second. Building checks for cycles; observing the resulting
future starts the graph. See [Dependency Graphs](graphs.html) for a complete
build example and [Deferred Work](deferred.html) for activation rules.

A common use-case for this design is a build-system dependency graph.

### Running Independent Work Concurrently

Start independent operations before awaiting their results. Use
`dex_future_all()` to wait for every operation to complete, rejecting if any
of them failed. Keep references to individual futures when you need their
values afterwards.

```c
g_autoptr(DexFuture) first = NULL;
g_autoptr(DexFuture) second = NULL;
g_autoptr(GBytes) first_bytes = NULL;
g_autoptr(GBytes) second_bytes = NULL;
g_autoptr(GError) error = NULL;

first = dex_file_load_contents_bytes (first_file);
second = dex_file_load_contents_bytes (second_file);

if (!dex_await (dex_future_all (dex_ref (first), dex_ref (second), NULL), &error))
  return dex_future_new_for_error (g_steal_pointer (&error));

first_bytes = dex_await_boxed (g_steal_pointer (&first), NULL);
second_bytes = dex_await_boxed (g_steal_pointer (&second), NULL);
```

Both reads have succeeded before their values are retrieved. The extra
references are needed because `dex_future_all()` takes ownership of its
arguments, as does `dex_await_boxed()`.

Use `dex_future_all_race()` to reject on the first failure,
`dex_future_any()` for the first successful result, or `dex_future_first()`
for the first completion whether successful or failed. See
[Future Sets](terminology.html#future-sets) for their completion rules.

Use [Task Groups](task-groups.html) if set of work grows while work is running.

### Controlling Concurrency

Use a [class@Dex.Limiter] when many operations share a constrained resource.
Keep one limiter for that resource and submit each operation through it.
`dex_limiter_run()` acquires a permit, runs a fiber, and releases the permit
when the fiber completes.

```c
static DexFuture *
load_one_file (gpointer user_data)
{
  return dex_file_load_contents_bytes (G_FILE (user_data));
}
```

This fragment reads an array of `GFile` objects with at most eight active
reads. The task group tracks completion, including any errors.

```c
g_autoptr(DexLimiter) limiter = dex_limiter_new (8);
g_autoptr(DexTaskGroup) group = dex_task_group_new (DEX_TASK_GROUP_FLAGS_NONE);

for (guint i = 0; i < n_files; i++)
  dex_task_group_add (group,
                      dex_limiter_run (limiter,
                                       NULL,
                                       0,
                                       load_one_file,
                                       g_object_ref (files[i]), g_object_unref));

return dex_task_group_close (group);
```

Choose the limit for the resource and use separate limiters for unrelated
work.  The limit controls active operations so applications producing large
queues should also limit how much work they submit ahead of time.

This also provides a nice way to limit concurrent work of a certain type when
using a shared executor such as an application-wide DexThreadPool. 

See [Limiters](limiters.html) for permits and draining during shutdown,
and [Threads for Blocking APIs](threads.html) for blocking jobs.

### Handling Cancellation and Cleanup

Wrap a future with a timeout when the caller should stop waiting after a
specified duration. The wrapper takes ownership of the future and preserves
its result if it completes in time.

```c
g_autoptr(GBytes) bytes = NULL;
DexFuture *read;
GError *error = NULL;

read = dex_file_load_contents_bytes (file);
read = dex_future_with_timeout_seconds (read, 5);

if (!(bytes = dex_await_boxed (read, &error)))
  return dex_future_new_for_error (error);
```

If the timeout wins, the wrapper rejects with `DEX_ERROR_TIMED_OUT` and
discards its interest in the read. Cancellation propagates when no observers
remain.

Holding a reference alone does not keep work observed.

If work must continue after a caller stops waiting, disown a separate
reference before wrapping it. For example, `save_state()` below returns a
future for a save which must finish even if the caller times out.

```c
DexFuture *save = save_state (service);

dex_future_disown (dex_ref (save));

return dex_future_with_timeout_seconds (save, 5);
```

Give callbacks owned data and a destroy notify, as with `g_object_ref()` and
`g_object_unref()` in the examples above. Disowning does not extend the lifetime
of borrowed data or prevent explicit task group cancellation.

See [Cancellation Propagation](terminology.html#cancellation-propagation),
[Task Groups](task-groups.html), and [Deferred Work](deferred.html).

### Debugging Asynchronous Work

Name futures for the operations they represent. Static names must remain
valid for the lifetime of the future. String literals are ideal.

```c
DexFuture *future;

future = dex_file_load_contents_bytes (file);
dex_future_set_static_name (future, "load-configuration");

return future;
```

Build Libdex with `-Dsysprof=true` and record the application with
`sysprof-cli capture.syscap -- ./program`. The Marks section in Sysprof shows
future lifetimes, including names.

When investigating crashes, check ownership transfers first.
Awaiting, chaining, and variadic future-set constructors consume references.
Use `dex_ref()` to retain a future, or `g_steal_pointer()` to pass one from a
`g_autoptr()` variable. Libdex objects use `dex_unref()`, with
`DexAsyncResult` being a GObject exception necessary for integration.

See [Debugging](debugging.html) for tracing and fiber stack sizing.

## Advanced Topics

### Maintaining Long-Lived Workers and Streams

Use a [class@Dex.Channel] to hand values from a producer to a worker fiber.
Await the future returned by `dex_channel_send()` so the producer respects the
channel's capacity/backpressure. That future reports queue capacity, not
completion of the worker's processing.

This worker receives strings until the producer closes the send side.

```c
static DexFuture *
print_messages (gpointer user_data)
{
  DexChannel *channel = user_data;
  g_autoptr(GError) error = NULL;

  g_assert (DEX_IS_CHANNEL (channel));

  for (;;)
    {
      g_autofree char *message = NULL;

      if (!(message = dex_await_string (dex_channel_receive (channel), &error)))
        break;

      g_print ("%s\n", message);
    }

  /* Let producers know no new items may be delivered an reject items
   * already in queue.
   */
  dex_channel_close_receive (channel);

  if (g_error_matches (error, DEX_ERROR, DEX_ERROR_CHANNEL_CLOSED))
    return dex_future_new_true ();

  return dex_future_new_for_error (g_steal_pointer (&error));
}
```

The producer starts the worker, sends a message, then closes its side and
waits for the worker to exit.

```c
g_autoptr(DexChannel) channel = dex_channel_new (16);
g_autoptr(DexFuture) worker = NULL;
g_autoptr(GError) error = NULL;

/* spawn worker */
worker = dex_scheduler_spawn (NULL,
                              0,
                              print_messages,
                              dex_ref (channel),
                              dex_unref);

/* send work */
dex_await (dex_channel_send (channel, dex_future_new_for_string ("Hello")), &error);

/* close send side, worker will receive DEX_ERROR_CHANNEL_CLOSED after
 * exhausting the queue.
 */
dex_channel_close_send (channel);

/* Wait for worker to exit */
dex_await (g_steal_pointer (&worker), NULL);

if (error != NULL)
  return dex_future_new_for_error (g_steal_pointer (&error));

return dex_future_new_true ();
```

Closing the send side lets the consumer drain queued items before receiving
`DEX_ERROR_CHANNEL_CLOSED`. A worker stopping early should close the receive
side so producers are notified. This example sends only successful string
futures, so the channel-closed error can be used as end-of-stream.

See [Channels](channels.html) and [Task Groups](task-groups.html). For
[Asynchronous IO](aio.html), keep buffers alive until I/O completes, including
during worker shutdown.

### Avoiding Reference Cycles in Worker Fibers

If a service owns its worker future and the worker holds a strong reference
to the service, you have a reference cycle. The service stays alive while
the worker waits for the channel to close, and `dispose` never gets to
close it.

Give the worker its own reference to the channel and a `GWeakRef` to the
service. After receiving a message, use `g_weak_ref_get()` to acquire the
service for that iteration. Here `my_service_handle_message()` runs
synchronously, so the reference is released before the next await.

```c
typedef struct
{
  DexChannel *channel;
  GWeakRef service;
} WorkerData;

static void
worker_data_free (gpointer user_data)
{
  WorkerData *data = user_data;

  g_weak_ref_clear (&data->service);
  dex_unref (data->channel);
  g_free (data);
}

static DexFuture *
service_worker (gpointer user_data)
{
  WorkerData *data = user_data;
  g_autoptr(GError) error = NULL;

  for (;;)
    {
      g_autofree char *message = NULL;
      g_autoptr(MyService) service = NULL;

      if (!(message = dex_await_string (dex_channel_receive (data->channel), &error)))
        break;

      if (!(service = g_weak_ref_get (&data->service)))
        {
          dex_channel_close_receive (data->channel);
          return dex_future_new_true ();
        }

      my_service_handle_message (service, message);
    }

  dex_channel_close_receive (data->channel);
  return dex_future_new_true ();
}

static void
my_service_start_worker (MyService *self)
{
  WorkerData *data = g_new0 (WorkerData, 1);

  data->channel = dex_ref (self->channel);
  g_weak_ref_init (&data->service, self);

  self->worker = dex_scheduler_spawn (NULL, 0, service_worker,
                                      data, worker_data_free);
}

static void
my_service_dispose (GObject *object)
{
  MyService *self = MY_SERVICE (object);

  if (self->channel != NULL)
    dex_channel_close_receive (self->channel);

  dex_clear (&self->worker);
  dex_clear (&self->channel);

  G_OBJECT_CLASS (my_service_parent_class)->dispose (object);
}
```

Close the receive side in `dispose()` to wake the worker and discard queued
messages. To drain the queue, close the send side and await the worker from an
explicit shutdown method instead of using `dispose()`.

If processing a message needs to await, take a copy or reference to the data it
needs and release the service before awaiting. Holding the service across the
await can keep `dispose()` from running.

To share several fields, put them in a private refcounted struct. Here the
service and worker share a channel and a message prefix. The service keeps
the initial reference and gives the fiber its own.

```c
typedef struct
{
  DexChannel *channel;
  char *prefix;
} WorkerState;

static void
worker_state_clear (gpointer user_data)
{
  WorkerState *state = user_data;

  dex_unref (state->channel);
  g_free (state->prefix);
}

static void
worker_state_unref (gpointer user_data)
{
  g_atomic_rc_box_release_full (user_data, worker_state_clear);
}

static DexFuture *
print_prefixed_messages (gpointer user_data)
{
  WorkerState *state = user_data;
  g_autoptr(GError) error = NULL;

  for (;;)
    {
      g_autofree char *message = NULL;

      if (!(message = dex_await_string (dex_channel_receive (state->channel), &error)))
        break;

      g_print ("%s%s\n", state->prefix, message);
    }

  dex_channel_close_receive (state->channel);

  if (g_error_matches (error, DEX_ERROR, DEX_ERROR_CHANNEL_CLOSED))
    return dex_future_new_true ();

  return dex_future_new_for_error (g_steal_pointer (&error));
}

static void
my_service_start_worker (MyService  *self,
                         const char *prefix)
{
  self->state = g_atomic_rc_box_new0 (WorkerState);
  self->state->channel = dex_channel_new (16);
  self->state->prefix = g_strdup (prefix);
  self->worker = dex_scheduler_spawn (NULL, 0, print_prefixed_messages,
                                      g_atomic_rc_box_acquire (self->state),
                                      worker_state_unref);
}
```

In `dispose()`, close the channel and release the service's references.
The fiber's destroy notify releases its reference to the state.

```c
if (self->state != NULL)
  dex_channel_close_receive (self->state->channel);

dex_clear (&self->worker);
g_clear_pointer (&self->state, worker_state_unref);
```

Keep references back to the service weak, including in queued messages.
If you share mutable state across threads, synchronize access to it.

### Building IPC Clients and Services

Use the D-Bus wrappers for individual calls. This fiber connects to the
session bus and requests its list of names. The reply is a `GVariant` tuple
containing an array of strings.

```c
g_autoptr(GDBusConnection) connection = NULL;
g_autoptr(GVariant) reply = NULL;
g_autoptr(GError) error = NULL;

if (!(connection = dex_await_object (dex_bus_get (G_BUS_TYPE_SESSION), &error)))
  return dex_future_new_for_error (g_steal_pointer (&error));

reply = dex_await_variant (dex_dbus_connection_call (connection,
                                                     "org.freedesktop.DBus",
                                                     "/org/freedesktop/DBus",
                                                     "org.freedesktop.DBus",
                                                     "ListNames",
                                                     NULL,
                                                     G_VARIANT_TYPE ("(as)"),
                                                     G_DBUS_CALL_FLAGS_NONE,
                                                     5000),
  &error);

if (reply == NULL)
  return dex_future_new_for_error (g_steal_pointer (&error));

return dex_future_new_take_variant (g_steal_pointer (&reply));
```

For an application interface, use the `gdbus-codegen` extension to generate
future-based proxy methods and skeletons. Enable fiber dispatch on skeletons
whose handlers need to await work. Use generated signal monitors when signals
must be queued between reads.

See [D-Bus](dbus.html) for code generation and service dispatch.

### Parallelizing CPU Work Behind a Synchronous API

A synchronous entry point may split CPU work across a [class@Dex.ThreadPool]
and block until the workers finish. Each job should own its inputs and write
to separate output storage, or synchronize access to shared state.

Here `process_chunk()` is a thread callback returning a resolved or rejected
future. Each `chunks[i]` remains valid until the pool has drained. The pool is
already created and is dedicated to this operation.

```c
g_autoptr(DexTaskGroup) group = dex_task_group_new (DEX_TASK_GROUP_FLAGS_NONE);
g_autoptr(DexFuture) finished = NULL;
g_autoptr(DexFuture) drained = NULL;
g_autoptr(GError) work_error = NULL;
g_autoptr(GError) drain_error = NULL;

for (guint i = 0; i < n_chunks; i++)
  dex_task_group_add (group,
                      dex_thread_pool_submit (pool,
                                              "process-chunk",
                                              process_chunk,
                                              &chunks[i],
                                              NULL));

finished = dex_task_group_close (group);
drained = dex_thread_pool_close (pool, DEX_THREAD_POOL_SHUTDOWN_DRAIN);

dex_thread_wait_for (g_steal_pointer (&finished), &work_error);
dex_thread_wait_for (g_steal_pointer (&drained), &drain_error);

if (work_error != NULL)
  {
    g_propagate_error (error, g_steal_pointer (&work_error));
    return FALSE;
  }

if (drain_error != NULL)
  {
    g_propagate_error (error, g_steal_pointer (&drain_error));
    return FALSE;
  }

return TRUE;
```

Call this from a native thread without a Libdex scheduler.
`dex_thread_wait_for()` consumes the future and blocks that thread; it refuses
to block a scheduler thread. From a fiber, await instead.

If an existing synchronous API must block a scheduler thread,
`dex_thread_wait_for_unsafe()` permits it, but completion must not need any
work on the blocked thread. This includes callbacks used to propagate results.
See [Threads for Blocking APIs](threads.html) for that constraint and
[Deferred Work](deferred.html) for preparing jobs before submitting them.
