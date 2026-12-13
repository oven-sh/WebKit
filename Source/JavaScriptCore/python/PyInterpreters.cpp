#include "config.h"

#include <dlfcn.h>
#include <map>
#include "PyInterpreters.h"
#include "PyRemoteDebugging.h"

#include <list>
#include <map>

namespace JSC::Py {

PY_TYPE(InterpreterError, "concurrent.interpreters.InterpreterError", PyException, Exception)
PY_TYPE(InterpreterNotFoundError, "concurrent.interpreters.InterpreterNotFoundError", PyException, InterpreterError)
static JSValue notShareableError() { return UNTIL(EndOfImports, newExceptionType("concurrent.interpreters.NotShareableError", ty().TypeError)); }
Failure notShareable(const char* text, JSValue object)
{
    PyException* cause = takeError();
    return raise(notShareableError(), text, object), cause ? currentError()->setCause(cause) : void(), Failure();
}
static Failure interpreterError(const char* text)
{
    PyException* earlier = takeError();
    return text ? raise(TYPE(InterpreterError), text) : raiseObject(TYPE(InterpreterError)), chainError(earlier);
}

// The interpreters

static Lock registryLock;
static int64_t nextID;
static Vector<Runtime*>& registry()
{
    static NeverDestroyed<Vector<Runtime*>> all;
    return all;
}
Vector<Interpreter> allInterpreters()
{
    Locker locker { registryLock };
    return registry().map([](Runtime* runtime) { return Interpreter(runtime); });
}
void whileRegistered(Runtime* runtime, const ScopedLambda<void()>& function)
{
    Locker locker { registryLock };
    registry().contains(runtime) ? function() : void();
}
void registerInterpreter(Runtime* runtime)
{
    Locker locker { registryLock };
    bool isMain = !runtime->isSubinterpreter && !runtime->isInWorker;
    registry().insert(isMain ? 0 : registry().size(), runtime);
    mainRuntime = registry()[0];
    nextID += !nextID, runtime->id = isMain ? 0 : nextID++;
    publishInterpreters(registry());
}
void unregisterInterpreter(Runtime* runtime)
{
    Locker locker { registryLock };
    if (registry().removeFirst(runtime) && registry().size())
        mainRuntime = registry()[0];
    else if (registry().isEmpty() && (runtime->config.ownsProcess || runtime->isInWorker))
        mainRuntime = nullptr, nextID *= runtime->isInWorker;
    publishInterpreters(registry());
}
// What cannot be used in parallel belongs to the first VM that loads it.
static auto& usersOfLibraries()
{
    static NeverDestroyed<std::map<void*, std::map<int64_t, Claim>>> all;
    return all.get();
}
static void* libraryAt(const void* address, Dl_info info = { }) { return dladdr(address, &info) ? info.dli_fbase : nullptr; }
static Runtime* registered(int64_t id) { return *TRY_KEEPING(std::ranges::contains(registry(), id, &Runtime::id) ? std::ranges::find(registry(), id, &Runtime::id) : nullptr); }
bool claimLibrary(const void* address, JSValue name, Claim claim)
{
    void* library = TRY_OR(return true, rt().root->ownsVM ? nullptr : libraryAt(address));
    Locker locker { registryLock };
    auto& users = usersOfLibraries()[library];
    std::erase_if(users, [](auto& user) { return user.second != ForGood && !registered(user.first); });
    if (std::ranges::any_of(users, [&](auto& user) { return user.first != rt().root->id && (user.second == ForGood || (user.second && claim)); }))
        return locker.unlockEarly(), raise(ty().ImportError, "module %U does not support loading in several threads of JavaScript", name);
    return users[rt().root->id] = std::max(users[rt().root->id], claim), true;
}
static NEVER_INLINE Runtime* rootOfCaller()
{
    if (currentRuntime || !hasSeveralInterpreters)
        return currentRuntime ? rt().root : mainRuntime;
    void* library;
    for (auto** frame = static_cast<void**>(__builtin_frame_address(0)); (library = libraryAt(frame[1])) == libraryAt(&mainRuntime) && *frame;)
        frame = static_cast<void**>(*frame);
    Locker locker { registryLock };
    Runtime* result = nullptr;
    for (auto [id, claim] : usersOfLibraries()[library])
        result = (result && !claim ? nullptr : registered(id)) ?: result;
    return result ?: mainRuntime;
}
int64_t nextInterpreterID() { return nextID; }
Interpreter findInterpreter(int64_t id)
{
    Locker locker { registryLock };
    auto found = std::ranges::find(registry(), id, &Runtime::id);
    return found == registry().end() ? nullptr : *found;
}
std::optional<int64_t> toInterpreterID(JSValue value)
{
    int64_t id = TRY(hasIndex(value) ? toInt64(value, "long long") : typeError("interpreter ID must be an int, got %.100s", value));
    return id >= 0 ? std::optional(id) : valueError("interpreter ID must be a non-negative int, got %R", value);
}
Interpreter findInterpreter(JSValue value)
{
    int64_t id = TRY(toInterpreterID(value));
    return findInterpreter(id) ?: (raise(TYPE(InterpreterNotFoundError), "unrecognized interpreter ID %lld", id), nullptr);
}

static constexpr std::pair<const char*, bool Config::*> features[] = { { "use_main_obmalloc", &Config::usesMainAllocator }, { "allow_fork", &Config::allowsFork }, { "allow_exec", &Config::allowsExec },
    { "allow_threads", &Config::allowsThreads }, { "allow_daemon_threads", &Config::allowsDaemonThreads }, { "check_multi_interp_extensions", &Config::checksExtensions } };
static constexpr std::string_view lockNames[] = { "default", "shared", "own" };
bool InterpreterConfig::update(JSValue given, bool mayBePartial)
{
    PyDict* dict = TRY(isDict(given) ? asDict(given)->copy() : typeError("dict expected"));
    auto take = [&](const char* name, auto isValid) -> Maybe {
        JSValue value = TRY(dict->pop(intern(name)));
        return (value ? isValid(value) || typeError("invalid config type: %s", name) : mayBePartial || valueError("missing config key: %s", name)) ? Maybe(value) : std::nullopt;
    };
    for (int i = 0, mark = pool.size; i < numberOfFlags; ++i, drainPool(mark)) {
        if (JSValue value = TRY(take(features[i].first, [](JSValue value) { return value.isBoolean(); })))
            flags[i] = value.isTrue();
    }
    if (JSValue value = TRY(take("gil", isStr)); value && (lock = std::ranges::find(lockNames, TRY(utf8(value)).view()) - lockNames) > OwnLock)
        return valueError("unsupported interpreter config .gil value '%.19U'", value);
    return !dict->size() || valueError("config dict has %zd extra item%s (%R)", dict->size(), dict->size() == 1 ? "" : "s", dict);
}
bool InterpreterConfig::read(JSValue value)
{
    if (unlessNone(value) && !isStr(value))
        return update(TRY(getAttr(value, ID(__dict__)) ?: (clearError(), typeError("bad config %R", value))), false);
    CString name = unlessNone(value) ? TRY(utf8(value)) : "";
    *this = name == "legacy" ? legacyConfig : name == "empty" ? InterpreterConfig { { }, DefaultLock } : InterpreterConfig { };
    return lock != OwnLock || name == "" || name == "default" || name == "isolated" || valueError("unsupported config name '%s'", name);
}
static JSValue describe(const InterpreterConfig& config)
{
    PyDict* dict = newDict();
    for (int i = 0; i < config.numberOfFlags; ++i)
        dict->set(intern(features[i].first), pyBool(config.flags[i]));
    return dict->set(ID(gil), newStr(lockNames[config.lock])), newNamespace(dict);
}

// For a thread that is not attached, and will be to the new interpreter.
void makeInterpreter(Config&& config)
{
    // It never runs, as its timers would not take the lock of the interpreter.
    static NeverDestroyed<RefPtr<RunLoop>> runLoop = [] {
        RefPtr<RunLoop> result;
        return Thread::create("Python"_s, [&] { result = &RunLoop::currentSingleton(); })->waitForCompletion(), result;
    }();
    VM& vm = VM::createContextGroup(HeapType::Large, runLoop->get()).leakRef();
    vm.heap.disableStopIfNecessaryTimer();
    vm.apiLock().lock();
    DeferGCForAWhile deferGC(vm);
    new Runtime(JSGlobalObject::create(vm, JSGlobalObject::createStructure(vm, jsNull())), WTF::move(config), true);
}
static void makeInterpreter(const InterpreterConfig& settings, int whence)
{
    Runtime& parent = *(currentRuntime ?: mainRuntime);
    Config config = parent.config;
    for (int i = 0; i < settings.numberOfFlags; ++i)
        config.*features[i].second = settings.flags[i];
    config.ownsLock = settings.lock == settings.OwnLock;
    hasSeveralInterpreters = true;
    makeInterpreter(WTF::move(config));
    if (rt().whence = whence; parent.extensions)
        prepareForExtensions();
}

static void detachAndDelete() { forgetThread(rt().thread), deleteThread(suspendThread()); }
void deleteInterpreter()
{
    // The memory can still be in use, as by threads that will not run again.
    static NeverDestroyed<Vector<Runtime*>> ended;
    unregisterInterpreter(currentRuntime);
    Runtime* parent = rt().isSubinterpreter ? rt().root : mainRuntime;
    detachAndDelete();
    Vector<Runtime*> unused;
    {
        Locker locker { registryLock };
        rt().ownsVM ? ended->append(currentRuntime) : void();
        ended->removeAllMatching([&](Runtime* runtime) { return !runtime->useCount && (unused.append(runtime), true); });
    }
    for (Runtime* runtime : unused) {
        JSLockHolder holder((makeCurrent(runtime), runtime->vm));
        runtime->vm.derefSuppressingSaferCPPChecking();
    }
    makeCurrent(parent);
}
static void endInterpreter() { finalizeInterpreter(), deleteInterpreter(); }

static const char* startInterpreter(const InterpreterConfig& config, int whence)
{
    if (!config.flags[config.UsesMainAllocator] && !config.flags[config.ChecksExtensions])
        return "init_interp_settings: per-interpreter obmalloc does not support single-phase init extension modules";
    if (!isValidIndex(config.lock, std::size(lockNames)))
        return "init_interp_settings: invalid interpreter config 'gil' value";
    makeInterpreter(config, whence);
    rt().isReady = true;
    const char* failure = rt().initializeCore() ?: rt().initializeRest();
    return failure ? clearError(), endInterpreter() : void(), failure;
}

Interpreter createInterpreter(const InterpreterConfig& config, int whence)
{
    Interpreter result;
    const char* failure = nullptr;
    TRY(mayAllocate(sizeof(Runtime)));
    runWithoutLock([&] {
        if (whence == WHENCE_UNKNOWN ? makeInterpreter({ { }, config.SharedLock }, whence), true : !(failure = startInterpreter(config, whence)))
            result = currentRuntime, detachAndDelete();
    });
    return result ?: (runtimeError("%s", failure), interpreterError("sub-interpreter creation failed"), nullptr);
}
void destroyInterpreter(Interpreter&& interpreter)
{
    runWithoutLock([&] {
        attachThread(newThread(interpreter.get()));
        interpreter = nullptr;
        rt().isReady ? endInterpreter() : deleteInterpreter();
    });
}
bool endSubinterpreters()
{
    bool wereAny = false;
    auto isOwn = [](auto& interpreter) { return interpreter->isSubinterpreter && interpreter->root == currentRuntime; };
    for (auto& interpreter : allInterpreters() | std::views::reverse) {
        if (isOwn(interpreter) && !std::exchange(wereAny, true) && !warn(ty().RuntimeWarning, STR("remaining subinterpreters; close them with Interpreter.close()"), 0))
            clearError();
        if (isOwn(interpreter))
            destroyInterpreter(WTF::move(interpreter));
    }
    return wereAny && allInterpreters().containsIf(isOwn);
}

void inInterpreter(Runtime* target, const ScopedLambda<void()>& function)
{
    if (target == currentRuntime)
        return function();
    runWithoutLock([&] {
        attachThread(newThread(target));
        reenter(function);
        detachAndDelete();
    });
}

bool checkLegacyExtensionIsAllowed(JSValue name)
{
    return !(rt().extensionCheckOverride ? rt().extensionCheckOverride > 0 : rt().config.checksExtensions) || raise(ty().ImportError, "module %U does not support loading in subinterpreters", name);
}

PyDict* namespaceOfMain()
{
    JSValue module = TRY(getOptionalItem(rt().modules, ID(__main__)));
    if (!unlessNone(module))
        return raiseImportError(ty().ModuleNotFoundError, STR("__main__ module not found"), ID(__main__), { });
    return isExactly(module, ty().module) ? as<PyModule>(module)->dict.get() : raiseImportError(ty().ImportError, STR("invalid __main__ module"), ID(__main__), { });
}

// Pending calls

bool addPendingCall(Runtime& runtime, int (*function)(void*), void* argument, PendingCall kind)
{
    Locker locker { runtime.pendingCallsLock };
    auto& calls = runtime.pendingCalls[kind == ForMainThread];
    TRY(kind == Unlimited || calls.size() < (kind == ForMainThread ? 32 : 300));
    calls.append({ function, argument });
    runtime.hasPendingCalls = true;
    runtime.requestPendingWork();
    return kind != ForMainThread || (wakeMainThread(runtime), true);
}
bool runPendingCalls()
{
    TRY_OR(return true, !rt().isMakingPendingCalls);
    SetForScope isMaking(rt().isMakingPendingCalls, true);
    Locker locker { rt().pendingCallsLock };
    for (auto& calls : std::span(rt().pendingCalls, 1 + isMainThread())) {
        for (int i = 0; i < 100 && !calls.isEmpty(); ++i) {
            auto [function, argument] = calls.takeFirst();
            DropLockForScope unlocker { locker };
            int result;
            reenter([&] { result = function(argument); });
            TRY(!result || (rt().requestPendingWork(), false));
        }
    }
    if (rt().hasPendingCalls = rt().pendingCalls[0].size() + rt().pendingCalls[1].size(); rt().pendingCalls[0].size() + rt().pendingCalls[isMainThread()].size())
        rt().requestPendingWork();
    return true;
}
void finishPendingCalls()
{
    for (PoolMark mark; !rt().isMakingPendingCalls && rt().pendingCalls[0].size() + rt().pendingCalls[isMainThread()].size(); mark.reset()) {
        if (PyException* error = runPendingCalls() ? nullptr : takeError())
            badInternalCall(), chainError(error), printError();
    }
}
API(Py_AddPendingCall)(int (*function)(void*), void* argument) { return addPendingCall(*rootOfCaller(), function, argument, ForMainThread); }

// Code that can run elsewhere

bool UnboundNames::count(PyCode* code, PySet* globalNames, PySet* attributeNames, PyDict* globalDict, PyDict* builtinDict)
{
    for (int unit = 0; unit < code->unitCount();) {
        auto instruction = code->instructionAt(unit);
        unit = instruction.next;
        bool isGlobal = instruction.op == Op::LOAD_GLOBAL;
        JSValue name = TRY_OR(continue, isGlobal || instruction.op == Op::LOAD_ATTR ? code->names->at(instruction.arg >> 1) : JSValue());
        if (TRY((isGlobal ? globalNames : attributeNames)->contains(name)))
            continue;
        ++(!isGlobal ? attributes : globalDict && TRY(globalDict->contains(name)) ? globals : builtinDict && TRY(builtinDict->contains(name)) ? builtins : unknown);
        duplicates += TRY((isGlobal ? globalNames : attributeNames)->add(name) ? (isGlobal ? attributeNames : globalNames)->contains(name) : std::nullopt);
    }
    return true;
}
bool verifyStateless(PyCode* code, PySet* globalNames, PyDict* globals, PyDict* builtins)
{
    UnboundNames names;
    TRY(names.count(code, globalNames ?: newSet(), newSet(), globals, builtins));
    return rt().extensions && ext().extras.contains(code) ? valueError("only basic code objects are supported") : code->freeCount ? valueError("closures not supported")
        : !(names.globals || (builtins && names.unknown)) || valueError("globals not supported");
}
static bool verifyStateless(PyFunction* function)
{
    if (!isDict(function->globals) || !isDict(function->builtins))
        return isDict(function->globals) ? typeError("unsupported builtins %R", function->builtins) : typeError("unsupported globals %R", function->globals);
    return function->defaults && function->defaults->size() ? valueError("defaults not supported") : function->keywordDefaults && function->keywordDefaults->size() ? valueError("keyword defaults not supported")
        : function->closure && function->closure->size() ? valueError("closures not supported") : verifyStateless(function->code(), nullptr, function->globals, asDict(function->builtins));
}
bool returnsOnlyNone(PyCode* code)
{
    TRY(!code->isResumable() && !(code->flags & CO_ITERABLE_COROUTINE));
    for (int unit = 0; unit < code->unitCount(); unit = code->instructionAt(unit).next) {
        if (auto previous = code->instructionAt(std::max(unit - 1, 0)); code->instructionAt(unit).op == Op::RETURN_VALUE)
            TRY(previous.op == Op::LOAD_COMMON_CONSTANT ? previous.arg == CONSTANT_NONE : previous.op == Op::LOAD_CONST && isNone(code->constants->at(previous.arg)));
    }
    return true;
}

// Queues and channels

struct Waiter : ThreadSafeRefCounted<Waiter> {
    void finish(bool success)
    {
        Locker locker { lock };
        wasReceived = success;
        wakeThread(TRY_VOID(thread.exchange(nullptr)));
    }
    Lock lock;
    std::atomic<PyThread*> thread { rt().thread };
    bool wasReceived { false };
};
struct Item {
    ~Item() { waiter ? waiter->finish(wasReceived) : void(); }
    std::optional<Shared> data;
    int unbound { 0 };
    RefPtr<Waiter> waiter { };
    int64_t origin { rt().id };
    bool wasReceived { false };
};
using ItemList = std::list<Item>;
enum { UNBOUND_REMOVE = 1, UNBOUND_ERROR, UNBOUND_REPLACE };
struct Policy {
    bool override(int newUnbound, int newFallback)
    {
        TRY(newUnbound < 0 || isValidIndex((unbound = newUnbound) - 1, UNBOUND_REPLACE) || valueError("unsupported unboundop %d", newUnbound));
        return newFallback < 0 || (fallback = newFallback) <= 1 || valueError("unsupported fallback %d", newFallback);
    }
    int unbound { UNBOUND_REPLACE }, fallback { 1 };
};
enum End { Receiving, Sending };
struct Pipe {
    void release(End end) { openCount -= !ends[end].insert_or_assign(rt().id, false).second; }
    bool associate(End end) { return openCount += !ends[end].contains(rt().id), ends[end].emplace(rt().id, true).first->second; }
    void updateOpenness() { isOpen = openCount || (ends[Receiving].empty() && ends[Sending].empty()); }
    void destroy(ItemList& dead) { dead.splice(dead.end(), items), exists = isOpen = isClosing = false; }
    Policy defaults;
    ssize maxSize { 0 }, referenceCount { 0 }, openCount { 0 };
    bool exists { true }, isOpen { true }, isClosing { false };
    ItemList items { };
    std::map<int64_t, bool> ends[2] { }; // Whether they are open, by interpreter.
};
enum Family { Channels, Queues };
struct Pipes {
    Lock lock;
    std::map<int64_t, Pipe> all[2];
    int64_t nextID[2] { 0, 1 };
};
static Pipes& pipes()
{
    static NeverDestroyed<Pipes> result;
    return result;
}
void lockInterpreters() WTF_IGNORES_THREAD_SAFETY_ANALYSIS { registryLock.lock(), pipes().lock.lock(); }
void unlockInterpreters(bool isChild) WTF_IGNORES_THREAD_SAFETY_ANALYSIS
{
    if (isChild)
        new (&registryLock) Lock, new (&pipes().lock) Lock, registry() = { mainRuntime = currentRuntime };
    else
        registryLock.unlock(), pipes().lock.unlock();
}

enum Problem { Fine, NotFound, Closed, ClosedWhileWaiting, ClosedHere, Empty, NotEmpty, Full, NeverBound };
// The function can neither allocate objects nor destroy items.
static Problem tryWith(Family family, int64_t id, const auto& function)
{
    ItemList dead;
    Locker locker { pipes().lock };
    auto found = pipes().all[family].find(id);
    return found == pipes().all[family].end() ? NotFound : function(found->second, dead);
}
static Problem remove(Family family, int64_t id, ItemList& dead) { return pipes().all[family][id].destroy(dead), pipes().all[family].erase(id), Fine; }
static Problem bind(Family family, int64_t id) { return tryWith(family, id, [](Pipe& pipe, ItemList&) { return ++pipe.referenceCount, Fine; }); }
static Problem unbind(Family family, int64_t id) { return tryWith(family, id, [&](Pipe& pipe, ItemList& dead) { return !pipe.referenceCount ? NeverBound : --pipe.referenceCount ? Fine : remove(family, id, dead); }); }
static std::shared_ptr<void> hold(Family family, int64_t id) { return bind(family, id) ? nullptr : std::shared_ptr<void>(&pipes(), [=](void*) { unbind(family, id); }); }
static int64_t create(Family family, Pipe&& pipe)
{
    Locker locker { pipes().lock };
    return pipes().all[family].emplace(pipes().nextID[family]++, WTF::move(pipe)).first->first;
}
void forgetWhatWasSent()
{
    ItemList dead;
    Locker locker { pipes().lock };
    for (Pipe& pipe : pipes().all | std::views::join | std::views::values) {
        for (auto next = pipe.items.begin(); next != pipe.items.end();) {
            if (auto item = next++; item->origin == rt().id && item->data)
                item->unbound == UNBOUND_REMOVE ? dead.splice(dead.end(), pipe.items, item) : void(dead.emplace_back(std::exchange(item->data, { })));
        }
        for (End end : { Receiving, Sending })
            pipe.ends[end].contains(rt().id) ? pipe.release(end) : void();
        pipe.exists ? pipe.updateOpenness() : void();
    }
}

// What the modules in Python register.
PY_STATIC(queueTypes, &thisFile)
PY_STATIC(endTypes, &thisFile)
static JSValue queueType(int index) { return queueTypes() || importModule(STR("concurrent.interpreters._queues")) ? asTuple(queueTypes())->at(index) : JSValue(); }
static JSValue endType(int end) { return endTypes() || SUCCEEDS(importModule(STR("concurrent.interpreters._channels"))) || (clearError(), importModule(STR("test.support.channels"))) ? asTuple(endTypes())->at(end != 1) : JSValue(); }
static PyTuple* newErrorTypes(std::string prefix, std::initializer_list<const char*> kinds)
{
    PyList* types = newList();
    for (const char* kind : kinds)
        types->append(newExceptionType((prefix + kind + "Error").c_str(), types->size() ? types->at(0) : ty().RuntimeError));
    return types->toTuple();
}
static PyTuple* errorTypes(Family family) { return asTuple(family == Queues ? STATE(newErrorTypes("concurrent.interpreters.Queue", { "", "NotFound" })) : LAZY(newErrorTypes("_interpchannels.Channel", { "", "NotFound", "Closed", "Empty", "NotEmpty" }))); }
static bool check(Family family, int64_t id, Problem problem)
{
    static constexpr std::pair<int, const char*> complaints[] = { { }, { 1, "not found" }, { 2, "is closed" }, { 2, "has closed" }, { 2, "is already closed" }, { 3, "is empty" }, { 4, "may not be closed if not empty (try force=True)" },
        { 0, "is full" }, { 0, "never bound" } };
    TRY_OR(return true, problem);
    JSValue type = TRY(problem == Full ? queueType(2) : problem == Empty && family == Queues ? queueType(1) : errorTypes(family)->at(complaints[problem].first));
    return raise(type, "%s %lld %s", family == Queues ? "queue" : "channel", id, complaints[problem].second);
}
static bool withOpen(Family family, int64_t id, const auto& function) { return check(family, id, tryWith(family, id, [&](Pipe& pipe, ItemList& dead) { return pipe.isOpen ? function(pipe, dead) : Closed; })); }
static auto read(Family family, int64_t id, const auto& function)
{
    std::optional<std::remove_cvref_t<std::invoke_result_t<decltype(function), Pipe&>>> result;
    return withOpen(family, id, [&](Pipe& pipe, ItemList&) { return result = std::invoke(function, pipe), Fine; }), result;
}
static ssize lengthOf(Pipe& pipe) { return pipe.items.size(); }
static bool isFull(Pipe& pipe) { return pipe.maxSize > 0 && lengthOf(pipe) >= pipe.maxSize; }
static JSValue defaultsOf(Family family, int64_t id)
{
    Policy policy = TRY(read(family, id, &Pipe::defaults));
    return tupleOf(pyInt(policy.unbound), pyInt(policy.fallback));
}
static JSValue listAll(Family family, const auto& objectFor)
{
    Vector<std::pair<int64_t, Policy>> found;
    for (Locker locker { pipes().lock }; auto& [id, pipe] : pipes().all[family] | std::views::reverse)
        pipe.exists ? found.append({ id, pipe.defaults }) : void();
    PyList* result = newList();
    for (auto [id, policy] : found)
        result->append(tupleOf(TRY(objectFor(id)), pyInt(policy.unbound), pyInt(policy.fallback)));
    return result;
}
static bool put(Family family, int64_t id, JSValue object, int unbound, int fallback, Waiter* waiter = nullptr)
{
    Policy policy = unbound < 0 || fallback < 0 ? TRY(read(family, id, &Pipe::defaults)) : Policy { };
    TRY(policy.override(unbound, fallback) && withOpen(family, id, [](Pipe& pipe, ItemList&) { return pipe.isClosing ? Closed : Fine; }));
    ItemList item;
    item.emplace_back(TRY(Shared::of(object, policy.fallback)), policy.unbound, waiter);
    return withOpen(family, id, [&](Pipe& pipe, ItemList&) { return pipe.isClosing ? Closed : isFull(pipe) ? Full : family == Channels && !pipe.associate(Sending) ? ClosedHere : (pipe.items.splice(pipe.items.end(), item), Fine); });
}
static JSValue get(Family family, int64_t id, JSValue fallback = { })
{
    ItemList taken;
    TRY(withOpen(family, id, [&](Pipe& pipe, ItemList& dead) {
        bool isAssociated = family == Queues || pipe.associate(Receiving);
        if (isAssociated && lengthOf(pipe))
            taken.splice(taken.end(), pipe.items, pipe.items.begin());
        if (pipe.isClosing && !lengthOf(pipe))
            pipe.destroy(dead);
        return !isAssociated ? ClosedHere : taken.empty() && !fallback ? Empty : Fine;
    }));
    if (taken.empty() || !taken.front().data)
        return taken.empty() ? tupleOf(fallback, None) : tupleOf(None, pyInt(taken.front().unbound));
    JSValue object = TRY(taken.front().data->restore());
    return taken.front().wasReceived = true, tupleOf(object, None);
}

struct QueueID : Masked<int64_t> { };
static bool convert(JSValue value, QueueID& id, Parameter)
{
    int overflow;
    id.value = TRY(hasIndex(value) ? toInt64(value, overflow) : typeError("queue ID must be an int, got %.100s", value));
    return overflow > 0 ? overflowError("max queue ID is %lld, got %R", INT64_MAX, value) : id >= 0 || valueError("queue ID must be a non-negative int, got %R", value);
}
PY_MODULE(queues, "_interpqueues")(PyModule* module)
{
    return setAttr(errorTypes(Queues)->at(0), ID(__doc__), STR("Indicates that a queue-related error happened.")) && std::ranges::all_of(*errorTypes(Queues), [&](JSValue type) { return module->add(asType(type)); });
}
DEF(queues, create)(ssize maxSize, int unbound, int fallback)
{
    Policy policy;
    return policy.override(unbound, fallback) ? pyInt(create(Queues, { policy, maxSize })) : JSValue();
}
DEF(queues, destroy)(QueueID id) { return noneIf(withOpen(Queues, id, [&](Pipe&, ItemList& dead) { return remove(Queues, id, dead); })); }
DEF(queues, list_all)() { return listAll(Queues, [](int64_t id) { return pyInt(id); }); }
DEF(queues, put)(QueueID id, JSValue object, int unbound, int fallback) { return noneIf(put(Queues, id, object, unbound, fallback)); }
DEF(queues, get)(QueueID id) { return get(Queues, id); }
DEF(queues, bind)(QueueID id) { return noneIf(check(Queues, id, bind(Queues, id))); }
DEF(queues, release)(QueueID id) { return noneIf(check(Queues, id, unbind(Queues, id))); }
DEF(queues, get_maxsize)(QueueID id) { return pyInt(read(Queues, id, &Pipe::maxSize)); }
DEF(queues, get_queue_defaults)(QueueID id) { return defaultsOf(Queues, id); }
DEF(queues, is_full)(QueueID id) { return pyBool(TRY(read(Queues, id, isFull))); }
DEF(queues, get_count)(QueueID id) { return pyInt(read(Queues, id, lengthOf)); }
DEF(queues, _register_heap_types)(PyType* type, JSValue empty, JSValue full)
{
    TRY((isExceptionClass(empty) && isExceptionClass(full)) || typeError("expected an exception type for '%serror'", isExceptionClass(empty) ? "full" : "empty"));
    return queueTypes() = tupleOf(type, empty, full), None;
}

struct PyHolder : PyObject {
    PY_CELL(PyHolder, PyObject)
    bool needsFinalizing() { return !!held; }
    void willDie() { held = nullptr; }
    std::shared_ptr<void> held;
    int64_t id;
    int end;
    bool resolves;
};
PY_TYPE(ChannelID, "_interpchannels.ChannelID", PyHolder, object)
static JSValue newChannelID(int64_t id, int end = 0, bool resolves = false, bool forces = false)
{
    auto* self = make<PyHolder>(TYPE(ChannelID));
    self->id = id, self->end = end, self->resolves = resolves;
    return (self->held = hold(Channels, id)) ? watch(self), self : forces || check(Channels, id, NotFound) ? self : nullptr;
}
SLOT(ChannelID, tp_repr)(PyHolder* self) { return format("%s(%lld%s)", typeOf(self)->shortName(), self->id, self->end > 0 ? ", send=True" : self->end ? ", recv=True" : ""); }
SLOT(ChannelID, tp_str)(PyHolder* self) { return format("%lld", self->id); }
SLOT(ChannelID, tp_hash)(PyHolder* self) { return hash(pyInt(self->id)); }
SLOT(ChannelID, nb_int)(PyHolder* self) { return pyInt(self->id); }
USE_SLOT(ChannelID, nb_index, ChannelID_nb_int)
SLOT(ChannelID, tp_richcompare)(PyHolder* self, JSValue other, CompareOp op)
{
    if ((op != EQ && op != NE) || !isNumber(other))
        return NotImplemented;
    if (isInstanceOf(other, TYPE(ChannelID)))
        return pyBool((self->id == as<PyHolder>(other)->id && self->end == as<PyHolder>(other)->end) == (op == EQ));
    return isInt(other) ? pyBool((int64IfFits(other) == self->id) == (op == EQ)) : richCompare(pyInt(self->id), other, op);
}
GETTER(ChannelID, end)(PyHolder* self) { return self->end > 0 ? ID(send) : self->end ? ID(recv) : ID(both); }
GETTER(ChannelID, send)(PyHolder* self) { return newChannelID(self->id, 1, self->resolves, true); }
GETTER(ChannelID, recv)(PyHolder* self) { return newChannelID(self->id, -1, self->resolves, true); }

struct Channel : Masked<int64_t> {
    int end { 0 };
};
static bool convert(JSValue value, Channel& id, Parameter)
{
    if (isInstanceOf(value, TYPE(ChannelID)))
        return id = { as<PyHolder>(value)->id, as<PyHolder>(value)->end }, true;
    return (id.value = TRY(hasIndex(value) ? toInt64(value, "long long") : typeError("channel ID must be an int, got %.100s", value))) >= 0 || valueError("channel ID must be a non-negative int, got %R", value);
}
PY_STRUCT(ChannelInfo, "_interpchannels.ChannelInfo", open, closing, closed, count, num_interp_send, num_interp_send_released, num_interp_recv, num_interp_recv_released, num_interp_both, num_interp_both_released,
    num_interp_both_send_released, num_interp_both_recv_released, send_associated, send_released, recv_associated, recv_released)

PY_MODULE(channels, "_interpchannels")(PyModule* module) { return std::ranges::all_of(*errorTypes(Channels), [&](JSValue type) { return module->add(asType(type)); }) && module->add(TYPE(ChannelInfo)) && module->add(TYPE(ChannelID)); }
DEF(channels, create, "(unboundop=-1, fallback=-1)")(int unbound, int fallback)
{
    Policy policy;
    return policy.override(unbound, fallback) ? newChannelID(create(Channels, { policy })) : JSValue();
}
DEF(channels, destroy, "(cid)")(Channel id) { return noneIf(check(Channels, id, tryWith(Channels, id, [&](Pipe&, ItemList& dead) { return remove(Channels, id, dead); }))); }
DEF(channels, list_all)() { return listAll(Channels, [](int64_t id) { return newChannelID(id); }); }
DEF(channels, list_interpreters, "(cid, *, send)")(Channel id, bool sends)
{
    std::map<int64_t, bool> ends;
    TRY(withOpen(Channels, id, [&](Pipe& pipe, ItemList&) { return ends = pipe.ends[sends], sends && pipe.isClosing ? Closed : Fine; }));
    PyList* result = newList();
    for (auto [interpreter, isOpen] : ends)
        isOpen && result->append(pyInt(interpreter));
    return result;
}
DEF(channels, send, "(cid, obj, unboundop=-1, fallback=-1, *, blocking=True, timeout=None)")(Channel id, JSValue object, int unbound, int fallback, bool blocks, JSValue seconds)
{
    Nanoseconds timeout = isNone(seconds) ? -1 : TRY(blocks ? timeFromSeconds(seconds) : valueError("can't specify a timeout for a non-blocking call"));
    TRY(timeout >= 0 || isNone(seconds) || valueError("timeout value must be a non-negative number"));
    RefPtr waiter = blocks ? adoptRef(new Waiter) : nullptr;
    TRY_OR(return None, TRY(put(Channels, id, object, unbound, fallback, waiter.get())) && blocks);
    for (Deadline deadline(timeout); waiter->thread && checkSignals() && (deadline.remaining() || raise(ty().TimeoutError, "timed out"));)
        parkThread(deadline.remaining());
    tryWith(Channels, id, [&](Pipe& pipe, ItemList& dead) {
        if (auto item = std::ranges::find(pipe.items, waiter, &Item::waiter); item != pipe.items.end())
            dead.splice(dead.end(), pipe.items, item);
        return pipe.isClosing && !lengthOf(pipe) ? pipe.destroy(dead), Fine : Fine;
    });
    while (waiter->thread)
        parkThread(-1);
    Locker locker { waiter->lock };
    return waiter->wasReceived ? clearError(), None : noneIf(!hasError() && check(Channels, id, ClosedWhileWaiting));
}
DEF(channels, send_buffer, "(cid, obj, unboundop=-1, fallback=-1, *, blocking=True, timeout=None)")(Channel id, JSValue object, int unbound, int fallback, bool blocks, JSValue seconds)
{
    return channels_send(id, TRY(newMemoryView(object)), unbound, fallback, blocks, seconds);
}
DEF(channels, recv, "(cid, default=<unrepresentable>)")(Channel id, JSValue fallback) { return get(Channels, id, fallback); }
DEF(channels, close, "(cid, *, send=False, recv=False, force=False)")(Channel id, bool sends, bool receives, bool forces)
{
    return noneIf(withOpen(Channels, id, [&](Pipe& pipe, ItemList& dead) { return forces || !lengthOf(pipe) ? pipe.destroy(dead), Fine : sends <= receives ? NotEmpty : std::exchange(pipe.isClosing, true) ? Closed : Fine; }));
}
DEF(channels, release, "(cid, *, send=False, recv=False, force=False)")(Channel id, bool sends, bool receives, bool)
{
    return noneIf(withOpen(Channels, id, [&](Pipe& pipe, ItemList&) { return sends >= receives ? pipe.release(Sending) : void(), sends <= receives ? pipe.release(Receiving) : void(), pipe.updateOpenness(), Fine; }));
}
DEF(channels, get_count, "(cid)")(Channel id) { return pyInt(read(Channels, id, lengthOf)); }
DEF(channels, get_info, "(cid)")(Channel id)
{
    Pipe copy { };
    TRY(check(Channels, id, tryWith(Channels, id, [&](Pipe& pipe, ItemList&) {
        if ((copy.isOpen = pipe.isOpen))
            copy.isClosing = pipe.isClosing, copy.maxSize = lengthOf(pipe), std::ranges::copy(pipe.ends, copy.ends);
        return Fine;
    })));
    enum { Absent, Released, Open };
    auto stateOf = [&](End end, int64_t interpreter) { return copy.ends[end].contains(interpreter) ? Released + copy.ends[end][interpreter] : Absent; };
    auto count = [&](int sending, int receiving) { return pyInt(std::ranges::count_if(copy.ends[!!sending], [&](auto& entry) { return stateOf(Sending, entry.first) == sending && stateOf(Receiving, entry.first) == receiving; })); };
    auto is = [&](End end, int state) { return pyBool(stateOf(end, rt().id) == state); };
    return newStructSequence(TYPE(ChannelInfo), { pyBool(copy.isOpen && !copy.isClosing), pyBool(copy.isClosing), pyBool(!copy.isOpen), pyInt(copy.maxSize), count(Open, Absent), count(Released, Absent), count(Absent, Open),
        count(Absent, Released), count(Open, Open), count(Released, Released), count(Open, Released), count(Released, Open), is(Sending, Open), is(Sending, Released), is(Receiving, Open), is(Receiving, Released) });
}
DEF(channels, get_channel_defaults, "(cid)")(Channel id) { return defaultsOf(Channels, id); }
DEF(channels, _channel_id, "(id, *, send=<unrepresentable>, recv=<unrepresentable>, force=False, _resolve=False)")(Channel id, Opt<bool> sends, Opt<bool> receives, bool forces, bool resolves)
{
    return sends == false && receives == false ? valueError("'send' and 'recv' cannot both be False") : newChannelID(id, sends == true ? receives != true : receives == true ? -1 : id.end, resolves, forces);
}
DEF(channels, _register_end_types, "(send, recv)")(JSValue sending, JSValue receiving)
{
    TRY((isType(sending) && isType(receiving)) || typeError("expected a type for '%s'", isType(sending) ? "recv" : "send"));
    return endTypes() = tupleOf(sending, receiving), None;
}

// Sharing

struct Export : Buffer {
    static PyDict* roots() { return asDict(UNTIL(EndOfInterpreterDict, newDict())); }
    static int destroy(void* self)
    {
        ErrorSaver saver;
        static_cast<Export*>(self)->giveBack(), delete static_cast<Export*>(self);
        return roots()->pop(pyInt(std::bit_cast<ssize>(self))), 0;
    }
    static std::shared_ptr<void> create(JSValue object)
    {
        auto self = std::make_unique<Export>();
        TRY(self->acquire(object, PyBUF_FULL_RO) && roots()->set(pyInt(std::bit_cast<ssize>(self.get())), self->object));
        Py::release(self->object);
        return { self.release(), [](Export* self) { self->origin == currentRuntime && vm().heap.mutatorState() == MutatorState::Running ? destroy(self) : addPendingCall(*self->origin, destroy, self, Unlimited); } };
    }
    Interpreter origin { currentRuntime };
};
PY_TYPE(BufferView, "_interpreters.CrossInterpreterBufferView", PyHolder, object)
SLOT(BufferView, bf_getbuffer)(PyHolder* self, Buffer& buffer, int)
{
    static_cast<BufferInfo&>(buffer) = *static_cast<Export*>(self->held.get());
    return buffer.object = retained(self), buffer.internal = buffer.storage = nullptr, true;
}

static std::atomic<bool> sharesViews;
std::optional<Shared::Kind> Shared::kindOf(JSValue value)
{
    auto isIn = [&](JSValue types, int count) { return types && std::ranges::contains(asTuple(types)->span().first(count), JSValue(typeOf(value))); };
    return isExactInt(value) ? Int : isExactFloat(value) ? Float : !value.isCell() ? Immediate : isExactStr(value) ? Text : isExactBytes(value) ? Data : isExactTuple(value) ? Tuple : isExactly(value, ty().memoryview) && sharesViews ? View
        : isIn(queueTypes(), 1) ? Queue : isIn(endTypes(), 2) ? ChannelEnd : isExactly(value, TYPE(ChannelID)) ? std::optional(ChannelID) : std::nullopt;
}
static std::optional<Shared> shareDirectly(JSValue value, bool fallsBack)
{
    using enum Shared::Kind;
    Shared result { TRY(Shared::kindOf(value)) };
    switch (result.kind) {
    case Int: result.number = TRY_OR(return overflowError("try sending as bytes"), int64IfFits(value)); break;
    case Float: result.number = std::bit_cast<int64_t>(*toDouble(value)); break;
    case Text: result.text = String(implOf(asStr(value))).isolatedCopy(); break;
    case Data: result.bytes = textOf(as<PyBytes>(value)->span()); break;
    case View: result.held = TRY(Export::create(value)); break;
    case Tuple:
        for (JSValue item : *asTuple(value))
            result.items.append(TRY(checkStack(" while sharing a tuple") ? Shared::of(item, fallsBack) : std::nullopt));
        break;
    case Queue: {
        QueueID id;
        TRY(parseTuple(nullptr, { TRY(getAttr(value, ID(_id))) }, 1, id) && ((result.held = hold(Queues, result.number = id)) || check(Queues, id, NotFound)));
        break;
    }
    case ChannelEnd:
        TRY_KEEPING(isInstanceOf(value = TRY(getAttr(value, ID(_id))), TYPE(ChannelID)) || typeError("'_id' attribute must be an %N object, not %T", TYPE(ChannelID), value));
        [[fallthrough]];
    case ChannelID: result.number = as<PyHolder>(value)->id, result.end = as<PyHolder>(value)->end, result.resolves = as<PyHolder>(value)->resolves, result.held = as<PyHolder>(value)->held; break;
    default: result.number = JSValue::encode(value);
    }
    return result;
}
static std::optional<Shared> orPickled(JSValue value)
{
    PyException* error = takeError();
    auto result = Shared::pickled(value);
    return result ? WTF::move(result) : restoreError(error);
}
std::optional<Shared> Shared::of(JSValue value, bool fallsBack)
{
    if (auto result = shareDirectly(value, fallsBack))
        return result;
    TRY(notShareable("%R does not support cross-interpreter data", value) || fallsBack);
    if (ErrorSaver saver; auto result = isFunction(value) ? function(value) : std::nullopt)
        return saver.error = nullptr, result;
    return orPickled(value);
}
static JSValue pickleFunction(bool loads) { return loads ? UNTIL(EndOfInterpreterDict, importAttr(ID(pickle), ID(loads))) : UNTIL(EndOfInterpreterDict, importAttr(ID(pickle), ID(dumps))); }
std::optional<Shared> Shared::pickled(JSValue value)
{
    JSValue data = TRY(call(pickleFunction(false), value) ?: notShareable("object could not be pickled"));
    PyDict* main = TRY(isBytes(data) || typeError("expected bytes, got %R", data)) ? namespaceOfMain() : nullptr;
    JSValue file = main ? main->get(ID(__file__)) : (clearError(), JSValue());
    return Shared { .kind = Pickled, .text = file && isStr(file) ? String(implOf(asStr(file))).isolatedCopy() : String(), .bytes = std::string(textOf(as<PyBytes>(data)->span())) };
}
std::optional<Shared> Shared::marshalled(JSValue value, Kind kind) { return Shared { .kind = kind, .bytes = std::string(textOf(TRY(marshal(value) ?: notShareable("object could not be marshalled"))->span())) }; }
std::optional<Shared> Shared::function(JSValue value)
{
    return !isFunction(value) ? notShareable("expected a function, got %R", value) : verifyStateless(as<PyFunction>(value)) ? marshalled(as<PyFunction>(value)->code(), Function) : notShareable("only stateless functions are shareable");
}
std::optional<Shared> Shared::script(JSValue value, bool mustBePure)
{
    auto codeOf = [&] -> PyCode* {
        int flags = PyCF_SOURCE_IS_UTF8;
        bool isSource = !isCode(value) && !isFunction(value);
        TRY(!isSource || isStr(value) || hasBuffer(value) || typeError("unsupported script %R", value));
        PyBytes* source = isSource ? TRY(sourceAsBytes(value, "???", "???", flags)) : nullptr;
        auto* code = as<PyCode>(isSource ? TRY(compileSource(textOf(source->span()), STR("<script>"), 'x', flags, 0)) : isCode(value) ? value : as<PyFunction>(value)->code());
        TRY(isFunction(value) && mustBePure ? verifyStateless(as<PyFunction>(value)) : (isSource && !mustBePure) || verifyStateless(code, nullptr, nullptr, mustBePure ? asDict(currentBuiltins()) : nullptr));
        return code->parameterCount() ? valueError("code with args not supported") : returnsOnlyNone(code) ? code : valueError("code that returns a value is not a script");
    };
    return marshalled(TRY(codeOf() ?: notShareable("object not a valid script")));
}

// What is missing from __main__ may be in the script of the sender.
static JSValue unpickle(JSValue data, const String& script)
{
    if (JSValue result = call(TRY(pickleFunction(true)), data))
        return result;
    TRY(errorMatches(ty().AttributeError) && !script.isEmpty());
    ErrorSaver saver;
    Values args = saver.error->args->span();
    TRY(args.size() && isStr(args[0]) && view(asStr(args[0])).startsWith("module '__main__' has no attribute '"_s) && namespaceOfMain());
    JSValue main = TRY(getItem(rt().modules, ID(__main__)));
    JSValue loaded = TRY(UNTIL(EndOfInterpreterDict, [&] -> JSValue {
        PyModule* module = newModule(ID(__main__));
        return module->dict->merge(TRY(call(importAttr(ID(runpy), ID(run_path)), jsString(vm(), script.isolatedCopy()), None, STR("<fake __main__>")))) ? module : nullptr;
    }()));
    JSValue result = TRY(setItem(rt().modules, ID(__main__), loaded)) ? call(pickleFunction(true), data) : JSValue();
    if (clearError(); !setItem(rt().modules, ID(__main__), main))
        reportUnraisable("Exception ignored while restoring __main__");
    return saver.error = result ? nullptr : saver.error, result;
}
JSValue Shared::restore()
{
    switch (kind) {
    case Immediate: return JSValue::decode(number);
    case Int: return pyInt(number);
    case Float: return pyFloat(std::bit_cast<double>(number));
    case Text: return jsString(vm(), text.isolatedCopy());
    case Data: return newBytes(bytes);
    case Pickled: return unpickle(TRY(newBytes(bytes)), text) ?: notShareable("object could not be unpickled");
    case Queue: return call(queueType(0), pyInt(number));
    case Tuple: {
        PyTuple* result = TRY(newTuple(items.size()));
        for (size_t i = 0; i < items.size(); ++i)
            result->set(i, TRY(items[i].restore()));
        return result;
    }
    case View: {
        auto* exporter = make<PyHolder>(TYPE(BufferView));
        return exporter->held = held, watch(exporter), newMemoryView(exporter);
    }
    case Marshalled:
    case Function: {
        JSValue result = TRY(unmarshal(bytesOf(bytes)) ?: notShareable("object could not be unmarshalled"));
        PyDict* globals = TRY_OR(return result, kind == Function) && rt().threadRunningMain ? TRY(namespaceOfMain()) : newDict();
        return globals->setDefault(ID(__builtins__), currentBuiltins()) ? PyFunction::create(as<PyCode>(result), globals) : nullptr;
    }
    default:
        JSValue id = TRY(SUCCEEDS(importModule(ID(_interpchannels))) ? newChannelID(number, end) : JSValue());
        return kind == ChannelEnd ? call(endType(end), id) : !end || !resolves ? id : call(endType(end), id) ?: (clearError(), id);
    }
}

// Running code elsewhere

static CString copyOf(JSValue text)
{
    CString result = TRY(isStr(TRY(text)) ? utf8(text) : badArgument());
    return result.view().contains('\0') ? valueError("found embedded NULL character") : result;
}
struct Snapshot {
    const char* take(JSValue error)
    {
        TRY(!exceptionMatches(error, ty().MemoryError));
        PyType* type = typeOf(error);
        Snapshot taken;
        for (auto [part, attribute] : { std::pair { &taken.name, ID(__name__) }, { &taken.qualname, ID(__qualname__) }, { &taken.module, ID(__module__) } })
            *part = TRY_OR(return "error while initializing exception type snapshot", copyOf(callMethod(ty().type->lookup(attribute), ID(__get__), type)));
        taken.message = TRY_OR(return "error while copying exception message", copyOf(TRY_OR(return "error while formatting exception", str(error))));
        JSValue values[] = { error, False, False };
        JSValue lines = callMethod(applyMethod(importAttr(ID(traceback), ID(TracebackException)), ID(from_exception), Args(values, 1, tupleOf(ID(save_exc_type), ID(lookup_lines)))), ID(format));
        if (taken.display = lines ? copyOf(join(emptyStr(), lines)) : CString(); taken.display.view().ends_with('\n'))
            taken.display = CString(taken.display.span().first(taken.display.length() - 1));
        return clearError(), *this = taken, nullptr;
    }
    JSValue summary() { return !name ? None : module == "builtins" || module == "__main__" ? format("%s: %s", qualname, message) : format("%s.%s: %s", module, qualname, message); }
    void raiseAs(PyType* type) { name ? void(raiseObject(type, display ? newStr(display) : summary())) : void(); }
    JSValue object()
    {
        auto namespaceOf = [](std::initializer_list<std::pair<JSString*, JSValue>> items) {
            PyDict* dict = newDict();
            for (auto [key, value] : items)
                value && dict->set(key, value);
            return newNamespace(dict);
        };
        return namespaceOf({ { ID(type), name ? namespaceOf({ { ID(__name__), newStr(name) }, { ID(__qualname__), newStr(qualname) }, { ID(__module__), newStr(module) } }) : None }, { ID(msg), newStrOrNone(message) },
            { ID(formatted), summary() }, { ID(errdisplay), display ? newStr(display) : nullptr } });
    }
    CString name, qualname, module, message, display;
};

struct Session {
    Failure fail(const char* text) { return type = &InterpreterError_spec, message = text, Failure(); }
    Failure failToShare(const char* otherwise) { return isNotShareable = errorMatches(notShareableError()), fail(isNotShareable ? nullptr : otherwise); }
    PyDict* main() { return namespaceOfMain() ?: fail("failed to get __main__ namespace"); }
    // The description of an exception that was not caught, or None.
    JSValue run(Runtime* target, PyDict* updates, const auto& body)
    {
        Vector<std::pair<CString, Shared>> shared;
        for (auto [name, value] : *(updates ?: newDict()))
            shared.append({ TRY(copyOf(name)), TRY(Shared::of(value, false)) });
        std::optional<Shared> preserved;
        auto inside = [&, origin = currentRuntime] -> bool {
            SetForScope runsMain(rt().threadRunningMain, TRY(rt().threadRunningMain ? fail("interpreter already running") : rt().thread));
            for (auto& [name, value] : shared)
                TRY(main())->set(newStr(name), TRY(value.restore() ?: fail("failed to apply namespace to __main__")));
            JSValue value = TRY(body());
            return origin == target ? !!(result = value) : (preserved = Shared::of(value, true)) || failToShare("failed to preserve objects across session");
        };
        TRY(target->isSubinterpreter || target == currentRuntime || interpreterError("interpreter already running"));
        inInterpreter(target, [&] {
            if (!inside() && hasError() && uncaught.take(takeError()))
                *this = { swallow(ty().MemoryError) ? &MemoryError_spec : &InterpreterError_spec }, clearError();
        });
        if (preserved && !(result = preserved->restore()))
            TRY(failToShare("failed to preserve objects across session") || !isNotShareable);
        if (!type)
            return uncaught.name ? uncaught.object() : None;
        uncaught.raiseAs(isNotShareable ? ty().Exception : TYPE(InterpreterError));
        return isNotShareable ? notShareable("%S", newStr(message ?: "object does not support cross-interpreter data")) : type == &MemoryError_spec ? memoryError() : interpreterError(message);
    }
    TypeSpec* type { nullptr }; // Of what is raised instead.
    CString message;
    bool isNotShareable { false };
    Snapshot uncaught;
    JSValue result;
};
static Failure unwrapNotShareable()
{
    PyException* error = takeError();
    return restoreError(error->cause.get() ?: error);
}

static Interpreter resolve(JSValue id, bool isRestricted, const char* action, bool mustBeReady = true)
{
    Interpreter result = id ? TRY(findInterpreter(id)) : Interpreter(currentRuntime);
    bool isUnready = mustBeReady && !result->isReady;
    if (isUnready || (isRestricted && result->whence != WHENCE_STDLIB))
        return raise(TYPE(InterpreterError), isUnready ? "cannot %s interpreter %R (not ready)" : id ? "cannot %s unrecognized interpreter %R" : "cannot %s unrecognized current interpreter", action, id), nullptr;
    return result;
}
static bool isRunningMain(const Interpreter& interpreter) { return interpreter->threadRunningMain || !interpreter->isSubinterpreter; }
static JSValue summaryOf(Runtime* runtime) { return tupleOf(pyInt(runtime->id), pyInt(runtime->whence)); }
static JSValue runScript(Interpreter&& target, JSValue source, PyDict* shared)
{
    Shared script = TRY_OR(return unwrapNotShareable(), Shared::script(source, false));
    Session session;
    return session.run(target.get(), shared, [&] -> JSValue {
        PyDict* main = TRY(session.main());
        return evalCode(as<PyCode>(TRY(script.restore() ?: session.failToShare(nullptr))), main, main);
    });
}

PY_MODULE(interpreters, "_interpreters")(PyModule* module)
{
    sharesViews = ADD_CONSTANTS(module, WHENCE_UNKNOWN, WHENCE_RUNTIME, WHENCE_LEGACY_CAPI, WHENCE_CAPI, WHENCE_XI, WHENCE_STDLIB);
    return module->add(TYPE(InterpreterError)) && module->add(TYPE(InterpreterNotFoundError)) && module->add(asType(notShareableError())) && module->add(TYPE(BufferView));
}
DEF(interpreters, new_config)(const Args& args)
{
    CString name;
    InterpreterConfig config;
    return parseTuple("_interpreters.new_config", args.positional(), 0, name) && config.read(args.get(0)) && config.update(TRY(args.keywordsAsDict()), true) ? describe(config) : JSValue();
}
DEF(interpreters, create)(JSValue settings, bool requiresReferences)
{
    InterpreterConfig config;
    Interpreter result = TRY_OR(return interpreterError("interpreter creation failed"), TRY(config.read(settings)) ? createInterpreter(config, WHENCE_STDLIB) : nullptr);
    return result->requiresIDReferences = requiresReferences, pyInt(result->id);
}
DEF(interpreters, destroy)(JSValue id, bool isRestricted)
{
    Interpreter target = TRY(resolve(id, isRestricted, "destroy", false));
    return target == currentRuntime ? interpreterError("cannot destroy the current interpreter") : isRunningMain(target) ? interpreterError("interpreter running") : (destroyInterpreter(WTF::move(target)), None);
}
DEF(interpreters, list_all)(bool mustBeReady)
{
    PyList* result = newList();
    for (auto& interpreter : allInterpreters())
        (!mustBeReady || interpreter->isReady) && interpreter->root == rt().root && result->append(summaryOf(interpreter.get()));
    return result;
}
DEF(interpreters, get_current)() { return summaryOf(currentRuntime); }
DEF(interpreters, get_main)() { return summaryOf(rt().root); }
DEF(interpreters, is_running)(JSValue id, bool isRestricted) { return pyBool(isRunningMain(TRY(resolve(id, isRestricted, "check if running for")))); }
DEF(interpreters, get_config)(JSValue id, bool isRestricted)
{
    Interpreter target = TRY(resolve(unlessNone(id), isRestricted, "get the config of", false));
    InterpreterConfig config { { }, InterpreterConfig::SharedLock + target->config.ownsLock };
    std::ranges::transform(features, config.flags, [&](auto feature) { return target->config.*feature.second; });
    return describe(config);
}
DEF(interpreters, whence)(JSValue id) { return pyInt(TRY(findInterpreter(id))->whence); }
DEF(interpreters, exec)(JSValue id, JSValue code, PyDict* shared, bool isRestricted) { return runScript(TRY(resolve(id, isRestricted, "exec code for")), code, shared); }
DEF(interpreters, run_string)(JSValue id, StrObject script, PyDict* shared, bool isRestricted) { return runScript(TRY(resolve(id, isRestricted, "run a string in")), script, shared); }
DEF(interpreters, run_func)(JSValue id, JSValue function, PyDict* shared, bool isRestricted)
{
    Interpreter target = TRY(resolve(id, isRestricted, "run a function in"));
    TRY(isFunction(function) || isCode(function) || typeError("_interpreters.run_func() argument 2 must be a function, not %.50s", nameOfTypeOrNone(function)));
    return runScript(WTF::move(target), function, shared);
}
DEF(interpreters, call)(JSValue id, JSValue callable, PyTuple* args, PyDict* keywords, bool, bool isRestricted)
{
    Interpreter target = TRY(resolve(id, isRestricted, "make a call in"));
    auto function = TRY(isCallable(callable) || typeError("expected a callable, got %R", callable)) ? Shared::function(callable) : std::nullopt;
    Shared parts[] = { TRY(function ? WTF::move(function) : orPickled(callable)), TRY(Shared::of(args, true)), TRY(Shared::of(keywords && keywords->size() ? keywords : None, true)) };
    Session session;
    JSValue description = TRY_KEEPING(session.run(target.get(), nullptr, [&] -> JSValue {
        JSValue values[3];
        for (int i = 0; const char* complaint : { "func not shareable", "args not shareable", "kwargs not shareable" }) {
            if (values[i] = parts[i].restore(); !values[i++])
                return session.failToShare(nullptr), session.fail(session.isNotShareable ? complaint : nullptr);
        }
        return apply(values[0], asTuple(values[1])->span(), asOrNull<PyDict>(values[2]));
    }));
    return tupleOf(orNone(session.result), description);
}
DEF(interpreters, set___main___attrs)(JSValue id, PyDict* updates, bool isRestricted)
{
    Interpreter target = TRY(resolve(id, isRestricted, "update __main__ for"));
    return updates->size() ? Session().run(target.get(), updates, [] { return None; }) : valueError("arg 2 must be a non-empty dict");
}
DEF(interpreters, incref)(JSValue id, bool impliesLink, bool isRestricted)
{
    Interpreter target = TRY(resolve(id, isRestricted, "incref"));
    return target->requiresIDReferences |= impliesLink, ++target->idReferenceCount, None;
}
DEF(interpreters, decref)(JSValue id, bool isRestricted)
{
    Interpreter target = TRY(resolve(id, isRestricted, "decref"));
    return !--target->idReferenceCount && target->requiresIDReferences ? destroyInterpreter(WTF::move(target)), None : None;
}
DEF(interpreters, is_shareable)(JSValue object) { return pyBool(!!Shared::kindOf(object)); }
DEF(interpreters, capture_exception)(JSValue error)
{
    if (!isException(error))
        return isNone(error) ? None : typeError("expected exception, got %R", error);
    Snapshot snapshot;
    const char* failure = snapshot.take(error);
    return failure ? raiseFromCause(ty().Exception, failure) : snapshot.object();
}

// For C

PY_EXPORT Status Py_NewInterpreterFromConfig(PyThread** result, const InterpreterConfig* config)
{
    if (*result = nullptr; !mainRuntime || !mainRuntime->isInitialized)
        return Status::error("new_interpreter: Py_Initialize must be called first");
    if (attachedThread() && !AUDIT("cpython.PyInterpreterState_New"))
        return Status::error("_PyInterpreterState_New: sys.audit failed");
    PyThread* former = attachedThread() ? suspendThread() : nullptr;
    if (const char* failure = startInterpreter(*config, config == &legacyConfig ? WHENCE_LEGACY_CAPI : WHENCE_CAPI))
        return former ? resumeThread(former) : void(), Status::error(failure);
    return *result = rt().thread, Status { };
}
API(Py_NewInterpreter)()
{
    PyThread* result;
    if (Status status = Py_NewInterpreterFromConfig(&result, &legacyConfig); status.type)
        status.exit();
    return result;
}
API(Py_EndInterpreter)(PyThread* thread) { thread != attachedThread() ? fatalError("Py_EndInterpreter: thread is not current") : frameInfoAt() ? fatalError("Py_EndInterpreter: thread still has a frame") : endInterpreter(); }
API(PyInterpreterState_New)() { return AUDIT("cpython.PyInterpreterState_New") ? createInterpreter({ }, WHENCE_UNKNOWN).unsafeGet() : (fatalError("_PyInterpreterState_New: sys.audit failed"), nullptr); }
API(PyInterpreterState_Clear)(Runtime* runtime) { inInterpreter(runtime, [] { releaseRoots(); }); }
API(PyInterpreterState_Delete)(Runtime* runtime)
{
    PyThread* former = attachedThread() && runtime != currentRuntime ? suspendThread() : nullptr;
    attachedThread() ? void() : attachThread(newThread(runtime));
    deleteInterpreter();
    former ? resumeThread(former) : void();
}
API(PyInterpreterState_Get)() { return attachedThread() ? currentRuntime : (fatalError("PyInterpreterState_Get: no current interpreter"), nullptr); }
API(PyInterpreterState_Main)() { return rootOfCaller(); }
API(PyInterpreterState_Head)() { return allInterpreters().last().unsafeGet(); }
API(PyInterpreterState_Next)(Runtime* runtime)
{
    Locker locker { registryLock };
    return registry().find(runtime) - 1 < registry().size() ? registry()[registry().find(runtime) - 1] : nullptr;
}
API(PyInterpreterState_ThreadHead)(Runtime* runtime) { return runtime->threads.size() ? runtime->threads.last() : nullptr; }
API(PyThreadState_Next)(PyThread* thread)
{
    auto& threads = runtimeOf(thread)->threads;
    return threads.find(thread) - 1 < threads.size() ? threads[threads.find(thread) - 1] : nullptr;
}
API(PyInterpreterState_GetID)(Runtime* runtime) { return runtime ? Size(runtime->id) : runtimeError("no interpreter provided"); }
API(PyInterpreterState_GetDict)() -> Object { return UNTIL(EndOfInterpreterDict, newDict()); }
API(_PyInterpreterState_RequiresIDRef)(Runtime* runtime) -> int { return runtime->requiresIDReferences; }
API(_PyInterpreterState_RequireIDRef)(Runtime* runtime, int isRequired) { runtime->requiresIDReferences = isRequired; }
API(PyUnstable_AtExit)(Runtime* runtime, void (*function)(void*), void* data) { runtime->nativeExitCallbacks.append({ function, data }); }

static PyThread* swapThread(PyThread* thread)
{
    PyThread* old = attachedThread() ? suspendThread() : nullptr;
    return thread ? attachThread(thread), prepareForExtensions() : void(), old;
}
EXPORT(PyEval_SaveThread, suspendThread) EXPORT(PyEval_ReleaseThread, suspendThread) EXPORT(PyEval_RestoreThread, swapThread) EXPORT(PyEval_AcquireThread, swapThread) EXPORT(PyGILState_GetThisThreadState, ownThread)
EXPORT(PyThreadState_New, newThread) EXPORT(PyThreadState_Clear, forgetThread) EXPORT(PyThreadState_Delete, deleteThread) EXPORT(PyThreadState_GetInterpreter, runtimeOf) EXPORT(PyThreadState_GetFrame, frameOfThread)
EXPORT(PyThreadState_GetID, serialNumberOf) EXPORT(PyThreadState_SetAsyncExc, +[](uint64_t ident, Optional error) { return raiseInThread(ident, error); }) EXPORT(PyThreadState_Swap, swapThread)
API(PyThreadState_Get)() { return attachedThread() ?: (fatalError("PyThreadState_Get: the function must be called with the GIL held, after Python initialization and before Python finalization, but the GIL is released (the current Python thread state is NULL)"), nullptr); }
API(_PyXI_NewInterpreter)(const InterpreterConfig* config, long* whence, PyThread** thread, PyThread** former) -> Runtime*
{
    Interpreter result = TRY(createInterpreter(*config, WHENCE_XI));
    result->whence = whence ? *whence : WHENCE_XI;
    PyThread* saved = thread ? swapThread(*thread = newThread(result.get())) : nullptr;
    return former && assign(former, saved), result.unsafeGet();
}
API(_PyXI_EndInterpreter)(Runtime* runtime, PyThread* thread, PyThread** former)
{
    if (!runtime->isReady)
        return PyInterpreterState_Delete_(runtime);
    PyThread* saved = runtime == currentRuntime ? nullptr : swapThread(thread ?: newThread(runtime));
    Py_EndInterpreter_(rt().thread), swapThread(former ? *former : saved);
}
API(_PyInterpreterConfig_InitFromDict)(InterpreterConfig* config, JSValue dict) { return config->update(dict, false); }
API(_PyInterpreterState_LookUpIDObject)(JSValue id) { return findInterpreter(id).unsafeGet(); }
API(_PyInterpreterState_LookUpID)(int64_t id) { return findInterpreter(pyInt(id)).unsafeGet(); }
API(_PyInterpreterState_GetIDObject)(Runtime* runtime) { return pyInt(runtime->id); }
API(_PyInterpreterState_SetRunningMain)(Runtime* runtime) -> bool
{
    return runtime->threadRunningMain ? interpreterError("interpreter already running") : runtime != currentRuntime ? runtimeError("current tstate has wrong interpreter") : !!(runtime->threadRunningMain = rt().thread);
}
API(_PyInterpreterState_SetNotRunningMain)(Runtime* runtime) { runtime->threadRunningMain = nullptr; }
API(_PyInterpreterState_GuardCountdown)(Runtime* runtime) { return runtime->guardCount.load(); }
API(_PyInterpreterGuard_GetInterpreter)(Runtime* guard) { return guard; }
API(_Py_IsInterpreterFinalizing)(Runtime* runtime) -> int { return !mainRuntime || runtime->isFinalizing || runtime->root->isFinalizing; }
API(_PyEval_AddPendingCall)(Runtime* runtime, int (*function)(void*), void* argument, int flags) { return addPendingCall(*runtime, function, argument, flags & 1 ? ForMainThread : ForAnyThread); }
API(PyEval_AcquireLock)() { swapThread(ownThread()); }
EXPORT(_PyInterpreterState_ObjectToID, toInterpreterID) EXPORT(_PyInterpreterState_Main, PyInterpreterState_Main_) EXPORT(_PyThreadState_NewBound, newThread) EXPORT(_PyThreadState_New, newThread)
EXPORT(_PyThreadState_Prealloc, newThread) EXPORT(_PyThreadState_GetCurrent, attachedThread) EXPORT(PyEval_ReleaseLock, suspendThread)
API(PyThreadState_DeleteCurrent)() { deleteThread(suspendThread()); }
API(PyThreadState_GetDict)() -> Object { return attachedThread() ? instanceDict(asObject(rt().threadDictOwner = rt().threadDictOwner.get() ?: newNamespace())) : nullptr; }
EXPORT(_PyThreadState_GetDict, PyThreadState_GetDict_)
API(PyGILState_Check)() -> int { return hasSeveralInterpreters || attachedThread(); }
API(PyGILState_Ensure)() -> int
{
    bool wasDetached = !attachedThread(), isKnown = ownThread();
    while (!mainRuntime)
        pause();
    if (wasDetached)
        attachThread(ownThread() ?: newThread(rootOfCaller())), prepareForExtensions();
    return gilStateCountOf(rt().thread) += isKnown, wasDetached;
}
API(PyGILState_Release)(int wasDetached)
{
    if (!attachedThread())
        fatalError(ownThread() ? "PyGILState_Release: thread state must be current when releasing" : "PyGILState_Release: auto-releasing thread-state, but no thread-state for this thread");
    if (didRunC(); gilStateCountOf(rt().thread) == 1)
        detachAndDelete();
    else if (--gilStateCountOf(rt().thread); wasDetached)
        drainPool(), settle(), suspendThread();
}

// A guard is the interpreter, a view the successor of its ID.
static Runtime* guard(Runtime* runtime)
{
    for (unsigned count = runtime->guardCount; count != UINT_MAX;)
        TRY_OR(return runtime, !runtime->guardCount.compare_exchange_weak(count, count + 1));
    return nullptr;
}
bool refuseInterpreterGuards()
{
    if (unsigned none = 0; rt().guardCount.compare_exchange_strong(none, UINT_MAX))
        return true;
    for (rt().threadWaitingForGuards = rt().thread; rt().guardCount; parkThread(-1)) {
        TRY_OR(continue, !checkSignals());
        bool isFatal = errorMatches(ty().KeyboardInterrupt);
        if (reportUnraisable("Exception ignored while waiting on finalization guards"); isFatal)
            fputs("Interrupted while waiting on finalization guards\n", stderr), exit(1);
    }
    return false;
}
API(PyInterpreterGuard_FromView)(int64_t view) -> Runtime* { return guard(TRY(findInterpreter(view - 1)).get()); }
API(PyInterpreterGuard_FromCurrent)() { return guard(currentRuntime) ?: raise(ty().PythonFinalizationError, "cannot acquire finalization guard anymore"); }
API(PyInterpreterGuard_Close)(Runtime* runtime)
{
    Locker locker { registryLock };
    if (!--runtime->guardCount && runtime->threadWaitingForGuards)
        wakeThread(runtime->threadWaitingForGuards);
}
API(PyInterpreterView_FromCurrent)() { return rt().id + 1; }
API(PyInterpreterView_FromMain)() { return (mainRuntime ? rootOfCaller()->id : 0) + 1; }
API(PyInterpreterView_Close)() { }
static PyThread* const noThread = std::bit_cast<PyThread*>(&nextID);
PyThread* ensureAttachedTo(Runtime* runtime)
{
    PyThread* former = attachedThread();
    if (bool isNew = !ownThread() || runtimeOf(ownThread()) != runtime; isNew || !former)
        swapThread(isNew ? newThread(runtime) : ownThread()), rt().isDeletedOnRelease |= isNew;
    return ++rt().ensureCount, former ?: noThread;
}
void releaseAttachment(PyThread* former)
{
    if (!rt().ensureCount)
        fatalError("PyThreadState_Release: PyThreadState_Release() called more times than PyThreadState_Ensure()");
    Runtime* guarded = rt().ensureCount == 1 && std::exchange(rt().ownsGuard, false) ? currentRuntime : nullptr;
    if (rt().ensureCount == 1 && rt().isDeletedOnRelease)
        detachAndDelete(), swapThread(former == noThread ? nullptr : former);
    else if (--rt().ensureCount; former == noThread)
        drainPool(), settle(), suspendThread();
    PyInterpreterGuard_Close_(TRY_VOID(guarded));
}
EXPORT(PyThreadState_Ensure, ensureAttachedTo) EXPORT(PyThreadState_Release, releaseAttachment)
API(PyThreadState_EnsureFromView)(int64_t view) -> PyThread*
{
    PyThread* former = ensureAttachedTo(TRY(PyInterpreterGuard_FromView_(view)));
    return std::exchange(rt().ownsGuard, true) ? PyInterpreterGuard_Close_(currentRuntime) : void(), former;
}

#include "PyInterpreters.inc"

} // namespace JSC::Py
