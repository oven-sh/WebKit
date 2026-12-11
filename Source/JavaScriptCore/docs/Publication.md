# The publication barrier

**A prototype, run on x86-64 Linux only.** It keeps the invariant of `LocalCollection.md`: no shared cell, and no other VM, refers to a local cell.
In a build with `ENABLE_LOCAL_COLLECTION`, it is on with `useUnsoundLocalCollection`, and without local collections with `trackPublication` or `verifyPublication`, which also work in the interpreter.
A compiled program has the barrier only with `--aot-testing=PublishCells`, which also turns the sharing analysis off, or with `PublishCellsWithAnalysis`.

## The test

`LocalCollector::isShared()` is the truth. A `CellState` above `sharedThreshold` proves that a cell is local: `LocalWhite`, which Structures give new cells while
publication is tracked, `LocalGrey` for one that is remembered, and the tag of a VM (`AOTOwnership.h`). Publishing takes those off. The ordinary three states and the
other tags say nothing. So only cells that a marker has just visited may be shared in bulk.

The test comes before the store. Filled slots and variables are read and overwritten without a lock, so afterwards another thread could take a reference
out of the graph before the publisher has seen it. A shared owner is still remembered for the global collector.

| Who stores | What publishes |
| --- | --- |
| `WriteBarrier::set()` | The generational test, moved in front, with `sharedThreshold` as its threshold |
| Other C++ | `Heap::storeWithBarrier()` or `Publication::willStore()` |
| C++ that has only a barrier behind its store | `Publication::didStore()`. Without a value it scans the owner, before its lock is let go. That is in time only for new storage |
| The interpreter | `publishBeforeStore` |
| Compiled code | A test in front of each operation that `retains` an operand in another, shared or not (`AOTPublishedOperands.h`) |
| Stubs | Those that leave a cell to C++ if it needs a barrier do so for a shared one. Others ask `branchIfPublished()` |
| Machine code that has only the stub `WriteBarrier` behind its store | That has a shared owner scanned, which is in time for one that is confined or still being made. `RememberOwner` is for published values, and scans only if it has to call C++ anyway |
| A coroutine | `didFill()`, before another thread can resume it |
| WebAssembly | `emitPublication()`. A global counts as shared |
| `Strong`, `Weak` and `protect()` | `willHoldInHandle()` (`publishFromHandles`). An embedder's own handles do the same, unless they are known to stay on their thread |
| Module variables and the tables of a home | They count as shared from the start of the first thread |

In the interpreter, publishing a closure shares its scopes but only the variables that its text names. The others stay private until a closure that names them is
published, or anything else that leads to the scope. A compiled closure has copies of its constants, and publishes the whole of an environment.

## The verifier

`--verifyPublication=1` prints each kind of finding once, to the file `PUBLICATION_LOG` if that is set. `2` crashes, except on `word` and `stack`.
Heaps are checked when a global collection has marked, so use `--collectContinuously=1`, and leave local collection off: it frees the evidence.

| Finding | Meaning |
| --- | --- |
| `edge`, `root` | A shared cell or table, or a cell or root of another VM, refers to a local cell |
| `weak` | A weak table of compiled code has a local cell of another VM. Only with assertions |
| `hint` | The state of a shared cell says that it is local |
| `use` | A thread has published or, with assertions, locked a local cell of another. It needs no collection, and does not trust `visitChildren()` |
| `late` | The barrier at that address published something after its store |
| `late, locked` | Likewise, under the owner's lock |
| `word`, `stack` | A word of a shared cell or of another VM's stack is the address of a local cell. It may be stale |

With `--shareAllSurvivors=1 --slowPathAllocsBetweenGCs=4`, any program that has started a thread tests the barrier of each of its stores, and `late` is to be expected.
`--skipEveryNthPublication` makes faults for it to find. `JSTests/threads/resources/publication-routes.js` lists ways to hand an object over.
