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

**Code belongs to a VM.** A thread already runs its own copy of a `CodeBlock`. That copy tiers up, so machine code can keep naming its VM, its allocators and its
scratch buffers, and an inline cache keeps its one writer. What a shared executable or `UnlinkedCodeBlock` points to must work on every VM.
This alone warms up as slowly as Workers do. Sharing profiles and code comes afterwards, so new code gets at the VM through one helper.

**Nothing is compiled until it has been looked at.** Each opcode, kind of access case and DFG node has an entry in a table with no default: it is safe as it is,
has a form for threads, calls the generic operation, or is refused. A function with a refused node stays in the tier below. One that is added upstream does not build without an entry.
An entry also answers for the operations that its node calls.

**Optimized code keeps a fact about the heap only for a reason.** The fact cannot change, or the object has not escaped, or the thread owns it or holds its lock, or a watchpoint guards it.
Any other access stands alone and is validated as in the interpreter. The aim is that objects which one thread changes, and objects which all threads only read, get nearly today's code.
Unlike code that is compiled ahead of time, this code can be thrown away, so the watchpoints of Filip Pizlo's design can be used. Arrays share their structures, so they need a test per object.

**A watchpoint fires before its change can be seen.** The threads with code that depends on it are first brought to a point where that code can be invalidated, and only
those threads. The difficulty is that watchpoints fire under locks today, and a thread that holds a lock or waits for one cannot be stopped.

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

## Order

The temporary option `useJSThreadsJIT` is off by default until the last step, which removes it. The usual options choose the tiers.

1. The Baseline JIT runs on every thread, with generic operations for the heap. The tables exist.
2. Inline caches. The DFG and the FTL run on every thread, with every access standing alone.
3. Invalidation across threads, and the optimizations that rest on it and on ownership.
4. No node that real programs use is refused. Warm-up and memory.
5. On by default with threads.

## Testing

A test has to show that it reached its tier. `JSTests/threads` runs with each tier forced early, and `JSTests/stress` runs with threads on, also inside a Thread.
Each fast path gets a line in the race fuzzer, and a test that fails when its check is taken out.
