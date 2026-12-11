/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTWalkSharing.h"

#if ENABLE(AOT)

#include "AOTBuiltinIDs.h"
#include "AOTBuiltinTypes.h"
#include "AOTDeclaredFunctionsInScopes.h"
#include "AOTFacts.h"
#include "AOTIRProgram.h"
#include "AOTLinkTables.h"
#include "AOTOpcodeSets.h"
#include "AOTPlan.h"
#include "AOTSharedFields.h"
#include "AOTSweep.h"
#include <algorithm>
#include <ranges>
#include <wtf/DataLog.h>
#include <wtf/HashMap.h>
#include <wtf/HashSet.h>

namespace JSC { namespace AOT { namespace Typed {

static constexpr bool logsFaultsOfSharedAccesses = false;

static constexpr AbstractHeapSet heapsOfSharedVariables { AbstractHeap::ModuleVariables, AbstractHeap::EnvironmentFields };
static constexpr AbstractHeapSet heapsOfSharedShapes { AbstractHeap::ShapeWords, AbstractHeap::OrderWords, AbstractHeap::PrototypeLinks };
static constexpr AbstractHeapSet heapsOfSharedProperties = heapsOfSharedShapes | AbstractHeapSet { AbstractHeap::ObjectFields, AbstractHeap::NamedProperties };
static constexpr AbstractHeapSet heapsOfSharedLists { AbstractHeap::Elements, AbstractHeap::ArrayStorage, AbstractHeap::ArrayLengths, AbstractHeap::ArrayCapacity, AbstractHeap::LoweredArrayLengths };
static constexpr AbstractHeapSet heapsOfSharedBuiltins { AbstractHeap::CollectionStorage, AbstractHeap::CollectionEntries, AbstractHeap::InternalFields, AbstractHeap::RegExpState, AbstractHeap::PromiseState };
static constexpr AbstractHeapSet heapsOfSharedObjects = heapsOfSharedProperties | heapsOfSharedLists | heapsOfSharedBuiltins;

static constexpr OpcodeSet accessesOfSharedModuleVariables { Opcode::GetModuleVariable, Opcode::PutModuleVariable };
static constexpr OpcodeSet accessesOfSharedEnvironments { Opcode::GetEnvironmentField, Opcode::PutEnvironmentField };
static constexpr OpcodeSet accessesOfSharedVariables = accessesOfSharedModuleVariables | accessesOfSharedEnvironments;
static constexpr OpcodeSet accessesOfSharedNames { Opcode::PropGet, Opcode::PropSet, Opcode::PropDefine, Opcode::PropHas, Opcode::PropDelete };
static constexpr OpcodeSet accessesOfSharedPrivateNames { Opcode::PrivateGet, Opcode::PrivateSet, Opcode::PrivateDefine, Opcode::PrivateHas };
static constexpr OpcodeSet accessesOfOneSharedObject = accessesOfSharedNames | accessesOfSharedPrivateNames | accessesUnderComputedKeys;
static constexpr OpcodeSet accessesOfOneSharedPlace = accessesOfOneSharedObject | accessesOfSharedVariables;

// A shared access asks these for itself, so the loop around need not count as writing what they read. That would keep
// the same tests of every other object in the loop.
static constexpr OpcodeSet testsOfSharedShapes {
    Opcode::ShapeTest, Opcode::HasNoExtraProperties, Opcode::HasNoFieldOutsideSlot, Opcode::IsNotFrozen, Opcode::HasLayoutPrototype, Opcode::IsPristine, Opcode::PassesStoresAbove,
    Opcode::IsPlainInstanceOf,
};

// An object keeps its layout, a callee answers for itself, the end of a birth goes by the layout, and what dies has never escaped.
static bool isNeverSharedAccess(const Draft& draft)
{
    static constexpr OpcodeSet opcodes { Opcode::CallDirect, Opcode::FinishBirth, Opcode::TryFinishBirth, Opcode::ReleaseArray, Opcode::EndCellLifetime, Opcode::CheckSharing };
    return opcodes.contains(draft.opcode) || (draft.opcode == Opcode::ShapeTest && !draft.rejectsMarkedObjects());
}

// An operation of the input, or the head of a loop. Zero is neither.
using SharingSite = uint64_t;
static constexpr SharingSite sharingSiteIsLoop = 1u << 31;
static SharingSite sharingSiteOf(FunctionID function, ValueID operation) { return (function.index() + 1ull) << 32 | operation.index(); }
static SharingSite sharingSiteOf(FunctionID function, BlockID head) { return (function.index() + 1ull) << 32 | sharingSiteIsLoop | head.index(); }

static constexpr uint64_t sharingKeyOfVariables = 1;
static uint64_t sharingKeyOfCell(ValueID cell) { return cell.index() + 2ull; }

// Each holds together with those before it.
enum class SharingRestraint : uint8_t {
    None,
    TakenAsShared,
    WithoutGuesses, // A loop is built once.
    AsWritten, // A loop is taken to do anything.
};

struct SharingLedger {
    WTF_DEPRECATED_MAKE_STRUCT_FAST_ALLOCATED(SharingLedger);

    struct Entry {
        enum class Kind : uint8_t {
            SharedInput, // A shared operation of the input was passed.
            AccessForAnother, // Built for one thread, and not for the operation being walked alone.
            Fault,
        };
        Kind kind;
        Opcode opcode;
        SharingSite site { 0 };
        SharingRestraint restraint { SharingRestraint::None };
        SharingSite nest { 0 };
        LocationMasks locations { };
        Vector<ValueID, 2> cells { };
    };

    Vector<Entry> entries; // As many count as Walker::m_numberOfSharingEntries says, which a try puts back.
    HashMap<SharingSite, uint32_t> lastVisits;
    uint32_t numberOfVisits { 0 };
    HashSet<std::pair<SharingSite, uint64_t>> sharedLists;
    unsigned numberOfTestsOfFirstStores { 0 };
    std::optional<LocationMasks> guardsOfPublishedClasses;

    HashMap<SharingSite, SharingRestraint> restraints;
    unsigned numberOfEarlierWalks { 0 };
};

// The vector and the length of a view change only while this thread polls.
static AbstractHeapSet heapsOfSharedViews(const Walker& walker)
{
    return walker.facts().sharing().mayChangeStorageOfSharedViews() ? AbstractHeapSet { AbstractHeap::TypedArrayStorage } : AbstractHeapSet { };
}

static bool isSharedField(const Walker& walker, FieldReference field)
{
    if (walker.program().at(field.layout).kind == LayoutKind::Environment && fieldAt(walker.program(), field).flags.contains(FieldFlags::IsImmutable))
        return false;
    return walker.facts().sharing().ofField(field) == Sharing::Shared;
}

static bool isSharedVariable(const Walker& walker, VariableID variable)
{
    if (const PromotedVariable* promoted = walker.plan().promotedEnvironments().find(variable))
        return promoted->layout && isSharedField(walker, { promoted->layout, promoted->field });
    if (variable.index() >= walker.program().variables.size() || walker.program().at(variable).owner)
        return true;
    return !walker.program().at(variable).flags.contains(VariableFlags::IsImmutable) && walker.facts().sharing().ofVariable(variable) == Sharing::Shared;
}

// A late binding is stored once, by a thread that may run beside its readers. What is read of it stays true once it is filled.
// This gives what the read may find before that, or zero for any other read.
static uint16_t unfilledPrimitiveOfLateBinding(Walker& walker, Opcode opcode, const auto& read, TypeID found)
{
    const Program& program = walker.program();
    const SharingFacts& sharing = walker.facts().sharing();
    uint16_t unfilled = 0;
    if (opcode == Opcode::GetModuleVariable) {
        VariableID variable = read.variable();
        if (variable.index() < program.variables.size() && !isSharedVariable(walker, variable) && sharing.ofVariable(variable) == Sharing::Shared)
            unfilled = Walker::initialPrimitiveOf(program, variable);
    } else if (opcode == Opcode::GetEnvironmentField) {
        FieldReference field { read.layout(), read.field() };
        if (!isSharedField(walker, field) && sharing.ofField(field) == Sharing::Shared) {
            TypeID written = fieldAt(program, field).declared.written();
            unfilled = written && (program.at(written).primitives & Primitive::Absent) ? Primitive::Absent : Primitive::Undefined;
        }
    }
    return unfilled && found ? unfilled & walker.types().at(found).primitives : unfilled;
}

bool callAccessesSharedState(const Walker& walker, FunctionID callee)
{
    return walker.facts().sharing().ofCall(callee) == Sharing::Shared;
}

static Reference cellOfSharedAccess(Walker& walker, Reference value)
{
    return value && value.isValue() ? Reference::value(underlyingCellOf(walker.code(), value.id())) : value;
}

static bool isUnpublishedForSharedAccess(Walker& walker, Reference value)
{
    return value && (walker.state().isFresh(value) || walker.state().isFresh(cellOfSharedAccess(walker, value)));
}

static bool mayBeObjectForSharedAccess(Walker& walker, Reference value)
{
    TypeID type = value ? walker.typeOf(value) : TypeID();
    return !type || !walker.types().at(type).isJavaScriptValue() || walker.types().at(type).hasObjects();
}

static bool isOnlyViewsForSharedAccess(Walker& walker, TypeID id)
{
    Type type = walker.types().at(id);
    if (!type.isObject() || !type.hasOnlyClassObjects())
        return false;
    return isTypedView(typedArrayTypeOf({ walker.program(), walker.types() }, id)) || kindsOfViewsOfNumbersIn(walker.program(), walker.types(), id);
}

static Reference holderOfSharedAccess(Walker& walker, const BodyValue& value)
{
    if (accessesOfSharedEnvironments.contains(value.opcode()))
        return walker.referenceOf(value.environmentOperand());
    return accessesOfOneSharedObject.contains(value.opcode()) ? walker.referenceOf(value.objectOperand()) : Reference();
}

enum class UseOfInterference : uint8_t {
    Operation,
    Loops,
    Prototypes, // As for loops, but other threads have those of an unpublished holder too.
};

// What other threads may write under the operation if it is shared, by what is known of its operands here.
static LocationMasks interferenceAtSharedAccess(Walker& walker, const BodyValue& value, UseOfInterference use = UseOfInterference::Operation)
{
    const Program& program = walker.program();
    Opcode opcode = value.opcode();
    LocationMasks result;
    Reference holder = holderOfSharedAccess(walker, value);
    if (use != UseOfInterference::Prototypes && isUnpublishedForSharedAccess(walker, holder))
        return result;

    if (accessesOfSharedModuleVariables.contains(opcode)) {
        if (isSharedVariable(walker, value.variable()))
            result.add(program, MemoryLocation::moduleVariable(value.variable()));
        return result;
    }
    if (accessesOfSharedEnvironments.contains(opcode)) {
        if (!isSharedField(walker, { value.layout(), value.field() }))
            return result;
        result.add(program, MemoryLocation::environmentField(value.layout(), value.field()));
        if (VariableID variable = walker.plan().promotedEnvironments().variableOf(value.layout(), value.field()))
            result.add(program, MemoryLocation::moduleVariable(variable));
        return result;
    }

    if (!accessesOfOneSharedObject.contains(opcode)) {
        const Effects& bound = declaredBoundInTable(opcode);
        AbstractHeapSet heaps = heapsOfSharedObjects | heapsOfSharedViews(walker);
        if (!bound.mayRunOtherCode() && !operandsMayRunCode(opcode))
            heaps = heaps & (bound.reads.heaps() | bound.writes.heaps());
        bool takesObject = false;
        value.forEachOperand([&](ValueID operand, uint32_t) {
            takesObject |= mayBeObjectForSharedAccess(walker, walker.referenceOf(operand));
        });
        if (takesObject)
            result.add(heaps);
        return result;
    }

    TypeID typeOfHolder = holder ? walker.typeOf(holder) : TypeID();
    if (typeOfHolder)
        typeOfHolder = walker.types().withoutNullish(typeOfHolder);
    if (typeOfHolder && !walker.types().at(typeOfHolder).hasObjects())
        return result;
    bool isView = typeOfHolder && isOnlyViewsForSharedAccess(walker, typeOfHolder);
    if (accessesUnderComputedKeys.contains(opcode)) {
        Reference key = walker.referenceOf(value.propertyOperand());
        bool isIndexed = key && walker.typeOf(key) && walker.types().at(walker.typeOf(key)).isNumber();
        if (isIndexed && typeOfHolder && hasKind(walker.types(), typeOfHolder, OperandKind::Array))
            return LocationMasks(heapsOfSharedLists);
        result.add(heapsOfSharedViews(walker));
        if (!isView || !isIndexed)
            result.add(heapsOfSharedProperties | heapsOfSharedLists);
        return result;
    }

    PropertyKeyID key = accessesOfSharedNames.contains(opcode) ? value.key() : fieldAt(program, FieldReference { value.layout(), value.field() }).key;
    bool isLength = key == program.keyOf(BuiltinNames::length);
    if (isLength && isView)
        return LocationMasks(heapsOfSharedViews(walker));
    if (isLength && typeOfHolder && hasKind(walker.types(), typeOfHolder, OperandKind::Array))
        return LocationMasks(heapsOfSharedLists);
    result.add(program, MemoryLocation::objectField(key));
    bool isCompiledObject = typeOfHolder && walker.types().at(typeOfHolder).hasOnlyLayouts();
    result.add(heapsOfSharedShapes);
    auto hasSlot = [&](LayoutID layout) { return !!walker.plan().slots().findField(program, layout, key); };
    if (use != UseOfInterference::Operation && isCompiledObject && std::ranges::all_of(membersOf(walker.types(), walker.types().at(typeOfHolder)), hasSlot))
        return result.without(heapsOfSharedShapes);
    result.add(program, MemoryLocation::at(AbstractHeap::NamedProperties, key.index()));
    if (isCompiledObject)
        return result;
    result.add(heapsOfSharedBuiltins | heapsOfSharedViews(walker));
    if (isLength)
        result.add(heapsOfSharedLists);
    return result;
}

static bool decidesEndOfLoopForSharedAccess(const BodyIndex& index, ValueID read)
{
    BlockID block = index.blockOf(read);
    LoopID loop = index.loopOf(block);
    BodyTerminator end = index.terminator(block);
    if (!loop || end.kind() != TerminatorKind::Branch || (index.isInLoop(end.taken().block(), loop) && index.isInLoop(end.notTaken().block(), loop)))
        return false;
    BitVector followsFromRead;
    followsFromRead.set(0);
    auto follows = [&](ValueID value) { return value && value.index() >= read.index() && followsFromRead.get(value.index() - read.index()); };
    for (uint32_t next = read.index() + 1; next < index.block(block).endOfValues().index(); ++next) {
        index.value(ValueID(next)).forEachOperand([&](ValueID operand, uint32_t) {
            if (follows(operand))
                followsFromRead.set(next - read.index());
        });
    }
    return follows(end.operand(0));
}

// The elements of a view are as those of a SharedArrayBuffer, and loops over them keep their code. But a loop that
// one element ends is waiting for it.
static void keepAwaitedReadOfViewInLoop(Walker& walker, ValueID read, std::span<const Reference> operands)
{
    if (!std::ranges::all_of(operands, [&](Reference operand) { return !operand || operand.isConstant() || walker.isInvariantInInnermostLoop(operand); }))
        return;
    const BodyIndex& index = walker.currentBodyIndex();
    if (!decidesEndOfLoopForSharedAccess(index, read) || walker.facts().sharing().ofOperation(walker.currentFunction(), index, read) == Sharing::Confined)
        return;
    Effects interference = Effects::none();
    interference.writes.add(AbstractHeap::TypedArrayElements);
    walker.recordTrialEffects(interference);
}

// Some forms of a built-in method are begun where the method is read.
static bool readsCalleeOfSharedCall(Walker& walker, const BodyValue& read)
{
    static constexpr uint32_t mostValuesUpToCall = 32;
    const BodyIndex& index = walker.currentBodyIndex();
    uint32_t end = std::min(index.block(index.blockOf(read.id())).endOfValues().index(), read.id().index() + mostValuesUpToCall);
    for (uint32_t next = read.id().index() + 1; next < end; ++next) {
        if (index.opcodeOf(ValueID(next)) == Opcode::Call && index.stripCasts(index.value(ValueID(next)).calleeOperand()) == read.id())
            return isSharedOperation(walker, ValueID(next));
    }
    return false;
}

// Whether it stands alone: it neither takes nor gives an address, a position or a proof that another thread can outdate.
static bool hasSafeFormForSharedAccess(const Draft& draft)
{
    switch (draft.opcode) {
    case Opcode::GetArrayLength:
        return !draft.storageOperand();
    case Opcode::GetArrayElement:
        return draft.arrayStorage() == ArrayStorage::Other && !draft.storageOperand() && !draft.holdsDoublesOperand() && !draft.numberOfVariadicOperands() && !draft.isInBounds() && !draft.isPresent() && !draft.listHasNoHoles() && !draft.readsHoleAsNaN();
    case Opcode::PutArrayElement:
        return draft.arrayStorage() == ArrayStorage::Other && !draft.storageOperand() && !draft.isInBounds() && !draft.storageIsWritable() && !draft.fillsPlaceOfListMadeHere();
    case Opcode::HasArrayElement:
        return draft.arrayStorage() == ArrayStorage::Other && !draft.numberOfVariadicOperands();
    case Opcode::GetElementInStorageOrAbsent:
        return !draft.elementsOperand();
    default:
        break;
    }
    static constexpr OpcodeSet partsOfAccesses {
        Opcode::HasArrayStorage, Opcode::IsElementPresent, Opcode::GetArrayStorage, Opcode::GetObjectStorage, Opcode::GetArrayCapacity, Opcode::ExtendArrayLength, Opcode::ShortenArray,
        Opcode::RestoreArrayStore, Opcode::GetElementWord, Opcode::RestoreElementWord, Opcode::ReleaseList,
        Opcode::FindKeyInMap, Opcode::FindStringRangeInMap, Opcode::GetValueAtPlaceInMap, Opcode::TryPutValueAtPlaceInMap, Opcode::CollectionColumns,
        Opcode::GetMapValueByTag, Opcode::HasKeyByTag, Opcode::GetMapValueByStringTag, Opcode::HasStringKeyByTag,
        Opcode::GetKeyedPropertyAddress, Opcode::GetKeyedProperty, Opcode::PutKeyedProperty, Opcode::GetGlobalPropertyAddress, Opcode::GetGlobalProperty, Opcode::PutGlobalBinding,
        Opcode::GetPropertyOfHeir, Opcode::PutPropertyOfHeir, Opcode::TryCopyFields, Opcode::EnumeratorGetByVal, Opcode::ElemGetByKeyParts,
    };
    return !partsOfAccesses.contains(draft.opcode);
}

static bool accessesSlotThatIsDeletedUnderLock(Walker& walker, const Draft& draft)
{
    static constexpr OpcodeSet accessesOfSlots { Opcode::GetSlot, Opcode::GetSlotOrUndefined, Opcode::GetSlotGetter, Opcode::GetSlotSetter, Opcode::PutSlot, Opcode::PutSlotOrAdd };
    return accessesOfSlots.contains(draft.opcode) && isSharedAndDeletedInSight(walker.program(), walker.facts(), walker.plan(), membersOf(walker.types(), draft.receivers()), draft.key());
}

// Stands around the walk of an input operation, or around what is built for the head of a loop.
class SharedAccessScope {
    WTF_MAKE_NONCOPYABLE(SharedAccessScope);
    WTF_FORBID_HEAP_ALLOCATION;
public:
    using Entry = SharingLedger::Entry;

    SharedAccessScope(Walker& walker, SharingSite site)
        : m_walker(walker)
        , m_outer(std::exchange(walker.m_sharing.scope, this))
        , m_outerHeaps(std::exchange(walker.m_sharing.heaps, { }))
        , m_site(site)
        , m_numberOfFrames(walker.m_frames.size())
        , m_firstRecord(walker.code().numberOfValues())
        , m_restraint(walker.m_sharing.ledger->restraints.get(site))
    {
    }

    ~SharedAccessScope()
    {
        m_walker.m_sharing.scope = m_outer;
        m_walker.m_sharing.heaps = m_outerHeaps;
    }

    static SharedAccessScope* current(Walker& walker)
    {
        SharedAccessScope* scope = walker.m_sharing.scope;
        return scope && scope->m_numberOfFrames == walker.m_frames.size() ? scope : nullptr;
    }

    static bool isInBuiltinCalledForOneThread(const Walker&);
    static SharingSite currentLoop(const Walker&, bool isOutermost);
    static void note(Walker&, Entry&&);
    static void noteSharedInput(Walker&, const BodyValue&, const LocationMasks&);
    static void didBuild(Walker&, const Draft&, const Effects&);

    bool walk(const BodyValue&);
    void willBuild(Draft&, const Effects&);
    bool touch(const Effects&, AbstractHeapSet);
    static uint16_t unfilledPrimitiveReadBy(Walker&, const Draft&, TypeID proven);

private:
    static bool mayReceiveObject(Walker&, const Draft&, const Effects&);
    static void forgetGuardsOfPublishedClasses(Walker&);
    void forgetUnfilledBinding();
    void finish();
    void forget(const LocationMasks&);
    bool isOwnAccess(const Draft&, const LocationMasks&);
    void noteSharedHolder(const Draft&, const Effects&);

    Walker& m_walker;
    SharedAccessScope* m_outer;
    AbstractHeapSet m_outerHeaps;
    const BodyValue* m_value { nullptr };
    SharingSite m_site;
    size_t m_numberOfFrames;
    LocationMasks m_touched;
    uint32_t m_firstRecord;
    SharingRestraint m_restraint;
    bool m_isShared { false };
    bool m_hasStored { false };
    bool m_wasWalkedInArms { false };
    bool m_hasEnteredCallee { false };
    bool m_hasTestedShape { false };
    bool m_mayReadMember { false };
};

bool SharedAccessScope::isInBuiltinCalledForOneThread(const Walker& walker)
{
    if (!walker.facts().sharing().standsForBuiltin(walker.currentFunction()))
        return false;
    for (const SharedAccessScope* scope = walker.m_sharing.scope; scope; scope = scope->m_outer) {
        if (scope->m_numberOfFrames < walker.m_frames.size())
            return scope->m_value && !scope->m_isShared;
    }
    return false;
}

SharingSite SharedAccessScope::currentLoop(const Walker& walker, bool isOutermost)
{
    for (size_t count = 0; count < walker.m_frames.size(); ++count) {
        auto& frame = walker.m_frames[isOutermost ? count : walker.m_frames.size() - 1 - count];
        if (LoopID loop = frame.index && frame.block ? frame.index->loopOf(frame.block) : LoopID())
            return sharingSiteOf(frame.function, frame.index->loop(isOutermost ? frame.index->loop(loop).outermost : loop).head);
    }
    return 0;
}

void SharedAccessScope::note(Walker& walker, Entry&& entry)
{
    Vector<Entry>& entries = walker.m_sharing.ledger->entries;
    entries.shrink(walker.m_numberOfSharingEntries++);
    entry.nest = currentLoop(walker, true);
    if (entry.kind == Entry::Kind::SharedInput && entry.nest && entry.locations.containsAny(heapsOfSharedLists)) {
        for (ValueID cell : entry.cells)
            walker.m_sharing.ledger->sharedLists.add({ entry.nest, sharingKeyOfCell(cell) });
    }
    entries.append(WTF::move(entry));
}

void SharedAccessScope::noteSharedInput(Walker& walker, const BodyValue& value, const LocationMasks& interference)
{
    Entry entry { .kind = Entry::Kind::SharedInput, .opcode = value.opcode(), .locations = interference };
    auto add = [&](Reference operand) {
        if (operand && operand.isRecord() && mayBeObjectForSharedAccess(walker, operand))
            entry.cells.append(cellOfSharedAccess(walker, operand).id());
    };
    if (accessesOfOneSharedPlace.contains(value.opcode()))
        add(holderOfSharedAccess(walker, value));
    else {
        value.forEachOperand([&](ValueID operand, uint32_t) {
            if (isSharedValue(walker, operand))
                add(walker.referenceOf(operand));
        });
    }
    note(walker, WTF::move(entry));
}

static bool sharedAccessMayBecomeGetArrayLength(Walker& walker, const BodyValue& value)
{
    if (value.opcode() == Opcode::PropGet)
        return value.key() == walker.program().keyOf(BuiltinNames::length);
    Reference key = value.opcode() == Opcode::ElemGet ? walker.referenceOf(value.propertyOperand()) : Reference();
    return key && !(walker.typeOf(key) && walker.types().at(walker.typeOf(key)).isNumber());
}

bool SharedAccessScope::walk(const BodyValue& value)
{
    Walker& walker = m_walker;
    SharingOfWalk& sharing = walker.m_sharing;
    m_value = &value;
    // An operation is walked once more behind the tests that it has built for itself, and what those have shown holds for it.
    bool standsInOwnArm = m_outer && m_outer->m_site == m_site && m_outer->m_numberOfFrames == m_numberOfFrames;
    if (standsInOwnArm) {
        m_outer->m_wasWalkedInArms = true;
        m_hasTestedShape = m_outer->m_hasTestedShape;
        m_firstRecord = m_outer->m_firstRecord;
    } else if (m_outer && m_outer->m_numberOfFrames < m_numberOfFrames)
        m_outer->m_hasEnteredCallee = true;

    bool isTakenAsShared = m_restraint >= SharingRestraint::TakenAsShared;
    m_isShared = isTakenAsShared || isSharedOperation(walker, value.id());
    if (m_isShared) {
        LocationMasks interference = interferenceAtSharedAccess(walker, value);
        sharing.heaps = interference.heaps();
        if (!standsInOwnArm) {
            forget(interference);
            forgetUnfilledBinding();
        }
        if (interferenceAtSharedAccess(walker, value, UseOfInterference::Prototypes).contains(AbstractHeap::NamedProperties)) {
            m_mayReadMember = true;
            if (!standsInOwnArm)
                forget(LocationMasks(AbstractHeapSet { AbstractHeap::MemberGuards }));
        }
    }
    if (isTakenAsShared)
        sharing.heaps.add(heapsOfSharedObjects);
    else if (sharing.heaps.containsAny(heapsOfSharedObjects))
        m_restraint = SharingRestraint::TakenAsShared;
    if (value.opcode() == Opcode::PropGet && readsCalleeOfSharedCall(walker, value) && !isUnpublishedForSharedAccess(walker, holderOfSharedAccess(walker, value)))
        sharing.heaps.add(heapsOfSharedLists | heapsOfSharedBuiltins);
    sharing.ledger->lastVisits.set(m_site, ++sharing.ledger->numberOfVisits);

    // GetArrayLength cannot throw.
    if (m_isShared && sharing.heaps.contains(AbstractHeap::ArrayLengths) && sharedAccessMayBecomeGetArrayLength(walker, value) && walker.facts().sharing().mayRestrictObjects())
        m_restraint = SharingRestraint::AsWritten;
    bool isLeftAsWritten = m_restraint == SharingRestraint::AsWritten && (accessesOfOneSharedObject.contains(value.opcode()) || value.opcode() == Opcode::Call);
    if (isLeftAsWritten) {
        value.forEachOperand([&](ValueID operand, uint32_t) {
            isLeftAsWritten &= !!walker.referenceOf(operand);
        });
    }

    bool hasWalkedArms = false;
    {
        std::optional<SetForScope<bool>> withoutGuesses;
        if (m_restraint >= SharingRestraint::WithoutGuesses)
            withoutGuesses.emplace(walker.m_opensGuesses, false);
        if (isLeftAsWritten)
            walker.copy(value);
        else
            hasWalkedArms = walker.walkThroughChainForOneThread(value);
    }
    if (!walker.isUnreachable() && !walker.hasFailed() && walker.m_frames.size() == m_numberOfFrames)
        finish();
    return hasWalkedArms;
}

void SharedAccessScope::finish()
{
    Walker& walker = m_walker;
    const BodyValue& value = *m_value;

    if (value.opcode() == Opcode::ElemGet)
        keepAwaitedReadOfViewInLoop(walker, value.id(), std::array { walker.referenceOf(value.propertyOperand()) });

    // Asked again, as the tests that were built may have told a view or a compiled object from a list.
    if (m_isShared && walker.accessesSharedState() && !m_wasWalkedInArms && accessesOfOneSharedPlace.contains(value.opcode())) {
        Effects interference = Effects::none();
        interference.writes = interferenceAtSharedAccess(walker, value, UseOfInterference::Loops);
        walker.recordTrialEffects(interference);
        m_touched.merge(interference.writes);

        Reference answer = cellOfSharedAccess(walker, walker.referenceOf(value.id()));
        static constexpr OpcodeSet answersOfLink { Opcode::NewClosure, Opcode::GetBuiltinValue };
        bool isOlder = answer && answer.isValue() && resultRuleOf(value.opcode()) != ResultRule::None && answer.id().index() < m_firstRecord && !walker.code().isConstant(answer.id()) && !answersOfLink.contains(walker.code().at(answer.id()).opcode);
        if (isOlder && !m_hasEnteredCallee && !interference.writes.without(heapsOfSharedViews(walker)).isEmpty())
            note(walker, { .kind = Entry::Kind::Fault, .opcode = value.opcode(), .site = m_site, .restraint = m_restraint });
    }
    if (!m_touched.isEmpty()) {
        noteSharedInput(walker, value, m_touched.without(heapsOfSharedShapes));
        forget(m_touched);
    }

    if (m_hasStored)
        walker.state().forbidRestart();
}

void SharedAccessScope::forget(const LocationMasks& locations)
{
    if (locations.isEmpty() || m_walker.isUnreachable())
        return;
    Effects effects = Effects::none();
    effects.writes = locations;
    // What is known is filed under the value that it was learned of, so no alias of the holder can hand it to this access.
    Reference cell = locations.containsAny(heapsOfSharedVariables) ? Reference() : cellOfSharedAccess(m_walker, holderOfSharedAccess(m_walker, *m_value));
    auto mayBeWritten = [&](Reference holder) {
        return cell ? cellOfSharedAccess(m_walker, holder) == cell : !isUnpublishedForSharedAccess(m_walker, holder);
    };
    auto mayEndGuard = [&](LayoutID, PropertyKeyID key) { return !m_mayReadMember || !key || !accessesOfSharedNames.contains(m_value->opcode()) || key == m_value->key(); };
    WalkState& state = m_walker.state();
    uint32_t restartMark = state.restartMark();
    state.invalidate(effects, mayBeWritten, mayEndGuard);
    state.restoreRestartMark(restartMark);
}

void SharedAccessScope::forgetUnfilledBinding()
{
    Walker& walker = m_walker;
    const BodyValue& read = *m_value;
    Reference environment = read.opcode() == Opcode::GetEnvironmentField ? holderOfSharedAccess(walker, read) : Reference();
    if (walker.isUnreachable() || (environment ? isUnpublishedForSharedAccess(walker, environment) : read.opcode() != Opcode::GetModuleVariable))
        return;
    Reference held = environment ? walker.state().environmentField(environment, { read.layout(), read.field() }) : walker.state().variable(read.variable());
    if (!held || !unfilledPrimitiveOfLateBinding(walker, read.opcode(), read, walker.typeOf(held)))
        return;
    LocationMasks binding;
    binding.add(walker.program(), environment ? MemoryLocation::environmentField(read.layout(), read.field()) : MemoryLocation::moduleVariable(read.variable()));
    forget(binding);
}

uint16_t SharedAccessScope::unfilledPrimitiveReadBy(Walker& walker, const Draft& draft, TypeID proven)
{
    uint16_t unfilled = unfilledPrimitiveOfLateBinding(walker, draft.opcode, draft, proven);
    if (!unfilled || walker.m_sharing.ledger->numberOfTestsOfFirstStores)
        return 0;
    if (draft.opcode == Opcode::GetModuleVariable ? draft.returnsRawSlot() : isUnpublishedForSharedAccess(walker, draft.environmentOperand()))
        return 0;
    SharedAccessScope* scope = current(walker);
    return scope && scope->m_value && scope->m_value->opcode() == draft.opcode && !scope->m_isShared ? 0 : unfilled;
}

bool SharedAccessScope::touch(const Effects& effects, AbstractHeapSet heaps)
{
    Effects interference = Effects::none();
    interference.writes = effects.reads.restrictedTo(heaps);
    interference.writes.merge(effects.writes.restrictedTo(heaps));
    if (interference.writes.isEmpty())
        return false;
    if (effects.mayRunOtherCode())
        return true;
    m_hasStored |= effects.writes.containsAny(heaps - unobservableWriteHeaps);
    m_touched.merge(interference.writes);
    m_walker.recordTrialEffects(interference);
    return true;
}

void SharedAccessScope::willBuild(Draft& draft, const Effects& effects)
{
    Walker& walker = m_walker;
    if (!m_value || walker.isUndoingStores() || isNeverSharedAccess(draft))
        return;
    AbstractHeapSet heaps = walker.m_sharing.heaps;

    if (effects.reads.contains(AbstractHeap::TypedArrayElements) && !effects.mayRunOtherCode())
        keepAwaitedReadOfViewInLoop(walker, m_value->id(), draft.operands());
    // A read by name off a shared holder keeps its own guard in the loop. For any other operation the loop has to count as ending it.
    if (m_mayReadMember && (m_value->opcode() != Opcode::PropGet || !heaps))
        touch(effects, { AbstractHeap::MemberGuards });
    if (draft.opcode == Opcode::AreMembersUnchanged || draft.opcode == Opcode::GetAssignedMember) {
        draft.isShared = m_mayReadMember;
        return;
    }
    if (testsOfSharedShapes.contains(draft.opcode)) {
        draft.isShared = effects.reads.containsAny(heaps);
        return;
    }

    // A getter that only reads a field or a variable may be replaced by that read, with no frame of its own.
    const BodyValue& input = *m_value;
    bool mayStandForAccessor = accessesOfSharedNames.contains(input.opcode());
    // What is read of a constant binding stays true, but the store that initializes it can hand an object to another thread.
    bool mayPublish = m_isShared && accessesOfSharedVariables.contains(input.opcode()) && effects.writes.containsAny(heapsOfSharedVariables);
    switch (draft.opcode) {
    case Opcode::GetModuleVariable:
    case Opcode::PutModuleVariable:
        heaps = mayPublish || ((!!heaps || mayStandForAccessor) && isSharedVariable(walker, draft.variable())) ? heapsOfSharedVariables : AbstractHeapSet { };
        break;
    case Opcode::GetEnvironmentField:
    case Opcode::PutEnvironmentField:
        if (isUnpublishedForSharedAccess(walker, draft.environmentOperand()))
            return;
        heaps = mayPublish || ((!!heaps || mayStandForAccessor) && isSharedField(walker, { draft.layout(), draft.field() })) ? heapsOfSharedVariables : AbstractHeapSet { };
        break;
    case Opcode::GetStaticFieldOrAbsent:
    case Opcode::PutStaticField:
        if (m_isShared)
            heaps.add(heapsOfSharedVariables);
        break;
    case Opcode::GetSlot:
    case Opcode::PutSlot:
    case Opcode::GetValueAtSiteOrAbsent:
        if (isUnpublishedForSharedAccess(walker, draft.objectOperand()))
            return;
        if (mayStandForAccessor && (draft.opcode == Opcode::GetValueAtSiteOrAbsent ? !!walker.plan().fieldsReadByGetters().maskUnder(walker.program(), draft.key()) : draft.key() != input.key())
            && isSharedValue(walker, input.objectOperand()))
            heaps.add(AbstractHeap::ObjectFields);
        break;
    default:
        static constexpr OpcodeSet readSecondList { Opcode::AppendElements, Opcode::AppendMembers, Opcode::AppendValuesOfMap, Opcode::AppendSpread, Opcode::AppendIterable, Opcode::TryCopyFilledElements, Opcode::TryPutElements, Opcode::CopyElements, Opcode::CopyElementsDown, Opcode::CountCopyableElements };
        if (draft.numberOfOperands() && operandKindOf(draft.opcode, 0) == OperandKind::Array && !readSecondList.contains(draft.opcode) && !effects.mayRunOtherCode() && isUnpublishedForSharedAccess(walker, draft.operand(0)))
            return;
        break;
    }
    draft.isShared = touch(effects, heaps);
}

// Whether what the analysis says of the input operation, which is that one thread will do, holds for the draft.
bool SharedAccessScope::isOwnAccess(const Draft& draft, const LocationMasks& locations)
{
    if (!m_value || !accessesOfOneSharedPlace.contains(m_value->opcode()))
        return false;
    if (accessesOfSharedVariables.contains(draft.opcode))
        return locations.isSubsetOf(interferenceAtSharedAccess(m_walker, *m_value));
    if (!draft.numberOfOperands() || cellOfSharedAccess(m_walker, draft.operand(0)) != cellOfSharedAccess(m_walker, holderOfSharedAccess(m_walker, *m_value)))
        return false;
    if (draft.opcode == m_value->opcode())
        return true;
    return locations.without(heapsOfSharedShapes | AbstractHeapSet { AbstractHeap::NamedProperties }).isSubsetOf(interferenceAtSharedAccess(m_walker, *m_value));
}

void SharedAccessScope::noteSharedHolder(const Draft& draft, const Effects& effects)
{
    m_hasTestedShape |= testsOfSharedShapes.contains(draft.opcode) || draft.opcode == Opcode::IsSlotFilled;
    if (effects.mayRunOtherCode() || !draft.numberOfOperands() || !draft.operand(0))
        return;
    // The list behind an iterator is no operand in the input.
    LocationMasks locations = effects.reads.restrictedTo(heapsOfSharedLists | heapsOfSharedBuiltins);
    if ((draft.opcode == Opcode::GetSlot || draft.opcode == Opcode::PutSlot) && !m_hasTestedShape && !testsItsOwnGuess(draft)) {
        auto mayChange = [&](LayoutID layout) { return !!m_walker.facts().linked().layout(layout).possibleChanges; };
        if (std::ranges::any_of(membersOf(m_walker.types(), draft.receivers()), mayChange))
            locations.add(AbstractHeap::ShapeWords);
    }
    if (!locations.isEmpty())
        note(m_walker, { .kind = Entry::Kind::SharedInput, .opcode = draft.opcode, .locations = locations, .cells = { cellOfSharedAccess(m_walker, draft.operand(0)).id() } });
}

// Whether the draft, which is the last record, can bring this thread an object that another has made.
bool SharedAccessScope::mayReceiveObject(Walker& walker, const Draft& draft, const Effects& effects)
{
    if (draft.opcode == Opcode::CallDirect)
        return callAccessesSharedState(walker, draft.function());
    auto isCallback = [&](Reference operand) { return operand && walker.typeOf(operand) && walker.types().at(walker.typeOf(operand)).hasOnlyClosures(); };
    EffectRule rule = effectRuleOf(draft.opcode);
    if ((rule == EffectRule::Call || (rule == EffectRule::Builtin && std::ranges::any_of(draft.operands(), isCallback))) && callAccessesSharedState(walker, walker.currentFunction()))
        return true;

    SharedAccessScope* scope = current(walker);
    bool accessesLateBinding = scope && scope->m_isShared && accessesOfSharedVariables.contains(draft.opcode);
    if (!draft.isShared && !accessesLateBinding)
        return false;
    Reference result = Reference::value(ValueID(walker.code().numberOfValues() - 1));
    if (walker.typeOf(result) && mayBeObjectForSharedAccess(walker, result))
        return true;
    bool storesOnlyItsOperand = scope && scope->m_value && accessesOfOneSharedPlace.contains(scope->m_value->opcode());
    return !storesOnlyItsOperand && effects.writes.containsAny(heapsOfSharedObjects);
}

// A guard speaks for all objects of its class, and another thread can end it for one that it has not published yet.
void SharedAccessScope::forgetGuardsOfPublishedClasses(Walker& walker)
{
    const Program& program = walker.program();
    const SharingFacts& sharing = walker.facts().sharing();
    auto isPublished = [&](LayoutID layout) {
        FunctionID constructor = program.at(layout).constructor;
        return sharing.ofLayout(layout) != Sharing::Confined || !constructor || sharing.ofClosures(constructor) != Sharing::Confined;
    };
    std::optional<LocationMasks>& guards = walker.m_sharing.ledger->guardsOfPublishedClasses;
    if (!guards) {
        guards.emplace();
        for (size_t index : walker.plan().layoutsWithClassRecord()) {
            if (LayoutID layout(static_cast<uint32_t>(index)); isPublished(layout))
                guards->add(program, MemoryLocation::memberGuards(layout));
            if (guards->containsEntire(AbstractHeap::MemberGuards))
                break;
        }
    }
    Effects interference = Effects::none();
    interference.writes = *guards;
    walker.recordTrialEffects(interference);
    auto mayBeWritten = [](Reference) { return false; };
    auto mayEndGuard = [&](LayoutID layout, PropertyKeyID) { return isPublished(layout); };
    walker.state().invalidate(interference, mayBeWritten, mayEndGuard);
}

void SharedAccessScope::didBuild(Walker& walker, const Draft& draft, const Effects& effects)
{
    if (mayReceiveObject(walker, draft, effects))
        forgetGuardsOfPublishedClasses(walker);

    SharedAccessScope* scope = current(walker);
    Entry entry { .kind = Entry::Kind::Fault, .opcode = draft.opcode };
    if (draft.isShared) {
        // Another thread may have seen the store, so it cannot be taken back for the iteration to run again.
        if (scope->m_hasStored)
            walker.state().forbidRestart();
        scope->noteSharedHolder(draft, effects);
        if (hasSafeFormForSharedAccess(draft) && !accessesSlotThatIsDeletedUnderLock(walker, draft) && (walker.m_openLoops.isEmpty() || !walker.isBuildingInPreheader()))
            return;
    } else {
        if (effects.mayRunOtherCode() || isNeverSharedAccess(draft) || walker.m_sharing.ledger->numberOfTestsOfFirstStores)
            return;
        // The mirror of a name on a function is stored behind its operation. The plan has none for a shared store.
        if (draft.opcode == Opcode::PutStaticField && !walker.isUndoingStores())
            return;
        // An access that relies on it does not stand alone, and is found for that.
        if (draft.opcode == Opcode::HasArrayStorage && effects.writes.isEmpty())
            return;
        AbstractHeapSet heaps = testsOfSharedShapes.contains(draft.opcode) ? heapsOfSharedShapes : heapsOfSharedObjects | heapsOfSharedViews(walker);
        if (accessesOfSharedVariables.contains(draft.opcode)) {
            bool isShared = accessesOfSharedModuleVariables.contains(draft.opcode) ? isSharedVariable(walker, draft.variable())
                : isSharedField(walker, { draft.layout(), draft.field() }) && !isUnpublishedForSharedAccess(walker, draft.environmentOperand());
            if (!isShared)
                return;
            heaps = heapsOfSharedVariables;
        }
        entry.kind = Entry::Kind::AccessForAnother;
        entry.locations = effects.reads.restrictedTo(heaps);
        entry.locations.merge(effects.writes.restrictedTo(heaps));
        if (entry.locations.isEmpty() || (scope && scope->isOwnAccess(draft, entry.locations)))
            return;
        static constexpr OpcodeSet takeTwoLists { Opcode::CopyElements, Opcode::CopyElementsDown, Opcode::CountCopyableElements, Opcode::AppendElements, Opcode::TryCopyFields };
        for (Reference operand : draft.operands() | std::views::take(takeTwoLists.contains(draft.opcode) ? draft.numberOfOperands() : 1)) {
            if (operand && !isUnpublishedForSharedAccess(walker, operand))
                entry.cells.append(cellOfSharedAccess(walker, operand).id());
        }
        if (entry.cells.isEmpty() && heaps != heapsOfSharedVariables)
            return;
    }
    if (SharingSite loop = scope ? 0 : currentLoop(walker, false)) {
        entry.site = loop;
        entry.restraint = walker.m_sharing.ledger->restraints.get(loop);
    } else if (SharedAccessScope* blamed = walker.m_sharing.scope) {
        entry.site = blamed->m_site;
        entry.restraint = blamed->m_restraint;
    }
    note(walker, WTF::move(entry));
}

void SharedAccesses::beginUnit(Walker& walker)
{
    if (!walker.m_sharing.ledger)
        walker.m_sharing.ledger = std::make_shared<SharingLedger>();
}

bool SharedAccesses::walkThroughChain(Walker& walker, const BodyValue& value)
{
    return SharedAccessScope(walker, sharingSiteOf(walker.currentFunction(), value.id())).walk(value);
}

void SharedAccesses::enterLoopHead(Walker& walker, BlockID inputHead)
{
    SharedAccessScope scope(walker, sharingSiteOf(walker.currentFunction(), inputHead));
    walker.enterLoopHeadForOneThread(inputHead);
}

uint32_t SharedAccesses::beginStretch(Walker& walker)
{
    return walker.m_sharing.ledger->numberOfVisits;
}

void SharedAccesses::didPass(Walker& walker, ValueID input, uint32_t stretch)
{
    const SharingLedger& ledger = *walker.m_sharing.ledger;
    if (walker.isUnreachable() || walker.hasFailed() || !isSharedOperation(walker, input) || ledger.lastVisits.get(sharingSiteOf(walker.currentFunction(), input)) > stretch)
        return;
    BodyValue value = walker.currentBodyIndex().value(input);
    if (LocationMasks interference = interferenceAtSharedAccess(walker, value); !interference.isEmpty())
        SharedAccessScope::noteSharedInput(walker, value, interference);
}

bool accessesSharedContentsOf(Walker& walker, Reference holder)
{
    bool meetsThreads = walker.accessesShared(AbstractHeap::ArrayStorage) || walker.accessesShared(AbstractHeap::CollectionStorage);
    return meetsThreads && SharedAccessScope::current(walker) && !isUnpublishedForSharedAccess(walker, holder);
}

Reference SharedAccesses::simplifyAccessToElements(Walker& walker, Draft& draft)
{
    static constexpr OpcodeSet accesses { Opcode::GetArrayElement, Opcode::PutArrayElement, Opcode::HasArrayElement };
    static constexpr OpcodeSet testsOfLibrary { Opcode::HasContiguousIndex, Opcode::ArrayStorageKind };
    static constexpr OpcodeSet uncheckedReads { Opcode::GetOwnContiguousIndex, Opcode::GetOwnDoubleIndex, Opcode::GetOwnInt32Index };
    const Opcode opcode = draft.opcode;
    if (!(accesses | testsOfLibrary).contains(opcode) || !accessesSharedContentsOf(walker, draft.arrayOperand()))
        return { };

    // The library has a plain way behind each test that guards an unchecked access. Any other test wants the truth.
    if (opcode == Opcode::HasContiguousIndex && !walker.currentBodyIndex().opcodes().intersects(uncheckedReads)) {
        Draft test(Opcode::IsElementInStorage, draft.origin());
        test.setObjectOperand(draft.arrayOperand());
        test.setPositionOperand(draft.positionOperand());
        draft = WTF::move(test);
        return { };
    }
    if (testsOfLibrary.contains(opcode)) {
        Draft answer(opcode == Opcode::ArrayStorageKind ? Opcode::Integer : Opcode::Boolean, draft.origin());
        if (opcode == Opcode::ArrayStorageKind)
            answer.setInteger(static_cast<int64_t>(ArrayStorage::Other));
        else
            answer.setBoolean(false);
        return walker.constant(WTF::move(answer));
    }

    // Whoever has proven the kind or the presence counts on the type that follows from it.
    bool isRead = opcode == Opcode::GetArrayElement;
    if (hasSafeFormForSharedAccess(draft) || (draft.level() == KnowledgeLevel::Proven && draft.arrayStorage() != ArrayStorage::Other) || (isRead && (draft.isPresent() || draft.readsHoleAsNaN())))
        return { };
    Draft plain(opcode, draft.origin());
    plain.inputValueGiven = draft.inputValueGiven;
    plain.setArrayOperand(draft.arrayOperand());
    plain.setPositionOperand(draft.positionOperand());
    plain.setArrayStorage(ArrayStorage::Other);
    plain.setLevel(draft.level());
    plain.setKeyIsIntegral(draft.keyIsIntegral());
    if (opcode == Opcode::PutArrayElement) {
        plain.setValueOperand(draft.valueOperand());
        plain.setMode(draft.mode());
    } else
        plain.setAsksCellWhereNothingIsFound(draft.asksCellWhereNothingIsFound());
    if (isRead)
        plain.setMayHaveNumberNames(draft.mayHaveNumberNames());
    draft = WTF::move(plain);
    return { };
}

Reference SharedAccesses::buildAccessToPrivateList(Walker& walker, Draft&& draft)
{
    SetForScope heaps(walker.m_sharing.heaps, AbstractHeapSet { });
    return walker.build(WTF::move(draft));
}

void SharedAccesses::willBuild(Walker& walker, Draft& draft, const Effects& effects)
{
    draft.isShared = false;
    if (SharedAccessScope* scope = SharedAccessScope::current(walker))
        scope->willBuild(draft, effects);
}

void SharedAccesses::willBuild(Walker& walker, TerminatorDraft& draft, const Effects& effects)
{
    SharedAccessScope* scope = SharedAccessScope::current(walker);
    draft.isShared = scope && scope->touch(effects, walker.m_sharing.heaps);
}

void SharedAccesses::didBuild(Walker& walker, const Draft& draft, const Effects& effects)
{
    SharedAccessScope::didBuild(walker, draft, effects);
}

Reference SharedAccesses::tryHoistReadOfLateBinding(Walker& walker, Draft& draft, const Effects& effects, TypeID proven)
{
    uint16_t unfilled = SharedAccessScope::unfilledPrimitiveReadBy(walker, draft, proven);
    bool isInLoop = !walker.m_openLoops.isEmpty();
    if (!unfilled || draft.isShared || (isInLoop && walker.isBuildingInPreheader()))
        return { };
    if (std::optional<uint32_t> loop = isInLoop && proven ? walker.findLoopToBuildInFrontOf(draft, effects, proven) : std::nullopt) {
        TestOfFirstStore test(walker);
        Reference asked;
        if (draft.opcode == Opcode::GetModuleVariable)
            asked = walker.tryHoistModuleVariableRead(draft, *loop);
        else if (unfilled == Primitive::Absent)
            asked = walker.tryHoistCapturedVariableRead(draft, effects, proven);
        if (asked)
            return asked;
    }
    // Code goes on with the undefined of a `var`, so the back end must neither reuse that load nor repeat it.
    draft.isShared = unfilled == Primitive::Undefined && SharedAccessScope::current(walker);
    return { };
}

std::optional<uint32_t> SharedAccesses::limitHoisting(Walker& walker, const Draft& draft, TypeID proven, uint32_t loop)
{
    if (SharedAccessScope::unfilledPrimitiveReadBy(walker, draft, proven))
        return std::nullopt;
    // A promoted scope is read without the closure that leads to it, which a caller's loop may have yet to get from another thread.
    if (draft.opcode != Opcode::GetEnvironmentField || !walker.plan().promotedEnvironments().isPromoted(draft.layout()) || walker.facts().sharing().ofField({ draft.layout(), draft.field() }) == Sharing::Confined)
        return loop;
    auto hasScope = [&](uint32_t candidate) {
        size_t frame = walker.m_openLoops[candidate].frame;
        FunctionID function = walker.m_frames[frame].function;
        return frame + 1 == walker.m_frames.size() || std::ranges::any_of(walker.plan().promotedEnvironments().removedCapturesOf(function), [&](const RemovedCapture& removed) {
            return scopeThatCaptureTakes(walker.program(), function, removed.capture) == draft.layout();
        });
    };
    if (hasScope(loop))
        return loop;
    std::optional<uint32_t> innermost = walker.innermostOpenLoop();
    return innermost && hasScope(*innermost) ? innermost : std::nullopt;
}

bool SharedAccesses::mayTryLoop(Walker& walker, BlockID inputHead)
{
    return walker.m_sharing.ledger->restraints.get(sharingSiteOf(walker.currentFunction(), inputHead)) < SharingRestraint::AsWritten;
}

bool SharedAccesses::mayBuildLoopSeveralTimes(Walker& walker, BlockID inputHead)
{
    return walker.m_sharing.ledger->restraints.get(sharingSiteOf(walker.currentFunction(), inputHead)) < SharingRestraint::WithoutGuesses;
}

static Vector<const SharingLedger::Entry*> findFaultsOfSharedAccesses(std::span<const SharingLedger::Entry> entries)
{
    using Kind = SharingLedger::Entry::Kind;
    Vector<const SharingLedger::Entry*> faults;
    // By nest of loops, with zero for the whole unit, and by holder.
    HashMap<std::pair<SharingSite, uint64_t>, LocationMasks> sharedBehind;
    for (const SharingLedger::Entry& entry : entries | std::views::reverse) {
        bool isFault = entry.kind == Kind::Fault;
        auto visit = [&](uint64_t holder, const LocationMasks& locations) {
            if (locations.isEmpty())
                return;
            if (entry.kind == Kind::AccessForAnother) {
                isFault |= sharedBehind.get({ entry.nest, holder }).overlaps(locations);
                return;
            }
            for (SharingSite nest : { SharingSite(0), entry.nest })
                sharedBehind.add({ nest, holder }, LocationMasks()).iterator->value.merge(locations);
        };
        visit(sharingKeyOfVariables, entry.locations.restrictedTo(heapsOfSharedVariables));
        for (ValueID cell : entry.cells)
            visit(sharingKeyOfCell(cell), entry.locations.without(heapsOfSharedVariables));
        if (isFault)
            faults.append(&entry);
    }
    return faults;
}

std::shared_ptr<SharingLedger> SharedAccesses::ledgerForNextWalk(Walker& walker, WalkMode& way)
{
    static constexpr unsigned mostWalksOfUnit = 8;
    const SharingLedger& ledger = *walker.m_sharing.ledger;
    Vector<const SharingLedger::Entry*> faults = findFaultsOfSharedAccesses(ledger.entries.span().first(walker.m_numberOfSharingEntries));
    if (faults.isEmpty())
        return nullptr;

    // What a loop has built ahead is usually why the operations in it are at fault.
    Vector<SharingSite> nestsAtFault;
    for (const SharingLedger::Entry* fault : faults) {
        if (fault->site & sharingSiteIsLoop)
            nestsAtFault.appendIfNotContains(fault->nest);
    }

    auto next = std::make_shared<SharingLedger>();
    next->restraints = ledger.restraints;
    next->numberOfEarlierWalks = ledger.numberOfEarlierWalks + 1;
    bool closesUnit = next->numberOfEarlierWalks == mostWalksOfUnit;
    bool hasRestrained = false;
    for (const SharingLedger::Entry* fault : faults) {
        bool isLoop = fault->site & sharingSiteIsLoop;
        if (!isLoop && way != WalkMode::Closed && nestsAtFault.contains(fault->nest))
            continue;
        dataLogLnIf(logsFaultsOfSharedAccesses, nameOf(fault->opcode), fault->kind == SharingLedger::Entry::Kind::Fault ? " does not stand alone at "_s : " is built ahead at "_s, RawHex(fault->site), " under restraint "_s, std::to_underlying(fault->restraint));
        if (!fault->site || fault->restraint == SharingRestraint::AsWritten) {
            closesUnit = true;
            continue;
        }
        auto stricter = static_cast<SharingRestraint>(std::to_underlying(fault->restraint) + 1);
        next->restraints.set(fault->site, std::max({ stricter, next->restraints.get(fault->site), isLoop ? SharingRestraint::WithoutGuesses : SharingRestraint::None }));
        hasRestrained = true;
    }
    if (way == WalkMode::Closed && !hasRestrained) {
        walker.fail("an access to what threads share has no form that stands alone"_s, InternalErrorKind::OpcodeWithoutCode);
        return nullptr;
    }
    if (closesUnit)
        way = WalkMode::Closed;
    return next;
}

TestOfFirstStore::TestOfFirstStore(Walker& walker)
    : m_ledger(SharedAccesses::ledgerOf(walker))
{
    if (m_ledger)
        ++m_ledger->numberOfTestsOfFirstStores;
}

TestOfFirstStore::~TestOfFirstStore()
{
    if (m_ledger)
        --m_ledger->numberOfTestsOfFirstStores;
}

bool mayMeetThreadsAtSlot(Walker& walker, std::span<const LayoutID> receivers, PropertyKeyID key)
{
    return callAccessesSharedState(walker, walker.currentFunction()) && std::ranges::any_of(receivers, [&](LayoutID layout) {
        std::optional<FieldIndex> field = walker.plan().slots().findField(walker.program(), layout, key);
        return field && isSharedField(walker, { layout, *field });
    });
}

bool wasAccessedAsSharedList(Walker& walker, Reference list)
{
    const SharingLedger* ledger = SharedAccesses::ledgerOf(walker);
    return ledger && list && list.isRecord() && ledger->sharedLists.contains({ SharedAccessScope::currentLoop(walker, true), sharingKeyOfCell(cellOfSharedAccess(walker, list).id()) });
}

bool isSharedOperation(const Walker& walker, ValueID input)
{
    return walker.hasThreads() && walker.facts().sharing().ofOperation(walker.currentFunction(), walker.currentBodyIndex(), input) == Sharing::Shared && !SharedAccessScope::isInBuiltinCalledForOneThread(walker);
}

bool mayBeChangedByAnotherThread(Walker& walker, const BodyValue& read)
{
    return isSharedOperation(walker, read.id()) && !interferenceAtSharedAccess(walker, read).isEmpty();
}

bool readsSharedVariable(Walker& walker, const BodyValue& read)
{
    if (!isSharedOperation(walker, read.id()))
        return false;
    if (read.opcode() == Opcode::GetEnvironmentField)
        return isSharedField(walker, { read.layout(), read.field() });
    return read.opcode() == Opcode::GetModuleVariable && isSharedVariable(walker, read.variable());
}

bool isSharedValue(const Walker& walker, ValueID input)
{
    return walker.hasThreads() && walker.facts().sharing().ofValue(walker.currentFunction(), walker.currentBodyIndex(), input) == Sharing::Shared && !SharedAccessScope::isInBuiltinCalledForOneThread(walker);
}

bool loopAccessesSharedState(const Walker& walker, BlockID inputHead)
{
    const BodyIndex& index = walker.currentBodyIndex();
    if (!walker.hasThreads() || !index.isLoopHead(inputHead))
        return false;
    for (BlockID member : index.membersOf(index.loopOf(inputHead))) {
        if (std::ranges::any_of(index.block(member).values(), [&](BodyValue value) { return isSharedOperation(walker, value.id()); }))
            return true;
    }
    return false;
}

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
