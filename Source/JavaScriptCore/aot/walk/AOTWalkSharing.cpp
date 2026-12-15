/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTWalkSharing.h"

#if ENABLE(AOT)

#include "AOTArrayStorageForms.h"
#include "AOTBuiltinIDs.h"
#include "AOTBuiltinTypes.h"
#include "AOTBursts.h"
#include "AOTDeclaredFunctionsInScopes.h"
#include "AOTEffectsDeclared.h"
#include "AOTFacts.h"
#include "AOTIRProgram.h"
#include "AOTLinkTables.h"
#include "AOTOpcodeSets.h"
#include "AOTOwnership.h"
#include "AOTPlan.h"
#include "AOTSharedFields.h"
#include "AOTSweep.h"
#include "AOTWalkListReadsInLoops.h"
#include <algorithm>
#include <bit>
#include <ranges>
#include <wtf/DataLog.h>
#include <wtf/HashMap.h>
#include <wtf/HashSet.h>
#include <wtf/Hasher.h>

namespace JSC { namespace AOT { namespace Typed {

static constexpr bool logsFaultsOfSharedAccesses = false;

static constexpr AbstractHeapSet heapsOfSharedVariables { AbstractHeap::ModuleVariables, AbstractHeap::EnvironmentFields };
static constexpr AbstractHeapSet heapsOfSharedNames = heapsOfSharedVariables | AbstractHeapSet { AbstractHeap::ObjectFields };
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
static bool isNeverSharedAccess(const auto& draft)
{
    static constexpr OpcodeSet opcodes { Opcode::CallDirect, Opcode::FinishBirth, Opcode::TryFinishBirth, Opcode::ReleaseArray, Opcode::EndCellLifetime, Opcode::CheckSharing };
    return opcodes.contains(draft.opcode) || (draft.opcode == Opcode::ShapeTest && !draft.rejectsMarkedObjects());
}

bool Operation::canBeShared() const
{
    static constexpr AbstractHeapSet heaps = heapsOfSharedObjects | heapsOfSharedVariables | AbstractHeapSet { AbstractHeap::TypedArrayStorage, AbstractHeap::MemberGuards };
    const Effects& bound = declaredBoundInTable(opcode);
    return !isNeverSharedAccess(*this) && (bound.reads.containsAny(heaps) || bound.writes.containsAny(heaps) || operandsMayRunCode(opcode));
}

// An operation of the input, or the head of a loop. Zero is neither.
using SharingSite = uint64_t;
static constexpr SharingSite sharingSiteIsLoop = 1u << 31;
static SharingSite sharingSiteOf(FunctionID function, ValueID operation) { return (function.index() + 1ull) << 32 | operation.index(); }
static SharingSite sharingSiteOf(FunctionID function, BlockID head) { return (function.index() + 1ull) << 32 | sharingSiteIsLoop | head.index(); }

// The number tells most copies of one loop apart, from one walk of the unit to the next.
using CopyOfLoop = std::pair<SharingSite, uint32_t>;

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
            BeginOfBurst,
            TurnOfBurst,
            AccessInBurst, // Anything with effects, shared or not.
            ReadInBurst, // Of the input. See Bursts::Read.
            SharedOperand, // What a shared operation of the input was given, whatever was built for it.
            ConfinedName, // An access by name that meets no other thread.
            StrayAccess, // It looks into what the operation being walked was not given.
        };
        Kind kind;
        Opcode opcode;
        SharingSite site { 0 };
        SharingRestraint restraint { SharingRestraint::None };
        Vector<uint64_t, 2> paths { };
        bool isSharedForm { false };
        bool lendsRestList { false };
        SharingSite nest { 0 };
        LocationMasks locations { };
        Vector<ValueID, 2> cells { };
        CopyOfLoop burst { };
        ValueID beginOfBurst { };
        ValueID record { };
        BlockID block { };
        LocationMasks writes { };
        uint32_t visit { 0 };
        bool reliesOnBurst { false };
        bool undoesStore { false };
        bool followsOwnStore { false };
    };

    // What the visits of a loop have shown.
    struct Loop {
        LocationMasks touched; // By shared operations.
        LocationMasks stored; // By name, or by whatever runs no other code.
        bool holdsLoopsOfCallees { false };
    };

    struct OpenBurst {
        CopyOfLoop copy;
        size_t frameIndex;
        BlockID inputHead;
        const LoopPreview* previewWithInterference;
        LocationMasks touched;
        LocationMasks hoistable;
        Vector<ValueID, 2> unpublishedLists;
        LocationMasks readInPlace;
        ValueID begin { };
        Vector<Reference> confirmedGuesses { };
        enum class Part : uint8_t { Front, Turns, OtherCopy } part { Part::Front };
    };

    HashMap<SharingSite, Loop> loops;
    bool isRecordingInterference { false };
    OpenBurst* burst { nullptr };
    std::shared_ptr<Bursts> bursts;
    Vector<std::pair<CopyOfLoop, Bursts::Burst>> closedBursts;
    Vector<CopyOfLoop> burstsTried;
    HashSet<CopyOfLoop> copiesWithoutBursts;
    unsigned numberOfWalksForBursts { 0 };
    // By loop: the places that its bursts load wherever the program reads them.
    HashMap<SharingSite, LocationMasks> readInPlace;
    HashSet<SharingSite> loopsThatTellListsApart;
    unsigned numberOfWalksForAliases { 0 };

    Vector<Entry> entries; // As many count as Walker::m_numberOfSharingEntries says, which a try puts back.
    HashMap<SharingSite, uint32_t> lastVisits;
    uint32_t numberOfVisits { 0 };
    HashSet<std::pair<SharingSite, uint64_t>> sharedLists;
    unsigned numberOfTestsOfFirstStores { 0 };
    bool readsForGuess { false };
    bool readsMethodForLook { false };
    bool hasSharedOperands { false };

    HashMap<SharingSite, SharingRestraint> restraints;
    unsigned numberOfEarlierWalks { 0 };
};

using PartOfBurst = SharingLedger::OpenBurst::Part;

static SharingLedger::OpenBurst* burstWhoseTurnsAreWalked(const Walker& walker)
{
    SharingLedger::OpenBurst* burst = SharedAccesses::ledgerOf(walker)->burst;
    return burst && burst->part == PartOfBurst::Turns ? burst : nullptr;
}

bool isInBurst(const Walker& walker)
{
    const SharingLedger* ledger = SharedAccesses::ledgerOf(walker);
    return ledger && ledger->burst && ledger->burst->part != PartOfBurst::OtherCopy;
}

bool burstLoadsElementsInPlace(const Walker& walker)
{
    return isInBurst(walker) && SharedAccesses::ledgerOf(walker)->burst->readInPlace.contains(AbstractHeap::Elements);
}

bool isInBurstOverLists(const Walker& walker)
{
    return isInBurst(walker) && SharedAccesses::ledgerOf(walker)->burst->hoistable.containsAny(heapsOfSharedLists);
}

static LocationMasks differenceOfSharedLocations(const LocationMasks& all, const LocationMasks& some)
{
    LocationMasks rest;
    all.forEach([&](AbstractHeap heap, uint64_t mask) {
        if (uint64_t left = mask & ~some.maskOf(heap))
            rest.add(heap, left);
    });
    return rest;
}

static LocationMasks withoutWhatBurstHoists(const Walker& walker, const LocationMasks& locations)
{
    const SharingLedger::OpenBurst* burst = burstWhoseTurnsAreWalked(walker);
    return burst ? differenceOfSharedLocations(locations, burst->hoistable) : locations;
}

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

bool staysUnpublishedInBurst(Walker& walker, Reference list)
{
    return isInBurst(walker) && list && list.isValue() && SharedAccesses::ledgerOf(walker)->burst->unpublishedLists.contains(cellOfSharedAccess(walker, list).id());
}

static bool isUnpublishedForSharedAccess(Walker& walker, Reference value)
{
    return value && (walker.state().isFresh(value) || walker.state().isFresh(cellOfSharedAccess(walker, value)) || staysUnpublishedInBurst(walker, value));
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

struct KeptBySharing final : Walker::KeptForBuild {
    std::optional<LocationMasks> guardsOfPublishedClasses;
    std::optional<BitVector> keysReadByName;
    std::optional<BitVector> keysStoredByName;
    HashMap<uint64_t, bool> whetherEveryMemberHasSlot;
};

static KeptBySharing& keptBySharing(Walker& walker)
{
    std::unique_ptr<Walker::KeptForBuild>& kept = walker.keptBySharing();
    if (!kept)
        kept = makeUniqueWithoutFastMallocCheck<KeptBySharing>();
    return static_cast<KeptBySharing&>(*kept);
}

bool sharedAccessGoesByName(Walker& walker, std::span<const LayoutID> receivers, PropertyKeyID key, bool isStore)
{
    const Program& program = walker.program();
    const SlotPlan& slots = walker.plan().slots();
    auto goesByName = [&](LayoutID layout, PropertyKeyID asked) {
        std::optional<FieldIndex> field = slots.findField(program, layout, asked);
        return field && sharedAccessGoesByName(program, walker.facts(), { layout, *field }, asked, isStore);
    };
    if (key && receivers.size() > SlotPlan::mostMembersAskedOneByOne) {
        std::optional<BitVector>& keys = isStore ? keptBySharing(walker).keysStoredByName : keptBySharing(walker).keysReadByName;
        if (!keys) {
            keys.emplace();
            for (uint32_t index = 0; index < program.layouts.size(); ++index) {
                LayoutID layout(index);
                auto note = [&](PropertyKeyID own) {
                    if (goesByName(layout, own))
                        keys->set(own.index());
                };
                for (const auto& field : program.at(layout).fields)
                    note(field.key);
                std::ranges::for_each(slots.layout(layout).appendedKeys, note);
            }
        }
        if (!keys->get(key.index()))
            return false;
    }
    return std::ranges::any_of(receivers, [&](LayoutID layout) { return goesByName(layout, key); });
}

static bool everyMemberHasSlotForSharedAccess(Walker& walker, LayoutSetID set, PropertyKeyID key)
{
    auto askEach = [&] {
        return std::ranges::all_of(membersOf(walker.types(), set), [&](LayoutID layout) { return !!walker.plan().slots().findField(walker.program(), layout, key); });
    };
    if (membersOf(walker.types(), set).size() <= SlotPlan::mostMembersAskedOneByOne || liesInThread(key))
        return askEach();
    TypeArena::SetOfRound round = walker.types().setOfRound(set);
    if (!round.isKeptForBuild && liesInThread(set))
        return askEach();
    return keptBySharing(walker).whetherEveryMemberHasSlot.ensure(static_cast<uint64_t>(round.word) << 32 | key.bits(), askEach).iterator->value;
}

enum class UseOfInterference : uint8_t {
    Operation,
    Loops,
    Prototypes, // As for loops, but other threads have those of an unpublished holder too.
};

// What other threads may write under the operation if it is shared, by what is known of its operands here.
// Such as Math.floor() of what the facts could not show to be a number.
static bool givesBuiltinOnlyPrimitives(Walker& walker, const BodyValue& call)
{
    auto builtinOf = [&](ValueID input) {
        Reference value = input ? walker.referenceOf(input) : Reference();
        TypeID type = value ? walker.typeOf(value) : TypeID();
        return type && walker.types().at(type).isObject() ? singleBuiltinOf(walker.types(), walker.types().at(type)) : BuiltinID();
    };
    bool result = !!builtinOf(call.calleeOperand());
    call.forEachOperand([&](ValueID operand, uint32_t position) {
        result &= !position || !mayBeObjectForSharedAccess(walker, walker.referenceOf(operand)) || (position == 1 && builtinOf(operand) == Builtins::Math);
    });
    return result;
}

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
        if (takesObject && !(opcode == Opcode::Call && isInBurst(walker) && givesBuiltinOnlyPrimitives(walker, value)))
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
    if (isLength && isView) {
        result.add(heapsOfSharedViews(walker));
        // The view, or a class between it and its built-in one, can be given another `length`.
        if (use == UseOfInterference::Operation && !result.isEmpty())
            result.add(heapsOfSharedShapes);
        if (use == UseOfInterference::Prototypes && program.someClassExtendsView)
            result.add(program, MemoryLocation::at(AbstractHeap::NamedProperties, key.index()));
        return result;
    }
    if (isLength && typeOfHolder && hasKind(walker.types(), typeOfHolder, OperandKind::Array))
        return LocationMasks(heapsOfSharedLists);
    result.add(program, MemoryLocation::objectField(key));
    bool isCompiledObject = typeOfHolder && walker.types().at(typeOfHolder).hasOnlyLayouts();
    result.add(heapsOfSharedShapes);
    if (use != UseOfInterference::Operation && isCompiledObject && everyMemberHasSlotForSharedAccess(walker, walker.types().at(typeOfHolder).layouts, key))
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

static bool accessesSlotThatGoesByName(Walker& walker, const Draft& draft)
{
    static constexpr OpcodeSet accessesOfSlots { Opcode::IsSlotFilled, Opcode::GetSlot, Opcode::GetSlotOrUndefined, Opcode::GetSlotGetter, Opcode::GetSlotSetter, Opcode::PutSlot, Opcode::PutSlotOrAdd };
    bool isStore = draft.opcode == Opcode::PutSlot || draft.opcode == Opcode::PutSlotOrAdd;
    // buildAccessToSlotThatGoesByName().
    if (draft.isShared && (draft.opcode == Opcode::GetSlot || draft.opcode == Opcode::PutSlot) && testsItsOwnGuess(draft))
        return false;
    return accessesOfSlots.contains(draft.opcode) && sharedAccessGoesByName(walker, membersOf(walker.types(), draft.receivers()), draft.key(), isStore);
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
    static void forEachLoopAround(Walker&, const ScopedLambda<void(SharingLedger::Loop&)>&);
    static void recordInterference(Walker&, const LocationMasks&);
    static void note(Walker&, Entry&&);
    static void noteSharedInput(Walker&, const BodyValue&, const LocationMasks&);
    static void didBuild(Walker&, const Draft&, const Effects&);
    static void noteOperands(Walker&, const BodyValue&);
    static void countGuardsAsWritten(Walker&, const BodyValue&);
    static void noteReadInBurst(Walker&, const BodyValue&, uint32_t visit, uint32_t firstRecord);
    static void noteStrayAccess(Walker&, const Draft&, const Effects&);
    static void noteStrayAccess(Walker&, Entry&&, std::span<const Reference> lookedInto);

    bool walk(const BodyValue&);
    bool testAhead(const BodyValue& read, const ScopedLambda<bool()>& build);
    ValueID operationIfShared() const { return m_value && (m_isShared || heaps()) ? m_value->id() : ValueID(); }
    bool hasBuilt(ValueID record) const { return m_value && record.index() >= m_firstRecord; }
    bool hasMadeSharedTest(Reference object, OpcodeSet tests, uint32_t endOfRecords) const;
    OptionSet<CellFact> factsFromEarlierOperations(Reference object) const;
    bool handsOnSharedObject(Reference) const;
    bool keepsShapeOfSharedList() const { return m_keepsShapeOfSharedList; }
    void willBuild(Draft&, const Effects&);
    bool touch(const Effects&, AbstractHeapSet);
    AbstractHeapSet heaps() const { return m_walker.m_sharing.heaps | m_heapsLeftToBurst; }
    static uint16_t unfilledPrimitiveReadBy(Walker&, const Draft&, TypeID proven);

private:
    static bool mayReceiveObject(Walker&, const Draft&, const Effects&);
    static void forgetGuardsOfPublishedClasses(Walker&);
    void forgetUnfilledBinding();
    bool meetsOtherThreads(const Draft&, const Effects&);
    bool meetsOtherThreadsAsForeseen(const Draft&, const Effects&);
    bool readsWhatWasNotForeseen(const Draft&, const Effects&);
    bool isLeftToBurst(const Draft&, const Effects&) const;
    void finish();
    void forget(const LocationMasks&);
    void forgetEvenInBurst(const LocationMasks&);
    void forgetAllButDelayedStores(const LocationMasks&);
    bool isInRunOfStores() const;
    bool isOwnAccess(const Draft&, const LocationMasks&);
    void noteSharedHolder(const Draft&, const Effects&);
    const Walker::Frame* frameOfInput() const;
    void listOperands();
    ValueID findOperand(ValueID cell) const;
    bool wasGiven(ValueID cell, bool isSharedForm) const;
    void checkAnswerIsNoSharedOperand();

    Walker& m_walker;
    SharedAccessScope* m_outer;
    AbstractHeapSet m_outerHeaps;
    AbstractHeapSet m_heapsLeftToBurst; // The rest of the walk takes the operation for one of a single thread.
    const BodyValue* m_value { nullptr };
    SharingSite m_site;
    size_t m_numberOfFrames;
    struct Operand {
        ValueID input;
        ValueID cell;
        ValueID checkedCell;
        bool wasFresh { false };
        OptionSet<CellFact> knownFacts { };
    };
    Vector<Operand, 6> m_operands;
    LocationMasks m_touched;
    uint32_t m_firstRecord;
    uint32_t m_visit { 0 };
    unsigned m_numberOfOwnArms { 0 };
    SharingRestraint m_restraint;
    bool m_isShared { false };
    bool m_hasStored { false };
    bool m_wasWalkedInArms { false };
    bool m_hasEnteredCallee { false };
    bool m_hasTestedShape { false };
    bool m_continuesRunOfStores { false };
    bool m_keepsShapeOfSharedList { false }; // A shared access to an element or the length of an array asks the array itself.
    bool m_mayReadMember { false };
    // The rest of the operation counts on the guards that it asked for that read, so they are forgotten only behind it.
    bool m_hasReadMemberForLook { false };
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

// The innermost one of each frame.
void SharedAccessScope::forEachLoopAround(Walker& walker, const ScopedLambda<void(SharingLedger::Loop&)>& functor)
{
    bool isAroundLoop = false;
    for (size_t index = walker.m_frames.size(); index--;) {
        auto& frame = walker.m_frames[index];
        LoopID loop = frame.index && frame.block ? frame.index->loopOf(frame.block) : LoopID();
        if (!loop)
            continue;
        SharingLedger::Loop& shown = walker.m_sharing.ledger->loops.add(sharingSiteOf(frame.function, frame.index->loop(loop).head), SharingLedger::Loop { }).iterator->value;
        shown.holdsLoopsOfCallees |= std::exchange(isAroundLoop, true);
        functor(shown);
    }
}

void SharedAccessScope::recordInterference(Walker& walker, const LocationMasks& locations)
{
    forEachLoopAround(walker, [&](SharingLedger::Loop& loop) { loop.touched.merge(locations); });
    SetForScope isRecording(walker.m_sharing.ledger->isRecordingInterference, true);
    if (const SharingLedger::OpenBurst* burst = burstWhoseTurnsAreWalked(walker); burst && !burst->readInPlace.isEmpty()) {
        Effects inPlace = Effects::none();
        inPlace.writes = burst->readInPlace;
        walker.recordTrialEffects(inPlace);
    }
    Effects interference = Effects::none();
    interference.writes = withoutWhatBurstHoists(walker, locations);
    static constexpr OpcodeSet lookupsByName = accessesOfSharedNames | accessesOfSharedPrivateNames | OpcodeSet { Opcode::GetConstructPrototype, Opcode::InstanceOf };
    // See testsOfSharedShapes. A loop that wrote these would lose the tests of its own lists, and a `for of` its typed copy with them.
    if (SharedAccessScope* scope = current(walker); scope && scope->m_value && lookupsByName.contains(scope->m_value->opcode()) && !isInBurst(walker))
        interference.writes.remove(heapsOfSharedShapes | AbstractHeapSet { AbstractHeap::NamedProperties });
    walker.recordTrialEffects(interference);
}

// An empty slot of a new object is read or filled behind the guards of its class. A turn may not take those from in front of its loop.
void SharedAccessScope::countGuardsAsWritten(Walker& walker, const BodyValue& value)
{
    Reference holder = accessesOfSharedNames.contains(value.opcode()) ? holderOfSharedAccess(walker, value) : Reference();
    if (isUnpublishedForSharedAccess(walker, holder) && walker.typeOf(holder) && walker.types().at(walker.typeOf(holder)).hasOnlyLayouts())
        recordInterference(walker, guardsAboveObjectsOf(walker, walker.types().at(walker.typeOf(holder)).layouts, value.key()));
}

void Walker::noteWritesOfTurnsForBursts(const Effects& effects)
{
    if (!m_sharing.ledger->isRecordingInterference && !effects.writes.isEmpty() && !m_frames.last().isInPreheader && (!isInBurst(*this) || burstWhoseTurnsAreWalked(*this)))
        SharedAccessScope::forEachLoopAround(*this, [&](SharingLedger::Loop& loop) { loop.stored.merge(effects.writes); });
}

void SharedAccessScope::note(Walker& walker, Entry&& entry)
{
    if (isInBurst(walker)) {
        entry.burst = walker.m_sharing.ledger->burst->copy;
        entry.beginOfBurst = walker.m_sharing.ledger->burst->begin;
    }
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

static LocationMasks placesReadInBurst(Walker& walker, const BodyValue& value)
{
    LocationMasks places = interferenceAtSharedAccess(walker, value).restrictedTo(Bursts::heapsOfPlaces);
    if (value.opcode() != Opcode::PropGet || places.isEmpty())
        return places;
    if (uint64_t readByGetters = walker.plan().fieldsReadByGetters().maskUnder(walker.program(), value.key()))
        places.add(AbstractHeap::ObjectFields, readByGetters);
    return places.without({ AbstractHeap::Elements });
}

void SharedAccessScope::noteReadInBurst(Walker& walker, const BodyValue& value, uint32_t visit, uint32_t firstRecord)
{
    const SharingLedger::OpenBurst* burst = burstWhoseTurnsAreWalked(walker);
    if (!burst || resultRuleOf(value.opcode()) == ResultRule::None || effectRuleOf(value.opcode()) == EffectRule::Operator)
        return;
    const Code& code = walker.code();
    auto recordOf = [&](Reference reference) { return reference && reference.isRecord() ? code.valueBehindNames<valuePreservingOpcodes>(underlyingCellOf(code, reference.id())) : ValueID(); };
    Reference answer = walker.referenceOf(value.id());
    if (answer && burst->confirmedGuesses.contains(cellOfSharedAccess(walker, answer)))
        return;
    Reference object = holderOfSharedAccess(walker, value);
    ValueID holder = object && object.isRecord() ? underlyingCellOf(code, object.id()) : ValueID();
    ValueID position = accessesUnderComputedKeys.contains(value.opcode()) ? recordOf(walker.referenceOf(value.propertyOperand())) : ValueID();
    LocationMasks places = placesReadInBurst(walker, value);
    if (places.isEmpty())
        return;
    const bool followsOwnStore = position && walker.isElementStoreRecorded(object, walker.referenceOf(value.propertyOperand()));
    auto noteLoad = [&](ValueID load) {
        bool isOfElement = load ? Bursts::accessesOfHeldLists.contains(code.at(load).opcode) : places.containsOnly({ AbstractHeap::Elements });
        note(walker, { .kind = Entry::Kind::ReadInBurst, .opcode = value.opcode(), .locations = places, .cells = { holder, isOfElement ? position : ValueID() }, .record = load, .visit = visit, .followsOwnStore = followsOwnStore });
    };
    auto isOfHolder = [&](ValueID load) { return !holder || underlyingCellOf(code, code.at(load).operand(0)) == holder; };

    // An element may have been stored in this turn, with a value from anywhere.
    if (ValueID load = recordOf(answer); load && Bursts::loadsOfPlaces.contains(code.at(load).opcode) && (!position || isOfHolder(load)))
        return noteLoad(load);
    // The answer may be a join, a test or the result of a step.
    static constexpr OpcodeSet reads { Opcode::PropGet, Opcode::PrivateGet, Opcode::ElemGet, Opcode::GetEnvironmentField, Opcode::GetOwnContiguousIndex, Opcode::IteratorResume };
    static constexpr OpcodeSet loadsOfOtherThings { Opcode::GetTypedArrayElement, Opcode::GetStringCodeUnit };
    bool hasLoaded = false;
    for (uint32_t index = firstRecord; index < code.numberOfValues(); ++index) {
        Opcode opcode = code.at(ValueID(index)).opcode;
        hasLoaded |= loadsOfOtherThings.contains(opcode);
        if ((Bursts::loadsOfPlaces.contains(opcode) || (Bursts::testsOfPlaces.contains(opcode) && !reads.contains(value.opcode()))) && isOfHolder(ValueID(index))) {
            noteLoad(ValueID(index));
            hasLoaded = true;
        }
    }
    if (!hasLoaded && (reads.contains(value.opcode()) || holder))
        noteLoad({ });
}

static bool sharedAccessMayBecomeGetArrayLength(Walker& walker, const BodyValue& value)
{
    if (value.opcode() == Opcode::PropGet)
        return value.key() == walker.program().keyOf(BuiltinNames::length);
    Reference key = value.opcode() == Opcode::ElemGet ? walker.referenceOf(value.propertyOperand()) : Reference();
    return key && !(walker.typeOf(key) && walker.types().at(walker.typeOf(key)).isNumber());
}

// The read of the same place that every way has just made, with no other access and no poll behind it. To take its value is as if
// no other thread had run in between.
static ValueID findSharedReadJustMade(Walker& walker, const BodyValue& read)
{
    static constexpr size_t mostBlocks = 16;
    Reference holder = read.opcode() == Opcode::PropGet && !walker.isUnreachable() ? cellOfSharedAccess(walker, holderOfSharedAccess(walker, read)) : Reference();
    if (!holder || !holder.isValue() || isInBurst(walker) || !walker.has(Mechanism::Folding))
        return { };
    const Code& code = walker.code();
    auto showsNothing = [&](const Operation& operation) {
        if (operation.opcode == Opcode::ShapeTest || operation.opcode == Opcode::RequireObjectCoercible)
            return true;
        return operation.traits().isPure() && !operation.hasSharedMark() && operation.opcode != Opcode::CallDirect;
    };
    ValueID found;
    Vector<BlockID, mostBlocks> blocks { walker.currentBlock() };
    for (size_t next = 0; next < blocks.size(); ++next) {
        ValueID last = code.lastOperationOf(blocks[next]);
        while (last && showsNothing(code.at(last)))
            last = code.at(last).previous;
        if (last) {
            if (found)
                return { };
            found = last;
            continue;
        }
        const Block& block = code.at(blocks[next]);
        if (block.isLoopHead || block.isHandlerBlock())
            return { };
        if (!block.firstEdgeIn() || blocks.size() > mostBlocks)
            return { };
        for (auto edge = block.firstEdgeIn(); edge; edge = code.at(edge).nextInto()) {
            const Terminator& end = code.at(code.at(edge).from).terminator;
            if (end.kind != TerminatorKind::Jump && end.kind != TerminatorKind::Branch && end.kind != TerminatorKind::Switch)
                return { };
            blocks.appendIfNotContains(code.at(edge).from);
        }
    }
    if (!found)
        return { };
    const Operation& earlier = code.at(found);
    bool readsSlot = (earlier.opcode == Opcode::GetSlot || (earlier.opcode == Opcode::GetSlotOrUndefined && !earlier.looksAboveEmptySlot())) && !testsItsOwnGuess(earlier);
    return readsSlot && earlier.hasSharedMark() && earlier.key() == read.key() && underlyingCellOf(code, earlier.objectOperand()) == holder.id() ? found : ValueID();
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
        m_continuesRunOfStores = m_outer->m_continuesRunOfStores;
        m_firstRecord = m_outer->m_firstRecord;
        m_hasReadMemberForLook = m_outer->m_hasReadMemberForLook;
        m_numberOfOwnArms = m_outer->m_numberOfOwnArms + 1;
    } else if (m_outer && m_outer->m_numberOfFrames < m_numberOfFrames)
        m_outer->m_hasEnteredCallee = true;
    if (!standsInOwnArm && m_outer && m_outer->m_hasReadMemberForLook)
        forgetGuardsOfPublishedClasses(walker);

    bool isTakenAsShared = m_restraint >= SharingRestraint::TakenAsShared;
    m_isShared = isTakenAsShared || isSharedOperation(walker, value.id());
    if (ValueID earlier = m_isShared && !isTakenAsShared && !standsInOwnArm ? findSharedReadJustMade(walker, value) : ValueID()) {
        sharing.ledger->lastVisits.set(m_site, ++sharing.ledger->numberOfVisits);
        walker.bind(value.id(), Reference::value(earlier));
        return false;
    }
    if (m_isShared) {
        LocationMasks interference = interferenceAtSharedAccess(walker, value);
        sharing.heaps = interference.heaps();
        m_keepsShapeOfSharedList = accessesOfOneSharedObject.contains(value.opcode()) && sharing.heaps == heapsOfSharedLists;
        static constexpr OpcodeSet storesByName { Opcode::PutModuleVariable, Opcode::PutEnvironmentField, Opcode::PropSet, Opcode::PrivateSet };
        static constexpr OpcodeSet accessesInBursts { Opcode::GetModuleVariable, Opcode::GetEnvironmentField, Opcode::PropGet, Opcode::PrivateGet, Opcode::ElemGet, Opcode::ElemSet };
        static constexpr OpcodeSet stepsInBursts { Opcode::IteratorResume, Opcode::HasContiguousIndex, Opcode::GetOwnContiguousIndex, Opcode::TryPutByValDirect };
        if (storesByName.contains(value.opcode()))
            forEachLoopAround(walker, [&](SharingLedger::Loop& loop) { loop.stored.merge(interference.restrictedTo(heapsOfSharedNames)); });
        else if ((accessesInBursts | stepsInBursts).contains(value.opcode())) {
            LocationMasks own = interference.restrictedTo((accessesUnderComputedKeys | stepsInBursts).contains(value.opcode()) ? heapsOfSharedLists : heapsOfSharedNames | heapsOfSharedLists);
            forEachLoopAround(walker, [&](SharingLedger::Loop& loop) { loop.touched.merge(own); });
            if (burstWhoseTurnsAreWalked(walker) && !isTakenAsShared && withoutWhatBurstHoists(walker, own).isEmpty())
                m_heapsLeftToBurst = std::exchange(sharing.heaps, { });
        }
        if (!standsInOwnArm) {
            m_continuesRunOfStores = isInRunOfStores();
            if (!m_heapsLeftToBurst)
                forget(interference);
            forgetUnfilledBinding();
        }
        if (auto* burst = burstWhoseTurnsAreWalked(walker); burst && !burst->readInPlace.isEmpty() && !standsInOwnArm && !storesByName.contains(value.opcode()) && value.opcode() != Opcode::ElemSet) {
            LocationMasks places = placesReadInBurst(walker, value);
            forgetAllButDelayedStores(differenceOfSharedLocations(places, differenceOfSharedLocations(places, burst->readInPlace)));
        }
        if (interferenceAtSharedAccess(walker, value, UseOfInterference::Prototypes).contains(AbstractHeap::NamedProperties)) {
            m_mayReadMember = true;
            if (!standsInOwnArm)
                forget(LocationMasks(AbstractHeapSet { AbstractHeap::MemberGuards }));
        } else
            countGuardsAsWritten(walker, value);
    }
    if (isTakenAsShared)
        sharing.heaps.add(heapsOfSharedObjects);
    else if (sharing.heaps.containsAny(heapsOfSharedObjects))
        m_restraint = SharingRestraint::TakenAsShared;
    if (value.opcode() == Opcode::PropGet && readsCalleeOfSharedCall(walker, value) && !isUnpublishedForSharedAccess(walker, holderOfSharedAccess(walker, value)))
        sharing.heaps.add(heapsOfSharedLists | heapsOfSharedBuiltins);
    m_visit = ++sharing.ledger->numberOfVisits;
    sharing.ledger->lastVisits.set(m_site, m_visit);
    listOperands();
    if (!standsInOwnArm)
        noteOperands(walker, value);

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
        // A look that forgets what it has itself shown would be opened again in its own arm, as deep as the walk can nest.
        static constexpr unsigned mostOwnArms = 12;
        if (m_restraint >= SharingRestraint::WithoutGuesses || m_numberOfOwnArms >= mostOwnArms)
            withoutGuesses.emplace(walker.m_opensGuesses, false);
        if (isLeftAsWritten)
            walker.copy(value);
        else
            hasWalkedArms = walker.walkThroughChainForOneThread(value);
    }
    if (!walker.isUnreachable() && !walker.hasFailed() && walker.m_frames.size() == m_numberOfFrames) {
        checkAnswerIsNoSharedOperand();
        finish();
    }
    return hasWalkedArms;
}

bool SharedAccessScope::testAhead(const BodyValue& read, const ScopedLambda<bool()>& build)
{
    if (m_restraint >= SharingRestraint::WithoutGuesses || isInBurst(m_walker))
        return false;
    m_value = &read;
    m_isShared = true;
    m_mayReadMember = true;
    m_restraint = SharingRestraint::TakenAsShared;
    m_touched = interferenceAtSharedAccess(m_walker, read);
    m_walker.m_sharing.heaps = m_touched.heaps();
    forget(m_touched);
    forget(LocationMasks(AbstractHeapSet { AbstractHeap::MemberGuards }));
    listOperands();
    bool hasBuilt = build();
    if (!m_walker.hasFailed())
        forget(m_touched);
    return hasBuilt;
}

bool SharedAccesses::testAheadOfRead(Walker& walker, const BodyValue& read, NOESCAPE const ScopedLambda<bool()>& build)
{
    return SharedAccessScope(walker, sharingSiteOf(walker.currentFunction(), read.id())).testAhead(read, build);
}

void SharedAccessScope::finish()
{
    Walker& walker = m_walker;
    const BodyValue& value = *m_value;

    if (value.opcode() == Opcode::ElemGet)
        keepAwaitedReadOfViewInLoop(walker, value.id(), std::array { walker.referenceOf(value.propertyOperand()) });

    if (m_isShared && !m_wasWalkedInArms && !m_hasEnteredCallee)
        noteReadInBurst(walker, value, m_visit, m_firstRecord);
    // Asked again, as the tests that were built may have told a view or a compiled object from a list.
    if (m_isShared && heaps() && !m_wasWalkedInArms && accessesOfOneSharedPlace.contains(value.opcode())) {
        LocationMasks interference = interferenceAtSharedAccess(walker, value, UseOfInterference::Loops);
        recordInterference(walker, interference);
        m_touched.merge(interference);
        Reference answer = cellOfSharedAccess(walker, walker.referenceOf(value.id()));
        bool isDataProperty = answer && answer.isValue() && Bursts::looksUpDataProperty(walker.program(), walker.code().at(answer.id()));
        if (m_heapsLeftToBurst && withoutWhatBurstHoists(walker, isDataProperty ? interference.without(heapsOfSharedBuiltins) : interference).isEmpty())
            m_firstRecord = burstWhoseTurnsAreWalked(walker)->begin.index();
        static constexpr OpcodeSet answersOfLink { Opcode::NewClosure, Opcode::GetBuiltinValue };
        bool isOlder = answer && answer.isValue() && resultRuleOf(value.opcode()) != ResultRule::None && answer.id().index() < m_firstRecord && !walker.code().isConstant(answer.id()) && !answersOfLink.contains(walker.code().at(answer.id()).opcode);
        if (isOlder && m_heapsLeftToBurst && burstWhoseTurnsAreWalked(walker)->confirmedGuesses.contains(answer))
            isOlder = false;
        if (isOlder && !m_hasEnteredCallee && !interference.without(heapsOfSharedViews(walker)).isEmpty())
            note(walker, { .kind = Entry::Kind::Fault, .opcode = value.opcode(), .site = m_site, .restraint = m_restraint });
    }
    if (!m_touched.isEmpty()) {
        noteSharedInput(walker, value, m_touched.without(heapsOfSharedShapes));
        forget(m_touched);
    }

    if (Reference answer = m_heapsLeftToBurst && resultRuleOf(value.opcode()) != ResultRule::None ? walker.referenceOf(value.id()) : Reference(); m_hasReadMemberForLook || (answer && mayBeObjectForSharedAccess(walker, answer)))
        forgetGuardsOfPublishedClasses(walker);
    if (m_hasStored)
        walker.state().forbidRestart();
}

// Stores into slots of one object, with no load and no poll between them, rely on the tests in front of the first. Nobody can tell
// that from each having its own, since a store may always be seen later than the loads that follow it.
bool SharedAccessScope::isInRunOfStores() const
{
    Reference holder = (m_value->opcode() == Opcode::PropSet || m_value->opcode() == Opcode::ElemSet) && !m_hasEnteredCallee && !m_walker.isUnreachable() ? cellOfSharedAccess(m_walker, holderOfSharedAccess(m_walker, *m_value)) : Reference();
    if (!holder || !holder.isValue())
        return false;
    const Code& code = m_walker.code();
    ValueID last = code.lastOperationOf(m_walker.currentBlock());
    while (last && code.at(last).traits().isPure())
        last = code.at(last).previous;
    if (!last || !code.at(last).hasSharedMark() || (code.at(last).opcode != Opcode::PutSlot && code.at(last).opcode != Opcode::PutSlotOrAdd))
        return false;
    return !code.at(last).traits().mayRunOtherCode() && underlyingCellOf(code, code.at(last).objectOperand()) == holder.id() && m_walker.asWalked(*m_value).opcode() == Opcode::PropSet;
}

bool SharedAccessScope::hasMadeSharedTest(Reference object, OpcodeSet tests, uint32_t endOfRecords) const
{
    if (!m_value || isUnpublishedForSharedAccess(m_walker, object))
        return false;
    Reference cell = cellOfSharedAccess(m_walker, object);
    if (m_continuesRunOfStores && cellOfSharedAccess(m_walker, holderOfSharedAccess(m_walker, *m_value)) == cell)
        return true;
    const Code& code = m_walker.code();
    ValueID testOfProofCheck;
    for (uint32_t index = endOfRecords; index-- > m_firstRecord;) {
        const Operation& record = code.at(ValueID(index));
        if (record.opcode == Opcode::CheckProof)
            testOfProofCheck = record.valueOperand();
        else if (tests.contains(record.opcode) && record.hasSharedMark() && ValueID(index) != testOfProofCheck && underlyingCellOf(code, record.operand(0)) == cell.id())
            return true;
    }
    return false;
}

bool SharedAccessScope::handsOnSharedObject(Reference object) const
{
    if (!m_value || m_isShared || !object || !object.isValue() || isUnpublishedForSharedAccess(m_walker, object))
        return false;
    ValueID input = findOperand(cellOfSharedAccess(m_walker, object).id());
    return input && isSharedValue(m_walker, input);
}

OptionSet<CellFact> SharedAccessScope::factsFromEarlierOperations(Reference object) const
{
    if (m_numberOfOwnArms)
        return m_outer->factsFromEarlierOperations(object);
    // The first store of the run has had them checked.
    if (m_continuesRunOfStores)
        return { };
    ValueID cell = cellOfSharedAccess(m_walker, object).id();
    size_t index = m_operands.findIf([&](const Operand& operand) { return operand.checkedCell == cell; });
    return index == notFound ? OptionSet<CellFact>() : m_operands[index].knownFacts;
}

void SharedAccessScope::forget(const LocationMasks& touched)
{
    LocationMasks locations = withoutWhatBurstHoists(m_walker, touched);
    if (isInRunOfStores())
        locations = locations.restrictedTo(heapsOfSharedNames);
    forgetEvenInBurst(locations);
}

// What such a store has stored cannot be loaded, since it is not in memory yet. See Bursts::delayUndoableStores().
void SharedAccessScope::forgetAllButDelayedStores(const LocationMasks& locations)
{
    Vector<std::array<Reference, 3>, 4> kept;
    for (uint32_t place = m_walker.state().newestUndoableStore(); place; place = m_walker.m_undoableStores[place].previous) {
        const auto& store = m_walker.m_undoableStores[place];
        if (Reference stored = store.object && store.position ? m_walker.state().element(store.object, store.position) : Reference())
            kept.append({ store.object, store.position, stored });
    }
    forgetEvenInBurst(locations);
    for (auto [list, position, stored] : kept)
        m_walker.state().noteElement(list, position, stored);
}

void SharedAccessScope::forgetEvenInBurst(const LocationMasks& locations)
{
    if (locations.isEmpty() || m_walker.isUnreachable())
        return;
    Effects effects = Effects::none();
    effects.writes = locations;
    // What is known is filed under the value that it was learned of, so no alias of the holder can hand it to this access.
    Reference cell = locations.containsAny(heapsOfSharedVariables) ? Reference() : cellOfSharedAccess(m_walker, holderOfSharedAccess(m_walker, *m_value));
    unsigned numberOfFactsPassedOver = 0;
    auto mayBeWritten = [&](Reference holder) {
        bool result = cell ? cellOfSharedAccess(m_walker, holder) == cell : !isUnpublishedForSharedAccess(m_walker, holder);
        numberOfFactsPassedOver += !result;
        return result;
    };
    auto mayEndGuard = [&](LayoutID, PropertyKeyID key) { return !m_mayReadMember || !key || !accessesOfSharedNames.contains(m_value->opcode()) || key == m_value->key(); };
    WalkState& state = m_walker.state();
    uint32_t restartMark = state.restartMark();
    state.invalidate(effects, mayBeWritten, mayEndGuard);
    // Otherwise each access goes through what all the earlier ones have left.
    static constexpr unsigned mostFactsPassedOver = 256;
    if (cell && numberOfFactsPassedOver > mostFactsPassedOver) [[unlikely]] {
        cell = { };
        state.invalidate(effects, mayBeWritten, mayEndGuard);
    }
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
    // See Bursts::delayUndoableStores().
    bool mayBeDelayed = m_heapsLeftToBurst && effects.writes.containsOnly({ AbstractHeap::Elements });
    m_hasStored |= !mayBeDelayed && effects.writes.containsAny(heaps - unobservableWriteHeaps);
    m_touched.merge(interference.writes);
    recordInterference(m_walker, interference.writes);
    return true;
}

bool SharedAccessScope::meetsOtherThreads(const Draft& draft, const Effects& effects)
{
    if (!m_value || m_walker.isUndoingStores() || isNeverSharedAccess(draft))
        return false;
    return meetsOtherThreadsAsForeseen(draft, effects) || (m_isShared && readsWhatWasNotForeseen(draft, effects));
}

static ValueID cellOfStrayAccess(Walker&, Reference);

// interferenceAtSharedAccess() foresees what the usual records of an operation read. Whatever else one of them reads is shared too, unless a reason stands here.
bool SharedAccessScope::readsWhatWasNotForeseen(const Draft& draft, const Effects& effects)
{
    Walker& walker = m_walker;
    if (walker.m_sharing.buildsForOneThread || walker.m_sharing.ledger->numberOfTestsOfFirstStores)
        return false;
    AbstractHeapSet heaps = effects.reads.heaps() & Bursts::heapsThatThreadsChange;
    if (!heapsOfSharedViews(walker))
        heaps.remove(AbstractHeap::TypedArrayStorage);
    // The analysis speaks of each variable. What leaves something behind for the program is neither moved nor reused.
    if (!heaps || accessesOfSharedVariables.contains(draft.opcode) || (!effects.mayRunOtherCode() && !effects.writes.containsOnly(unobservableWriteHeaps)))
        return false;
    // These look only at the cell. The elements of a list or a view, and the length of a list, are found whatever they say.
    // One that is asked for a later operation is in the ledger.
    static constexpr OpcodeSet testsOfCell { Opcode::ShapeTest, Opcode::IsPristine, Opcode::HasLayoutPrototype, Opcode::HasStructureOfClass };
    if (testsOfCell.contains(draft.opcode))
        return false;
    // Asking again for each store of a constructor would be dear. See countGuardsAsWritten().
    if (draft.opcode == Opcode::AreMembersUnchanged) {
        recordInterference(walker, effects.reads.restrictedTo(heaps));
        return false;
    }
    auto operands = draft.operands();
    auto object = std::ranges::find_if(operands, [&](Reference operand) { return mayBeObjectForSharedAccess(walker, operand); });
    if (effects.mayRunOtherCode()) {
        // It stays in its place, but a read by name needs the stub that is safe beside a writer.
        bool isByName = draft.opcode == Opcode::PropGet || (draft.opcode == Opcode::ElemGet && !walker.types().at(walker.typeOf(draft.propertyOperand())).isNumber());
        return isByName && !isUnpublishedForSharedAccess(walker, draft.objectOperand());
    }
    if (object != operands.end()) {
        // FinderOfStrayFaults sees to any other object, but never to one that was given.
        ValueID cell = cellOfStrayAccess(walker, *object);
        if (!m_operands.containsIf([&](const Operand& operand) { return operand.cell == cell || operand.checkedCell == cell; }) && !(cell && wasGiven(cell, false)))
            return false;
        // Other threads have only its prototypes, and a loop that makes it anew asks them anew.
        std::optional<uint32_t> loop = walker.innermostOpenLoop();
        if (isUnpublishedForSharedAccess(walker, *object) && !(heaps.contains(AbstractHeap::PrototypeLinks) && loop && walker.isInvariantInLoop(*loop, *object)))
            return false;
    }
    return touch(effects, heaps);
}

bool SharedAccessScope::meetsOtherThreadsAsForeseen(const Draft& draft, const Effects& effects)
{
    Walker& walker = m_walker;
    AbstractHeapSet heaps = this->heaps();

    if (effects.reads.contains(AbstractHeap::TypedArrayElements) && !effects.mayRunOtherCode())
        keepAwaitedReadOfViewInLoop(walker, m_value->id(), draft.operands());
    // A read by name off a shared holder keeps its own guard in the loop. For any other operation the loop has to count as ending it.
    if (m_mayReadMember && (m_value->opcode() != Opcode::PropGet || !heaps))
        touch(effects, { AbstractHeap::MemberGuards });
    if (draft.opcode == Opcode::AreMembersUnchanged || draft.opcode == Opcode::GetAssignedMember)
        return m_mayReadMember;
    if (testsOfSharedShapes.contains(draft.opcode))
        return effects.reads.containsAny(heaps);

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
            return false;
        heaps = mayPublish || ((!!heaps || mayStandForAccessor) && isSharedField(walker, { draft.layout(), draft.field() })) ? heapsOfSharedVariables : AbstractHeapSet { };
        break;
    case Opcode::CallList:
        // The callee answers for itself, and the list is read before it runs.
        if (ValueID list = draft.listOperand().isValue() ? cellOfSharedAccess(walker, draft.listOperand()).id() : ValueID(); list && !m_hasEnteredCallee && m_operands.containsIf([&](const Operand& operand) { return operand.wasFresh && operand.cell == list; }))
            return false;
        break;
    case Opcode::GetStaticFieldOrAbsent:
    case Opcode::PutStaticField:
        if (m_isShared)
            heaps.add(heapsOfSharedVariables);
        break;
    case Opcode::IsSlotFilled:
        // A shared one can fail for a filled slot (mayLeaveSlotUnderLock()), which only a test of the object makes up for.
        if (isUnpublishedForSharedAccess(walker, draft.objectOperand()))
            return false;
        break;
    case Opcode::GetSlot:
    case Opcode::PutSlot:
    case Opcode::GetValueAtSiteOrAbsent:
        if (isUnpublishedForSharedAccess(walker, draft.objectOperand()))
            return false;
        if (mayStandForAccessor && (draft.opcode == Opcode::GetValueAtSiteOrAbsent ? !!walker.plan().fieldsReadByGetters().maskUnder(walker.program(), draft.key()) : draft.key() != input.key())
            && isSharedValue(walker, input.objectOperand()))
            heaps.add(AbstractHeap::ObjectFields);
        break;
    default:
        static constexpr OpcodeSet readSecondList { Opcode::AppendElements, Opcode::AppendMembers, Opcode::AppendValuesOfMap, Opcode::AppendSpread, Opcode::AppendIterable, Opcode::TryCopyFilledElements, Opcode::TryPutElements, Opcode::CopyElements, Opcode::CopyElementsDown, Opcode::CountCopyableElements };
        if (draft.numberOfOperands() && operandKindOf(draft.opcode, 0) == OperandKind::Array && !readSecondList.contains(draft.opcode) && !effects.mayRunOtherCode() && isUnpublishedForSharedAccess(walker, draft.operand(0)))
            return false;
        // The prototypes of an unpublished object are shared all the same, and the stubs for one thread search them without a lock.
        if (m_isShared && (input.opcode() == Opcode::PropGet || input.opcode() == Opcode::ElemGet) && isUnpublishedForSharedAccess(walker, holderOfSharedAccess(walker, input)))
            heaps.add(AbstractHeap::NamedProperties);
        break;
    }
    return touch(effects, heaps);
}

// Such a read is moved and merged as in any program, and marked as shared when the walk has ended.
bool SharedAccessScope::isLeftToBurst(const Draft& draft, const Effects& effects) const
{
    if (!burstWhoseTurnsAreWalked(m_walker) || effects.mayRunOtherCode() || effects.writes.containsAny(heapsOfSharedObjects | heapsOfSharedVariables))
        return false;
    return (m_heapsLeftToBurst || testsOfSharedShapes.contains(draft.opcode)) && withoutWhatBurstHoists(m_walker, effects.reads.restrictedTo(heaps())).isEmpty();
}

void SharedAccessScope::willBuild(Draft& draft, const Effects& effects)
{
    draft.isShared = meetsOtherThreads(draft, effects) && !isLeftToBurst(draft, effects);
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
    std::optional<LocationMasks>& guards = keptBySharing(walker).guardsOfPublishedClasses;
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

// The test of a slot that leads to the block, if only pure operations stand behind it, up to and including `last`.
static ValueID testOfSlotRightInFrontOf(const Code& code, BlockID block, ValueID last, ValueID object, PropertyKeyID key)
{
    auto lastThatMatters = [&](ValueID id) {
        while (id && code.at(id).traits().isPure())
            id = code.at(id).previous;
        return id;
    };
    ValueID test = testOfSlotThatLeadsTo(code, block, object, key);
    return test && !lastThatMatters(last) && lastThatMatters(code.lastOperationOf(code.blockOf(test))) == test ? test : ValueID();
}

ValueID testOfSlotJustPassed(Walker& walker, Reference object, PropertyKeyID key)
{
    const Code& code = walker.code();
    return object.isValue() ? testOfSlotRightInFrontOf(code, walker.currentBlock(), code.lastOperationOf(walker.currentBlock()), object.id(), key) : ValueID();
}

static bool takesWordOfItsTest(Walker& walker, const Draft& read, ValueID record)
{
    const Code& code = walker.code();
    if (read.opcode != Opcode::GetSlot || code.at(record).opcode != Opcode::GetSlot || !isDeletedInSightAndReadInOneLoad(walker.program(), walker.facts(), walker.plan(), membersOf(walker.types(), read.receivers()), read.key()))
        return false;
    ValueID test = testOfSlotRightInFrontOf(code, code.blockOf(record), code.at(record).previous, code.at(record).objectOperand(), read.key());
    return test && code.at(test).receivers() == read.receivers();
}

void SharedAccessScope::didBuild(Walker& walker, const Draft& draft, const Effects& effects)
{
    SharedAccessScope* scope = current(walker);
    if (mayReceiveObject(walker, draft, effects) || (draft.opcode == Opcode::GetArrayElement && isInBurstOverLists(walker) && !isNumericStorage(draft.arrayStorage()))) {
        if (scope && scope->m_value && (draft.opcode == Opcode::GetAssignedMember || walker.m_sharing.ledger->readsMethodForLook))
            scope->m_hasReadMemberForLook = true;
        else
            forgetGuardsOfPublishedClasses(walker);
    }
    Entry entry { .kind = Entry::Kind::Fault, .opcode = draft.opcode, .record = ValueID(walker.code().numberOfValues() - 1) };
    bool isShared = draft.isShared || (scope && scope->isLeftToBurst(draft, effects) && scope->meetsOtherThreads(draft, effects));
    bool reliesOnBurst = isShared && burstWhoseTurnsAreWalked(walker) && !effects.mayRunOtherCode();
    if (isInBurst(walker) && walker.m_sharing.ledger->burst->unpublishedLists.containsIf([&](ValueID list) { return Bursts::mayPublish(walker.code(), entry.record, list); }))
        note(walker, Entry(entry));
    // Under a TestOfFirstStore too: the turns go on to use the value that was read for it.
    if (isInBurst(walker) && !effects.mayRunOtherCode()) {
        note(walker, { .kind = Entry::Kind::AccessInBurst, .opcode = draft.opcode, .locations = effects.reads, .record = entry.record, .writes = effects.writes.without(unobservableWriteHeaps), .reliesOnBurst = reliesOnBurst, .undoesStore = walker.isUndoingStores() });
        if (accessesSlotThatGoesByName(walker, draft) && !(reliesOnBurst && takesWordOfItsTest(walker, draft, entry.record)))
            note(walker, Entry(entry));
    }
    if (isShared) {
        // Another thread may have seen the store, so it cannot be taken back for the iteration to run again.
        if (scope->m_hasStored)
            walker.state().forbidRestart();
        scope->noteSharedHolder(draft, effects);
        if (reliesOnBurst)
            return;
        if (hasSafeFormForSharedAccess(draft) && !accessesSlotThatGoesByName(walker, draft) && (walker.m_openLoops.isEmpty() || !walker.isBuildingInPreheader()))
            return;
    } else {
        if (effects.mayRunOtherCode() || isNeverSharedAccess(draft) || walker.m_sharing.ledger->numberOfTestsOfFirstStores || walker.m_sharing.readsScalarizedResult)
            return;
        // The mirror of a name on a function is stored behind its operation. The plan has none for a shared store.
        if (draft.opcode == Opcode::PutStaticField && !walker.isUndoingStores())
            return;
        // An access that relies on it does not stand alone, and is found for that.
        if (draft.opcode == Opcode::HasArrayStorage && effects.writes.isEmpty())
            return;
        AbstractHeapSet heaps = testsOfSharedShapes.contains(draft.opcode) ? heapsOfSharedShapes : heapsOfSharedObjects | heapsOfSharedViews(walker);
        if (accessesOfSharedVariables.contains(draft.opcode)) {
            bool isOfSharedVariable = accessesOfSharedModuleVariables.contains(draft.opcode) ? isSharedVariable(walker, draft.variable())
                : isSharedField(walker, { draft.layout(), draft.field() }) && !isUnpublishedForSharedAccess(walker, draft.environmentOperand());
            if (!isOfSharedVariable)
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

// The analysis speaks of an operation and what it is given. An optimization that sees through a copy, or folds two operations
// into one, builds a stray access: one to an object for which the verdict of the operation being walked was never meant.

static ValueID cellOfStrayAccess(Walker& walker, Reference value)
{
    return value && value.isRecord() ? cellOfSharedAccess(walker, value).id() : ValueID();
}

// An optimization may load the holder again for itself. So an object goes by the path that it was loaded over, where that is known.
enum class StepOfPath : uint8_t { Variable, FieldOfEnvironment, Name, Element };
static constexpr unsigned mostStepsOfPath = 4;

static uint64_t pathBehind(uint64_t path, StepOfPath step, uint32_t which = 0)
{
    return ((std::rotl(path, 29) ^ (static_cast<uint64_t>(which) << 2 | std::to_underlying(step))) * 0x9E3779B97F4A7C15ull) >> 2 | 1ull << 62;
}

// Of a record or of an operation of the input. Zero if it is no load.
static uint64_t pathOfLoad(const Walker& walker, Opcode opcode, const auto& load, const auto& pathOfHolder)
{
    switch (opcode) {
    case Opcode::GetModuleVariable:
        return pathBehind(0, StepOfPath::Variable, load.variable().index());
    case Opcode::GetEnvironmentField:
        if (VariableID variable = walker.plan().promotedEnvironments().variableOf(load.layout(), load.field()))
            return pathBehind(0, StepOfPath::Variable, variable.index());
        return pathBehind(load.layout().index(), StepOfPath::FieldOfEnvironment, load.field());
    case Opcode::PrivateGet:
        return pathBehind(pathOfHolder(), StepOfPath::Name, fieldAt(walker.program(), FieldReference { load.layout(), load.field() }).key.bits());
    case Opcode::PropGet:
    case Opcode::GetSlot:
    case Opcode::GetSlotOrUndefined:
    case Opcode::GetValueAtSiteOrAbsent:
        return pathBehind(pathOfHolder(), StepOfPath::Name, load.key().bits());
    case Opcode::ElemGet:
    case Opcode::GetArrayElement:
    case Opcode::GetElementInStorageOrAbsent:
    case Opcode::GetOwnValueUnderKeyOrAbsent:
    case Opcode::GetValueUnderKeyOrAbsent:
        return pathBehind(pathOfHolder(), StepOfPath::Element);
    default:
        return 0;
    }
}

// No cell stands for the variables themselves.
static uint64_t pathOfCell(Walker& walker, ValueID cell, unsigned stepsLeft = mostStepsOfPath)
{
    if (!cell)
        return sharingKeyOfVariables;
    const Operation& load = walker.code().at(cell);
    uint64_t path = stepsLeft ? pathOfLoad(walker, load.opcode, load, [&] { return pathOfCell(walker, underlyingCellOf(walker.code(), load.operand(0)), stepsLeft - 1); }) : 0;
    return path ? path : sharingKeyOfCell(cell);
}

static uint64_t pathOfInput(Walker& walker, ValueID input, unsigned stepsLeft = mostStepsOfPath)
{
    const BodyIndex& index = walker.currentBodyIndex();
    if (ValueID read = index.stripCasts(input); stepsLeft && !index.isParameter(read)) {
        BodyValue load = index.value(read);
        if (uint64_t path = pathOfLoad(walker, load.opcode(), load, [&] { return pathOfInput(walker, load.operand(0), stepsLeft - 1); }))
            return path;
    }
    return pathOfCell(walker, cellOfStrayAccess(walker, walker.referenceBoundTo(input)), stepsLeft);
}

static ValueID cellThatOtherThreadsMayHave(Walker& walker, Reference value)
{
    return value && value.isRecord() && mayBeObjectForSharedAccess(walker, value) && !isUnpublishedForSharedAccess(walker, value) ? cellOfStrayAccess(walker, value) : ValueID();
}

const Walker::Frame* SharedAccessScope::frameOfInput() const
{
    const Walker::Frame* frame = m_value && m_numberOfFrames <= m_walker.m_frames.size() ? &m_walker.m_frames[m_numberOfFrames - 1] : nullptr;
    return frame && sharingSiteOf(frame->function, m_value->id()) == m_site ? frame : nullptr;
}

// The name that a value has behind a test may be the parameter of a join, and may lapse while the operation is built.
void SharedAccessScope::listOperands()
{
    m_value->forEachOperand([&](ValueID input, uint32_t) {
        m_operands.append({ input, cellOfStrayAccess(m_walker, m_walker.referenceBoundTo(input)), cellOfStrayAccess(m_walker, m_walker.referenceOf(input)) });
        if (ValueID cell = m_operands.last().cell; cell && m_isShared)
            m_operands.last().wasFresh = m_walker.state().isFresh(Reference::value(cell));
        if (Reference value = m_walker.checksProofs() ? m_walker.referenceOf(input) : Reference(); value && value.isValue())
            m_operands.last().knownFacts = knownCellFacts(m_walker, value);
    });
}

// The variable of a declared function is read anew for each use.
static bool isSameCellForStrayAccess(const Code& code, ValueID given, ValueID cell)
{
    return given == cell || (given && code.isConstant(given) && code.at(given).opcode == Opcode::GetModuleVariable && code.at(given).type == code.at(cell).type);
}

ValueID SharedAccessScope::findOperand(ValueID cell) const
{
    auto found = std::ranges::find_if(m_operands, [&](const Operand& operand) { return operand.checkedCell == cell || isSameCellForStrayAccess(m_walker.code(), operand.cell, cell); });
    return found != m_operands.end() && frameOfInput() ? found->input : ValueID();
}

static bool takesListOfArgumentsLast(const Function& function)
{
    return function.hasAny({ FunctionFlags::HasRestParameter, FunctionFlags::HasHiddenRest });
}

bool SharedAccessScope::wasGiven(ValueID cell, bool isSharedForm) const
{
    const Walker::Frame* frame = frameOfInput();
    if (!frame)
        return false;
    const Code& code = m_walker.code();
    // What it has made is its own. What it has loaded may be for an operation that follows.
    if (cell.index() >= m_firstRecord && (isSharedForm || pathOfCell(m_walker, cell) == sharingKeyOfCell(cell)))
        return true;
    const BodyIndex& index = *frame->index;
    if (ValueID operand = findOperand(cell)) {
        // To the analysis a rest list is a new one, whichever list the caller has lent for it.
        const Function& function = m_walker.program().at(frame->function);
        if (!takesListOfArgumentsLast(function) || index.stripCasts(operand) != index.block(entryBlock).parameter(function.numberOfEntryParameters() - 1))
            return true;
        const SharedAccessScope* call = m_outer;
        while (call && call->m_numberOfFrames >= m_numberOfFrames)
            call = call->m_outer;
        return !call || m_walker.facts().sharing().ofValue(frame->function, index, operand) == Sharing::Shared || call->wasGiven(cell, isSharedForm);
    }

    // The elements of a list that is made in sight may be passed in its place.
    bool isElement = false;
    auto searchLiteral = [&](ValueID input, uint32_t) {
        if (ValueID list = cellOfStrayAccess(m_walker, m_walker.referenceBoundIn(*frame, input)); list && code.at(list).opcode == Opcode::NewArray)
            isElement |= std::ranges::any_of(code.at(list).elementsOperands(), [&](ValueID element) { return element && underlyingCellOf(code, element) == cell; });
    };
    m_value->forEachOperand(searchLiteral);
    if (ValueID before(m_value->id().index() - !!m_value->id().index()); !index.isParameter(before) && index.opcodeOf(before) == Opcode::AppendSpread)
        index.value(before).forEachOperand(searchLiteral);
    return isElement;
}

void SharedAccessScope::noteOperands(Walker& walker, const BodyValue& value)
{
    SharingLedger& ledger = *walker.m_sharing.ledger;
    bool isShared = isSharedOperation(walker, value.id());
    if (!isShared && (!(accessesOfSharedNames | accessesOfSharedPrivateNames).contains(value.opcode()) || (!ledger.hasSharedOperands && !isSharedValue(walker, value.objectOperand()))))
        return;
    // In a shared built-in every value counts as shared. The operation that it is inlined for has said which are.
    if (walker.isUnreachable() || (walker.m_frames.size() > 1 && walker.facts().sharing().standsForBuiltin(walker.currentFunction())))
        return;
    Entry entry { .kind = isShared ? Entry::Kind::SharedOperand : Entry::Kind::ConfinedName, .opcode = value.opcode(), .locations = interferenceAtSharedAccess(walker, value), .block = walker.m_block };
    if (!isShared)
        entry.locations = entry.locations.restrictedTo(heapsOfSharedProperties);
    if (entry.locations.isEmpty())
        return;

    // What is said of a callee holds for all of its callers together.
    auto isConfinedInCaller = [&](ValueID cell) {
        for (const SharedAccessScope* scope = walker.m_sharing.scope; scope; scope = scope->m_outer) {
            ValueID argument = scope->m_numberOfFrames < walker.m_frames.size() ? scope->findOperand(cell) : ValueID();
            if (argument && walker.facts().sharing().ofValue(scope->frameOfInput()->function, *scope->frameOfInput()->index, argument) != Sharing::Shared)
                return true;
        }
        return false;
    };
    auto add = [&](ValueID input) {
        ValueID cell = cellThatOtherThreadsMayHave(walker, walker.referenceOf(input));
        if (!cell || (isShared && (!isSharedValue(walker, input) || isConfinedInCaller(cell))))
            return;
        for (uint64_t path : { pathOfCell(walker, cell), pathOfCell(walker, cellOfStrayAccess(walker, walker.referenceBoundTo(input))), pathOfInput(walker, input) })
            entry.paths.appendIfNotContains(path);
    };
    if (accessesOfSharedVariables.contains(value.opcode()))
        entry.paths.append(sharingKeyOfVariables);
    else if (accessesOfOneSharedObject.contains(value.opcode()))
        add(value.objectOperand());
    else if (value.opcode() == Opcode::AppendSpread)
        add(value.iterableOperand());
    else if (value.opcode() != Opcode::AppendElement && value.opcode() != Opcode::AppendHole)
        value.forEachOperand([&](ValueID operand, uint32_t) { add(operand); });
    if (entry.paths.isEmpty())
        return;
    ledger.hasSharedOperands |= isShared;
    note(walker, WTF::move(entry));
}

// Its users would take the shared object for the copy that the analysis saw.
void SharedAccessScope::checkAnswerIsNoSharedOperand()
{
    Walker& walker = m_walker;
    static constexpr OpcodeSet mayCopy { Opcode::Call, Opcode::CallList, Opcode::Construct, Opcode::ConstructList, Opcode::CopyObject };
    if (!m_isShared || !mayCopy.contains(m_value->opcode()) || m_hasEnteredCallee || isSharedValue(walker, m_value->id()))
        return;
    ValueID answer = cellThatOtherThreadsMayHave(walker, walker.referenceOf(m_value->id()));
    if (ValueID operand = answer ? findOperand(answer) : ValueID(); operand && isSharedValue(walker, operand))
        note(walker, { .kind = Entry::Kind::Fault, .opcode = m_value->opcode(), .site = m_site, .restraint = m_restraint });
}

static LocationMasks locationsOfStrayAccess(const Effects& effects, AbstractHeapSet heaps)
{
    LocationMasks locations = effects.reads.restrictedTo(heaps);
    locations.merge(effects.writes.restrictedTo(heaps));
    return locations;
}

void SharedAccessScope::noteStrayAccess(Walker& walker, const Draft& draft, const Effects& effects)
{
    // No shared access leans on these tests. See didBuild().
    if (walker.m_sharing.ledger->numberOfTestsOfFirstStores || testsOfSharedShapes.contains(draft.opcode) || (draft.opcode == Opcode::HasArrayStorage && effects.writes.isEmpty()))
        return;
    // The mirror of a name on a function, as in didBuild().
    if (draft.opcode == Opcode::PutStaticField && !current(walker) && !walker.isUndoingStores())
        return;
    // A result that is returned field by field has never escaped.
    bool readsSlot = draft.opcode == Opcode::GetSlot || draft.opcode == Opcode::IsSlotFilled;
    if (const ScalarizedResult* result = readsSlot && draft.standsForNoValueOfInput ? walker.plan().conventions().findScalarizedResult(walker.unit().function) : nullptr; result && std::ranges::contains(membersOf(walker.types(), draft.receivers()), result->layout))
        return;
    Entry entry { .kind = Entry::Kind::StrayAccess, .opcode = draft.opcode, .isSharedForm = draft.isShared, .locations = locationsOfStrayAccess(effects, heapsOfSharedObjects | heapsOfSharedViews(walker)) };
    entry.record = ValueID(walker.code().numberOfValues() - 1);
    Vector<Reference, 4> lookedInto;
    if (accessesOfSharedVariables.contains(draft.opcode)) {
        bool isOfSharedVariable = accessesOfSharedModuleVariables.contains(draft.opcode) ? isSharedVariable(walker, draft.variable())
            : isSharedField(walker, { draft.layout(), draft.field() }) && !isUnpublishedForSharedAccess(walker, draft.environmentOperand());
        entry.locations = locationsOfStrayAccess(effects, heapsOfSharedVariables);
        if (SharedAccessScope* scope = current(walker); draft.isShared || !isOfSharedVariable || (scope && scope->isOwnAccess(draft, entry.locations)))
            return;
        entry.cells.append(ValueID());
    } else if (draft.opcode == Opcode::CallDirect) {
        const SharingFacts& sharing = walker.facts().sharing();
        if (sharing.standsForBuiltin(draft.function()) && walker.program().at(draft.function()).captures.isEmpty()) {
            entry.isSharedForm = sharing.ofFunction(draft.function()) == Sharing::Shared;
            lookedInto.append(draft.operands());
        } else if (takesListOfArgumentsLast(walker.program().at(draft.function())) && draft.numberOfOperands()) {
            entry.lendsRestList = true;
            lookedInto.append(draft.operands().back());
        }
    } else if (!isNeverSharedAccess(draft)) {
        bool callsBuiltin = draft.opcode == Opcode::CallBuiltin || draft.opcode == Opcode::CallInline;
        for (uint32_t index = 0; index < draft.numberOfOperands(); ++index) {
            if (callsBuiltin || !operandUsesOf(draft.opcode, index).containsOnly({ OperandUse::Retains, OperandUse::Returns, OperandUse::Calls }))
                lookedInto.append(draft.operand(index));
        }
    }
    noteStrayAccess(walker, WTF::move(entry), lookedInto.span());
}

void SharedAccessScope::noteStrayAccess(Walker& walker, Entry&& entry, std::span<const Reference> lookedInto)
{
    if (entry.locations.isEmpty())
        return;
    // The code of a built-in has the verdict of the operation that it is inlined for.
    const SharingFacts& sharing = walker.facts().sharing();
    size_t numberOfFrames = walker.m_frames.size();
    while (numberOfFrames > 1 && sharing.standsForBuiltin(walker.m_frames[numberOfFrames - 1].function))
        --numberOfFrames;
    SharedAccessScope* around = walker.m_sharing.scope;
    while (around && around->m_numberOfFrames > numberOfFrames)
        around = around->m_outer;
    SharedAccessScope* scope = around && around->m_numberOfFrames == numberOfFrames ? around : nullptr;
    const Walker::Frame* frame = scope ? scope->frameOfInput() : nullptr;
    bool isOfSharedOperation = frame && sharing.ofOperation(frame->function, *frame->index, scope->m_value->id()) == Sharing::Shared;
    bool isInBuiltin = numberOfFrames < walker.m_frames.size();
    bool isCodeForOneThread = isInBuiltin ? sharing.ofFunction(walker.currentFunction()) != Sharing::Shared : entry.opcode == Opcode::CallDirect && !entry.isSharedForm && !entry.lendsRestList;

    // A built-in and an iteration reach what their operands hold.
    static constexpr OpcodeSet readWhatIsBehindIterator { Opcode::IteratorOpen, Opcode::IteratorResume, Opcode::IteratorClose, Opcode::StepArrayIterator, Opcode::StepMapIterator, Opcode::StepSetIterator };
    if (entry.isSharedForm && isOfSharedOperation && (isInBuiltin || entry.opcode == Opcode::CallBuiltin || readWhatIsBehindIterator.contains(scope->m_value->opcode())))
        return;
    // In a shared form it reads later than the program does, but corrupts nothing. Only a build that is verified fails for that.
    if (entry.isSharedForm && walker.m_way == WalkMode::Closed && !walker.verifiesCode())
        return;

    for (Reference operand : lookedInto) {
        if (ValueID cell = cellThatOtherThreadsMayHave(walker, operand); cell && (!scope || (isOfSharedOperation && isCodeForOneThread) || !scope->wasGiven(cell, entry.isSharedForm)))
            entry.cells.append(cell);
    }
    if (entry.cells.isEmpty())
        return;
    if (SharingSite loop = scope ? 0 : currentLoop(walker, false)) {
        entry.site = loop;
        entry.restraint = walker.m_sharing.ledger->restraints.get(loop);
    } else if (around) {
        entry.site = around->m_site;
        entry.restraint = around->m_restraint;
    }
    note(walker, WTF::move(entry));
}

// A stray access is at fault if a shared operation of the unit is given the same object, in front of it or behind it.
class FinderOfStrayFaults {
public:
    using Entry = SharingLedger::Entry;

    FinderOfStrayFaults(Walker& walker, std::span<const Entry> entries)
        : m_walker(walker)
        , m_code(walker.code())
        , m_entries(entries)
    {
        for (const Entry& entry : entries) {
            for (uint64_t path : entry.paths) {
                Holder& holder = m_holders.add(path, Holder { }).iterator->value;
                (entry.kind == Entry::Kind::SharedOperand ? holder.shared : holder.confined).append(&entry);
            }
        }
    }

    Vector<const Entry*> find()
    {
        Vector<const Entry*> faults;
        for (const Entry& entry : m_entries) {
            if (entry.kind == Entry::Kind::StrayAccess && !isLeftToBurst(entry) && isFault(entry))
                faults.append(&entry);
        }
        return faults;
    }

private:
    struct Holder {
        Vector<const Entry*> shared;
        Vector<const Entry*> confined;
        std::optional<BitVector> blocksBehindShared;
    };

    uint64_t keyOf(ValueID cell) const { return pathOfCell(m_walker, cell); }

    bool isLeftToBurst(const Entry& access) const
    {
        auto delaysStore = [&](const auto& closed) { return closed.second.undoingStores.contains(access.record); };
        return access.beginOfBurst && access.record && (m_code.at(access.record).hasSharedMark() || SharedAccesses::ledgerOf(m_walker)->closedBursts.containsIf(delaysStore));
    }

    bool isFault(const Entry& access)
    {
        Vector<ValueID, 8> cells;
        HashSet<uint64_t> seen;
        auto add = [&](ValueID cell) {
            if (seen.add(keyOf(cell)).isNewEntry)
                cells.append(cell);
        };
        for (ValueID accessed : access.cells) {
            add(accessed);
            while (!cells.isEmpty()) {
                ValueID cell = cells.takeLast();
                if (races(access, accessed, cell))
                    return true;
                if (!cell || m_code.isConstant(cell) || m_code.at(cell).opcode != Opcode::Parameter)
                    continue;
                size_t place = m_code.at(m_code.blockOf(cell)).placeOfParameter(cell);
                m_code.forEachIncomingEdgeUnsealed(m_code.blockOf(cell), [&](const Edge& edge) {
                    if (ValueID argument = place < edge.arguments().size() ? edge.arguments()[place] : ValueID())
                        add(underlyingCellOf(m_code, argument));
                });
            }
        }
        return false;
    }

    bool races(const Entry& access, ValueID accessed, ValueID cell)
    {
        auto holder = m_holders.find(keyOf(cell));
        if (holder == m_holders.end())
            return false;
        LocationMasks behind;
        LocationMasks ahead;
        for (const Entry* shared : holder->value.shared) {
            if (shared < &access)
                behind.merge(shared->locations);
            else if (!access.isSharedForm && !access.lendsRestList && (!access.nest || access.nest == shared->nest))
                ahead.merge(shared->locations);
        }
        behind.intersect(access.locations);
        ahead.intersect(access.locations);
        if (behind.isEmpty() && ahead.isEmpty())
            return false;

        // Names race one by one. But an access may also be confined because the object is not published yet.
        LocationMasks confined;
        LocationMasks confinedBehindShared;
        for (ValueID named : { accessed, cell }) {
            auto names = m_holders.find(keyOf(named));
            for (const Entry* name : names == m_holders.end() ? std::span<const Entry* const>() : std::as_const(names->value.confined).span()) {
                if (name > &access)
                    confined.merge(name->locations);
                if (isBehindShared(*name, cell, holder->value))
                    confinedBehindShared.merge(name->locations);
            }
        }
        confined.merge(confinedBehindShared);
        return !behind.isSubsetOf(confinedBehindShared) || !ahead.isSubsetOf(confined);
    }

    bool isBehindShared(const Entry& name, ValueID cell, Holder& holder)
    {
        if (!holder.blocksBehindShared) {
            holder.blocksBehindShared.emplace();
            BlockID whereItIsAnother = !cell || m_code.isConstant(cell) || keyOf(cell) != sharingKeyOfCell(cell) ? BlockID() : m_code.blockOf(cell);
            auto blocks = holder.shared.map([](const Entry* shared) { return shared->block; });
            while (!blocks.isEmpty()) {
                m_code.forEachEdgeOf(blocks.takeLast(), [&](EdgeID, const Edge& edge) {
                    if (edge.to && edge.to != whereItIsAnother && !holder.blocksBehindShared->set(edge.to.index()))
                        blocks.append(edge.to);
                });
            }
        }
        size_t numberInFront = std::ranges::lower_bound(holder.shared, &name) - holder.shared.begin();
        return holder.blocksBehindShared->get(name.block.index()) || (numberInFront && holder.shared[numberInFront - 1]->block == name.block);
    }

    Walker& m_walker;
    const Code& m_code;
    std::span<const Entry> m_entries;
    HashMap<uint64_t, Holder> m_holders;
};

void SharedAccesses::beginUnit(Walker& walker)
{
    if (!walker.m_sharing.ledger)
        walker.m_sharing.ledger = std::make_shared<SharingLedger>();
}

bool SharedAccesses::walkThroughChain(Walker& walker, const BodyValue& value)
{
    if (auto* burst = value.opcode() == Opcode::LoopHint ? burstWhoseTurnsAreWalked(walker) : nullptr; burst && burst->frameIndex + 1 == walker.m_frames.size()) {
        SharedAccessScope::note(walker, { .kind = SharingLedger::Entry::Kind::TurnOfBurst, .opcode = value.opcode(), .block = walker.m_block });
        return false;
    }
    noteObjectsHandedOn(walker, value);
    return SharedAccessScope(walker, sharingSiteOf(walker.currentFunction(), value.id())).walk(value);
}

void SharedAccesses::enterLoopHead(Walker& walker, BlockID inputHead)
{
    SharedAccessScope scope(walker, sharingSiteOf(walker.currentFunction(), inputHead));
    std::optional<SetForScope<PartOfBurst>> otherCopy;
    if (auto* burst = walker.m_sharing.ledger->burst; burst && burst->part == PartOfBurst::Front)
        otherCopy.emplace(burst->part, PartOfBurst::OtherCopy);
    walker.enterLoopHeadForOneThread(inputHead);
}

// Nothing if a burst would not pay. A field or a variable is soon read again, unless a view or a key comes out of it, or the string of a charCodeAt().
static LocationMasks whatBurstHoists(const Walker& walker, BlockID inputHead, const SharingLedger::Loop& loop)
{
    const BodyIndex& index = walker.currentBodyIndex();
    if (loop.touched.isEmpty() || loop.holdsLoopsOfCallees || index.loop(index.loopOf(inputHead)).numberOfLoopsWithin != 1)
        return { };
    auto turnsHoldAnyOf = [&](OpcodeSet opcodes) {
        return std::ranges::any_of(index.membersOf(index.loopOf(inputHead)), [&](BlockID member) {
            return std::ranges::any_of(index.block(member).values(), [&](BodyValue value) { return opcodes.contains(value.opcode()); });
        });
    };

    LocationMasks hoistable = differenceOfSharedLocations(loop.touched.restrictedTo(heapsOfSharedNames | heapsOfSharedViews(walker) | AbstractHeapSet { AbstractHeap::NamedProperties }), loop.stored);
    if (loop.touched.containsAny(heapsOfSharedLists))
        hoistable.add(heapsOfSharedLists);
    else if (hoistable.isEmpty() || !(turnsHoldAnyOf(accessesUnderComputedKeys) || (hoistable.containsAny(heapsOfSharedVariables) && turnsHoldAnyOf({ Opcode::Call }))))
        return { };
    if (loop.touched.containsAny({ AbstractHeap::ObjectFields, AbstractHeap::TypedArrayStorage }))
        hoistable.add(heapsOfSharedShapes);
    return hoistable;
}

// Literals that the loop only fills and reads. The state has let them leave, since the generic copy may hand them to an accessor.
static Vector<ValueID, 2> listsThatBurstKeepsUnpublished(Walker& walker, BlockID inputHead)
{
    static constexpr OpcodeSet accesses { Opcode::ElemGet, Opcode::ElemSet, Opcode::PropGet };
    const BodyIndex& index = walker.currentBodyIndex();
    const Code& code = walker.code();
    Vector<ValueID, 2> lists;
    Vector<ValueID, 2> handedOn;
    auto noteUse = [&](ValueID operand, bool isHolder) {
        ValueID input = operand ? index.stripCasts(operand) : ValueID();
        Reference cell = input && input.index() < index.block(inputHead).firstParameter().index() ? cellOfSharedAccess(walker, walker.referenceOf(input)) : Reference();
        if (cell && cell.isValue() && code.at(cell.id()).opcode == Opcode::NewArray)
            (isHolder ? lists : handedOn).appendIfNotContains(cell.id());
    };
    for (BlockID member : index.membersOf(index.loopOf(inputHead))) {
        for (BodyValue value : index.block(member).values()) {
            ValueID holder = accesses.contains(value.opcode()) ? value.objectOperand() : value.opcode() == Opcode::Call ? value.thisValueOperand() : ValueID();
            if (index.stripCasts(value.id()) == value.id() && value.opcode() != Opcode::RequireObjectCoercible)
                value.forEachOperand([&](ValueID operand, uint32_t) { noteUse(operand, operand == holder); });
        }
    }
    lists.removeAllMatching([&](ValueID list) { return handedOn.contains(list) || walker.isUnreachable() || !Bursts::isUnpublishedUpTo(code, list, { walker.currentBlock() }); });
    return lists;
}

static void forgetInFrontOfBurst(Walker& walker, const LocationMasks& locations)
{
    Effects interference = Effects::none();
    interference.writes = locations;
    uint32_t restartMark = walker.state().restartMark();
    walker.state().invalidate(interference, [&](Reference holder) { return !isUnpublishedForSharedAccess(walker, holder); }, [](LayoutID, PropertyKeyID) { return true; });
    walker.state().restoreRestartMark(restartMark);
}

std::optional<bool> SharedAccesses::tryVersionLoopAsBurst(Walker& walker, BlockID inputHead, const LoopPreview& preview, std::span<const Reference> entering)
{
    static constexpr unsigned mostWalksForBursts = 4;
    SharingLedger& ledger = *walker.m_sharing.ledger;
    if (SharingLedger::OpenBurst* open = ledger.burst; isInBurst(walker)) {
        if (!open->begin || open->part == PartOfBurst::Turns)
            return std::nullopt;
        // This is the copy for another kind of storage, which is a burst of its own.
        SetForScope otherCopy(open->part, PartOfBurst::OtherCopy);
        return walker.tryVersionLoop(inputHead, *open->previewWithInterference, entering);
    }

    SharingSite site = sharingSiteOf(walker.currentFunction(), inputHead);
    CopyOfLoop copy { site, computeHash(walker.m_ordinalOfCopyOfLoop, walker.code().inlineFrames()[walker.m_frames.last().inlineFrame].callPosition, walker.m_walksCopyThatAsksCountersAlone, walker.m_walksCopyForAnotherKindOfStorage) };
    SharingLedger::Loop loop = ledger.loops.get(site);
    LocationMasks hoistable = whatBurstHoists(walker, inputHead, loop);
    if (hoistable.isEmpty() || ledger.copiesWithoutBursts.contains(copy) || ledger.numberOfWalksForBursts >= mostWalksForBursts)
        return std::nullopt;
    if (walker.m_summaryHasUninlinedCall || walker.m_coldCopyDepth || preview.effects.maySuspend || walker.m_inputs.options.checksEffects || (walker.m_walksCopyThatAsksCountersAlone && hoistable.containsAny(heapsOfSharedLists)))
        return std::nullopt;
    ledger.burstsTried.appendIfNotContains(copy);
    loop.touched.merge(hoistable);


    const LocationMasks readInPlace = ledger.readInPlace.get(site);
    loop.stored.merge(readInPlace);
    auto withoutInterference = [&](Effects effects) {
        effects.writes.merge(readInPlace);
        if (!effects.mayRunOtherCode())
            effects.writes = differenceOfSharedLocations(effects.writes, differenceOfSharedLocations(loop.touched, loop.stored));
        return effects;
    };
    auto previewOfBurst = makeUniqueWithoutFastMallocCheck<LoopPreview>(preview);
    previewOfBurst->effects = withoutInterference(preview.effects);
    Vector<ValueID, 2> unpublishedLists = listsThatBurstKeepsUnpublished(walker, inputHead);
    // Only the generic copy grows them.
    if (!unpublishedLists.isEmpty())
        loop.stored.remove(AbstractHeapSet { AbstractHeap::ArrayStorage, AbstractHeap::ArrayCapacity });
    SetForScope quietEffects(walker.m_effectsOutsideArmsOfRow, withoutInterference(walker.m_effectsOutsideArmsOfRow));
    SharingLedger::OpenBurst burst { copy, walker.m_frames.size() - 1, inputHead, &preview, loop.touched, hoistable, WTF::move(unpublishedLists), readInPlace };
    SetForScope isOpen(ledger.burst, &burst);
    forgetInFrontOfBurst(walker, loop.touched);
    return walker.tryVersionLoop(inputHead, *previewOfBurst, entering);
}

bool SharedAccesses::burstPaysByItself(Walker& walker)
{
    return isInBurst(walker) && !isInBurstOverLists(walker) && !walker.m_sharing.ledger->burst->begin;
}

void SharedAccesses::beginFrontOfBurst(Walker& walker)
{
    SharingLedger::OpenBurst* burst = walker.m_sharing.ledger->burst;
    if (!isInBurst(walker) || burst->begin || walker.isUnreachable())
        return;
    SharedAccessScope::recordInterference(walker, burst->touched);
    if (Reference begin = walker.build(Draft(Opcode::BeginBurst, walker.m_origin))) {
        burst->begin = begin.id();
        SharedAccessScope::note(walker, { .kind = SharingLedger::Entry::Kind::BeginOfBurst, .opcode = Opcode::BeginBurst, .locations = burst->hoistable, .cells = burst->unpublishedLists });
    }
}

void SharedAccesses::walkTypedCopyOfLoop(Walker& walker, BlockID inputHead, std::span<const Reference> entering)
{
    std::optional<SetForScope<PartOfBurst>> turns;
    if (auto* burst = walker.m_sharing.ledger->burst; burst && burst->part == PartOfBurst::Front && burst->begin)
        turns.emplace(burst->part, PartOfBurst::Turns);
    walker.walkCopyOfLoop(inputHead, entering);
}

Reference SharedAccesses::readForGuessOfBurst(Walker& walker, const ScopedLambda<Reference()>& read)
{
    SetForScope readsForGuess(walker.m_sharing.ledger->readsForGuess, true);
    return read();
}

Reference SharedAccesses::readMethodForLook(Walker& walker, Draft&& read, const Effects& effects)
{
    SetForScope readsMethod(walker.m_sharing.ledger->readsMethodForLook, true);
    return walker.build(WTF::move(read), &effects);
}

Reference SharedAccesses::guessAtLengthInFrontOfBurst(Walker& walker, Reference list, Origin origin)
{
    Draft read(Opcode::GetArrayLength, origin);
    walker.chooseConservativeFields(read);
    read.setArrayOperand(list);
    Reference length = readForGuessOfBurst(walker, [&] { return walker.build(WTF::move(read)); });
    forgetInFrontOfBurst(walker, LocationMasks(AbstractHeapSet { AbstractHeap::ArrayLengths, AbstractHeap::LoweredArrayLengths }));
    return length;
}

void SharedAccesses::didConfirmGuessOfBurst(Walker& walker, Reference guessed)
{
    walker.m_sharing.ledger->burst->confirmedGuesses.append(cellOfSharedAccess(walker, guessed));
}

bool mayGuessSharedField(Walker& walker, const BodyValue& read, Reference object)
{
    Type type = walker.types().at(walker.typeOf(object));
    return type.isObject() && type.hasOnlyLayouts() && !isFieldOfUnknownObject(walker, read, object) && !sharedAccessGoesByName(walker, membersOf(walker.types(), type.layouts), read.key(), false);
}

// The length is often read before anything asks for the storage.
void SharedAccesses::holdListForItsLength(Walker& walker, Reference list)
{
    static constexpr auto purity = Walker::IterationPurity::KnownEffectsOnly;
    SharedAccessScope* scope = burstWhoseTurnsAreWalked(walker) ? SharedAccessScope::current(walker) : nullptr;
    if (!scope || !scope->heaps().contains(AbstractHeap::ArrayLengths) || walker.isUnreachable() || walker.isBuildingInPreheader() || walker.facts().sharing().mayRestrictObjects())
        return;
    if (findHoistedArrayGuard(walker, list) || !walker.isInvariantInSpecializedVersion(list, purity))
        return;
    Reference isHeld;
    {
        Walker::SpecializedPreheaderScope inFront(walker, true, purity);
        Draft hold(Opcode::HoldListForBurst, walker.m_origin);
        hold.setArrayOperand(list);
        isHeld = walker.build(WTF::move(hold));
    }
    walker.tryBranchInPreheader(isHeld, true, purity);
}

// Behind the loop's test if that only reads, since a loop is unrolled only if its head holds nothing else.
static BlockID blockOfGuardOfBurst(const BodyIndex& index, BlockID head)
{
    static constexpr OpcodeSet mayStore { Opcode::ElemSet, Opcode::PropSet, Opcode::PrivateSet, Opcode::PutModuleVariable, Opcode::PutEnvironmentField, Opcode::Call };
    BodyTerminator end = index.terminator(head);
    if (end.kind() != TerminatorKind::Branch || std::ranges::any_of(index.block(head).values(), [](BodyValue value) { return mayStore.contains(value.opcode()); }))
        return head;
    bool takenStays = index.isInLoop(end.taken().block(), index.loopOf(head));
    if (takenStays == index.isInLoop(end.notTaken().block(), index.loopOf(head)))
        return head;
    return takenStays ? end.taken().block() : end.notTaken().block();
}

void SharedAccesses::beginBlock(Walker& walker, BlockID input)
{
    const SharingLedger::OpenBurst* burst = burstWhoseTurnsAreWalked(walker);
    if (!burst || burst->frameIndex + 1 != walker.m_frames.size() || input != blockOfGuardOfBurst(walker.currentBodyIndex(), burst->inputHead))
        return;
    if (!walker.isIterationEffectFree() || walker.m_versionedLoops.last().frameIndex != burst->frameIndex || walker.m_versionedLoops.last().inputHead != burst->inputHead)
        return;
    Reference goesOn = walker.build(Draft(Opcode::BurstGoesOn, walker.m_origin));
    if (!goesOn || walker.isUnreachable())
        return;
    SharedAccessScope::note(walker, { .kind = SharingLedger::Entry::Kind::TurnOfBurst, .opcode = Opcode::BurstGoesOn, .record = goesOn.id(), .block = walker.m_block });
    BlockID turn = walker.addBlock();
    BlockID ended = walker.addBlock(BlockFrequency::Rare);
    walker.branch(goesOn, turn, ended);
    walker.continueIn(ended);
    walker.restartIteration();
    walker.continueIn(turn);
}

uint32_t SharedAccesses::beginStretch(Walker& walker)
{
    return walker.m_sharing.ledger->numberOfVisits;
}

void SharedAccesses::didPass(Walker& walker, ValueID input, uint32_t stretch)
{
    noteObjectsHandedOn(walker, walker.currentBodyIndex().value(input));
    const SharingLedger& ledger = *walker.m_sharing.ledger;
    bool isShared = isSharedOperation(walker, input);
    if (walker.isUnreachable() || walker.hasFailed() || (!isShared && !ledger.hasSharedOperands) || ledger.lastVisits.get(sharingSiteOf(walker.currentFunction(), input)) > stretch)
        return;
    BodyValue value = walker.currentBodyIndex().value(input);
    SharedAccessScope::noteOperands(walker, value);
    if (!isShared)
        return;
    SharedAccessScope::noteReadInBurst(walker, value, ledger.numberOfVisits, walker.code().numberOfValues());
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
    SetForScope isPrivate(walker.m_sharing.buildsForOneThread, true);
    return walker.build(WTF::move(draft));
}

ValueID currentSharedOperation(Walker& walker)
{
    SharedAccessScope* scope = SharedAccessScope::current(walker);
    return scope ? scope->operationIfShared() : ValueID();
}

bool wasBuiltForCurrentOperation(Walker& walker, Reference value)
{
    SharedAccessScope* scope = SharedAccessScope::current(walker);
    return scope && scope->hasBuilt(value.id());
}

bool otherThreadsMayFailRepeatedTest(Walker& walker, ValueID id)
{
    const Operation& test = walker.code().at(id);
    // Any thread can end a guard, even by a store to an instance that only it has.
    if (test.opcode == Opcode::AreMembersUnchanged)
        return true;
    static constexpr OpcodeSet testsOfOneFact { Opcode::IsPristine, Opcode::HasStructureOfClass, Opcode::PassesStoresAbove };
    Reference object = (testsOfOneFact | testsOfSharedShapes).contains(test.opcode) ? Reference::value(test.operand(0)) : Reference();
    if (!object || isUnpublishedForSharedAccess(walker, object))
        return false;
    // The tests of a burst stand until its next pause. The generic copy of the loop has the checks.
    if (isInBurst(walker) && (currentSharedOperation(walker) || !burstWhoseTurnsAreWalked(walker)))
        return true;
    SharedAccessScope* scope = SharedAccessScope::current(walker);
    if (!scope || !testsOfOneFact.contains(test.opcode))
        return false;
    return scope->keepsShapeOfSharedList() || scope->hasMadeSharedTest(object, { test.opcode }, id.index());
}

bool readsLengthOfSharedView(Walker& walker, Reference view)
{
    ValueID operation = currentSharedOperation(walker);
    if (!operation || heapsOfSharedViews(walker) || !isOnlyViewsForSharedAccess(walker, walker.typeOf(view)) || isUnpublishedForSharedAccess(walker, view))
        return false;
    BodyValue read = walker.currentBodyIndex().value(operation);
    return read.opcode() == Opcode::PropGet && read.key() == walker.program().keyOf(BuiltinNames::length);
}

bool isSharedOperandOfUnsharedOperation(Walker& walker, Reference object)
{
    SharedAccessScope* scope = SharedAccessScope::current(walker);
    return scope && scope->handsOnSharedObject(object);
}

OptionSet<CellFact> factsFromSharedTestsOfCurrentOperation(Walker& walker, Reference object)
{
    SharedAccessScope* scope = SharedAccessScope::current(walker);
    if (!scope || !scope->hasMadeSharedTest(object, testsOfSharedShapes, walker.code().numberOfValues()))
        return { };
    return knownCellFacts(walker, object) - scope->factsFromEarlierOperations(object);
}

void SharedAccesses::willBuild(Walker& walker, Draft& draft, const Effects& effects)
{
    draft.isShared = false;
    if (walker.m_sharing.ledger->readsForGuess)
        draft.isShared = effects.reads.containsAny(heapsOfSharedObjects);
    else if (SharedAccessScope* scope = SharedAccessScope::current(walker))
        scope->willBuild(draft, effects);
}

void SharedAccesses::willBuild(Walker& walker, TerminatorDraft& draft, const Effects& effects)
{
    SharedAccessScope* scope = SharedAccessScope::current(walker);
    draft.isShared = scope && scope->touch(effects, scope->heaps());
    if (draft.kind == TerminatorKind::TryCallInline)
        SharedAccessScope::noteStrayAccess(walker, { .kind = SharingLedger::Entry::Kind::StrayAccess, .opcode = Opcode::CallInline, .isSharedForm = draft.isShared, .locations = locationsOfStrayAccess(effects, heapsOfSharedObjects | heapsOfSharedViews(walker)) }, draft.operands());
}

void SharedAccesses::didBuild(Walker& walker, const Draft& draft, const Effects& effects)
{
    uint32_t place = walker.m_block.index() < walker.m_preheaderDepths.size() ? walker.m_preheaderDepths[walker.m_block.index()] : 0;
    if (place && place <= walker.m_openLoops.size() && walker.m_openLoops[place - 1].keepsAccessesInTurns && !locationsOfStrayAccess(effects, Bursts::heapsThatThreadsChange).isEmpty()) {
        const Walker::OpenLoop& left = walker.m_openLoops[place - 1];
        const Walker::Frame& frame = walker.m_frames[left.frame];
        SharingSite loop = sharingSiteOf(frame.function, frame.index->loop(left.loop).head);
        SharedAccessScope::note(walker, { .kind = SharingLedger::Entry::Kind::Fault, .opcode = draft.opcode, .site = loop, .restraint = walker.m_sharing.ledger->restraints.get(loop) });
    }
    if (walker.m_sharing.ledger->readsForGuess)
        return;
    SharedAccessScope::didBuild(walker, draft, effects);
    SharedAccessScope::noteStrayAccess(walker, draft, effects);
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

// The operand of the call whose type leaves no other callee. Wherever its value is at hand, the analysis has seen that value and has followed the call.
static ValueID operandThatSettlesCallee(Walker& walker, const BodyValue& call, FunctionID callee, NOESCAPE const ScopedLambda<bool(ValueID)>& isAtHand)
{
    const BodyIndex& index = walker.currentBodyIndex();
    ValueID called = call.opcode() == Opcode::Call ? index.stripCasts(call.calleeOperand()) : ValueID();
    if (!called)
        return { };
    auto typeOf = [&](ValueID input) {
        Reference name = isAtHand(input) ? walker.referenceOf(input) : Reference();
        // A constant may stand for what a turn has loaded or tested.
        bool isOwnName = name && (!name.isConstant() || (index.isParameter(input) && index.blockOf(input) == entryBlock && name == walker.referenceBoundTo(input)));
        TypeID type = !isOwnName ? TypeID() : name.isRecord() ? walker.ownTypeOf(name) : walker.typeOf(name);
        return type && !walker.types().at(type).primitives ? type : TypeID();
    };
    if (!index.isParameter(called) && index.opcodeOf(called) == Opcode::PropGet && call.thisValueOperand()) {
        ValueID receiver = index.stripCasts(call.thisValueOperand());
        TypeID type = typeOf(receiver);
        auto layouts = type && walker.types().at(type).hasOnlyLayouts() ? membersOf(walker.types(), walker.types().at(type).layouts) : std::span<const LayoutID>();
        if (layouts.size() != 1)
            return { };
        if (!walker.plan().slots().findField(walker.program(), layouts[0], index.value(called).key()))
            return receiver;
    }
    TypeID type = typeOf(called);
    return type && singleFunctionOf(walker.types(), walker.types().at(type)) == callee ? called : ValueID();
}

uint32_t SharedAccesses::numberOfLoopsThatChooseCallee(Walker& walker, const BodyValue& call, FunctionID callee)
{
    const SharingFacts& sharing = walker.facts().sharing();
    uint32_t count = walker.m_openLoops.size();
    if (!count || sharing.standsForBuiltin(callee))
        return 0;

    // To the analysis, a callback is called by the operation that calls the built-in.
    const size_t top = walker.m_frames.size() - 1;
    size_t caller = top;
    ValueID site = call.id();
    while (walker.m_frames[caller].callCopied && sharing.standsForBuiltin(walker.m_frames[caller].function))
        site = walker.m_frames[caller--].callCopied;
    FollowedCall followed = sharing.hasFollowed(walker.m_frames[caller].function, *walker.m_frames[caller].index, site, callee);
    if (followed == FollowedCall::Always)
        return 0;
    if (followed == FollowedCall::ForSomeReceivers) {
        ValueID input = caller == top ? receiverOfFollowedCall(call) : ValueID();
        Reference receiver = input ? walker.referenceOf(input) : Reference();
        if (!input || (receiver && (!receiver.isRecord() || !walker.isInvariantInLoop(count - 1, cellOfSharedAccess(walker, receiver)))))
            return 0;
    }

    ValueID operand = operandThatSettlesCallee(walker, call, callee, [](ValueID) { return true; });
    Reference settling = operand ? walker.referenceOf(operand) : Reference();
    size_t firstFrame = settling.isConstant() ? top : caller == top ? 0 : caller + 1;
    while (settling && count && walker.m_openLoops[count - 1].frame >= firstFrame && (!settling.isValue() || walker.isInvariantInLoop(count - 1, settling)))
        --count;
    return count;
}

void SharedAccesses::willInline(Walker& walker, const BodyValue& call, FunctionID callee)
{
    for (uint32_t loop = numberOfLoopsThatChooseCallee(walker, call, callee); loop--;) {
        if (!walker.m_openLoops[loop].keepsAccessesInTurns)
            walker.m_openLoops.changeable(loop).keepsAccessesInTurns = true;
    }
}

void SharedAccesses::noteObjectsHandedOn(Walker& walker, const BodyValue& value)
{
    static constexpr OpcodeSet calls { Opcode::Call, Opcode::CallList, Opcode::Construct, Opcode::ConstructList };
    if (walker.m_openLoops.isEmpty() || !(calls | accessesOfOneSharedObject).contains(value.opcode()) || walker.isUnreachable() || walker.hasFailed())
        return;
    ValueID callee = calls.contains(value.opcode()) ? value.calleeOperand() : ValueID();
    ValueID receiver = callee ? receiverOfFollowedCall(value) : value.objectOperand();
    ValueID taker = receiver && mayBeObjectForSharedAccess(walker, walker.referenceOf(receiver)) ? receiver : callee;
    if (!taker)
        return;
    const BodyIndex& index = walker.currentBodyIndex();
    Reference name = walker.referenceOf(taker);
    TypeID type = walker.ownTypeOf(name);
    // No table tells which built-ins a call was followed into.
    bool mayPickBuiltin = callee && type && walker.types().at(type).traitsOfNamed.contains(ObjectTrait::IsBuiltin) && (walker.referenceBoundTo(taker).isValue() || index.isParameter(index.stripCasts(taker)));
    if (!mayPickBuiltin && !walker.facts().sharing().lacksObjectsSomewhere(walker.currentFunction(), index, taker))
        return;
    bool isObject = !mayPickBuiltin && name.isValue() && type && !walker.types().at(type).primitives;
    value.forEachOperand([&](ValueID operand, uint32_t) {
        Reference handed = operand && operand != callee && operand != receiver ? walker.referenceOf(operand) : Reference();
        for (uint32_t loop = handed && mayBeObjectForSharedAccess(walker, handed) ? walker.m_openLoops.size() : 0; loop--;) {
            if (!walker.m_openLoops[loop].keepsAccessesInTurns && !(isObject && walker.isInvariantInLoop(loop, name)))
                walker.m_openLoops.changeable(loop).keepsAccessesInTurns = true;
        }
    });
}

bool SharedAccesses::mayLookAheadInto(Walker& walker, const BodyValue& call, FunctionID callee)
{
    const SharingFacts& sharing = walker.facts().sharing();
    const BodyIndex& index = walker.currentBodyIndex();
    if (sharing.standsForBuiltin(callee) || sharing.hasFollowed(walker.currentFunction(), index, call.id(), callee) == FollowedCall::Always)
        return true;
    BlockID here = walker.m_frames.last().block;
    auto isAtHand = [&](ValueID input) { return index.blockOf(input) != here && index.dominates(index.blockOf(input), here); };
    return operandThatSettlesCallee(walker, call, callee, isAtHand) && !numberOfLoopsThatChooseCallee(walker, call, callee);
}

bool SharedAccesses::mayAskOnlyForLayoutHere(Walker& walker)
{
    return walker.accessesSharedState() && !walker.m_openLoops.isEmpty() && walker.isBuildingInPreheader() && !isInBurst(walker);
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
        if (entry.kind > Kind::Fault)
            continue;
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

static bool mayStillTellListsApart(const SharingLedger& ledger, SharingSite loop)
{
    return ledger.readInPlace.get(loop).contains(AbstractHeap::Elements) && !ledger.loopsThatTellListsApart.contains(loop);
}

static std::shared_ptr<SharingLedger> ledgerBehind(const SharingLedger& ledger, std::span<const CopyOfLoop> burstsAtFault = { })
{
    auto next = std::make_shared<SharingLedger>();
    next->restraints = ledger.restraints;
    next->copiesWithoutBursts = ledger.copiesWithoutBursts;
    next->readInPlace = ledger.readInPlace;
    next->loopsThatTellListsApart = ledger.loopsThatTellListsApart;
    bool givesUpBurst = false;
    for (CopyOfLoop copy : burstsAtFault) {
        if (mayStillTellListsApart(ledger, copy.first)) {
            next->loopsThatTellListsApart.add(copy.first);
            next->readInPlace.set(copy.first, ledger.readInPlace.get(copy.first).without({ AbstractHeap::Elements }));
            continue;
        }
        next->copiesWithoutBursts.add(copy);
        givesUpBurst = true;
    }
    next->numberOfWalksForAliases = ledger.numberOfWalksForAliases;
    next->numberOfWalksForBursts = ledger.numberOfWalksForBursts + givesUpBurst;
    next->numberOfEarlierWalks = ledger.numberOfEarlierWalks + burstsAtFault.empty();
    return next;
}

// Marks all in the burst that meets other threads, whatever it was built for. Such a read is no fault.
static bool closeBurst(Walker& walker, const SharingLedger::Entry& begin, std::span<const SharingLedger::Entry> entriesBehind, Vector<const SharingLedger::Entry*>& faults)
{
    using Entry = SharingLedger::Entry;
    SharingLedger& ledger = *SharedAccesses::ledgerOf(walker);
    Code& code = walker.code();
    auto entries = entriesBehind | std::views::filter([&](const Entry& entry) { return entry.beginOfBurst == begin.beginOfBurst; });
    auto holderOf = [&](ValueID id) { return code.at(id).numberOfOperands() && code.at(id).operand(0) ? underlyingCellOf(code, code.at(id).operand(0)) : ValueID(); };

    Bursts::Burst burst { .begin = begin.beginOfBurst, .unpublishedLists = begin.cells };
    BitVector holders;
    for (const Entry& entry : entries) {
        if (entry.kind == Entry::Kind::AccessInBurst && burst.unpublishedLists.contains(holderOf(entry.record)))
            burst.blocksThatUseUnpublishedLists.append(code.blockOf(entry.record));
        if (entry.kind == Entry::Kind::TurnOfBurst || entry.reliesOnBurst)
            burst.blocksThatRelyOnIt.append(entry.record ? code.blockOf(entry.record) : entry.block);
        if (ValueID holder = entry.reliesOnBurst ? holderOf(entry.record) : ValueID())
            holders.set(holder.index());
        for (ValueID cell : entry.kind == Entry::Kind::SharedInput ? entry.cells.span() : std::span<const ValueID>())
            holders.set(cell.index());
    }
    if (!Bursts::findBlocks(code, burst))
        return false;
    auto undoesElement = [](const Entry& entry) { return entry.undoesStore && entry.writes.containsAny(heapsOfSharedLists); };
    if (std::ranges::any_of(entries, [&](const Entry& entry) { return undoesElement(entry) && holders.get(holderOf(entry.record).index()); })) {
        // Lists are told apart by their slots, so all are held.
        for (const Entry& entry : entries) {
            if (undoesElement(entry))
                burst.undoingStores.append(entry.record);
            else if (entry.kind == Entry::Kind::AccessInBurst && Bursts::accessesOfHeldLists.contains(entry.opcode))
                holders.set(holderOf(entry.record).index());
        }
    }
    faults.removeAllMatching([&](const Entry* fault) {
        if (burst.undoingStores.contains(fault->record))
            return true;
        if (fault->kind != Entry::Kind::AccessForAnother || fault->beginOfBurst != burst.begin || !Bursts::contains(code, burst, fault->record))
            return false;
        if (!Bursts::hints.contains(fault->opcode) && (code.at(fault->record).traits().mayWriteObservableState() || !fault->locations.isSubsetOf(begin.locations)))
            return false;
        for (ValueID cell : fault->cells)
            holders.set(cell.index());
        return true;
    });

    for (const Entry& entry : entries) {
        if (entry.kind == Entry::Kind::TurnOfBurst && entry.record)
            code.markShared(entry.record);
        if (entry.kind != Entry::Kind::AccessInBurst)
            continue;
        if (!Bursts::contains(code, burst, entry.record)) {
            if (entry.reliesOnBurst)
                return false;
            continue;
        }
        ledger.bursts->noteAccess(entry.record, entry.locations, entry.writes);
        const Operation& access = code.at(entry.record);
        bool isShared = entry.locations.overlaps(begin.locations) || entry.writes.overlaps(begin.locations);
        if (accessesOfSharedModuleVariables.contains(access.opcode))
            isShared = isShared && isSharedVariable(walker, access.variable());
        else if (accessesOfSharedEnvironments.contains(access.opcode))
            isShared = isShared && isSharedField(walker, { access.layout(), access.field() });
        else if (ValueID holder = holderOf(entry.record); holder && !entry.locations.contains(AbstractHeap::ObjectFields))
            isShared &= holders.get(holder.index());
        // See meetsOtherThreads(). Such an object may be unpublished.
        if (isShared && access.opcode == Opcode::IsSlotFilled && !holders.get(holderOf(entry.record).index())
            && std::ranges::any_of(membersOf(walker.types(), access.receivers()), [&](LayoutID layout) { return walker.plan().layout(layout).fieldsMayLeaveSlotsUnderLock; }))
            return false;
        if (isShared || entry.reliesOnBurst)
            code.markShared(entry.record);
    }
    Vector<const Entry*> reads;
    for (const Entry& entry : entries) {
        if (entry.kind != Entry::Kind::ReadInBurst)
            continue;
        // An operation ends behind those that are walked in its arms.
        size_t place = reads.reverseFindIf([&](const Entry* earlier) { return earlier->visit <= entry.visit; }) + 1;
        reads.insert(place, &entry);
    }
    burst.readsOfTurn = reads.map([](const Entry* read) { return Bursts::Read { read->record, read->locations, read->cells[0], read->cells[1], read->followsOwnStore }; });
    burst.loadsInPlace = !ledger.readInPlace.get(begin.burst.first).isEmpty();
    burst.tellsListsApart = ledger.loopsThatTellListsApart.contains(begin.burst.first);
    Bursts::addEnds(code, burst);
    if (!ledger.bursts->delayUndoableStores(code, burst))
        return false;
    ledger.closedBursts.append({ begin.burst, WTF::move(burst) });
    return true;
}

static Vector<CopyOfLoop> closeBursts(Walker& walker, std::span<const SharingLedger::Entry> entries, Vector<const SharingLedger::Entry*>& faults)
{
    SharingLedger& ledger = *SharedAccesses::ledgerOf(walker);
    Vector<CopyOfLoop> atFault;
    for (size_t place = 0; place < entries.size(); ++place) {
        if (entries[place].kind != SharingLedger::Entry::Kind::BeginOfBurst)
            continue;
        if (!ledger.bursts)
            ledger.bursts = std::make_shared<Bursts>();
        if (!closeBurst(walker, entries[place], entries.subspan(place + 1), faults)) {
            dataLogLnIf(logsFaultsOfSharedAccesses, "no burst at "_s, RawHex(entries[place].burst.first), ": it has another entry, or a store cannot be delayed"_s);
            atFault.append(entries[place].burst);
        }
    }
    for (const SharingLedger::Entry* fault : faults) {
        if (fault->burst.first && atFault.appendIfNotContains(fault->burst))
            dataLogLnIf(logsFaultsOfSharedAccesses, "no burst at "_s, RawHex(fault->burst.first), ": "_s, nameOf(fault->opcode), fault->kind == SharingLedger::Entry::Kind::Fault ? " does not stand alone"_s : " is built ahead"_s);
        // The copies of a loop learn from each other what to read in front.
        for (CopyOfLoop tried : ledger.burstsTried) {
            if (!fault->burst.first && tried.first == fault->site && atFault.appendIfNotContains(tried))
                dataLogLnIf(logsFaultsOfSharedAccesses, "no burst at "_s, RawHex(tried.first), ": "_s, nameOf(fault->opcode), " is built ahead of another copy"_s);
        }
    }
    walker.code().setBursts(ledger.bursts);
    return atFault;
}

std::shared_ptr<SharingLedger> SharedAccesses::ledgerForNextWalkBehindSweep(Walker& walker)
{
    const SharingLedger& ledger = *walker.m_sharing.ledger;
    static constexpr unsigned mostWalksForAliases = 4;
    Vector<CopyOfLoop> atFault;
    Vector<std::pair<SharingSite, LocationMasks>> aliases;
    for (const auto& [copy, burst] : ledger.closedBursts) {
        LocationMasks aliased;
        String fault = ledger.bursts->findFault(walker.program(), walker.plan(), walker.types(), walker.code(), burst, aliased);
        dataLogLnIf(logsFaultsOfSharedAccesses, fault.isNull() ? "a burst at "_s : "no burst at "_s, RawHex(copy.first), ": "_s, fault.isNull() ? emptyString() : fault);
        // A row that is loaded again has to be held again, so at first only numbers are.
        if (aliased.contains(AbstractHeap::Elements) && !ledger.readInPlace.get(copy.first).contains(AbstractHeap::Elements)) {
            aliased.remove(AbstractHeapSet { AbstractHeap::Elements });
            aliased.add(AbstractHeap::Elements, ~cellHoldingElementsMask);
        }
        if (aliased.contains(AbstractHeap::Elements) && mayStillTellListsApart(ledger, copy.first))
            atFault.append(copy);
        else if (!aliased.isSubsetOf(ledger.readInPlace.get(copy.first)) && ledger.numberOfWalksForAliases < mostWalksForAliases)
            aliases.append({ copy.first, aliased });
        else if (!fault.isNull())
            atFault.append(copy);
    }
    if (atFault.isEmpty() && aliases.isEmpty()) {
        ledger.bursts->countAddedUses(walker.code());
        return nullptr;
    }
    auto next = ledgerBehind(ledger, atFault.span());
    next->numberOfEarlierWalks = ledger.numberOfEarlierWalks;
    next->numberOfWalksForAliases += !aliases.isEmpty();
    for (const auto& [loop, aliased] : aliases)
        next->readInPlace.add(loop, LocationMasks()).iterator->value.merge(aliased);
    return next;
}

std::shared_ptr<SharingLedger> SharedAccesses::ledgerForNextWalk(Walker& walker, WalkMode& way)
{
    static constexpr unsigned mostWalksOfUnit = 8;
    const SharingLedger& ledger = *walker.m_sharing.ledger;
    std::span<const SharingLedger::Entry> entries = ledger.entries.span().first(walker.m_numberOfSharingEntries);
    Vector<const SharingLedger::Entry*> faults = findFaultsOfSharedAccesses(entries);
    if (Vector<CopyOfLoop> burstsAtFault = closeBursts(walker, entries, faults); !burstsAtFault.isEmpty())
        return ledgerBehind(ledger, burstsAtFault.span());
    if (faults.isEmpty() && ledger.hasSharedOperands) {
        faults = FinderOfStrayFaults(walker, entries).find();
        if (auto inBurst = std::ranges::find_if(faults, [](auto* fault) { return !!fault->burst.first; }); inBurst != faults.end())
            return ledgerBehind(ledger, singleElementSpan((*inBurst)->burst));
    }
    if (faults.isEmpty())
        return nullptr;

    // What a loop has built ahead is usually why the operations in it are at fault.
    Vector<SharingSite> nestsAtFault;
    for (const SharingLedger::Entry* fault : faults) {
        if (fault->site & sharingSiteIsLoop)
            nestsAtFault.appendIfNotContains(fault->nest);
    }

    auto next = ledgerBehind(ledger);
    bool closesUnit = next->numberOfEarlierWalks == mostWalksOfUnit;
    bool hasRestrained = false;
    for (const SharingLedger::Entry* fault : faults) {
        bool isLoop = fault->site & sharingSiteIsLoop;
        if (!isLoop && way != WalkMode::Closed && nestsAtFault.contains(fault->nest))
            continue;
        dataLogLnIf(logsFaultsOfSharedAccesses, nameOf(fault->opcode), fault->kind == SharingLedger::Entry::Kind::Fault ? " does not stand alone at "_s : fault->kind == SharingLedger::Entry::Kind::StrayAccess ? " strays at "_s : " is built ahead at "_s, RawHex(fault->site), " under restraint "_s, std::to_underlying(fault->restraint));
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
    return callAccessesSharedState(walker, walker.currentFunction()) && !isInBurst(walker) && std::ranges::any_of(receivers, [&](LayoutID layout) {
        std::optional<FieldIndex> field = walker.plan().slots().findField(walker.program(), layout, key);
        return field && isSharedField(walker, { layout, *field });
    });
}

bool wasAccessedAsSharedList(Walker& walker, Reference list)
{
    const SharingLedger* ledger = SharedAccesses::ledgerOf(walker);
    return ledger && !isInBurst(walker) && list && list.isRecord() && ledger->sharedLists.contains({ SharedAccessScope::currentLoop(walker, true), sharingKeyOfCell(cellOfSharedAccess(walker, list).id()) });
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
    if (!isSharedOperation(walker, read.id()) || isInBurst(walker))
        return false;
    if (read.opcode() == Opcode::GetEnvironmentField)
        return isSharedField(walker, { read.layout(), read.field() });
    return read.opcode() == Opcode::GetModuleVariable && isSharedVariable(walker, read.variable());
}

bool mustReadBindingInEachTurn(const Walker& walker, VariableID variable, FieldReference otherwise)
{
    return !isInBurst(walker) && (variable ? isSharedVariable(walker, variable) : otherwise.layout && isSharedField(walker, otherwise));
}

bool isSharedValue(const Walker& walker, ValueID input)
{
    return walker.hasThreads() && walker.facts().sharing().ofValue(walker.currentFunction(), walker.currentBodyIndex(), input) == Sharing::Shared && !SharedAccessScope::isInBuiltinCalledForOneThread(walker);
}

ValueID testThatLeadsToCurrentBlock(Walker& walker)
{
    const Code& code = walker.code();
    ValueID test;
    unsigned numberOfEdges = 0;
    code.forEachIncomingEdgeUnsealed(walker.currentBlock(), [&](const Edge& edge) {
        const Terminator& end = code.at(edge.from).terminator;
        test = !numberOfEdges++ && end.kind == TerminatorKind::Branch && &edge == &code.at(end.taken()) ? end.conditionOperand() : ValueID();
    });
    return code.at(walker.currentBlock()).isLoopHead ? ValueID() : test;
}

bool wasJustFoundPristine(Walker& walker, Reference list)
{
    const Code& code = walker.code();
    ValueID test = list && list.isValue() ? testThatLeadsToCurrentBlock(walker) : ValueID();
    if (!test || code.at(test).opcode != Opcode::IsPristine || !code.at(test).aspects().contains(PristineAspects::Storage) || underlyingCellOf(code, code.at(test).operand(0)) != underlyingCellOf(code, list.id()))
        return false;
    for (ValueID id = code.lastOperationOf(walker.currentBlock()); id; id = code.at(id).previous) {
        if (code.at(id).traits().mayRunOtherCode() || code.at(id).traits().mayWriteObservableState())
            return false;
    }
    return true;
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
