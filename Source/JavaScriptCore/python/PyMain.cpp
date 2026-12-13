#include "config.h"

#include "HeapIterationScope.h"
#include "MarkedSpaceInlines.h"
#include "DeferTermination.h"
#include "PyCAPI.h"

#include <dlfcn.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wtf/MainThread.h>

namespace JSC::Py {

const char* versionString() { return "3.15.2 (main, Jan  1 2026, 00:00:00) [JavaScriptCore]"; }

std::string readRest(FILE* file)
{
    std::string result;
    for (size_t count = 1; count;)
        result.resize_and_overwrite(std::max<size_t>(result.size() * 2, 32 * KB), [&, used = result.size()](char* data, size_t size) { return used + (count = fread(data + used, 1, size - used, file)); });
    return result;
}
FILE* openStream(JSValue path, const char* mode)
{
    TRY(AUDIT("open", path, newStr(mode), pyInt(0)));
    PyBytes* name = TRY(fsConvert(path));
    FILE* file = nullptr;
    int copy;
    TRY(retryingCall([&] { return -!(file = !isEmbedded(name->chars()) ? fopen(name->chars(), mode) : (copy = EmbeddedFile(name->chars()).open(*mode == 'r' ? O_RDONLY : O_WRONLY)) < 0 ? nullptr : fdopen(copy, mode)); }));
    SetForScope preserveErrno(errno, errno);
    return !file ? osError(path) : setInheritable(fileno(file), false) ? file : (fclose(file), nullptr);
}
std::optional<std::string> readSourceFile(JSValue filename)
{
    FILE* file = TRY_OR(return (clearError(), std::nullopt), openStream(filename, "rb"));
    std::string result = readRest(file);
    return fclose(file), result;
}

JSValue libraryCode(std::string_view module, bool isOwn)
{
    std::string path = std::string(embeddedPrefix) + (isOwn ? "/lib/python3.15/lib-dynload/" : "/lib/python3.15/");
    std::string source = (path + std::string(module)) + ".py";
    size_t name = module.rfind('/') + 1;
    std::string cached = path.append(module.substr(0, name)).append("__pycache__/").append(module.substr(name)) + '.' + rt().config.implementationName + "-315.pyc";
    if (EmbeddedFile file(cached.c_str()); file.size > 0) {
        PyBytes* data = file.contents ? nullptr : TRY(file.read());
        return unmarshalLazily(Bytes(file.contents ?: data->data(), file.size).subspan(16), data);
    }
    return compileSource(std::string(textOf(TRY(EmbeddedFile(source.c_str()).read())->span())), fsDecode(source), 'x', 0, 0);
}

// Starting

extern "C" char** environ;
static JSGlobalObject* host; // Of a program that is written in C.

static JSValue openStandardStream(JSValue io, int file, const char* errors)
{
    if (struct stat status; fcntl(file, F_GETFD) < 0 || (!rt().config.ownsProcess && !fstat(file, &status) && S_ISDIR(status.st_mode)))
        return None;
    bool isBuffered = rt().config.buffersStreams, isRaw = !isBuffered && file;
    JSValue buffer = TRY(callMethod(io, ID(open), pyInt(file), file ? STR("wb") : STR("rb"), pyInt(isRaw - 1), None, None, None, False));
    TRY(setAttr(isRaw ? buffer : TRY(getAttr(buffer, ID(raw))), ID(name), !file ? STR("<stdin>") : file == 1 ? STR("<stdout>") : STR("<stderr>")));
    JSValue stream = TRY(callMethod(io, ID(TextIOWrapper), buffer, newStr(rt().config.stdioEncoding), newStr(errors), STR("\n"), pyBool(isBuffered && (file == 2 || isatty(file))), pyBool(!isBuffered)));
    return setAttr(stream, ID(mode), file ? STR("w") : STR("r")) ? stream : JSValue();
}
static bool normalizeEncoding(CString& name) { return name = TRY(utf8(TRY(getAttr(lookupCodec(name), ID(name))))); }
static bool prependToPath(const CString& entry) { PoolScope poolScope; return !entry || (isList(orNone(rt().sys->get(ID(path)))) ? asList(rt().sys->get(ID(path)))->insert(0, fsDecode(entry.view())) : runtimeError("unable to get sys.path")); }

const char* Runtime::initializeCore()
{
    TRY_OR(return "_PySys_Create: can't initialize sys module", !!createBuiltinModule(newStr("sys")));
    TRY_OR(return "pycore_init_builtins: can't initialize builtins module", !!createBuiltinModule(newStr("builtins")));
    return !config.installsImportlib || installImportlib() ? nullptr : "_PyImport_InitCore: failed to initialize importlib";
}
const char* Runtime::initializeRest()
{
    if (!config.installsImportlib)
        return isInitialized = true, nullptr;
    TRY_OR(return (dumpPathConfig(), "_PyImport_InitExternal: external importer setup failed"), installImporters());
    TRY_OR(return "_PyFaulthandler_Init: failed to enable faulthandler", !config.faultHandler || !isMainInterpreter() || callMethod(importModule(ID(faulthandler)), ID(enable), pyInt(2)));
    TRY_OR(return (dumpPathConfig(), "Failed to import encodings module"), SUCCEEDS(importModule(ID(encodings))));
    TRY_OR(return (dumpPathConfig(), "init_fs_encoding: failed to get the Python codec of the filesystem encoding"), normalizeEncoding(config.filesystemEncoding));
    hasFilesystemCodec = true;
    TRY_OR(return "init_stdio_encoding: failed to get the Python codec name of the stdio encoding", normalizeEncoding(config.stdioEncoding));
    if (isMainInterpreter()) {
        publishEncodings();
        TRY_OR(return "init_interp_main: can't initialize signals", !config.handlesSignals || (signal(SIGPIPE, SIG_IGN), signal(SIGXFSZ, SIG_IGN), importModule(ID(_signal))));
        TRY_OR(return "init_interp_main: can't start tracemalloc", !config.tracemalloc || startTracingAllocations(config.tracemalloc));
        TRY_OR(return "init_interp_main: can't initialize the perf trampoline", !config.perfProfiling || nameMachineCode(config.perfProfiling));
    }
    if (struct stat status; config.ownsProcess && !fstat(0, &status) && S_ISDIR(status.st_mode))
        return "init_sys_streams: <stdin> is a directory, cannot continue";
    JSValue io = importModule(ID(_io));
    for (int file = 0; auto [name, original] : { std::pair { ID(stdin), ID(__stdin__) }, { ID(stdout), ID(__stdout__) }, { ID(stderr), ID(__stderr__) } }) {
        JSValue stream = TRY_OR(return "init_sys_streams: can't initialize sys standard streams", openStandardStream(io, file, file == 2 ? "backslashreplace" : config.stdioErrors.data()));
        ++file, sys->set(original, stream), sys->set(name, stream);
    }
    auto* main = as<PyModule>(addModule(ID(__main__)));
    builtins->set(ID(open), getAttr(io, ID(open))), main->add("__builtins__", importModule(ID(builtins))), main->add("__loader__", getAttr(importlib, ID(BuiltinImporter)));
    if (!isSubinterpreter && !config.warnOptions.isEmpty() && !SUCCEEDS(importModule(ID(warnings)))) {
        fputs("'import warnings' failed; traceback:\n", stderr);
        printError();
    }
    TRY_OR(return "init_import_site: Failed to import the site module", (!config.importsSite || SUCCEEDS(importModule(ID(site)))) && addMountedPackages());
    config.lazyImports = config.lazyImportsOption == 1;
    if (config.warnsOfLocale && isMainInterpreter() && isLegacyLocale()) {
        writeToStderr(STR("Python runtime initialized with LC_CTYPE=C (a locale with default ASCII encoding), which may cause Unicode compatibility problems. Using C.UTF-8, C.utf8, or UTF-8 (if available) as alternative "
            "Unicode-compatible locales is recommended.\n"));
    }
    TRY_OR(return "init_interp_main: can't initialize sys.path[0]", prependToPath(config.sysPath0));
    if (root->isStopping)
        vm.notifyNeedTermination();
    return isInitialized = true, nullptr;
}

static Status startRuntime(JSGlobalObject* global, Config&& config)
{
    if (Status status = config.read(); !status)
        return status;
    if (!global && mainRuntime) {
        TRY_OR(return Status::error("pyinit_core_reconfigure: failed to read thread state"), attachedThread());
        config.ownsProcess = rt().config.ownsProcess, config.lazyImports = rt().config.lazyImports, config.hashSeed = config.usesHashSeed ? config.hashSeed : rt().config.hashSeed;
        rt().config = WTF::move(config), publishConfig();
        return Status::error(rt().config.initializesFully && !rt().isInitialized ? rt().initializeRest() : nullptr);
    }
    if (config.installsImportlib)
        config.computePaths();
    if (global && !WTF::isMainThread())
        config.allowsFork = config.allowsExec = false, config.checksExtensions = hasSeveralInterpreters = true;
    global ? void(new Runtime(global, WTF::move(config))) : makeInterpreter(WTF::move(config));
    DeferGCForAWhile deferGC(vm());
    if (host)
        prepareForExtensions();
    return Status::error(rt().initializeCore() ?: rt().config.initializesFully ? rt().initializeRest() : nullptr);
}
Status initializeFrom(Config&& config) { return startRuntime(host && !mainRuntime && !host->vm().pythonRuntime && WTF::isMainThread() ? host : nullptr, WTF::move(config)); }

bool collectVariables(JSGlobalObject*, std::optional<Vector<CString>>& own);
static bool collectArguments(JSGlobalObject* global, Vector<CString>& result)
{
    auto scope = DECLARE_THROW_SCOPE(global->vm());
    unsigned first = 0;
    JSValue given = embedder.arguments(global, first);
    RETURN_IF_EXCEPTION(scope, false);
    for (unsigned i = first; isJSArray(given) && i < asArray(given)->length(); ++i) {
        JSValue item = given.get(global, i);
        RETURN_IF_EXCEPTION(scope, false);
        String text = i ? item.toWTFString(global) : emptyString();
        RETURN_IF_EXCEPTION(scope, false);
        result.append(text.utf8().legacyCStringPointer());
    }
    return true;
}
bool ensureRuntime(JSGlobalObject* global)
{
    TRY_OR(return true, !global->vm().pythonRuntime);
    GoingByResults goingByResults(global->vm());
    std::optional<Vector<CString>> variables;
    Vector<CString> command { "" };
    TRY_KEEPING(collectVariables(global, variables) && collectArguments(global, command));
    TRY_OR(return true, !global->vm().pythonRuntime);
    SetForScope given(variablesToStartWith, variables ? &*variables : nullptr);
    if (auto scope = DECLARE_THROW_SCOPE(global->vm()); !hasStackToStart(global->vm()))
        return throwStackOverflowError(global, scope), false;
    DeferTerminationForAWhile deferTermination(global->vm());
    Status status = startRuntime(global, { .coercesLocale = 0, .configuresStreams = 0, .handlesSignals = 0, .parsesArgv = 0, .ownsProcess = false, .impliesProgram = true, .argv = command.subvector(command.size() > 1), .originalArgv = command });
    if (embedder.isStopping(global))
        global->vm().notifyNeedTermination();
    if (auto scope = DECLARE_THROW_SCOPE(global->vm()); status.type == Status::Error && !global->vm().pythonRuntime)
        return throwException(global, scope, createError(global, String::fromUTF8(status.message))), false;
    return status ? setInEventLoop(true), drainPool(), settle(), new Departure, true : (status.exit(), false);
}

// Reading lines

VARIABLE(int, (*PyOS_InputHook)(), nullptr) VARIABLE(char*, (*PyOS_ReadlineFunctionPointer)(FILE*, FILE*, const char*), nullptr) VARIABLE(PyThread*, _PyOS_ReadlineTState, nullptr)
bool hasInputHook() { return PyOS_InputHook || mayRunEventLoopAtPrompt(); }
std::optional<int> runInputHook(int file)
{
    TRY(PyOS_InputHook || !mayRunEventLoopAtPrompt() || runEventLoopUntilReadable(file));
    return PyOS_InputHook && isMainInterpreter() ? allowingThreads(PyOS_InputHook) : 0;
}
static std::optional<std::string> readPlainLine(FILE* input, FILE* output, const char* prompt)
{
    fflush(output), fputs(prompt ?: "", stderr), fflush(stderr);
    std::string line;
    for (char buffer[256]; !line.ends_with('\n'); line += buffer) {
        TRY(!isatty(fileno(input)) || !line.empty() || runInputHook(fileno(input)));
        if (TRY(retryingCall([&] { return clearerr(input), errno = 0, -!fgets(buffer, sizeof(buffer), input); })))
            return clearerr(input), takeInterrupt() ? raiseObject(ty().KeyboardInterrupt) : std::optional(line);
    }
    return line;
}
std::optional<std::string> readLine(FILE* input, FILE* output, const char* prompt)
{
    static Lock lock;
    TRY(_PyOS_ReadlineTState != rt().thread || runtimeError("can't re-enter readline"));
    allowingThreads([] WTF_IGNORES_THREAD_SAFETY_ANALYSIS { lock.lock(); });
    Locker locker { AdoptLock, lock };
    SetForScope reader(_PyOS_ReadlineTState, rt().thread);
    if (!(PyOS_ReadlineFunctionPointer || lineEditor) || !isatty(fileno(input)) || !isatty(fileno(output)) || !isMainInterpreter())
        return readPlainLine(input, output, prompt);
    if (!PyOS_ReadlineFunctionPointer)
        return lineEditor(input, output, prompt);
    char* line = TRY(allowingThreads([&] { return PyOS_ReadlineFunctionPointer(input, output, prompt); }) ?: checkSignals() && !hasError() ? raiseObject(ty().KeyboardInterrupt) : Failure());
    std::string result = line;
    return freeForC(line, RawDomain), result;
}
std::optional<std::string> (*lineEditor)(FILE*, FILE*, const char*);
API(PyOS_Readline)(FILE* input, FILE* output, const char* prompt) -> char* { return copyForC(TRY(readLine(input, output, prompt))); }

// Running

static PyDict* mainDict() { return as<PyModule>(TRY(addModule(ID(__main__))))->dict; }
static void flushStandardStreams()
{
    ErrorSaver saver;
    flushIgnoringErrors(rt().sys->get(ID(stderr)));
    flushIgnoringErrors(rt().sys->get(ID(stdout)));
}
static std::optional<int> reportError()
{
    PoolScope poolScope;
    auto code = takeSystemExit();
    if (!(rt().wasToldToExit = !!code))
        printError();
    return code;
}
static int exitCodeOf(bool success) { PoolScope poolScope; return success ? 0 : reportError().value_or(1); }

constexpr CompilerFlags flagsOfMain { PyCF_ALLOW_TOP_LEVEL_AWAIT | PyCF_AWAIT_RESULT };
static JSValue evaluate(JSValue code, JSValue globals, JSValue locals, CompilerFlags& flags)
{
    TRY((globals && isAnyDict(globals)) || systemError("globals must be a real dict or a real frozendict"));
    TRY(TRY(asDict(globals)->contains(ID(__builtins__))) || setItem(globals, ID(__builtins__), rt().builtins));
    flags.bits |= as<PyCode>(code)->flags & PyCF_MASK;
    JSValue result = TRY(evalCode(as<PyCode>(code), asDict(globals), locals ?: globals));
    return (as<PyCode>(code)->flags & CO_COROUTINE) && (flags.bits & PyCF_AWAIT_RESULT) ? runUntilComplete(result) : result;
}
static JSValue runCompiled(JSValue code, JSValue globals, JSValue locals, CompilerFlags& flags, JSValue source = { }, JSValue shownName = { })
{
    if (JSValue function = TRY(code) && source ? TRY(importAttr(ID(linecache), ID(_register_code))) : JSValue())
        TRY(!!(isCallable(function) ? callOnce(function, code, source, shownName) : valueError("linecache._register_code is not callable")));
    return AUDIT("exec", code) ? evaluate(code, globals, locals, flags) : JSValue();
}
static Maybe nameIn(JSValue globals) { return !globals ? globals : isAnyDict(globals) ? asDict(globals)->find(ID(__name__)) : badInternalCall(); }
char modeOfStartSymbol(int start) { return start == 345 ? 'u' : isValidIndex(start - 256, 3) || valueError("invalid start argument") ? "ixv"[start - 256] : 0; }
JSValue runString(std::string_view source, JSValue name, char mode, JSValue globals, JSValue locals, CompilerFlags& flags)
{
    JSValue text = name ? decodeUTF8(bytesOf(source)) : nullptr;
    clearError();
    return runCompiled(compileSource(source, name ?: STR("<string>"), mode, flags.bits & ~PyCF_ONLY_AST, -1, TRY(nameIn(globals))), globals, locals, flags, text, name);
}
static JSValue runFile(FILE* file, JSValue filename, char mode, JSValue globals, JSValue locals, bool closes, CompilerFlags& flags)
{
    std::string source = allowingThreads([&] { return readRest(file); });
    closes && fclose(file);
    return runCompiled(compileSource(source, filename, mode, (flags.bits & ~(PyCF_ONLY_AST | PyCF_IGNORE_COOKIE)) | PyCF_SOURCE_IS_FILE, -1, TRY(nameIn(globals))), globals, locals, flags);
}
static bool runSimpleFile(FILE* file, JSValue filename, bool closes, CompilerFlags& flags)
{
    PyDict* globals = TRY(mainDict());
    bool setsFile = !globals->get(ID(__file__)), isCompiled = view(asStr(filename)).endsWith(".pyc"_s);
    if (char magic[2]; !isCompiled && closes && !ftell(file))
        isCompiled = fread(magic, 1, 2, file) == 2 && !memcmp(magic, &pycMagicNumberToken, 2), rewind(file);
    TRY(!!globals->setDefault(ID(__file__), filename));
    JSValue result = [&] -> JSValue {
        if (isCompiled || !equalStrings(asStr(filename), "<stdin>"))
            globals->set(ID(__loader__), TRY(callMethod(getAttr(rt().importlib, ID(_bootstrap_external)), isCompiled ? ID(SourcelessFileLoader) : ID(SourceFileLoader), ID(__main__), filename)));
        if (JSValue loader = loaderOfText(ID(__main__), asStr(filename)); loader || hasError())
            return closes && fclose(file), loader && globals->set(ID(__loader__), loader) ? evaluate(TRY(callMethod(loader, ID(get_code), ID(__main__))), globals, globals, flags) : JSValue();
        if (!isCompiled)
            return runFile(file, filename, 'x', globals, globals, closes, flags);
        closes && fclose(file);
        std::string data = readRest(file = TRY_OR(return (fputs("python: Can't reopen .pyc file\n", stderr), JSValue()), openStream(filename, "rb")));
        fclose(file);
        if (data.size() < 16 || memcmp(data.data(), &pycMagicNumberToken, 4))
            return data.size() >= 4 && memcmp(data.data(), &pycMagicNumberToken, 4) ? runtimeError("Bad magic number in .pyc file") : raise(ty().EOFError, "EOF read where not expected");
        JSValue code = unmarshal(bytesOf(data).subspan(16));
        return code && isCode(code) ? evaluate(code, globals, globals, flags) : runtimeError("Bad code object in .pyc file");
    }();
    flushStandardStreams();
    if (setsFile && (!rt().usesEventLoop || rt().config.inspect || frameInfoAt()))
        globals->pop(ID(__file__));
    return !!result;
}

// False at the end of the input.
static Truth runInteractiveStatement(FILE* file, JSValue filename, CompilerFlags& flags)
{
    PoolScope poolScope;
    TRY(isStr(filename) ? mayAllocate(8 * KB) : typeError("expect str for filename, got %T", filename));
    auto textOrNull = [](JSValue value) { return (value && isStr(value) ? utf8(value) : std::nullopt).or_else([] { return clearError(), std::optional(CString()); }).value(); };
    CString encoding = textOrNull(file == stdin ? getAttr(orNone(rt().sys->get(ID(stdin))), ID(encoding)) : JSValue()), prompts[2];
    for (int i : { 0, 1 })
        prompts[i] = textOrNull(strObject(rt().sys->get(i ? ID(ps2) : ID(ps1)) ?: emptyStr()));
    JSString* source = nullptr;
    JSValue code = compileInteractively([&](bool isFirst) -> std::optional<std::string> {
        std::string line = TRY(readLine(file, stdout, prompts[!isFirst].data() ?: ""));
        return encoding ? std::string(TRY(utf8(TRY(decode(bytesOf(line), encoding, nullptr)))).view()) : line;
    }, filename, flags.bits, source);
    if (!source)
        return hasError() ? std::nullopt : Truth(false);
    if (PyDict* globals = mainDict(); SUCCEEDS(runCompiled(code, globals, globals, flags, source, filename)))
        return flushStandardStreams(), true;
    if (ErrorSaver saver; isInstanceOf(saver.error, ty().SyntaxError)) {
        JSValue line = TRY(getAttr(saver.error, ID(lineno)));
        TRY(line.isInt32() && line.asInt32() > 0 && setAttr(saver.error, ID(text), TRY(sequenceItem(callMethod(source, ID(splitlines), True), line.asInt32() - 1))));
    }
    return { };
}
static bool runInteractiveLoop(FILE* file, JSValue filename, CompilerFlags& flags)
{
    rt().sys->setDefault(ID(ps1), STR(">>> "));
    rt().sys->setDefault(ID(ps2), STR("... "));
    PoolMark mark;
    for (int failures = 0; runInteractiveStatement(file, filename, flags) != false; mark.reset(), settle()) {
        failures = errorMatches(ty().MemoryError) ? failures + 1 : 0;
        TRY(failures <= 16 && (rt().config.inspect || !errorMatches(ty().SystemExit)));
        printError();
    }
    return true;
}
static bool isInteractive(FILE* file, JSValue filename) { return isatty(fileno(file)) || (rt().config.interactive && (!filename || equalStrings(asStr(filename), "<stdin>") || equalStrings(asStr(filename), "???"))); }
static bool runAnyFile(FILE* file, JSValue filename, bool closes, CompilerFlags& flags)
{
    if (!isInteractive(file, filename = filename ?: STR("???")))
        return runSimpleFile(file, filename, closes, flags);
    bool result = runInteractiveLoop(file, filename, flags);
    return closes && fclose(file), result;
}
bool runBasicREPL(CompilerFlags flags) { PoolScope poolScope; return runAnyFile(stdin, STR("<stdin>"), false, flags = flagsOfMain); }

static CompilerFlags& orDefault(CompilerFlags* flags, CompilerFlags&& otherwise = { }) { return flags ? *flags : static_cast<CompilerFlags&>(otherwise); }
static bool printingErrors(bool success) { return success || (printError(), false); }
API(PyRun_StringFlags)(const char* source, int start, Optional globals, Optional locals, CompilerFlags* flags) -> JSValue { return runString(source, { }, TRY(modeOfStartSymbol(start)), globals, locals, orDefault(flags)); }
API(PyRun_String)(const char* source, int start, Optional globals, Optional locals) { return PyRun_StringFlags_(source, start, globals, locals, nullptr); }
API(PyRun_SimpleStringFlags)(const char* source, CompilerFlags* flags) { return printingErrors(!!runString(source, { }, 'x', mainDict(), { }, orDefault(flags))); }
API(PyRun_SimpleString)(const char* source) { return PyRun_SimpleStringFlags_(source, nullptr); }
PY_EXPORT New PyRun_FileExFlags(FILE* file, const char* filename, int start, Object globals, Object locals, int closes, CompilerFlags* flags)
{
    CallFromC scope;
    return runFile(file, fsDecode(filename), TRY(modeOfStartSymbol(start)), *globals, *locals, closes, orDefault(flags));
}
PY_EXPORT New PyRun_File(FILE* file, const char* filename, int start, Object globals, Object locals) { return CallFromC(), PyRun_FileExFlags(file, filename, start, globals, locals, false, nullptr); }
PY_EXPORT New PyRun_FileEx(FILE* file, const char* filename, int start, Object globals, Object locals, int closes) { return CallFromC(), PyRun_FileExFlags(file, filename, start, globals, locals, closes, nullptr); }
PY_EXPORT New PyRun_FileFlags(FILE* file, const char* filename, int start, Object globals, Object locals, CompilerFlags* flags) { return CallFromC(), PyRun_FileExFlags(file, filename, start, globals, locals, false, flags); }
template<auto run> struct FileRunners {
    static bool withBoth(FILE* file, const char* filename, int closes, CompilerFlags* flags) { return printingErrors(run(file, filename ? fsDecode(filename) : nullptr, closes, orDefault(flags))); }
    static bool withFlags(FILE* file, const char* filename, CompilerFlags* flags) { return withBoth(file, filename, false, flags); }
    static bool closing(FILE* file, const char* filename, int closes) { return withBoth(file, filename, closes, nullptr); }
    static bool plain(FILE* file, const char* filename) { return withBoth(file, filename, false, nullptr); }
};
EXPORT(PyRun_AnyFile, FileRunners<runAnyFile>::plain) EXPORT(PyRun_AnyFileEx, FileRunners<runAnyFile>::closing) EXPORT(PyRun_AnyFileFlags, FileRunners<runAnyFile>::withFlags) EXPORT(PyRun_AnyFileExFlags, FileRunners<runAnyFile>::withBoth)
EXPORT(PyRun_SimpleFile, FileRunners<runSimpleFile>::plain) EXPORT(PyRun_SimpleFileEx, FileRunners<runSimpleFile>::closing) EXPORT(PyRun_SimpleFileExFlags, FileRunners<runSimpleFile>::withBoth)
API(PyRun_InteractiveLoopFlags)(FILE* file, const char* filename, CompilerFlags* flags) { return printingErrors(runInteractiveLoop(file, fsDecode(filename), orDefault(flags))); }
API(PyRun_InteractiveLoop)(FILE* file, const char* filename) { return PyRun_InteractiveLoopFlags_(file, filename, nullptr); }
API(PyRun_InteractiveOneObject)(FILE* file, JSValue filename, CompilerFlags* flags)
{
    constexpr int endOfFile = 11;
    Truth result = runInteractiveStatement(file, filename, orDefault(flags));
    return result ? !*result * endOfFile : (printError(), flushStandardStreams(), -1);
}
API(PyRun_InteractiveOneFlags)(FILE* file, const char* filename, CompilerFlags* flags) { return PyRun_InteractiveOneObject_(file, fsDecode(filename), flags); }
API(PyRun_InteractiveOne)(FILE* file, const char* filename) { return PyRun_InteractiveOneFlags_(file, filename, nullptr); }
API(Py_FdIsInteractive)(FILE* file, const char* filename) -> int { return isInteractive(file, filename ? fsDecode(filename) : nullptr); }
EXPORT(Py_fopen, openStream)
API(Py_fclose)(FILE* file) { return fclose(file); }

static int runScript(CompilerFlags flags = flagsOfMain)
{
    PoolScope poolScope;
    JSString* filename = fsDecode(rt().config.runFilename.view());
    if (!AUDIT("cpython.run_file", filename))
        return exitCodeOf(false);
    FILE* file = openStream(filename, "rb");
    if (!file)
        return clearError(), writeToStderr(format("%U: can't open file %R: [Errno %d] %s\n", fsDecode(rt().config.programName.view()), filename, errno, strerror(errno))), 2;
    for (int c; rt().config.skipFirstLine && (c = getc(file)) != EOF && (c != '\n' || !ungetc(c, file));) { }
    if (struct stat status; !fstat(fileno(file), &status) && S_ISDIR(status.st_mode))
        return writeToStderr(format("%U: %R is a directory, cannot continue\n", fsDecode(rt().config.programName.view()), filename)), 1;
    return exitCodeOf(checkSignals() && runAnyFile(file, filename, true, flags));
}

static std::string dedent(std::string_view source)
{
    std::optional<std::string_view> margin;
    for (auto piece : source | std::views::split('\n')) {
        std::string_view line(piece);
        if (size_t indent = line.find_first_not_of(" \t"); !trimSpaces(line).empty())
            margin = line.substr(0, std::ranges::mismatch(line.substr(0, indent), margin.value_or(line)).in1 - line.begin());
    }
    if (margin.value_or("").empty())
        return std::string(source);
    std::string result;
    for (auto piece : source | std::views::split('\n'))
        result.append(std::string_view(piece).find_first_not_of(" \t") == std::string::npos ? "" : std::string_view(piece).substr(std::min(margin->size(), piece.size()))) += '\n';
    result.pop_back();
    return result;
}

static bool runCommand(CompilerFlags flags = { flagsOfMain.bits | PyCF_IGNORE_COOKIE })
{
    PoolScope poolScope;
    JSString* command = fsDecode(rt().config.runCommand.view());
    TRY(AUDIT("cpython.run_command", command));
    return !!runString(dedent(TRY_OR(return (writeToStderr(STR("Unable to decode the command from the command line:\n")), false), utf8(command)).view()), STR("<string>"), 'x', mainDict(), { }, flags);
}

static bool runModule(JSString* name, bool setsArgv)
{
    PoolScope poolScope;
    TRY(AUDIT("cpython.run_module", name));
    return !!call(TRY_OR(return (fputs("Could not import runpy._run_module_as_main\n", stderr), false), importAttr(ID(runpy), ID(_run_module_as_main))), name, pyBool(setsArgv));
}

static void setInspect(int value) { PoolScope poolScope; setOption("inspect", pyInt(value)) ? void() : (fputs("Could not set the inspect flag\n", stderr), printError()); }
static bool runStartupFile(const char* path, CompilerFlags flags = flagsOfMain)
{
    PoolScope poolScope;
    JSString* name = fsDecode(path);
    TRY(AUDIT("cpython.run_startup", name));
    FILE* file = TRY_OR(return (writeToStderr(STR("Could not open PYTHONSTARTUP\n")), false), openStream(name, "r"));
    bool result = runSimpleFile(file, name, false, flags);
    return fclose(file), result;
}
static int runStandardInput(bool followsProgram)
{
    PoolScope poolScope;
    if (isInteractive(stdin, { })) {
        setInspect(0);
        if (const char* path = rt().config.environment("PYTHONSTARTUP"); path && !followsProgram && !runStartupFile(path)) {
            if (auto code = reportError())
                return *code;
        }
        if (JSValue hook = rt().sys->get(ID(__interactivehook__)); hook && !(AUDIT("cpython.run_interactivehook", hook) && SUCCEEDS(callOnce(hook)))) {
            writeToStderr(STR("Failed calling sys.__interactivehook__\n"));
            if (auto code = reportError())
                return *code;
        }
    }
    if (!checkSignals() || !AUDIT("cpython.run_stdin"))
        return exitCodeOf(false);
    rt().wasToldToExit = isInteractive(stdin, { });
    SetForScope isInREPL(rt().isInREPL, true);
    if (!isatty(0) || rt().config.environment("PYTHON_BASIC_REPL") || (!SUCCEEDS(importModule(ID(_pyrepl))) && swallow(ty().ModuleNotFoundError)))
        return exitCodeOf(runBasicREPL());
    JSValue module = TRY_OR(return (fputs("Could not import _pyrepl.main\n", stderr), exitCodeOf(false)), hasError() ? JSValue() : importModule(STR("_pyrepl.main")));
    static constexpr MethodDef runDef { "run", [](JSValue, const Args& args) -> JSValue {
        JSValue coroutine = TRY(call(rt().initialBuiltins->get(ID(eval)), args[0], args[1]));
        return isNone(coroutine) ? None : runUntilComplete(coroutine);
    } };
    PyDict* support = newModule(STR("_pyrepl.console"))->dict;
    JSValue values[] = { addModule(ID(__main__)), pyBool(followsProgram) };
    return exitCodeOf(support->set(ID(run), newBuiltin(runDef, None)) && SUCCEEDS(evalCode(as<PyCode>(libraryCode("_awaiting_console", true)), support, support))
        && applyMethod(module, ID(interactive_console), Args(values, 0, tupleOf(ID(mainmodule), ID(pythonstartup)))));
}

CString firstEntryOfPath(const char* script)
{
    char buffer[PATH_MAX];
    if (!strcmp(script, "-m"))
        return getcwd(buffer, sizeof(buffer));
    std::string_view path = strcmp(script, "-c") ? realpath(script, buffer) ?: script : "";
    return path.substr(0, path.contains('/') ? std::max<size_t>(path.rfind('/'), 1) : 0);
}

static int runConfiguredProgram()
{
    EntryFromOutside entry;
    setInEventLoop(false);
    auto& config = rt().config;
    bool hasRun = !!config.sysPath0, runsCode = config.runCommand || config.runModule || config.runFilename;
    JSValue importer = config.runFilename ? pathImporter(fsDecode(config.runFilename.view())) : None;
    if (!importer) {
        writeToStderr(STR("Failed checking if argv[0] is an import path entry\n"));
        if (auto code = reportError())
            return *code;
    }
    if (!checkSignals())
        return exitCodeOf(false);
    if (!config.isolated && (config.inspect || !runsCode) && isatty(0)) {
        for (JSString* name : { ID(readline), ID(rlcompleter) }) {
            importModule(name);
            clearError();
        }
    }
    config.sysPath0 = unlessNone(importer) ? config.runFilename : config.safePath ? nullptr : firstEntryOfPath(config.argv[0]);
    if (!hasRun && !prependToPath(config.sysPath0))
        return exitCodeOf(false);
    if (!config.quiet && (config.verbose || (!runsCode && isInteractive(stdin, { }))))
        fprintf(stderr, "Python %s on %s\n%s", versionString(), PY_PLATFORM, config.importsSite ? "Type \"help\", \"copyright\", \"credits\" or \"license\" for more information.\n" : "");
    SetForScope runsMain(rt().threadRunningMain, rt().thread);
    if (!checkSignals())
        return exitCodeOf(false);
    int code = config.runCommand ? exitCodeOf(runCommand()) : config.runModule ? exitCodeOf(runModule(fsDecode(config.runModule.view()), true)) : unlessNone(importer) ? exitCodeOf(runModule(ID(__main__), false))
        : config.runFilename ? runScript() : runStandardInput(false);
    if (!checkSignals())
        return exitCodeOf(false);
    if (!config.inspect && config.environment("PYTHONINSPECT"))
        setInspect(1);
    return config.inspect && isInteractive(stdin, { }) && runsCode ? runStandardInput(true) : code;
}

static void waitForThreads();
void startMain(JSGlobalObject* global, std::span<const char* const> args, bool followsJS)
{
    GoingByResults goingByResults(global->vm());
    Config config { .impliesProgram = !*args[0], .argv = WTF::map(args, [](auto* arg) { return CString(arg); }) };
    bool hasStarted = global->vm().pythonRuntime;
    if (Status status = hasStarted ? config.read() : startRuntime(global, WTF::move(config)); !status)
        status.type == Status::Exit ? _exit(status.exitCode) : status.exit();
    if (!hasStarted)
        drainPool(), settle(), new Departure;
    EntryFromOutside entry;
    if (hasStarted) {
        for (auto member : { &Config::runCommand, &Config::runModule, &Config::runFilename })
            rt().config.*member = config.*member;
        rt().sys->set(ID(argv), newList(WTF::map(rt().config.argv = config.argv, [](auto& arg) -> JSValue { return fsDecode(arg.view()); })));
    }
    if (followsJS && !seeJavaScript())
        printError();
    setInEventLoop(followsJS);
}
int runMain(VM& vm, bool mayRunAgain)
{
    GoingByResults goingByResults(vm);
    if (EntryFromOutside entry; !prepareForBundles())
        printError();
    int code = runConfiguredProgram();
    return (code || rt().wasToldToExit) && !mayRunAgain ? waitForThreads(), code & 255 : (EntryFromOutside(), setInEventLoop(true), -1);
}

// Exiting

JSString* formatIfException(bool hasColors, JSValue error)
{
    if (error && error.inherits<Exception>())
        error = as<Exception>(error)->value();
    TRY(error && hasJSType(error, ErrorInstanceType) && !isForeign(error));
    EntryFromOutside entry;
    ErrorSaver saver;
    JSValue values[] = { error, pyBool(hasColors) };
    return asStr(TRY(join(emptyStr(), TRY(apply(TRY(importAttr(ID(traceback), ID(format_exception))), { values, 1, tupleOf(ID(colorize)) })))));
}

static bool finalizeForC();
void exitProcess(int code)
{
    if (rt().isSubinterpreter)
        rt().root->isInWorker ? exit(code) : void(ensureAttachedTo(mainRuntime));
    host ? exit(finalizeForC() ? code : 120) : (drainPool(), settle(), waitForThreads(), embedder.exit(global(), code));
    checkTermination();
}

static bool flushAtExit()
{
    PoolScope poolScope;
    bool success = true;
    for (JSString* name : tidily(std::array { ID(stdout), ID(stderr) })) {
        JSValue file = TRY_OR(continue, unlessNone(rt().sys->get(name)));
        bool isClosed = TIDY(isTrue(getAttr(file, ID(closed)))) == true;
        clearError();
        if (isClosed || callMethod(file, ID(flush)))
            continue;
        success = false;
        name == ID(stdout) ? reportUnraisable("Exception ignored while flushing sys.stdout") : clearError();
    }
    return success;
}

static void tell(const char* text, JSValue name, int level = 1) { rt().config.verbose >= level && isStr(name) ? writeToStderr(format(text, name)) : void(); }
static void replace(PyDict* dict, JSValue name, JSValue value) { dict->set(name, value), drainPool(), settle(); }
static void wipe(PyDict* dict)
{
    PoolScope poolScope;
    for (bool isFirstPass : { true, false }) {
        for (auto [name, value] : *dict) {
            if (StringView text = isStr(name) ? view(asStr(name)) : "__builtins__"_s; !isNone(value) && (isFirstPass ? text.startsWith('_') && !text.startsWith("__"_s) : text != "__builtins__"_s))
                tell(isFirstPass ? "#   clear[1] %U\n" : "#   clear[2] %U\n", name, 2), replace(dict, name, None);
        }
    }
}

static bool goesOnAfter(ssize (*collect)()) { return rt().ownsVM || host ? collect(), true : deathsCanBeObservedAfter(collect); }
static bool finalizeModules()
{
    TRY((rt().ownsVM || host || deathsCanBeObserved()) && goesOnAfter(collectGarbageIfEnabled));
    tell("# clear builtins.%U\n", ID(_)), replace(rt().builtins, ID(_), None);
    for (const char* name : { "path_importer_cache", "path_hooks", "path", "argv", "ps1", "ps2", "last_exc", "last_type", "last_value", "last_traceback", "__interactivehook__", "meta_path" })
        tell("# clear sys.%U\n", intern(name)), replace(rt().sys, intern(name), None);
    for (auto [name, original] : { std::pair { ID(stdin), ID(__stdin__) }, { ID(stdout), ID(__stdout__) }, { ID(stderr), ID(__stderr__) } })
        tell("# restore sys.%U\n", name), replace(rt().sys, name, orNone(rt().sys->get(original)));
    PyList* removed = asList(LAZY(newList()));
    for (auto [name, module] : *asDict(rt().modules)) {
        if (isModule(module))
            tell("# cleanup[2] removing %U\n", name), removed->append(tupleOf(name, newWeakRef(module))), replace(asDict(rt().modules), name, None);
    }
    asDict(rt().modules)->clear();
    PyDict* old = rt().builtins->copy();
    rt().builtins->clear(), rt().builtins->merge(rt().initialBuiltins), old->clear();
    TRY(goesOnAfter(collectGarbageQuietly));
    if (rt().reliesOnMarker)
        finalizeWhatJavaScriptHasSeen();
    reportUncollectable();
    for (JSValue pair : tidily(removed->span() | std::views::reverse)) {
        auto* module = TRY_OR(continue, asOrNull<PyModule>(weakRefTarget(asTuple(pair)->at(1))));
        if (asTuple(pair)->set(1, module); module->dict != rt().sys && module->dict != rt().builtins)
            tell("# cleanup[3] wiping %U\n", asTuple(pair)->at(0)), wipe(module->dict);
        asTuple(pair)->set(1, None), settle();
    }
    if (rt().reliesOnMarker)
        finalizeWhatJavaScriptHasSeen();
    tell("# cleanup[3] wiping %U\n", ID(sys)), wipe(rt().sys);
    tell("# cleanup[3] wiping %U\n", ID(builtins)), wipe(rt().builtins);
    emptySlots(EndOfModules), collectGarbageQuietly(), emptySlots(EndOfImports);
    stopHandlingFaults();
    return releaseRoots(), true;
}

static void shutDownThreading()
{
    PoolScope scope;
    if (JSValue threading = loadedModule(ID(threading)).value_or(JSValue()); hasError() || (threading && !SUCCEEDS(callMethod(threading, ID(_shutdown)))))
        abandonThreads(), reportUnraisable("Exception ignored on threading shutdown");
}
static void waitForThreads()
{
    TRY_VOID((rt().hasWaitedForThreads = true) && hasThreadsToWaitFor());
    EntryFromOutside entry;
    SetForScope isWaiting(rt().isWaitingToExit, true);
    shutDownThreading();
}
bool waitForThreads(VM& vm)
{
    bool hasThreads = TRY_KEEPING(vm.pythonRuntime) && hasThreadsToWaitFor();
    return setInEventLoop(false), waitForThreads(), setInEventLoop(hasThreads), hasThreads;
}

bool finalizeInterpreter()
{
    EntryFromOutside entry;
    rt().runningLoop.clear(), rt().runningTask.clear(), forgetCallers();
    rt().finalizingThread = rt().thread, rt().identOfFinalizingThread = currentThreadIdent();
    if (rt().isInWorker && rt().isStopping)
        endOtherThreads(), vm().notifyNeedTermination();
    do {
        PoolScope scope;
        rt().hasWaitedForThreads || rt().ownsVM || host ? shutDownThreading() : abandonThreads();
        finishPendingCalls(), runExitCallbacks(), settle();
    } while ((!rt().isSubinterpreter && endSubinterpreters()) || hasThreadsToWaitFor() || hasExitCallbacks() || rt().pendingCalls[0].size() || !refuseInterpreterGuards());
    if (rt().isInWorker)
        endOtherThreads();
    rt().isFinalizing = true;
    if (!rt().ownsVM && !host)
        giveUpReserve();
    bool success = rt().isSubinterpreter || flushAtExit();
    restoreSignalHandlers();
    success &= !finalizeModules() || rt().isSubinterpreter || flushAtExit();
    if ((host || !isMainInterpreter()) && isTracingAllocations())
        stopTracingAllocations();
    if (hasSeveralInterpreters)
        stopHandlingFaults(), forgetWhatWasSent();
    for (auto [function, data] : std::exchange(rt().nativeExitCallbacks, { }) | std::views::reverse)
        function(data);
    return success;
}

static bool finalizeRuntime()
{
    bool success = finalizeInterpreter();
    if (isMainInterpreter())
        clearNativeAuditHooks();
    if (rt().config.mallocStats)
        printAllocatorStatistics(false);
    if (bool isMain = isMainInterpreter(); host ? forgetExtensions(), deleteInterpreter(), forgetEarlyConfig(false) : void(), isMain)
        runExitFunctions();
    return success;
}
static int exitByInterrupt() { return signal(SIGINT, SIG_DFL), kill(getpid(), SIGINT), 128 + SIGINT; }
int finalize(VM& vm, int code, bool isStoppedByForce)
{
    if (!vm.pythonRuntime || vm.pythonRuntime->finalizingThread)
        return code;
    GoingByResults goingByResults;
    rt().isStoppedByForce = isStoppedByForce;
    bool success = finalizeRuntime() || isStoppedByForce;
    rt().isStoppedByForce = true;
    return rt().wasInterrupted ? exitByInterrupt() : success ? code : 120;
}
void retire(VM& vm)
{
    finalize(vm, 0, false), interruptThreads();
    if (std::exchange(rt().keepsEventLoopAlive, false))
        embedder.keepEventLoopAlive(global(), false);
    HeapIterationScope scope(vm.heap);
    vm.heap.objectSpace().forEachLiveCell(scope, [](HeapCell* cell, HeapCell::Kind kind) {
        if (auto* socket = static_cast<PySocket*>(cell); isJSCellKind(kind) && socket->inherits(PySocket::info()) && socket->fd >= 0)
            shutdown(socket->fd, SHUT_RDWR), close(std::exchange(socket->fd, -1));
        return IterationStatus::Continue;
    });
}

// Embedding

static bool finalizeForC() { return !mainRuntime || !mainRuntime->isInitialized || mainRuntime->finalizingThread || (ensureAttachedTo(mainRuntime), finalizeRuntime()); }
EXPORT(Py_FinalizeEx, finalizeForC) EXPORT(Py_Finalize, finalizeForC)
API(Py_Exit)(int code) { exitProcess(code), exit(code); }
static void exitUnless(Status status) { status ? void() : status.exit(); }
API(Py_InitializeEx)(int handlesSignals)
{
    Config config = Config::of(Config::Compatible);
    if (config.handlesSignals = handlesSignals; !mainRuntime || !mainRuntime->isInitialized)
        exitUnless(initializeFrom(WTF::move(config)));
}
API(Py_Initialize)() { Py_InitializeEx_(true); }
PY_EXPORT Status _Py_InitializeMain() { return Status::error(!mainRuntime ? "pyinit_main: runtime core not initialized" : rt().isInitialized ? publishConfig(), nullptr : rt().initializeRest()); }
API(Py_RunMain)() -> int
{
    int code = runConfiguredProgram();
    bool wasInterrupted = rt().wasInterrupted, success = finalizeForC();
    forgetEarlyConfig(true), forgetAddedModules();
    return wasInterrupted ? exitByInterrupt() : success ? code : 120;
}
int runCommandLine(Vector<CString>&& args)
{
    Status status = initializeFrom({ .argv = WTF::move(args) });
    return status.type == Status::Exit ? forgetEarlyConfig(true), status.exitCode : (exitUnless(status), Py_RunMain_());
}
API(Py_FrozenMain)(int count, char** args) -> int
{
    bool inspects = *(getenv("PYTHONINSPECT") ?: "");
    exitUnless(initializeFrom({ .parsesArgv = 0, .warnsOfPaths = 0, .argv = WTF::map(std::span(args, count), [](char* arg) { return CString(arg); }) }));
    if (rt().threadRunningMain = rt().thread; rt().config.verbose)
        fprintf(stderr, "Python %s\n%s\n", versionString(), utf8(rt().initialSys->get(ID(copyright)))->data());
    JSValue module = callMethod(importModule(ID(_imp)), ID(init_frozen), ID(__main__));
    int code = !module ? printError(), 1 : isNone(module) && (fatalError("Py_FrozenMain: the __main__ module is not frozen"), true);
    if (inspects && isatty(0))
        code = !FileRunners<runAnyFile>::plain(stdin, "<stdin>");
    return rt().threadRunningMain = nullptr, finalizeForC() ? code : 120;
}
void hostProgram(JSGlobalObject* global, const char* path, int count, const char* const* args)
{
    signal(SIGPIPE, SIG_DFL), signal(SIGXFSZ, SIG_DFL);
    void* program = openLibrary((strchr(path, '/') ? path : std::string("./") + path).c_str(), RTLD_NOW | RTLD_GLOBAL);
    auto* main = static_cast<int (**)(int, const char* const*, char**)>(program ? dlsym(program, "_Py_HostedMain") : nullptr);
    GoingByResults goingByResults(global->vm());
    host = global;
    exit(main ? (*main)(count, args, environ) : (fprintf(stderr, "%s\n", dlerror()), 127));
}

#include "PyMain.inc"

} // namespace JSC::Py
