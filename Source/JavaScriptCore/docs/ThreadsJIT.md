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
their own code for a large program would fill the pool of ARM64. So Baseline code, thunks and the common handlers of inline caches are [shared](#shared-code). So is the [optimized code](#shared-optimized-code)
of a function that several VMs run.

**Nothing is compiled until it has been looked at.** Each opcode, kind of access case and DFG node has an entry in a table with no default: it is safe as it is,
has a form for threads, calls the generic operation, or is refused. A function with a refused node stays in the tier below. One that is added upstream does not build without an entry.
An entry also answers for the operations that its node calls.

**Optimized code may keep a fact that has gone stale.** Storage is laid out so that this does no harm: see [The heap](#the-heap).

**A watchpoint fires before its change can be seen.** No thread waits for another's code: see [Invalidation](#invalidation).

**A poll can switch Threads.** Another Thread of the carrier can run any code there, so a poll has to allow for invalidation, and nothing may live in the VM across it.

## The opcodes of the Baseline JIT

`opcodeWithThreads()` in `jit/JITThreads.h` has an entry for each opcode. Only `op_profile_type` is refused. Most emit what they do without threads, because they load a word once, as the interpreter does, or call the same C++.
Apart from calls, profiles, inline caches and [allocation](#allocation), these differ:

- **A global property, and `object[key]` in a `for`-`in`,** are read and written with `ThreadsAccess`. The operations for variables hold the scope's lock until they have cached its structure.
- **A cell that goes into a variable,** an `arguments` object or an internal field has a store fence in front on ARM64.
- **A string is an atom if the `StringImpl` that was loaded says so.** Another thread can replace that one and set the per-cell bit between the two loads. `ArrayIndexOf` and `ArrayIncludes` test the bit first, which needs a load fence on ARM64.
- **`apply()` copies an array in C++.** Only the list that a spread has made is copied in line.
- **`for`-`of` and `array[index]`** load an element in line with `ElementAssembler`. So on ARM64 reads of different elements can pass each other, as in optimized code.

## The table of nodes

`threadSupportOf()` in `dfg/DFGThreadSupport.cpp` has a line for each node, in groups by subject. An entry is an expression, so it can ask for use kinds, the array mode or the tier.

- It is asked after fixup and after every later phase. So it covers the nodes that those make, and a refused node cannot be folded away on the grounds that hold for one thread.
  A refusal fails the compilation, and the function stays in the tier below.
- An entry answers for all that is done with its node: in the parser and in fixup, which run before it is asked, in `clobberize()`, the abstract interpreter, constant folding and
  strength reduction, in both back ends, and in its operations. `Safe`, `HasForm` and `Generic` only say what was found. No phase acts on the difference.
- It is better not to make a node than to refuse it. An intrinsic can stay a call, and an array mode can be `Array::Generic`.
- `Graph::usesThreads()` chooses the forms for threads. What differs even while there is one thread, such as the size of a promise or whose `CodeBlock` is called, goes by `threadsEnabled()`.
- The FTL addresses the VM from `m_vmValue`, never by an absolute address, and loads what a VM owns outside itself through a field of it.
- `--logDFGRefusalsForThreads=1` prints each refused node with its use kinds and array mode. `--ignoreDFGRefusalsForThreads=1` compiles them all the same, to test one node while
  its neighbours are still refused. That option is temporary.

## Profiles

The interpreter keeps the profiles that it keeps without threads, by the handlers that `llint_threads_jit_entry` installs. Where no JIT takes over, the handlers without profiles stay.
`$vm.profilesFor()` lists those of a function.

- **Values, arrays, callees and the modes of iteration** are in the metadata of the thread's own `CodeBlock`. Once one thread has asked for Baseline code, the predictions for values and arrays are also merged
  through the `UnlinkedCodeBlock`, by an atomic operation that writes only what is new.
- **A sample is not traced**, and can be a cell of another thread. Those of dead cells are dropped in all heaps before any is swept. Of a value only the header is read, or for a string the word
  that tells of a rope. A profile of allocation reads the vector length of its last array without the lock. That is only a hint, and is clamped.
- **The profiles of arithmetic** are in the `UnlinkedCodeBlock`, which threads share. Every tier tests the bits before it stores them, so the cache line stays shared. Of two stores that meet, one can be lost.
  That costs an exit at most.
- **The sites that `PropertyCacheOfThread` refills** change without the lock of the `CodeBlock`. So a compiler takes only the structures from them, and checks that they belong together. The caches of scopes still need that lock.
- **A load that CSE has replaced** still learns from the exit of a check that went by its profile (`SharedHeap::didReplaceLoad()`).
- **An exit** into the interpreter returns into the ordinary handlers. Those of `instanceof` and of the iterators go on to read a property, so they test the option there. That one step of an iterator is not profiled.

## Before the first Thread

A group has a watchpoint for "no Thread has started" (`noThreadsWatchpointSet()`). A plan that is made while it holds watches it, and has `usesThreads()` false. Its code accesses the heap as without threads.

- **It fires** in `tryPrepareForFirstThread()`, which every way to a second Thread passes on the root's thread, and in `Thread.restrict()`. Plans in flight are cancelled, or dropped later if they are emitting code, and all such code is jettisoned.
  Neither counts as a reoptimization, and the profiles stay. A frame exits at the invalidation point behind its call. No node may use the heap between the two, or the function is refused.
- **No flags.** This code is never offered to other VMs. Only one thread runs it, so any watchpoint patches its invalidation points at once. The rest of the jettison is posted as usual.
- **Polls only where it may allocate,** unless `usePollingTraps` is on. An allocation under a lock leaves its collection to the next poll, so such a loop or function gets one, behind all optimizations.
  A termination or the debugger gets into any other loop by a signal. `NeedSafepoint` sends none, so to the collector that loop is like native code.
- **The heap is left as threads expect it.** Conversions, deletions, promises, weak tables and the cursor of `forEach()` use what they use with threads. New cells get their tags and marks, and a generator is claimed, by a plain store.
  No `OwnLastIndices` has an entry yet, so `lastIndex` is the word in the object.
- **Operations and inline caches are those for threads,** since the first Thread can start inside one. The table of nodes is asked once, and `isSafeBeforeFirstThread()` lists what it then admits as well.
- **It is off for now,** and takes `--fireNoThreadsWatchpointAtStart=0`. With `validateCellLocks` or `forceSharedOptimizedCode` it is always fired at the start.

## Tiers and calls

- **An executable keeps its first `CodeBlock` and the entry points of the interpreter,** until [that ages out](#the-collector). Those find the current VM's copy and jump to its machine code, if it has any (`emitJumpToCodeOfThread()`).
  Virtual and bound calls and calls from C++ go that way. A call that is linked goes straight to the version of its own VM, so a list of incoming calls has one writer.
  Each VM keeps what it has looked up in a table of 32 KB (`RecentVersions`), which the thunk of virtual calls reads itself. Installing code removes its entry, and a collection all of them.
- `CodeBlock::versionFor()` is what a VM runs, in any tier. `installCode()` ends in `installForThread()`, which changes only that VM's copy. The interpreter counts in the copy too.
- **The poll at the entry of optimized code is its stack check,** made against the limit that a trap raises. Behind the trap it goes on, or the call begins again if the VM runs other code by then.
  So the compiler sees no poll there, unless a tail call has made a loop of the function.
- **The budget.** The VMs of Threads make no more code for themselves alone while over half of the pool is in use, or over an eighth of a region's jump islands. They ask again later.
  What is compiled at its first use cannot fail. So over the budget the ramp of an exit is kept only from its second use, and with two thirds of the pool in use not at all: the second use gets the code thrown away instead.
  Each VM then has one more ramp, that of its last exit, until it polls. This goes for all code and for the root. Room cannot be reserved up front, because the ramps of a function can be hundreds of times its size.
  The VMs of Threads compile the FTL's lazy slow paths with the rest, which makes code that allocates much about 30% larger.
  A `RegExp` has code on each VM that has matched it, for as long as it lives. So from three eighths of the pool on, the VMs of Threads interpret one that needs code, for good. That includes one that has code for another kind of string or match.
  Prettier on 500 VMs takes 95 MB of the pool, which has 512 MB on ARM64. A thousand patterns take 1.7 MB for each VM.
- **The compilers.** The limit of each tier grows by one for each further carrier that is busy, up to the slots that the worklist has. If no compiler thread can start, a thread compiles for itself.
- **A switch of Threads** sets the side state of checkpoints and the active scratch buffers aside with the fiber. Frames come back to the same address, and a fiber with a `CachedCall` is pinned.

## Shared code

What is generated in a `SharedCodeScope` can run on any VM of the group. That is Baseline code, most optimized code, most handlers of [inline caches](#inline-caches) and all that comes from `getCTIStub()`.

- **The assembler does the work.** A `TrustedImmPtr` or `AbsoluteAddress` that points into the VM, which includes its heap, becomes `loadCurrentVM()` and an offset. So does one into
  the few objects that `VMRelativeAddress::of()` lists. That changes no other register and no flag. The FTL does the same in `Output::constIntPtr()` and `absolute()`. An integer is never taken for an address.
- **Anything else that differs between VMs has to be loaded through the VM,** or added to that list. That goes for caches, the state of a realm, cells that each VM makes, and numbers such as its index.
  Nothing finds such a constant for you, except for an allocator (`emitLoadAllocator()`) or a part of the `VMGroupMember`. The reverse holds too: shared code cannot name a field of the root VM.
- `loadCurrentVM()` reads a thread-local word (`CurrentVMSlot`): a variable of the initial-exec model with ELF, a key of pthreads on Darwin and Android, and one of the first 64 slots on Windows.
  A mark is read back through the thread register at the start. If that fails the JIT stays off, as it does with `useExceptionFuzz`.
- **It is never patched.** An arithmetic operation gets its whole snippet at once, in Baseline code behind the usual fast path. An addition that has run without seeing a number gets only the call.
- **The compiler thread publishes Baseline code,** because the thread that asked for it may be waiting by then. Other plans for the function take that code.
- **A thread has an instruction barrier** between getting hold of shared code and running it (`willRunSharedCode()`). The thunks of executables are older than any Thread.
- A host function has its intrinsic and its DOMJIT signature, but a thunk of its own only if that is in `intrinsicsWithThunkForThreads`.

## Shared optimized code

A function that has a copy on another VM is optimized once for all (`DFG::SharedCode`). Each VM runs that `JITCode` through an optimized `CodeBlock` of its own, an *instance*. The one that was compiled is the *original*.
Any other function, and code at the top level, gets code for its own VM, with constant addresses and patched calls. That is a few percent faster.

- **An instance has all that changes,** in its `JITData`: inline caches, call links, counters, the state of entry at loops, and the ramps of exits. So with threads the FTL's caches call handlers too, and direct calls go through data.
  The compiler emits the address of a model, which the assembler turns into a load from the `JITData`.
- **The original has the watchpoints and the weak references,** and the instances keep it alive. A change of a fact posts each instance to its VM.
- **An instance that exits too much leaves alone.** None of the function's code is offered any more, but the VMs that it suits keep it, unless a frame of the one that has left goes on long enough for the FTL. A VM that has had to leave three times compiles that function for itself.
  Within the budget, those three do not count as reoptimizations if only checks for constants and keys have failed, or the FTL lacks a path. To count none made Terser 10% slower. To compile alone after the first made Prettier 13% slower on 64 VMs, with twice the code.
  Exit sites are shared, so only the VM that compiled the code records those of checks for functions, structures and keys. Otherwise a closure of each Thread would keep all from inlining it. Over the budget, any VM records them.
- **A VM that has made the same classes again compiles for itself.** It finds that out before it takes the code, from the structures in its inline caches (`isForOtherClassesThan()`).
  That misses classes with private fields and objects from `Object.create()`, which exit first. Over the budget, the VM takes the code all the same.
- **One VM compiles, from its own profiles.** The first to get to the threshold claims the function and tier, and the others stay in the tier below until they can take the code. A claim runs out,
  because only its own thread can finalize the plan, and that may be waiting. A collection that cancels the plan ends its claim.
- **An exit goes on in the copies of the VM that takes it.** So a VM that takes code makes a copy of each inlined function. It may have no closure of that, so its variables are resolved as those of the first copy are.
- **A VM that takes code early has holes in its profiles**, and may inline the function from them later. An exit in front of an instruction fills the hole. The one behind a call that has never returned does not, so it is planted only once.
- **Predictions are shared, and caches are not.** So the FTL exits at a call that only other VMs have made, and one that makes it often compiles again. Not over the budget.
  A property access, a tail call or a call whose result is ignored gets an inline cache instead, for good.
  With 16 Threads that each take their own branch, the compilations can double the CPU time. To exit only in loops left a hot function without one six times slower.
- **Nothing patches it.** An exit looks up its ramp each time, and the FTL's lazy slow paths are compiled with the rest.
- **A node that needs something of one VM calls `SharedCodeScope::keepToOneVM()`.** Then each VM compiles that function for itself. Direct `eval` is one.

`--useSharedOptimizedCode=0` turns it off. `--forceSharedOptimizedCode=1` makes this kind of code with one VM too, so that any test covers it.

## The heap

No thread is kept from changing an object because another has tested it. **A test says that the object *had* that structure or shape, at some time since the last poll or call.**
That is all that the abstract interpreter's structures and array modes mean. It is enough to read, since storage never changes its meaning, and such a read counts as made just before the change that it has missed.
So readers need no owner, no right and no watchpoint, and do not write to the object.

| Access | Code, for any thread |
| --- | --- |
| Read a named property or a variable | As without threads, but [in order](#no-older-value-after-a-newer-one) and with a test of its own |
| Read an element or a length | A look at the held bit and at the butterfly, and then as without threads |
| Overwrite a variable | As without threads |
| Any store to an object that has not escaped | As without threads |
| Add or overwrite a property, store an element, `push()` | In a [write](#writes): no atomic operation for the owner, and the lock for others |
| Overwrite elements in a loop that calls nothing | As without threads, behind a [hold](#holds) |

Ownership only makes the fifth row cheaper. No fact rests on it, so a tag may vanish at any time, and a failed test of one is never an exit.

### Proofs

Two facts of different times have no intersection, and a node that is executed finds the heap as it is. `SharedHeap` sees to both for every node, by what `clobberize()` says that it reads:

- **A node that reads an operand's header replaces the proof.** The abstract interpreter forgets the structures and array modes in front of it, so a back end finds none either. Only a test that the proof already passes leaves it,
  and a node with an array mode of its own, which has to test what it needs.
  It gets no watched value either. That is the same in every phase, so what it knows is only ever about the nodes as they are.
- **Whoever lets a proof stand for a look at a header leaves a `RetestStructure`.** Constant folding does so for each operand of each node that it replaces, and LICM for a test that it hoists. The last phase drops it if the object is new,
  in a write, or was tested by the last shared access, or if the structures are watched and an invalidation point lies behind that access. Otherwise it becomes a test. A `CheckArray` leaves none, since each access compares its butterfly. Nor does the test for an element of a typed array, which only asks for its class.
  Such a test exits as `UnstableStructure`, and then that function no longer folds that inlined copy of the node. The exits of FTL code for a loop's entry are never tallied, so a fold that only the FTL makes can keep failing there.

Memory safety never rests on a structure being the current one. So a proof by `transitionWatchpointSet()` or by a `Presence` condition is only a [fold](#three-kinds-of-facts), and can stay.
**An operation must not assume that a structure, a shape or a flag which its node has tested still holds.** Nor `ArrayType`, which `Thread.restrict()` changes: a `SpecArray` is only sure to be a `JSArray`.

`$vm.meetBetweenNodes()` lets another thread make a change between any two nodes, so that a mistake shows without a race.

### Slots

With `threadsUseJIT()`, **a slot has one name and one kind for as long as its object lives** (`StableSlots.h`). The kinds are value, accessor, custom value and custom accessor. The interpreter and C++ keep their protocols, and add only this:

- A deletion *retires* the slot. A property that changes its kind moves to a new slot, and retires the old one. Neither needs a stop, so both can be done under any lock. `Thread.restrict()` moves all properties but the private ones, and stops the other threads for the `lastIndex` of a RegExp.
- **A retired slot keeps its value** until every other thread has polled. So code that has missed the change goes on as if that had not happened yet. The first collection after that lets go of the value.
- An uncacheable dictionary reuses only the slots that it has added itself, which no code knows until it is flattened. An object with 128 retired slots becomes such a dictionary. Once it has been flattened, a change of attributes does that with 1024, or as without threads after 128 transitions in a row. With 1024 it is not flattened again.
- Once a Thread has started, the header of an array with named properties does not move, so its `shift()` moves the elements, and draining it takes quadratic time. The slots would move with the header, in an `ArrayStorage` too.
- The butterfly and the value are stored before the structure, as today.

So a `GetByOffset` is safe behind a test of any age. The butterfly is loaded anew for each named access. Inline caches keep their second look at the header.
On ARM64 each read depends on a load of the structure, and each store that needs a write barrier has a store fence in front (`PublicationFence`). The table below does not have those costs.

Only `JSObject::replaceValueAndAttributesAtomically()` moves a property whose kind changes. `putDirect()` and `putDirectAccessor()` call it. To make an existing property a custom one, call it with `CustomValue` or `CustomAccessor`, under the object's lock, and only with threads. It does not look for immutable properties, nor for the objects and prototypes of a compiled program.
Three assertions guard the rule:

- In any build, a change of attributes gives a property a new offset only in that function (`PropertyMoveScope`).
- With assertions, `putDirectOffset()` stores no other kind of thing in a used slot, and does not empty one.
- With assertions, `setStructure()` keeps the name and kind of each slot, finds each new slot filled, and moves a property only in that function. It leaves out a comparison for which it would have to wait.

They do not see machine code, `setStructureIDDirectly()` or a store through a pointer to the storage. Nor do they check the first store to a slot that an object is born with or gets without a transition, any store to a slot that an uncacheable dictionary has added itself, or that the storage has grown for an *added* property. A store does not tell a custom value from a custom accessor.
`jit-slots-changed-by-hand.js` makes each of them fail. The lanes that CI tests have only the first.

### Elements

The like rule is that **a butterfly which has been read as one shape can be read as that shape for good.** One that has been replaced does not change again.

- Double to Contiguous makes a new butterfly. So does whatever first sets `elementsMayMove()`, and arrays with that bit or an `ArrayStorage` are only read in a write. (Whether `Array.prototype` has a sparse map is tested without one, since a `SlowPutArrayStorage` never moves its header.) A new butterfly can have a shorter vector, so a length only bounds the butterfly that it is from.
- Int32 is still converted in place. Its reader tests for an int32 where it tests for a hole today, and no double or cell passes that.
- Under the lock an element only ever holds its old value, its new value or a hole.
- Behind the load of the butterfly, one look at the header shows the same shape, no held bit and no `elementsMayMove()`. The held bit is ordinary, so that case waits and does not exit.
- Butterfly, length and elements are then kept as today. A length that is too long finds a hole. **A miss is not answered from what was kept:** a hole or an index beyond the length exits, or stands alone.
- The collector does not visit a replaced butterfly, and an alias may have found the new one. So a late phase compares a kept butterfly with the object's before it is used again, if a node that can collect,
  a write, the load of another butterfly or any shared load but that of the read's own bound lies in between. That needs no fence, since it is a second load of one word.
- **That test first waits while the held bit is set**, unless the object is new or is that of the current write. An earlier load may have shown a part of a `shift()` or a `reverse()`, which are [one step](Threads.md#array-built-ins).
  On ARM64 two reads can still pass each other, and so show the state behind such a step and then the one in front.

### No older value after a newer one

A kept value is only wrong if the thread has seen something newer by another way. So **a load, store or test that stays in the code counts as a store to all shared heaps**, for CSE and LICM. Only the last such access can stand for another.
Every heap is shared unless `isShared()` lists it. That goes for each node that touches one, or a structure, by `clobberize()`. In B3 each of those loads and stores has a fence that needs no instruction (`MemoryValue::fenceOfCompiler()`), so no phase drops, moves or repeats it.
So on x86-64 whoever sees a flag sees what was stored before it. Without `loadsKeepProgramOrder` a load would only count as a store to its own heap.

- A prototype that cannot be watched is only tested behind the receiver. An access that would test it first stays generic.
- **A bytecode that rests on a watchpoint has an invalidation point** at its start and behind each of its tests. No phase works out where an exit is legal: the parser leaves a place at the start of each bytecode and checkpoint (`NodeIsPlaceOfPoint`),
  and a test exits itself. A store has one in its write. A few common bytecodes have no place (`hasPlaceOfPoint()`), and a fold in one of them fails the compilation.
  `DesiredWatchpoints::addLazily()` notes the bytecode. The last phase leaves out a point with no shared access in front of it, or with no effect before the next.
  If a phase has no `OriginScope`, all bytecodes get one. `NeedsPoint::No` is for a `const`, a stop and a proof. A back end comes too late for a point, so it is told that the watchpoint has fired unless the bytecode has one.
- In the FTL a load of a cell that would have been merged is made again and compared with the older value (`CheckReload`). So what depends only on that value is merged. Typed arrays, and doubles in a loop with a function of `Math`, are hoisted in that way too.
  Values tend to be replaced together, so a `FailedReload` exit ends all reloads of the function that was compiled.
  In code that may have merged a butterfly in that way, finding another butterfly is such an exit too.
- There are two exceptions, which are off and only for testing: `keepProofsOfOwnReadsWithThreads` (a deleted property can be read behind a store to its successor) and `keepProofsOfElementsWithThreads`.

`Lock`, `Atomics` and `join()` clobber the world, as any call does, and so must a node whose operation can block or stop for more than a collection.

### Validation

`--validateSharedAccesses=1`, in a build with assertions, checks the final graph by `clobberize()` alone. Behind fixup, each node that reads something mutable gets an `ExpectAccess` in front, which stays whatever becomes of the node. In the end:

- Each is answered by an access to that heap of that object, in its own bytecode or as the last shared access. For a constant object an invalidation point will do, but not in place of a test.
- The last shared access in front of a `GetByOffset` or `PutByOffset` is a test of its object, and in front of an element it is the load of the length. A butterfly has been loaded or compared since. That test looks at the held bit, or else is in its object's write.
- A bytecode that rests on a watchpoint has a point with no shared access between that and its first effect, other than its own plain loads.
- No exit that only threads have (`NodeIsExitOfThreads`) is behind an effect of the bytecode that it exits to. `--takeEveryNthExitOfThreads=n` takes those exits, so any test covers them without a race.

It takes `clobberize()` and the inside of a node on trust, tells no two indices apart, and takes any allocation for unescaped. Of the parser's folds it knows only those that were noted, and a few by their shape.

### Writes

A *write* is a [section](Threads.md#owners) if the cell has the thread's tag, and otherwise holds the cell's lock. Tags, their taking and its budget are those of compiled code, with the words in the VM, so `CellLocker` takes part already.

    begin:  vm.section = cell;  if (cell.state != vm.tag) call a thunk, which adopts the cell or locks it
            test the structure, or the shape and the butterfly, again;  store
    end:    vm.section = null;  if (vm.hasLocked) call a thunk, which unlocks and runs the write barrier

- Overwriting in the cell needs one too. Otherwise the processor could test the structure before an earlier store is visible, and `o.x = 10; o.y = 11` against `delete o.y; o.x = 1` could end with only the first.
- Beginning cannot fail, changes no register and is no safepoint. A tagged cell needs no barrier, so the last test takes the place of the barrier's. No constant names the VM.
- A write has no allocation or poll in it, and calls nothing that could lock. An OSR exit ends it first. Nothing is nuked. Readers do not see a section, so its stores keep their order.
- A *shared* write shares the lock where it has to lock. That is for overwriting an element, and for reading what moves.
- `ThreadsAccess` has this for the assembler. Any cell can get a tag, so `CellLockAssembler::tryLock()` is not for the JITs. In the DFG and the FTL a late phase puts `BeginWrite` and `EndWrite` around the usual nodes, with one pair for a run of stores to one object, and none if it has not escaped. A read from another array in such a run exits if that is held (`LockedElements`). After such exits anywhere in its function, and in code for the entry of a loop, it ends the run and waits.
- An array or plain object that JIT code makes is born with the tag. Any other cell gets it from its first write, also after a collection. A sample of the locks gives one to a cell of another heap, while the VM is within its budget.
  For a shared write that is `SharedRead`, which lets all threads make such writes in sections.
- **Handing over** costs nothing if the consumer only reads. Otherwise it takes each object with a fence, until the producer's budget is spent. Then taking is free, and the producer's writes lock for some 60 ms. Nobody stops or waits for a poll.
  Unlike compiled code, it locks only to the end of a batch, if the pauses between batches have been long compared with a fence.

### Polls and loops

**`CheckTraps` clobbers the world,** like a call. That covers a switch of Threads, a detached buffer and `while (!ctl.stop)`. An inlined function has none at its entry.
The entry of a catch has one, since a throw is no edge. The FTL refuses a graph with a cycle, or with a way from an entry to a strip, that has none (`pollsOnEveryPath()`).

In the FTL an innermost loop that calls nothing runs in *strips* of up to 1024 turns, or of one with `jsThreadsPreemptAtPolls`. The inner loop only counts, and the poll is in a loop around it. So whatever is hoisted is loaded and tested again for each strip, and
a loop whose only shared access is one load sees a write as late as a [burst](Threads.md#bursts) does. A strip can [hold](#holds) the arrays that it overwrites, as a burst does (`LoopHolds`), by the thread's tag or by the shared bit, which outlasts a collection.

### Why this one

The estimates below were too low. They had overwrites in the cell as plain stores, loads out of order, and the ordinary inline caches and runtime. As built, with flags at the invalidation points and before B3 had its fences,
one Thread took 1.82 times the ordinary JIT's time on 19 programs of JetStream 2. Leaving out one cost after another gave 1.70 (a `nop` for each flag), 1.65 (plain stores), 1.35 (no order), 1.26 (no writes) and 1.19 (no polls or points).

The last column is the worst of those programs. A numeric loop can lose far more, because each field and element on the way to a value is loaded for each use: `o.a[i] += o.b[i] * 2` on `Float64Array`s takes about 4 times as long,
and the decompositions of ml-matrix, whose `get()` is `this.data[i][j]`, about 7 times. Reading the arrays into variables in front of the loop avoids most of that.

The ordinary FTL was made to pay each cost, on Linux x86-64. The times are after warming up. The first two columns are good to about 2%, and the mean of 18 programs of JetStream 2 to 1%.

| | Prettier | tsc | Mean | Worst |
| --- | --- | --- | --- | --- |
| A lock for each store | +3% | +5% | +57% | +246% |
| A section for each store | +1% | +1% | +10% | +36% |
| The same two, but not to overwrite in the cell | | | +30%, +7% | +146%, +28% |
| Named reads are validated | +1% | +3% | +17% | +53% |
| Reads of elements are validated | 0 | 0 | +17% | +73% |
| No load is merged or hoisted | 0 | -1% | +11% | +35% |
| A load counts as a store, for CSE | | | +2% | +11% |
| Polls that keep all facts | 0 | +1% | +4% | +25% |
| Polls that keep none, without strips | 0 | +2% | +10% | +47% |
| No structure is proven by its watchpoint | -1% | +1% | +2% | +18% |
| A flag at an absolute address, at today's invalidation points | +2% | +7% | +9% | +20% |
| Also in front of folded reads | +2% | +8% | +13% | +29% |
| A five-byte `nop` in place of the first | | | +1% | +8% |

Whole designs, with polls and that `nop`, on the 18 programs. On Prettier and tsc all were within 10%, and closer than the noise of that run.

| | Mean | Worst | |
| --- | --- | --- | --- |
| Each access stands alone, and stores lock | +118% | +343% | |
| The same with sections | +85% | +250% | |
| Watchpoints for each structure, and a test of the owner at each store | +8% | +22% | Only until one object of the structure is shared, which for arrays is at once. Needs a lasting owner in each object |
| Ownership that ends only at polls, tested with each structure | +13% | +29% | Even a reader has to take each object, and waits for an owner that is in native code |
| This one, without strips, holds, runs of stores, the saved barrier or the look at the held bit for each read | +14% | +52% | The same whoever made the objects |
| The same with flags, and no proven structures | +22% | +60% | |

## Invalidation

*A* is the thread that makes a change. *B* is any thread whose code was compiled from a fact that the change ends. They can be the same.

**A thread never waits for another one's code.** A may hold the lock of a cell that B waits for, so nothing that fires under a lock may wait for B. What B may conclude from a
watchpoint is limited instead, so that this does no harm.

### Three kinds of facts

| | Example | How the change is made |
| --- | --- | --- |
| *Fold* | The value of a variable, of a method or of a lookup that misses, the one closure of a function, the structure of an object | Under any lock, with no wait |
| *Stop* | No `ArrayBuffer` is detached. No prototype intercepts an index (`haveABadTime()`). No object masquerades as `undefined`. No variable is read-only. No `export const` can be replaced (`prepareToOverrideExports()`) | With the other threads stopped, as today |
| *Test* | An object has had a certain structure, shape, butterfly or length | There is no watchpoint. See [The heap](#the-heap) |

- **`prepareToOverrideExports()` stops the threads at most once,** and only if code has folded a constant of any module by then. That stop waits for a thread that is in native code without a `BlockingScope`.
- **A fold may be wrong for a moment, but not harmful.** It counts as read at the last invalidation point, which tests a flag. Whatever B has learnt from a call, a lock or a poll comes before such a point.
- **What memory safety rests on is never a fold.** If a wrong answer could read or write outside of an object, take a double for a pointer, or read an empty slot, it is one of the other two. A structure can be a fold only because [slots](#slots) keep their meaning.
- **Nothing is proven about a load that stays in the code.** It can return a newer value than the one that is watched, and whatever uses it would have left out its check. So the parser and `SharedHeap::tryFoldLoad()` fold, because they replace the load,
  and the abstract interpreter does not (`Graph::mayFoldLoads()`). It is the same for an object that a constructor makes: the code asks for the allocation profile again.
- **What runs no JavaScript is never a fold,** if something would go wrong should it run some after all: an unobservable `toString()`, or a plain store to an object whose prototype has no setter.
- **A store never rests on a fold alone.** B could store after the change has been seen. So a store to a `lastIndex`, or of a new property, tests again under the lock that
  the change is made under, or by the structure that it compares there. The chain of prototypes is an exception, as it is in the interpreter: a store may follow one that the object has just lost. So is a store to a variable that could become read-only, which rests on a stop.
- **A new kind of fact is a *stop* if its change can be foreseen before any lock is taken.** "No other thread has written to an object of this structure" is one: the thread that is about to be the first stops
  the threads that depend on it, and then starts its operation over. It needs a limit, as `DataWatchpoint` has one: after a few such stops nothing more is compiled from that kind of fact.

### The protocol of a fold

A, under `EngineLock::Watchpoints` and the lock that guards the value:

1. Makes the set `IsBeingFired`. Nobody relies on such a set any more, and whoever is about to make the same kind of change waits for the lock.
2. Sets the flag of each `CodeBlock` that watches it, of any VM, posts the `CodeBlock` to its VM and fires that VM's trap (`CodeInvalidation::invalidate()`). Adaptive watchpoints are moved to the new structure first, where the fact still holds.
   A can do that for B, because B's watchpoints change only under this lock.
3. On ARM64, has a store fence. It also fences the other threads, once for the whole set, if one of the flags belongs to another VM.
4. Makes the set `IsInvalidated`.
5. Stores the new value.

B, at an invalidation point: loads the flag, and leaves for the Baseline code if it is set. If B has seen the change, or anything that came after it, the flag's load comes later in the program. On x86-64 loads stay in order.
On ARM64 they need not, and the fence on B's thread in step 3 makes up for it: a load that saw step 5 was made after that fence, and so are all loads behind it. If the system refuses that fence, the point has a load fence in front.

- **The flag is data.** No thread writes code that another may be running, so nothing here depends on instruction caches or on who may write to the code's pages. A patched instruction would save a load and a branch. It would need a
  fence on B's thread on x86-64 too, and an instruction of its own to replace, because B can be in the middle of what `replaceWithJump()` overwrites today. That comes later, if the flag shows up in a profile.
- **Points.** Besides those of today, which are behind each call and whatever else can fire a watchpoint, there is one at each entry of the function, since B's callers go on calling it until B has unlinked them, and one behind each poll.
- **The rest is left to B.** A only sets the flag and posts the `CodeBlock` to B's VM. B does what `jettison()` does beyond that: it unlinks calls, installs the Baseline code and counts the reoptimization. It does so at its next poll, and before
  it compiles, links or enters optimized code. Until then each entry of the old code exits at once. B may be parked or in a long call, so the list may wait for long. The collector drops what dies in it.
- **Where B can be.** Running the code: it gets to a point, because every loop has a poll. Waiting for A's lock, in an operation or in native code: A does not wait, and the operation has a point behind it if it could have seen anything.
  Parked: at a poll or in a call, which have a point behind them.

**The change comes last.** For a variable and for `InferredValue` both are one step under the lock (`storeAndTouch()`): the first store and then `IsWatched`, or else the firing and then the store.
Compiled code stores by itself only once the set is `IsInvalidated`, so `NotifyWrite` comes before the store. `didReplaceProperty()` comes before it too, under the object's lock, which `DesiredWatchpoints` takes to look at the value.

**So does a transition.** Before a thread changes anything of an object that gets another structure, the watchpoints of the old structure have fired (`JSObject::willTransition()`). Adaptive ones go by the structure that the
object is about to get (`Structure::ofObjectInTransition()`), and stay if their fact holds there. Whoever finds a transition that another thread has just made sees to the same, so nobody waits in the middle of a change.
A value that is replaced in the same step, or by a batch, is told of first, for the structure that the object still has. If that can wait for the lock, the lock is kept until both sets have fired: the object is readable while its holder waits, and someone could begin to watch the value.

**The first variable of a realm that becomes read-only stops the other threads.** A store that has tested `varReadOnlyWatchpointSet()` cannot be called back, but no thread stops between that test and the store.
From then on every store to a variable of that realm is made under the lock of the global object, so there is no second stop (`endStoresToVariablesWithoutLock()`).

### Installing a plan

A compiler thread reads objects that threads are changing, so whatever it has read is a guess until B installs the code:

1. B links the code. Nothing can reach it yet.
2. B takes `EngineLock::Watchpoints`, and tests each set, each condition and each value that was folded, with a `SharedCellLocker` on the object, and adds the watchpoint. A holder that waits for this lock lends its object, which is then as it was before the change or after it.
   If one fails, the code is thrown away.
3. From here on A finds the flag. So it does not matter that B installs the code later, or whether A fires in between: the point at the entry sees it.

A loaded value without a watchpoint (`addLoadedProperty()`) is tested in the same step and not before it.

## Inline caches

Only the thread of a `CodeBlock` changes its caches, and **no case rests on a watchpoint.** A case names the structure of each prototype on its way, and its code compares them at each use.

- `accessCaseWithThreads()` is the table of cases. `InlineCacheCompiler::CaseWithThreads` emits those that have a form for threads. All tiers use handlers. They get at objects through `ThreadsAccess` and `ElementAssembler`, and take no lock by themselves.
- A handler's code depends only on `shapeOfHandlerWithThreads()`, and is [shared](#shared-code). Those of custom and intrinsic getters and of custom values belong to a VM.
- The receiver's lock makes the lookup and the call of a custom setter one step, or the setter could overwrite what has hidden it since. So the slow operation calls that of a custom accessor, and its case only saves the lookup. Setters still take their own locks. Of the custom values only the `ErrorSettings` are cached, and need no lock.
- A site has one slow operation for good, in `RepatchWithThreads.cpp`. That notes the structures of the chain before the access (`PrototypeChainSnapshot`), and makes a case only if they are the same afterwards.
  It drops the cases of changed prototypes when it adds one.
- What `globalThis` lacks or inherits goes by the structure of the global object. So that becomes a dictionary before it gets another variable.
- A case also has the usual `ObjectPropertyConditionSet`. That is for the `*Status` classes, and nothing has watched it.
- `MegamorphicCacheWithThreads` has the structures of the prototypes in its entries, in place of an epoch. There is no `MegamorphicCache`, so a megamorphic site tells the DFG that it takes the slow path, and gets a cache there too. `instanceof` needs neither.
  A megamorphic `GetById` looks at the table through one thunk, and its cache fills it.
  No two prototypes have one structure, so each copy of a poly proto class needs a case of its own. In the table, the entry of such an object leads on to that of its prototype.
  A site becomes megamorphic whatever its other cases are. What no entry can stand for gets a case behind the megamorphic handler.
  A flat 16-bit key of a Latin-1 text never takes its 8-bit atom for its own, so it makes its site megamorphic, and has entries under its own characters.

## Compiling for several VMs

- The worklist belongs to the process, and a plan to the VM whose thread made it. Only that thread finalizes it. It does so at its next switch. If it sleeps, the monitor wakes it for that after 5 ms. For the root there is also a timer, which fires in its event loop. A Thread that polls for events of its own has none, since whatever wakes such a loop can make the root wait for it again, and emit `beforeExit` once more. So what its code holds is only let go when the Thread goes on, or after the next idle collection. Nor does anything wake a thread that native code has blocked, such as the root in `Bun.sleepSync()`, or one that runs an event loop from inside a turn. So once a DFG or FTL plan is ready, a collection keeps nothing alive for the code's weak references and structures, and cancels the plan if one of them has died. What it inlines, and the constants of its `CodeBlock`, live until the collection after that. A function whose jobs each have objects of their own would be compiled for ever, so this happens to it once in each VM: its later plans keep everything alive until they are installed. The check for a deadlock waits until every Thread has installed its code. If one has not after a second, or no collection has run, the next check does it all again, and no deadlock is reported before that. Only beside a Thread that defers collections, which can neither install code nor be collected, does the check go by what it sees. `jsThreadCollectionsBeforeInstalling` makes Threads slow to install, for a test. Each VM has lists of its plans, so a collection looks at each plan once. A key has the VM in it, because threads share the `UnlinkedCodeBlock` by which a Baseline plan goes.
- A compiler thread has no current VM. `vm()` of a cell or a realm gives it the plan's VM. Otherwise it would get the one that made the cell, and compile its address. It is not the VM's thread, so it must neither stop as one nor allocate.
- It reads a named property under the object's `cellLock()` or a `SharedCellLocker`. It has to, because until the first Thread starts the slots of a cacheable array can move with its header. It may take a `ConcurrentJSLock`, and an `EngineLock` never.
- A thread that waits for its plans is in a `BlockingScope`: the compiler may need a lock that it holds.

## The collector

- Compiler threads are suspended when all threads have stopped, as today. No thread stops while it holds or waits for a lock, so none of them waits for a thread that has stopped.
- **An eden collection skips the roots of a VM that has not run. One with a plan counts as having run.** A compiler thread picks up young cells of other threads, and may be the last to refer to them.
- Each heap keeps its own `CodeBlock`s and stub routines, and finds them on its own stacks, since no other thread runs them. **Parked frames are scanned only once.** So what they run is recorded with the fiber, and counts as executing in each collection
  until the fiber has run again. Otherwise old code would be thrown away under it.
- **Optimized code is held weakly** by the Baseline code of its VM. If something that it refers to dies, it is jettisoned in the last pause (`jettisonUnproven()`), while its thread is stopped outside of it.
  An offer of shared code is weak too: it keeps the code only while all that the code refers to lives. A thread that resumes after a collection fences its instructions, since the collector may have patched a call of its code.
- **Optimized code ages** by the rules for one thread (`shouldJettisonDueToOldAge()`), each instance by its own counter and its own VM's heap. A carrier that has run a Thread since the last collection counts as active, even if it has not allocated.
  An instance that ages out invalidates nothing. The original stays as long as any instance does. The offers of a function age together, since a new VM gets to the FTL's through the DFG's.
- Each VM has profiles and inline caches for all that it has run. With over 2,000 copies in all, the markers reconcile them a heap at a time, because longer pauses also make eden larger.
- **The copies of a function age together,** in a full collection, once what each VM runs of it is old. They keep each other alive, so a frame, a Baseline plan or an inlined call on any VM keeps them all. Other plans are cancelled.
  A copy whose optimized code has aged out is old until it runs.
  The last pause unlinks their calls and clears the executable (`jettisonAllCopiesAtGCEnd()`), and destroys them, at about 1 µs each. Unless all threads are idle, it drops at most `maxCodeBlocksToAgeOutWithThreads` more than the last collection found old and had to keep.
  A `CodeBlock` that is on no stack needs a root across any wait. Code at the top level stays, and without the JIT all code does.
- Other dead code is unlinked by its own thread.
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
## Arrays and views

`ElementAssembler` has the accesses for all tiers. Right behind Fixup, each node that uses a butterfly's elements or length gets one of two forms.

- A length, and a read or a store that expects to be in bounds, keep their node. Their storage is a `GetValidatedButterfly`, and a length is only merged with one from the same such node.
  A late phase adds `CheckButterfly`. If these keep exiting, the site stands alone.
  A store tests the current length. Unless its array has not escaped, it is in a shared write or behind a [hold](#holds), and tests the shape and the butterfly there.
- Any other becomes an `AccessSharedElements`, which stands alone. It takes from `CheckArray` and its like only that it has an object, or an array, which has had the shape.
  A miss that gives `undefined` or `false` is confirmed in a shared write, or by the header if the shape is undecided. An `ArrayStorage` is read and overwritten in such a write too, and elements that may move are read in one. A hole in its vector is filled in an exclusive write, which in a bad time also looks at the prototypes. Anything else goes to an operation, which locks.
  It needs no write if its array has not escaped. A store to a negative index exits, since a setter could publish the array.
- Behind its load, a read compares the index with the length again, [as the interpreter does](Threads.md#elements).
- On ARM64 a vector does not grow in place, since the load of an element can pass that of the length.
- In the FTL, each case of a polymorphic access has the code of such a node for a shared array.
- `indexOf()` and `includes()` have their ordinary code in a shared write, if they search numbers, or for an object or a symbol. Otherwise an operation searches, with no lock if the array is an unchanged literal.
- `slice()` in the FTL allocates by a validated length, and copies in a shared write if the structure, the butterfly and the length are still the same.
- A `push()` of up to eight values or a `pop()` that is not inlined goes to a thunk, which makes a write. To grow or convert the array, that calls the host function.
- A `sort()` of up to 16 elements is inlined as usual. With two or more, one operation takes its copy in a shared write and another puts that back under the lock. If the length or the structure has changed in between, it starts again. It polls before each comparison.
- `shift()` is an operation, and the other functions of `Array.prototype` stay calls. A short array is spread in a shared write. Otherwise spread and `apply()` use the interpreter's C++.
- A step of an array iterator object replaces the index if that is still the one which it has read. To end the iterator it reads the length again, under the lock. Allocation sinking takes either for a plain store. If it keeps failing, the whole step is an operation.
  With the DFG, `next()` is a function of `ThreadOperations.js` that does the same. `for`-`of` over an array makes no such object.

Views have their ordinary code. A poll counts as changing every view's vector, length and elements. Those of a constant view are folded until its realm first detaches one.
`Atomics` count as changing everything. In line they exit if the thread has a `lastIndex` of its own to give up.

### Holds

In a strip, each array that is overwritten and likely to be the same in each turn gets one of eight slots. While the thread has the array in that slot of its `LoopHolds`, the VM has its butterfly and length (`HeldVector`).

    store:  if (index >= vm.held[slot].length) hold the array;  butterfly[index] = value

If the butterfly was not hoisted, that is compared too. The write barrier stays.

- **A hold is only a cache.** Each store asks for it, so any code may release all holds, and must before it waits for another thread. The operations of reads and writes do. So does a `ReleaseHolds`
  on each way out of the strip and in each block that may allocate or lock in another way, and so does an OSR exit. If every turn gets to such a block, the stores are writes.
- An array is held in line by the thread's tag, or by the shared bit if the thread need not fence. Otherwise an operation adopts it or sets that bit. If `LoopHolds` refuses, it makes that one store under the lock.

## Built-in objects

`dfg/DFGSharedBuiltins.cpp` has the forms for both tiers, and `mayInline()`, the list of the intrinsics that have been looked at. Any other stays a call. The forms reach what belongs to a thread from `loadVM()`.
A hot operation gets no test for threads. Its caller picks a thin one of that file, with `OR_WITH_THREADS()`. **The slow path of a node without effects must not repeat a lookup** that a test in front of it has answered.

- **Strings.** A rope can be resolved between two loads of its first word. So code tests the word that it goes on to use, and does not take the per-cell bit as proof that a `StringImpl` which it has loaded before is an atom.
  A flat string stays flat and keeps its width, and the other words of a rope never change, so all else is as without threads.
- **`Map` and `Set`.** A lookup or a step loads one word of the table, and then needs the owner to be unlocked and the storage not to be obsolete. An entry stays where it was found, also in a storage that becomes obsolete, so its address can be kept. Its value is compared with the deleted mark.
  A step of `for`-`of` is one node, `MapIteratorStep`. It locks the iterator unless the loop has made that itself. `next()` uses it too. `forEach()` steps its `ForEachCursor`. Changes are made by operations. They give a table the tag of the thread as a write does, and its owner sets the held bit in a section.
- **`Object.defineProperty()`** reads a descriptor in one step. So only a literal that has not escaped is taken apart.
- **Weak tables** are searched as in C++, with a look at the version for each bucket.
- **RegExp.** A call of a pattern's code finds the thread's copy of the `RegExp`, and records the match in the thread's `RegExpGlobalData`. A subject of `minLengthOfLongSearch` goes to the operation, unless a sticky `test()` goes on in it, and no match is folded.
  That exception keeps lexers fast, and is a limit: in the FTL, while a `/y` `test()` runs from a `lastIndex` above 0, its thread is a straggler ("Stopping threads" in `Threads.md`).
  So nothing is collected until it ends, and threads that allocate are slowed down while the heap grows. In every tier the same holds after 32 searches in one 16 KB region of a subject.
  `lastIndex` is read and stored among the recent `OwnLastIndices`, without the lock, so that of a `/g` or `/y` RegExp is made read-only with the other threads stopped.
  Another thread can store an object there at any time. So each node whose operation reads it counts as running JavaScript.
  One that threads keep overwriting is striped as in a compiled program, and operations store to it.
  Where only its type matters the word is read, unless the thread has stored a cell in some `lastIndex`. The filters that rule a match out do not test for that, so they may not convert a cell that another thread has overwritten.
  A literal that is only the argument of `replace()` or `match()`, or the receiver of `test()` or `exec()`, has an ordinary `lastIndex`.
  Not done: so could any RegExp that does not escape. Today a `/g` literal in a local variable gets an entry for each object, and those spill into the map. Work on that map adds about a tenth to the time of the `moo` lexer.
  `operationRegExpExecStringWithThreads` reads and stores a recent entry as machine code does, and leaves any other case to `RegExpObject::exec()`.
- **`for`-`in`** validates the read of an own property as the interpreter does. A store is an ordinary `PutByVal`, and the operation finds the next element.
- **Generators.** With the DFG, `next()` is a function of `ThreadOperations.js`, so the body can be inlined. It takes the same claim as the native `return()` and `throw()`. `for await` awaits a promise (`AsyncIteratorNext`).
- **`Lock.prototype.hold()`** is such a function too. It takes and releases the lock [as compiled code does](Threads.md#lock-in-compiled-code). Its `CompiledHold` comes from a list of the VM, and names the entry into the VM
  whose termination ends it. The nodes of a claim and of a hold clobber the world, so no access moves past them.
- **`Atomics` on a property** look up the structure and the name in `AtomicSlots`, a table of the VM that each collection drops. A slot in the cell is changed in a [write](#writes), by a compare-and-swap.
  It is read with no lock, behind a fence that keeps the test of the structure from passing earlier stores. A `compareExchange()` that fails is such a read, unless it finds a string or a BigInt.
  Such a `compareExchange()` tests the structure again behind its load, because `Object.defineProperty()` stores the last value of a property before the structure that makes it read-only. Optimized code leaves a locked object to C++, which waits only while `numberOfAttributeChanges` says that some thread is between those two stores, on any object.
  Everything else takes the lock, and that `compareExchange()` takes it exclusively: a slot of the butterfly, an element, a dictionary, a prototype, any object that is not plain, and all without `threadsUseJIT()`. So do `wait()`, a read-only slot and a key that is not yet an atom.
  The lock's queue is what keeps them fair. `JSTests/threads/resources/atomics-fairness.js` gives the slowest thread for each pair of uses. One back-off in front of the queue gained nothing at 1 microsecond and cost up to 4 times at 8.
  A `load()` without the lock gained little. A failing `compareExchange()` without it cost a loop of them beside plain stores up to 12 times. Single cells differ by almost 3 times between runs of the same code.
- **`Object.keys()` and `for`-`in`** take the list that the structure has cached only if the object is unlocked at the same moment, or under its lock, in every tier. A read without the lock can have given the new value of a property
  whose attributes another thread is changing. So nothing is folded from a structure that has been proven.
  The same goes for the keys that `for`-`in` finds in prototypes. Where watchpoints guard the cached list, they fire before the value is stored. Where only the chain's structures do, C++ waits for each prototype's lock first, if `numberOfAttributeChangesOfPrototypes` says that some thread is changing attributes of one.
- **`ThreadLocal`** uses `RecentThreadLocals`, and **`Math.random()`** the state of the thread.
- **Proxies** have their ordinary cases in inline caches, which call builtins. `Thread.restrict()` replaces the handler, so those need no test.
- **WebAssembly** is called through a call cache, whose entry checks the thread. There is no `CallWasm`.
- **A built-in constructor** only gets an allocation profile if its `prototype` is not configurable, since another thread could make it an accessor. Bun's streams and emitters get none: with such a `prototype`, copying the descriptors of two classes to one object can throw.
- **`@asyncContext`** is a custom getter with threads. The DFG and the FTL load the tuple of the VM in line (`GetAsyncContextOfThread`).
- **The host.** Custom getters and DOMJIT functions are called as without threads, so they have to make the checks of their ordinary forms. An FFI call goes through its host function, unless it only passes and returns numbers.
  Then `CallFFI` converts them in line, and an operation blocks as the host function does. Another boxes a floating-point result, so that a whole number is an int32 in every tier. A pointer is checked not to be a cell, since nothing would pin its buffer.

## Order

The temporary option `useJSThreadsJIT` is off by default until the last step, which removes it. The usual options choose the tiers.

1. Every thread runs the same Baseline code, with generic operations for the heap. The tables exist.
2. Inline caches. The DFG and the FTL run on every thread, with every access standing alone.
3. Invalidation across threads, and the optimizations that rest on it and on ownership.
4. No node that real programs use is refused. Warm-up and memory: optimized code is shared too.
5. On by default with threads.

Known bug: a program can get a false deadlock error if it waits for a `FinalizationRegistry` to report something that it has let go of, but that the JITs still hold. Among others, an optimized frame of a blocked Thread can hold it.
A variable that has been set to `undefined` and is not read again keeps its old value in the stack, because optimized code leaves such a store out.
And an optimized `CodeBlock` that is on the stack keeps the structures and cells that its code refers to. The same goes for frames without threads, but none of those is blocked for ever.

## Testing

```
run-jsc-stress-tests --jsc <jsc> JSTests/threads-jit.yaml --filter 'baseline-eager$'
run-jsc-stress-tests --jsc <jsc> JSTests/threads-stress.yaml --filter 'three-threads-ftl-eager$'
bun Tools/Scripts/search-interleavings.ts <jsc> --quick --tier ftl
```

The first collection is `JSTests/threads` with each tier forced early (`THREADS_JIT_MODES`). The second is `JSTests/stress` inside one Thread, inside three, and before the first. CI runs the first, as part of `JSTests/threads.yaml`.
Run the search on a release build. With assertions, `validateDoesGC` keeps B3 from moving loads, which hides its mistakes. Only `ftl-warm-no-does-gc` turns that off.

A test has to show that it reached its tier. A mode sets `requiredTier`, and the `jit-*.js` tests fail for each loop in which `$vm.currentTier()` stays below it. So a refused node shows up
as "stayed in the Baseline JIT". To run only the races, set a lower `requiredTier`. For any other test it is only shown that the mode gets a Thread to the tier.

| Test | What it does |
| --- | --- |
| `jit-tiers.js` | Gets each kind of call, loop and exit to the tier on several VMs |
| `jit-shared-optimized-code.js` | Has one VM compile, and others take the code and go down paths that they have never run |
| `jit-properties.js`, `jit-assumptions.js`, `jit-elements.js`, `jit-library.js` | Compile a loop around one access, and have another thread change what it rests on. See `resources/hot-races.js` |
| `jit-one-carrier.js` | The same, with the change made on the reader's VM |
| `jit-between-instructions.js` | Makes the change behind each instruction of an access in turn, by single-stepping. `hotRaceOptions = { places: 500 }` does that for the other tables. Linux on x86-64 only |
| `jit-interleavings*.js` | A sample of `resources/interleavings.js`, which enumerates short functions, makes each change between each two nodes, and compares the outcome with every interleaving. `resources/random-interleavings.js` draws the objects, the warm-up and the changes at random, and also runs new code between the instructions of a first change. `resources/invalidations.js` invalidates the code of random statements between their nodes, and compares their effects. It also draws changes that matter to an expression, which has to show them behind a flag |
| `jit-memory-order.js` | Stop flags, older values, publication, `Lock` and `Atomics`, for each kind of place |
| `jit-fuzz-races.js` | The race fuzzer with compiled operations |

Each fast path gets a line in the race fuzzer, and a read or a change in those tables that fails when its check is taken out.
