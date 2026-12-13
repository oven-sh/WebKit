#include "config.h"
#include "PyCAPI.h"

#include <cfloat>
#include <unistd.h>

namespace JSC::Py {

JSValue sysAttr(JSString* name) { return TRY(rt().sys->find(name)) ?: runtimeError("lost sys.%U", name); }

struct NativeAuditHook {
    void* function;
    void* data;
    NativeAuditHook* next { nullptr };
};
NativeAuditHook* firstNativeAuditHook;
API(PySys_AddAuditHook)(void* function, void* data) -> bool
{
    if (attachedThread() && mainRuntime->isInitialized && !AUDIT("sys.addaudithook"))
        return swallow(ty().RuntimeError);
    NativeAuditHook** link = &firstNativeAuditHook;
    while (*link)
        link = &(*link)->next;
    return *link = new NativeAuditHook { function, data };
}
void clearNativeAuditHooks()
{
    AUDIT("cpython._PySys_ClearAuditHooks") ? void() : clearError();
    while (firstNativeAuditHook)
        delete std::exchange(firstNativeAuditHook, firstNativeAuditHook->next);
}

bool auditSlow(const char* event, Values values)
{
    TRY_OR(return true, !rt().isUnobserved);
    PoolScope poolScope;
    PyException* pending = takeError();
    JSString* name = newStr(event);
    PyTuple* args = newTuple(values);
    for (auto* hook = firstNativeAuditHook; hook; hook = hook->next)
        TRY((prepareForExtensions(), static_cast<int>(callC(hook->function, event, args, hook->data)) >= 0));
    SetForScope noTracing(rt().tracingDepth, rt().tracingDepth + 1);
    FOR_EACH(hook, rt().auditHooks ? JSValue(rt().auditHooks) : emptyTuple()) {
        SetForScope tracing(rt().tracingDepth, rt().tracingDepth - TRY(isTrue(TRY(getOptionalAttr(hook, ID(__cantrace__))) ?: False)));
        TRY(!!call(hook, name, args));
    }
    restoreError(pending);
    return true;
}

static void writeToStandardError(JSString* text)
{
    PoolScope poolScope;
    if (PyBytes* bytes = text ? encodeUTF8(text, "backslashreplace") : nullptr)
        [[maybe_unused]] auto written = write(2, bytes->data(), bytes->size());
}

void writeToStderr(JSString* text)
{
    ErrorSaver saver;
    PoolScope scope;
    if (JSValue file = rt().sys->get(ID(stderr)); file && writeToFile(file, text))
        return;
    clearError();
    writeToStandardError(text);
}

// sys.stderr until the io module is ready.
struct PyPrinter : PyObject {
    PY_CELL(PyPrinter, PyObject)
    int file;
};
PY_TYPE(stderrprinter, "stderrprinter", PyPrinter, object)
JSValue newStandardPrinter(int file)
{
    auto* self = make<PyPrinter>(TYPE(stderrprinter));
    return self->file = file, self;
}
SLOT(stderrprinter, tp_repr)(PyPrinter* self) { return format("<stdprinter(fd=%d) object at %p>", self->file, self); }
DEF(stderrprinter, write, "($self, text, /)")(PyPrinter* self, JSString* text)
{
    PyBytes* bytes = TRY(encodeUTF8(text, "backslashreplace"));
    ssize count = TRY(retryingCall([&] { return write(self->file, bytes->data(), bytes->size()); }));
    return count >= 0 ? pyInt(count) : errno == EAGAIN ? None : osError();
}
DEF(stderrprinter, flush)(JSValue) { return None; }
ALIAS(stderrprinter, close, stderrprinter, flush)
DEF(stderrprinter, fileno)(PyPrinter* self) { return pyInt(self->file); }
DEF(stderrprinter, isatty)(PyPrinter* self) { return pyBool(isatty(self->file)); }
GETTER(stderrprinter, closed)(JSValue) { return False; }
GETTER(stderrprinter, encoding)(JSValue) { return None; }
GETTER(stderrprinter, mode)(JSValue) { return STR("w"); }

// Uncaught exceptions

static bool printWithoutTracebackModule(JSValue value, JSValue file, PySet* seen)
{
    PoolScope poolScope;
    if (!isException(value))
        return writeToFile(file, format("TypeError: print_exception(): Exception expected for value, %s found\n", value));
    auto* error = as<PyException>(value);
    TRY(checkStack(" in print_exception_recursive") && seen->add(idOf(error)));
    if (PyException* earlier = error->cause ? error->cause.get() : error->suppressContext ? nullptr : error->context.get(); noted(earlier) && !TRY(seen->contains(idOf(earlier)))) {
        TRY(printWithoutTracebackModule(earlier, file, seen));
        TRY(writeToFile(file, error->cause ? STR("\nThe above exception was the direct cause of the following exception:\n\n") : STR("\nDuring handling of the above exception, another exception occurred:\n\n")));
    }
    TRY(!error->wholeTraceback() || printTraceback(noted(error->traceback), file));
    if (hasAttr(error, ID(print_file_and_line)) == true)
        TRY(writeToFile(file, format("  File \"%S\", line 0\n", unlessNone(TRY(getAttr(error, ID(filename)))) ?: STR("<string>"))));
    TRY((clearError(), !isInstanceOf(error, ty().MemoryError)));
    JSValue module = getAttr(typeOf(error), ID(__module__));
    clearError();
    TRY(!module || !isStr(module) ? writeToFile(file, STR("<unknown>.")) : equalStrings(asStr(module), "builtins") || equalStrings(asStr(module), "__main__") || (writeObject(file, module) && writeToFile(file, STR("."))));
    TRY(writeObject(file, typeOf(error)->qualnameObject()));
    JSString* message = str(error);
    clearError();
    return writeToFile(file, format(message && !message->length() ? "\n" : ": %U\n", message ? message : STR("<exception str() failed>")));
}

void dumpObject(JSValue object)
{
    PoolScope poolScope;
    if (!object || (object.isCell() && isDead(object.asCell())))
        return void(fprintf(stderr, "<object at %p is freed>\n", std::bit_cast<void*>(object)));
    ErrorSaver saver;
    fprintf(stderr, "object address  : %p\nobject refcount : %zd\nobject type     : %p\nobject type name: %s\nobject repr     : ", std::bit_cast<void*>(object), referenceCount(object), typeOf(object), typeOf(object)->name());
    writeToStandardError(repr(object)), clearError(), fputc('\n', stderr);
}

void displayException(JSValue error, JSValue file)
{
    PoolScope poolScope;
    if (!file && !(file = unlessNone(rt().sys->get(ID(stderr)))))
        return rt().sys->get(ID(stderr)) ? void() : (dumpObject(error), writeToStandardError(STR("lost sys.stderr\n")));
    if (rt().importlib && SUCCEEDS(call(importAttr(ID(traceback), ID(_print_exception_bltin)), error)))
        return;
    clearError();
    if (!printWithoutTracebackModule(error, file, newSet())) {
        clearError();
        dumpObject(error);
        writeToStandardError(STR("lost sys.stderr\n"));
    }
    flushIgnoringErrors(file);
}

std::optional<int> takeSystemExit()
{
    PoolScope poolScope;
    rt().wasInterrupted |= errorMatches(ty().KeyboardInterrupt);
    TRY(!rt().config.inspect && errorMatches(ty().SystemExit));
    JSValue error = takeError();
    JSValue code = getAttr(error, ID(code));
    clearError();
    if (code && (isInt(code) || isNone(code)))
        return isNone(code) ? 0 : static_cast<int>(int64IfFits(code).value_or(-1));
    JSValue file = unlessNone(rt().sys->get(ID(stderr)));
    file ? void(writeObject(file, code ?: error)) : writeToStandardError(str(code ?: error));
    clearError();
    writeToStderr(STR("\n"));
    return 1;
}

void printError(bool setsVariables)
{
    if (auto code = takeSystemExit())
        return exitProcess(*code);
    if (mustEnd())
        return clearError();
    PoolScope scope;
    PyException* error = TRY_VOID(takeError());
    JSValue traceback = noted(orNone(error->wholeTraceback()));
    for (auto [name, value] : { std::pair<JSString*, JSValue> { ID(last_exc), error }, { ID(last_type), typeOf(error) }, { ID(last_value), error }, { ID(last_traceback), traceback } })
        setsVariables && rt().sys->set(name, value);
    JSValue hook = rt().sys->get(ID(excepthook));
    if (!AUDIT("sys.excepthook", orNone(hook), typeOf(error), error, traceback)) {
        TRY_VOID(!swallow(ty().RuntimeError));
        reportUnraisable("Exception ignored in audit hook");
    }
    if (!hook)
        writeToStderr(STR("sys.excepthook is missing\n"));
    else {
        TRY_VOID(!call(hook, typeOf(error), error, traceback));
        if (auto code = takeSystemExit())
            return exitProcess(*code);
        writeToStderr(STR("Error in sys.excepthook:\n"));
        displayException(takeError());
        writeToStderr(STR("\nOriginal exception was:\n"));
    }
    displayException(error);
}

Size sizeOf(JSValue object)
{
    ssize size = TRY(intToSize(TRY(TRY(applySpecial(object, ID(__sizeof__), { })) ?: typeError("Type %.100s doesn't define __sizeof__", object))));
    if (size < 0)
        return valueError("__sizeof__() should return >= 0");
    object = selfForNativeCode(object);
    bool hasHeader = !isExactly(object, ty().type) || asType(object)->has(HeapType);
    return static_cast<size_t>(size) + 16 * hasHeader * (typeOf(object)->has(HaveGC) + typeOf(object)->has(ManagedDict | ManagedWeakRef));
}

PY_STRUCT(flags, "sys.flags", debug, inspect, interactive, optimize, dont_write_bytecode, no_user_site, no_site, ignore_environment, verbose, bytes_warning, quiet, hash_randomization, isolated, dev_mode, utf8_mode, warn_default_encoding, safe_path, int_max_str_digits, gil, thread_inherit_context, context_aware_warnings, lazy_imports)
PY_STRUCT(float_info, "sys.float_info", max, max_exp, max_10_exp, min, min_exp, min_10_exp, dig, mant_dig, epsilon, radix, rounds)
PY_STRUCT(int_info, "sys.int_info", bits_per_digit, sizeof_digit, default_max_str_digits, str_digits_check_threshold)
PY_STRUCT(hash_info, "sys.hash_info", width, modulus, inf, nan, imag, algorithm, hash_bits, seed_bits, cutoff)
PY_STRUCT(thread_info, "sys.thread_info", name, lock, version)
PY_STRUCT(version_info, "sys.version_info", major, minor, micro, releaselevel, serial)
PY_STRUCT(asyncgen_hooks, "asyncgen_hooks", firstiter, finalizer)

PyTuple* makeFlags()
{
    auto& c = rt().config;
    return newStructSequence(TYPE(flags), { pyInt(!!c.debug), pyInt(!!c.inspect), pyInt(!!c.interactive), pyInt(c.optimize), pyInt(!c.writesBytecode), pyInt(!c.usesUserSite), pyInt(!c.importsSite), pyInt(!c.usesEnvironment),
        pyInt(c.verbose), pyInt(c.bytesWarning), pyInt(!!c.quiet), pyInt(!!c.hashSeed), pyInt(c.isolated), pyBool(!!c.devMode), pyInt(c.utf8Mode), pyInt(c.warnDefaultEncoding), pyBool(!!c.safePath),
        pyInt(c.intMaxStrDigits), pyInt(1), pyInt(c.threadInheritContext), pyInt(c.contextAwareWarnings), pyInt(c.lazyImportsOption) });
}

bool setFlag(int index, JSValue value)
{
    PyTuple* flags = makeFlags();
    if (JSValue old = TRY(sysAttr(ID(flags))); isExactly(old, TYPE(flags))) {
        for (int i = 0; i < 22; ++i)
            flags->set(i, asTuple(old)->at(i));
    }
    return flags->set(index, value), rt().sys->set(ID(flags), flags);
}

JSObject* namespaceOf(std::initializer_list<std::pair<const char*, JSValue>> items)
{
    PyDict* dict = newDict();
    for (auto [name, value] : items)
        dict->set(intern(name), value);
    return newNamespace(dict);
}


static JSValue threadLibraryVersion()
{
#ifdef _CS_GNU_LIBPTHREAD_VERSION
    if (char version[255]; confstr(_CS_GNU_LIBPTHREAD_VERSION, version, sizeof(version)) > 1)
        return newStr(version);
#endif
    return None;
}

PY_MODULE(jit, "sys._jit")(PyModule*) { return true; }
DEF(jit, is_available)() { return pyBool(Options::useJIT()); }
DEF(jit, is_enabled)() { return pyBool(rt().config.usesJIT); }
DEF(jit, is_active)()
{
    auto* callee = static_cast<CallFrame*>(__builtin_frame_address(0));
    for (void* caller = TRY_OR(return False, frameInfoAt()).callFrame; callee->callerFrameOrEntryFrame() < caller;)
        callee = static_cast<CallFrame*>(callee->callerFrameOrEntryFrame());
    return pyBool(isJITPC(returnPCOf(callee)));
}
extern const ModuleSpec jit_moduleSpec, monitoring_moduleSpec;

PY_MODULE(sys, "sys")(PyModule* module)
{
    constexpr int hexVersion = 0x030f02f0;
    auto& config = rt().config;
    rt().sys = module->dict;
    JSValue errors = newStandardPrinter(2);
    JSValue version = newStructSequence(TYPE(version_info), { pyInt(3), pyInt(15), pyInt(2), STR("final"), pyInt(0) });

    for (auto [name, value] : { std::pair<const char*, JSValue> { "modules", rt().modules }, { "lazy_modules", lazyModules() }, { "stderr", errors }, { "__stderr__", errors },
        { "__displayhook__", sysAttr(ID(displayhook)) }, { "__excepthook__", sysAttr(ID(excepthook)) }, { "__breakpointhook__", sysAttr(ID(breakpointhook)) }, { "__unraisablehook__", sysAttr(ID(unraisablehook)) },
        { "version", newStr(versionString()) }, { "hexversion", pyInt(hexVersion) }, { "_git", tupleOf(STR("CPython"), emptyStr(), emptyStr()) }, { "_framework", emptyStr() }, { "api_version", pyInt(1013) },
        { "copyright", newStr("Copyright (c) 2001 Python Software Foundation.\nAll Rights Reserved.\n\nCopyright (c) 2000 BeOpen.com.\nAll Rights Reserved.\n\n"
            "Copyright (c) 1995-2001 Corporation for National Research Initiatives.\nAll Rights Reserved.\n\nCopyright (c) 1991-1995 Stichting Mathematisch Centrum, Amsterdam.\nAll Rights Reserved.") },
        { "platform", STR(PY_PLATFORM) }, { "maxsize", pyInt(ssizeMax) },
        { "float_info", newStructSequence(TYPE(float_info), { pyFloat(DBL_MAX), pyInt(DBL_MAX_EXP), pyInt(DBL_MAX_10_EXP), pyFloat(DBL_MIN), pyInt(DBL_MIN_EXP), pyInt(DBL_MIN_10_EXP), pyInt(DBL_DIG), pyInt(DBL_MANT_DIG),
            pyFloat(DBL_EPSILON), pyInt(2), pyInt(1) }) },
        { "int_info", newStructSequence(TYPE(int_info), { pyInt(30), pyInt(4), pyInt(4300), pyInt(640) }) },
        { "hash_info", newStructSequence(TYPE(hash_info), { pyInt(64), pyInt((1LL << 61) - 1), pyInt(314159), pyInt(0), pyInt(1000003), STR("siphash13"), pyInt(64), pyInt(128), pyInt(0) }) },
        { "maxunicode", pyInt(0x10ffff) }, { "builtin_module_names", builtinModuleNames() }, { "stdlib_module_names", newFrozenSet(split(newStr(
            "__future__ _abc _aix_support _android_support _apple_support _ast _ast_unparse _asyncio _bisect _blake2 _bz2 _codecs _codecs_cn _codecs_hk _codecs_iso2022 _codecs_jp _codecs_kr "
            "_codecs_tw _collections _collections_abc _colorize _compat_pickle _contextvars _csv _ctypes _curses _curses_panel _datetime _dbm _decimal _elementtree _frozen_importlib "
            "_frozen_importlib_external _functools _gdbm _hashlib _heapq _hmac _imp _interpchannels _interpqueues _interpreters _io _ios_support _json _locale _lsprof _lzma _markupbase _math_integer "
            "_md5 _multibytecodec _multiprocessing _opcode _opcode_metadata _operator _osx_support _overlapped _pickle _posixshmem _posixsubprocess _py_abc _py_warnings _pydatetime _pydecimal _pyio "
            "_pylong _pyrepl _queue _random _remote_debugging _scproxy _sha1 _sha2 _sha3 _signal _sitebuiltins _socket _sqlite3 _sre _ssl _stat _statistics _string _strptime _struct _suggestions "
            "_symtable _sysconfig _thread _threading_local _tkinter _tokenize _tracemalloc _types _typing _uuid _warnings _weakref _weakrefset _winapi _wmi _zoneinfo _zstd abc annotationlib "
            "antigravity argparse array ast asyncio atexit base64 bdb binascii bisect builtins bz2 cProfile calendar cmath cmd code codecs codeop collections colorsys compileall compression "
            "concurrent configparser contextlib contextvars copy copyreg csv ctypes curses dataclasses datetime dbm decimal difflib dis doctest email encodings ensurepip enum errno faulthandler "
            "fcntl filecmp fileinput fnmatch fractions ftplib functools gc genericpath getopt getpass gettext glob graphlib grp gzip hashlib heapq hmac html http idlelib imaplib importlib inspect io "
            "ipaddress itertools json keyword linecache locale logging lzma mailbox marshal math mimetypes mmap modulefinder msvcrt multiprocessing netrc nt ntpath nturl2path numbers opcode operator "
            "optparse os pathlib pdb pickle pickletools pkgutil platform plistlib poplib posix posixpath pprint profile profiling pstats pty pwd py_compile pyclbr pydoc pydoc_data pyexpat queue "
            "quopri random re readline reprlib resource rlcompleter runpy sched secrets select selectors shelve shlex shutil signal site smtplib socket socketserver sqlite3 ssl stat statistics "
            "string stringprep struct subprocess symtable sys sysconfig syslog tabnanny tarfile tempfile termios textwrap this threading time timeit tkinter token tokenize tomllib trace traceback "
            "tracemalloc tty turtle turtledemo types typing unicodedata unittest urllib uuid venv warnings wave weakref webbrowser winreg winsound wsgiref xml xmlrpc zipapp zipfile zipimport zlib "
            "zoneinfo "), nullptr)) },
        { "byteorder", STR("little") }, { "abiflags", emptyStr() }, { "version_info", version },
        { "implementation", namespaceOf({ { "name", newStr(config.implementationName) }, { "cache_tag", format("%s-315", config.implementationName) }, { "version", version }, { "hexversion", pyInt(hexVersion) },
            { "_multiarch", STR(PY_MULTIARCH) }, { "supports_isolated_interpreters", True } }) },
        { "float_repr_style", STR("short") }, { "thread_info", newStructSequence(TYPE(thread_info), { STR("pthread"), STR("pymutex"), threadLibraryVersion() }) },
        { "abi_info", namespaceOf({ { "pointer_bits", pyInt(64) }, { "free_threaded", False }, { "debug", False }, { "byteorder", STR("little") } }) },
        { "meta_path", newList() }, { "path_importer_cache", newDict() }, { "path_hooks", newList() }, { "monitoring", createModule(monitoring_moduleSpec) }, { "_jit", createModule(jit_moduleSpec) } })
        TRY(module->add(name, value));
    publishConfig();
    rt().initialSys = newDict();
    for (auto [name, value] : *module->dict)
        (isBuiltin(value) || isTuple(value) || isExactly(value, ty().frozenset) || !typeOf(value)->has(HaveGC)) && rt().initialSys->set(name, value);
    return true;
}

DEF(sys, addaudithook)(JSValue hook)
{
    if (!AUDIT("sys.addaudithook"))
        return noneIf(swallow(ty().Exception));
    return noneIf((rt().auditHooks = rt().auditHooks ?: newList())->append(hook));
}
DEF(sys, audit)(const CString& event, Values args) { return noneIf(!isAudited() || auditSlow(event, args)); }
DEF(sys, breakpointhook)(const Args& args)
{
    std::string_view name = rt().config.environment("PYTHONBREAKPOINT") ?: "pdb.set_trace";
    if (name == "0")
        return None;
    size_t dot = name.rfind('.');
    JSValue module = !dot ? JSValue() : importModule(dot == std::string::npos ? ID(builtins) : newStr(name.substr(0, dot)));
    if (JSValue hook = getAttr(module, newStr(name.substr(dot + 1))))
        return apply(hook, args);
    return noneIf((!dot || swallow(module ? ty().AttributeError : ty().ImportError)) && warn(ty().RuntimeWarning, format("Ignoring unimportable $PYTHONBREAKPOINT: \"%s\"", name), 0));
}
DEF(sys, displayhook)(JSValue value)
{
    JSValue builtins = TRY(TRY(loadedModule(ID(builtins))) ?: runtimeError("lost builtins module"));
    if (isNone(value))
        return None;
    TRY(setAttr(builtins, ID(_), None));
    JSValue file = TRY(unlessNone(TRY(sysAttr(ID(stdout)))) ?: runtimeError("lost sys.stdout"));
    if (!writeObject(file, value, reprObject)) {
        TRY(swallow(ty().UnicodeEncodeError));
        JSValue encodingName = TRY(getAttr(file, ID(encoding)));
        CString encoding = TRY(isStr(encodingName) ? utf8(encodingName) : typeError("bad argument type for built-in operation"));
        PyBytes* encoded = TRY(encode(TRY(repr(value)), encoding, "backslashreplace"));
        JSValue buffer = TRY(getOptionalAttr(file, ID(buffer)));
        TRY(buffer ? !!callMethod(buffer, ID(write), encoded) : writeToFile(file, decode(encoded->span(), encoding, "strict")));
    }
    return noneIf(writeToFile(file, STR("\n")) && setAttr(builtins, ID(_), value));
}
DEF(sys, excepthook)(JSValue, JSValue value, JSValue traceback)
{
    if (isException(value) && isExactly(traceback, ty().traceback) && !as<PyException>(value)->traceback)
        as<PyException>(value)->traceback = as<PyTraceback>(traceback);
    displayException(value);
    return None;
}
JSValue handledException() { return orNone(rt().handledException); }
DEF(sys, exception)() { return handledException(); }
DEF(sys, exc_info)()
{
    auto* error = asOrNull<PyException>(handledException());
    return error ? tupleOf(typeOf(error), error, orNone(error->wholeTraceback())) : tupleOf(None, None, None);
}
DEF(sys, unraisablehook)(JSValue args) { return defaultUnraisableHook(args); }
DEF(sys, exit)(JSValue status) { return raiseObject(ty().SystemExit, status); }
DEF(sys, getdefaultencoding)() { return STR("utf-8"); }
DEF(sys, getfilesystemencoding)() { return intern(rt().config.filesystemEncoding); }
DEF(sys, getfilesystemencodeerrors)() { return intern(rt().config.filesystemErrors); }
DEF(sys, intern)(StrObject string) { return isExactStr(string) ? intern(asStr(string)) : typeError("can't intern %.400s", string.value); }
DEF(sys, _is_interned)(StrObject string) { return pyBool(isExactStr(string) && isInterned(asStr(string))); }
bool isImmortal(JSValue value)
{
    if (rt().extensions && value.isCell() && ext().immortals.contains(value.asCell()))
        return true;
    if (value.isString())
        return asStr(value)->length() <= 1 && asStr(value)->is8Bit() && value == newStr(String(implOf(asStr(value))));
    if (value = canonical(value); !value.isCell())
        return !value.isNumber() || (value.isInt32() && value.asInt32() >= -5 && value.asInt32() <= 1024);
    return value == ellipsis() || value == NotImplemented || value == emptyTuple() || (isExactBytes(value) && asBytesObject(value)->size() <= 1 && value == newBytes(asBytesObject(value)->span())) || (isProperType(value) && !asType(value)->has(HeapType));
}
DEF(sys, _is_immortal)(JSValue value) { return pyBool(isImmortal(value)); }
DEF(sys, settrace)(JSValue function) { return noneIf(setTraceFunction(unlessNone(function), false)); }
DEF(sys, _settraceallthreads)(JSValue function) { return noneIf(setTraceFunction(unlessNone(function), true)); }
DEF(sys, gettrace)() { return objectOfTracer(rt().traceFunction); }
DEF(sys, setprofile)(JSValue function) { return noneIf(setProfileFunction(unlessNone(function), false)); }
DEF(sys, _setprofileallthreads)(JSValue function) { return noneIf(setProfileFunction(unlessNone(function), true)); }
DEF(sys, getprofile)() { return objectOfTracer(rt().profileFunction); }
DEF(sys, call_tracing)(JSValue function, PyTuple* args)
{
    SetForScope tracing(rt().tracingDepth, 0);
    return apply(function, Args(args->span()));
}
DEF(sys, setswitchinterval)(double interval)
{
    if (interval <= 0)
        return valueError("switch interval must be strictly positive");
    rt().switchIntervalInMicroseconds = 1e6 * interval;
    return None;
}
DEF(sys, getswitchinterval)() { return pyFloat(1e-6 * rt().switchIntervalInMicroseconds); }
DEF(sys, setrecursionlimit)(int limit)
{
    if (limit < 1)
        return valueError("recursion limit must be greater or equal than 1");
    int depth = recursionDepth();
    if (depth >= limit)
        return raise(ty().RecursionError, "cannot set the recursion limit to %i at the recursion depth %i: the limit is too low", limit, depth);
    if (std::exchange(rt().recursionLimit, limit) > limit && (rt().threads.size() > 1 || static_cast<unsigned>(limit - depth) <= 2 * Options::maximumInliningDepth()))
        discardOptimizedCode();
    vm().recountPythonFrames();
    return None;
}
DEF(sys, getrecursionlimit)() { return pyInt(rt().recursionLimit); }
DEF(sys, set_coroutine_origin_tracking_depth)(int depth)
{
    if (depth < 0)
        return valueError("depth must be >= 0");
    if ((rt().coroutineOriginTrackingDepth = depth) && !std::exchange(rt().hasTrackedOrigins, true))
        discardOptimizedCode();
    return None;
}
DEF(sys, get_coroutine_origin_tracking_depth)() { return pyInt(rt().coroutineOriginTrackingDepth); }
DEF(sys, set_asyncgen_hooks, "($module, /, firstiter=<unrepresentable>, finalizer=<unrepresentable>)")(JSValue firstIteration, JSValue finalizer)
{
    if (unlessNone(finalizer) && !isCallable(finalizer))
        return typeError("callable finalizer expected, got %.50s", finalizer);
    if (unlessNone(firstIteration) && !isCallable(firstIteration))
        return typeError("callable firstiter expected, got %.50s", firstIteration);
    TRY((!finalizer || AUDIT("sys.set_asyncgen_hook_finalizer")) && (!firstIteration || AUDIT("sys.set_asyncgen_hook_firstiter")));
    rt().asyncGeneratorFinalizer = unlessNone(finalizer ?: rt().asyncGeneratorFinalizer);
    rt().asyncGeneratorFirstIteration = unlessNone(firstIteration ?: rt().asyncGeneratorFirstIteration);
    return None;
}
DEF(sys, get_asyncgen_hooks)() { return newStructSequence(TYPE(asyncgen_hooks), { orNone(rt().asyncGeneratorFirstIteration), orNone(rt().asyncGeneratorFinalizer) }); }
DEF(sys, setdlopenflags)(int flags)
{
    rt().config.dlopenFlags = flags;
    return None;
}
DEF(sys, getdlopenflags)() { return pyInt(rt().config.dlopenFlags); }
DEF(sys, get_int_max_str_digits)() { return pyInt(rt().config.intMaxStrDigits); }
DEF(sys, set_int_max_str_digits)(int digits)
{
    if (digits && digits < 640)
        return valueError("maxdigits must be >= %d or 0 for unlimited", 640);
    TRY(setFlag(17, pyInt(digits)));
    return rt().config.intMaxStrDigits = digits, None;
}
DEF(sys, getsizeof, "($module, /, object, default=<unrepresentable>)")(JSValue object, JSValue defaultValue)
{
    Size size = sizeOf(object);
    return size ? pyInt(static_cast<size_t>(*size)) : defaultValue && swallow(ty().TypeError) ? defaultValue : JSValue();
}
DEF(sys, getrefcount)(JSValue object) { return pyInt(isImmortal(object) ? 3LL << 30 : referenceCount(object)); }
DEF(sys, getallocatedblocks)() { return pyInt(numberOfBlocksInUse()); }
DEF(sys, getunicodeinternedsize)(bool) { return pyInt(vm().atomStringTable()->table().size()); }
DEF(sys, _getframe)(int depth)
{
    PyFrame* frame = TRY_OR(return valueError("call stack is not deep enough"), shownFrame(depth));
    return AUDIT("sys._getframe", frame) ? frame : nullptr;
}
DEF(sys, _getframemodulename)(int depth) { return AUDIT("sys._getframemodulename", pyInt(depth)) ? orNone(TRY_OR(return None, shownFunction(depth))->module) : JSValue(); }
DEF(sys, _current_frames)() { return AUDIT("sys._current_frames") ? mapThreads([] -> JSValue { return shownFrame(); }) : nullptr; }
DEF(sys, _current_exceptions)() { return AUDIT("sys._current_exceptions") ? mapThreads([] { return handledException(); }) : nullptr; }
DEF(sys, _clear_internal_caches)() { return None; }
DEF(sys, _debugmallocstats)() { return printAllocatorStatistics(true), None; }
DEF(sys, deactivate_stack_trampoline)() { return noneIf(nameMachineCode(0)); }
DEF(sys, _clear_type_cache)() { return noneIf(deprecationWarning("sys._clear_type_cache() is deprecated and scheduled for removal in a future version. Use sys._clear_internal_caches() instead.")); }
DEF(sys, is_finalizing)() { return pyBool(rt().isFinalizing); }
DEF(sys, activate_stack_trampoline)(const CString& name) { return name == "perf" || name == "perf_jit" ? noneIf(nameMachineCode(name == "perf" ?: 2)) : valueError("invalid backend: %s", name); }
DEF(sys, is_stack_trampoline_active)() { return pyBool(namesMachineCode); }
DEF(sys, is_remote_debug_enabled)() { return pyBool(supportsRemoteDebugging && rt().config.remoteDebug); }
DEF(sys, remote_exec)(int pid, JSValue script) { return noneIf(executeRemotely(pid, script)); }
DEF(sys, _dump_tracelets)(JSValue path) { return fclose(TRY(openStream(path, "wb"))), notImplementedError("No JIT available"); }
DEF(sys, _get_cpu_count_config)() { return pyInt(rt().config.cpuCount); }
DEF(sys, _baserepl)() { return runBasicREPL() ? void() : printError(), None; }
DEF(sys, _is_gil_enabled)() { return True; }
DEF(sys, set_lazy_imports_filter)(JSValue filter)
{
    if (!isNone(filter) && !isCallable(filter))
        return valueError("filter provided but is not callable");
    lazyImportsFilter() = unlessNone(filter);
    return None;
}
DEF(sys, get_lazy_imports_filter)() { return orNone(lazyImportsFilter()); }
DEF(sys, set_lazy_imports)(JSValue mode)
{
    if (!isStr(mode))
        return typeError("mode must be a string: 'normal' or 'all'");
    if (!equalStrings(asStr(mode), "normal") && !equalStrings(asStr(mode), "all"))
        return valueError("mode must be 'normal' or 'all'");
    rt().config.lazyImports = equalStrings(asStr(mode), "all");
    return None;
}
DEF(sys, get_lazy_imports)() { return rt().config.lazyImports ? ID(all) : ID(normal); }

#include "PySys.inc"

} // namespace JSC::Py
