# Local collection

**A prototype, behind `useUnsoundLocalCollection`, for compiled programs.** It frees live cells in programs whose threads exchange
objects, until there is a barrier that calls `LocalCollector::publish()`. See "What is missing".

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

When a thread's function returns more than a few thousand cells, the VM collects once and shares all that is marked, block by block.

## Beside the global collector

The global collector marks local and shared cells alike, concurrently, as before. It is started by what only it can free: what has been
published, what the root allocates, and the survivors of a VM with more than `maxOldLocalBytes`. That limit also bounds a local pause,
during which the thread is a straggler.

No local collection begins while it marks, and allocation counts for it meanwhile. Publishing then sets no marks, which would hide
cells from it. At its end the shared bits of dead cells are cleared.

## Weak references and the engine's cells

- **A shared `WeakMap` or `WeakSet`** can have a local key. The entry is in the table, where no other thread can ask for it, and in a list
  of the VM. A local collection marks its value if the key lives, and removes it under the table's lock otherwise. Publishing the key
  publishes the value.
- **Structures** are published if their prototype is shared. Any other is *pinned*: a root of local collections, which keeps its prototype
  alive and local. The values of `WeakGCMap`s and the targets of a `FinalizationRegistry` are published.
- **Executables and symbol tables** are roots, because their destructors need a pause.
- **Atoms** are counted, not traced, so nothing changes.
- **Caches** belong to a VM already. A local collection finalizes them as a global one does.

## What is missing

- **The barrier.** `didStore()` stands in for it: it notes stores *after* they are made and publishes at the next allocation of a block.
  Module variables and the realm's tables are scanned before each local collection. `verifyLocalCollection` prints what that has missed.
- `publish()` uses `visitChildren()`, so it cannot run under a cell's lock, and it follows edges that should be roots of a VM.
- Handles (`Strong`, `Weak`), tasks and native objects that carry a cell to another thread do not publish it.
- The weak tables of a home, the frames of an error and the wrapper of an `ArrayBuffer` can refer to local cells.
- The root's VM, and a VM that has run the interpreter, do not collect locally.
- Shared cells are born old. Many short-lived ones beside a large heap need a global eden collection that goes back to the marks of the
  last global collection, and so a remembered set that local collections do not empty.
