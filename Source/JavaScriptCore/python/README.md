# Python in JavaScriptCore

Python 3.15 as a second front end of the engine. No code of CPython's interpreter is used; its `Lib/` is embedded unchanged by the embedder.

Work in progress. It is only built by Bun's own build of WebKit (the `-local` profiles), not yet by CMake.

## Pipeline

`PyLexer`, `PyParser` (generated from `generator/Python.gram`) → `PyAST` → `PySymbolTable`, `PyCodeGenerator`, `PyFlowGraph` produce the same `co_code` as CPython, which `dis`, `marshal` and tracing expose →
`PyTranslator` turns a code object into JSC bytecode, once for each form (plain, method, body, resume, construct) → LLInt (`llint/LowLevelInterpreterPython.asm`), Baseline (`PyBaselineJIT`),
DFG (`PyByteCodeParserInlines`, `PyFixupInlines`, `PyDFG`), FTL (`PyLowerToB3Inlines`). `PyStaticAnalysis`, `PyStaticCompiler` and `PyStaticCode` compile the same bytecode ahead of time.

## Values

Every Python value is a `JSValue`: `str` is `JSString`, `list` and `tuple` are `JSArray`s, large `int`s are `JSBigInt`, `bytes` and `bytearray` are `Uint8Array`s, instances have structures and inline properties, functions are `JSFunction`s, exceptions are errors, `None` is `undefined`.
A `float` with an integral value has an encoding of its own, which JavaScript moves unchanged and calculates with like any number.
`PyHooks.h` is all that the rest of the engine and the embedder know.

## The two languages

A value is never copied or wrapped when it crosses.

- `PyInterop`: what JavaScript sees of Python objects. They have real prototype chains, which follow the types.
- `PyForeign`: what Python sees of JavaScript values. A class is a type, a plain object and a `Map` are `dict`s, a `Set` is a `set`, a promise is a coroutine.
- Classes can be derived across the languages, in both directions.
- `contextvars` and `AsyncLocalStorage` travel together. Cancelling a task cancels what holds up the promise it waits for.

## Writing built-ins

`PyDefinitions.h` lists the markers (`PY_TYPE`, `DEF`, `SLOT`, ...). `generator/generate_defs.py` makes the tables and argument parsers from them, with signatures and docstrings from `generator/Docs.json`.
A function fails by returning an empty value with an exception pending, which `TRY` propagates. References to cells are declared with `PY_FIELDS`, which adds barriers and visiting.

## Memory

The garbage collector of JavaScriptCore owns all memory. On top of it, Python objects count their references, so that finalizers, weak references, buffer exports and `tp_dealloc` run where CPython runs them, in all tiers, without clocks or forced collections (`PyLife.{h,cpp}`).

- One byte of the cell header holds the count, which spills into a table. At zero the object dies and lets go of what it refers to. The cell is reclaimed by the collector.
- The translator knows which values a frame owns (`py_copy`, `py_store`, `py_release`, `FrameLayout`). The optimizing tiers remove pairs of retain and release (`PyCounting.cpp`).
- Native code notes what it holds in a pool (`noted`, `PoolScope`, `Reentry`).
- An object that JavaScript gets hold of is *lent*: all of JavaScript counts as one more reference, and Python goes on counting. The marker finds out when JavaScript no longer reaches the object, and the loan is taken back.
- `PyCollector.cpp` finds cyclic garbage like CPython does, also through JavaScript and through extension modules.

## Threads

Threads of an interpreter share a `VM` and take turns (`GlobalLock`). The one that runs has the identity of the thread that the embedder made the `VM` for (`Identity`), and takes along what scopes on its stack have set (`SetForScopeOfThread`), so any of them can call JavaScript.
The event loop of the embedder belongs to one thread at a time (`PyAsyncio.cpp`). Each subinterpreter has a `VM` of its own. `_remote_debugging` reads the frames of all tiers out of another process (`PyRemoteDebugging.cpp`).

## Extension modules

A `PyObject*` is an encoded `JSValue`, or points to a `CObject` for types and for objects whose memory C owns. Modules built for abi3t load as they are. Others have to be compiled with the adapted headers of the installation, which turn field accesses into calls. Programs that embed Python are shared objects that the executable hosts.

## Known differences

- Internals without effect on programs: addresses, sizes of split dictionaries, specialized instructions, the headers in `internal/`.
- Binaries built for the object layout of CPython, abi3 included, are refused. Packages that switch C stacks or use internal structures (greenlet, msgspec, orjson) do not build.
- A loan only ends at a collection, so an object that JavaScript has seen is finalized no earlier.
- A forked child has no event loop for JavaScript: promises that wait for input, output or timers do not settle.
- Blocking calls of JavaScript (`Bun.sleepSync`, `spawnSync`, `Atomics.wait`) do not let other threads run.
- Proxies of Python classes and functions are not accepted everywhere their targets are.
- Ahead of time, an import attribute on a `.py` file is ignored.
- A thread state cannot move to another thread while it has frames.
- Calls and accesses across the languages have no inline caches yet.
- Automatic collections do not start at exactly the same allocation.
- A few orders of release on error paths, and some results of `gc.get_referents()` and `sys.getrefcount()`.
- `ssl` is BoringSSL: no post-handshake authentication, no renegotiation by servers.
- Linux only. Other systems compile or, like Windows, are not ported.

## Testing

In Bun: `test/js/bun/python`. `cpython/run.py` runs the test suite of CPython, `lifetimes/` has programs whose output is compared with that of CPython, `fuzz/` is a fuzzer that has CPython for a reference.
Options: `stressPythonLifetimes`, `verifyPythonLifetimes`, `stressPythonLoans`, `stressPythonExits`, `logPythonLifetimes`, `compilePythonStatically`.
