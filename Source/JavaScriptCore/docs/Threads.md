# Shared-memory threads

With `--useJSThreads`, `new Thread(fn)` runs `fn` on another core, in the same realm and on the same objects. There is no
global interpreter lock. JavaScript runs in the interpreter or as ahead-of-time compiled code: the option turns the
JavaScript JIT tiers off, and with them their inline caches. The JITs of regular expressions and of WebAssembly stay on.

The engine is large and was written for one thread. The design is chosen so that code which knows nothing about threads is
right by default, and so that the places which do have to know can be found by assertions, without a race having to happen.

## The API

`JSTests/threads/api-*.js` test it. To run all of that directory: `run-jsc-stress-tests --jsc <jsc> JSTests/threads.yaml`.

- **`Thread`.** It ends when its function has returned, a plain promise that it returned has settled, and its event loop has nothing left. `ThreadScheduler::Client` is how an
  embedder supplies that loop. What the function throws, or rejects with, is for whoever joins. The failure also posts a check to the
  event loop of the thread that started it, or of the root if that one has ended. If nobody has called `join()` or `asyncJoin()` by then,
  it is an uncaught exception of the root VM (`ThreadScheduler::threadDidFail()`), which waits for the root's event loop.
  Until then the monitor has the root look at it four times a second, also inside a wait (`lookAtFailuresIfAsked()`). If no Thread can run,
  the root prints a warning. That runs no JavaScript and reads only the name, the message and the stack.
  It also does so for a Thread that has not ended five seconds after it failed, joined or not (`watchUnfinishedFailure()`).
  `new Thread` throws a `RangeError` if there can be no carrier at all.
- **Waiting.** A blocking wait is `ThreadParker::park()`, and a termination interrupts it. An asynchronous one is a `ThreadWaiter`,
  in the mailbox or with a `DeferredWorkTimer` ticket of the thread that asked, so it keeps that thread alive and settles there.
- **`Lock`.** `asyncHold()` takes the lock in a task of its own thread, never on behalf of a thread that is busy or blocked.
  `asyncHold(fn)` keeps it until what `fn` returns has settled. A waiter that has been losing for a millisecond gets the next turn.
  `hold()` throws while an `asyncHold()` of the same thread has the lock, and only that thread can give it up in a `Condition`.
  A thread that keeps colliding with others stays away for longer each time, up to 16 microseconds (`backOff()`).
- **`Atomics` on a property** load and store under the object's lock. Where plain stores do not take that lock (global variables,
  the slots of compiled objects), the store is a compare-and-swap. A filled slot in the cell of a compiled object needs no lock at all.
  No read of a property by `Atomics` passes the thread's earlier stores: it has a fence in front of it, unless it is part of a swap or under a lock that every store takes. A compiled `load()` of a typed array has one too.
  As the language allows, a `wait()` on a typed array that finds another value can pass an earlier plain store, and on ARM64 so can a `compareExchange()` that fails there. A later plain load can pass any change.
  A `compareExchange()` that fails takes no lock only for a filled slot in the cell of a compiled object and, with the JITs, for a slot in the cell of a plain object, and not if that holds a string or a BigInt. It locks for
  any other slot, an element, a dictionary, a prototype, `globalThis`, a function, and a compiled object whose slots move under the lock or that no code stores to as a shared one.
  Compiled code uses a slot that needs no lock in line if the name is a constant (`SynchronizationEmitter`), and backs off when it loses a compare-and-swap
  to a race. Otherwise a stub finds the slot in a table of the thread (`OwnershipWords::atomicFields`).
  They refuse a proxy. On a global object that has a `contextifiedObject()` they lock both, in that order, and use the property and the waiters
  of the second, or of its target if it is a proxy without a trap that they would call. The global object has a copy, which they update under those locks.
  No code of the program runs between their read and their last store. So a property that only the global object has is defined on the other, not assigned,
  with the other threads stopped. And an exchange throws if the property would convert an object, as the `length` of an array does.
  It also throws if the object only forwards to another, whose lock it does not have. A stop lets go of the locks too, so a store that needs one compares again inside it.
- **`Thread.restrict`** makes the object exotic, with a method table that checks the thread. So it covers what a `Proxy` would
  see, and not private fields or internal slots. A proxy gets a restricted handler instead. It refuses functions and typed arrays,
  which are used without their method table, and classes whose casts compare the `ClassInfo`, as those of most host objects do. A restricted
  object counts as having indexed accessors, so restricting one that is already a prototype means `haveABadTime()`.
  Another thread's access that is under way during the call can still finish, and see or change what the owner has stored since. One that begins after the call has returned throws, except as noted below for the `length` of an array in compiled code.
- **Termination.** An embedder that stops the root VM calls `ThreadScheduler::terminateThreads()`. The watchdog and the VM's
  destructor do. A time limit (`VM::cancelTermination()`) concerns one thread, and cannot withdraw it.

## Scheduling

Outside of this section and the one above, "thread" means a carrier.

| | What it is | Made when |
| --- | --- | --- |
| `JSThread` | A cell, and a slot in the `UnstartedThreads` of its starter's carrier | `new Thread` |
| `ThreadFiber` | Frames that can be parked. Only some can leave their carrier ("Moving Threads") | A carrier takes a Thread |
| `ThreadCarrier` | A VM and its native thread | A Thread waits and no carrier is empty |

- **Starting.** `join()` calls a Thread that has not started, on the joiner's stack. Other carriers steal from a queue that has not been empty for
  `jsThreadStealDelay`. The root's carrier runs no Thread.
- **Spreading.** Threads that block at once may all have work later, and not all can move then. So a carrier with a blocked Thread takes another only
  when there are `jsThreadCarriers`, and if no idle one has far fewer.
- **Waiting.** A carrier watches its inbox for 5 µs before it is idle. A joiner that cannot run its Threads invites another carrier to take them at once.
- **Cores.** While none is free, a sleeping carrier is not woken until its waker runs out of work, for 500 µs, or at worst until the monitor's next look.
  On Linux a carrier that finds itself on the core of another moves, by narrowing its affinity for a moment (`useJSThreadCoreChanges`). Never under a seccomp filter.
- **Stacks.** Each fiber has addresses of its own, and about 128 of a carrier have their pages. The frames of the others are copied away, and come back to the same
  address. A fiber is *pinned*, and never copied, if native code has entered the VM on it without a `MovableCallScope`. A stack has a guard while it has its pages (before Linux 6.13,
  only 8192 beyond the first 64 of each carrier). A collection scans a fiber if it is full or the fiber has run since it was last scanned.
  The heap knows a `MarkedArgumentBuffer` by its address, so those in copied frames leave its list, and their values are scanned with the fiber (`setBuffersAside()`).
  Whatever changes what is scanned with a fiber that is not running has to call `willNeedScan()`.
  Under a limit on the address space or on data, `new Thread` maps the stack in advance, or throws `RangeError`.
  With `BUSE(HARDENED_MALLOC)` stacks and carriers have to fit in `MimallocDomains::room()`, which is a sixteenth of the limit or more below what the system allows.
  If there turns out to be no memory for a stack, a Thread that has not started fails with `RangeError`. One that has started shares a stack, or else waits and tries again every 10 ms.
  **That wait has no end**, not even by termination, which needs the stack too. If the Threads that have the stacks are waiting for this one, they deadlock.
  `jsThreadStacksUnderLimit` and `jsThreadStacksBeforeFailure` bring about the two cases on any system.
- **State.** What a Thread has in the VM stays there until another Thread needs the VM (`setThreadAside()`). A new member of the VM, of the `Instance` or of the
  embedder that describes a call on the stack, or that compiled code keeps across a poll, has to be added to `setRareStateAside()`,
  and to `assertIsAtRest()`, which checks both sides of every switch in a build with assertions.
- **Turns.** After its function, a Thread runs its microtasks and the tasks of its `ThreadMailbox`. Between two turns it has no frames.
- **Event loops.** A Thread that changes `Client::state()`, by a timer or by I/O, claims an event loop, which the client puts in the VM whenever that Thread runs.
  The loop parks in `waitForEvents()`, and one native thread watches the descriptors of all. Up to `jsThreadCarriers` Threads that are alone on their carrier
  block on their descriptor themselves, and keep the carrier. The shell has one loop for all Threads of a VM, and the first runs the callbacks of the others.
- **Owners.** A heap only tells the VM of a cell. An embedder that has to know the Thread has it put behind the cells of its own subspaces (`stampCells()`).
  For a task whose Thread has ended it asks for a new one on the same VM (`requestThread()`).
- **System calls** that can wait for another Thread are made by a helper if the carrier has other Threads (`tryRunElsewhere()`).
  On Linux any read, write, open or close of a pipe can, since a blocked `splice()` holds its mutex. For a call that is likely to be brief the carrier waits, and in a burst of them both sides spin.
  It waits for a second if the Thread `holdsForeignLock()`, or if thousands are parked in the same `Lane` and it has no started Thread to run.
  Bun prints uncaught errors and some of its own warnings from the carrier. If a helper did, the other Threads could write into an error, or exit ahead of it, while the reader is slow.
  A helper has no reference to the `VMGroup`, or it could be the one that destroys it, at any time after the VMs. `destroyThreads()` waits until each has returned from the `unpark()` of its Thread.
  Streams, the shell and `Bun.serve()` read pipes on the carrier: a helper makes that take half as long again. Bun also opens a FIFO there if that is done without blocking (streams, `Bun.write()`,
  a `FileSink`, `Bun.serve()`), and closes one there in the shell and for `closeSync()`.
- **FFI.** With its first call a Thread reserves its carrier, out of the same number as those that block on their descriptor. One that cannot, or that shares its carrier,
  gets a helper for the rest of its life, which makes its calls and hands the callbacks back (`FFI::CallsOfThread`). A call that takes or returns a `JSValue` needs the VM,
  so the carrier makes it, with its own `errno` and thread-local variables. While a Thread that is alone on its carrier is in a native call, `requestThread()` waits for that to return.
  A call keeps the carrier if it is given WebAssembly memory that moves when it grows, which is any that is neither shared nor a fast memory.
- **The monitor** is a thread without a VM. It makes carriers, also in place of those that are in their event loop or in a `BlockingScope`, and ends timed waits.
  It preempts, at a poll of JavaScript or WebAssembly code, a Thread that has kept another of its carrier waiting for `jsThreadTimeSlice`. It starts Threads that have
  waited long although every core is busy, first on spare carriers.
  It looks every 2 ms while Threads run, but *dozes* once Threads are kept apart and for 10 ms none has been started, queued, on offer or sharing a carrier. It then looks every 50 ms, or 100 if all have run for long, and an idle carrier ends its timed wait by itself.
  New work ends the doze. So does the last Thread to end or become dormant, and one that is woken while cores are short or carriers are many.
  What only the monitor notices can take one or two such looks longer: a deadlock, a long run, and that a carrier has been idle for long enough to sweep. The doze also ends once Threads have seemed to be in a deadlock for 50 ms while the root is not blocked.
  A carrier that blocks during a doze is replaced about 1 ms later than otherwise. With every core busy, a Thread that works and then sleeps can wake a few milliseconds late, like a native thread.

### Moving Threads

Compiled code only (`ThreadMigration.cpp`, with `useJSThreadMigration=1`, see [Platforms](#platforms)), and not under a limit on memory or once carriers can be of several realms. A Thread that cannot move stays, which is always correct.

- **Where.** In `join()`, `Condition.prototype.wait()`, an inlined `hold()`, and `Atomics.wait()` on a property without a timeout. These park in a `ThreadWait`, which has
  no frame of C++. All frames from there to the Thread's function have to be of compiled functions that do not suspend. A preempted Thread cannot move, nor one that `join()` is running.
- **To another VM.** In a program with threads, what belongs to one VM is loaded again behind each call. `frameMayChangeVM()` checks the finished procedure for that.
  So a move only changes the `Instance` register, the adapter's frame and the `VMEntryRecord`. The function returns to `returnFromMovedFunction()`.
- **To another stack.** If no frame uses its own address as a value (`frameMayChangeAddress()`), a parked Thread is only a copy of its frames and has no stack.
  `attachFrames()` adjusts the frame pointers and the `CompiledHold`s. Any other Thread takes its stack along, which goes back to the lender afterwards.
  So does one with a frame of more than 4096 live values on ARM64 (`baseOfFarWords()`).
- **What keeps a Thread.** A mailbox or an event loop, a promise made in the current turn, and `keepCurrentThreadOnVM()`. **Whatever makes an object that only
  one VM can use has to call that.** So does what goes by the native thread: FFI, priorities, its CPU time.
- **Caches.** An object that only one Thread uses can now be changed from two VMs. A cache or a count of the VM that relies on seeing each change has to be reset in `changeVM()`.
- **Stealing.** Only its own carrier lets go of a fiber (`tryLetGoOf()`). It does so for the next 256 once an idle worker has
  seen one wait. A released fiber is woken onto its last carrier, and another claims it only while that is busy. A trap is the last resort, because it changes the protection of a page.
- **Following.** A Thread that runs briefly, and that another carrier keeps waking, goes there. Each time it is stolen it waits twice as long before it does so again.

`jsThreadsMoveAtEveryWait` is for tests, and `logJSThreadScheduler` counts the moves.

### Keeping Threads apart

Nothing can take a VM away from native code, and any call can be long: a search, `JSON.parse()`, a key derivation. So while there are at most `jsThreadsKeptApart`
Threads, started or not, none is left where only one carrier can run it, unless that runs no other.

- A carrier whose Thread waits and cannot move is *private* until that ends or can move again. It only runs what the Thread joins, and passes its offers on.
- A Thread that can move is released before another runs, so any carrier can claim it.
- Nobody is preempted for an offer or a new Thread. Those get a further carrier when they are overdue, unless there is an empty one for each. A carrier that has run one Thread for 100 ms counts as stuck.
- A carrier that has not run out of work for 5 time slices is *engrossed*: it may end Threads all the time, but looks at no other queue. If no core is free and no carrier is about to look, a Thread is
  *stranded* in the queue of the root, or of a carrier that is idle, stuck, reserved or given to an event loop. One such Thread at a time starts all the same, however new. That stops while as many private carriers as there
  are cores run without being engrossed. With more engrossed carriers than cores, all must have been so for 50 slices. The queue of a running carrier counts once it has not been empty for that long.

A private carrier is replaced at once, unless its last wait was in `Lock.prototype.hold()` and another carrier of the pool is running. The next Thread would probably join that queue, so then the pool
only grows for overdue Threads, and for stranded ones until there is a carrier per core behind a `Lock`. The time for which that keeps Threads from starting is added up, and forgotten at a tenth of the speed while no carrier is behind a `Lock`. At 200 ms the pool grows freely until all is forgotten.

A carrier costs about 0.4 MB and 0.6 ms, and never ends. Once the last of the list has had no Thread for 50 ms, the empty extra ones at its end are left out of surveys (`carriersInUse()`).
Threads that came to share one while there were more go on doing so. An heir shares the VM of the Thread that it stands for.
The default is lower where memory, descriptors or native threads are scarce (`numberOfAffordableCarriers()`). It is off under a limit on memory, and for good
once a carrier could not be made or as many have been terminated. A long native call is still a straggler for whoever stops the threads.

### Backlogs

With the JIT, a queue of Threads that compute and end is fastest on one VM per core. Each further one has to warm up, and each Thread that has started keeps its data alive.
There is a *backlog* while more Threads are unstarted than there are cores, some VM has copied 50 functions, and only one carrier is starting Threads: if that changes twice in 300 ms, there is none for as long.
That holds whether or not Threads are kept apart.

Waiting in that queue is bad for a request, so there is no backlog during *steady input* (`Client::versionOfInput()`). Each look of the monitor that finds new input, after one that found a queue or while the input is steady, adds 100 ms to a level
that drains in real time and holds a second at most. Above 400 ms the input is steady, and it counts as that until the Threads from that time have left their starter's queue, which may be for that of a thief. In Bun, input is data or a connection on any socket, or data from a streamed pipe or terminal.
So is a signal, or an event of a file watcher, after a second without any. Reads through `node:fs` do not count, nor does the output of a child process. An embedder that cannot tell has no backlogs (`Client::mayAnswerRequests()`).
How Threads are started would not tell: a bundler starts one whenever it has read a file, as a server does for each request.

- **Credit.** Any other carrier *works off* the backlog while it runs and has credit. Each function that it copies in a Thread's first second adds a time slice, up to 100 ms. Taking the next Thread, after one has ended
  or as the backlog begins, sets it to a slice for each copy of the fullest VM, up to 300 ms. A Thread that spins until another has started earns none.
- Such a carrier is neither stuck for running long nor engrossed. While there is one for each core and nothing is on offer, no Thread is overdue. One that blocks is replaced as ever.
  It takes more if Threads do not end: one for each carrier that is out of credit and has ended no Thread during the backlog, less one for each Thread that has ended.
- What is queued on a carrier that neither is the starter nor works off the backlog is *left behind*. Thieves prefer it, and it still becomes overdue, after a second and one at a time.
- The first 16 Threads that are started after some input, or in a timer's turn, are *urgent* if the first finds a queue, which holds up to 128 such. They get three of four turns on the carriers that run anyway, and at most three pass the oldest of their queue. If none has been taken for 20 ms, the first is overdue,
  unless more than 64 wait or no other is ahead. They go first for as long again as the backlog has lasted, up to two seconds.
- What is started behind those 16, until the next such event or an empty queue, is the event's *remainder*. A carrier gives half of its time to one remainder after another, a new one first, and half to the older Threads, with which a new carrier begins.
  So a request waits in proportion to its own work, not to the length of the queue. If there are too many Threads to keep apart, its long ones can still take every core: on one, two of 6 s keep its short ones waiting for 12. A remainder is never overdue, since it may be a whole build. Each of its Threads costs about 0.1 µs more.

Any other Thread waits for all that are ahead of it. A request that awaits something waits for those that others start meanwhile. Each of those that never ends takes a core's turn for its warm-up and up to 300 ms.
Threads that each take longer than that still get a VM each, and so may those of several starters.

What loses by it is a rare request to an overloaded process, and a Thread behind others that never end.

| What waits | Without backlogs | With |
| --- | --- | --- |
| A rare Fastify request that starts 20 Threads behind 256 jobs: the median, and the slowest | 29 ms, 1.6 s | 60 ms, 0.8 s |
| A rare request beside 8 long ones, in the first 5 s of load | 0.1 s | 0.3 s |
| The last of 64 busy Threads that never end, on one core, and on four | 1.1 s, 0.4 s | 1.7 s, 1 s |
| The same while a timer keeps starting Threads that do end | 0.9 s, 0.6 s | 7 s, 3 s |
| 64 Threads of a timer that spin until 300 older jobs have run, on one core, and on four | 2.1 s, 0.7 s | 11 s, 8 s |
| The same with `Atomics.wait()` | 2.1 s, 0.6 s | 2.1 s, 0.6 s |
| 64 Threads of which every other ends at once and the rest spin at a barrier, on one core, and on four | 0.8 s, 0.6 s | 8.4 s, 2 s |
| The same with `Atomics.wait()` | 60 ms, 19 ms | 74 ms, 22 ms |
| A request that starts 64 Threads behind 32 that run Prettier, on one core, and on four | 0.1 s, 16 ms | 0.9 s, 0.2 s |
| The last of those 32 if none ends, as in a race that it wins, on one core, and on four | 0.3 s, 0.2 s | 3.1 s, 1.7 s |
| The last of 16 Threads that keep calling functions that are new to their VM, on four cores | 0.1 s | 2.3 s |

A request that starts 64 Threads every 70 ms behind two batches at a time has a median of 0.5 s instead of 0.2 s after the first 5 s. That varies widely between runs.
If it comes every 100 or 300 ms, the slowest can take several seconds, and on a busy machine so can most of those in the first 5 s. The batches end sooner in return.

Spinning Threads that pass those they wait for take the cores from them. The table does not show the worst case: with just 16, all urgent, 2 s of work take 30 s on one core. If only the remainder of those 64 spins, all takes 15 s on one core and 3.6 s on four. `Atomics.wait()` does not have this cost.
It is the same after any input as in a timer, so also in the listener of a signal or a file watcher. To give a remainder no turn while it kept half of the cores busy helped, but two long Threads then held back the rest of their request on four cores too.

Beside 32 long requests the second row takes up to 1.2 s. A short Thread that neither input nor a timer has started can wait for seconds. A limit of 1 to 3 s on every wait made a build on one core twice as slow.
A build during steady input is as slow as without backlogs, and input every 300 ms can double its time and memory on one core. A queue that a timer refills gets further VMs until its first Threads have all started: 8 on one core, for a queue of 24.

The JIT can also make short requests to an overloaded server wait longer. Outside a backlog, `watch()` replaces a carrier once one Thread has run for 100 ms. Jobs that end just before that get no further carriers, so others queue behind them.
With Fastify on four cores and 32 long requests at a time, the median of a short one was 323 ms, and 80 ms if the long ones did more work. A lower limit only moves the case to shorter jobs.

### What Threads of one carrier still share

Otherwise Threads share a carrier when more than `jsThreadCarriers` are blocked, when twice as many compute, or when `join()` runs one.
To test code against that: `--jsThreadCarriers=1 --jsThreadSpareCarriers=0 --jsThreadTimeSlice=50 --jsThreadsPreemptAtPolls=1000`.

- In the shell, a Thread that uses the event loop can use the WebAssembly objects of all Threads of its carrier, whose callbacks it may have to run.
- A task for the thread that made a cell goes to any event loop of that cell's VM, unless the embedder has noted the Thread. If none is waiting, a Thread is requested for it.
  That is put off while the carrier is reserved or dedicated, has more than 64 Threads or only one that computes, or has one that is in a turn after its function has returned.
- An unhandled rejection waits for a Thread that may have made the promise in its current turn (`PromisesOfTurns`). That can be one that has not, and
  that is blocked for good. The rejection of an older promise is reported by any Thread of its VM.
  If `join()` returns a rejected promise that a Thread made, the joiner reports it and waits for nobody (`Client::didJoinRejectedPromise()`).
- Native code that neither parks nor polls keeps the others waiting: one search of a regular expression, or an FFI call that is given a `JSValue` or WebAssembly memory that can move.
  If it waits for one of them, it waits in vain. So a Thread that `holdsForeignLock()` is only preempted after a second. In Bun that is one in a transaction,
  where the busy handler of SQLite cannot park: with the library of macOS, after `ATTACH` or with an extension.
- A Thread that waits under `DeferGC` keeps collections deferred for whichever runs next, though that one can still be preempted. So a wait for a `ModuleClaim`
  of another carrier does not switch then, for up to 50 ms. It cannot hold out for good, because the owner may need a Thread of this carrier.
  Meanwhile the carrier counts as running, which can delay a new Thread.
  After a switch, the other Threads of the carrier cannot overrule the deferral: a synchronous collection is only requested, and a heap snapshot waits, and throws after 3 s.
- With `jsThreadStacksPerCarrier`, or when no other stack can be had for a later turn, fibers take turns on the same addresses. One whose frames have been copied
  cannot go on while a pinned one is there. If that one is waiting for it, they deadlock.

### Platforms

`runtime/ThreadPlatform.h` has what the scheduler needs of the processor and the system. A build without `ENABLE(AOT)` has no threads.

| | Linux | Android | macOS, FreeBSD | Windows |
| --- | --- | --- | --- | --- |
| Parked event loops are watched by | one epoll | one epoll | one kqueue | the client (`tryWatch()`) |
| Fence on other threads | `membarrier()` | `membarrier()`, from Android 10 | macOS reads their registers. FreeBSD has `membarrier()`, from 14.1 | `FlushProcessWriteBuffers()` |
| The monitor dozes | yes | yes | yes | no |
| Moving Threads, without ThreadSanitizer | unless return addresses are signed | yes | yes | yes |

- macOS has no call that fences a process. `thread_get_register_pointer_values()` takes one thread off its core, which is what .NET uses for that. It costs a call for each thread, so
  [owners](#owners) make it only for the native threads of the VMs concerned. An answer at a poll would not do, since the owner may be in native code, or waiting for a lock of the thread that asks.
- A switch saves the callee-saved registers and nothing else, so the Threads of a carrier share the floating-point mode. Unwinding ends at the first frame of a stack.
- Where return addresses are signed, so is the saved one, with the stack pointer. Frames that come back to the same address stay valid. Frames that moved would not.
- AddressSanitizer is told of each switch, and frames lose their red zones when they are copied. ThreadSanitizer is told nothing.
- On Windows a switch also sets the bounds of the stack in the TEB, and the first frame hands exceptions to the process's filter. A stack that is entered is committed in full,
  because generated code does not probe. Stacks get an eighth of the memory before parked ones are decommitted. If a commit fails, a Thread that has started takes the pages of a parked one.
- A completion port cannot be watched without taking its packets. So in Bun on Windows, each parked Thread that has I/O in flight takes a small native thread.

## A thread is a VM

Every thread has a `VM` of its own. The VMs that share objects are a `VMGroup`. `JSGlobalObject::vm()` and `HeapCell::vm()`
return the calling thread's VM, so the pending exception, the stack limits, the microtask queue and every cache and scratch
buffer in `VM` are per thread, including the ones that are added tomorrow. What has an identity (the VM's structures,
symbols, sentinels) is the group's.

Each VM allocates from its own `Heap`, without locks, and sweeps it. Cells point to each other across heaps freely. One
`Collector` marks all of them, concurrently with the threads, with the same phases and barriers as without threads. A VM whose thread
has ended is reused by the next thread, unless that one was terminated. No VM is destroyed before the root's.

Each thread runs its own copy of a `CodeBlock`, linked from the shared bytecode, so an inline cache has one writer. The executable
has the first one, and that keeps the others alive.

## Objects

Every cell has a lock in its header, taken with `CellLocker`.

- It is recursive.
- It is let go while its holder runs JavaScript, and taken again afterwards. Code already has to assume that a call to
  JavaScript changes anything, so a whole built-in function can be put under one locker.
- Neither its holder nor a thread that waits for it stops for a collection, so none begins or ends meanwhile. Marking goes on.
- Readers that contend stop writing to the header. They announce themselves in a slot of their own, and a writer waits for them.

Most reads of named properties and of elements take no lock. They load the value and then check that the header has not changed and
is not locked. Replaced storage stays valid until the next collection, which cannot happen in between.

Things that are done once (installing a function's code, initializing a lazy property, firing a watchpoint) are done under one of the
group's `EngineLock`s, which follow the same rules. None is held while JavaScript runs.
A thread that waits for another's lazy property can be stopped for any change only if that one is, or is switched out. So compiled code may make a built-in behind its
tests, unless code of the library makes it.

## Locks

A lock is two bits of a byte: in a cell, the indexing byte. The *held* bit is set by a compare-and-swap. The *shared* bit says
that readers may be using their slots, and stays set while the cell is unlocked, so a comparison of headers has to mask it.
`cellLock()`, `ConcurrentJSLock`, `SharedStateLock` and the `EngineLock`s are the same mechanism. A waiter spins, then sleeps in
a queue, and is handed the lock if it has been first for a few milliseconds. Only C++ hands it over, so a waiter that nobody has woken
sets the shared bit, which sends machine code there. A thread that locks one cell in a loop wins nearly every race for it, so another would wait that long at each access.
Once its waits add up to 2 ms, a waiter that is overtaken gets a *turn* with the lock: the thread that hands it over and the other sleepers stay away for 1 ms, unless they have other locks.
Machine code overtakes a waiter unseen. So one that has waited that long, and finds the lock free without having been woken, leaves it free for one more sleep, with the shared bit set to send that code to C++.

The program decides which objects are locked together, so there can be no order of locks. Instead the waiters look for a cycle
and break it. One that wants to read a cell, or wants a lock of the engine, *borrows*: it goes ahead, and the holder stays where
it is until that is over. One that wants to change a cell *backs off*: it lets go of the cells that it has locked since its
last lock of the engine, and takes them again. A *lock of the engine* is any of these that is not a cell's, held exclusively. For code
that holds the lock of a cell X this means:

1. While it takes a shared lock, a lock of the engine, or the lock of a cell that can be reached only by this thread or only
   through X, nobody changes X. Others may read X, so it has to be readable then.
2. While it takes `CellLocker` on any other cell, X may change. So lock the target before the sources, or lock both before reading
   either.
3. The same goes for a `CellLocker` of X inside a `SharedCellLocker` of X.
4. While the holder of a lock of the engine takes any further lock, another thread may use what the first one guards, as a
   watchpoint could. That happens only if no thread of the cycle can read or back off from cells alone. An `EngineLock` whose holder
   waits to change a cell is lent first, then a `SharedStateLock`, then the earlier of two `EngineLock`s. A reader of a cell goes
   before a reader of the engine's state. So the tables stay as they are while their holder only reads cells, which a walk in front of `ChainDependents::add()` rests on.
5. A call to JavaScript, a `BlockingScope` and stopping the other threads let go of everything. So what may stop them, as the first
   indexed accessor of a prototype does, comes before X is read or is followed by the same checks again. `WhileBlocked::Collect` keeps
   the locks, and a synchronous collection under one is only requested.
6. The waiters do not see a plain `WTF::Lock`. Under one, take none of these locks and allocate no cell.
7. If it takes a lock of the engine, it takes no `CellLocker` under that one on an object which other threads can reach, unless it has
   that already. Rule 1 rests on this, and `--validateCellLocks=1` reports it as an unlocked write, with compiled code too. So the constructor
   of a lazy class is a prototype from its birth, for the initializers of the classes that extend it. Code that breaks the rule lets go of X only
   if no other thread can give way, and the cycle waits for X itself or for the thread that has lent it.

A locker does nothing if the thread's last lock is of the same cell and at least as strong, unless that is a `Map` or a `Set`. So of two lockers that may
have the same cell, the later is let go first.

Machine code (`CellLockAssembler.h`) tries the lock once, if neither bit is set, and otherwise calls C++. It checks the structure
and loads the butterfly after it has the lock, makes no call and takes no second lock while it holds it, and runs the write barrier
after it has let go.

The marker takes a held lock for a nuked `StructureID`, and visits the object again later. So an object that other threads can reach
is never nuked, with one exception: the extra properties of a compiled object grow under that object's lock and not their own. So machine code
that decodes their `StructureID` without that lock tests the bit. The marker takes the lock itself where a butterfly's header can move.
In a compiled program, an object that the sharing analysis finds only one thread to use counts as one that others cannot reach. They can still test its type, so compiled functions clear the bit.

## Named properties

Whatever changes an object's structure, its property storage or a value in it holds `CellLocker`. A store locks its receiver and
reads each prototype under `SharedCellLocker`. Code that goes from a structure to an offset to the storage holds one of the two
from the load of the structure on. `--validateCellLocks=1` reports code that does not, with a single thread.
The namespace of a compiled module is an exception. While its structure has no properties and no brand, an equal one can replace it under `SharedCellLocker` and
the lock of the modules. That shared lock can be borrowed, so only the lock of the modules keeps such a structure in place.

A read without the lock loads the structure, the storage and the value, and then needs the object to be unlocked and to have the
same structure. That is enough because of these rules:

- An object does not go back to a structure that has properties, and a property keeps its offset for as long as the object keeps
  its structure. Flattening a dictionary moves nothing, and property storage never shrinks.
- Only a dictionary's table changes, under the locks of its object and of its structure. Either one is enough for reading it. A
  transition copies the table of any other structure instead of taking it, and `putDirectWithoutTransition()` is for objects that
  no other thread can reach yet.
- A transition is made without a lock and is complete when it goes into the transition table. If another thread has added an
  equal one by then, that one is used.

A walk up the prototype chain must not follow a prototype that the object had lost before the lookup in it missed. `getPropertySlot()` follows
the one that it had at that moment, unless the lookup runs JavaScript or the object overrides `getPrototype`. Stores, the stubs of compiled code and other
walks may follow a later one, as the specification allows.

Every prototype has a structure of its own, so the watchpoints about it fire while it is locked, and a thread that has seen the
change sees the caches cleared. Whoever adds a watchpoint holds `EngineLock::Watchpoints` from the test on, and for a value the
object's lock too. The test inflates the structure's set, and only a transition from such a structure takes that lock. Changing the
prototype of a prototype takes it as well, so two threads cannot close a cycle.

The getter and the setter of a custom accessor take their own locks. Their caller may hold the receiver's, but a cache or the function of a descriptor
need not, so the receiver may have changed since the lookup. A store fence precedes the setter, which can publish the value with a plain store.

The callback of a lazy static property runs under the object's lock. If it lets go of it, by running JavaScript for instance,
another thread can run it too. The first value that is stored stands, and every thread gets that one.

## Elements

Whatever changes an object's shape, butterfly, length or sparse map holds `CellLocker`. Overwriting one element below the
length with a value that fits the shape needs `SharedCellLocker` only, so threads that fill one array do not take turns.
They do at the holes of an `ArrayStorage`, which counts its values. So dense arrays stay dense, as they do for compiled code, and
an empty array that is given a `length` gets the storage of `new Array(length)`. An array is frozen as it is for compiled code too, by `tryFreezeArrayInPlace()` or
into a sparse map. The other frozen form, `hasFrozenCopyOnWriteButterfly()`, does not exist with threads.

A read without the lock loads the indexing byte three times: before it loads the butterfly, before it uses the butterfly, and
before it uses the element. It has to be the same each time, unlocked, and of an Int32, Double or Contiguous shape, and
`elementsMayMove()` has to be false once the butterfly is loaded. A hole is looked at again under the lock. That is enough because of these rules:

- Those shapes only go forward, so the same shape before and after means that no conversion came in between.
- `shift()` and `unshift()` move the butterfly's header inside its allocation, for `ArrayStorage` and for arrays with a start
  offset. A stale pointer to those has garbage for its lengths, so they are only read under the lock. `elementsMayMove()`
  is set for good on an array that gets a start offset or that goes back from `ArrayStorage` to Contiguous.
- Named properties move with the header, and inline caches read them without the lock. So a short array that has any moves its
  elements instead, and a long one first becomes an uncacheable dictionary if a Thread has started. A cache flattens that only once, so after a second conversion
  each named access to the array stays slow, also that of a method. An array that has private names or is a prototype always moves
  its elements, because compiled code does not validate those reads.
- Every slot of any other published butterfly is a hole or a value of its shape at all times, and the butterfly is not freed or
  reallocated in place before the next collection.
- libc may store or load part of an element, and the compiler turns plain loops into calls of it. So C++ stores runs of elements with `fillWholeElementsWithThreads()`,
  `moveWholeElements()` or the `gcSafe` functions, and copies them with `copyWholeElements()` unless it has the exclusive lock.
- No element of such a butterfly is left at a wrong index, even if the butterfly is then replaced. So a `splice()` that moves the elements in front of the gap gives the array its start offset first.

Last of all, the read compares the index with the length again. An append [without the lock](#owners) stores the element before the length and leaves the header as it is.
So a reader whose first length is from before a `pop()` can find an element that is not in the array yet, and that its next read would miss.
That look cannot tell whose append has raised the length, so none takes back what it has stored: `push(...list)` first checks that every element fits the shape.

`at()` with a negative index is two reads, of the length and then of the element, like `a[a.length - 1]`. Beside a `pop()` it can give `undefined` for an array that was never empty.

## Listing and copying properties

`Object.keys()`, `values()`, `entries()`, `assign()`, `getOwnPropertyDescriptors()` and spread hold the lock of what they read, so they
see the keys of one moment unless they run a getter, a setter or a trap. In a compiled program that moment can be halfway through another thread's `assign()` to the object. `for`-`in` lists the object's own keys that way, and then each prototype's. The
list is cached only if the prototypes have the same structures before and after, and no poly proto one has changed meanwhile. Compiled code finds the cached keys of a compiled object without the lock,
and uses them only if the object is then unlocked, has no other owner that can be in a section (`quietOwners`), and still has that structure and order word. A step of `for`-`in` only has to notice
deletions, which set the held bit, so it does not test the owner. An order word can change and change back, so a list with a compiled prototype in it is
cached only after each object has been listed again under its own lock.

A store whose receiver is a `Proxy` locks the object behind it before the lookup (`receiverToLock()`), as `assign()` does. So threads that call setters through proxies of one target contend for it, which makes them 2 to 3 times slower.
The prototypes on the way, compiled ones too, are locked after the receiver and shared, with the exceptions under "Freezing and sealing".
A native setter may lock the proxy too. That can back off (rule 2 of "Locks"), since class fields and compiled stores and deletions lock a proxy before its target.
So a store that finds one takes that lock itself and looks again, from the last object on its way that has a `put()` of its own. If that is not the target, or the target is compiled, the setter can overwrite a definition.
Other threads can see an `assign()` to a proxy half done if it reaches such a setter, or is compiled.

Other holders of the shared lock can add integer keys, by filling holes, and so can JIT code if the object is `SharedRead`. So a reader that has passed a hole counts the elements again (`recountElementsWithThreads()`),
and starts over if there are more. `assign()` cannot take back its stores, so it looks for such holes first, and collects the elements or lists the keys if there are any.

The stubs of compiled code that copy an object hold it likewise, or are in a section. A filled slot can be overwritten meanwhile, so they and the
plans of `AOTObjectAssign.cpp` load each once. A stub that gives up lets go of its source, so it first puts back the fields of the copy that it has overwritten.
A copy in line takes no lock. Its source has passed one test of the whole order word, which lists
every field of the layout, and none of those is accessed by name. So it has these keys until the next poll.

`JSON.stringify()` is no snapshot. Its fast path shares the locks of the objects that it is inside of, so another thread that uses
one of those may wait for as long as that object is being written. It takes no lock on a compiled object in an array that has the keys of the one before it and only
primitive values. It tests the lock, the structure and the order word before and after, with the loads kept in order, and takes back what it has written if one has changed. The general path reads a field in the same way.
The fast path does lock an object that another thread owns if a slot is filled that those keys do not list.

A read of all properties takes the lock exclusively while a static table has some left to create (`AllPropertiesLocker`). It is not one step if the host creates one in another way, or by running JavaScript.

A proxy has no state to lock but its handler, which is read once since it can be revoked. Code that takes several steps on one locks the object
behind it (`targetToLock()`). Otherwise a store, which asks for the property and then defines only its value, would bring back a
deleted property as read-only and permanent. Other threads still get in between those steps wherever that lock is let go: for a trap, for JavaScript that
the lookup of a trap runs, for a stop or for a back-off.
A stub reads a trap as it does any shared property. It tests the target after the call and without the lock: what binds a trap's answer is never
undone, so a target that shows none of it had none when the trap returned. `Reflect.set()` is a store under the lock of the target if its receiver is
that, or a proxy of it whose handler lacks those two traps by its structure. `new Map(pairs)` copies the keys and values first, and fills its table with no lock.

## Freezing and sealing

A plain object, a compiled object and most arrays are frozen or sealed at once. Anything else takes the steps of the specification under the lock of `targetToLock()`: one read and
one definition for each key. Unless the object is a proxy, the stops that can be foreseen come first (`prepareForIntegrityLevel()`). That does not make it one step. The lock is also let go for a trap,
the getter of a custom value, the hook of an `Error` and a back-off, and it does not cover the object to which a context of `node:vm` or a live namespace passes definitions.
So another thread can delete a key that has been listed, or change the kind of a property that has been read. The definition would then throw, destroy an accessor, or leave a value writable.

The specification asks for just that if the thread's own trap has made the change, or has lied. So the object does not tell what to do, and a `CellWatch` notes the keys that other Threads
delete, or give another kind, or restrict for good. Other changes of attributes may be noted. A read is not, and neither is a store to a value or a definition of only the value.

- **Whoever deletes a property of a shared object, or changes its attributes, calls `CellWatch::note()`** or one of its siblings.
  Freezing an object that is still extensible needs no note, since whoever takes the steps has prevented extensions first. Machine code does only that, in the stub of `Object.freeze()`.
- The two descriptors are marked (`PropertyDescriptor::sealsOrFreezes()`). For a noted key they are fitted to the property where they are applied, under its lock:
  a key that another Thread has deleted is skipped, an accessor stays one, and a value becomes read-only. **A `defineOwnProperty()` that has configurable properties of its own has to do that behind the last place
  where it lets go of the lock.**
- For a noted key it is no error that `ownKeys` lists it although it is gone, or that `getOwnPropertyDescriptor` describes it as it may have been before. That answer is given the target's kind and attributes,
  also for a proxy in front, so nothing has to be fitted to a permanent property such as `length`. The other invariants hold, and so do all for a call that a trap makes itself, or once a `defineProperty` trap has had the key.
- An object that passes definitions on calls `CellWatch::extend()` when it lists its keys. The definitions are then fitted to the kind of the other's properties, but no key is skipped.

A watch costs an allocation and an entry in a table that all threads share. That shows for an object without keys: four threads that only freeze new `Map`s take half as long again.

Any definition first reads the value of a custom property. `defineOwnNonIndexProperty()` watches the object meanwhile, and starts over if another Thread has changed or replaced that property.

A store to a receiver finds a writable property and then defines only its value (`PropertyDescriptor::stores()`). For a configurable element it keeps the lock in between: the stop for a prototype and the lock of a global proxy come afterwards.
It looks again, and so comes second, after it has run the getter of a custom value that another Thread has changed, after the stop for a compiled field that gets a value of another type,
and after the one that moves the static fields of a compiled class. That stop also comes into a store that has found no property (`adds()`), as does the one for a `length` on a typed array.
A store through a proxy starts over if the target's custom value was deleted or became an accessor in its getter (`CellWatch::tryStartStoreOver()`).

These races remain:

- A `defineProperty` trap gets an ordinary object, which has no mark. Its definition can turn another thread's new accessor into `undefined`, leave its new value writable, or fail for a key that is gone.
- Other traps can still throw where their proxy is in front of another with traps, or next to an object that passes definitions on.
  So can `getOwnPropertyDescriptor` if another thread's freeze was already waiting for a stop, or its definition of a read-only `length` has to convert the value or is given `-0`.
- Native code that puts an accessor in the place of an element, as Bun's `spyOn()` does on an arguments object, is not noted. Behind a trap that accessor can become `undefined`.
- Behind such an object, another thread's deletion can be undone or cause an exception, and an accessor that it defines is only sure to stay if it took the place of a value.
- While the getter of a custom value runs for a definition, another thread's store is missed if a native setter takes it and leaves the property as it is.
- A store can undo another thread's deletion or redefinition if its receiver passes definitions on, or is a proxy that lets go of the lock for a `getOwnPropertyDescriptor` or `defineProperty` trap or for the lookup of one.
  It can also be refused instead of calling a new setter.
- A store can let go of its receiver for a prototype that it locks exclusively: a function for `name`, `length` and `prototype`, a compiled function that it is the first to reify,
  and Bun's `require.extensions`. So can the first store that passes a compiled class, for the stop that moves its static fields (`ensureClassObject()`).
  It can then be refused instead of calling a new setter, and a native setter further up can overwrite a definition.
- The check after a `set` trap is a step of its own. It throws if another thread has made the property permanent and given it another read-only value or no setter.
  The stop after a store to a configurable element of a prototype makes that more likely, once in a realm.
- A store through a proxy looks again only at the target after the callback of a lazy static property, and after the stop for a `length` on a typed array that inherits none.
  The same goes for the stop for a compiled field if `hasNoTraps()` fails for a handler:
  it has `undefined` or `null` as its `getOwnPropertyDescriptor` or `defineProperty`, or is or inherits from a proxy, a global object or a restricted object. A restricted proxy has such a handler.
  If another thread has defined a setter, the store is refused. If it has deleted a property that hid an inherited setter or read-only property, the store adds that property again.

## Strings and symbols

Strings are read without a lock. A `JSString` goes from rope to flat and from flat to atom, each time by one compare-and-swap of
`m_fiber`. Threads that resolve one rope all do the work and the first wins, unless it is long. Code that was written for one
thread stays right because of these rules:

- The other words of a rope never change. `JSRopeString::fibers()` answers the rope itself if it has been resolved meanwhile.
- No string has a `SymbolImpl` as its value (`withoutSymbol()`), so that pointer tells a key that is a string from one that is a symbol.
- An 8-bit string stays 8-bit, and a flat string keeps its width. The atom of a Latin-1 text is 8-bit, so a flat 16-bit string of one does not get it as
  its `StringImpl`: use what `toAtomString()` returns.
- `RetainedStrings` keeps a replaced `StringImpl`, and an atom of the other width, for as long as the `JSString` lives. Each thread
  finds such an atom again by the address of the `JSString` (`AtomsOfOtherWidth`).
- The fibers of a rope that has been resolved are good until the next point at which a collection can happen. A substring that is on a
  stack keeps its base alive even then.
- A compiled loop reads a short substring in place, so that goes on keeping its base alive. Without threads it is resolved.

Threads reach a `StringImpl` through the one reference of its cell, so a count of one says nothing about how many use it. Its hash and flags are
set atomically. Only the holder of that reference skips an atomic write: when the cell is made (`costForHolder()`) and when it is swept.

The atom table and the symbol registry are the process's, as without threads. They hold no reference, so any thread frees a name with the last one, and a
pointer to a name needs an owner. A name whose count two native threads meet at becomes immortal: it is not counted, and such an atom is found without a lock.
Threads add this:

- The first atoms and symbols, and the atoms that are looked up most, become immortal without a meeting (`AtomStringImpl::willBeUsedInParallel()`).
  All are short, and their number is bounded.
- Any symbol can become immortal. So `isStatic()` does not tell the engine's own from the others, and `isStaticSymbol()` does.
- An atom copies the characters of a string that has only borrowed them (`AtomStringImpl::willBeShared()`).
- The registry of public symbols has 16 tables with a lock each (`SymbolRegistry::willBeUsedByThreads()`), and one in a program
  without threads. Each VM keeps its recent answers alive, which need no lock. The one cell of a registered symbol is in the root's map.

## Collections

The lock of a `Map`, `Set`, `WeakMap` or `WeakSet` guards its table, and the obsolete tables that iterators still point to. An
iterator is locked before its collection. Each step of an iteration shares the lock and writes nothing to the table, so another
thread's changes look like those of the loop's body. `get()` and `has()` of an ordinary `Map` or `Set` take no lock.

Nor do those of a `WeakMap` or `WeakSet`. An entry gets its value before its key, and is not used again once it is deleted. A rehash changes a
version before and after it moves anything, which a reader compares at each bucket. Until the next pause of the collector the capacity only grows
and outgrown buffers stay, so a reader that loads the capacity first stays inside its buffer.

If each of two threads changes one of these tables and then calls `get()` or `has()` on the other's, at least one finds the change. For that a change has a full fence behind it (`fenceBehindChangeOfTable()`).
The `Map`s and `Set`s of a compiled program get one only at the insertion that makes their storage ("Memory order"). There both threads can miss if either iterates instead, unless both changes are such insertions,
and on ARMv8.0 if only one of the tables is weak. They do not both miss if one iterates behind such an insertion and the other calls `get()` or `has()` on that table.

Compiled code finds a short substring by its characters, and `map.get(text.slice(a, b))` makes no string. The stub returns the value, since a
place in the table means nothing once it has let go. A substring cannot count its own hits, so a thread resolves the key of one hit in 127.
Any other short rope is written to the stack first, so that the search alone is in the section, and resolved afterwards.

A `WeakRef` has room for the job of one thread, the one that made it. Any other thread keeps the targets it has read in a set of its
own until its job ends. A `FinalizationRegistry` calls back on the thread that made it, and on the main thread once that has ended.

## The `lastIndex` of a RegExp

Libraries keep `/g` and `/y` RegExps in module variables and use `lastIndex` as an argument and a result of `exec()`. So between two
*synchronization points* a thread reads what it has stored there, whatever other threads store. A store goes to the object and to a table of the
thread (`VMGroupMember::ownLastIndices`), a read asks the table first, and `VM::didReachSynchronizationPoint()` empties it. A program in which
those points order the accesses cannot tell. A value for each thread would not do, since an `await` can move a loop to another thread.

- The points are the start of a job, the return to the event loop, `Lock`, `Condition`, `Atomics`, `new Thread`, `join()`, and a request to an async generator.
  Settling a promise shows a thread nothing new, so that counts where the settlement is seen: in the job, or in the embedder's `peek()`.
- Nothing else is one: no lock of the engine, collection, module load or step of a generator. Nor is what the engine cannot see, such as an atomic of
  WebAssembly or a pipe. A thread that hands a RegExp over and takes it back by such means alone still reads its own value.
  So a generator with a `/g` RegExp of its own repeats matches if threads resume it in turn with no `Lock` or `Atomics` between the turns. If its steps were points, generators that share a RegExp would lose their places.
- A thread that has stored nothing reads the object. So a loop that assumes that it starts at 0 still races. Preventing that would take holding stores
  back until the next release, and a release that the engine does not see would then lose them.
- The keys of the table are weak and its values strong. Making the property read-only fixes it for all threads, at what the thread that does so sees.

Only a RegExp that `isSharedByThreads()` from its birth uses the table: in the interpreter all that the program makes, and in compiled code those that the
analysis calls `Shared` (`sharesRegExpMadeAt()`), except a literal that only a method of a string is given. To machine code its `lastIndex` looks read-only, which costs other RegExps no test.
So it is never a *private* `HeldRegExp`, for which that test is left out. Shared reads and stores, `replace()`, and matches in a stub or in line look for it among the recent entries of
the table, which are mapped directly. A store or a match makes a missing entry by a leaf call, and a match has no poll between finding its entry and storing to it.
Those stores take no lock, so a compiled program stops its other threads to make the `lastIndex` of a shared `/g` or `/y` RegExp read-only. The word of any other shared RegExp
changes only under its lock. A compiled match that does not use the value only tests
that the word in the object is a number, so in a race it may skip a `valueOf()`. While the table has entries `awaitMustSuspend` is set, so the next job starts in C++.

A store of the value that the object has does not write to it, so `replace()` scales. Any other store does, and threads that step one RegExp would pass its cache line around.
So in a compiled program, and with the DFG, a thread that keeps finding another's store in place of its own *stripes* the property (`StripedLastIndices`). The options of striped tables apply. With a clock that is slow, or as coarse as that of Windows, it stays contended.

- Each VM then stores to a stripe of its own, with the monotonic clock as a stamp and a sequence lock. A thread without an entry reads all stripes and takes the newest, so it still sees the last store, on x86 even one
  that only a plain flag has told it of. The word in the object is one more stripe, for values that are not numbers and for VMs that have none.
- The stripes are entered in the group's table, and then the object gets its per-cell bit, under its lock. Each store tests that bit. One that found it clear began before any stamped store, and may count as
  older than those. If it lands on a stamped word, it counts as the next after that one.
- A thread that finds after 4096 stores that it has been alone goes back to the word, until threads meet again. It stores the word before it clears the bit, and a reader loads the word behind the bit.
- The end of each collection puts the newest value back into the word and frees the stripes. No thread can stop while it has their address.

Each thread matches with its own copy of a `RegExp` cell (`forCurrentThread()`). The stubs need that only for bytecode: they take an atom, or code of the image, from the original.

## Promises and generators

A promise changes under its lock. A fulfilled promise is read without the lock. Combinators count their elements atomically.

A reaction runs on the thread that added it, its *registrant* (`ThreadReactions.h`). With `useJSThreads` a promise has one more word, for the registrant of its
newest reaction. Where the registrant changes, the list has a marker. A thread that settles a promise compares that word with its own, and all else is out of line:

- **Delivery.** Reactions of another thread go to its mailbox, or to the root's list, and it queues their jobs in a task. So a thread that stays in its microtask queue gets none.
  A Thread refuses deliveries under the lock under which it finds that it has nothing left. Then the settler queues the jobs itself, so a frame can still change threads.
- **Order.** What a thread learns from a promise does not overtake what it was sent before. Deliveries are numbered, and the group counts those that no thread has taken. A promise that is settled while
  there are any gets `mayHaveUndeliveredReactionsFlag`, and its word the number of the last one and a short form of its settler. No shortcut for a fulfilled promise applies then. A thread that adds a reaction
  compares the number with its own oldest delivery. If that is not a later one, it sends itself the reaction, which so runs behind it. That is for a promise that another thread has settled:
  with its own a thread goes on at once, as it would alone. The first reaction that finds no delivery left clears the flag.
  Reactions for several threads are all counted before the first is sent, and whoever sends or compares meanwhile waits until the last is (`lockOfSeveralDeliveries`).
  All code that makes a promise fulfilled from the start, inline too, has to look at that count (`noteFulfilledPromise()`). Two kinds of reactions do not wait: those that the loader runs in its synchronous queue,
  and those of a realm with a microtask queue of its own (`node:vm` with `afterEvaluate`), which nothing might run after the delivery.
  A thread never takes its deliveries for this in the middle of a turn. If it did, results that keep coming would keep it in its microtask queue.
- **No job runs early.** The sharing analysis counts on that: a job publishes nothing before the current function has returned, even if that blocks.
  Only the loader's own steps are jobs of the settler, and what `leaveReactionsToSettler()` was called for, which is how an embedder hands work to a thread.
- **Dormancy.** A Thread that has nothing left but its function's pending promise is *dormant*. Once all are, they stop keeping the root alive, until one is woken or started.
  `join()` goes on waiting. If it returned, a program that joins a consumer and then its producer would find the consumer still running.
- **Deadlock.** While no Thread runs, the monitor has the root look now and then. If nothing can go on, the root's `join()` or `hold()` throws. An idle root reports an uncaught error instead,
  if a dormant Thread is being joined and the embedder has no work.
- **Errors.** A turn that sends deliveries has a `ThreadTurn`, which is open until it and the turns that take them have ended or begun to wait. Waits for a `Lock`, for a helper and short sleeps do not count.
  `DeferredErrors` puts off judging a rejection or a failure until the turns that it belongs to have closed: those whose deliveries its turn took, its thread's own recent ones, and those of a thread that passed it on.
  Nothing blocks, and an error is only ever judged on its own thread, after the reactions that are due there. The monitor ends the wait for other threads after `jsThreadErrorDeadline`, or ten times that for a fatal error.
  A text is made in advance, for a warning and for an exit or the end of a test file that comes first. A blocked thread's error also makes the root look for a deadlock. An embedder calls `endTurn()` behind its rejections.

An async function has saved its frame when its reaction is added, so any thread can resume it. The driver of a `for await` is
queued before that, so with threads the loop awaits a promise instead. It then goes on in the async context of its own `await`, which a driver
does not. So compiled code with threads steps a confined generator as it does for `await generator.next()`.

The state of a generator does not say who may resume it, because a `yield` stores it before it saves the frame. A generator is
resumed by the thread that exchanges its body for null, and is "executing" to the others. An async generator is resumed by the
thread that puts a request into its empty queue, and the others only add to the queue until it is idle again.

Compiled code changes promises in stubs. These take the lock only in a program in which some promise can be shared, and go to C++
when it is not free. A compiled async function has no promise until one is needed. Another thread can resume and end it before its
caller has awaited it, so what comes after it is set under the lock of its `SavedFrame`. The frame is copied to the stack of the thread
that resumes it, and keeps nothing that it has loaded from the `Instance`. A step of a generator that can be shared claims it.
A step of such an async generator puts its request into the empty queue under the lock, and runs the body on the consumer's stack. If the body yields or returns
and no other request has come, the stub takes the request out under the lock. Otherwise a promise replaces the driver before the body waits for anything
that another thread could settle. A step over a sync iterator also makes a promise only if it has to wait. The other steps are what they are without threads.


Promises, frames and generators have owners (below), so their own thread does all of that in a section. C++ does so to fulfill a promise, to set a flag and to add
an inline reaction. Only the status and the result are read without the lock, and a section stores them in the order of the locked code: the result, and
then the status with a release. It queues the jobs after it has ended, since only its own thread has the reactions by then. A VM whose watchpoint fires while a promise or a
frame is taken from it tags no more of those, so that a pool which settles its promises elsewhere keeps the tags of its other cells.

## Modules

There is one registry, and a module is evaluated by the first thread that needs it (`ModuleThreads.h`). `ModuleLocker` guards the
registry and the statuses. It is let go while JavaScript runs, so a `ModuleClaim` says who is evaluating a module, and other threads
sleep until the claim ends. A thread does not wait, and sees the module as a cyclic import does, if

- it was started while the module or one of its imports was running, or by an async function that the module awaits,
- the module's thread is waiting for it, through other claims and `join()`, or
- every thread of the group sleeps until another wakes it (`ThreadWaiter::sleepAndFindDeadlock()`).

One thread evaluates a whole cycle of static imports, because its members share their error and the end of their awaits. A cycle of
`require()` can be spread over threads, and to the others none of its files is finished before all are.

`import defer` is part of such a cycle where it evaluates a module with a top-level await (`waitForThreadInCycle()`). Other cycles that it closes can be spread over
threads. If their waits for claims then form a cycle, a thread that uses the deferred namespace stops waiting and throws, as it would alone (`DeferredUseScope`).

The getters of lazy exports run ahead of the link (`LinkPreparation`) and under no claim of their own. Each thread that needs a missing value calls the getter, and the first value
that is stored stays. The preparations and reads under way are kept for each thread (`keyOfCurrentThread()`, `Modules::OfThread`), so only a thread's own calls count as recursion.

All calls of `CyclicModuleRecord::link()` share one claim, and with compiled code they can run CommonJS files, and the built-in getters of a module that the preparation has not listed.
If such code waits for a module whose thread is waiting to link,
that thread links without waiting, whichever of the two came first (`GivesWay`). If it would meet a record that is half linked, it goes on waiting, and that code gets
the unfinished module instead. While another thread has that claim too, a link that comes to a half-linked record which is not on its own stack throws a `TypeError`.
It does not wait first, and the main thread's loader keeps the error. The check misses a record behind a compiled one of the same cycle, which is `Linked` earlier.
Other threads must not see a compiled module that is `Linking`. So a link that has one, and needs to run a compiled CommonJS file or to capture its exports, unwinds, does that, and
begins again (`Modules::leaveLinkIfNeededFor()`). Once there are threads and uncompiled code has imported a compiled module, it does the same for any such file that has not finished.
It does not unwind through JavaScript that it has called, nor while it has set a mock aside to run the original (`Modules::stayInLink()`). Other threads can then see modules that are `Linking`.

Nothing says which thread a pending top-level await needs. So a thread whose event loop has only imports left looks for that last
state too (`AwaitedImports`), and then its `import()` is rejected, unless the module's own code is among those that are blocked.

The loader's chains of promises advance with the event loop of the root VM, which may be in `join()`. So other threads fetch and
parse by themselves and share only the records: the first record that is made for a key wins. `import()` settles on the thread that
called it. The importers of a module with a top-level await run on the thread where that await ends, unless another needs them sooner.
`executeImportersWithThreads()` leaves out `resetModulesOfRefusedRequires()`: another thread's `import()` may wait for such a module, and would never settle. So a module whose
`require()` was refused runs as soon as the caller has ended, and not where it is loaded again.

The host is asked for a module source under the `ModuleLocker`. If it lets go of that, another thread may ask too, and the first answer is kept.
The instance of a WebAssembly module record belongs to the thread that evaluates the record, whichever has made it or imported its source.

## Buffers

Elements of typed arrays are read and written without a lock, as those of a `SharedArrayBuffer` are. So the bytes of any
buffer can change at any time, and code that makes two passes over them works on a copy.

- A view's vector never moves. The `ArrayBuffer` of a small typed array adopts the vector where it is, in the collected heap.
- Detaching and resizing stop the other threads at polls. A vector and a length are good until the next poll, call to
  JavaScript or `BlockingScope`. A pinned buffer is not detached, and its pages are not taken away when it shrinks.
- Making a view does not write to the buffer. Each heap lists its new views, and they are added to their buffers when
  marking ends or something is detached. Until then a marking constraint keeps the data of a listed view that is in the collected heap.

A WebAssembly instance runs only on the thread that made it, and tables and unshared memories belong to a thread too
(`wasm/WasmThreads.h`). Threads that run one module each instantiate it. All tiers poll in loops and around calls.
Threads share what a module makes lazily in the same way as Workers do. A compiled handler takes its VM from the frame that throws. A prologue that
throws gives its frame a callee of any thread, which is sound because WebAssembly catches neither a stack overflow nor a termination.
The buffer of an unshared memory points to that memory, so the embedder can finish a read into it on any thread after it has grown (`willBeUsedByAnotherThread()`).

An FFI call pins its arguments and counts as blocked. A callback runs on the thread that the native code calls it on.
A buffer that a callback returns as a pointer is not pinned, because native code can say in any way that it is done with it. It detaches and resizes as ever, but **its bytes stay mapped
until the next callback of that call begins**, or the call returns. That is as long as nothing can happen to them without threads.
If an argument of that callback points into the result's buffer or at its end, they stay until it has returned. The call only lists the buffer (`BufferInUse`).
A thread that detaches or resizes a listed buffer makes the call a joint owner of the bytes, wherever they go from there.
The program has to see to the rest:

- Bytes that an embedder's destructor frees when it is run. That is not put off, because native code may be waiting for it. One that frees them with its last reference is covered.
  If the call has that reference, the thread that made the call drops it, with access to the heap.
- What an embedder reads after `callWithThreads()` has returned. It can copy a string that the native function has passed on as its own result in `didReturn`.
- A result that the next callback gets through a structure, and not as an argument.
- A result that is a number, even if it is the address of the last one.
- Earlier results, and the result of a callback outside any FFI call or of another `VMGroup`.
- A result in a call that has hooks or takes or returns a `JSValue`. Such a call is not blocked, so the result is good until the next poll.
- WebAssembly memory that moves when it grows. To hold up the other threads, as for an argument, would deadlock native code that waits for one.
- Bytes that were gone before. A buffer that has shrunk, even to nothing, still has an address, as a result and as an argument.

A callback can be closed while it runs, and its thunk goes on after the thread counts as blocked again. So the call keeps the cell alive, from before it waits for the heap until
its next callback has returned. A VM that is blocked outside any FFI call keeps the code of its last one, and a call keeps no more than that of a callback of another `VMGroup`. Nothing covers the instructions ahead of `runCallbackOfBlockedCall()`: to close a callback
that native code may be about to call remains the program's error.

### Freeing buffers at an exit

A terminated Thread goes on from a blocking call to its next poll, and can use any buffer on the way. An embedder that frees the bytes of buffers cannot wait for the Threads to end,
because its cleanup may be what ends their calls. So the root calls `VMGroup::endScriptAfterCalls()` first.

- No Thread starts from then on, and a wait ends by termination even if it has been notified.
- A blocking call leaves the termination pending (`BlockingScope::didCall()`), so **native code has to expect that exception behind a `BlockingScope`**. It still runs until it checks.
  A wait of the engine's own after which nothing may be thrown uses `BlockingScopeInOperation`.
- The callback of a blocked FFI call is not called, and gives zero.

It waits for nothing. A Thread that is running, or in a system call without a `BlockingScope`, still goes on to its next poll. A native lock that script would have released behind the call stays held.

## Array built-ins

The native functions of `Array.prototype` lock an array for the whole call, and so do spread and `Array.from()`. One that changes
the array is an atomic step. One that reads it sees no such step half done, but can see single elements being overwritten. Both
end where JavaScript could run: at a callback, an accessor, the conversion of an object, or a hole that is looked up in a module namespace or an exotic object of the host.
`globalThis` counts as one: with it among the prototypes, another thread can see a length in between when `unshift()` or `splice()` adds to an array that ends in a hole. The functions that take a callback,
`for`-`of`, and any function on an object that is not an array are the sequences of property accesses that the specification gives.
Threads that share an array iterator get each index once.
In compiled code `join()`, `new Set()` and the constructors of typed arrays read the elements twice, under the exclusive lock. If they find a lock bit set, they work on a
copy that is made under the shared one, so threads that only read an array do not wait for each other.

## Objects in compiled code

Compiled code reads and overwrites a filled slot in the cell with no lock, shared or not. The object's lock guards the rest: empty slots, the
order word, the extension and the extra properties. A field is created value first. An extension is replaced by a larger copy, so stores into it lock.

What would break a test that code has just made is done with the other threads stopped, if the layout may be shared: emptying a slot (a delete,
a redefinition, a value that the slot cannot hold), freezing or sealing an object that shared code stores to, and changing the prototype of a
prototype. A stop for each object makes threads slower than one, so the compiler leaves out the code that needs it wherever it expects
such a change (`AOTSharedFields.h`, `expectReshapingsForSharing()`). A wrong guess costs time either way, and nothing else.

- A shared field that may be deleted is accessed by name, and the fields of a shared layout that may be frozen are stored by name. In front of that, a read loads the slot once
  and is done if it was filled, and the [owner](#owners) tests and stores in one section, which a delete or a freeze waits for. Nothing is known of the slot afterwards.
- A `delete x.name` of an unknown `x` counts for every field of that name. A freeze of an unknown object, or a computed delete, counts for the
  literals that have escaped, but not for instances. An unknown `this` counts for the class of its constructor or method, and those below.
- A field that a definition may give other attributes is accessed by name too (`fieldIsMovedUnderLock`). It moves under the lock, and its slot is emptied last. No cache takes that empty
  slot for an absent property, so reads of one that is absent are slower, and `Atomics` lock. A definition on an unknown object counts for every field of that name, unless it looks like the setup of a function,
  an error, a prototype or exports, or the field is used by `Atomics` or in arithmetic loops. Under a computed key, only a descriptor of flags alone counts.
- A slot of a shared layout is held to a type that is proven or, [with a way out](#typed-slots), to one that is declared. A slot without a type is not narrow.
  The first store of another value to the field of a function declared in a `Container` stops the others.
- A field of a shared layout that has left its slot does not go back, whatever is stored or defined there.
- An object of a `ReadOnly` layout is changed only while one thread has it. So is a literal whose accessor replaces a field that it has spread.

These still stop the others once for each object that may be shared: an unexpected redefinition of a field; an unexpected freeze or computed delete of an instance; a delete from a prototype,
or a new prototype for it; a new prototype or an accessor for an array; moving the static fields of a class to properties; freezing or recompiling a global RegExp;
transferring or resizing a buffer; `Thread.restrict()`. `Atomics` on the `lastIndex` of a RegExp or on an element of `arguments` stops them at every call. `--logGC=1` prints each stop.

A shared layout has no mark of birth and no deferred closures. A closure that threads may share is slim only in a program with one
instance. Its first property replaces its header and its word in one step, while others may be calling it. So code either goes from the word to the
type, or tests the word that it uses (`loadWordOfClosureFoundSlim()`, `SlimClosure::from()`). The analysis takes a call for no access to the closure,
so that one step is needed for stores that are not `Shared` too.

The ordinary stubs for properties count on one thread. A shared operation gets those of `AOTStubsSharedProperties.cpp`, which look in the
thread's hashed table, validate a read after the load, and store under the lock. They also create fields, add properties and grow storage there,
as long as the allocator has room. A read first asks the answers of its site (`GetSharedAtSite`). That of a built-in method which is called next looks at the header
of the receiver before that: a primitive, or a pristine instance of a built-in class, has the method of its class, and the call goes straight to its stub. Behind the answers, C++ finds a data property without the lock
in the same way (`lookUpInSharedObject()`). `Object.assign()` stores in the order of the source, unless its target has just been made and only been filled (`isUnpublishedAt()`).
A plan stores the extra properties first. Until it has stored the fields too, the target has the structure that does not name them, so their readers wait for the lock.
The stubs of `Object.freeze()`, `Object.setPrototypeOf()` and stores to and definitions of private names lock. `Thread.restrict` moves every public field to the extra
properties and restricts those. Its structure then overrides `getPrototype` and does not count as having the prototype of its layout.
A restricted array keeps its type, so a program that mentions `Thread.restrict` reads the length of a shared array in the general way.

Why the short ways of those stubs are safe:

- **Places.** The thread's table of places remembers a key and a structure, in forms that the ordinary stubs do not take for theirs. A place is filed under the structure of its slot.
  A value from it is validated like any other, and an absence counts only if no change of a prototype has been posted. The slot at the site of a store needs that too.
- **Without a slot**, a stub goes up the chain, one object at a time. It searches a table that is no dictionary's without a lock, since that never changes, and afterwards needs
  the object to be unlocked and the holder to have the same structure. It searches a dictionary under the lock, and only that of the receiver. A key whose text is no atom names no property,
  unless it is a name of the image, which has no atom before its first use.
- **Elements** of anything but a vector are found under the lock. An object that has had elements never looks as if it had not, so a prototype without any needs no lock.
- **The owner's stores** test the structure inside the section. Adjacent stores that create fields share a section, and each still has its order word behind it. The order word that they test for
  is the one that the walk would test in front of them for one thread (`likelyOrderWordAfter`).
- **A new extension** from `TryPutSharedSlotOrAdd` is unknown to the collector until the barrier behind the store, which is why that runs for any value. No poll comes between them, and the operation runs it before it waits for the lock.
- **The first property of a closure** is the one step above, which fails if the closure is locked or has another structure.

### Typed slots

A declared type can be wrong, and a value of another type moves its field to the extra properties. The first such stores stop the other threads. After 64 in a row for one shape, or
at more than ten a second, the last stop sets that shape's byte of `fieldsLeaveSlotsUnderLock` in every `Instance`, for good, and a move takes only the object's lock.
Shapes whose numbers differ by a multiple of 256 share a byte. An object keeps its shape, so all tests of one object ask the same byte.

- A read that loads the slot once and finds it filled needs nothing more. Every other access in line is behind a test that fails once the byte is set, and then goes by name.
  The byte changes only in a stop, so nothing has to be ordered. `checkSlotStaysFilled()` checks that for each access and `checkHeaderIsNotTrustedAlone()` for each test, and the unit is compiled closed otherwise.
- Stubs and C++ store under the lock, in a section or by a compare-and-swap. The mover changes the order word and the structure, fences, and then empties the slot.
  A reader that finds it empty has a load fence and looks at one of those again.
- A move changes the whole object, so a layout gets no declared types if the analysis shares only some names of one of its objects (`sharesSingleNames()`).
  Nor do private fields, the library's layouts, and names under which the program stores an `any` in an `any`.
- A prototype, and an operation of `Atomics` whose result does not fit, still stop the others for each object.

## Arrays and collections in compiled code

An operation that the sharing analysis does not call shared has the code that it has without threads, and takes no lock. A shared one
stands alone (`SharedElementEmitter`): it knows nothing of the kind of storage, the length or a place in a table. The stubs of
`AOTStubsSharedArrays.cpp` read elements and lengths without the lock, and store, push, pop or grow a full vector under it. The reads are in line too, except in code that is rare or runs once.
They compare the index with the length before the second look at the header, which then vouches for both. A read that follows `i < list.length`
with nothing in between goes on from the header and the butterfly of that length, so the two are one such read. The generic copy of a loop has its reads in line too.
A header that has the reader's own [tag](#owners) each time vouches for more: another thread takes the tag off before it locks, and only this one puts it back.
So a hole is one, and an array whose elements may move is read in the same way.
Where the library tests for an element and then reads it unchecked, as `map()` and its like do, the walk makes one such read of the two, so nothing of
the storage is kept over a callback. The entries of `indexOf()`, `includes()`, `slice()`, `shift()`, `unshift()`, `reverse()` and `splice()` are
stubs that lock, and that of `concat()` is one section. `sort()` of a few flat strings is one step under the lock. With `(a, b) => a - b` it sorts a copy and puts that back, as with any comparator.
Others find, insert and delete keys of a `Map` or a `Set` under the lock. A step through one takes no lock, and looks afterwards whether the table is unlocked and live.
Only the first locks, to mark the table as walked. So the owner can `clear()` a table in a section until then. The step of an iterator object locks the iterator, and reads what that walks without a lock.
Spread, destructuring and calls with a list use the stubs for one thread, with one operand locked (`LockOfOperand`). The other has to be a literal that no other thread has.
`f(...list)` makes no copy: the stub of the call locks the list, and lets go before it calls.
Everything else is left to an operation or
to the native function, which lock. The unit is compiled again closed, in generic forms, if a shared operation loads storage itself, or calls a stub or an operation for which
`needsUnsharedOperand()` is true. The entry of a built-in function has no caller to ask, so it is the safe one if any array or collection is shared.

Compiled code tests that an array is pristine and then counts on running no JavaScript. So an array gets an indexed accessor, another
prototype or a restriction while the other threads are stopped. A restricted array keeps its cell type there, and any thread can read its `length`.
A name, such as `constructor`, can be added without a stop, to arrays as to other built-in objects, though most ways to give an array a named accessor make one. So the test does not count for a built-in whose native function looks one up again: `mayFindNameAddedByOtherThread()` takes those from the table.
A typed array of a built-in class gets a `length` of its own in a stop too, which ends the bursts. It gets another prototype without one, since libraries do that for each view.
A burst does not notice that, and a loop that uses nothing shared but views notices neither.

## Owners

For compiled code (`aot/runtime/AOTOwnership.h`), after Filip Pizlo's "Concurrent JavaScript: It can work!".
An object, an array, a collection, an iterator over one, a promise or a coroutine has a *tag* in its cell state, which lets threads use it without its lock.

| Tag | Without the lock |
| --- | --- |
| That of a VM | Its thread does what the stubs otherwise lock for. Compiled code makes cells with it |
| `SharedRead` | Any thread does what the stubs otherwise share the lock for, such as finding a key in a `Map` |
| `SharedWrite` | Any thread reads and overwrites the elements of an array, and appends within its vector by a compare-and-swap |

- **Sections.** The thread stores the cell in a word of its `Instance`, with no fence, compares the header with another word there, does its work and
  clears the first word. A tagged cell is not black, so that one comparison stands for the tag, the lock, the shape and the write barrier.
  A section has no poll, waits for nothing, and ends where an operation is called. `concat()` and `push(...list)` use two cells, and name each before they test it.
- **Readers** that take no lock change no tag, and test it only to list keys. They do not see a section, so it stores a value before the length, the order word or the
  structure that tells of it, and moves nothing. Conversions to and from doubles, `shift()`, `splice()` and deletions of properties still set the held bit.
- **Lockers** first take the tag off, fence the other threads, and wait until they have seen each of them once outside a section that names the cell. So code that holds the exclusive lock needs to know
  nothing of tags. A shared locker leaves `SharedRead` on, and others then overwrite elements and holes even while it is the only holder. A lock bit is set only by a compare-and-swap of the four bytes that include the tag, or by the owner in a section.
  A waiter that is handed the lock takes an owner's tag off then. A shared tag is gone before its last section is, and until then only the held bit tells.
- **Watchpoints** are data, since nothing can be compiled again: the words that headers are compared with. Each VM has one for its own cells, and
  one is for the two shared tags. When the fences have used up their share of the time, the words are changed so that no cell matches. The threads
  then lock, and a tag is taken off with no fence. Each thread changes its own back, within 60 ms of use.
- **The collector** drops the tag when it visits a cell, and no cell matches while it marks. A sample of the locks that stubs take gives a tag again:
  the VM's own to a cell of its heap that no other thread has been seen to lock, and otherwise a shared one. That remembers the cell. A young cell that never had a tag gets that of its heap's VM
  when a stub of that VM first locks it, by a compare-and-swap that fails if a lock bit is set. So the cells that C++ makes have owners too.
  A `CellLocker` does the same for a promise, an array or a plain object, in the compare-and-swap that sets the held bit. `putDirectIndex()` within the vector of such an array
  is a section, which releases the element and then stores the length behind a store fence.
- **Bursts** go on while other threads append to a `SharedWrite` array, if they rest on one load of its length. Such a loop sees the new length within
  about a million turns, after which it runs its generic copy. That holds if a reader or the collector has dropped the tag meanwhile. To grow the vector is to lock the array.

The first 92 VMs get a tag. The others lock, and so do all if the system refuses `membarrier()`. `logJSThreadScheduler` counts the locks, the cells taken and the fences.

## Striped tables

In a compiled program, a `Map` or a `Set` whose writers keep meeting other threads at its lock moves its entries to a `StripedTable`. Only `get()`, `has()`, `set()`, `add()`,
`delete()`, `getOrInsert()` and the first 64 compiled reads of `size` know of that. **Whoever else takes the owner's lock *settles* it** (`didLockCell()`): the entries go back into an ordinary table, in
order, and iterators see a table that has grown. So does whoever gets the lock back after a call to JavaScript or a wait. It is not striped again for twenty times as much work as that took.

A table stays striped after the contention has ended, until something settles it. Until then `get()` and `set()` can take about twice as long (18.5 ns in place of 9.4), also under a `Lock` or on one thread.
And one that is drained by `delete()` keeps its memory: 182 MB after three million string keys.

- A *segment* has the keys of one range of hashes, and a lock that is also its version. A full one is split by the thread that needs room, so no thread ever copies the whole table.
  The segments are a list, and the directory is only a hint into it. A table whose directory cannot grow or would get too sparse is settled.
- A lookup writes nothing but, rarely, that hint. An overwrite is a compare-and-swap of key and value together, and whoever moves or deletes an entry takes its key first.
- An insertion stamps its entry with the monotonic clock, under the segment's lock. Settling sorts by that. Where the clock is coarse or slow, stamps come from one counter.
- Settling can neither throw nor collect. So a striped table keeps addresses in the cage, without pages, for an ordinary table with all of its slots (`LargeCellReserve`). If those cannot grow it is settled,
  and the ordinary table throws. The sort does without its buffers if `malloc` has none. What is still fatal is a `malloc` that has no room for the heap's list of large cells or for the helpers' task.
- A table of 2048 segments or more is settled with up to 15 helper threads, which have no VM. Segments are not merged when they empty.
- A table that has string keys when it is striped keeps 16 bytes beside each key: the characters of a short Latin-1 string, or else the hash. A lookup of a short string then does not touch the stored one.
  For that, a table of 8192 entries or more is also striped without contention, once a thread of another VM than its own has sought two and a half short strings for each entry. That waits for
  the thread's next write, since a table that is only read may have readers which were compiled for one thread. It is off with `useJSThreadMigration`, where the VM does not tell whose table it is.
- Contention is recorded by address, so it is forgotten at a collection that could have freed the table: its first, and each full one.
- To machine code a striped table passes for a table in the image, which it leaves to the runtime in a program with threads. So code that is wrongly taken to be unshared
  gets the right answer or traps. `--contendedWritesToStripeMap=1` stripes every table that the runtime writes to, which tests that.
- No operation declares that it settles, since another reader can do so at any moment. All that code can keep of a striped table is the pointer to it. Each user of that tests
  `keysAreInImage`, or that the table is not `Live`, and settling changes neither. A place is found only in a live table, and its user loads the pointer anew (`storageWithPlaces()`).

## `ThreadLocal` in compiled code

A thread's values are in a `WeakMap` of its `JSThread`, and the main thread's in the `JSThreadLocal`. `RecentThreadLocals` remembers where 32 of them are. Compiled code finds the place in that and reads or
writes it without a call. The table is one for each VM, and is emptied whenever a place in it can go stale: when the VM goes on with another thread, when the map gets a new table and at the end of each
collection. A thread can go on on another VM after any call, so the table's address is loaded again behind each.

`ThreadLocal.prototype.value` is not configurable. Otherwise a program's `box.value = x`, where the compiler does not know the box, would cost every `ThreadLocal` its fast path.

## `Lock` in compiled code

`hold()` is a function of the prelude, which the walk copies into the caller together with its callback. The methods of `Lock` and `Condition` are constants unless the program writes them.
Where the receiver is not proven, the names `hold`, `wait`, `notify` and `notifyAll` open a guess at the callee.

Each hold has a `CompiledHold` in its frame. They are chained from the VM, so that a termination can end them, and so that `asyncWait()` can say that one has lost its lock.

Taking the lock is one compare-and-swap. Letting go is a release store and then a test for waiters. On x86 that test can miss a waiter which has not yet seen the store, so the waiter that set the flag looks
again for a moment, and after 1, 9 and 73 ms. Then it makes all threads fence (`membarrier()`), looks once more and sleeps for good. If that is refused it keeps looking. A lock that has been used
asynchronously fences at each release instead. So does every lock where the system has no such call.

The host's library has a lock of its own for a few statements that call nothing (`LibraryLock`), one for all objects of a heap. It is taken by a compare-and-swap that
acquires and let go by a store that releases, so nobody wakes a waiter: that spins, yields and then sleeps. Its holder is neither terminated nor preempted.

## Memory order

Why the protocols above hold on ARM64. An emulator on x86 cannot show a missing fence. Generated code says which order it needs with `OrderingAssembler.h`, which on x86 only adds something between a store and a load.

- **No loop waits for a store-exclusive** where the processor has LSE: a thread that keeps storing to the same cache line can make it fail every time. Compiled code asks at run time (`withLSEOrElse()`),
  as the engine's C++ does, or makes one attempt and leaves the rest to C++. On ARMv8.0 there are only the loops, and progress is up to the processor.
- **A section** begins and ends with plain stores, and has no barrier for its own sake. The locker's fence puts the first store before the load of the header. The last store can be seen before the rest of
  the section has happened, so a locker that has seen it fences the owner a second time (`fenceBehindSections()`). So does one that finds no section left after a watchpoint has fired.
- **An owner acquires nothing.** Only it sets its tag: at birth, under the lock, or by a compare-and-swap that acquires. Any other thread takes the tag off before it stores. A shared tag can be
  from any thread, so the loads behind it depend on the header, or follow a load fence.
- **Inside a section** the length, the order word or the structure is a release store. So is each value in a run of new fields. An owner that sets the held bit to move or convert has a store fence behind it.
- **An owner releases nothing by locking** or by entering a section. So a store that another thread synchronizes with, without the lock, keeps earlier loads in front of it too, and not only stores:
  the status of a fulfilled promise, and the continuation that names a frame's waiter.
- **A slim closure** gets its header and its word from one `stlxp`. A call loads the word once and tests that. Other code makes the load of the type depend on the word, and the load of the butterfly on the type.
- **`Lock`** is taken with a load that acquires, and released with `stlr`. The test for waiters is `ldar`, which cannot pass that store, and a waiter sets its flag and looks at the lock with sequential
  consistency. So one sees the other, and no waiter has to look again. `ldapr` would not do. QEMU 8.2 on x86 lets `ldar` pass `stlr`, so a wakeup can be lost there.
- **Reads without a lock** load the header, the value and the header again, with the loads kept in order: in compiled code mostly by address dependencies, also from the length to the element. A writer has a store fence behind setting the held bit and clears it with a release, so a reader that saw
  one of its stores sees a changed header or a finished write. A slot that is loaded once for a test and a use has the load fence on the edges of the test. An inherited value is reached through the
  cache entry, by an address dependency. An accessor, a trap or a `Symbol.hasInstance` method is other code, so the stub has a load fence before it calls one. So has a call with the elements of a shared list.
  `lookUpInSharedObject()` loads the lock and the structure apart, so it can see a structure that a locker has just stored. There is a store fence between the storage and that structure, and a load fence behind it.
  The stubs have that load fence behind a place too. Without a slot they have it behind the order word, behind the test for a dictionary, and before each step up the chain.
- **The second length** of an element's read is loaded behind the last header, so it is no older than what a locker has stored, and no later read finds an older one. A section that lowers the length
  keeps that store in front of the element of the next append: `pop()` releases the hole behind it, and a store to `length` ends with a store fence.
- **A loop** fills, reuses and empties its slot with a release. It has a load fence behind a hold by the shared bit, and none behind a hold by its own tag. One that has been told to fence looks at the lock
  with `ldar`, while a writer sets the held bit and reads the slots with sequential consistency. A turn does not order a length and an element. So a loop reads a list that others append to only if it has loaded
  the length in front of its turns, with a fence. Any other closes the list (`loadsOfTurnStayInOrder`). A vector is loaded and stored in whole elements.
- **The length and offset of a view** that cannot be resized change only with the other threads stopped, so a stub reads them as plain words.
- **A field that moves under the lock.** There is a store fence between the new order word and structure and the emptying of the slot. `GetSharedAtSite` has a load fence between
  an empty slot and its look at those two. A cached read of an extra property ends with a load fence, so a later load of the slot finds it empty.
- **The copy that `sort()` takes** is made while others may overwrite elements, and is read as the thread's own. So there is a fence that acquires behind it.
- **A recent `lastIndex`** is a number, stored as one word, so it publishes nothing. One that has become read-only gets its value first, and has a load fence behind the test of the flag.
- **The `RegExp` of another thread** has its code of the image before it is published, and keeps it. Its atom is stored once, behind a fence, and reached by an address dependency. Its minimum size is zero or right.
- **Weak tables.** Every load of a reader acquires. A writer fences between value and key, and behind making the version odd, and it releases the buffer, the capacity and the version in that order.
- **A copy in line** has a load fence behind its test of the order word. A plan of `Object.assign()` for a shared target has a store fence in front of each field and of the order word.
  An added key order is fenced when it is made, so any store of an order word may name it.
- **Stubs with a `LockOfOperand`** make the accesses of the C++ that they replace, under the same lock, and run the barrier after it.
  The definition of a private name fences before each store of a structure or an order word, and reads its record in the class token by a dependency.
  A step that finds the end of a table or a deleted entry loads the count, the lock and the status in that order. C++ replaces a table with the held bit set, and a section
  stores a count of zero, a capacity of zero, the status and then a pointer in place of the count. So a count other than zero, of a table that is unlocked and live afterwards, was true when it was loaded.
- **Two `Map`s or `Set`s of a compiled program.** A writer takes the lock or a segment with a compare-and-swap that releases. A reader begins with one that acquires, or with `ldar`, which cannot pass that. Where one side
  uses a tag, the other fences it to take the tag off. The lookup of a weak table begins with a plain load, which cannot pass `casal`. On ARMv8.0 it can pass the thread's change of a `Map` or a `Set`.
  C++ and iterators find that a table has no storage without its lock, and leave its tag on. That is why the insertion that makes the storage has a full fence behind it,
  and why `findWithThreads()` has one in front of that answer.
- **A substring as a key** is read through words that never change, and its characters through pointers loaded from them. The table is locked meanwhile, or striped.
- **Striped tables.** A segment is a sequence lock. The writer has a store fence behind taking it, fills an entry with a release and lets go with one. The reader acquires the version and has a load fence before
  it looks again. That first load is sequentially consistent, so it does not pass the thread's own insertion into another segment. An overwrite and the taking of its key are atomic operations on the same bytes.
  Segments and directories are filled, fenced and then linked, and are reached by address dependencies.
- **A stamp** (`StampClock::take()`) is read behind `dsb` and `isb`, since no `dmb` orders a read of the counter. Its writer waits for the next tick before it stores, so whoever has seen that store gets a greater stamp.
  The stripes of a `lastIndex` are entered, fenced and then announced by the per-cell bit, which has a load fence behind it.
- **The scheduler.** Where one side publishes work and then looks for a sleeper, while the other says that it sleeps and then looks for work, all four accesses are sequentially consistent. A load that
  only acquires is not enough, since it can be compiled to `ldapr`. The frames of a fiber are used by one kernel thread at a time, and by the collector while that is stopped.
- **Moving Threads.** A fiber, its frames, a stack that is lent and all that the Thread has written change hands under the lock of a `ReleasedFibers`, after the carrier has left that stack.
  `isReleased` is tested again under the lock, and a waker that finds it clear too early goes through the inbox. A `Published` is stored with `stlr` and loaded with `ldar`, which cannot pass it.
  That orders `m_mayHaveThreads` before the test for a termination, and an offer before the look for a worker.

## Code

A function's bytecode is generated once, by the first thread that calls it, under the lock of its `UnlinkedFunctionExecutable`.
Different functions and scripts are parsed and generated at the same time, and threads link their copies of a function at the
same time. `EngineLock::Code` is held for the rest: linking and installing the first `CodeBlock`, generating built-ins and direct
evals, decoding cached bytecode, and any use of the TDZ environments and `Decoder`s, whose references are not counted atomically.
A function keeps its bytecode for as long as it lives, and without the JIT its `CodeBlock`s too ([with it they age](ThreadsJIT.md#the-collector)). The exception is a debugger that attaches before the first thread
is started: it has all code deleted at once, while the VM is idle. A later one can pause only in bytecode that was generated for a debugger, whose optimized code its VM throws away.

Linking defers collections, so none sees a half-linked `CodeBlock`. It only reads the global object: a lazy property of it is made by
the first use.

A `LazyProperty` is initialized once, under `EngineLock::Code`, and other threads see the value when the initializer has returned. If
the initializer lets go of the lock, as it does to run JavaScript, a thread that needs the property waits in a `BlockingScope`. If that
would close a cycle it gets what the initializer has set so far, which may be null, as a reentrant use does.

Variables are read and written without a lock, also those that an `arguments` object is mapped to. A script's or an eval's global
declarations are checked and made under the global object's lock, as one step.

An error's `stack` is made by the first thread that uses it. If that runs JavaScript (`Error.prepareStackTrace`), other threads that
use `stack`, `line`, `column` or `sourceURL` wait for it as they do for a module that is being evaluated.

`Error.stackTraceLimit` and Bun's `Error.prepareStackTrace` are custom values (`ErrorSettings`). A thread copies one at its first use, and publishes the copy, if it differs,
when the next microtask checkpoint is over, when `join()`, `Atomics.wait()` or `Condition.prototype.wait()` blocks, or when the Thread ends or starts another. It has copies for eight realms at most. Stores are not kept to a Thread for good,
because a module installs its hook only once, on whichever thread loads it. The main thread's are held back too, or a Thread could save its temporary value.

## The interpreter

`LowLevelInterpreterThreads.asm` replaces the handlers that use an object's storage or that write to the shared
`UnlinkedCodeBlock`. Since no JIT takes over, it also installs those handlers of `LowLevelInterpreterAOT.asm` that need no compiled
code. Where one of those goes on to the ordinary handler, it must leave it no case that writes a profile of arithmetic. The prologue swaps in the thread's own `CodeBlock`.

Its property caches have no watchpoints, so no thread has to clear another's. An entry names the structure of every object from
the base to the holder, and they are compared at each use. That relies on an object never going back to a structure that has properties.
Behind the cache of each site is a table of the thread (`LLInt::PropertyCacheOfThread`), so that a site which sees many
structures takes no lock either.

## Tables and caches of compiled code

What compiled code makes at first use, and all threads must agree on, is made under one lock (`aot/runtime/AOTSharedTables.h`):
classes and their guards, the one closure of a function, string constants, template objects, built-in cells and global bindings.
Compiled code reads single words of these tables without the lock. No stub fills them.

- The slots of the image's identifiers are not among them. They belong to the process, and any thread fills one by a compare-and-swap that releases, with only plain locks and no
  allocation of a cell. So that may happen under any lock. Compiled code reaches the atom by an address dependency, and concludes nothing from an empty slot.
- The variants of a layout's structure are found without the lock, so a class is told of another prototype before such a variant is filed. They are filed
  behind a release fence and loaded with an acquire. An outgrown table is freed at a later growth, after a collection has stopped its readers. Threads other
  than the home's make a variant with extra properties and the usual prototype before they take the lock.
- Classes stay lazy until the first thread starts. Then those that have been evaluated get all their members, and a later one gets
  them before it is entered in the tables.
- A lazily made built-in is entered as locked before it is immutable. Other threads do not take it from there until that and its initializer are over (`isBeingMadeByOtherThread()`).
- Static fields stay in variables. They move to properties with the other threads stopped, so each store tests its variable.
- A global is read at its place without a lock, and stored there under the lock of the global object.

Property caches belong to one thread, and test nothing above the receiver (`aot/runtime/AOTChainReliance.h`).

- A new value in a prototype is seen at once, because caches load it from its place. So class guards end before it is stored.
- Any other change of a prototype is posted to the threads that have looked at it. They drop what depends on it at their next poll,
  and in `VM::didSynchronizeWithOtherThreads()`, which follows locks, atomics, joins and waits, and precedes a shared access by name.
  Until then they see it as it was.
- If another thread has looked at a prototype, deleting its property or turning it into or from an accessor stops the other threads.
  So it does on the global object. On a prototype, so does replacing a getter or setter, or a value together with `writable` or `enumerable`.
- The filters of `instanceof` are such caches. C++ says that it relies on each prototype before it reads its link under its lock, so a change is either
  seen or posted. The stub asks no filter while changes are posted, and what it adds to one it finds from the filter's own structure.

A proxy caches nothing about a handler that is a compiled object. So a call through one without an `apply` trap keeps a native frame, and
tail calls through it can run out of stack, which they do not without threads.

## Stopping threads

A thread says what may be done while it is stopped, and it is held only by whoever wants no more than that (`VMGroup.cpp`).

| Where the thread is | A pause of the collector | Any change |
| --- | --- | --- |
| At a poll, in a `BlockingScope`, or without its API lock | yes | yes |
| In an allocation, waiting for a collection, or blocked with `WhileBlocked::Collect` | yes | no |
| At a poll or blocked, with collections deferred | no | yes |
| Waiting to stop the others | if an allocation there would allow it, or it is about to wait for the collector | yes |
| Holding a lock or waiting for one, in a destructor, or anywhere else | no | no |

"Any change" is `runWithOtherThreadsStopped()`, for the few changes that cannot be made under one cell's lock (detaching an
`ArrayBuffer`, `haveABadTime()`) and for walks of the heaps.

A poll of compiled code declares no write. **So a stop may change only what the sharing analysis sees the operation change.** Once a thread has been started,
a prototype that begins to intercept indexes therefore has only its own heirs converted, by a walk of the heaps each time that it has any with elements.
To the analysis, each use of a property of such an heir reads the elements of its prototypes.

A trap in compiled code changes the protection of the thread's poll page, which interrupts every core of the process. So for a
pause, a thread that has just been allocating gets up to 200 microseconds to stop by itself, when it needs its next block.

A thread in native code that does not say so is a straggler. It may be waiting for another thread, so only whoever
wants the stop waits for it: the others are let go, the stragglers are gathered first, and the stop is tried again. Nothing is collected meanwhile.
Of hundreds of threads on busy cores, a straggler may only lack a core. So once 64 MB have been allocated past the limit, the others are kept for
5 milliseconds for each thread per core, up to 100, before they are let go (`patienceWithManyThreads()`). Threads
that allocate are slowed down more and more, and a synchronous collection gives up after three seconds. "Any change" never gives up.
In a compiled program that goes for each search with a pattern that has code in the image, however long the subject is.
So stop the others before deferring collections. In the other order, a thread that waits for a collection holds up the stop until it gives up.

## Collection

The root's heap decides when to collect, from what all heaps have allocated, and answers for all of them when asked for a size.
Each allocating thread adds a share to eden, as large as keeps pauses at 3% of the time, up to `maxEdenSizePerJSThread`
and four times the smallest size of the root's heap (4 MB with `--smol`).
No heap can use the blocks of another, so a thread that is well past its share starts
a collection too. Each heap scans its thread's stack, against the blocks of all heaps. A new VM joins a collection that is
under way as if all its cells had been allocated since that began.

Without threads, eden can be twice the old generation or more. Cells do not move, so a heap that is growing ends up with all the garbage of
its last eden as holes. Once a thread has been started, eden is limited to an eighth of a heap that is not small (see below) (`updateLimitOfEden()`), but to no less than
32 MB (a 32nd of a small machine's memory), than the threads' shares, than what keeps its pauses to a tenth of the running time, or than
the last full collection freed of the old generation. The point where marking stops being concurrent still goes by
the size without the limit. A full collection that is due waits for less than a whole eden, so a heap that only grows has more of them.

Every eden collection raises the limit that makes `Heap` ask for a full collection, so with a limited eden that comes when the old generation is about four times
what was alive. Above 64 MB, twice as much is enough (`fullCollectionOfLargeHeapIsDue()`) if, going by the last cycle, as much is dead as was alive. A heap
that has only been built up says nothing about that, so there it is enough too if a full collection is expected to take less than an eighth of the time since the last one.

The thread whose allocation starts a collection stops itself and conducts the first pause, which usually is the only one. The
collector thread conducts everything else: concurrent marking and the pauses after it, collections that were asked for, and a
stop that takes more than half a millisecond, because a straggler may be waiting for the thread. While the system refuses the collector
thread, `new Thread()` throws, and the root conducts whole collections where it next allocates, sleeps or waits for one.

If there is a core for each, the threads that a pause interrupts spin and work for the conductor (`HelpingThreads`). Each runs the
concurrent constraints of its own heap, marks from there, takes part in what marking is left, and resets its own allocators and
the caches of its view, which therefore must not count on being alone in `removeDeadEntries()` or `clear()`.
One thread too many still counts as a core for each, here and for the shares of eden. The last to stop then sleeps.
One that gets no task sleeps within a millisecond, and the conductor does its part. The other weak tables
and the epilogue are still done by the conductor, heap after heap. A thread that conducts or helps is a thread of the collector and
has no current VM (`ActAsCollectorScope`), except that of the heap whose caches it finalizes.
The embedder sets its own thread-local VM aside too (`willActAsCollector()`), so that
callbacks find what they would on the collector thread. Only `JSLock` itself still names the thread as its owner. A thread near
the end of its stack neither conducts nor helps.

Before they leave, the markers reconcile the code blocks, executables and symbol tables of the root's heap, as without threads. The conductor does that alone for the other heaps, and for [a small one](#small-heaps).
The markers also free the `ArrayBuffer`s of any heap that has many. A blocked thread can drop a reference to one meanwhile, so its count changes atomically in a pause too.

A pause that follows a concurrent phase which ran out of work may mark for twice as long as all such pauses before it took together,
so a collection ends however fast the threads dirty their tables. No other pause grows with those before it.

On fewer than four cores, `SpaceTimeMutatorScheduler` stops the program every other millisecond while the collector marks. A group with threads is
spared that until it has allocated a quarter of what survived the last full collection (at least 8 MB), or used half of the headroom.

With threads, `SoloMarker` marks in every phase. Without them it never runs: it can be faster, but a collection then often takes more rounds or more memory. While threads run, it blackens a batch of cells, fences once, and only then reads
them, their `StructureID`s included. It sets marks atomically unless `Collector::marksAloneBesideMutators()`, which it asks again whenever it has donated.

Where `numberOfGCMarkers` defaults to eight (not on Apple silicon), it is raised to half of the
cores, up to 16. Whatever it is, markers beyond the eighth are only started when there is a gigabyte to visit.

A `WeakMap` with 256 buckets or more is scanned once in a pause, in pieces that the markers share (`LargeWeakMaps`). Later rounds
and the end of the collection only look at the entries whose keys were not marked then.

While stops keep taking more than a millisecond, the cores are taken to be busy (`coresAreBusy()`): no thread conducts or helps,
and any thread may use all of eden. That ends after at most 17 quick stops in a row. A straggler has the same effect.

A heap keeps its empty blocks for the next cells. If it has had more than twice the blocks that it needs for 100 ms, its thread sweeps all of it and frees those
(`sweepForAWhile()`). That takes hundreds of milliseconds for a large heap, so a thread that does not sleep does it in slices, a tenth of the time. They take 200 microseconds, or up to two milliseconds if it allocates little.

Destructors and weak finalizers run on the thread of the cell's heap, while the others run. The exceptions run in the last pause,
because they unlink things that threads share: structures, code blocks, executables, symbol tables, and the rare data of structures and functions. A thread
that sleeps is woken to free its dead cells. An eden collection skips the roots and caches in the `VM` of a thread that has not run
since the last collection, so no other thread may store a cell there, except in `actAsEachVM()`. Cells are never
allocated in the heap of another thread, not even there: an allocation can run finalizers. So no view of an `Instance` is
created there either: for a stopped `VM` that has none, `aotInstance()` is the home instance.
Every pause stops the allocators of each heap that has allocated since the last collection. Those of a thread that does not run stay stopped through all pauses of the collection, and it resumes them itself when it runs again (`MarkedSpace::vmWillRun()`).

The debugger and the sampling profiler see one thread. An attached debugger is not told of a script that another thread loads, or of a native function that another is the first to use. Without the JIT it does not pause in native functions. Heap snapshots and the control flow profiler see all. There is no type profiler.

## Small heaps

Most of the memory of a small heap would be eden. So once a thread has been started, eden is kept small (`decideOnSmallEden()`), unless the heap
has been above 64 MB in the last five seconds, or more than half of the last eden survived, or more than a quarter of each of the last two. It trades
time against the memory of the process, at one percent of time in pauses for six of memory (`weightOfTime`). That overstates the time: a smaller eden
also has fewer page faults and cache misses.

- Eden is at least 1 MB for each allocating core, a quarter of the heap, and eight times what survives. Beyond that, it grows with the part of the pauses that
  a larger eden would save: their fixed work, and marking cells that were merely in use at the time (`sampleEden()`). It goes by the median of five
  collections, and that part stops at about the size of the rest of the process. Where the cores are busy, stops are slow and eden gets as large as that of any heap.
- A full collection comes once the old generation has grown by half, and what it is expected to free is worth the time that the last one took.
- Marking stays concurrent for as much allocation as with the largest eden. So a program whose collections outlast their first pause saves little memory.
  That does not hold after an eden collection in which most survived, also one before the first thread: the heap would grow to a multiple of what is marked meanwhile.
- A thread that has allocated more than its share sweeps in its epilogue, and frees the empty blocks beyond that share.

Whatever the size of eden, if a program that is compiled or uses the JIT has a small heap (`heapIsSmall()`) and less than 2 MB to mark for each thread that helps, no other marker is
woken in the first pause. That may last `minimumGCPauseMS` for each of them, up to eight. If they have more than half of the cores, it may last 16 times as long, up to 4 ms, where that is longer. What is left is marked concurrently.

## The heap of compiled code

All heaps of a group take their blocks from one cage, so a narrow reference means the same on every thread. Allocators, the
remembered set and the `StoredCellLog` are per thread. Nothing that threads share may hold a `LocalAllocator`.

When the cage is full, each thread that needs a block gets a share of one reserve, and its own `RangeError` if that share lasts until its next poll. The collection
before that frees the empty blocks of every heap, since their threads may be blocked. An operation that holds a lock or defers collections cannot collect
first, and cannot use the garbage of other heaps. So it can get the error with little alive, and ends the process if it needs more than the reserve has for it.

With `BUSE(HARDENED_MALLOC)` freed memory stays with its kind of cell, in lists that all heaps of the group share (`RetiredMemoryOfGroup`).
So a cage that one kind has filled has room for that kind on any thread afterwards, and none for a new heap.
The group has one `RetiredPages`, so one order, one budget and one lock for all of those lists. A sleeping carrier runs no timer, so it releases
the pages in `sweepWhileIdle()` once no thread takes any. Pages are released without the lock. A thread that takes a piece waits only if that piece is being released.

Compiled code stops for other threads in loops, where it enters a function, and (for a collection only) in allocations. It does
not at the poll behind an operation or at a late frame setup, of which the optimizer knows nothing. A function that may be part of a
recursion therefore tests the stack at its entry (`emitSafepointAtEntry()`). Nor does it stop where it resumes a function. The stub that goes
from job to job returns behind such a function when a trap is pending, and the loops in C++ stop (`MicrotaskQueue::pollBetweenJobs()`).
So does a checkpoint without jobs, for the tasks of the host. They do not preempt: the job behind a long native call is often the one that
releases a lock, or memory, or a result. A stop still waits for the returns of a deep recursion, for a run of jobs without handlers
in that stub, and for a `FinalizationRegistry` with a native callback.

On ARM64, C++ and the interpreter fence when they have made a cell. Compiled code fences in front of a shared operation that may
store one, and where it calls or returns to other code, so cells that stay with their thread cost nothing.

A reader in C++ or the interpreter counts on the address dependency. Compiled code cannot: once it has seen an object, it loads what the plan
keeps for that object in the `Instance`. So it has a load fence behind a shared operation that can give an object or find a place filled, behind the
read of a binding that another thread may be initializing, and where other code calls it, returns to it or throws into it. Shared numbers and flags have none.
A tail call has no code behind it, so the stubs that stand in for a built-in called by value have the fence if they give elements, a value of a `Map` or a prototype.

## Memory of a thread

A thread's first blocks of each size come from slabs of the allocator that it shares with other threads, in whole cache lines, where the embedder's allocator allows it.

Half a second after it last allocated much or was left garbage, a thread that is waiting gives back what it can (`ThreadMemory`): it
empties the caches of its `VM`, and releases their pages, the unused pages of its blocks, of its stack and of the allocator, and
the empty pages of the tables of compiled code. A `HashedSlotTable` has hardly an empty page, so on Linux one of more than 512 KB starts again. The thread does that itself, where it could also have called JavaScript. A collection must
not write to a cache that is all zeros, which would bring the pages back.

## The instance of compiled code

Compiled code addresses everything relative to an `AOT::Instance`. Each thread has its own, a *view* of the realm's *home*
(`AOTInstanceViews.h`), so the instructions that allocate, poll, or read a variable or a cache are the same as without threads.

| Part | With threads |
| --- | --- |
| Module variables and their cards, class guards, the cells of constants and built-ins, global bindings, the method table | The same pages, mapped into every view. Only the home visits them |
| `struct Instance`, allocation sites, array profiles, property caches, the poll page, `VMState` | One for each thread, empty at first |
| The parts of `State` that make strings, structures, classes, closures and modules | The home's, under a lock. Their `m_state` is the home's too, so they reach the VM and the caches through `ofCurrentThread()` |

`JSGlobalObject::aotInstance()` is the calling thread's. A cell only leads to the VM that allocated it, so the stubs that enter
compiled code or catch an exception call C++ to find the thread's.

In a program that uses threads, compiled code does not start modules by itself. `AOT::Modules` does, under `ModuleLocker` and with a
`ModuleClaim` for each module. A member of it that describes a call on the stack belongs in `Modules::OfThread`.
A namespace object reads the plain exports of an evaluated module with that lock shared (`ModuleNamespace::SharedReader`).
`LoadsWithoutCells` is not used, since threads share a load through its records.
A deferred module, and what a module requires behind a top-level await, count as loaded at any time, so they may be seen half evaluated.

## Optimizing compiled code

An operation that the analysis calls `Sharing::Shared` is compiled like a relaxed atomic: it loads or stores where the program does, once, and nothing is
known of its place before or after. So `while (!ctl.stop)` sees the write, and no proof about a shared object is older than the last poll. All other
operations are optimized as in a program without threads, and so are shared ones in a burst (below).

- **Front end.** It runs before the analysis, and nothing checks the variables that it invents. One that it fills at first use has `KeepsFirstObject`:
  a shared store to it is a compare-and-swap, any other a plain store, and the code reads the place back. A declaration that it splits stores the variable
  last. Modules that may run again are instantiated under one `ModuleClaim`.
- **Walk** (`aot/walk/AOTWalkSharing.h`). Around a shared operation the state forgets what it touches, and the loops around count that as written. Its stores
  are not undone for an iteration to run again. What is built for it says `isShared()`. It asks the guards of classes again, even if its holder is new.
  An access by name asks for shape, prototype and extra properties in each turn, so outside a burst its loops do not count those as written. They keep the tests of
  their own lists, and so their typed copies. Only the layout of the holder, which never changes, may be asked in front of the loop.
  Only a store that directly follows a store to a slot of the same object keeps that one's tests (`isInRunOfStores()`).
  In `a.name === b.name && a.rare` the slot may be tested before the strings are compared, by tests that stand alone as the read would (`testAheadOfRead()`).
  A read of a field takes the value of the same read in front of it if no other access of memory, no poll and no loop head lies on any way between them (`findSharedReadJustMade()`).
  That is one of the orders in which the two loads could have run anyway, on any processor.
  A record of a shared operation that reads anything that threads can change is shared unless `readsWhatWasNotForeseen()` has a reason against it, so a new opcode or heap needs no entry
  to be safe. That rests on its declared reads: a stub may answer only from what its opcode declares.
- **The ledger.** Many optimizations look ahead in the input, and a new one need not know of threads to be safe. The walk notes what is built for another
  operation than the one being walked, and which shared accesses took an address, a position or an older answer. If a shared access has not stood alone,
  the unit is walked again: that operation without guesses, then as written; that loop built once, then taken to do anything; at last the whole unit closed.
  `logsFaultsOfSharedAccesses` prints these. Asking `isSharedOperation()` in the optimization saves the walk, and keeps the rest of the loop fast.
- **Stray accesses.** The analysis speaks of an operation and its operands. A record that looks into any other object is stray: it goes back to the source of a copy
  (`f(...list)`, `Object.keys()`), does the work of another operation, or is built for a loop or a join. So is one-thread code of the library under a shared operation. It is a
  fault if a shared operation of the unit, in front of it or behind it, is given that object, unless the names that it touches are not raced or a burst covers it. Objects
  are matched through joins, and by the path that they were loaded over. A closed unit that still has one fails the build, also if the alarm is false.
  These are not checked, so an optimization that does one of them has to ask about sharing itself:
  - What the back end fuses, and a copy that Plan or the front end leaves out.
  - Tests of a shape, of a kind of storage or of a first store, and the reads that return a result field by field.
  - An object that is loaded again over more than four steps, or by anything but a read of a variable, a name or an element.
  - A name whose bit in `LocationMasks` is also that of a name of the same object which is not raced.
  - A stray access in a shared form, which corrupts nothing but may be late or torn: under a shared built-in or iteration, on the rest list of a callee if that list
    is shared, and in a closed unit unless the build has `--aot-check=Validate`.
- **Accesses that the program never makes.** The analysis does not see them, and a shared form does not make one safe: the only thread that uses an object writes it with no lock.
  - A program with threads has no `PrefetchElements`, whose steps go by names. The prefetch for a merge of strings reads only the lists that the loop reads.
  - **The invariant for loops:** an access is made in front of a loop only if the analysis, had it seen that access there, would have made no other access `Shared` for it.
    If it would have made this one `Shared`, the access must have its shared form. Of the objects that are published, a thread reads there only those that threads are seen to read.
    So it does not matter which branch, call or fold the access came out of, or what was said of the operation that it stands for.
  - `EarlyAccesses` checks that for each record that the walk builds there. It traces the operand through the loads that were built, back to a variable or to a value that the program
    has computed by the time that it comes to the loop. `SharingAnalysis::Graph` has the objects of that value, what they hold, and the risk of one more access on each side.
    Only listed operations are traced (`isTraceableForEarlyAccess()`), since the walk may stand another kind of object in for a value, as it does for `Object.entries()`.
    An operand that cannot be traced is unsafe. A plain invariant then stays in its turn, and anything else is a fault of the loop.
  - The back end loads a list's storage on the way into a loop that pushes or pops. It asks the same of that load (`Code::isListReadableEarly()`).
  - A test of a structure or of a first store and a read of a binding that is stored once need no shared form.
  - Not judged: tests of a type or of a cell's header, the guards of a class, a promoted variable itself, and an operand that cannot be traced where the library reads it for a loop of its own.
    Nor is anything judged without the analysis, when every write to what two threads can reach is shared. An optimization that reads ahead outside a loop has to ask for itself.
- **Back end.** Loads are forgotten at a shared operation. In its unit no load is made a second time or folded into an update of memory, as the second
  might find a value of another type. A loop with a shared operation is at most unrolled. A test that a slot holds its declared type loads the
  slot for the read behind it (`loadsSlotOnce()`), and the unit is compiled closed if anything comes between the two.
  A jump is not threaded past a repeated test of a word if a load that may be of the same word, or a patch, lies on the way: it may have found a later value.
  For the same reason a load is not fused into a user behind such a load, unless it is of an element of a view.
  A loop over rows is left as written, with or without a shared operation, if its other form would read a list ahead of a test of the turn (`readsAheadOfTest()`).
  That rules out sums and maps that take a row for each turn, and all nests and tiles. Sums of columns and gathers without a test remain.
- **Arithmetic outside loops.** Each element is read [without the lock](#elements), where the program reads it, and gives NaN unless it is a number in the vector. Then the
  statements since the last store run as written, and the values that were read are dropped. A store is made where it stands.
- **Views.** Their elements are as those of a `SharedArrayBuffer`, and loops over them are still vectorized. A loop whose exit tests one element reads it in
  each turn; any other wait needs `Atomics`. Vector and length are read at each access only if the program can detach or resize a shared buffer.
  Variables that hold views of one buffer share a mirror only if they are `Confined`, and only such an element is carried from a turn's store to the next turn's read.
- **Proof checks** do not read a shared place a second time, and in a program with threads they ask no guard of a class again. Any thread can end
  one, even by a store to an instance that only it has. Nor do they repeat the tests that an operation, a run of stores or a burst has made of a shared object,
  or ask for the shape of a shared array at an element or its length (`otherThreadsMayFailRepeatedTest()`). They ask for no shape in front of a burst,
  and for none of a shared argument of a built-in whose call is not shared. Of the names of a shared view, a read of its length asks only whether
  `length` is still the built-in one (`readsLengthOfSharedView()`). Any other fact that an operation has kept of an operand is checked.
  The table of a lookup in a loop is checked unless the lookup loads it anew, as it does a striped one.
- **Link and Plan.** What holds of every store, or of an object until it first escapes, holds with threads. What rests on nothing else running in between does
  not, and the ledger does not see it. So what is shared has no stable field, mirror, deferred definition, scalarized parameter or list freed by a
  store, and a program with threads has no version before evaluation. A callback that may run on a thread is not taken to run once because its wrapper tests a flag.
  Where the stores can race, an object or a class has escaped at the store that publishes it, not at the next call: fields, static fields and a `prototype`
  that come after that store are not taken to be there. See "What Link assumes of races".
- **Class guards** speak for all objects of a class, and a thread can end one for an object that only it has so far. So the guards of classes that several
  threads use are asked again behind each shared operation or call by which an object can arrive. A method that a guess reads to test it arrives only when the
  operation is over or another begins: until then the guards are used for the receiver, which was there before they were asked.
- **First stores.** A binding that is stored once stays as it is when it has been found filled. Until then another thread may fill it, so its read leaves a
  loop only behind a test. A promoted scope is read without the closure that leads to it, so its reads leave only the loops of functions that have the scope.

## Bursts

The typed copy of an innermost loop that calls nothing can be a *burst* (`aot/walk/AOTBursts.h`). It has the code that it has without threads, and no poll.
Every 2048 turns it *pauses* (16384 if it is vectorized), and goes on in the loop's generic copy if another thread needs it to.

- **Lists.** The test of a shared list's storage also shares its lock, through a slot of the `Instance` (`LoopHolds`), and every exit empties the slots. So shape,
  butterfly and length stay, and threads that loop over one list write to no common memory but its elements. The test fails rather than wait, and nothing
  locks or allocates while a list is held, so a burst is in no cycle of waiters. A pause ends the burst if a writer has set the held bit.
  A test for `null` or for a dead zone may throw if the unit has no handler for it: `operationAOTThrowAtSite()` empties the slots first.
- **Fences.** The loop fills its slot with no fence. It then holds a list that has its own tag, and whoever takes that tag off
  has to set the shared bit for it (`keepHoldWithoutTag()`). It also holds one that has the shared bit, unless it has been told to fence. A writer that finds
  the shared bit tells all threads to, fences all cores once, and reads the slots. A thread stops fencing after 8192 holds, once twenty times the length of the last such fence has passed.
- **Rows.** A loop that takes another row in each turn holds it by the comparison that tests its kind. A row that stays the same is read in front of the
  burst as a guess, and again once the list of rows is held.
- **Callbacks and strings.** The inlined loops of `reduce()`, `map()` and the like are bursts too. A string is read only if it is flat: a rope goes to the generic copy.
- **Writers.** Taking the shared bit back costs a writer the wait for the next pause, or a time slice if the loop's thread is not running. Loops do not set the
  bit again for twenty times as long as that took, up to 100 ms, and run their generic copies meanwhile.
- **Reads.** A shared field, variable or element that the loop does not write may be read in front of it. A pause makes those loads again, and ends the burst
  if one differs or cannot be made. So a loop sees a lasting write within 2048 turns, or 16384 if it is vectorized. It can miss a value that comes and goes in between.
  If the loop stores to other lists than the one whose element it has read in front, holding them tests that they are other lists.
- **Aliases.** `keepReadsInOrder()` keeps a read of an element, a field or a captured variable from giving an older value than an earlier read of its place.
  The order is at stake for a load in front and any other load
  that may be of its place, and for a read in a turn that takes an older load than a read before it did. Names, layouts, types, kinds of storage and positions a constant apart tell places apart.
  Otherwise the loop is walked again, and loads that place wherever the program reads it. A quotient, root, power or the like of such a load is computed again only if the bits of an operand differ (`findWhatIsRemembered()`).
  What is dear to load again shares one value instead: the later load takes the value of the earlier if holder and position are the same. That holds for rows, if the loop replaces none,
  for lengths, and for two like loads in front, up to 1024 pairs in a burst.
  Only if all that makes no burst are two lists tested to differ when they are held, so that the generic copy runs if they are one.

  The back end reuses no load of a turn, except that of a test for the read behind it. Vectors of one list are loaded from the top down, which is the program's order for each element.
  An element that all lanes take, and what is computed from it alone, is made once for a stretch. If a turn tests before it stores, it also ends the stretch if that element has changed,
  and one lane may then read it too, as in `c[j] += a[i] * a[j]`. Wherever else two reads of one element would not keep their order, the burst runs without vectors. The sums of several columns are used
  only where no place that they load once is loaded a second time, or where both loads are found to agree (`OwnRow`). Another thread may append to a list
  unless an older length of it could show behind a later one (`mayShowOlderLengthOf()`).
  All this rests on two loads of one address staying in order, which needs no fence on any processor. The elements of views are left out, as in a `SharedArrayBuffer`.
- **Built-ins.** The first use of a built-in object makes it, which takes locks, and can run code of the library or wait for another thread. So those that a burst
  passes or compares with are made in front of it. A loop that needs one which code of the library makes is no burst, since the program can tell when that runs.
  The symbols that it tests for are made in front of it too. A unit that would still make a cell while a list is held is compiled closed (`checkPureCall()`).
- **Lookups.** A property of an object with no known layout is read by a stub that may lock. So that is done before the first list is held, and a pause *lends* the
  lists while it looks again: it marks the slots, a writer empties a marked slot instead of waiting, and the loop takes each back by a compare-and-swap or ends.
  So nobody waits for a thread that waits in a lookup, and that wait is no safepoint. A lent list has `sharedBit`, since the lookup may lock and unlock that very list.
  Only the pause of a written turn lends or stops, since only it can leave for the generic copy. One between unrolled stretches hands over to such a turn.
- **Literals.** A burst appends only to a literal that no other thread can have: on each way from where it is made, it is only the holder of accesses that run no other code
  (`Bursts::isUnpublishedUpTo()`). Its room is reserved before the first list is held, by a guess at the length of the source. A turn that finds no room goes to the generic copy.
- **Stores** are made in their turn and never undone. One that the walk would undo is made behind the turn's last test instead, and the lists that are read in
  between must then be other lists, unless the two positions are a constant apart. Nothing in between may throw.
- **Counting.** A loop that asks `i < n` runs up to the nearer of `n` and its next pause, so a turn pays nothing. Another with a counter compares that with a word
  of the `Instance`, and the rest count down there. A pause enters the loop anew. A counter that cannot get to a pause needs none.
- **Fields that may be deleted** are read, but not stored to. The read takes the word that its test has loaded, so it is one load, as outside a burst.
- **Views** are not held, and can get a `length` or a prototype of their own without a stop. So a pause repeats their tests. The analysis counts that as a change of storage.
- **Stops.** A pause stops for a collection, and whoever wants one of its locks meanwhile takes it. That ends the burst, and so does any other stop.
- **Preemption** happens in a pause too. The other Threads of the VM need the slots, so the lists keep only `sharedBit` and a version in a hashed table, which a locker moves on.
  The burst goes on if all are the same and nobody has stopped the threads for a change. As after a collection, it may go on in written turns, not unrolled or vectorized.

The walk builds a burst on trust, and `Bursts::findFault()` checks the swept code against a list of opcodes. At a fault the unit is walked again without that
burst. A burst is unrolled and vectorized. Of the rewrites of loop nests it gets only the sums of several columns at once, which hold no list while they store.
One that has ended begins again only when its loop is next entered.
Where a list may be held, the back end makes only the calls that `BurstEmitter::checkCall()` lists, pure ones and throws. For any other it compiles the unit closed.

A compiler with assertions marks the thread from the begin of a burst to its exits. `LoopHolds::checkMayStop()` then fails wherever the thread may stop, wait, let go of its locks
or enter JavaScript outside a pause, whether or not another thread wants anything. While a list is held it may not get to the slow path of an allocation either.

## Which compiled programs have threads

One bit decides, `AdmittedCode::Threads`. The front end sets it if the code that it keeps uses the API. The image records it, the host sets the option from the image, and an image is refused if the two differ. The compiler asks `Program::usesThreads` or `StubOptions::usesThreads`, never `threadsEnabled()`, which speaks of the compiling process.

`aot/builtins/thread.builtins.ts` describes the API, and `buffer.builtins.ts` Atomics on properties. Those entries and overloads are marked `NeedsThreads`, and the table of a build without the bit does not have them. The front end resolves a file before the bit is known, so it emits plain reads of globals for these names. The five globals are `AlwaysLocked`, as `Object` is. The table of the run time has them either way, so `FixedNamesOfBuiltin` asks `threadsEnabled()`. In the table of the front end they are not locked, since it takes a locked name to be there.

To compile any program with the bit, pass `admit=Threads` to `testaot` or `--aot-testing=Threads` to Bun.

## What compiled code takes to be shared

`aot/facts/AOTSharing*` runs behind Link in a program with threads, and says of each operation, variable and layout whether it is `Confined`, `ReadOnly` or `Shared`. Only what is `Shared` gets other code than in a program without threads. `bun compile --explain=sharing` lists those places, and `--aot-testing=ShareEverything` turns the analysis off: try it first when a compiled program with threads goes wrong.

`Flow` finds the objects that each operation may touch, by inclusion constraints over the bodies as they were read. An object stands for one allocation in one activation. A function has separate activations for the main thread and for other threads, and one for each path of calls while a budget lasts. The built-ins that move objects have models, and the others go by their rows in the table. The library, evaluated text and native code that keeps what it is given are *unknown code*: what they get has escaped, and what they hand back is the one Unknown object.

`Classifier` then asks three things of each access. It can race only if all three allow it.

- **Where does it run?** Off the main thread if `new Thread` leads to it, or if it follows a reaction to a promise that another thread may settle. That is more than can happen: only a reaction of a Thread that has ended moves. Unknown code is one function for this purpose: once a thread runs any of it, all that has escaped is `Shared`. By default that includes the library: see the next section. The `Side` of an activation does not answer this: threads run callbacks, reactions, generators and modules that were followed for the main thread.
- **When?** What runs before the first thread can start races with nothing. Nothing is known about when a thread ends, but for its result.
- **Is the object published yet?** Each step that hands objects to another thread is an event, an object has the events that can publish it, and a reference has the events that may have happened since its object was made. So the code that fills an object and then publishes it stays as it is.

A module of start-up *starts alone* if every other one that may start a thread waits for it. None does if unknown code may start a thread and may run during start-up without being called: code from disk, a Worker's script or preload, or what `import defer` evaluates at once. A module that can be found by name counts as a Worker's script if it, or what it loads, names `Thread` or evaluates text. Text that it hands to `node:vm` is missed, and the check below stops such a program if it is analyzed. Nor does one start alone that such code may load. The others run beside threads, and on them as soon as any thread runs unknown code, which every load of a module is. That does not rest on which thread the loader picks.

Locks play no part: an access under a `Lock` is `Shared`. A write that may add or move a property makes every access to that object `Shared`, and a store to a field that it was made with only those to that name. Making an object a prototype gives it another structure, and is a write of the first kind. It stays a read of a built-in, and of the `prototype` that a function or class begins with. The prototypes above it are read too.

A program that takes too much work is followed again more coarsely, and in the end not at all, which makes everything `Shared`. The same goes for test runs, modules that can be reloaded, and builds that admit a debugger. In the coarse attempts a full set lets further objects escape, and has the Unknown object in their place. That runs no unknown code, so a rule that walks over sets has to allow for what is hidden there. `--aot-testing=FollowCoarsely` makes only the last attempt.

Nearly every large program has a way to `Function` or to a computed global, and so to `Thread`. The analysis does not take that for a start of a thread, unless the program spells the name in a string or lets the constructor escape. Instead the image lists the functions that the program was seen to start, and `new Thread` refuses any other. The list may be empty, and a bound function counts as its target. The check does not rest on knowing the ways to `Thread`: a listed function that unknown code can reach is taken to be started by it, and where there can be no list, as for a built-in, unknown code is taken to start anything. The same goes for `Thread.current`. Its getter returns a stand-in that has the `id`, is not extensible and cannot be joined, so no object that the analysis follows can be reached through it. Where the program writes `Thread.current` in those words, the front end adds a call of a private function that gives the real object. If the program is seen to read it in any other way, or is likely to, there is no stand-in and the `Thread` objects escape.

All that an escaped object leads to has escaped, its prototypes, their methods and their constructors included, because native code has too many ways to hand those out. A thread that settles an escaped promise runs unknown code.

Unknown code is taken to have every built-in object. What the program stores on one escapes, and a lookup that reaches one may find an unknown accessor under any key that the lock leaves open. So `JSON.parse(text).id` runs unknown code, since the value may be an array. So does the use of a member that stays open. The executable locks every other member that a lookup finds (`staysOpen()`). An error escapes when its stack is made, for a hook that unknown code may have set.

A program that can load an addon or run unseen code is not analyzed, and no other may call `getProtectedObjects()` of `bun:jsc`. That includes one that calls `process.emit()`, imports a computed name or evaluates text, so what this section says of such programs holds only under `--aot-testing=AssumeNoAddon`, which `CheckSharingAtRunTime` implies. The host refuses an addon that is loaded out of sight (`ProgramTables::expectsNoAddon`). Importing a `.node` file counts as loading it, even if it is only for its path.

A lookup that may find what unknown code has added makes much of a small program shared, which would hide a mistake in any other rule from its test. So the tests also run with `--aot-testing=AssumeNothingAdded`, which takes unknown code to store on no built-in and no prototype. That is unsound.

An error that nothing handles is read, with all that it leads to, on the thread that prints it, and its getters run there. A `name` or `message` that the library has put on its built-in prototype is missed, and code there fails the main-thread check. If there may be a listener, a promise that may be rejected escapes. A program that may start a Worker counts as having one, since a Worker formats such an error with its custom inspect method.

The names `undefined`, `null`, `true` and `false`, and the integers that only a BigInt can spell, share the key of elements, because any computed key may be one of them. So an executable with threads refuses them on built-in prototypes, and refuses to store an object, a string or a symbol under them in a typed array.

A new built-in needs nothing here if its row is right. One that runs a callback on another thread than its caller's has to say that it keeps the callback. A new member of something that is marked `StaysOnCallingThread` needs a mark of its own if it keeps anything for the whole process.

### The library on other threads

Marks in the table let the analysis follow a few functions of the host on a thread (`Flow::holdsOnThread()`). None holds in a program that may have a listener on `process`, which one with `node:http` or `node:stream` may.

- `RunsNoLibraryOnThreads` (`setTimeout`, `setInterval`): the host leaves the warning of a delay to the main thread unless the program listens for it. An interval is a job that queues itself. A thread ends after its timers, or ends those that have no reference.
- `LoadsOnlyModulesForThreads` (`process.nextTick`): the callback is a job. The modules behind it are `Shared`, and the rest of the library at least `ReadOnly`. Not beside a module with `HooksModulesForThreads`.
- `RunsNoLibraryForPlainData` (`fetch`, reading a `Response`): all that the operands lead to is read. If that has a function, or an instance that is not marked, or has escaped, the call is unknown code too. Not beside such a module either. At present a `fetch` on a thread always ends up as unknown code, through lookups that reach built-in prototypes.

Otherwise those, and any `node:` module, are by default unknown code on a thread. One such call makes the whole library and all that has escaped `Shared`, on the main thread too. What has not escaped keeps its code. Of twelve small kernels (Linux x64, with assertions) eight took the same time for it, three 1.35 to 1.7 times as long, and one 16 times: `push` and `pop` on arrays that the main thread had emitted.

The rest of this section holds only with `--aot-testing=TellLibraryApart`, which avoids that cost only where no thread makes such a lookup. It is off because it trusts some forty modules, and a VM between two threads, to keep nothing that the marks do not tell of. Each review has found more such ways, and a missed one corrupts the heap.

With it, a program whose Unknown object comes out `Shared` is followed once more, with `Limits::tellsLibraryApart` (`AOTSharingLibrary.cpp`). The first answer stands unless the second finds that no thread runs unknown code. In the second the library's own code and objects are all `Shared`, and the program's objects only if they can get from one thread to another.

The table of built-ins says what each API does. An entry without a mark is unknown code, unless it has one of the three about threads from its holder.

| Mark or column | What it promises |
| --- | --- |
| `effectsLike` | This export of a module does what the rows of that other entry say. Its operands do not escape at all. |
| `OnlyForwardsToNativeCode` | And it runs no other code of the library. |
| `StaysOnCallingThread` | What it is given is kept, called and handed back only on the calling thread, or by way of an operand or its result. |
| `ReachesOtherThreads` | An exception to that, for a member. |
| `KeepsOperandsForAllThreads` | Any thread may call a function that it is given. Any other object escapes. |
| `LeadsToCommonObject`, `NamesCommonObject` | Its result leads to an object that all threads use, by a property of that name. |
| `WritesToOperands` | It may change a function or an object of the library that it is given. |
| `CopiesWhatIsWritten`, `ConvertsWhatIsStored`, `FillsOnlyViews` | `write()` keeps no view. A store keeps no object. Options are not written. |
| `HoldsOnlyPrimitives`, `IsPrimitive`, `IsListOfStrings` | What a read gives. |

What rows cannot describe, such as a stream, is *local code* when a thread calls it. That is a second unknown code, whose Local object stands for other objects on each thread. It is `Shared` only if it is published, or if something that has escaped to it is. On the main thread the library is still unknown code.

The two become one again, and the attempt is dropped, if the program may have put an object where the library finds it on any thread: by a store to a module, a prototype or another object of the library, by letting one of those escape, or by a store of an object to the Unknown object when that may be one of them. A function that is seen to be stored there is followed as local code instead.

So they do if a method is called on a prototype or on a member of an export, or a constructor as a method of its module. A thread that fails with the Local object does not publish it: without a listener the threads are terminated before the error is printed (`ProgramTables::endsThreadsBeforeFatalError`, set only if the second answer stands), and a listener publishes it anyway.

Local code can run after its thread has been joined, because a handle wakes the VM or the next thread gets it. So a part of a thread's result is published if local code has it, or if a callback or a reaction that local code leads to uses it.

A value of either world may be a method or a constant that all threads have. So beside local code every store to an unknown value is `Shared`, and so is every read of one under a key that another thread may write in that way.

### What Link assumes of races

The analysis needs Link's facts, so a rule of the scan or of Link that rests on nothing else running between two operations cannot ask it. Such a rule does not test `usesThreads`. It ends its condition with `assumeNoRace(program, function, { operations })` or `assumeMainThreadOnly(program, function)` (`aot/facts/AOTRaceAssumptions.h`), which say yes and keep a record. If the analysis then calls a recorded operation `Shared`, `computeFacts` runs the scan, Link and the analysis again, and the answer is no for all that an earlier round called `Shared`. After three such rounds, or once the analysis gives up, it is no for everything. The statistics of those phases add up over the rounds. Whatever else a round leaves in the `Program` must be harmless to the next, or be undone there.

This is not circular: up to the first race that breaks an assumption, Link's facts hold, so the analysis sees both sides of that race. So name an operation for every place that another thread would have to touch to break the rule, and keep `usesThreads` if there is none, or if the rule itself would hide one side from the analysis.

An `import()` on another thread can find a module unfinished ("Modules"). So Link takes no constant of an ES module to be stored before its readers run if an `import()` leads to that module.

Link follows what the function of a `Thread` returns to `join()` and `asyncJoin()`, so a result keeps its proven types and its small layout. `Thread.current` is a second way to the same object. If the program reads it, or unseen code can run, every `Thread` escapes with its result (`threadsMayFindThemselves()`). The program counts as reading it once it loses sight of the global object, of `Thread` or of its prototype, or may ask a `Thread` for its constructor. So it does once it writes on `Thread` or asks it for a name that is not its own, since that may run an accessor.

`Atomics` on a declared field with a written name expose that field and not its object: what the field holds escapes, and it may hold anything. Any other key or operand, and `waitAsync()`, let the object escape.

### Where it could be more precise

- Unknown code is all or nothing, and so is local code. One use of an unknown value on a thread makes all that has escaped `Shared`, on the main thread too. One stream that two threads use does the same for all that threads hand to the library.
- Nothing keeps code that is not followed from patching a `node:` module. So a program with `eval`, or one that both stores objects in unknown values and reads their prototypes, gets little from telling the library apart.
- Namespace objects of the program's own modules and iterator helpers give the Unknown object. Of Link's proven types only those of variables and of the results of a module's native functions (`nativeCallResult()`, which Link gives only if nothing else can be called there) are used to tell that it is a primitive, not those of parameters, fields and other results.
- In a program that may listen for uncaught errors, any async function on a thread counts as running the listeners, even if its promise is awaited at once.
- An operation has one answer for all activations of its function. The walk could ask for the one that it is inlining.
- No join is taken to end a thread, so the serial phases of a fork-join program are `Shared` after the first.
- A key that may be any string finds `constructor` and `__proto__`, and through them most built-ins. That is what exhausts the budget in small programs. The elements of a pair are not told apart.

### Checking the answers

Every executable checks two answers. Code of the program that is taken to run only on the main thread stops the process with "main-thread check failed" if it finds itself on another (`fillChecksOfThread()`). It looks where the run time enters it: at the start of a module's body, at the start of a function that a job or unknown code calls, and behind each suspension of an async function or body that is for the main thread as a whole. The library does not look, nor does a synchronous generator that is resumed, nor a function that only the program calls. So a callback is not covered behind a wrapper whose code threads use too. A module that is taken to start alone stops in the same way if its group has had a thread. Where in a body the first thread may start is not checked.

An executable built with `--aot-testing=CheckSharingAtRunTime` records which threads touch each object and variable, in the program and in the library (`walk/AOTWalkSharingChecks.cpp`, `runtime/AOTSharingCheck.cpp`). `test/aot/check-sharing-of-built-ins.ts` in Bun runs it on calls of the built-ins: use that whenever you add or change a row, and `check-aliases-of-built-ins.ts` beside it if the row says that a result is new or an operand is not kept. It prints the source positions and aborts if:

- two threads touch the same thing after it was published, one of them writes, and one of the accesses is not `Shared`;
- a thread other than the main one writes to what another thread has, and the write is not `Shared`;
- two threads touch an object or a closure whose layout is for one;
- a function runs that is taken never to run, or runs off the main thread and is taken not to.

The accesses need not overlap, and locks and `join()` do not excuse them, because the analysis does not go by those. A thread's result may pass to the main thread.

An object counts as published from when it was given to `new Thread`, or stored in something that two threads touch, or else from when a second thread first touches it. So if only native code hands it on, what its owner did before that touch is not seen, and the main thread is taken to have got a result until the other thread touches it again.

With assertions, native code counts too: taking the lock of a cell is a read, and changing its length, size or number of properties is a write. Native stores over a value or into a field of a layout, and detached buffers, are not seen. Functions are compiled without most optimizations, so this checks the analysis and not the walk.

## Without threads

Ahead-of-time compiled code has no test of the option. The compiler and the stub generators ask `usesThreads`, and for a
program without threads they emit the instructions that they would if threads did not exist. The entries of the table of built-ins
that are marked `NeedsThreads` are absent then, so a walk over the whole table has to ask `isAbsentWithoutThreads()`.

The C++ runtime is the same for both, and does test it: through `threadsEnabled()` or a locker, and in no other way. A test,
or a call of `vm()`, is two instructions, and a locker up to seven. `threadsEnabled()` is a constant to the C++ compiler, so below
one test the others fold away. On a hot path:

- Test once and leave: `if (threadsEnabled()) [[unlikely]] return fooWithThreads();`. In `threadsEnabled() && x` and
  `threadsEnabled() ? x : y` the compiler takes both sides to be equally likely.
- Or compile the function twice, with `JSC_DEFINE_HOST_FUNCTION_WITH_COPY_FOR_THREADS`, `JSC_CALL_WITH_COPY_FOR_THREADS` or `assumeThreadsEnabledIs()`.
  Measure it: a helper that was inlined for having one caller now has two.
- Ask for `vm()` where it is needed, or pass it on. The compiler neither moves the call into a slow path nor merges two of them.
- Capture by value in a lambda that only threads reach. `[&]` keeps the variables in memory on every path.
- What is inlined only by LTO keeps its tests, even below `assumeThreadsEnabledIs()`. Hence `InlineConcurrentJSLocker`.
- The DFG's loops over nodes are hot paths too. What threads need at every node goes into `forgetStructuresThatAreReadAgain()`
  or `foldNodeWithThreads()`, where it needs no test of its own.

Bun takes the larger functions that only threads reach out of a compiled program without threads, with or without `--trim`. They are listed by name under
`feature Threads` in its `src/trim/features/engine.def`. A call of one of them without the option crashes there, and nowhere else.

## Finding races

`JSTests/threads/resources/race-fuzzer.js` races random operations on the same objects, and looks for lost writes and stale values
as well as crashes. A new fast path or kind of cell gets a line in it. Run it in a build with assertions, with the collector's stress
options and with `--validateCellLocks=2`. `--sleepAroundThreadLocks=20` makes threads sleep between one locker and the next, which is
where a test and the access that relies on it come apart.

ThreadSanitizer does not see the interpreter or the fences, so it reports every object that is published by a plain store and every
read that is validated afterwards. The reports to look at are those of two writes, and of a write that comes after the read.
