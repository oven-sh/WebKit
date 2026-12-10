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

## Stopping threads

For each pause of a collection, the collector thread stops every thread at its next poll or allocation. A thread that is blocked counts as stopped. The few changes
that cannot be made under one cell's lock (detaching an `ArrayBuffer`, `haveABadTime()`) stop the other threads at polls only,
where none of them is in the middle of an operation.

## Without threads

Code that runs finds out about the option through `threadsEnabled()`, or through a locker, and in no other way.
