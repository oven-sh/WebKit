#include "config.h"
#include "PyCAPI.h"
#include "PyStaticCode.h"
#include "FunctionPrototype.h"
#include "HeapIterationScope.h"

#include "LLIntData.h"

#include "IsoHeapCellType.h"
#include "IsoSubspaceInlines.h"
#include "SimpleMarkingConstraint.h"

namespace JSC::Py {

constinit thread_local Runtime* currentRuntime;
constinit thread_local VM* currentVM;
Runtime* mainRuntime;
bool hasSeveralInterpreters;
Embedder embedder;

static std::atomic<unsigned> staticCount, subspaceCount;
static unsigned indexOf(LazySlot& slot, std::atomic<unsigned>& count)
{
    if (!slot.index) [[unlikely]]
        WTF::atomicCompareExchangeStrong(&slot.index, 0U, ++count);
    return slot.index;
}

char endings[numberOfEndings];
static const char* ownersOfSlots[Runtime::maxStatics];
Root<JSValue>& staticSlot(LazySlot& slot, const char* owner)
{
    RELEASE_ASSERT(indexOf(slot, staticCount) < Runtime::maxStatics);
    if (owner)
        ownersOfSlots[slot.index] = owner;
    return rt().statics[slot.index];
}
void forEachOwnedSlot(const ScopedLambda<void(JSValue&, const char*)>& function)
{
    for (unsigned i = 0; i <= staticCount; ++i)
        ownersOfSlots[i] && isCounting(rt().statics[i].get()) ? function(reinterpret_cast<JSValue&>(rt().statics[i]), ownersOfSlots[i]) : void();
}
JSString* internIntoSlot(LazySlot& slot, const char* text) { return as<JSString>(staticSlot(slot) = intern(text)); }

struct Runtime::Subspace {
    Subspace(const ClassInfo* info, unsigned size, uint8_t numberOfPreciseCells)
        : cellType(NeedsDestruction, info->methodTable.destroy)
        , server(info->className, Py::vm().heap, cellType, size, numberOfPreciseCells)
    {
    }
    IsoHeapCellType cellType;
    IsoSubspace server;
    GCClient::IsoSubspace client { server };
};

GCClient::IsoSubspace* isoSubspace(LazySlot& slot, const ClassInfo* info)
{
    auto& subspaces = rt().subspaces;
    if (indexOf(slot, subspaceCount) >= subspaces.size()) [[unlikely]]
        subspaces.grow(slot.index + 1);
    if (!subspaces[slot.index]) [[unlikely]]
        subspaces[slot.index] = std::make_unique<Runtime::Subspace>(info, info->staticClassSize, +JSCell::numberOfLowerTierPreciseCells);
    return &subspaces[slot.index]->client;
}
GCClient::IsoSubspace* isoSubspace(const ClassInfo* info, unsigned size) { return &rt().subspacesBySize.ensure({ info, size }, [&] { return std::make_unique<Runtime::Subspace>(info, size, 0); }).iterator->value->client; }

std::span<JSValue> Runtime::roots() { return { reinterpret_cast<JSValue*>(&global), reinterpret_cast<JSValue*>(statics + staticCount + 1) }; }
template<typename Visitor> void Runtime::visit(Visitor& visitor)
{
    visitor.appendUnbarriered(termination);
    SetRootMarkReasonScope rootScope(visitor, RootMarkReason::StrongHandles);
    hidingEdges(visitor, [&] {
        for (auto values : { roots(), threadRoots() })
            visitor.appendValues(reinterpret_cast<WriteBarrier<Unknown>*>(values.data()), values.size());
        life.forEachCounted([&](JSCell* cell) { visitor.appendUnbarriered(cell); });
        for (JSCell* cell : leaked)
            visitor.appendUnbarriered(cell);
        visitThreads(visitor);
        visitExtensions(visitor);
    });
    if (noItems)
        visitor.markAuxiliary(noItems->base(0, 0));
    for (auto& [string, expansion] : expandedStrings)
        string ? visitor.markAuxiliary(expansion.memory) : void();
    for (auto& displaced : std::span(displacedStrings).first(1 + !stringsToRelease.isEmpty())) {
        for (auto& expansion : displaced.values())
            visitor.markAuxiliary(expansion.memory);
    }
    for (auto& string : growingStrings.values())
        string.expansion.empty() ? void() : visitor.markAuxiliary(string.expansion.data());
    visitor.appendValues(reinterpret_cast<WriteBarrier<Unknown>*>(vm.pythonWords) + static_cast<int>(firstKnownCallee), static_cast<int>(Word::Count) - static_cast<int>(firstKnownCallee));
    visitCollector(visitor);
}

template void Runtime::visit(AbstractSlotVisitor&);

Runtime::~Runtime()
{
    destroyCollector(), destroyThreads(), destroyExtensions();
    isSubinterpreter ? root->deref() : void();
    delete frameLayouts, delete importLock, delete warningsLock;
}

void didShutDownHeap(VM& vm)
{
    Runtime* runtime = vm.pythonRuntime;
    if (runtime->isStopping = false; !runtime->ownsVM)
        unregisterInterpreter(runtime), deleteThread(runtime->thread), fastFree(pool.firstToRelease), fastFree(std::exchange(pool, { }).cells);
    if (makeCurrent(nullptr); runtime != mainRuntime && !runtime->useCount)
        delete runtime;
}

Runtime::Runtime(JSGlobalObject* global, Config&& initialConfig, bool ownsVM)
    : vm(global->vm())
    , config(WTF::move(initialConfig))
    , ownsVM(ownsVM)
    , isSubinterpreter(ownsVM && mainRuntime)
    , isInWorker(!ownsVM && !WTF::isMainThread())
    , root(isSubinterpreter ? (currentRuntime ?: mainRuntime)->root : this)
    , global(global)
    , reproducibleHashes((hashSeed = config.hashSeed >> 32) ? 0 : 4096)
    , importLock(new RecursiveMutex)
    , warningsLock(new RecursiveMutex)
{
    for (uint32_t state = config.hashSeed; uint8_t& byte : asMutableByteSpan(sipHashKey))
        byte = config.hashSeed ? (state = state * 214013 + 2531011) >> 16 : 0;
    Gigacage::disablePrimitiveGigacage();
    DeferGC deferGC(vm);
    vm.heap.preventCollection();
    makeCurrent(vm.pythonRuntime = this);
    vm.pythonOperations = operationTable();
    vm.interruptPython();
    isSubinterpreter ? root->ref(), void(vm.ensureTerminationException()) : void();
    HeapIterationScope { vm.heap }; // Tells of the blocks in use.
    vm.heap.addMarkingConstraint(makeUnique<SimpleMarkingConstraint>("Py"_s, "Python runtime"_s, MAKE_MARKING_CONSTRAINT_EXECUTOR_PAIR(([this](auto& visitor) { visit(visitor); })), ConstraintVolatility::GreyedByExecution));
    vm.heap.allowCollection();
    initializeThreads();
    registerInterpreter(this);
    dictSymbol = Symbol::create(vm, PrivateSymbolImpl::create(*String("__dict__"_s).impl()));
    dictKey = &dictSymbol->uid();
    callSlotExecutable = vm.getHostFunction(callThroughSlot, ImplementationVisibility::Public, callThroughSlot, 0, emptyString());
    builtinExecutable = vm.getHostFunction(callBuiltin, ImplementationVisibility::Public, callHostFunctionAsConstructor, 0, emptyString());
    for (auto [executable, trampoline] : { std::pair { &methodExecutable, py_method_call_trampoline }, { &typeExecutable, py_type_call_trampoline } }) {
        *executable = NativeExecutable::create(vm, adoptRef(*new NativeJITCode(LLInt::getCodeRef<JSEntryPtrTag>(trampoline), JITType::HostCallThunk, NoIntrinsic)), toTagged(callThroughSlot),
            builtinExecutable->generatedJITCodeForConstruct(), toTagged(callThroughSlot), ImplementationVisibility::Public, 0, emptyString());
    }
    typeStructure = Structure::create(vm, global, global->functionPrototype(), TypeInfo(PyCallableType, JSView::structureFlags), PyType::info());
    typeStructure->setMayBePrototype(true);
    tupleStructure = Structure::create(vm, global, global->arrayPrototype(), TypeInfo(PyTupleType, PyTuple::structureFlags), PyTuple::info(), PyTuple::initialIndexingType);
    noItems = Butterfly::create(vm, nullptr, 0, 0, true, IndexingHeader(), 0);
    neverCount(emptyTuple = PyTuple::create(nullptr, 0));
#define CREATE(name) types.name = TYPE(name);
    FOR_EACH_PY_CORE_TYPE(CREATE)
#undef CREATE
    types.object->metatype = types.type->metatype = types.type;
    tupleStructure->setPythonType(vm, types.tuple);
    tupleStructure->setDidPreventExtensions(true);
    types.tuple->structureIfMade = tupleStructure;
    vm.pythonListStructure = listStructure->id();
    dictStructure = types.dict->instanceStructure();
    neverCount(noCells = newDict());
    notImplemented = bindToSymbol(immortal(types.NotImplementedType->allocate()), NotImplementedSymbol);
    ellipsis = bindToSymbol(immortal(types.ellipsis->allocate()), EllipsisSymbol);
    emptyBytes = allocateAs<PyBytes>(types.bytes);
    neverCount(spentList = newList());
    modules = newDict();
    discardOptimizedCode();
    initializeWords();
    retain(types.ExceptionGroup = newExceptionType("builtins.ExceptionGroup", tupleOf(types.BaseExceptionGroup, types.Exception)));
}

} // namespace JSC::Py
