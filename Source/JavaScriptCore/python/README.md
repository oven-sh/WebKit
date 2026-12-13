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
- JavaScript passes a Python callable the arguments that fit it (`Arity`). `kw({...})` from `python:js` makes keyword arguments. Parameters of JavaScript are positional-only for Python, and keyword arguments arrive as an object, in the place of a pattern if there is one.
- `stack` and tracebacks have the frames of both languages, and so does `sys._getframe()`. All code of JavaScript belongs to the module `js`.
- Objects with `__fspath__` are paths where file URLs are.
- An operator of JavaScript calls the overload if the type of an operand has one. Otherwise, or if that answers `NotImplemented`, it does what it always does.
  Conditions call `__bool__`, `++` and `--` add and subtract 1, brackets and `in` mean the property where the method raises `LookupError` or `TypeError`. Python has nothing for `===`, `>>>`, `??` and `typeof`.
  `int`, `float`, `str`, `bool`, `None` and `list` are the types of JavaScript, which overload nothing.
- A proxy of a Python object has its type, is equal to it, and is `self` in its methods. Handlers see attributes, and the items of `list`, `dict` and `set`, which keep the meaning they have in Python (`Request`). A proxy of a class is taken for the class.
  In JavaScript, brackets, `in` and `delete` ask the handler for a property.
- `contextvars` and `AsyncLocalStorage` travel together. Cancelling a task cancels what holds up the promise it waits for.
- What JavaScript stores, replaces or spies on is seen by Python. Where a name means something else in the other language (`pop`, `sort`, `get`, ...), each keeps its meaning.
- The environment, the working directory, the arguments, the time zone and the clock are those of the process.

## Classes

They can be derived across the languages, in both directions. A class of JavaScript below a class of Python is made by the metaclass, when its definition is complete.

- `extends bases(A, B, kw({ metaclass }))` from `python:js` gives several bases and keywords. `super` goes to what follows in the method resolution order of the receiver (`PyNextInOrder`, `PyType::rests`). A constructor comes before an `__init__` method.
- Static members are class attributes. Instances only have them in JavaScript if they take the place of an attribute of Python.
- What Python puts in the class, and descriptors in static fields, are as in any class of Python. An accessor stands for them, which looks like data (`newWindow`).
- `name` and `length` of a class are those of JavaScript unless it has such an attribute. Methods, properties and slots do not count, as they are for instances.

## Modules

- JavaScript imports a file, or `python:name`. The record (`createModuleRecord`) runs in its turn, has live bindings, and the module for `default`. A file is one module, whatever it is called; another query makes another one.
- Python imports what it finds itself first, then scripts beside it and packages in `node_modules`. `_` stands for `-`, `scope.name` for `@scope/name`.
- In a cycle, an importer takes a module as it is if waiting for it would never end (`holdUp`).
- With mocks or plugins, an import gives what the loader of JavaScript has under the key of the module (`_js_registry.py`). Installed packages and the library have one instance.
- The bundler asks `_bun_build.py` what a module needs. Files go into archives, which appear below `/$bunfs`. Installed packages with more than source code are unpacked once, other files when the system has to see them (`realFile`).
  `[project].dependencies` limits what comes along. Processes that Python starts load the same (`BUN_PYTHON_PRELOAD`).
- Once modules are loaded again (`--watch`, `--hot`, the development server, `require.cache`), `.pyc` files of the project go by hash.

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
Each subinterpreter has a `VM` of its own. `_remote_debugging` reads the frames of all tiers out of another process (`PyRemoteDebugging.cpp`).

## The event loop

Both languages use the event loop of the embedder, on the main thread (`PyAsyncio.cpp`). It never runs beneath one of its callbacks. What blocks blocks it, in either language.

- In its callbacks, and beneath modules and async functions of JavaScript, it is the running loop of `asyncio`, so `asyncio.run()` refuses.
- A Python program runs it with top-level `await` or with `asyncio.run()`, which takes over what is already going on. It goes on when the program has ended.
  Plain functions and built-ins of JavaScript between the program and `asyncio.run()` make no difference. Beneath native functions of the embedder it refuses (`Callers`).
- `SystemExit` and `KeyboardInterrupt` that nothing catches come out of `asyncio.run()`, or else end the process. If they are due to a signal, JavaScript cannot swallow them (`insistOn`).
- Where `await` is allowed, an `import` statement awaits a module that awaits, as it does in JavaScript. Elsewhere in the running loop the `await` of the module raises `RuntimeError`.
- Other threads have loops of their own. Promises are settled on the main thread, which must not block on those that wait for them.
- A forked child gets a new one: what JavaScript was waiting for stays with the parent, like the other threads.

## Extension modules

A `PyObject*` is an encoded `JSValue`, or points to a `CObject` for types and for objects whose memory C owns. Modules built for abi3t load as they are. Others have to be compiled with the adapted headers of the installation, which turn field accesses into calls. Programs that embed Python are shared objects that the executable hosts.

## Known differences

- Internals without effect on programs: addresses, sizes of split dictionaries, specialized instructions, the headers in `internal/`.
- Binaries built for the object layout of CPython, abi3 included, are refused. Packages that switch C stacks or use internal structures (greenlet, msgspec, orjson) do not build.
- A loan only ends at a collection, so an object that JavaScript has seen is finalized no earlier.
- Signal handlers wait for JavaScript to return. A second `SIGINT` raises `KeyboardInterrupt` at once, if it has the default handler.
- Native code that needs the layout of an object either works on the target of a proxy, unseen by the handler, or refuses it.
- A metaclass has to return the class that it has made for a class of JavaScript. Static members come after methods in its namespace.
- `'add' in set` asks for the item, so libraries that look for methods this way find none.
- Names of modules are global: two npm packages that both `import util` from their own directories get the same module. Relative imports are told apart.
- The fake timers of `bun test` leave `asyncio` alone.
- A thread state cannot move to another thread while it has frames.
- Automatic collections do not start at exactly the same allocation.
- A few orders of release on error paths, and some results of `gc.get_referents()` and `sys.getrefcount()`.
- `ssl` is BoringSSL: no post-handshake authentication, no renegotiation by servers.
- Linux only. Other systems compile or, like Windows, are not ported.

## Testing

In Bun: `test/js/bun/python`. `cpython/run.py` runs the test suite of CPython, `lifetimes/` has programs whose output is compared with that of CPython, `boundary/` and `tooling/` use both languages, `fuzz/` is a fuzzer that has CPython for a reference.
Options: `stressPythonLifetimes`, `verifyPythonLifetimes`, `stressPythonLoans`, `stressPythonExits`, `logPythonLifetimes`, `compilePythonStatically`.
