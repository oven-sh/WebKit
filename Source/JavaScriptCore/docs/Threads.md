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

Things that are done once (installing a function's code, initializing a lazy property, firing a watchpoint) are done under the group's
`EngineLocker`, which follows the same rules. It is never held while JavaScript runs.

## Named properties

Whatever changes an object's structure, its property storage or a value in it holds `CellLocker`. A store locks its receiver and
reads each prototype under `SharedCellLocker`. Code that goes from a structure to an offset to the storage holds one of the two
from the load of the structure on. `--validateCellLocks=1` reports code that does not, with a single thread.

A read without the lock loads the structure, the storage and the value, and then needs the object to be unlocked and to have the
same structure. That is enough because of these rules:

- An object does not go back to a structure that has properties, and a property keeps its offset for as long as the object keeps
  its structure. Flattening a dictionary moves nothing, and property storage never shrinks.
- Only a dictionary's table changes, under the locks of its object and of its structure. Either one is enough for reading it. A
  transition copies the table of any other structure instead of taking it, and `putDirectWithoutTransition()` is for objects that
  no other thread can reach yet.
- A transition is made without a lock and is complete when it goes into the transition table. If another thread has added an
  equal one by then, that one is used.

Every prototype has a structure of its own, so the watchpoints about it fire while it is locked, and a thread that has seen the
change sees the caches cleared. Whoever adds a watchpoint holds `EngineLock::Watchpoints` from the test on, and for a value the
object's lock too. The test inflates the structure's set, and only a transition from such a structure takes that lock. Changing the
prototype of a prototype takes it as well, so two threads cannot close a cycle.

The callback of a lazy static property runs under the object's lock. If it lets go of it, by running JavaScript for instance,
another thread can run it too. The first value that is stored stands, and every thread gets that one.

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

## Strings and symbols

Strings are read without a lock. A `JSString` goes from rope to flat and from flat to atom, each time by one compare-and-swap of
`m_fiber`. Threads that resolve one rope all do the work and the first wins, unless it is long. Code that was written for one
thread stays right because of these rules:

- The other words of a rope never change. `JSRopeString::fibers()` answers the rope itself if it has been resolved meanwhile.
- An 8-bit string stays 8-bit, and a flat string keeps its width. So a string whose atom has the other width does not get it as
  its `StringImpl`: use what `toAtomString()` returns.
- `RetainedStrings` keeps a replaced `StringImpl`, and an atom of the other width, for as long as the `JSString` lives.

The threads of a group have one `AtomStringTable`, in shards with a lock each. It has a reference to every atom, so that no thread
finds one that another is destroying, and it drops those that have no other reference when it grows and after a full collection.
A bounded number of short atoms and symbols become immortal: their references are not counted, and the atoms are found without a
lock, so threads that use the same names write to no common memory.

## Promises and generators

A promise changes under its lock. Whoever settles it, or adds a reaction when it is settled, puts the jobs into its own
microtask queue. A fulfilled promise is read without the lock. Combinators count their elements atomically.

An async function has saved its frame when its reaction is added, so any thread can resume it. The driver of a `for await` is
queued before that, so with threads the loop awaits a promise instead.

The state of a generator does not say who may resume it, because a `yield` stores it before it saves the frame. A generator is
resumed by the thread that exchanges its body for null, and is "executing" to the others. An async generator is resumed by the
thread that puts a request into its empty queue, and the others only add to the queue until it is idle again.

## Modules

There is one registry, and a module is evaluated by the first thread that needs it (`ModuleThreads.h`). `ModuleLocker` guards the
registry and the statuses. It is let go while JavaScript runs, so a `ModuleClaim` says who is evaluating a module, and other threads
sleep until the claim ends. A thread does not wait, and sees the module as a cyclic import does, if

- it was started while the module or one of its imports was running, or by an async function that the module awaits, or
- the module's thread is waiting for it, through other claims and `join()`.

The loader's chains of promises advance with the event loop of the root VM, which may be in `join()`. So other threads fetch and
parse by themselves and share only the records: the first record that is made for a key wins. `import()` settles on the thread that
called it. The importers of a module with a top-level await run on the thread where that await ends, unless another needs them sooner.

## Buffers

Elements of typed arrays are read and written without a lock, as those of a `SharedArrayBuffer` are. So the bytes of any
buffer can change at any time, and code that makes two passes over them works on a copy.

- A view's vector never moves. The `ArrayBuffer` of a small typed array adopts the vector where it is, in the collected heap.
- Detaching and resizing stop the other threads at polls. A vector and a length are good until the next poll, call to
  JavaScript or `BlockingScope`. A pinned buffer is not detached, and its pages are not taken away when it shrinks.
- Making a view does not write to the buffer. Each heap lists its new views, and they are added to their buffers when
  marking ends or something is detached.

A WebAssembly instance runs only on the thread that made it, and tables and unshared memories belong to a thread too
(`wasm/WasmThreads.h`). Threads that run one module each instantiate it. All tiers poll in loops and around calls.

An FFI call pins its arguments and counts as blocked. A callback runs on the thread that the native code calls it on.

## Array built-ins

The native functions of `Array.prototype` lock an array for the whole call, and so do spread and `Array.from()`. One that changes
the array is an atomic step. One that reads it sees no such step half done, but can see single elements being overwritten. Both
end where JavaScript could run: at a callback, an accessor, or the conversion of an object. The functions that take a callback,
`for`-`of`, and any function on an object that is not an array are the sequences of property accesses that the specification gives.
Threads that share an array iterator get each index once.

## Code

A function's bytecode is generated once, by the first thread that calls it, under the lock of its `UnlinkedFunctionExecutable`.
Different functions and scripts are parsed and generated at the same time, and threads link their copies of a function at the
same time. `EngineLock::Code` is held for the rest: linking and installing the first `CodeBlock`, generating built-ins and direct
evals, decoding cached bytecode, and any use of the TDZ environments and `Decoder`s, whose references are not counted atomically.
A function keeps its code for as long as it lives, so no call is ever unlinked.

Variables are read and written without a lock, also those that an `arguments` object is mapped to. A script's or an eval's global
declarations are checked and made under the global object's lock, as one step.

An error's `stack` is made by the first thread that uses it. If that runs JavaScript (`Error.prepareStackTrace`), other threads that
use `stack`, `line`, `column` or `sourceURL` wait for it as they do for a module that is being evaluated.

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
of them when asked for a size. Each heap scans its thread's stack, against the blocks of all heaps. A new VM joins a collection that is
under way as if all its cells had been allocated since that began.

Destructors and weak finalizers run on the thread of the cell's heap, while the others run. The exceptions run in the last pause,
because they unlink things that threads share: structures, their rare data, code blocks, executables and symbol tables. A thread
that sleeps is woken to free its dead cells. An eden collection skips the roots and caches in the `VM` of a thread that has not run
since the last collection, so no other thread may store a cell there, except in `actAsEachVM()`.

The debugger and the sampling profiler see one thread. Heap snapshots and the control flow profiler see all. There is no type profiler.

## Without threads

Code that runs finds out about the option through `threadsEnabled()`, or through a locker, and in no other way.
