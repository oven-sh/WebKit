#pragma once

#include "PyHooks.h"
#include "PyObjects.h"
#include <poll.h>

namespace JSC::Py {

struct PyThread;
struct RecursiveMutex;
struct ReprGuard;
std::shared_ptr<struct Tracer> newTracer();

struct ErrorInFlight {
    static constexpr int notReraising = -2;
    int reraiseLasti { notReraising }; // -1: the current instruction.
    int caughtLasti { 0 };
    bool hasReportedError { false }, comesFromCallee { false }, comesFromRunningCode { false }, comesFromGenerator { false }, hasUnwoundTopFrame { false };
    bool isReadyForHandler { false }; // Only what the handler keeps is on the stack.
};
enum class Callers : uint8_t { Plain, Native, Async }; // On the part of JavaScript.
// That of the thread that holds the lock is part of the Runtime, where compiled code finds it.
struct ThreadState : ErrorInFlight {
    PyFrame* topFrame { nullptr }; // The frame objects of running functions, innermost first. Each link counts.
    Root<JSValue> handledException; // sys.exception(). Empty or None if there is none.
    Root<JSValue> returnValue; // Of an iterator that `yield from` has exhausted.
    Root<JSValue> threadDictOwner, asynchronousError, deferredError, errorForCaller /* whatever JavaScript in between does */, profileFunction, traceFunction, asyncGeneratorFirstIteration, asyncGeneratorFinalizer, context, suspendedAsyncContext, runningLoop, runningTask, unfinishedImport, finishedImport, retriedImport, statedImporter /* globals, or None for native code */, runningImports, behindWrappers /* that JavaScript has called */, threadHandle;
    Root<PyList*> threadLocals;
    std::span<JSValue> threadRoots() { return { reinterpret_cast<JSValue*>(&topFrame), reinterpret_cast<JSValue*>(&threadLocals + 1) }; }
    ThreadLife life;

    ReprGuard* topReprGuard { nullptr };
    uint64_t contextVersion { 1 };
    int coroutineOriginTrackingDepth { 0 };
    int tracingDepth { 0 };
    int currentEvent { -1 };
    int depthBelowJS { 0 };
    uint64_t callsOfJS { 0 }, callsBeforeJobs { 0 };
    unsigned entriesBeforeWaiting { 0 };
    int depthOfImporter { -1 }; // Below JavaScript, if it is able to wait.
    PyCode* codeThatMayWait { nullptr };
    struct RunningBody* runningBody { nullptr };
    bool hasTakenPartialModule { false }, hasPutOffImport { false };
    std::optional<int64_t> firstOrderToWaitFor; // While Python imports from JavaScript.
    int depthOfHandles { -1 }, depthOfLoop { -1 }, depthOfCaller { 0 }; // Below JavaScript.
    const void* contextOfLoop { nullptr }; // Callbacks run in others.
    Callers unseenCallers { };
    const void* forgottenCaller { nullptr }; // With all above.
    int forgottenCallbacks { 0 };
    std::optional<std::span<const pollfd>> blockedFiles; // Of code that lets the event loop do the waiting.
    int64_t blockedUntil { -1 };
    std::pair<int, uint64_t>* waitOfGuest { nullptr }; // In a loop that does not.
    bool isInEventLoop { false }, runsEventLoop { false }, looksForHandles { false }, waitsForScopes { false }, interruptsJS { false }, wasCutShort { false }, finalizesAfterInterrupt { false }, expectsInterrupt { false }, hasPutOffYielding { false };
    std::pair<JSObject*, JSObject*> objectToConstruct { }; // By JavaScript, for __init__, and new.target.
    PyType* classToConstructIt { nullptr };
    JSCell* interruptOfRun { nullptr }; // While it lives.
    JSValue objectAskedByPython; // For what JavaScript has.
    JSValue objectAskedForKey, receiverOfNamesake, namesakeToCall, objectAskedForItem; // By Python, and by JavaScript in search of a property.
    std::pair<JSValue, JSValue> askedByJS; // The object and the name.
    struct Request* request { nullptr };
    struct Adoption* adoption { nullptr };
    PyType* classChangedByPython { nullptr };
    JSValue memberGivenByJS;
    JSValue nameThatKeepsPlace;
    JSValue classAskedForInstance;
    std::pair<PyType*, PyType*> superCall { }; // The class that is being instantiated, and the one that JavaScript has called.
    int ensureCount { 0 };
    bool isDeletedOnRelease { false }, ownsGuard { false };

    // A frame that reports its return, so that what is known of its callers holds until then.
    struct Checkpoint {
        uintptr_t address;
        int depth { 0 };
        size_t bytes { 0 }; // Taken up by Python code.
        void* returnPC { nullptr };
    };
    Checkpoint checkpoint { 0 }; // The outermost is where native code has been entered.
    Vector<Checkpoint> outerCheckpoints;
    uintptr_t topOfForeignStack { 0 };
    const void* reentryOfEventLoop { nullptr };
    uintptr_t frameOfEventLoop { UINTPTR_MAX };
    std::pair<PyFrame*, CallFrame*> diverted { };
    bool isEvaluatingDiverted { false };
    size_t stackForNativeCode { 0 }, stackForPython { 0 }, peakOfStackForPython { 0 };
    bool hasGrownStackForNativeCode { false };
    bool isStackExhausted { false }, mayShrinkStack { false };
    int unwindingDepth { 0 };
    bool wasCalledWithError { false }; // By C, for assertions.
    const void* errorGivenToJS { nullptr }; // It has been raised already.
    std::pair<void*, void*> lastUnwound;
};

// PyConfig, PyPreConfig and PyInterpreterConfig.
struct Status {
    enum { Fine, Error, Exit };
    static Status error(const char* functionAndMessage);
    explicit operator bool() const { return !type; }
    [[noreturn]] void exit() const;
    Failure raise() const;
    int type { Fine };
    const char* function { nullptr };
    const char* message { nullptr };
    int exitCode { 0 };
};

struct Config {
    enum { Compatible = 1, OfCommand, Isolated };
    static Config of(int kind);
    Status read(); // Decides what is negative or null.
    void computePaths();
    const char* environment(const char* name) const; // Null if empty or ignored.
    int allocator { 0 }, buffersStreams { 1 }, bytesWarning { 0 }, coercesLocale { -1 }, configuresLocale { 1 }, configuresStreams { 1 }, contextAwareWarnings { 0 }, cpuCount { -1 }, debug { 0 }, devMode { -1 },
        dumpsReferences { 0 }, faultHandler { -1 }, handlesSignals { 1 }, hasDebugRanges { 1 }, hasLegacyNames { 0 }, hasLegacyStreams { 0 }, hasSearchPath { 0 }, importsSite { 1 }, importTime { -1 }, initializesFully { 1 },
        inspect { 0 }, installsImportlib { 1 }, interactive { 0 }, intMaxStrDigits { -1 }, isInBuildTree { 0 }, isolated { 0 }, kind { OfCommand }, lazyImportsOption { -1 }, mallocStats { 0 }, optimize { 0 }, parsesArgv { 1 },
        perfProfiling { -1 }, quiet { 0 }, remoteDebug { -1 }, safePath { 0 }, showsReferenceCount { 0 }, skipFirstLine { 0 }, threadInheritContext { 0 }, tracemalloc { -1 }, useFrozenModules { 1 }, usesEnvironment { 1 },
        usesHashSeed { -1 }, usesHugePages { 0 }, usesSystemLogger { 0 }, usesUserSite { 1 }, utf8Mode { -1 }, verbose { 0 }, warnDefaultEncoding { 0 }, warnsOfLocale { -1 }, warnsOfPaths { 1 }, writesBytecode { 1 };
    int usesJIT { 1 }, lazyImports { 0 }, dlopenFlags { 2 };
    uint64_t hashSeed { 0 }; // A random one has more than 32 bits.
    bool ownsProcess { true }; // JavaScript is not the main program.
    bool impliesProgram { false }; // The command is that of the embedder.
    bool allowsFork { true }, allowsExec { true }, allowsThreads { true }, allowsDaemonThreads { true }, checksExtensions { false }, usesMainAllocator { true }, ownsLock { true };
    const char* implementationName { "bun" };
    CString baseExecPrefix, baseExecutable, basePrefix, checkHashBasedPycs, execPrefix, executable, fileOfReferences, filesystemEncoding, filesystemErrors, home, libraryDirectory, platlibdir, prefix, programName, pycachePrefix,
        pythonPath, runCommand, runFilename, runModule, stdioEncoding, stdioErrors, sysPath0;
    Vector<CString> argv, originalArgv, searchPath, warnOptions, xOptions;
};

// What is looked at all the time.
struct alignas(64) Switches {
    enum class Attempt : uint8_t { None, Running, ChangedStructure, Failed };
    Attempt attempt { Attempt::None }; // Of compiled code to run an operation that has no effects.
    enum Work : uint8_t { Events = 1, Collection = 2 /* Does not come between a native call and the use of its result. */ };
    std::atomic<uint8_t> hasPendingWork { 0 };
    PyType* arrayLike { nullptr }; // For arrays that run code to tell what they have.
    WatchedImports watchedImports { WatchedImports::None };
    unsigned knownMounts { 0 };
    bool isOnlyLooking { false }, isFindingType { false }, isUnobserved { false }, isReadingCode { false }, seesJavaScript { false }, loadsAgain { false }, hasGuards { false }, keepsBindings { false }, hasPrototypes { false }, keywordsMayBeAnything { false }, asksForMemory { false }, reliesOnMarker { false }, isFinalizing { false };
    uint8_t watchedKinds { 0 };
    unsigned monitoringVersion { 0 };
    unsigned unretainedCount { 0 }; // What optimized code refers to without having counted, while it releases something.
    uint64_t hashSeed { 0 }; // 0: PYTHONHASHSEED asks for the hashes of the reference implementation.
    UniquedStringImpl* dictKey { nullptr }; // Of `dictSymbol`.
    Extensions* extensions { nullptr };
    enum Refusal : uint8_t { OfNobody, OfInPlaceMethod, OfLeftOperand, OfBothOperands } refusal { }; // What the next operator need not ask again.
    PyTuple* unpackedArguments { nullptr }; // Of the call that is being made.
};

extern bool hasSeveralInterpreters;
struct Runtime : Switches, ThreadState {
    WTF_MAKE_NONCOPYABLE(Runtime);
    Runtime(JSGlobalObject*, Config&&, bool ownsVM = false);
    ~Runtime();
    void ref() { ++useCount; }
    void deref() { --useCount; }
    const char* initializeCore(); // What failed.
    const char* initializeRest();
    template<typename Visitor> void visit(Visitor&);
    void setException(Exception* exception) { vm.setException(exception), exception->perCellBit() ? vm.clearLastException() : void(); }
    void clearException() { vm.clearException(); }
#if ENABLE(EXCEPTION_SCOPE_VERIFICATION)
    static ExceptionScope*& topExceptionScope(VM& vm) { return vm.m_topExceptionScope; }
#endif

    VM& vm;
    VM* addressOfVM { &vm };
    Config config;
    const bool ownsVM; // The embedder knows nothing of it.
    const bool isSubinterpreter, isInWorker;
    Runtime* const root; // Of the subinterpreters. Every VM of the embedder has one.
    std::atomic<bool> isStopping { false };
    bool isStoppedByForce { false };
    PyException* termination { nullptr };
    std::atomic<unsigned> terminationRequests { 0 };
    std::atomic<unsigned> useCount { 0 }, guardCount { 0 };
    int64_t id { 0 };
    int whence { 1 };
    int extensionCheckOverride { 0 };
    bool isReady { !isSubinterpreter }, requiresIDReferences { false }, isMakingPendingCalls { false };
    std::atomic<int64_t> idReferenceCount { 0 };
    std::atomic<bool> hasPendingCalls { false };
    Lock pendingCallsLock;
    Deque<std::pair<int (*)(void*), void*>> pendingCalls[2]; // For any thread, and for the main one.
    Vector<std::pair<void (*)(void*), void*>> nativeExitCallbacks;
    PyThread* threadWaitingForGuards { nullptr };

    // Roots. The runtime is visited again at the end of every collection, so they need no barrier.
    JSGlobalObject* global;
    JSValue notImplemented;
    JSValue ellipsis;
    PyTuple* emptyTuple { nullptr };
    PyBytes* emptyBytes { nullptr };
    PyList* spentList { nullptr };
    Structure* typeStructure { nullptr };
    Structure* tupleStructure { nullptr };
    Structure* dictStructure { nullptr };
    PyDict* noCells { nullptr };
    Structure* listStructure { global->originalArrayStructureForIndexingType(ArrayWithContiguous) };
    Symbol* dictSymbol { nullptr }; // Names the property that holds a materialized __dict__.
    NativeExecutable* callSlotExecutable { nullptr };
    NativeExecutable* builtinExecutable { nullptr };
    NativeExecutable* methodExecutable { nullptr };
    NativeExecutable* typeExecutable { nullptr };
    Root<PyDict*> builtins, sys, initialBuiltins, initialSys;
    Root<JSValue> modules, importlib, importFunction, lazyImportFunction;
    Root<PyList*> auditHooks;
    AttributeCell* optimizedCodeCell { nullptr }; // All optimized code depends on it.
    CoreTypes types { };
    static constexpr unsigned maxStatics = 16384;
    Root<JSValue> statics[maxStatics];
    PyType* typeIfMade(TypeSpec& spec) { return std::bit_cast<PyType*>(statics[spec.slot.index].get()); }
    std::span<JSValue> roots();

    Owners owners;
    UncheckedKeyHashMap<JSCell*, size_t> spilledCounts;
    Vector<JSCell*> leaked; // By threads that will not run again.
    ssize roomForObjects { 2000 }; // Before the next search for cycles.
    unsigned settlementCount { 0 };

    struct MethodCacheEntry {
        unsigned version { 0 };
        RefPtr<StringImpl> name;
        JSValue value;
    };
    static constexpr unsigned methodCacheSize = 4096;
    MethodCacheEntry methodCache[methodCacheSize];
    unsigned nextTypeVersion { 1 };
    uint64_t invalidationCount { 0 };
    struct SharedCacheEntry {
        uintptr_t key; // The name and the flavor.
        PyAttributeCache::Entry entry;
    };
    SharedCacheEntry sharedAttributeCache[1024] { }; // Every collection empties it.
    struct {
        struct {
            uint64_t key;
            uintptr_t prototype;
            unsigned epoch;
            PyType* type;
        } types[256];
        std::pair<JSCell*, PyType*> classes[32];
        std::pair<ExecutableBase*, bool> usesThis[64];
        Vector<ForeignCursor> cursors;
        struct Sight { // What JavaScript finds in an object of Python.
            enum Kind : uint8_t { Unknown, Nothing, Own, Constant, Method, Getter };
            StructureID structureID;
            Kind kind;
            bool isReplaceable;
            PropertyOffset offset;
            UniquedStringImpl* name;
            JSValue value;
        } sights[256];
        struct {
            JSCell* storage;
            unsigned rehashCount;
            ssize first, last;
        } removedEntries;
    } foreign { }; // Likewise.
    struct OddKeys {
        JSCell* storage { nullptr };
        unsigned position { 0 }; // Up to which they are known.
        PyDict* keys { nullptr };
    };
    ListHashSet<JSCell*> futuresWithPromises;
    bool hasPublishedContexts { false }, hasOtherKeys { false };
    UncheckedKeyHashMap<JSCell*, OddKeys> oddKeys; // Of a Map or a Set: those that are equal to others.
    unsigned epochOfPrototypes { 0 };
    PyType* guarantorOfBoundary { nullptr }; // Its own cell vouches for what either language has cached about the objects of the other.
    UncheckedKeyHashMap<JSCell*, unsigned> watchedPrototypes; // Odd while caches rely on it. Grows with the changes.
    Vector<Strong<JSObject>> changedClasses; // Types that are stale, and constructors that derive from a class of Python.
    struct PropertyOrder {
        StructureID structureID;
        uint8_t count; // Unless it is the order of the offsets.
        uint8_t slotCount;
        uint8_t offsets[26];
    } propertyOrders[64] { }; // Likewise.
    struct DictTemplate {
        StructureID structureID;
        PyDict* names;
    } dictTemplates[64] { }; // Likewise.
    int checksUntilExit { 0 };
    JSCell* unretained[16];
    bool hasMissedReference { false };
    unsigned entriesFromJS { 0 };
    int ambientSelector { -1 };
    HashSet<std::pair<const void*, const void*>> nativesOfLanguages;
    bool knowsNativesOfJS { false };
    PyThread* lastThread { nullptr }; // Whose scopes are in force.
    struct Identity* identity { nullptr };
    bool mustWakeEventLoop { false }, isEventLoopGuest { false }, isWaitingToExit { false }, hasWaitedForThreads { false }, hasSeenTermination { false }, hasMovedFrames { false };
    bool usesEventLoop { !config.ownsProcess };
    bool keepsEventLoopAlive { false };
    struct PyTask* firstTask { nullptr };
    uint64_t taskCount { 0 }, contextVarCount { 0 };

    struct Expansion {
        std::span<const char32_t> characters;
        const void* memory { characters.data() }; // Auxiliary.
    };
    std::pair<RefPtr<StringImpl>, Expansion> expandedStrings[8];
    UncheckedKeyHashMap<RefPtr<StringImpl>, Expansion, PtrHash<RefPtr<StringImpl>>> displacedStrings[2], stringsToRelease; // Since the last collection, and before. Only the mutator may destroy atoms.
    struct GrowingString {
        RefPtr<StringImpl> room;
        unsigned length { 0 }, examinedLength { 0 };
        std::span<char32_t> expansion { }; // Of what has been examined, if that has surrogates. There is room for all.
        bool isRecent { true };
    };
    UncheckedKeyHashMap<const void*, GrowingString> growingStrings; // By their characters.
    bool hasCollectedStrings { false };
    struct InternedStrings {
        Vector<uint64_t> slots = Vector<uint64_t>(FillWith { }, 8192, 0); // The address and the upper part of the hash.
        Vector<JSString*> young;
        size_t fill { 0 };
    } internedStrings;
    Vector<MallocSpan<uint8_t>> scratchOfTranslator;

    RefPtr<SourceProvider> lastSourceProvider;
    struct Subspace;
    Vector<std::unique_ptr<Subspace>> subspaces;
    UncheckedKeyHashMap<std::pair<const ClassInfo*, unsigned>, std::unique_ptr<Subspace>> subspacesBySize;
    template<typename Visitor> void visitExtensions(Visitor&);
    bool mayHaveThreads() const { return threads.size() > 1 || extensions || hasSeveralInterpreters; }
    std::array<uint64_t, 2> sipHashKey { };
    Vector<std::pair<RefPtr<StringImpl>, ssize>> reproducibleHashes;
    uint64_t lastNaNIdentity { JSValue::FirstNaNIdentity };
    bool didBoxAnonymousNaN { false };
    bool givesIdentityToEveryNaN { false }; // And not only where the profile has one.
    bool exitsNeedAttention { false };
    unsigned framesWithPendingSlots { 0 };
    Vector<CallFrame*, 4> framesBeforeInstruction; // They have yet to start the one they are at.
    PyCode* codeToInstrument { nullptr };
    unsigned entryCount { 0 };
    bool linksLikeStaticCode { false }; // A translation does not depend on what has run before.
    std::pair<const uint8_t*, StructureID> profiledSites[256] { };
    JSValue completedResult; // Of the instruction that optimized code is exiting to.
    static JSValue isStored() { return JSValue::decode(JSValue::ValueDeleted); }
    static JSValue isToCome() { return JSValue::decode(JSValue::ValueDeleted + 1); }
    using EventTools = std::array<uint8_t, 16>; // For each event, a bit for each tool.
    EventTools monitors { };
    std::array<unsigned, 8> toolVersions { };
    unsigned lastRestartVersion { 0 };
    int recursionLimit { 1000 };
    bool isInitialized { false };
    bool isInREPL { false };
    void* frameEvaluator { nullptr };
    bool evaluatorAllowsSpecialization { false };
    bool hasAskedForMemory { false }, wasRefusedMemory { false };
    Vector<HeapCell*> cellsToAskFor;
    bool hasTrackedOrigins { false };
    PyThread* threadRunningMain { nullptr };
    bool hasFilesystemCodec { false };
    unsigned handledSignalCount { 0 };
    bool wasInterrupted { false }; // KeyboardInterrupt was not handled.
    bool hasHandledInterrupt { false }, wasToldToExit { false };
    Vector<PyThread*> threads; // The first is the main thread, unless the VM is owned.
    uint64_t identOfMainThread { 0 };
    ssize startedThreadCount { 0 };
    size_t stackSizeOfThreads { 0 };
    PyThread* thread { nullptr };
    PyThread* finalizingThread { nullptr };
    uint64_t identOfFinalizingThread { 0 };
    struct GlobalLock;
    GlobalLock* globalLock { nullptr };
    unsigned interactiveSourceCount { 0 };
    uint64_t abcInvalidationCount { 0 };
    RecursiveMutex* importLock;
    RecursiveMutex* warningsLock;
    int importDepth { 0 };
    int64_t nestedImportTime { 0 };
    int64_t filtersVersion { 0 };
    uint64_t switchIntervalInMicroseconds { 5000 };
    struct Collections {
        struct Totals {
            ssize start, stop, collections, collected, uncollectable, candidates, heapSize;
            double duration;
        };
        std::span<Totals> of(int generation) { return generation ? std::span<Totals>(old[generation - 1]) : young; }
        Totals& last(int generation) { return of(generation)[counts[generation] % of(generation).size()]; }
        Totals young[11], old[2][3];
        size_t counts[3];
        unsigned version; // Odd during a change.
    } collections { };
    CallFrame* collectingFrame { nullptr };
    uint64_t collectingThread { 0 };
    uint64_t birthCount { JSValue::DoubleEncodeOffset }; // Passes for a value.
    void requestPendingWork(Work work = Events)
    {
        hasPendingWork |= work;
        vm.interruptPython();
    }
    FrameLayouts* frameLayouts { createFrameLayouts() };
    Vector<PreciseAllocation*> abandoned, leftToCollector;
    Vector<JSCell*> largeAndDead;
    size_t newlyAbandonedBytes { 0 };
    Butterfly* noItems { nullptr };
    WTF::BitSet<4096> mayHaveSpilled;
    std::shared_ptr<Tracer> tracerOfWorker { isInWorker ? newTracer() : nullptr };
    Box<bool> isWatchdogCancelled;
    struct Collector;
    Collector* collector { createCollector() };
    static Collector* createCollector();
    void destroyCollector();
    void destroyThreads();
    void destroyExtensions();
    template<typename Visitor> void visitCollector(Visitor&);
    template<typename Visitor> void visitThreads(Visitor&);
};

extern Runtime* mainRuntime;
inline bool isMainInterpreter() { return &rt() == mainRuntime && !rt().isInWorker; }
inline void makeCurrent(Runtime* runtime) { currentVM = (currentRuntime = runtime) ? &runtime->vm : nullptr; }
struct InRuntime {
    InRuntime(Runtime* runtime) { makeCurrent(runtime); }
    ~InRuntime() { makeCurrent(previous); }
    Runtime* previous { currentRuntime };
};
ALWAYS_INLINE JSGlobalObject* global() { return rt().global; }
ALWAYS_INLINE CoreTypes& ty() { return rt().types; }
#define NotImplemented (::JSC::Py::rt().notImplemented)
inline JSValue ellipsis() { return rt().ellipsis; }
inline PyTuple* emptyTuple() { return rt().emptyTuple; }
inline PyBytes* emptyBytes() { return rt().emptyBytes; }
inline JSString* emptyStr() { return jsEmptyString(vm()); }

// Native code has to note what it gets hold of and still needs after other code has run, unless something that it holds keeps referring to it.
void makeRoomInPool();
void settleSlow();
template<typename T> ALWAYS_INLINE T* noteNew(T* cell) // Moves a reference.
{
    if (pool.size == pool.capacity) [[unlikely]]
        makeRoomInPool();
    if constexpr (ASSERT_ENABLED)
        pool.cells[pool.capacity + pool.size] = static_cast<JSCell*>(__builtin_return_address(0)); // For the audit.
    pool.cells[pool.size++] = cell;
    return cell;
}
ALWAYS_INLINE JSValue noteOwned(JSValue value) { return isCounting(value) ? noteNew(value.asCell()) : value; }
ALWAYS_INLINE JSValue noted(JSValue value) { return isCounting(value) ? retain(value), noteNew(value.asCell()) : value; }
ALWAYS_INLINE bool hasWork() { return pool.work; }
ALWAYS_INLINE void settle() { hasWork() ? settleSlow() : void(); } // Runs the finalizers that are due.
void forget(JSValue);
void forgetOnce(JSValue);
// A reference for the caller, and none to what has been noted since.
ALWAYS_INLINE JSValue extractFromPool(JSValue result, unsigned size = pool.base)
{
    if (pool.size > size && JSValue(pool.cells[pool.size - 1]) == result)
        --pool.size;
    else
        retain(result);
    return drainPool(size), result;
}
#define OWN(...) ({ unsigned ownMark = ::JSC::Py::pool.size; ::JSC::Py::Owned { ::JSC::Py::extractFromPool(__VA_ARGS__, ownMark) }; })
struct PoolMark {
    void reset() { drainPool(size); }
    void resetFromStart() { pool.size > size ? resetFromStartSlow() : void(); }
    void resetFromStartSlow();
    ALWAYS_INLINE JSValue returning(JSValue result) { return noteOwned(extractFromPool(result, size)), settle(), result; } // From a native function, which is done with the rest.
    Maybe returning(Maybe result) { return returning(result.value_or(JSValue())), result; }
    template<typename T> T* returning(T* result) { return returning(JSValue(result)), result; }
    template<typename T> requires(std::is_arithmetic_v<T>) std::optional<T> returning(std::optional<T> result) { return reset(), settle(), result; }
    template<std::same_as<bool> T> bool returning(T result) { return reset(), settle(), result; }
    auto returning(auto holder) requires(requires { holder->object(); }) { return returning(holder ? holder->object() : JSValue()), holder; }
    void finish() { reset(), settle(); }
    unsigned size { pool.size };
};
#define TIDY(...) ::JSC::Py::PoolMark().returning(__VA_ARGS__) // Lets go of the intermediate results.
struct PoolScope : PoolMark {
    ~PoolScope() { reset(); }
};

#if CPU(X86_64)
#define SPILL_REGISTERS() asm volatile("" ::: "rbx", "r12", "r13", "r14", "r15")
#else
#define SPILL_REGISTERS() asm volatile("" ::: "x19", "x20", "x21", "x22", "x23", "x24", "x25", "x26", "x27", "x28")
#endif

// Where native code lets other code run.
struct Reentry {
    ALWAYS_INLINE Reentry()
    {
        settle();
        if (ASSERT_ENABLED && Options::auditPythonLifetimes())
            auditPool();
        rt().life.reentry = this;
        pool.base = pool.size;
        if (!previous && rt().checkpoint.address - std::bit_cast<uintptr_t>(this) > 16 * KB) [[unlikely]]
            rt().checkpoint.address = std::bit_cast<uintptr_t>(this), vm().recountPythonFrames();
    }
    ALWAYS_INLINE ~Reentry()
    {
        drainPool(), settle();
        rt().life.reentry = previous;
        pool.base = poolBase;
    }
    Reentry* previous { rt().life.reentry };
    unsigned poolBase { pool.base };
};
void settleFromOutside();
struct WorkLeftBehind {
    ALWAYS_INLINE WorkLeftBehind() { hasWork() ? settleFromOutside() : void(); }
};
struct [[maybe_unused]] GoingByResults {
#if ENABLE(EXCEPTION_SCOPE_VERIFICATION)
    GoingByResults(VM& vm = Py::vm()) : scope(Runtime::topExceptionScope(vm)), was(scope && std::exchange(scope->isBelowPython, true)) { }
    ~GoingByResults() { scope ? void(scope->isBelowPython = was) : void(); }
    ExceptionScope* scope;
    bool was;
#else
    GoingByResults() = default;
    GoingByResults(VM&) { }
#endif
};
struct EntryFromOutside : GoingByResults, WorkLeftBehind, Reentry { };
// To JavaScript, the embedder or the collector. All references are accounted for.
int& gilStateCountOf(PyThread*);
struct Departure {
    Departure() { rt().life.departure = this; }
    ~Departure() { rt().life.departure = previous; }
    static int attachments() { return rt().ensureCount + gilStateCountOf(rt().thread); }
    static const Departure* current() { return rt().life.departure && rt().life.departure->reentry == rt().life.reentry && rt().life.departure->attachmentCount == attachments() ? rt().life.departure : nullptr; }
    const Departure* previous { rt().life.departure };
    Reentry* reentry { rt().life.reentry };
    CallFrame* topCallFrame { reentry ? vm().topCallFrame : nullptr };
    EntryFrame* topEntryFrame { vm().topEntryFrame };
    int attachmentCount { attachments() };
};
void reenter(const ScopedLambda<void()>&);
void releaseArguments(CallFrame*);
JSValue afterPendingWork(Owned result);
ALWAYS_INLINE EncodedJSValue returnFromNative(CallFrame* callFrame, JSValue result)
{
    extractFromPool(result);
    if (int32_t owned = callFrame->uncheckedArgument(0).asInt32(); owned & ~Ownership::Callee)
        releaseArguments(callFrame);
    else if (owned)
        hasWork() ? releaseArguments(callFrame) : (release(callFrame->jsCallee()), callFrame->setArgument(0, jsNumber(0)));
    settle();
    if (rt().hasPendingWork.load(std::memory_order_relaxed) & Runtime::Events) [[unlikely]]
        result = afterPendingWork({ result });
    return JSValue::encode(result);
}

// Values made once per runtime.
// A slot is emptied at a step of the end of the interpreter, or once the modules and types of a file are garbage by then.
enum LastStep { EndOfModules, EndOfImports, EndOfMonitoring, EndOfCodecSearch, EndOfCodecCache, EndOfErrorHandlers, EndOfInterpreterDict, EndOfForkCallbacks, EndOfSyntaxTrees, EndOfExitCallbacks, EndOfGarbage, EndOfCollectorCallbacks, EndOfWarnings, numberOfEndings };
extern char endings[numberOfEndings];
[[maybe_unused]] static char thisFile;
Root<JSValue>& staticSlot(LazySlot&, const char* owner = nullptr);
void forEachOwnedSlot(const ScopedLambda<void(JSValue&, const char* owner)>&);
JSString* internIntoSlot(LazySlot&, const char*);
template<size_t size> struct Literal {
    constexpr Literal(const char (&text)[size]) { std::copy_n(text, size, characters); }
    char characters[size];
};
template<Literal> inline constinit LazySlot literalSlot;
template<Literal text> ALWAYS_INLINE JSString* internedLiteral()
{
    if (JSValue value = rt().statics[literalSlot<text>.index]) [[likely]]
        return static_cast<JSString*>(value.asCell());
    return internIntoSlot(literalSlot<text>, text.characters);
}
#define STR(text) ::JSC::Py::internedLiteral<text>()
#define ID(name) STR(#name)
#define LAZY_OF(owner, ...) ({ static constinit LazySlot lazySlot; JSValue lazyValue = rt().statics[lazySlot.index]; \
    if (!lazyValue) [[unlikely]] { PoolScope lazyScope; lazyValue = JSValue(__VA_ARGS__); staticSlot(lazySlot, owner) = lazyValue; } lazyValue; })
#define LAZY(...) LAZY_OF(nullptr, __VA_ARGS__)
#define STATE(...) LAZY_OF(&thisFile, __VA_ARGS__)
#define UNTIL(ending, ...) LAZY_OF(&endings[ending], __VA_ARGS__)
#define PY_STATIC(name, ...) static Root<JSValue>& name() { static constinit LazySlot slot; return staticSlot(slot __VA_OPT__(,) __VA_ARGS__); }
ALWAYS_INLINE PyType* typeFromSpec(TypeSpec& spec)
{
    if (JSValue value = rt().statics[spec.slot.index]) [[likely]]
        return static_cast<PyType*>(value.asCell());
    return PyType::create(spec);
}
#define TYPE(owner) typeFromSpec(owner##_spec)

} // namespace JSC::Py
