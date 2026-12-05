Title: Terminology

# Futures

A future represents a value or error that may become available later.

Programmers often use the words "future" and "promise" interchangeably.
In Libdex, [class@Dex.Future] is the common abstraction, and a
[class@Dex.Promise] is one type of future.

A future has one of three states:

- [enum@Dex.FutureStatus.pending] means its outcome is not available yet.
- [enum@Dex.FutureStatus.resolved] means it completed successfully with a value.
- [enum@Dex.FutureStatus.rejected] means it completed with a
  [struct@GLib.Error].

**Completed** means either resolved or rejected. A future's outcome does not
change after completion.

## Observation and Activation

To **observe** a future is to express interest in its outcome. Awaiting it,
attaching a `then`, `catch`, or `finally` block, and adding it to a future set
all observe it. Taking a reference or querying its status does not. Observation
is separate from completion: an observed future may still be pending.

**Awaiting** observes a future and, if it is pending, suspends the current fiber
until it completes. Calling [method@Dex.Future.get_value] only reads an outcome that is
already available; it does not wait or observe.

**Activation** is the start of work prepared by a lazy future. Creating a
[class@Dex.Deferred] prepares work without starting it. Its first observation
activates it, and later observers share the same operation. Other futures may
start work when they are created or submitted, before anyone observes them.

For example, calling [ctor@Dex.Future.then] observes its input immediately,
even if nobody observes the returned block. Creating a
[ctor@Dex.Future.then_future] continuation observes neither input yet;
observing the continuation activates its prerequisite, and it observes the
second future only after the prerequisite resolves. The corresponding
`catch_future` and `finally_future` constructors follow the same lazy pattern
for rejection and completion. See [Deferred Work](deferred.html) for the full
observation rules.

## Dependencies and Work

A **prerequisite** is a future whose outcome another operation needs first.
That waiting operation is its **dependent**. For example, in
`dex_future_then (prerequisite, ...)`, the returned block depends on
`prerequisite`. In a dependency graph, the graph observes a dependent operation
only after its prerequisites resolve. See [Dependency Graphs](graphs.html) for
ordering and failure behavior.

**Creation** makes a future available to pass around. **Submission** queues
work to run, as with [method@Dex.ThreadPool.submit]. These are distinct from
observation: [ctor@Dex.Deferred.new_on_thread_pool] creates a future now but
submits its work only when observed. The chosen scheduler or pool determines
where work runs; observing from another thread does not move it.

# Promises and More

A promise is a type of future that allows the creator to set the resolved value or error.
This is a common type of future to use when you are integrating with things that are not yet integrated with Libdex.

Other types of futures also exist.

```c
/* resolve to "true" */
DexPromise *good = dex_promise_new ();
dex_promise_resolve_boolean (good, TRUE);

/* reject with error */
DexPromise *bad = dex_promise_new ();
dex_promise_reject (bad,
                    g_error_new (G_IO_ERROR,
                                 G_IO_ERROR_FAILED,
                                 "Failed"));
```

## Static Futures

Sometimes you already know the result of a future upfront.
The [class@Dex.StaticFuture] is used in this case.
Various constructors for [class@Dex.Future] will help you create one.

For example, [ctor@Dex.Future.new_take_object] will create a static future for a [class@GObject.Object]-derived instance.

```c
DexFuture *future = dex_future_new_for_int (123);
```

## Blocks

One of the most commonly used types of futures in Libdex is a [class@Dex.Block].

a [class@Dex.Block] is a callback that is run to process the result of a future.
The block itself is also a future meaning that you can chain these blocks together into robust processing groups.

### "Then" Blocks

The first type of block is a "then" block which is created using [ctor@Dex.Future.then].
These blocks will only be run if the dependent future resolves with a value.
Otherwise, the rejection of the dependent future is propagated to the block.
This example expects an integer result and returns a future for the next integer.

```c
static DexFuture *
further_processing (DexFuture *future,
                    gpointer   user_data)
{
  const GValue *value = dex_future_get_value (future, NULL);

  g_assert (G_VALUE_HOLDS_INT (value));

  return dex_future_new_for_int (g_value_get_int (value) + 1);
}
```

### "Catch" Blocks

Since some futures may fail, there is value in being able to "catch" the failure and resolve it.
Use [ctor@Dex.Future.catch] to handle the result of a rejected future and resolve or reject it further.

```c
static DexFuture *
catch_rejection (DexFuture *future,
                 gpointer   user_data)
{
  g_autoptr(GError) error = NULL;

  dex_future_get_value (future, &error);

  if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
    return dex_future_new_true ();

  return dex_ref (future);
}
```

### "Finally" Blocks

There may be times when you want to handle completion of a future whether it resolved or rejected.
For this case, use a "finally" block by calling [ctor@Dex.Future.finally].

### Infinite Loops

If you find you have a case where you want a [class@Dex.Block] to loop indefinitely, you can use the "_loop" variants of the block APIs.

See [ctor@Dex.Future.then_loop], [ctor@Dex.Future.catch_loop], or [ctor@Dex.Future.finally_loop].
This is generally useful when your block's callback will begin the next stage of work as the result of the callback.

## Future Sets

A [class@Dex.FutureSet] is a type of future that contains the result of multiple futures.
This is an extremely useful construct because it allows you to do work concurrently and then process the results in a sort of "reduce" phase.

For example, you could make a request to a database, cache server, and a timeout and process the first that completes.

Choose a set by which completion should decide its outcome:

| Constructor | Completion and result |
| --- | --- |
| [ctor@Dex.Future.all] | Waits for every input; resolves to `TRUE` if all resolve, or rejects if any rejected. |
| [ctor@Dex.Future.all_race] | Resolves to `TRUE` when all resolve, or rejects as soon as one rejects. |
| [ctor@Dex.Future.any] | Resolves with the first successful result; rejects if every input rejects. |
| [ctor@Dex.Future.first] | Completes with the first input to resolve or reject. |

For an empty set, `all` and `all_race` resolve to `TRUE` with zero sub futures.
`any` and `first` reject with `DEX_ERROR_NO_RESULT`.

Creating a set observes its inputs. A racing set may skip an unobserved lazy
input if another input has already determined the result.

```c
/* Either timeout or propagate result of cache/db query */
return dex_future_first (dex_timeout_new_seconds (60),
                         dex_future_any (query_db_server (),
                                         query_cache_server (),
                                         NULL),
                         NULL);
```

Use [ctor@Dex.Future.select] to get one child's result after the set resolves.
Positions follow the order of the futures passed to the set constructor:

```c
DexFuture *result = dex_future_select (dex_future_all (first, second, third, NULL), 2);
```

This waits for the set to resolve, then provides the result of `third`, regardless
of completion order. If the set rejects, its error is propagated. The selector
takes ownership of the set and can be created on a thread without a scheduler.
If a racing set has already discarded the selected future and that future is
still pending when observed, the selector rejects with `G_IO_ERROR_CANCELLED`.

## Cancellable

Many programmers who use GTK and GIO are familiar with [class@Gio.Cancellable].
Libdex has something similar in the form of [class@Dex.Cancellable].
However, in the Libdex case, [class@Dex.Cancellable] is a future.

It allows for convenient grouping with other futures to perform cancellation when the [method@Dex.Cancellable.cancel] method is called.

It can also integrate with [class@Gio.Cancellable] when created using [ctor@Dex.Cancellable.new_from_cancellable].

A [class@Dex.Cancellable] will only ever reject.

```c
DexFuture *future = dex_cancellable_new ();

dex_cancellable_cancel (DEX_CANCELLABLE (future));
```

## Timeouts

A timeout may be represented as a future.
In this case, the timeout will reject after a time period has passed.

A [class@Dex.Timeout] will only ever reject.

This future is implemented on top of [struct@GLib.MainContext] via API like `g_timeout_add()`.

```c
DexFuture *future = dex_timeout_new_seconds (60);
```

If you want to bound another future with a timeout, prefer the timeout wrapper
constructors. They pass through the wrapped future's resolved value or
rejection when it completes first, and reject with
[error@Dex.Error.TIMED_OUT] when the timeout wins.

```c
DexFuture *future = dex_future_with_timeout_seconds (query_db_server (), 60);
```

The wrapped future is discarded when the timeout wins. If the underlying work
must continue independently, keep and disown a separate reference before
wrapping or keep that work separate from the timeout-bound result.

Since: 1.2

## Unix Signals

Libdex can represent unix signals as a future.
That is to say that the future will resolve to an integer of the signal number when that signal has been raised.

This is implemented using [func@GLibUnix@signal_source_new] and comes with all the same restrictions.

## Delayed

Sometimes you may run into a case where you want to gate the result of a future until a specific moment.

For this case, [class@Dex.Delayed] allows you to wrap another future and decide when to "uncork" the result.

```c
DexFuture *delayed = dex_delayed_new (dex_future_new_true ());

dex_delayed_release (DEX_DELAYED (delayed));
```

## Fibers

Another type of future is a "fiber".

More care will be spent on fibers later on but suffice to say that the result of a fiber is easily consumable as a future via [class@Dex.Fiber].

```c
DexFuture *future = dex_scheduler_spawn (NULL, 0, my_fiber, state, state_free);
```

## Coroutines

Another type of future is a stackless "coroutine", [class@Dex.Coroutine].

Use [method@Dex.Scheduler.spawn_coroutine] to create a coroutine for work that is
mostly waiting on other futures.

The coroutine function receives a [struct@Dex.CoroutineContext] and must use
the `DEX_COROUTINE_BEGIN` / `DEX_COROUTINE_END` pair together with
`DEX_COROUTINE_SUSPEND_*` macros to yield and resume across waits.

Coroutines are often useful for lower-overhead state-machine style async code.
See [Coroutines](coroutines.html) for practical guidance.

# Cancellation Propagation

Futures within your application will inevitably depend on other futures.

If all observers of a future are discarded, it has an opportunity to cancel
itself. This can propagate through a chain of dependent futures. Merely keeping
a reference does not count as observing a deferred future.

You can use [method@Dex.Future.disown] to ensure that a future will continue to be run even if the dependent futures are released.

# Schedulers

Libdex requires much processing that needs to be done on the main loop of a thread.
This is generally handled by a [class@Dex.Scheduler].

The main thread of an application has the default scheduler which is a [class@Dex.MainScheduler].

Libdex also has a managed thread pool of schedulers via the [class@Dex.ThreadPoolScheduler].

Schedulers manage short tasks, executing [class@Dex.Block] when they are ready, finalizing objects on their owning thread, and running fibers.

Schedulers integrate with the current threads [struct@GLib.MainContext] via `GSource` making it easy to use Libdex with GTK and Clutter-based applications.

# Channels

Channels are a higher-level construct built on futures that allow passing work between producers and consumers.
They are akin to Go channels in that they have a read and a write side.
However, they are much more focused on integrating well with [class@Dex.Future].
