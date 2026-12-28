# The JIT with threads

This is a plan for running the Baseline JIT, the DFG and the FTL with `--useJSThreads`. Read [Threads.md](Threads.md) first.
As each part is built, its section is rewritten to say what the code does.

## What has to hold

- The guarantees of the interpreter hold in every tier. A race corrupts nothing, loses no write, and gives no older value after a newer one.
  `while (!ctl.stop)` sees the write, and locks, `Atomics` and `join()` order what they order now.
- There is no global lock, marking stays concurrent, and it works on x86-64 and ARM64 on every system.
- Without threads the JITs emit the instructions that they emit now. The test is made when compiling, not in the compiled code.
- Programs that are compiled ahead of time get no slower.

## Goals

- One Thread runs real programs within 10% of the ordinary JIT, also when other Threads exist.
- On 2, 4 and 8 cores, Threads are faster than Workers with the ordinary JIT, and use less memory.

## Design

**Data belongs to a VM, and code should not.** A thread runs its own copy of a `CodeBlock`, so a profile or an inline cache keeps its one writer. There can be hundreds of VMs, and a few dozen with
their own code for a large program would fill the pool of ARM64. So Baseline code, thunks and the common handlers of inline caches are [shared](#shared-code). Optimized code belongs to a VM for now,
under one budget. To share that too is a step that is still to come.

**Nothing is compiled until it has been looked at.** Each opcode, kind of access case and DFG node has an entry in a table with no default: it is safe as it is,
has a form for threads, calls the generic operation, or is refused. A function with a refused node stays in the tier below. One that is added upstream does not build without an entry.
An entry also answers for the operations that its node calls.

**Optimized code keeps a fact about the heap only for a reason.** The fact cannot change, or the object has not escaped, or the thread owns it or holds its lock, or a watchpoint guards it.
Any other access stands alone and is validated as in the interpreter. The aim is that objects which one thread changes, and objects which all threads only read, get nearly today's code.
Unlike code that is compiled ahead of time, this code can be thrown away, so the watchpoints of Filip Pizlo's design can be used. Arrays share their structures, so they need a test per object.

**A watchpoint fires before its change can be seen.** No thread waits for another's code: see [Invalidation](#invalidation).

**A poll can switch Threads.** Another Thread of the carrier can run any code there, so a poll has to allow for invalidation, and nothing may live in the VM across it.

## The table of nodes

`threadSupportOf()` in `dfg/DFGThreadSupport.cpp` has a line for each node, in groups by subject. An entry is an expression, so it can ask for use kinds, the array mode or the tier.

- It is asked after fixup and after every later phase. So it covers the nodes that those make, and a refused node cannot be folded away on the grounds that hold for one thread.
  A refusal fails the compilation, and the function stays in the tier below.
- An entry answers for all that is done with its node: in the parser and in fixup, which run before it is asked, in `clobberize()`, the abstract interpreter, constant folding and
  strength reduction, in both back ends, and in its operations. `Safe`, `HasForm` and `Generic` only say what was found. No phase acts on the difference.
- It is better not to make a node than to refuse it. An intrinsic can stay a call, and an array mode can be `Array::Generic`.
- `Graph::usesThreads()` chooses the forms for threads. What differs even while there is one thread, such as the size of a promise or whose `CodeBlock` is called, goes by `threadsEnabled()`.
- `--logDFGRefusalsForThreads=1` prints each refused node with its use kinds and array mode. `--ignoreDFGRefusalsForThreads=1` compiles them all the same, to test one node while
  its neighbours are still refused. That option is temporary.

## Tiers and calls

- **An executable keeps its first `CodeBlock` and the entry points of the interpreter.** Those find the current VM's copy and jump to its machine code, if it has any (`emitJumpToCodeOfThread()`).
  Virtual and bound calls and calls from C++ go that way. A call that is linked goes straight to the version of its own VM, so a list of incoming calls has one writer.
- `CodeBlock::versionFor()` is what a VM runs, in any tier. `installCode()` ends in `installForThread()`, which changes only that VM's copy. The interpreter counts in the copy too.
- **The budget.** The VMs of Threads optimize nothing more while over half of the pool is in use (`hasRoomToOptimize()`). They ask again later.
- **A switch of Threads** sets the side state of checkpoints and the active scratch buffers aside with the fiber. Frames come back to the same address, and a fiber with a `CachedCall` is pinned.

## Shared code

What is generated in a `SharedCodeScope` can run on any VM of the group. That is Baseline code and all that comes from `getCTIStub()`.

- **The assembler does the work.** A `TrustedImmPtr` or `AbsoluteAddress` that points into the VM, which includes its heap, becomes `loadCurrentVM()` and an offset. So does one into
  the few objects that `VMRelativeAddress::of()` lists. That changes no other register and no flag. An integer is never taken for an address, and neither is a constant of B3.
- **Anything else that differs between VMs has to be loaded through the VM,** or added to that list. That goes for allocators outside the heap object, caches, the state of a realm, cells that each VM makes, and numbers such as its index.
  Nothing finds such a constant for you, except for an allocator or a part of the `VMGroupMember`. The reverse holds too: shared code cannot name a field of the root VM.
- `loadCurrentVM()` reads a thread-local word (`CurrentVMSlot`): a variable of the initial-exec model with ELF, a key of pthreads on Darwin and Android, and one of the first 64 slots on Windows.
  A mark is read back through the thread register at the start. If that fails the JIT stays off, as it does with `useExceptionFuzz`.
- **It is never patched.** An arithmetic operation gets its whole snippet at once.
- **The compiler thread publishes Baseline code,** because the thread that asked for it may be waiting by then. Other plans for the function take that code.
- **A thread has an instruction barrier** between getting hold of shared code and running it (`willRunSharedCode()`). The thunks of executables are older than any Thread.
- A host function has its intrinsic and its DOMJIT signature, but a thunk of its own only if that is in `intrinsicsWithThunkForThreads`.

## Invalidation

*A* is the thread that makes a change. *B* is any thread whose code was compiled from a fact that the change ends. They can be the same.

**A thread never waits for another one's code.** A may hold the lock of a cell that B waits for, so nothing that fires under a lock may wait for B. What B may conclude from a
watchpoint is limited instead, so that this does no harm.

### Three kinds of facts

| | Example | How the change is made |
| --- | --- | --- |
| *Fold* | The value of a variable, of a method or of a lookup that misses, the one closure of a function, the structure that a constructor gives | Under any lock, with no wait |
| *Stop* | No `ArrayBuffer` is detached. No prototype intercepts an index (`haveABadTime()`) | With the other threads stopped, as today |
| *Test* | An object has a certain structure, shape, butterfly or length | There is no watchpoint. Each access tests it |

- **A fold may be wrong for a moment, but not harmful.** Each read that has been folded has an invalidation point in front of it, which tests a flag. So it is a read that happened at that point. Whatever
  B has seen before, it has seen before the test.
- **What memory safety rests on is never a fold.** If a wrong answer could read or write outside of an object, take a double for a pointer, or read an empty slot, it is one of the other two. So with threads the compiler never
  proves an object's structure by `transitionWatchpointSet()`, not even a constant's, and `Presence` conditions make nothing `isSafeToLoad()`. They may say where to look, and the access tests the header as any other does.
  What a cell can never lose counts as proven: its `JSType`, and the `ClassInfo` that goes with it.
- **A store never rests on a fold alone.** B could store after the change has been seen. So a store to a variable that could become read-only, to a `lastIndex`, or of a new property tests again under the lock that
  the change is made under, or by the structure that it compares there. The chain of prototypes is an exception, as it is in the interpreter: a store may follow one that the object has just lost.
- **A new kind of fact is a *stop* if its change can be foreseen before any lock is taken.** "No other thread has written to an object of this structure" is one: the thread that is about to be the first stops
  the threads that depend on it, and then starts its operation over. It needs a limit, as `DataWatchpoint` has one: after a few such stops nothing more is compiled from that kind of fact.

### The protocol of a fold

A, under `EngineLock::Watchpoints` and the lock that guards the value:

1. Makes the set `IsInvalidated`.
2. Sets the flag of each `CodeBlock` that watches it, of any VM. Adaptive watchpoints are moved to the new structure first, where the fact still holds. A can do that for B, because B's watchpoints change only under this lock.
3. Has a store fence. On ARM64 it also fences the other threads, once for the whole set, if one of the flags belongs to another VM.
4. Makes the change visible: by storing the value, or by letting go of the object's lock if readers test that.

B, at an invalidation point: loads the flag, and leaves for the Baseline code if it is set. If B has seen the change, or anything that came after it, the flag's load comes later in the program. On x86-64 loads stay in order.
On ARM64 they need not, and the fence on B's thread in step 3 makes up for it: a load that saw step 4 was made after that fence, and so are all loads behind it. If the system refuses that fence, the point has a load fence in front.

- **The flag is data.** No thread writes code that another may be running, so nothing here depends on instruction caches or on who may write to the code's pages. A patched instruction would save a load and a branch. It would need a
  fence on B's thread on x86-64 too, and an instruction of its own to replace, because B can be in the middle of what `replaceWithJump()` overwrites today. That comes later, if the flag shows up in a profile.
- **Points.** Besides those of today there is one at each entry of the function, since B's callers go on calling it until B has unlinked them, and one behind each poll, each operation that can wait for a lock,
  block or synchronize, and in front of each folded read. One is redundant only if nothing in between can have loaded what another thread wrote.
  A fact that is not a read of one place, such as an unchanged iteration protocol, counts as read at the last point. So a thread that has seen a racy store to `Array.prototype` may still iterate
  in the old way, until its next call, lock or poll.
- **The rest is left to B.** A only sets the flag and posts the `CodeBlock` to B's VM. B does what `jettison()` does beyond that: it unlinks calls, installs the Baseline code and counts the reoptimization. It does so at its next poll, and before
  it compiles, links or enters optimized code. Until then each entry of the old code exits at once. B may be parked or in a long call, so the list may wait for long. The collector drops what dies in it.
- **Where B can be.** Running the code: it gets to a point, because every loop has a poll. Waiting for A's lock, in an operation or in native code: A does not wait, and the operation has a point behind it if it could have seen anything.
  Parked: at a poll or in a call, which have a point behind them.

**Changes that are visible before they fire have to be turned around.** A store to a variable comes before the `touch()` today, so that nobody folds the value from before the first store.
With threads the operation does both under `EngineLock::Watchpoints`: the first store and then `IsWatched`, or else the firing and then the store. Compiled code stores by itself only once the set is `IsInvalidated`, so `NotifyWrite` becomes part of the store.
A transition fires behind the new structure, but the object is locked until that is over.

### Inline caches

Only B changes its caches. A handler that rests on a watchpoint has a flag of its own, which its code tests first and A sets. The slow path then drops the handler. That covers a value, a miss and a setter that is called.
A property that is loaded from a prototype needs the test of the holder as well: its structure and its lock, as in the interpreter.

### Installing a plan

A compiler thread reads objects that threads are changing, so whatever it has read is a guess until B installs the code:

1. B links the code. Nothing can reach it yet.
2. B takes `EngineLock::Watchpoints`, and tests each set, each condition and each value that was folded, with a `SharedCellLocker` on the object, and adds the watchpoint. A holder that waits for this lock lends its object, which is then as it was before the change or after it.
   If one fails, the code is thrown away.
3. From here on A finds the flag. So it does not matter that B installs the code later, or whether A fires in between: the point at the entry sees it.

A loaded value without a watchpoint (`addLoadedProperty()`) is tested in the same step and not before it.

## Compiling for several VMs

- The worklist belongs to the process, and a plan to the VM whose thread made it. Only that thread finalizes it. A key has the VM in it, because threads share the `UnlinkedCodeBlock` by which a Baseline plan goes.
- A compiler thread has no current VM. `vm()` of a cell or a realm gives it the plan's VM. Otherwise it would get the one that made the cell, and compile its address. It is not the VM's thread, so it must neither stop as one nor allocate.
- It reads objects as the interpreter does without a lock: header, storage, value and header again. It may take a `ConcurrentJSLock`, but not the lock of a cell, and an `EngineLock` never.
- A thread that waits for its plans is in a `BlockingScope`: the compiler may need a lock that it holds.

## The collector

- Compiler threads are suspended when all threads have stopped, as today. No thread stops while it holds or waits for a lock, so none of them waits for a thread that has stopped.
- **An eden collection skips the roots of a VM that has not run. One with a plan counts as having run.** A compiler thread picks up young cells of other threads, and may be the last to refer to them.
- Each heap keeps its own `CodeBlock`s and stub routines, and finds them on its own stacks, since no other thread runs them. **Parked frames are scanned only once.** So what they run is recorded with the fiber, and counts as executing in each collection
  until the fiber has run again. Otherwise old code would be thrown away under it.
- Dead code is unlinked by its own thread. `forceCodeBlockLiveness` stays until a VM can let go of its copy, which other threads' copies do not need.
- The exits, calls and caches of a posted `CodeBlock` stay valid until B has dealt with it.

## Allocation

- The address of an allocator is a constant in B's code, from B's heap. One that is found in shared data belongs to the thread that filled it in, so it is not used: those of an `ObjectAllocationProfile`, and of what a constructor's rare data has.
  The profile's structure may be used, and the size follows from that.
- **A new cell is fenced before it can be found.** On ARM64 there is a store fence between the last plain store into a new object and the first store of a pointer to it, whether the collector marks or not. `mutatorFence()` does that with threads. Stores
  into the object behind the fence count as stores into a shared object, unless it has not escaped yet. x86-64 needs nothing.
- **The barrier of a new object is left out** only until the next poll, allocation or operation that may stop. A collection can begin in each of those.

## What the prototypes taught

These were built for code that is compiled ahead of time ([Owners](Threads.md#owners)). The numbers are from then, in cycles on Linux x86-64, and the ratios are good to about 0.03.

- **Locks were a small part of the cost.** On one Thread, Prettier took 1.31 times as long as without threads, and tsc 1.40 to 1.42. Atomic instructions were about 0.035 of that. Owner tags alone gave 1.24 and 1.40.
  With reads, calls and closures in line as well it was 1.17 and 1.27. So first give each common operation a form that stays out of C++.
- **Stores to arrays gain most from a tag.** For one operation:

  | | No threads | Lock | Tag and an atomic exchange | Tag |
  | --- | --- | --- | --- | --- |
  | Store an element | 3.5 | 17.8 | 8.6 | 4.5 |
  | `push()` or `pop()` | 7.8 | 28.7 | 8.3 | 5.5 |
  | Add a field outside the cell | 9 | 51 | 26 | 25 |
  | `Map.prototype.set()` | 15 | 21 | 19 | 20 |

- **Few objects change hands, and mostly to be read.** Of 209 million tagged cells in a run on 16 threads, 65,000 were taken from their owner, 98% of them by a reader that locked. A read should not end ownership.
- **Taking needs a budget.** Each time costs a fence on other threads, and a program that hands lists over became 1.9 times slower than with locks. Where the owner's form comes first, any other thread paid about 35 more instructions.
- **A tag is not a fact that can be kept.** Another thread takes it at any instruction outside a section, without a poll. So `CheckStructure` and a store behind it have to be in one section, with no allocation or call in between.
  Nor does a tag make an object private. Readers without a lock ignore it, so the owner's stores keep their order.
- **The cell state is a poor place for a lasting tag.** The test is free there, but marking erases the tag and turns sections off, and it has room for 92 VMs. At first 7% of the cells had none, since C++ had made them.
  13% of the stubs' accesses still locked, mostly the thread's own cells. So a failed test is ordinary, and cannot be an OSR exit.
- **Segmented arrays lost** to locking an array and copying it when it grows: 1.58 against 1.08 billion cycles. They had a linked spine and were only reached through stubs, so that was not their best case. The run on 16 threads made none.
- **A 16-byte compare-and-swap of header and butterfly faults** on a `PreciseAllocation`, which is aligned to 8 bytes.
- **Not measured:** a tag in the butterfly pointer, and watchpoints for each structure. Threads that run the same code share their structures, so such a watchpoint has to mean "written by a thread that does not own the object", which needs an owner in each object too.
- **Most race tests missed the owner's paths,** because the main thread had made their objects. One of the racing threads has to.

### What the JIT pays before any access is validated

Measured without threads, by switching each on in the ordinary JIT: the time after the first iteration for 20 programs of JetStream 2 on Linux x86-64, medians of seven runs. Two such measurements of the same engine differed by 0.6% in the mean, and by up to 8% for one program.

| | Geometric mean | Worst |
| --- | --- | --- |
| `usePollingTraps` | +5.9% | +18% |
| The same, without the polls at the entries of inlined functions | +2.5% | +11% |
| In place of those, a test of a flag at each of today's invalidation points, which has no call behind it | +3.3% | +9% |
| No structure is proven by its watchpoint | +1.3% | +14% |
| The last two together | +4.8% | +24% |
| `usePollingTraps`, the flags and no proven structures | +8.8% | +37% |

## Order

The temporary option `useJSThreadsJIT` is off by default until the last step, which removes it. The usual options choose the tiers.

1. Every thread runs the same Baseline code, with generic operations for the heap. The tables exist.
2. Inline caches. The DFG and the FTL run on every thread, with every access standing alone.
3. Invalidation across threads, and the optimizations that rest on it and on ownership.
4. No node that real programs use is refused. Warm-up and memory: optimized code is shared too.
5. On by default with threads.

## Testing

A test has to show that it reached its tier. `JSTests/threads` runs with each tier forced early, and `JSTests/stress` runs with threads on, also inside a Thread.
Each fast path gets a line in the race fuzzer, and a test that fails when its check is taken out.
