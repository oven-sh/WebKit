/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "ExposureCensus.h"

#if ENABLE(JIT)

#include "AbstractSlotVisitorInlines.h"
#include "BytecodeStructs.h"
#include "CCallHelpers.h"
#include "CodeBlock.h"
#include "ExposureSimulation.h"
#include "JSArrayIterator.h"
#include "JSCInlines.h"
#include "JSLexicalEnvironment.h"
#include "VMGroup.h"
#include <wtf/ListDump.h>
#include <wtf/OSAllocator.h>

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC::ExposureCensus {

enum Kind : uint8_t { Named, Element, TypedElement, Variable, Collection, numberOfKinds };

enum Candidate : uint8_t {
    Local,
    LocalOrUnchanged,
    LocalOrUnchangedField,
    WithLazyVariables,
    NoForeignWriteToStructure,
    OwnWithoutForeignWrite,
    LastUser,
    numberOfCandidates
};

enum Reach : uint8_t { Eager, Lazy };
enum Event : uint8_t { Published, PublishedLazily, FirstChange, FirstChangeLazily, FoundUnpublished, FirstForeignWrite, Handover, LockOfLocal, LockOfUnchanged, LockOfChanged, LockOfOwn, numberOfEvents };

// Of a cell or a variable.
struct State {
    static constexpr uint8_t allRead = 254;
    static constexpr uint8_t contended = 255;

    bool isExposed[2];
    bool hasChanged[2];
    bool hasForeignWrite;
    uint8_t firstUser;
    uint8_t lastUser;
    uint8_t handovers : 4;
    uint8_t stores : 4;
};
static_assert(sizeof(State) == 8);

struct Counts {
    uint64_t all;
    uint64_t failed[numberOfCandidates];
    const State* firstObject;
    bool hasOtherObjects;
    Kind kind;
    bool writes;
};

static constexpr unsigned maxSites = 1 << 21;
static constexpr unsigned maxVMs = 128;

struct Totals {
    uint64_t events[numberOfEvents];
    Counts sites[maxSites];
};

struct Site {
    const void* function;
    String name;
};

static Lock s_lock;
static std::atomic<State*> s_states[1 << 17];
static Totals* s_totals[maxVMs];
static bool s_changedFields[1 << 24];
static bool s_structuresWithForeignWrite[1 << 24];
static bool s_hasStarted;

static Vector<Site>& sites()
{
    static NeverDestroyed<Vector<Site>> sites;
    return sites;
}

static State& stateOf(const void* pointer)
{
    auto address = std::bit_cast<uintptr_t>(pointer);
    auto& table = s_states[address >> 30];
    if (!table.load()) {
        Locker locker { s_lock };
        if (!table.load())
            table = static_cast<State*>(OSAllocator::reserveAndCommit(GB));
    }
    return table.load()[(address & (GB - 1)) / 8];
}

struct AllocationSite {
    bool hasGivenUp() const { return published >= 1000 && published >= allocated / 4; }

    uint64_t allocated;
    uint64_t published;
};

// No variable is in the second word of a cell.
static AllocationSite*& siteOf(JSCell* cell) { return *std::bit_cast<AllocationSite**>(&stateOf(cell + 1)); }

static unsigned hashOf(const void* shape, const void* name = nullptr)
{
    return (std::bit_cast<uintptr_t>(shape) * 0x9e3779b97f4a7c15 ^ std::bit_cast<uintptr_t>(name)) * 0xc2b2ae3d27d4eb4f >> 40;
}

static uint8_t numberOf(VM& vm) { return vm.groupMember()->index() + 1; }

class Publisher final : public AbstractSlotVisitor {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(Publisher);
public:
    Publisher(VM& vm, ConcurrentPtrHashSet& roots)
        : AbstractSlotVisitor(vm.heap.collector(), "Census"_s, roots)
    {
    }

    size_t publish(JSCell* root, Reach reach)
    {
        m_reach = reach;
        size_t count = 0;
        appendUnbarriered(root);
        while (!m_pending.isEmpty()) {
            JSCell* cell = m_pending.takeLast();
            count += cell->isObject();
            if (AllocationSite* site = siteOf(cell); site && reach == Eager)
                site->published++;
            if (cell->type() == StructureType)
                AbstractSlotVisitor::appendUnbarriered(uncheckedDowncast<Structure>(cell)->hasMonoProto() ? uncheckedDowncast<Structure>(cell)->storedPrototype() : jsNull());
            else if (reach == Eager || !cell->inherits<JSScope>())
                cell->methodTable()->visitChildren(cell, *this);
        }
        return count;
    }

    void appendUnbarriered(JSCell* cell) final
    {
        if (!cell || cell->isString() || stateOf(cell).isExposed[m_reach])
            return;
        stateOf(cell).isExposed[m_reach] = true;
        if (cell->isObject() || !(cell->inherits<ExecutableBase>() || cell->inherits<CodeBlock>() || cell->inherits<SymbolTable>() || cell->inherits<UnlinkedCodeBlock>() || cell->inherits<UnlinkedFunctionExecutable>()))
            m_pending.append(cell);
    }

    void appendHiddenUnbarriered(JSCell* cell) final { appendUnbarriered(cell); }
    void markAuxiliary(const void*) final { }
    bool isFirstVisit() const final { return false; }
    bool isMarked(const void*) const final { return true; }
    bool isMarked(MarkedBlock&, HeapCell*) const final { return true; }
    bool isMarked(PreciseAllocation&, HeapCell*) const final { return true; }
    bool mutatorsAreStopped() const final { return false; }
    void didRace(const VisitRaceKey&) final { }
    void reportExtraMemoryVisited(size_t) final { }
#if ENABLE(RESOURCE_USAGE)
    void reportExternalMemoryVisited(size_t) final { }
#endif
    void append(const ConservativeRoots&) final { }
    void visitAsConstraint(const JSCell*) final { }
    void addParallelConstraintTask(RefPtr<SharedTask<void(AbstractSlotVisitor&)>>) final { }
    void addParallelConstraintTask(RefPtr<SharedTask<void(SlotVisitor&)>>) final { }

private:
    Vector<JSCell*> m_pending;
    Reach m_reach { Eager };
};

class Access {
public:
    Access(CallFrame* frame, unsigned site)
        : m_frame(frame)
        , m_codeBlock(frame->codeBlock())
        , m_vm(*VMGroup::currentVM())
        , m_me(numberOf(m_vm))
        , m_site(site)
    {
        if (!s_totals[m_me])
            s_totals[m_me] = static_cast<Totals*>(OSAllocator::reserveAndCommit(roundUpToMultipleOf<MB>(sizeof(Totals))));
    }

    void count(const JSInstruction* instruction)
    {
        switch (instruction->opcodeID()) {
#define CASE(Op, ...) \
        case Op::opcodeID: { \
            auto op = instruction->as<Op>(); \
            return __VA_ARGS__; \
        }
#define FOR_EACH_ACCESS(macro) \
        macro(OpGetById, object(get(op.m_base), name(op.m_property))) \
        macro(OpGetByIdDirect, object(get(op.m_base), name(op.m_property))) \
        macro(OpInById, object(get(op.m_base), name(op.m_property))) \
        macro(OpGetLength, object(get(op.m_base), nullptr)) \
        macro(OpSpread, object(get(op.m_argument), nullptr)) \
        macro(OpGetByVal, object(get(op.m_base), key(op.m_property))) \
        macro(OpInByVal, object(get(op.m_base), key(op.m_property))) \
        macro(OpGetPrivateName, object(get(op.m_base), key(op.m_property))) \
        macro(OpEnumeratorGetByVal, object(get(op.m_base), key(op.m_propertyName))) \
        macro(OpIteratorNext, object(get(op.m_iterable), nullptr)) \
        macro(OpGetInternalField, object(get(op.m_base), nullptr)) \
        macro(OpPutById, object(get(op.m_base), name(op.m_property), get(op.m_value))) \
        macro(OpPutByVal, object(get(op.m_base), key(op.m_property), get(op.m_value))) \
        macro(OpPutByValDirect, object(get(op.m_base), key(op.m_property), get(op.m_value))) \
        macro(OpPutPrivateName, object(get(op.m_base), key(op.m_property), get(op.m_value))) \
        macro(OpEnumeratorPutByVal, object(get(op.m_base), key(op.m_propertyName), get(op.m_value))) \
        macro(OpPutInternalField, object(get(op.m_base), nullptr, get(op.m_value))) \
        macro(OpDelById, object(get(op.m_base), name(op.m_property), jsUndefined())) \
        macro(OpDelByVal, object(get(op.m_base), key(op.m_property), jsUndefined())) \
        macro(OpGetFromScope, variable(op, JSValue())) \
        macro(OpPutToScope, variable(op, get(op.m_value) ? get(op.m_value) : jsUndefined())) \
        macro(OpCall, call(op)) \
        macro(OpCallIgnoreResult, call(op)) \
        macro(OpTailCall, call(op)) \
        macro(OpConstruct, construct(op))
        FOR_EACH_ACCESS(CASE)
#undef CASE
        default:
            RELEASE_ASSERT_NOT_REACHED();
        }
    }

    // What is born exposed cannot tell its first stores from changes.
    void didAllocate(AllocationSite& site, VirtualRegister result)
    {
        JSValue value = get(result);
        if (!s_hasStarted || !value.isObject())
            return;
        if (!site.hasGivenUp()) {
            site.allocated++;
            siteOf(value.asCell()) = &site;
            return;
        }
        publish(value, Eager);
        s_totals[m_me]->events[Published]--;
        stateOf(value.asCell()).hasChanged[Eager] = true;
    }

private:
    JSValue get(VirtualRegister operand) { return operand.isConstant() ? m_codeBlock->getConstant(operand) : m_frame->uncheckedR(operand).jsValue(); }
    JSValue argument(auto& op, unsigned index) { return index < op.m_argc ? get(virtualRegisterForArgumentIncludingThis(index, -static_cast<int>(op.m_argv))) : jsUndefined(); }
    UniquedStringImpl* name(unsigned index) { return m_codeBlock->identifier(index).impl(); }
    UniquedStringImpl* key(VirtualRegister operand) { return key(get(operand)); }
    UniquedStringImpl* key(JSValue value)
    {
        if (value.isSymbol())
            return &asSymbol(value)->uid();
        if (!value.isString())
            return nullptr;
        auto* impl = asString(value)->tryGetValueImpl();
        return impl && impl->isAtom() ? static_cast<AtomStringImpl*>(const_cast<StringImpl*>(impl)) : Identifiers::emptyIdentifier().impl();
    }

    void note(unsigned event, size_t count = 1) { s_totals[m_me]->events[event] += count; }

    void publish(JSValue value, Reach reach)
    {
        if (!value || !value.isObject() || stateOf(value.asCell()).isExposed[reach])
            return;
        static Publisher* publishers[maxVMs];
        if (!publishers[m_me])
            publishers[m_me] = new Publisher(m_vm, *new ConcurrentPtrHashSet);
        size_t count = publishers[m_me]->publish(value.asCell(), reach);
        if (s_hasStarted)
            note(Published + static_cast<unsigned>(reach), count);
    }

    void didStore(State& state, JSValue value)
    {
        for (Reach reach : { Eager, Lazy }) {
            if (!state.isExposed[reach])
                continue;
            publish(value, reach);
            if (!state.hasChanged[reach]) {
                state.hasChanged[reach] = true;
                note(FirstChange + static_cast<unsigned>(reach));
            }
        }
    }

    // Without a shape, each candidate goes by the object.
    void record(Kind kind, State& state, uint8_t owner, const void* shape, const void* name, JSValue stored)
    {
        bool writes = !!stored;
        auto set = [](bool& flag) { return !flag && (flag = true); };
        if (writes) {
            didStore(state, stored);
            if (state.isExposed[Eager] && shape)
                set(s_changedFields[hashOf(shape, name)]);
            if (owner != m_me) {
                note(FirstForeignWrite, set(state.hasForeignWrite));
                if (shape)
                    set(s_structuresWithForeignWrite[hashOf(shape, kind == Variable ? name : nullptr)]);
            }
        }

        if (state.lastUser != m_me && state.lastUser != State::contended && (writes || state.lastUser != State::allRead)) {
            bool changesHands = state.lastUser || (owner != m_me && owner != 1);
            note(Handover, changesHands);
            if (changesHands && ++state.handovers >= 4)
                state.lastUser = State::contended;
            else
                state.lastUser = writes || (!state.lastUser && owner == m_me) ? m_me : State::allRead;
        }

        Counts& counts = s_totals[m_me]->sites[m_site];
        counts.kind = kind;
        counts.writes = writes;
        counts.all++;
        counts.failed[Local] += state.isExposed[Eager];
        counts.failed[LocalOrUnchanged] += state.hasChanged[Eager];
        counts.failed[LocalOrUnchangedField] += shape && !writes ? s_changedFields[hashOf(shape, name)] || s_changedFields[hashOf(shape)] : state.hasChanged[Eager];
        counts.failed[WithLazyVariables] += state.hasChanged[Lazy];
        counts.failed[NoForeignWriteToStructure] += shape ? s_structuresWithForeignWrite[hashOf(shape, kind == Variable ? name : nullptr)] : state.hasForeignWrite;
        if (!counts.firstObject)
            counts.firstObject = &state;
        counts.hasOtherObjects |= counts.firstObject != &state;
        bool mayBeFolded = (kind == Named || kind == Variable) && !counts.hasOtherObjects && !state.hasChanged[Eager];
        counts.failed[OwnWithoutForeignWrite] += !mayBeFolded && (owner != m_me || state.hasForeignWrite);
        counts.failed[LastUser] += state.lastUser == State::contended;
    }

    // C++ hands objects over too, such as the result of a Thread.
    uint8_t ownerOf(JSCell* cell)
    {
        uint8_t owner = numberOf(cell->owningVM());
        if (owner != m_me) {
            note(FoundUnpublished, !stateOf(cell).isExposed[Eager]);
            publish(cell, Eager);
            publish(cell, Lazy);
        }
        return owner;
    }

    void object(JSValue base, UniquedStringImpl* name, JSValue stored = { })
    {
        if (!s_hasStarted || !base || !base.isObject())
            return;
        JSObject* object = asObject(base);
        State& state = stateOf(object);
        uint8_t owner = ownerOf(object);
        if (!name) {
            Kind kind = isTypedView(object->type()) ? TypedElement : hasIndexedProperties(object->indexingType()) || object->type() == FinalObjectType ? Element : Collection;
            return record(kind, state, owner, nullptr, nullptr, stored);
        }
        Structure* structure = object->structureID().decontaminate().decode();
        if (stored && isJSArray(object) && PropertyName(name) == Identifiers::lengthAtom())
            return record(Element, state, owner, nullptr, nullptr, stored);
        if (stored && state.isExposed[Eager] && !s_changedFields[hashOf(structure, name)] && !s_changedFields[hashOf(structure)] && !isValidOffset(structure->getConcurrently(name)))
            name = nullptr;
        record(Named, state, owner, structure, name, stored);
    }

    void variable(auto& op, JSValue stored)
    {
        auto& metadata = op.metadata(m_codeBlock);
        JSCell* scope = get(op.m_scope).asCell();
        const void* shape = scope;
        WriteBarrierBase<Unknown>* slot = nullptr;
        bool isSingleton = true;
        switch (metadata.m_getPutInfo.resolveType()) {
        case GlobalVar:
        case GlobalLexicalVar:
        case GlobalVarWithVarInjectionChecks:
        case GlobalLexicalVarWithVarInjectionChecks:
            slot = std::bit_cast<WriteBarrierBase<Unknown>*>(static_cast<uintptr_t>(metadata.m_operand));
            break;
        case ClosureVar:
        case ResolvedClosureVar:
        case LazyClosureVar:
        case ClosureVarWithVarInjectionChecks: {
            auto* environment = uncheckedDowncast<JSLexicalEnvironment>(scope);
            slot = environment->variables() + metadata.m_operand;
            shape = environment->symbolTable();
            isSingleton = environment->symbolTable()->singleton().isStillValid();
            break;
        }
        default:
            break;
        }
        State& state = slot ? stateOf(slot) : stateOf(name(op.m_var));
        if (stored && !stored.isUndefined() && state.stores < 2)
            state.stores++;
        if (!s_hasStarted)
            return;

        uint8_t owner = ownerOf(scope);
        if (!state.isExposed[Eager] && stateOf(scope).isExposed[Eager])
            state.isExposed[Eager] = true;
        if (!state.firstUser)
            state.firstUser = m_me;
        else if (state.firstUser != m_me && !state.isExposed[Lazy]) {
            state.isExposed[Lazy] = true;
            if (slot)
                publish(slot->get(), Lazy);
        }
        // The DFG folds these.
        if (isSingleton && state.stores < 2 && !stored)
            return;
        record(Variable, state, isSingleton ? state.firstUser : owner, shape, slot ? std::bit_cast<void*>(static_cast<uintptr_t>(metadata.m_operand) + 1) : name(op.m_var), stored);
    }

    void call(auto& op)
    {
        auto* function = dynamicDowncast<JSFunction>(get(op.m_callee));
        JSValue receiver = argument(op, 0);
        if (!s_hasStarted || !function || !function->isHostFunction() || !receiver.isObject())
            return;
        const String& name = uncheckedDowncast<NativeExecutable>(function->executable())->name();
        auto isOneOf = [&](std::initializer_list<ASCIILiteral> names) { return std::ranges::any_of(names, [&](ASCIILiteral other) { return name == other; }); };
        JSType type = receiver.asCell()->type();
        bool isWeak = type == JSWeakMapType || type == JSWeakSetType;
        if (type == ArrayType || type == DerivedArrayType || type == JSMapType || type == JSSetType || isWeak || isTypedView(type)) {
            if (!isOneOf({ "push"_s, "pop"_s, "set"_s, "add"_s, "shift"_s, "unshift"_s, "splice"_s, "sort"_s, "reverse"_s, "fill"_s, "delete"_s, "clear"_s, "copyWithin"_s, "getOrInsert"_s, "getOrInsertComputed"_s }))
                return object(receiver, nullptr);
            object(receiver, nullptr, jsUndefined());
            for (Reach reach : { Eager, Lazy }) {
                if (!stateOf(receiver.asCell()).isExposed[reach] || (isWeak && !(argument(op, 1).isCell() && stateOf(argument(op, 1).asCell()).isExposed[reach])))
                    continue;
                for (unsigned index = 1; index < op.m_argc; ++index)
                    publish(argument(op, index), reach);
            }
        } else if (receiver.asCell()->classInfo()->className == "Atomics"_s && !isOneOf({ "load"_s, "wait"_s, "notify"_s }))
            object(argument(op, 1), key(argument(op, 2)), argument(op, op.m_argc - 1));
    }

    void construct(auto& op)
    {
        auto* function = dynamicDowncast<InternalFunction>(get(op.m_callee));
        auto* host = dynamicDowncast<JSFunction>(get(op.m_callee));
        if (function ? function->name() != "Thread"_s : !host || !host->isHostFunction() || host->name(m_vm) != "Thread"_s)
            return;
        for (Reach reach : { Eager, Lazy }) {
            publish(m_codeBlock->globalObject(), reach);
            for (unsigned index = 1; index < op.m_argc; ++index)
                publish(argument(op, index), reach);
        }
        s_hasStarted = true;
    }

    CallFrame* m_frame;
    CodeBlock* m_codeBlock;
    VM& m_vm;
    uint8_t m_me;
    unsigned m_site;
};

static void SYSV_ABI countAccess(CallFrame* frame, const JSInstruction* instruction, unsigned site)
{
    Access(frame, site).count(instruction);
}

static void SYSV_ABI countAllocation(CallFrame* frame, AllocationSite* site, int result)
{
    Access(frame, 0).didAllocate(*site, VirtualRegister(result));
}

static void emitCall(CCallHelpers& jit, auto function, const void* pointer, int32_t number)
{
    jit.move(GPRInfo::callFrameRegister, GPRInfo::argumentGPR0);
    jit.move(CCallHelpers::TrustedImmPtr(pointer), GPRInfo::argumentGPR1);
    jit.move(CCallHelpers::TrustedImm32(number), GPRInfo::argumentGPR2);
    jit.move(CCallHelpers::TrustedImmPtr(tagCFunction<OperationPtrTag>(function)), GPRInfo::nonArgGPR0);
    jit.call(GPRInfo::nonArgGPR0, OperationPtrTag);
}

void emitCountBehind(CCallHelpers& jit, const JSInstruction* instruction)
{
    if (!simulates(ExposureSimulation::SitesGiveUp))
        return;
    switch (instruction->opcodeID()) {
#define CASE(Op) \
    case Op::opcodeID: \
        return emitCall(jit, countAllocation, fastZeroedMalloc(sizeof(AllocationSite)), instruction->as<Op>().m_dst.offset());
    CASE(OpNewObject)
    CASE(OpCreateThis)
    CASE(OpNewArray)
    CASE(OpNewArrayBuffer)
    CASE(OpNewArrayWithSize)
#undef CASE
    default:
        return;
    }
}

void countLock(JSCell* cell)
{
    VM* vm = VMGroup::currentVM();
    Totals* totals = vm && s_hasStarted ? s_totals[numberOf(*vm)] : nullptr;
    if (!totals)
        return;
    State& state = stateOf(cell);
    bool isOwn = &cell->owningVM() == vm;
    totals->events[state.hasChanged[Eager] ? LockOfChanged : state.isExposed[Eager] || !isOwn ? LockOfUnchanged : LockOfLocal]++;
    totals->events[LockOfOwn] += isOwn;
}

static void report()
{
    Locker locker { s_lock };
    for (Totals* totals : s_totals) {
        if (totals)
            dataLogLn("EVENTS ", listDump(std::span { totals->events }, " "_s));
    }
    for (unsigned index = 0; index < sites().size(); ++index) {
        Counts sum { };
        for (Totals* totals : s_totals) {
            if (!totals || !totals->sites[index].all)
                continue;
            Counts& counts = totals->sites[index];
            sum.all += counts.all;
            sum.kind = counts.kind;
            sum.writes = counts.writes;
            for (unsigned candidate = 0; candidate < numberOfCandidates; ++candidate)
                sum.failed[candidate] += counts.failed[candidate];
        }
        if (sum.all)
            dataLogLn("SITE ", RawPointer(sites()[index].function), " ", static_cast<unsigned>(sum.kind), " ", static_cast<unsigned>(sum.writes), " ", sum.all, " ", listDump(std::span { sum.failed }, " "_s), " ", sites()[index].name);
    }
}

void emitCount(CCallHelpers& jit, CodeBlock* codeBlock, const JSInstruction* instruction, unsigned bytecodeOffset)
{
    switch (instruction->opcodeID()) {
#define CASE(Op, ...) case Op::opcodeID:
    FOR_EACH_ACCESS(CASE)
#undef CASE
        break;
    default:
        return;
    }

    String name = toString(codeBlock->inferredNameWithHash(), "@", bytecodeOffset, ":", instruction->name());
    Locker locker { s_lock };
    if (sites().isEmpty())
        atexit(report);
    static NeverDestroyed<HashMap<const JSInstruction*, unsigned>> numbers;
    auto entry = numbers->add(instruction, sites().size());
    if (entry.isNewEntry)
        sites().append({ codeBlock->unlinkedCodeBlock(), WTF::move(name) });
    RELEASE_ASSERT(sites().size() <= maxSites);
    emitCall(jit, countAccess, instruction, entry.iterator->value);
}

} // namespace JSC::ExposureCensus

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END

#endif // ENABLE(JIT)
