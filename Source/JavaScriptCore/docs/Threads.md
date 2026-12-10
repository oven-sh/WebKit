# Shared-memory threads

With `--useJSThreads`, `new Thread(fn)` runs `fn` on another core, in the same realm and on the same objects. There is no
global interpreter lock. JavaScript runs in the interpreter or as ahead-of-time compiled code: the option turns the
JavaScript JIT tiers off.

The engine is large and was written for one thread. The design is chosen so that code which knows nothing about threads is
right by default, and so that the places which do have to know can be found by assertions, without a race having to happen.

## A thread is a VM

Every thread has a `VM` of its own. The VMs that share objects are a `VMGroup`. `JSGlobalObject::vm()` and `HeapCell::vm()`
return the calling thread's VM, so the pending exception, the stack limits, the microtask queue and every cache and scratch
buffer in `VM` are per thread, including the ones that are added tomorrow. What has an identity (the VM's structures,
symbols, sentinels, the atom table) is the group's.

Each VM allocates from its own `Heap`, without locks, and sweeps it. Cells point to each other across heaps freely. One
`Collector` marks all of them, concurrently with the threads, with the same phases and barriers as without threads. A VM whose thread has ended is reused by the next thread.

Each thread runs its own copy of a `CodeBlock`, linked from the shared bytecode. Inline caches and profiles have one writer.

## Objects

Every cell has a lock in its header, taken with `CellLocker`.

- It is recursive.
- It is let go while its holder runs JavaScript, and taken again afterwards. Code already has to assume that a call to
  JavaScript changes anything, so a whole built-in function can be put under one locker.
- Its holder does not stop for a collection, so waiting for it is not a point at which one can happen.
- Readers that contend stop writing to the header. They announce themselves in their own VM, and a writer waits for them.

Reads of named properties and of elements take no lock. They load the value and then check that the header has not changed and
is not locked. Replaced storage stays valid until the next collection, which cannot happen in between.

Things that are done once (compiling a function, initializing a lazy property, firing a watchpoint) are done under the group's
`EngineLocker`, which follows the same rules. It is never held while JavaScript runs.

## Elements

Whatever changes an object's shape, butterfly, length or sparse map holds `CellLocker`. Overwriting one element below the
length with a value that fits the shape needs `SharedCellLocker` only, so threads that fill one array do not take turns.
They do at the holes of an `ArrayStorage`, which counts its values. So dense arrays stay dense, as they do for compiled code, and
an empty array that is given a `length` gets the storage of `new Array(length)`.

A read without the lock loads the indexing byte and the flags three times: before it loads the butterfly, before it uses the
butterfly, and before it uses the element. They have to be the same each time, unlocked, and of an Int32, Double or Contiguous
shape. That is enough because of these rules:

- Shapes only go forward, so the same shape before and after means that no conversion came in between.
- `shift()` and `unshift()` move the butterfly's header inside its allocation, for `ArrayStorage` and for arrays with a start
  offset. A stale pointer to those has garbage for its lengths, so they are only read under the lock. `elementsMayMove()`, one of
  the flags, is set for good on an array that gets a start offset or that goes back from `ArrayStorage` to Contiguous.
- Named properties move with the header, and inline caches read them without the lock. So a short array that has any moves its
  elements instead, and a long one first becomes an uncacheable dictionary.
- Every slot of any other published butterfly is a hole or a value of its shape at all times, and the butterfly is not freed or
  reallocated in place before the next collection.

## Promises and generators

A promise changes under its lock. Whoever settles it, or adds a reaction when it is settled, puts the jobs into its own
microtask queue. A fulfilled promise is read without the lock. Combinators count their elements atomically.

An async function has saved its frame when its reaction is added, so any thread can resume it. The driver of a `for await` is
queued before that, so with threads the loop awaits a promise instead.

The state of a generator does not say who may resume it, because a `yield` stores it before it saves the frame. A generator is
resumed by the thread that exchanges its body for null, and is "executing" to the others. An async generator is resumed by the
thread that puts a request into its empty queue, and the others only add to the queue until it is idle again.

## Stopping threads

A thread says what may be done while it is stopped, and it is held only by whoever wants no more than that (`VMGroup.cpp`).

| Where the thread is | A pause of the collector | Any change |
| --- | --- | --- |
| At a poll, in a `BlockingScope`, or without its API lock | yes | yes |
| In an allocation, waiting for a collection, or blocked with `WhileBlocked::Collect` | yes | no |
| At a poll or blocked, with collections deferred | no | yes |
| Holding a lock, in a destructor, or anywhere else | no | no |

"Any change" is `runWithOtherThreadsStopped()`, for the few changes that cannot be made under one cell's lock (detaching an
`ArrayBuffer`, `haveABadTime()`) and for walks of the heaps.

A thread in native code that does not say so is a straggler. It may be waiting for another thread, so no thread waits for it:
the others are let go, the stragglers are gathered first, and the stop is tried again. Nothing is collected meanwhile. Threads
that allocate are slowed down more and more, and a synchronous collection gives up after three seconds.

## Collection

The collector thread conducts every phase. The root's heap decides when, from what all heaps have allocated, and answers for all
of them when asked for a size. The stacks are scanned once, against the blocks of all heaps. A new VM joins a collection that is
under way as if all its cells had been allocated since that began.

Destructors and weak finalizers run on the thread of the cell's heap, while the others run. The exceptions run in the last pause,
because they unlink things that threads share: structures, their rare data, code blocks, executables and symbol tables. A thread
that sleeps is woken to free its dead cells. An eden collection skips the roots and caches in the `VM` of a thread that has not run
since the last collection, so no other thread may store a cell there, except in `actAsEachVM()`.

The debugger and the sampling profiler see one thread. Heap snapshots and the control flow profiler see all. There is no type profiler.

## Without threads

Code that runs finds out about the option through `threadsEnabled()`, or through a locker, and in no other way.
