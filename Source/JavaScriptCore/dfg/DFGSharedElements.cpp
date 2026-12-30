/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "DFGSharedElements.h"

#if ENABLE(DFG_JIT)

#include "AOTOwnership.h"
#include "CommonSlowPaths.h"
#include "CompileForSize.h"
#include "DFGClobberize.h"
#include "DFGDoesGC.h"
#include "DFGGraph.h"
#include "DFGInsertionSet.h"
#include "DFGOperations.h"
#include "DFGPhase.h"
#include "DFGSharedHeap.h"
#include "DFGSlowPathGenerator.h"
#include "DFGSpeculativeJIT.h"
#include "ElementAssembler.h"
#include "FrameTracers.h"
#include "JSArrayIterator.h"
#include "JSCInlines.h"
#include "JSStringIterator.h"
#include "JSCellButterfly.h"
#include "JSSentinel.h"
#include "LoopHolds.h"
#include "ThreadRestriction.h"
#include <wtf/IndexMap.h>

IGNORE_WARNINGS_BEGIN("frame-address")

namespace JSC::DFG {

SharedElementAccess SharedElementAccess::of(Node* node)
{
    return std::bit_cast<SharedElementAccess>(node->sharedElementAccessWord());
}

SpeculatedType SharedElementAccess::resultType() const
{
    switch (kind) {
    case Kind::Length:
    case Kind::IndexOf:
        return SpecInt32Only;
    case Kind::Has:
    case Kind::Includes:
    case Kind::Advance:
        return SpecBoolean;
    case Kind::Put:
    case Kind::PutDirect:
        return SpecNone;
    case Kind::Push:
        return SpecBytecodeNumber;
    case Kind::Get:
    case Kind::Pop:
    case Kind::Shift:
    case Kind::Next:
        break;
    }
    if (doesAnything() || (shape != Int32Shape && shape != DoubleShape))
        return SpecHeapTop;
    SpeculatedType type = shape == Int32Shape ? SpecInt32Only : SpecDoubleReal;
    if (miss == Miss::GivesUndefined)
        type |= givesDouble ? SpecDoublePureNaN : SpecOther;
    return type;
}

// Whatever went wrong, these make the next compilation choose a more general form.
ExitKind SharedElementAccess::exitKind() const
{
    if (kind == Kind::IndexOf || kind == Kind::Includes)
        return BadCache;
    if (!hasIndex() || kind == Kind::Advance)
        return ExoticObjectMode;
    return miss == Miss::GivesUndefined ? NegativeIndex : LoadFromHole;
}

static JSValue resultForAbsence(SharedElementAccess access)
{
    if (access.kind == SharedElementAccess::Kind::Has)
        return jsBoolean(false);
    return access.givesDouble ? jsNaN() : jsUndefined();
}

BEGIN_COMPILE_FOR_SIZE

void SharedElementAccess::dump(PrintStream& out) const
{
    out.print(kind, "+"_s, IndexingTypeDump(shape), "+"_s, miss);
}

MacroAssembler::JumpList SharedElementAccess::emit(AssemblyHelpers& jit, JSGlobalObject* globalObject, GPRReg object, GPRReg index, GPRReg bits, GPRReg result, GPRReg scratch1, GPRReg scratch2) const
{
    if (shape == NoIndexingShape && !isOfArrayStorage && !isOfUndecided && kind != Kind::Length && kind != Kind::Advance)
        return jit.jump();

    auto privacy = static_cast<ElementAssembler::IsPrivate>(isPrivate);
    auto load = [&] {
        MacroAssembler::JumpList done;
        if (!isOfArrayStorage) {
            auto failed = kind == Kind::Length ? ElementAssembler::loadLength(jit, object, result, scratch1) : ElementAssembler::loadElementOfTestedShape(jit, shape, object, index, result, scratch1);
            if (!expectsMovingElements)
                return failed;
            done.append(jit.jump());
            failed.link(&jit);
        }
        auto failed = kind == Kind::Length ? ElementAssembler::loadMovingLength(jit, object, result, scratch1) : ElementAssembler::loadMovingElement(jit, isOfArrayStorage ? ArrayStorageShape : shape, object, index, result, scratch1);
        done.link(&jit);
        return failed;
    };
    MacroAssembler::JumpList failed;
    switch (kind) {
    case Kind::Length:
    case Kind::Push:
        if (kind == Kind::Length)
            failed = load();
        else if (isOfArrayStorage)
            failed = ElementAssembler::addToArrayStorage(jit, globalObject, object, std::nullopt, bits, result, scratch1, privacy);
        else
            failed = ElementAssembler::push(jit, shape, object, bits, result, scratch1, privacy);
        jit.or64(MacroAssembler::TrustedImm64(JSValue::NumberTag), result);
        return failed;
    case Kind::Get:
    case Kind::Has: {
        auto originalStructure = [&](IndexingType mode) { return globalObject->originalArrayStructureForIndexingType(IsArray | mode)->id(); };
        MacroAssembler::JumpList done;
        if (isOfUndecided) {
            failed.append(jit.branchTest32(MacroAssembler::Signed, index));
            // An earlier read may have found an element by either half of the header.
            failed.append(jit.branchTest8(MacroAssembler::NonZero, MacroAssembler::Address(object, JSCell::indexingTypeAndMiscOffset()), MacroAssembler::TrustedImm32(ThreadLocks::heldBit | (IndexingShapeMask & ~UndecidedShape))));
            failed.append(jit.branch32(MacroAssembler::NotEqual, MacroAssembler::Address(object, JSCell::structureIDOffset()), MacroAssembler::TrustedImm32(originalStructure(UndecidedShape).bits())));
        } else {
            failed = load();
            if (kind == Kind::Has)
                jit.move(MacroAssembler::TrustedImm32(JSValue::ValueTrue), result);
            if (miss != Miss::GivesUndefined)
                return failed;
            done.append(jit.jump());
            failed.link(&jit);
            failed = ElementAssembler::testForAbsence(jit, shape, originalStructure(shape), originalStructure(shape | CopyOnWrite), object, index, scratch1, scratch2, privacy);
        }
        jit.move(MacroAssembler::TrustedImm64(JSValue::encode(resultForAbsence(*this))), result);
        // The miss is newer than the last invalidation point.
        done.append(jit.branchIfInlineWatchpointSetIsStillValid(globalObject->arrayPrototypeChainIsSaneWatchpointSet(), scratch1));
        failed.append(jit.jump());
        done.link(&jit);
        return failed;
    }
    case Kind::Pop:
        return ElementAssembler::pop(jit, shape, object, result, scratch1, scratch2, privacy);
    case Kind::Put:
    case Kind::PutDirect:
        if (isOfArrayStorage) {
            failed = ElementAssembler::overwriteInArrayStorage(jit, object, index, bits, scratch1, scratch2);
            if (doesAnything()) {
                auto done = jit.jump();
                failed.link(&jit);
                failed = jit.branchTest64(MacroAssembler::NonZero, scratch2);
                failed.append(ElementAssembler::addToArrayStorage(jit, globalObject, object, index, bits, scratch1, scratch2, privacy));
                done.link(&jit);
            }
        } else
            failed = ElementAssembler::storeElement(jit, shape, doesAnything() || appends ? ElementAssembler::Bound::Vector : ElementAssembler::Bound::Length, object, index, bits, scratch1, scratch2, privacy);
        break;
    case Kind::Advance:
        failed = ElementAssembler::advanceIterator(jit, object, index, bits, scratch1, scratch2);
        break;
    case Kind::IndexOf:
    case Kind::Includes:
    case Kind::Shift:
    case Kind::Next:
        RELEASE_ASSERT_NOT_REACHED();
    }
    jit.move(MacroAssembler::TrustedImm32(JSValue::ValueTrue), result);
    return failed;
}

END_COMPILE_FOR_SIZE

static JSValue getSharedElementWithoutEffects(JSGlobalObject* globalObject, JSObject* object, int32_t index, SharedElementAccess access)
{
    if (index < 0)
        return { };
    SharedCellLocker locker { object };
    if (access.shape != NoIndexingShape && (object->indexingType() & IndexingShapeMask) != access.shape)
        return { };
    if (JSValue element = object->tryGetIndexQuickly(static_cast<unsigned>(index))) {
        if (access.kind == SharedElementAccess::Kind::Has)
            return jsBoolean(true);
        return access.shape == DoubleShape ? jsDoubleNumber(element.asNumber()) : element;
    }
    if (access.miss == SharedElementAccess::Miss::Exits || hasAnyArrayStorage(object->indexingType()) || !globalObject->isOriginalArrayStructure(object->structure()) || !globalObject->arrayPrototypeChainIsSane())
        return { };
    return resultForAbsence(access);
}

static bool tryStoreWithinVector(VM& vm, JSObject* object, unsigned index, JSValue value, IndexingType shape)
{
    CellLocker locker { object };
    if ((object->indexingMode() & (IndexingShapeMask | CopyOnWrite)) != shape || index >= object->butterfly()->vectorLength())
        return false;
    object->setIndexQuickly(vm, index, value);
    return true;
}

static bool tryAppend(JSGlobalObject* globalObject, JSObject* object, unsigned index, JSValue value, IndexingType shape)
{
    CellLocker locker { object };
    if (object->indexingType() != (IsArray | shape) || isCopyOnWrite(object->indexingMode()) || index != object->butterfly()->publicLength())
        return false;
    uncheckedDowncast<JSArray>(object)->pushInline(globalObject, value);
    return true;
}

static ALWAYS_INLINE JSValue findElement(Butterfly* butterfly, int32_t start, bool isIncludes, NOESCAPE const Invocable<bool(JSValue)> auto& matches)
{
    auto elements = unsafeMakeSpan(butterfly->indexingPayload<EncodedJSValue>(), butterfly->publicLength());
    int32_t length = elements.size();
    for (int32_t index = start < 0 ? std::max(0, length + start) : start; index < length; ++index) {
        if (matches(JSValue::decode(WTF::atomicLoad<MemoryOrder::Acquire>(&elements[index]))))
            return isIncludes ? jsBoolean(true) : jsNumber(index);
    }
    return isIncludes ? jsBoolean(false) : jsNumber(-1);
}

// Those never change, and have no holes.
static JSCellButterfly* tryGetElementsOfLiteral(JSGlobalObject* globalObject, JSObject* array)
{
    if (array->structure() != globalObject->originalArrayStructureForIndexingType(CopyOnWriteArrayWithContiguous))
        return nullptr;
    WTF::loadLoadFence();
    Butterfly* butterfly = array->butterflyWithoutLock();
    WTF::loadLoadFence();
    if (ThreadLocks::wordOf(array).load() & ThreadLocks::heldBit || array->structure() != globalObject->originalArrayStructureForIndexingType(CopyOnWriteArrayWithContiguous))
        return nullptr;
    return JSCellButterfly::fromButterfly(butterfly);
}

static NEVER_INLINE JSValue searchSharedElements(JSGlobalObject* globalObject, VM& vm, JSObject* array, int32_t start, JSValue wanted, bool isIncludes)
{
    JSCellButterfly* literal = tryGetElementsOfLiteral(globalObject, array);
    EnsureStillAliveScope keepsLiteral(literal);
    std::optional<SharedCellLocker> locker;
    if (!literal) {
        locker.emplace(array);
        if (!hasContiguous(array->indexingType()) || !globalObject->isOriginalArrayStructure(array->structure()) || !globalObject->arrayPrototypeChainIsSane())
            return { };
    }
    Butterfly* butterfly = literal ? literal->toButterfly() : array->butterfly();

    auto scope = DECLARE_THROW_SCOPE(vm);
    if (!wanted.isString()) {
        return findElement(butterfly, start, isIncludes, [&](JSValue element) {
            bool isSame = isIncludes ? sameValueZero(globalObject, wanted, element ? element : jsUndefined()) : element && JSValue::strictEqual(globalObject, wanted, element);
            return scope.exception() || isSame;
        });
    }

    JSString* string = asString(wanted);
    unsigned length = string->length();
    if (literal && JSCellButterfly::isOnlyAtomStringsStructure(vm, butterfly)) {
        if (StringImpl* atom = string->tryGetValueImpl(); atom && atom->isAtom())
            return findElement(butterfly, start, isIncludes, [=](JSValue element) { return asString(element)->getValueImpl() == atom; });
        // In a list of words, lengths are equal too often for a branch to be predicted.
        constexpr unsigned longestWord = 64;
        constexpr unsigned shortestList = 8;
        if (length <= longestWord && literal->length() >= shortestList && !string->isNonSubstringRope()) {
            auto view = string->view(globalObject);
            RETURN_IF_EXCEPTION(scope, { });
            return findElement(butterfly, start, isIncludes, [&, hash = view->hash()](JSValue element) {
                StringImpl* atom = asString(element)->getValueImpl();
                return atom->hash() == hash && equal(StringView(*atom), view.data);
            });
        }
    }
    return findElement(butterfly, start, isIncludes, [&](JSValue element) {
        if (!element || !element.isString() || asString(element)->length() != length)
            return false;
        bool isSame = element == wanted || asString(element)->equalInline(globalObject, string);
        return scope.exception() || isSame;
    });
}

static JSValue accessSharedElements(JSGlobalObject* globalObject, VM& vm, JSObject* object, int32_t index, int64_t bits, SharedElementAccess access)
{
    using enum SharedElementAccess::Kind;
    auto value = [&] { return access.shape == DoubleShape ? jsDoubleNumber(std::bit_cast<double>(bits)) : JSValue::decode(bits); };
    auto name = [&] { return Identifier::from(vm, index); };

    switch (access.kind) {
    case Length: {
        JSValue length = jsNumber(object->getArrayLength());
        return length.isInt32() && !isRestrictedToThread(object) ? length : JSValue();
    }
    case Get:
        if (!access.doesAnything())
            return getSharedElementWithoutEffects(globalObject, object, index, access);
        return index < 0 ? object->get(globalObject, name()) : object->get(globalObject, static_cast<unsigned>(index));
    case Has:
        if (!access.doesAnything())
            return getSharedElementWithoutEffects(globalObject, object, index, access);
        return jsBoolean(index < 0 ? object->hasProperty(globalObject, name()) : object->hasProperty(globalObject, static_cast<unsigned>(index)));
    case Put:
    case PutDirect:
        if (index < 0 && (access.appends || !access.doesAnything()))
            return { };
        if (!access.doesAnything())
            return object->tryOverwriteElement(vm, index, value()) || (access.appends && tryStoreWithinVector(vm, object, index, value(), access.shape)) ? jsUndefined() : JSValue();
        if (access.appends && tryAppend(globalObject, object, index, value(), access.shape))
            return jsUndefined();
        if (index < 0) {
            PutPropertySlot slot(object, access.isStrict);
            if (access.kind == PutDirect)
                CommonSlowPaths::putDirectWithReify(vm, globalObject, object, name(), value(), slot);
            else
                JSValue(object).putInline(globalObject, name(), value(), slot);
        } else if (access.kind == PutDirect)
            object->putDirectIndex(globalObject, static_cast<unsigned>(index), value(), 0, access.isStrict ? PutDirectIndexShouldThrow : PutDirectIndexShouldNotThrow);
        else
            object->putByIndexInline(globalObject, static_cast<unsigned>(index), value(), access.isStrict);
        return jsUndefined();
    case Push:
    case Pop: {
        CellLocker locker { object };
        if (isRestrictedToThread(object))
            return { };
        auto* array = uncheckedDowncast<JSArray>(object);
        if (access.kind == Pop)
            return array->pop(globalObject);
        array->pushInline(globalObject, value());
        return jsNumber(array->length());
    }
    case Shift:
        return uncheckedDowncast<JSArray>(object)->fastShift(vm);
    case IndexOf:
    case Includes:
        return searchSharedElements(globalObject, vm, object, index, value(), access.kind == Includes);
    case Advance:
        if (auto* iterator = dynamicDowncast<JSStringIterator>(object)) {
            CellLocker locker { iterator };
            if (iterator->index() != jsNumber(index))
                return { };
            iterator->setIndex(value().asInt32());
            return jsBoolean(true);
        }
        return uncheckedDowncast<JSArrayIterator>(object)->tryAdvance(index, value().asInt32()) ? jsBoolean(true) : JSValue();
    case Next: {
        JSValue next;
        return uncheckedDowncast<JSArrayIterator>(object)->nextOfArrayLike(globalObject, next) ? next : vm.fastArraySentinel();
    }
    }
    RELEASE_ASSERT_NOT_REACHED();
}

JSC_DEFINE_JIT_OPERATION(operationAccessSharedElements, EncodedJSValue, (JSGlobalObject* globalObject, JSObject* object, int32_t index, int64_t bits, uint32_t accessAsWord))
{
    assumeThreadsEnabledIs<true>();
    VM& vm = globalObject->vm();
    CallFrame* callFrame = DECLARE_CALL_FRAME(vm);
    JITOperationPrologueCallFrameTracer tracer(vm, callFrame);
    auto scope = DECLARE_THROW_SCOPE(vm);

    auto access = std::bit_cast<SharedElementAccess>(accessAsWord);
    if (!access.doesAnything())
        LoopHolds::releaseVectors(vm);
    OPERATION_RETURN(scope, JSValue::encode(accessSharedElements(globalObject, vm, object, index, bits, access)));
}

JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationGetValidatedButterfly, Butterfly*, (JSObject* object, uint32_t shape))
{
    assumeThreadsEnabledIs<true>();
    LoopHolds::releaseVectors(object->vm());
    SharedCellLocker locker { object };
    return (object->indexingType() & IndexingShapeMask) == shape && !object->elementsMayMove() ? object->butterfly() : nullptr;
}

JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationWaitForChangeOfElements, void, (JSObject* object))
{
    assumeThreadsEnabledIs<true>();
    LoopHolds::releaseVectors(object->vm());
    SharedCellLocker locker { object };
}

JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationHoldAndOverwriteElement, size_t, (VM* vm, JSObject* array, Butterfly* butterfly, uint32_t index, int64_t bits, uint32_t slotAndShape))
{
    assumeThreadsEnabledIs<true>();
    unsigned slot = slotAndShape >> 8;
    auto tryStore = [&] {
        if ((array->indexingMode() & (IndexingShapeMask | CopyOnWrite)) != static_cast<IndexingType>(slotAndShape) || array->butterflyWithoutLock() != butterfly)
            return UnstableButterfly;
        if (index >= butterfly->publicLength())
            return OutOfBounds;
        WTF::atomicStore<MemoryOrder::Release>(&unsafeMakeSpan(butterfly->indexingPayload<int64_t>(), butterfly->publicLength())[index], bits);
        return ExitKindUnset;
    };
    if (LoopHolds::tryHoldVector(*vm, array, slot) && tryStore() == ExitKindUnset) {
        vm->heldVectors()[slot] = { butterfly, butterfly->publicLength() };
        return ExitKindUnset;
    }
    LoopHolds::releaseVectors(*vm);
    SharedCellLocker locker { array };
    return tryStore();
}

JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationTryHoldElements, size_t, (VM* vm, JSObject* array, Butterfly* butterfly, uint32_t slotAndShape))
{
    assumeThreadsEnabledIs<true>();
    unsigned slot = slotAndShape >> 8;
    // A loop that keeps coming here with short arrays is better off without holds, so it has to exit now and then.
    static thread_local unsigned shortArrays;
    if ((butterfly->publicLength() < 256 && !(++shortArrays % 16)) || !LoopHolds::tryHoldVector(*vm, array, slot))
        return false;
    if ((array->indexingMode() & (IndexingShapeMask | CopyOnWrite)) != static_cast<IndexingType>(slotAndShape) || array->butterflyWithoutLock() != butterfly)
        return false;
    vm->heldVectors()[slot] = { butterfly, butterfly->publicLength() };
    return true;
}

// The body must not allocate or lock, and the caller must have no holds. Unlike a SharedCellLocker alone, this gets the object a tag in time.
static ALWAYS_INLINE bool readInOneStep([[maybe_unused]] VM& vm, JSObject* object, NOESCAPE const Invocable<bool()> auto& body)
{
#if ENABLE(AOT)
    namespace Ownership = AOT::Ownership;
    AOT::OwnershipWords& words = vm.ownership();
    if (Ownership::tryBeginSectionToRead(words, object)) [[likely]] {
        bool result = body();
        Ownership::endSection(words);
        return result;
    }
    if (--words.locksUntilReview < 0)
        Ownership::reviewWrite(vm, object, true);
#endif
    SharedCellLocker locker { object };
    return body();
}

static std::span<EncodedJSValue> elementsOf(Butterfly* butterfly, uint32_t length)
{
    return unsafeMakeSpan(butterfly->indexingPayload<EncodedJSValue>(), length);
}

JSCellButterfly* trySpreadShortArray(JSGlobalObject* globalObject, VM& vm, JSCell* iterable)
{
    constexpr uint32_t longest = 32;
    if (!isJSArray(iterable) || !globalObject->isArrayPrototypeIteratorProtocolFastAndNonObservable())
        return nullptr;
    JSObject* array = asObject(iterable);
    IndexingType mode = array->indexingMode();
    if ((mode != ArrayWithContiguous && !hasInt32(mode)) || array->getArrayLength() > longest)
        return nullptr;

    std::array<EncodedJSValue, longest> copy;
    uint32_t length = 0;
    bool hasCopied = readInOneStep(vm, array, [&] {
        if (array->structure() != globalObject->originalArrayStructureForIndexingType(mode))
            return false;
        Butterfly* butterfly = array->butterflyWithoutLock();
        length = butterfly->publicLength();
        if (length > longest)
            return false;
        auto elements = elementsOf(butterfly, length);
        for (uint32_t index = 0; index < length; ++index) {
            copy[index] = WTF::atomicLoad<MemoryOrder::Acquire>(&elements[index]);
            if (!copy[index])
                return false;
        }
        return true;
    });
    if (!hasCopied)
        return nullptr;
    return JSCellButterfly::tryCreateFromSpan(vm, vm.cellButterflyStructure(CopyOnWriteArrayWithContiguous), spanReinterpretCast<const JSValue>(std::span { copy }.first(length)));
}

static bool isAsSortExpects(JSGlobalObject* globalObject, JSObject* array, uint32_t length, IndexingType shape)
{
    return array->structure() == globalObject->originalArrayStructureForIndexingType(IsArray | shape) && array->butterflyWithoutLock()->publicLength() == length && length <= sortScratchSlotCount;
}

static void releaseSortScratch(VM& vm, JSCellButterfly* scratch)
{
    for (EncodedJSValue& slot : elementsOf(scratch->toButterfly(), sortScratchSlotCount))
        WTF::atomicStore<MemoryOrder::Relaxed>(&slot, JSValue::encode(JSValue()));
    vm.m_cachedSortScratch.setWithoutWriteBarrier(scratch);
}

JSC_DEFINE_JIT_OPERATION(operationSortCompactWithThreads, JSCell*, (JSGlobalObject* globalObject, JSObject* array, uint32_t length, uint32_t shape))
{
    assumeThreadsEnabledIs<true>();
    VM& vm = globalObject->vm();
    CallFrame* callFrame = DECLARE_CALL_FRAME(vm);
    JITOperationPrologueCallFrameTracer tracer(vm, callFrame);
    auto scope = DECLARE_THROW_SCOPE(vm);

    if (length > sortScratchSlotCount)
        OPERATION_RETURN(scope, vm.m_sortScratchSentinel.get());
    auto* scratch = static_cast<JSCellButterfly*>(vm.m_cachedSortScratch.get());
    vm.m_cachedSortScratch.clear();
    if (!scratch)
        scratch = JSCellButterfly::tryCreate(vm, CopyOnWriteArrayWithContiguous, sortScratchSlotCount);
    if (!scratch) [[unlikely]]
        OPERATION_RETURN(scope, vm.m_sortScratchSentinel.get());

    auto tryCopy = [&] {
        if (!isAsSortExpects(globalObject, array, length, shape))
            return false;
        auto from = elementsOf(array->butterflyWithoutLock(), length);
        auto to = elementsOf(scratch->toButterfly(), sortScratchSlotCount);
        for (uint32_t index = 0; index < length; ++index) {
            JSValue value = JSValue::decode(WTF::atomicLoad<MemoryOrder::Acquire>(&from[index]));
            if (!value || value.isUndefined())
                return false;
            WTF::atomicStore<MemoryOrder::Relaxed>(&to[index], JSValue::encode(value));
        }
        return true;
    };
    if (length < 2 || readInOneStep(vm, array, tryCopy)) [[likely]]
        OPERATION_RETURN(scope, static_cast<JSCell*>(scratch));
    releaseSortScratch(vm, scratch);
    OPERATION_RETURN(scope, vm.m_sortScratchSentinel.get());
}

JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationSortCommitWithThreads, size_t, (JSGlobalObject* globalObject, JSObject* array, JSCell* cell, uint32_t length, uint32_t shape))
{
    assumeThreadsEnabledIs<true>();
    auto* scratch = uncheckedDowncast<JSCellButterfly>(cell);
    // A sort() of one element only reads the length.
    if (length > 1) {
        CellLocker locker { array };
        if (!isAsSortExpects(globalObject, array, length, shape))
            return false;
        auto from = elementsOf(scratch->toButterfly(), sortScratchSlotCount);
        auto to = elementsOf(array->butterfly(), length);
        for (uint32_t index = 0; index < length; ++index)
            WTF::atomicStore<MemoryOrder::Release>(&to[index], from[index]);
    }
    releaseSortScratch(globalObject->vm(), scratch);
    return true;
}

bool overwritesElement(Graph& graph, Node* node)
{
    return graph.usesThreads() && (node->op() == PutByVal || node->op() == PutByValDirect) && node->arrayMode().usesButterfly();
}

StructureSet originalStructuresOf(JSGlobalObject* globalObject, ArrayMode mode)
{
    IndexingType type = IsArray | toIndexingShape(mode.type());
    StructureSet structures(globalObject->originalArrayStructureForIndexingType(type));
    structures.add(globalObject->originalArrayStructureForIndexingType(type | CopyOnWrite));
    return structures;
}

bool initializesNewArray(Node* node)
{
    // CSE turns no store of the program into this node.
    return node->op() == PutByValDirectResolved && node->arrayMode().usesButterfly();
}

bool mayFindUnfinishedAppend(Graph& graph, Node* node)
{
    return graph.usesThreads() && !graph.m_sharedHeap.readsOfNewArrays.contains(node) && !graph.m_sharedHeap.slotsOfHeldReads.contains(node);
}

bool mayFindConvertedElement(Graph& graph, Node* node)
{
    return graph.usesThreads() && node->arrayMode().type() == Array::Int32;
}

BEGIN_COMPILE_FOR_SIZE

void SpeculativeJIT::compileGetValidatedButterfly(Node* node)
{
    SpeculateCellOperand object(this, node->child1());
    GPRTemporary result(this);
    GPRReg objectGPR = object.gpr();
    GPRReg resultGPR = result.gpr();

    IndexingType shape = toIndexingShape(node->arrayMode().type());
    JumpList slowCases = ElementAssembler::loadButterflyOfTestedShape(*this, shape, objectGPR, resultGPR);
    addSlowPathGenerator(slowPathCall(slowCases, this, operationGetValidatedButterfly, NeedToSpill, ExceptionCheckRequirement::CheckNotNeeded, resultGPR, objectGPR, TrustedImm32(shape)));
    speculationCheck(UnstableButterfly, JSValueSource(), nullptr, branchTestPtr(Zero, resultGPR));
    storageResult(resultGPR, node);
}

void SpeculativeJIT::speculateElementsAreWritable(Node* node, GPRReg object, GPRReg butterfly)
{
    JumpList failed = branchTest32(NonZero, Address(object, JSCell::indexingTypeAndMiscOffset()), TrustedImm32(ElementAssembler::bitsAgainstOverwriting(toIndexingShape(node->arrayMode().type()))));
    failed.append(branchPtr(NotEqual, Address(object, JSObject::butterflyOffset()), butterfly));
    speculationCheck(UnstableButterfly, JSValueSource(), nullptr, failed);
}

void SpeculativeJIT::compileCheckButterfly(Node* node)
{
    SpeculateCellOperand object(this, node->child1());
    StorageOperand butterfly(this, node->child2());
    GPRReg objectGPR = object.gpr();
    GPRReg butterflyGPR = butterfly.gpr();

    if (node->ifHeld() == Node::IfHeld::Exit)
        speculationCheck(LockedElements, JSValueSource(), nullptr, ElementAssembler::branchIfHeld(*this, objectGPR));
    else if (node->ifHeld() == Node::IfHeld::Wait)
        addSlowPathGenerator(slowPathCall(ElementAssembler::branchIfHeld(*this, objectGPR), this, operationWaitForChangeOfElements, NeedToSpill, ExceptionCheckRequirement::CheckNotNeeded, NoResult, objectGPR));
    speculationCheck(UnstableButterfly, JSValueSource(), nullptr, branchPtr(NotEqual, Address(objectGPR, JSObject::butterflyOffset()), butterflyGPR));
    noResult(node);
}

void SpeculativeJIT::compileArraySortWithThreads(Node* node)
{
    bool commits = node->op() == ArraySortCommit;
    SpeculateCellOperand array(this, node->child1());
    SpeculateCellOperand scratch(this, commits ? node->child2() : node->child1());
    SpeculateInt32Operand length(this, commits ? node->child3() : node->child2());
    GPRReg arrayGPR = array.gpr();
    GPRReg scratchGPR = scratch.gpr();
    GPRReg lengthGPR = length.gpr();
    TrustedImm32 shape(toIndexingShape(node->arrayMode().type()));

    flushRegisters();
    GPRFlushedCallResult result(this);
    GPRReg resultGPR = result.gpr();
    if (!commits) {
        callOperation(operationSortCompactWithThreads, resultGPR, LinkableConstant::globalObject(*this, node), arrayGPR, lengthGPR, shape);
        return cellResult(resultGPR, node);
    }
    callOperationWithoutExceptionCheck(operationSortCommitWithThreads, resultGPR, LinkableConstant::globalObject(*this, node), arrayGPR, scratchGPR, lengthGPR, shape);
    Jump hasDoneNothing = branchTest32(Zero, resultGPR);
    speculationCheck(BadIndexingType, JSValueSource(), nullptr).fill(*this, hasDoneNothing);
    noResult(node);
}

void SpeculativeJIT::compileAccessSharedElements(Node* node)
{
    auto access = SharedElementAccess::of(node);
    Edge valueEdge = access.hasIndex() ? node->child3() : node->child2();
    DFG_NODE_DO_TO_CHILDREN(m_graph, node, speculate);

    SpeculateCellOperand object(this, node->child1());
    std::optional<SpeculateStrictInt32Operand> index;
    std::optional<JSValueOperand> value;
    std::optional<GPRTemporary> bitsOfDouble;
    GPRReg objectGPR = object.gpr();
    GPRReg indexGPR = access.hasIndex() ? index.emplace(this, node->child2()).gpr() : objectGPR;
    GPRReg bitsGPR = objectGPR;
    if (valueEdge && access.shape == DoubleShape) {
        SpeculateDoubleOperand number(this, valueEdge);
        bitsGPR = bitsOfDouble.emplace(this).gpr();
        moveDoubleTo64(number.fpr(), bitsGPR);
    } else if (valueEdge)
        bitsGPR = value.emplace(this, valueEdge, ManualOperandSpeculation).gpr();

    GPRTemporary result(this);
    GPRTemporary scratch1(this);
    GPRTemporary scratch2(this);
    GPRReg resultGPR = result.gpr();

    JumpList slowCases = access.emit(*this, m_graph.globalObjectFor(node->origin.semantic), objectGPR, indexGPR, bitsGPR, resultGPR, scratch1.gpr(), scratch2.gpr());
    addSlowPathGenerator(slowPathCall(slowCases, this, operationAccessSharedElements, resultGPR, LinkableConstant::globalObject(*this, node), objectGPR, indexGPR, bitsGPR, TrustedImm32(access.asWord())));
    Jump hasDoneNothing = branchIfEmpty(resultGPR);
    if (access.mayHaveEffect())
        speculationCheck(access.exitKind(), JSValueSource(), nullptr).fill(*this, hasDoneNothing);
    else
        speculationCheck(access.exitKind(), JSValueSource(), nullptr, hasDoneNothing);

    if (!node->hasResult())
        noResult(node);
    else if (access.givesDouble) {
        FPRTemporary number(this);
        doubleResult(unboxDouble(resultGPR, resultGPR, number.fpr()), node);
    } else
        jsValueResult(resultGPR, node, access.resultType() == SpecInt32Only ? DataFormatJSInt32 : DataFormatJS);
}

END_COMPILE_FOR_SIZE

static Edge storageOf(Graph& graph, Node* node)
{
    if (node->op() == ArrayIndexOf || node->op() == ArrayIncludes)
        return graph.child(node, node->numChildren() - 1);
    return node->flags() & NodeHasVarArgs ? graph.child(node, node->storageChildIndex()) : node->child2();
}

// Fixup has made a GetButterfly for each access, which has no other user.
class SharedElementsLoweringPhase : public Phase {
    using Kind = SharedElementAccess::Kind;
    using Miss = SharedElementAccess::Miss;

public:
    SharedElementsLoweringPhase(Graph& graph)
        : Phase(graph, "shared elements lowering"_s)
        , m_insertionSet(graph)
    {
    }

    bool run()
    {
        for (BasicBlock* block : m_graph.blocksInNaturalOrder()) {
            for (unsigned index = 0; index < block->size(); ++index) {
                Node* node = block->at(index);
                if (node->hasArrayMode() && node->arrayMode().usesButterfly() && !tryKeep(index, node))
                    lower(index, node);
            }
            m_insertionSet.execute(block);
        }
        return m_changed;
    }

private:
    unsigned numberOfUnstableSitesAround(Node* node)
    {
        UnlinkedCodeBlock* function = m_graph.baselineCodeBlockFor(node->origin.semantic)->unlinkedCodeBlock();
        ConcurrentJSLocker locker(function->m_lock);
        return function->exitProfile().numberOfExitSites(locker, UnstableButterfly);
    }

    bool tryKeep(unsigned index, Node* node)
    {
        ArrayMode mode = node->arrayMode();
        bool readsElement = node->op() == GetByVal || node->op() == HasIndexedProperty;
        if (readsElement || overwritesElement(m_graph, node) ? !mode.isInBounds() || mode.type() == Array::Undecided : node->op() != GetArrayLength)
            return false;
        if (hasAnyArrayStorage(toIndexingShape(mode.type())) || m_graph.hasExitSite(node, UnstableButterfly))
            return false;
        // An array whose elements move would fail its sites one compilation at a time. It seldom has an original structure.
        if (numberOfUnstableSitesAround(node) >= (mode.isJSArrayWithOriginalStructure() ? 3 : 1))
            return false;

        Edge storage = storageOf(m_graph, node);
        storage->setOp(GetValidatedButterfly);
        storage->mergeFlags(NodeIsExitOfThreads);
        storage->setArrayMode(mode);
        m_changed = true;
        if (!readsElement)
            return true;

        // A hole may be from the middle of another thread's operation, or beyond a length that has become shorter.
        node->setArrayMode(mode.withSpeculation(Array::InBounds));
        node->mergeFlags(NodeMustGenerate);
        if (node->op() == HasIndexedProperty) {
            m_insertionSet.insertCheck(m_graph, index, node);
            Node* read = m_insertionSet.insertNode(index, SpecHeapTop, GetByVal, node->origin, m_graph.copyVarargChildren(node));
            read->setArrayMode(node->arrayMode());
            m_graph.child(read, 0).setUseKind(KnownCellUse);
            if (mode.type() == Array::Double)
                read->setResult(NodeResultDouble);
            m_graph.convertToConstant(node, jsBoolean(true));
        }
        return true;
    }

    void lower(unsigned index, Node* node)
    {
        ArrayMode mode = node->arrayMode();
        auto child = [&](unsigned i) { return m_graph.child(node, i); };
        Miss miss = mode.isInBounds() ? Miss::Exits : Miss::DoesAnything;

        switch (node->op()) {
        case GetArrayLength:
            return convert(node, Kind::Length, Miss::Exits, child(0));
        case GetByVal:
            if (mode.type() == Array::Undecided)
                miss = m_graph.hasExitSite(node, NegativeIndex) ? Miss::DoesAnything : Miss::GivesUndefined;
            else if (mode.isOutOfBoundsSaneChain())
                miss = Miss::GivesUndefined;
            return convert(node, Kind::Get, miss, child(0), child(1));
        case HasIndexedProperty:
            if (!mode.isInBounds() && mode.isJSArrayWithOriginalStructure() && !hasAnyArrayStorage(toIndexingShape(mode.type())) && !m_graph.hasExitSite(node, NegativeIndex)
                && m_graph.globalObjectFor(node->origin.semantic)->arrayPrototypeChainIsSaneWatchpointSet().isStillValid())
                miss = Miss::GivesUndefined;
            return convert(node, Kind::Has, miss, child(0), child(1));
        case PutByVal:
        case PutByValDirect: {
            bool appends = !mode.isInBounds() && !hasAnyArrayStorage(toIndexingShape(mode.type())) && !m_graph.hasExitSite(node, LoadFromHole);
            if (appends && !mode.isOutOfBounds())
                miss = Miss::Exits;
            return convert(node, node->op() == PutByVal ? Kind::Put : Kind::PutDirect, miss, child(0), child(1), child(2), appends);
        }
        case ArrayIndexOf:
        case ArrayIncludes: {
            // These resolve no rope and make one pass, so they can be in a shared write.
            if (mode.type() != Array::Contiguous || child(1).useKind() == ObjectUse || child(1).useKind() == SymbolUse)
                return;
            Edge start = node->numChildren() == 4 ? child(2) : m_insertionSet.insertConstantForUse(index, node->origin, jsNumber(0), Int32Use);
            return convert(node, node->op() == ArrayIndexOf ? Kind::IndexOf : Kind::Includes, Miss::DoesAnything, child(0), start, child(1));
        }
        case ArrayPush:
            DFG_ASSERT(m_graph, node, node->numChildren() == 3);
            return convert(node, Kind::Push, Miss::DoesAnything, child(1), child(2));
        case ArrayPop:
            return convert(node, Kind::Pop, Miss::DoesAnything, child(0));
        case ArrayShift:
            return convert(node, Kind::Shift, Miss::DoesAnything, child(0));
        default:
            return;
        }
    }

    void convert(Node* node, Kind kind, Miss miss, Edge object, Edge child2 = Edge(), Edge child3 = Edge(), bool appends = false)
    {
        IndexingType shape = toIndexingShape(node->arrayMode().type());
        SharedElementAccess access {
            .kind = kind,
            .miss = miss,
            .shape = shape >= Int32Shape && shape <= ContiguousShape && kind != Kind::IndexOf && kind != Kind::Includes && kind != Kind::Shift ? shape : NoIndexingShape,
            .isStrict = node->hasECMAMode() && node->ecmaMode().isStrict(),
            .givesDouble = node->hasDoubleResult(),
            .appends = appends,
            .isOfArrayStorage = hasAnyArrayStorage(shape) && (kind <= Kind::PutDirect || kind == Kind::Push) && miss != Miss::GivesUndefined,
            .isOfUndecided = shape == UndecidedShape && miss == Miss::GivesUndefined,
        };
        access.expectsMovingElements = access.shape != NoIndexingShape && kind <= Kind::Has && (node->arrayMode().arrayClass() == Array::Array || node->arrayMode().arrayClass() == Array::PossiblyArray);
        if (Edge storage = storageOf(m_graph, node))
            storage->remove(m_graph);
        node->convertToAccessSharedElements(access.asWord(), object, child2, child3);
        m_changed = true;
    }

    InsertionSet m_insertionSet;
    bool m_changed { false };
};

bool performSharedElementsLowering(Graph& graph)
{
    return runPhase<SharedElementsLoweringPhase>(graph);
}

class LiteralLengthFoldingPhase : public Phase {
public:
    LiteralLengthFoldingPhase(Graph& graph)
        : Phase(graph, "literal length folding"_s)
    {
    }

    bool run()
    {
        Vector<Node*> lengths;
        HashSet<Node*> mayChange;
        for (BasicBlock* block : m_graph.blocksInNaturalOrder()) {
            for (Node* node : *block) {
                if (node->op() == GetArrayLength && node->child1()->op() == NewArray)
                    lengths.append(node);
                unsigned indexOfChild = 0;
                m_graph.doToAllChildren(node, [&](Edge edge) {
                    if ((indexOfChild++ || !leavesLength(node)) && edge && edge->op() == NewArray)
                        mayChange.add(edge.node());
                });
            }
        }
        lengths.removeAllMatching([&](Node* length) { return mayChange.contains(length->child1().node()); });
        for (Node* length : lengths)
            m_graph.convertToConstant(length, jsNumber(length->child1()->numChildren()));
        return !lengths.isEmpty();
    }

private:
    static bool leavesLength(Node* node)
    {
        switch (node->op()) {
        case MovHint:
        case Check:
        case CheckVarargs:
        case CheckStructure:
        case RetestStructure:
        case ExpectAccess:
        case CheckArray:
        case ArrayifyToStructure:
        case FilterGetByStatus:
        case GetValidatedButterfly:
        case GetArrayLength:
            return true;
        case GetByVal:
        case PutByVal:
            return node->arrayMode().usesButterfly();
        default:
            return false;
        }
    }
};

bool performLiteralLengthFolding(Graph& graph)
{
    return runPhase<LiteralLengthFoldingPhase>(graph);
}

// The two nodes make up one read of an element.
static bool isBoundOf(Graph& graph, Node* length, Node* read)
{
    return length && length->op() == GetArrayLength && read->op() == GetByVal && length->origin.semantic == read->origin.semantic && storageOf(graph, length).node() == storageOf(graph, read).node();
}

class ButterflyCheckInsertionPhase : public Phase {
public:
    ButterflyCheckInsertionPhase(Graph& graph)
        : Phase(graph, "butterfly check insertion"_s)
        , m_insertionSet(graph)
        , m_staleAtHead(graph.numBlocks())
    {
    }

    bool run()
    {
        for (BasicBlock* block : m_graph.blocksInNaturalOrder()) {
            for (Node* node : *block) {
                Node* butterfly = butterflyReadBy(node);
                if (!butterfly)
                    continue;
                unsigned number = m_numbers.add(butterfly, m_numbers.size()).iterator->value;
                m_all.set(number);
                if (node->op() == GetByVal && node->arrayMode().type() == Array::Contiguous)
                    m_givesCells.set(number);
            }
        }
        if (m_numbers.isEmpty())
            return false;

        // In CPS form no butterfly is used outside its block.
        for (bool changed = m_graph.m_form == SSA; std::exchange(changed, false);) {
            for (BasicBlock* block : m_graph.blocksInPreOrder()) {
                BitVector stale = walk(block, false);
                for (BasicBlock* successor : block->successors()) {
                    size_t count = m_staleAtHead[successor].bitCount();
                    m_staleAtHead[successor].merge(stale);
                    changed |= m_staleAtHead[successor].bitCount() != count;
                }
            }
        }

        for (BasicBlock* block : m_graph.blocksInNaturalOrder()) {
            walk(block, true);
            m_insertionSet.execute(block);
        }
        return true;
    }

private:
    Node* butterflyReadBy(Node* node)
    {
        return (node->op() == GetByVal || node->op() == GetArrayLength) && node->arrayMode().usesButterfly() ? storageOf(m_graph, node).node() : nullptr;
    }

    BitVector walk(BasicBlock* block, bool insertsChecks)
    {
        BitVector stale = m_staleAtHead[block];
        Node* lastRead = nullptr;
        for (unsigned index = 0; index < block->size(); ++index) {
            Node* node = block->at(index);
            if (Node* butterfly = butterflyReadBy(node)) {
                if (insertsChecks && stale.get(m_numbers.get(butterfly)) && !isBoundOf(m_graph, lastRead, node))
                    m_insertionSet.insertNode(index, SpecNone, CheckButterfly, node->origin, Edge(m_graph.child(node, 0).node(), KnownCellUse), Edge(butterfly, KnownStorageUse));
                stale = m_all;
                lastRead = node;
            } else if (overwritesElement(m_graph, node)) {
                stale = m_all;
                lastRead = nullptr;
                // The store compares its butterfly itself.
                if (auto number = m_numbers.getOptional(storageOf(m_graph, node).node()))
                    stale.clear(*number);
            } else if (node->op() == GetValidatedButterfly || findsOwnButterfly(node) || mayShowLaterState(node)) {
                stale = m_all;
                lastRead = nullptr;
            } else if (doesGC(m_graph, node)) {
                stale.merge(m_givesCells);
                lastRead = nullptr;
            }

            // Allocation sinking leaves other nodes in place of a load.
            if (auto number = m_numbers.getOptional(node))
                stale.set(*number, node->op() != GetValidatedButterfly);
        }
        return stale;
    }

    bool mayShowLaterState(Node* node)
    {
        return SharedHeap::heapsObservedBy(m_graph, node).contains(AbstractHeap(Butterfly_publicLength));
    }

    // A node that uses elements without being given their butterfly finds the current one.
    bool findsOwnButterfly(Node* node)
    {
        return accessesOverlap(m_graph, node, Butterfly_publicLength);
    }

    InsertionSet m_insertionSet;
    HashMap<Node*, unsigned> m_numbers;
    BitVector m_all;
    BitVector m_givesCells;
    IndexMap<BasicBlock*, BitVector> m_staleAtHead;
};

bool performButterflyCheckInsertion(Graph& graph)
{
    return runPhase<ButterflyCheckInsertionPhase>(graph);
}

} // namespace JSC::DFG

IGNORE_WARNINGS_END

#endif // ENABLE(DFG_JIT)
