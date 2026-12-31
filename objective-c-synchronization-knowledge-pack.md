# Dispatch and locking on Apple platforms: what is easy to get wrong

Checked 2026-08-06 against Apple's public headers. "Today" marks implementation behavior that nothing may depend on.

## Choosing

1. Give state one owner: a private serial queue, or one small invariant under `os_unfair_lock`.
2. C11 atomics only for values that are truly independent. Several fields that must agree need an owner or a lock.
3. Expensive or cancelable work goes to a bounded `NSOperationQueue`. It limits work; it does not protect state.
4. Hot hooks read an in-memory snapshot and return. Files, preferences, parsing and persistence happen elsewhere, in batches.

## Queues

- `dispatch_sync` and `dispatch_barrier_sync` ignore the queue's QoS and autorelease attributes and usually run on the
  caller's thread. `dispatch_async_and_wait` honors them, with the same deadlock risks.
- Serial queues that target one serial queue are one locking domain. A sync hop between them, or to the root, can deadlock.
- Build the target graph before activation (`dispatch_queue_create_with_target`). Retargeting an active queue that has
  dependents is undefined, and so is a cycle.
- Set QoS with `dispatch_queue_attr_make_with_qos_class`, not by targeting an old priority queue. An unset QoS is inherited.
- A barrier works only on your own concurrent queue and fences only that queue, not its siblings. Readers of low priority
  can hold up a writer of high priority; nothing boosts them.
- Per-work-item autorelease is per block: a long loop still needs its own `@autoreleasepool`.
- A serial queue is not a thread. Pass 0 for the flags of `dispatch_get_global_queue`.
- Today, serial queues without a QoS prefer overcommit threads and concurrent ones don't.

## Locks and atomics

- `os_unfair_lock`: not recursive, unlock on the same thread, don't copy or move it, and never loop on `trylock`, because
  that hides the waiter and defeats priority donation.
- `@synchronized(nil)` locks nothing. Use a private token that never changes.
- Wait for conditions in a `while` loop. A semaphore has no owner and donates no priority, so it is no mutex.
- `atomic` properties protect one accessor call, not read-modify-write and not the object behind the pointer. `volatile` is
  not synchronization.
- Never call out while holding a lock or on a small state queue: no `%orig`, callbacks, notifications, KVO setters, `copy`,
  `isEqual:`, `hash`, blocking I/O, or a release that may be the last.

## Sources, waits and files

- A dispatch source retains its queue. Close its descriptor or port only in the cancel handler. Events may be merged.
- Never wait synchronously for an operation in a hook: the host may hold locks you can't see.
- Mapped data is not a snapshot. `F_NOCACHE` slows repeated reads. `fcntl` and `flock` locks are advisory, between
  processes, and no memory barrier.
- Passing Thread Sanitizer says nothing about deadlock, starvation or reentrancy.
