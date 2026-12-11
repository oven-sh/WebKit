# Local collection

**A prototype, behind `useUnsoundLocalCollection`, for compiled programs.** It frees a live cell that has got to another thread without
the barrier of `Publication.md`. See "What is missing".

A VM collects the cells that no other VM can reach, by itself and while the others run. The heap is the VM's, not the `Thread`'s.

## Three states

| State | Mark bit | Shared bit | Freed by |
| --- | --- | --- | --- |
| Young and local | no | no | any collection |
| Old and local | yes | no | a full collection, local or global |
| Shared | yes | yes | a global full collection |

**No shared cell, and no other VM, refers to a local cell.** Surviving a collection shares nothing. The shared bits are a bitmap beside
each block that has any, so storage has them too, and a whole block can be shared at once. Only `isShared()` knows where they are.

Publishing marks. So a local marker stops at every shared cell, and is the ordinary `SlotVisitor`. A local eden collection is the
ordinary one, with the roots and the remembered set of one VM. A local full collection first sets the marks to the shared bits. Neither
changes the versions of the marks, which all heaps have in common. Cells do not move, so stacks stay conservative.

## Beside the global collector

The global collector marks local and shared cells alike, concurrently, as before. It is started by what only it can free: what has been
published, what the root allocates, and the survivors of a VM with more than `maxOldLocalBytes`. That limit also bounds a local pause,
during which the thread is a straggler.

No local collection begins while it marks, and allocation counts for it meanwhile. Publishing then sets no marks, which would hide
cells from it. At its end the shared bits of dead cells are cleared.

## Suspension

A thread publishes and marks by itself, while the global collector has helpers. If more than an eighth of what was allocated lately
has been published or has gone on surviving, the group does without both the barrier and local collections for 16 global collections, or 256
if it has just resumed. `Heap::localCollector()` is null meanwhile and there are no shared bits. The last of those collections shares all
that it has marked. So does an eden collection at the start of the first thread, if the root's heap is large by then.

**Meanwhile a white cell, or one without a shared bit, may be in use by any thread.** Whatever skips a lock for a local cell needs another
state at birth, or `useSuspensionOfLocalCollection` off.

## Weak references and the engine's cells

- **A shared `WeakMap` or `WeakSet`** can have a local key. The entry is in the table, where no other thread can ask for it, and in a list
  of the VM. A local collection marks its value if the key lives, and removes it under the table's lock otherwise. Publishing the key
  publishes the value.
- **Structures** are published if their prototype is shared. Any other is *pinned*: a root of local collections, which keeps its prototype
  alive and local. The values of `WeakGCMap`s and the targets of a `FinalizationRegistry` are published.
- **An `ArrayBuffer`** is local until its wrapper or a view is published, which publishes its wrapper and its incoming references. A later
  view of it is local, and waits in `m_pendingReferencesToArrayBuffers`. It is published if it lives until that list is flushed.
- **Roots of a VM** that lie in shared cells: the values of `ThreadLocal`s, the last match of a `RegExp`, and what its tickets depend on.
- **The weak tables of a home** have only Structures and shared cells.
- **Executables and symbol tables** are roots, because their destructors need a pause.
- **Atoms** are counted, not traced, so nothing changes.
- **Caches** belong to a VM already. A local collection finalizes them as a global one does.

## What is missing

- Operations that the compiler finds confined are not known to publish, so a program has to be compiled with `--aot-testing=PublishCells`, which finds none.
  `PublishCellsWithAnalysis` keeps the analysis. It relies on the scan of a shared owner, which takes time in proportion to the owner's size.
- A bare pointer to a cell in native memory does not publish it.
- Dead old local cells, up to `maxOldLocalBytes` in each VM, stay until more survive or a global full collection comes.
- The root's VM, and a VM that has run the interpreter or WebAssembly, do not collect locally.
- A barrier without a value scans a shared owner. The stores that the verifier has seen to need that publish first, but others may remain.
- A Thread without an event loop publishes the frame that awaits `asyncJoin()` or `waitAsync()`.
