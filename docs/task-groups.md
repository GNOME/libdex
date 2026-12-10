Title: Task Groups

# Task Groups

`DexTaskGroup` provides a structured scope for related futures.

Task groups track existing [class@Dex.Future] instances as a synthetic scope.
The task group can track various futures and then be closed. If the task
group is cancelled, all tasks within the group are cancelled.

Task groups can contain other task groups because each group is also a
[class@Dex.Future].

## Core Rules

- Add futures explicitly with [method@Dex.TaskGroup.add].
- Call [method@Dex.TaskGroup.close] when no more futures should be added.
- Call [method@Dex.TaskGroup.cancel] to force cancellation of all tracked
  children.
- The group itself is a [class@Dex.Future] and can be awaited.

## Cancellation

Cancelling a task group requests cancellation of its children, including
children that have other observers. The group waits for them to finish before
it completes with a cancellation error.

Fibers receive the request at a suspension point and still run their cleanup
before their futures complete. A fiber's future keeps the result returned by
its function. Other futures may reject immediately when cancelled.

## Disowning Futures

[method@Dex.Future.disown] still means "do not cancel this work just because
observers disappeared."

It does not override task-group ownership. If a future is part of a task
group, the group may still cancel it directly.

That keeps the two concepts separate:

- `disown` is about observer interest.
- task groups are about structured ownership.

## Thread Default Groups

Task groups can be pushed as the thread-default group using
[method@Dex.TaskGroup.push_thread_default] and later restored with
[method@Dex.TaskGroup.pop_thread_default].

This is a convenience layer for callers of [method@Dex.TaskGroup.add].
You can pass `null` for the group and it will automatically use the
thread default.

## Example

```c
DexTaskGroup *group = dex_task_group_new ();
DexFuture *group_future;

dex_task_group_add (group, load_config ());
dex_task_group_add (group, refresh_cache ());

group_future = dex_task_group_close (group);

if (!dex_await_boolean (group_future, &error))
  ...
```
