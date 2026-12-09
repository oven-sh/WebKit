# ENABLE(COMPRESSED_HEAP)

An experiment, off by default: small integers (Smis) and compressed pointers, so that a value in the heap takes 4 bytes.
Bun builds it with `--webkit=local --compressed-heap=on`.

## What is compressed

Registers, the stack and every API keep the NaN-boxed `JSValue`. A load decompresses and a store compresses.

| 4 bytes | Still 8 bytes |
| --- | --- |
| Properties, inline and out of line | Elements of `DoubleShape` |
| Elements of every other shape | Internal fields, global variables, `DirectArguments` |
| Closure and module variables | Any other `WriteBarrier`, such as those of `JSFunction` |
| The tables of `Map` and `Set` | `JSString`, WebAssembly GC objects |
| The butterfly pointer, a scope's parent and symbol table | |

## The encoding

The heap lies in the low 4 GB, so a compressed pointer is the pointer. `CompressedHeap.h` has the map.

| Bits of a `HeapSlot` | Value |
| --- | --- |
| below `0x80000000` | The `JSValue` with those bits: a cell, `undefined`, `null`, a boolean, or empty |
| below `0xa0000000` | The number in the box at that address |
| the rest | The integer `bits - 0xc0000000`, from -2^29 to 2^30 - 1 |

An element of `Int32Shape` is an `Int32Slot` instead. It holds any int32 but `int32Hole`, whose bits are the hole, so arrays
of hashes need no boxes. **`Int32Shape` and `ContiguousShape` therefore do not share bits**, and neither has the size of
`DoubleShape`: a conversion to `DoubleShape` allocates.

## Boxes

A box is 8 bytes with no header and a mark byte on the side (`NumberBoxSpace`). No `JSValue` ever refers to one.

- Allocating a box never collects, so the DFG's `doesGC()` is unchanged. A loop that allocates nothing else is stopped by a
  trap, `NeedNumberBoxCollection`, which jettisons its code.
- The allocation runs the owner's write barrier, so the JITs still leave out barriers for values that are not cells.
- JIT code overwrites the box of a property or a closure variable in place. This needs no field types in `Structure`, but
  whoever copies such slots has to call `unshareBoxes()`. Elements always get a new box and can be copied as bits.

## The compilers

`AssemblyHelpers::loadSlot()`, `storeSlot()` and `replaceSlot()` put the predicted case in line and the others behind the
code. In the FTL, `SlotSpeculationPhase` moves a type check up to the load, where it is made on the compressed bits.

## Limits

- Linux x86-64 with mimalloc, without ASan. macOS on ARM64 does not map the low 4 GB and would need a base register.
- For all VMs of a process together: about 1.6 GB of cells and small butterflies, 1.5 GB of large butterflies, 256 MB of
  Structures and 58 million boxes. The characters of strings and the contents of `ArrayBuffer`s lie outside.
- The collector paces itself by the size of RAM, not by these ranges. An allocation that finds one full collects and tries
  again, but where collection is deferred it fails, although there may be garbage.
- Heap addresses are predictable, and the conservative scan takes more integers for pointers.
- `aot/` is compiled but not ported, and a compiled image aborts at start. The LOL JIT is not ported and is turned off.
  The FTL's inline caches always use a stub.
- Machine code allocates boxes from the VM whose lock the thread acquired last, so a thread must not run one VM inside the
  lock of another that it acquired later.

## Testing

`JSTests/stress/compressed-heap-*.js`. Define `COMPRESSED_HEAP_INT32_HOLE_FOR_TESTING` as a small integer to have every
other test store the value that `Int32Shape` cannot hold.
