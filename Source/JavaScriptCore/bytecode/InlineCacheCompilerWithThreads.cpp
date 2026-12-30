/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "InlineCacheCompiler.h"

#if ENABLE(JIT)

#include "CacheableIdentifierInlines.h"
#include "CompileForSize.h"
#include "DFGSharedBuiltins.h"
#include "ElementAssembler.h"
#include "InlineCacheHandler.h"
#include "InstanceOfAccessCase.h"
#include "JITThunks.h"
#include "JSCInlines.h"
#include "JSGlobalProxy.h"
#include "LinkBuffer.h"
#include "MegamorphicCacheWithThreads.h"
#include "PropertyInlineCache.h"
#include "ThreadsAccessAssembler.h"
#include "VMGroup.h"

namespace JSC {

#define CASES_OF_PRIMITIVE_KEYS(what) \
    AccessCase::IndexedUndefinedKey##what: case AccessCase::IndexedNullKey##what: case AccessCase::IndexedTrueKey##what: case AccessCase::IndexedFalseKey##what
#define CASES_OF_SHAPES(what) \
    AccessCase::IndexedInt32##what: case AccessCase::IndexedDouble##what: case AccessCase::IndexedContiguous##what
#define CASES_OF_TYPED_ARRAY(type) \
    AccessCase::IndexedTypedArray##type##Load: case AccessCase::IndexedResizableTypedArray##type##Load: \
    case AccessCase::IndexedTypedArray##type##Store: case AccessCase::IndexedResizableTypedArray##type##Store: \
    case AccessCase::IndexedTypedArray##type##In: case AccessCase::IndexedResizableTypedArray##type##In

AccessCaseWithThreads accessCaseWithThreads(AccessCase::AccessType type)
{
    switch (type) {
    // These call a builtin. Thread.restrict() gives a proxy another handler.
    case AccessCase::ProxyObjectIn:
    case AccessCase::ProxyObjectLoad:
    case AccessCase::ProxyObjectStore:
    case AccessCase::IndexedProxyObjectIn:
    case AccessCase::IndexedProxyObjectLoad:
    case AccessCase::IndexedProxyObjectStore:
    // A vector and a length are good until the next poll.
    case CASES_OF_TYPED_ARRAY(Int8):
    case CASES_OF_TYPED_ARRAY(Uint8):
    case CASES_OF_TYPED_ARRAY(Uint8Clamped):
    case CASES_OF_TYPED_ARRAY(Int16):
    case CASES_OF_TYPED_ARRAY(Uint16):
    case CASES_OF_TYPED_ARRAY(Int32):
    case CASES_OF_TYPED_ARRAY(Uint32):
    case CASES_OF_TYPED_ARRAY(Float16):
    case CASES_OF_TYPED_ARRAY(Float32):
    case CASES_OF_TYPED_ARRAY(Float64):
    // The fiber is loaded once, and the length of a rope stays when it is resolved.
    case AccessCase::StringLength:
    case AccessCase::IndexedStringLoad:
    case AccessCase::IndexedStringInHit:
    // Variables are read without a lock.
    case AccessCase::ModuleNamespaceLoad:
    case AccessCase::DirectArgumentsLength:
    case AccessCase::ScopedArgumentsLength:
    case AccessCase::IndexedDirectArgumentsLoad:
    case AccessCase::IndexedDirectArgumentsInHit:
        return AccessCaseWithThreads::Safe;

    case AccessCase::Load:
    case AccessCase::Miss:
    case AccessCase::Replace:
    case AccessCase::Transition:
    case CASES_OF_PRIMITIVE_KEYS(Load):
    case CASES_OF_PRIMITIVE_KEYS(Miss):
    case CASES_OF_PRIMITIVE_KEYS(Replace):
    case CASES_OF_PRIMITIVE_KEYS(Transition):
    case AccessCase::Getter:
    case AccessCase::Setter:
    case AccessCase::IntrinsicGetter:
    case AccessCase::CustomValueGetter:
    case AccessCase::CustomAccessorGetter:
    case AccessCase::CustomValueSetter:
    case AccessCase::CustomAccessorSetter:
    case AccessCase::InHit:
    case AccessCase::InMiss:
    case AccessCase::DeleteMiss:
    case AccessCase::DeleteNonConfigurable:
    case AccessCase::CheckPrivateBrand:
    case AccessCase::SetPrivateBrand:
    case AccessCase::InstanceOfHit:
    case AccessCase::InstanceOfMiss:
    case AccessCase::InstanceOfMegamorphic:
    case AccessCase::IndexedNoIndexingMiss:
    case AccessCase::IndexedNoIndexingInMiss:
    case AccessCase::LoadMegamorphic:
    case AccessCase::LoadMegamorphicGetter:
    case AccessCase::StoreMegamorphic:
    case AccessCase::InMegamorphic:
    case AccessCase::IndexedMegamorphicLoad:
    case AccessCase::IndexedMegamorphicStore:
    case AccessCase::IndexedMegamorphicIn:
    case AccessCase::ArrayLength:
    case CASES_OF_SHAPES(Load):
    case CASES_OF_SHAPES(Store):
    case CASES_OF_SHAPES(InHit):
    case AccessCase::ArrayLengthStore:
    case AccessCase::RegExpLastIndexLoad:
    case AccessCase::RegExpLastIndexStore:
    case AccessCase::IndexedArrayStorageLoad:
    case AccessCase::IndexedArrayStorageInHit:
        return AccessCaseWithThreads::HasOwnForm;

    // These are made under the lock of the receiver.
    case AccessCase::Delete:
    case CASES_OF_SHAPES(Delete):
    case AccessCase::IndexedArrayStorageStore:
    case AccessCase::IndexedScopedArgumentsLoad:
    case AccessCase::IndexedScopedArgumentsInHit:
    // Nothing makes this.
    case AccessCase::GetGetter:
        return AccessCaseWithThreads::Generic;
    }
    RELEASE_ASSERT_NOT_REACHED();
}

void* megamorphicTableWithThreads(VM& vm, AccessCase::AccessType type)
{
    switch (type) {
    case AccessCase::LoadMegamorphic:
    case AccessCase::LoadMegamorphicGetter:
    case AccessCase::InMegamorphic:
    case AccessCase::IndexedMegamorphicLoad:
    case AccessCase::IndexedMegamorphicIn:
        return MegamorphicCacheWithThreads::of(vm).loads().data();
    case AccessCase::StoreMegamorphic:
    case AccessCase::IndexedMegamorphicStore:
        return MegamorphicCacheWithThreads::of(vm).stores().data();
    default:
        return nullptr;
    }
}

static JSValue primitiveKeyOf(AccessCase::AccessType type)
{
#define CASES_OF_KEY(key) \
    AccessCase::Indexed##key##KeyLoad: case AccessCase::Indexed##key##KeyMiss: case AccessCase::Indexed##key##KeyReplace: case AccessCase::Indexed##key##KeyTransition
    switch (type) {
    case CASES_OF_KEY(Undefined):
        return jsUndefined();
    case CASES_OF_KEY(Null):
        return jsNull();
    case CASES_OF_KEY(True):
        return jsBoolean(true);
    case CASES_OF_KEY(False):
        return jsBoolean(false);
    default:
        return { };
    }
#undef CASES_OF_KEY
}

static unsigned depthOf(const AccessCase& accessCase)
{
    return accessCase.polyProtoAccessChain() ? accessCase.polyProtoAccessChain()->chain().size() : 0;
}

static bool isPrototypeOfPolyProto(const AccessCase& accessCase, unsigned index)
{
    return !accessCase.polyProtoAccessChain()->knownPrototypes()[index].object;
}

namespace {

// How a case makes room for its property, in slots.
struct GrowthOfStorage {
    explicit GrowthOfStorage(unsigned newCapacity)
        : from(newCapacity == initialOutOfLineCapacity ? 0 : newCapacity / outOfLineGrowthFactor)
        , to(newCapacity)
    {
    }

    explicit GrowthOfStorage(const AccessCase& accessCase)
    {
        switch (accessCase.type()) {
        case AccessCase::Transition:
        case CASES_OF_PRIMITIVE_KEYS(Transition):
            break;
        default:
            return;
        }
        unsigned oldCapacity = accessCase.structure()->outOfLineCapacity();
        unsigned newCapacity = accessCase.newStructure()->outOfLineCapacity();
        if (oldCapacity == newCapacity)
            return;
        needsOperation = newCapacity > MegamorphicCacheWithThreads::maxNewCapacity || accessCase.structure()->couldHaveIndexingHeader();
        if (!needsOperation) {
            from = oldCapacity;
            to = newCapacity;
        }
    }

    uint8_t from { 0 };
    uint8_t to { 0 };
    bool needsOperation { false };
};

} // namespace

uint64_t InlineCacheCompiler::shapeOfHandlerWithThreads(const AccessCase& accessCase) const
{
    auto type = accessCase.type();
    ASSERT(useHandlerIC());
    if (type == AccessCase::IntrinsicGetter || (accessCase.isCustom() && type != AccessCase::CustomAccessorSetter))
        return 0;

    GrowthOfStorage growth(accessCase);
    uint64_t shape = 1;
    for (uint8_t byte : { static_cast<uint8_t>(m_propertyCache.accessType), static_cast<uint8_t>(type), static_cast<uint8_t>(depthOf(accessCase)), growth.from, growth.to })
        shape = shape << 8 | byte;
    bool comparesSymbol = !hasConstantIdentifier(m_propertyCache.accessType) && accessCase.requiresIdentifierNameMatch() && accessCase.uid()->isSymbol();
    for (bool bit : std::initializer_list<bool> { growth.needsOperation, isInlineOffset(accessCase.offset()), accessCase.viaGlobalProxy(), comparesSymbol,
        m_propertyCache.propertyIsInt32, m_propertyCache.propertyIsString, m_propertyCache.propertyIsSymbol, m_propertyCache.throwsIfAbsent })
        shape = shape << 1 | bit;
    RELEASE_ASSERT(depthOf(accessCase) <= static_cast<unsigned>(std::countl_zero(shape)));
    for (unsigned i = 0; i < depthOf(accessCase); ++i)
        shape = shape << 1 | isPrototypeOfPolyProto(accessCase, i);
    return shape;
}

CacheType InlineCacheCompiler::cacheTypeWithThreads(const AccessCase& accessCase)
{
    if (accessCase.viaGlobalProxy() || accessCase.usesPolyProto())
        return CacheType::Unset;
    unsigned depth = depthOf(accessCase);
    switch (accessCase.type()) {
    case AccessCase::Load:
        return !depth ? CacheType::GetByIdSelf : depth == 1 ? CacheType::GetByIdPrototype : CacheType::Unset;
    case AccessCase::Replace:
        return CacheType::PutByIdReplace;
    case AccessCase::InHit:
        return !depth ? CacheType::InByIdSelf : CacheType::Unset;
    default:
        return CacheType::Unset;
    }
}

static void emitFindPlaces(CCallHelpers& jit, auto table, GPRReg object, GPRReg uid, GPRReg structureID, GPRReg entry, bool passesStore = false)
{
    using Cache = MegamorphicCacheWithThreads;
    using TrustedImm32 = CCallHelpers::TrustedImm32;
    jit.load32(CCallHelpers::Address(object, JSCell::structureIDOffset()), structureID);
    jit.mul32(TrustedImm32(Cache::hashMultiplier), uid, entry);
    jit.xor32(structureID, entry);
    jit.mul32(TrustedImm32(Cache::hashMultiplier), entry, entry);
    jit.urshift32(TrustedImm32(32 - Cache::hashBits), entry);
    if (passesStore)
        jit.xor32(TrustedImm32(1), entry);
    static_assert(std::has_single_bit(sizeof(Cache::Places)));
    jit.lshift32(TrustedImm32(std::countr_zero(sizeof(Cache::Places))), entry);
    jit.addPtr(table, entry);
}

// The table is in a register or at an address. The object and the entry can be in one register.
[[nodiscard]] static CCallHelpers::JumpList emitFindEntry(CCallHelpers& jit, auto table, GPRReg object, GPRReg uid, GPRReg structureID, GPRReg entry, bool passesStore = false)
{
    using Cache = MegamorphicCacheWithThreads;
    using TrustedImm32 = CCallHelpers::TrustedImm32;
    emitFindPlaces(jit, table, object, uid, structureID, entry, passesStore);

    CCallHelpers::Address structureIDOfEntry(entry, OBJECT_OFFSETOF(Cache::Entry, structureID));
    CCallHelpers::Address uidOfEntry(entry, OBJECT_OFFSETOF(Cache::Entry, uid));
    auto hasOtherStructure = jit.branch32(CCallHelpers::NotEqual, structureID, structureIDOfEntry);
    auto found = jit.branchPtr(CCallHelpers::Equal, uid, uidOfEntry);
    hasOtherStructure.link(&jit);
    jit.addPtr(TrustedImm32(sizeof(Cache::Entry)), entry);
    CCallHelpers::JumpList notFound = jit.branch32(CCallHelpers::NotEqual, structureID, structureIDOfEntry);
    notFound.append(jit.branchPtr(CCallHelpers::NotEqual, uid, uidOfEntry));
    found.link(&jit);
    return notFound;
}

// Leaves the last one in `holder` and `structureID`, if there is any. Those can be one register.
[[nodiscard]] static CCallHelpers::Jump emitCheckPrototypesOfEntry(CCallHelpers& jit, GPRReg entry, GPRReg holder, GPRReg structureID, GPRReg temporary)
{
    using Cache = MegamorphicCacheWithThreads;
    using Address = CCallHelpers::Address;
    jit.loadPtr(Address(entry, OBJECT_OFFSETOF(Cache::Entry, prototypes)), temporary);
    auto hasNone = jit.branchTestPtr(CCallHelpers::Zero, temporary);
    auto loop = jit.label();
    Ordering::makeDependent32(jit, temporary, structureID);
    auto hasChanged = ThreadsAccess::checkPrototype(jit, Address(temporary), holder, structureID);
    jit.addPtr(CCallHelpers::TrustedImm32(sizeof(Cache::Prototype)), temporary);
    jit.branchTestPtr(CCallHelpers::NonZero, Address(temporary, OBJECT_OFFSETOF(Cache::Prototype, object))).linkTo(loop, &jit);
    hasNone.link(&jit);
    return hasChanged;
}

// An own property in the first place takes no branch.
COMPILE_FOR_SIZE MacroAssemblerCodeRef<JITThunkPtrTag> loadMegamorphicPropertyWithThreadsThunk()
{
    using Cache = MegamorphicCacheWithThreads;
    using Address = CCallHelpers::Address;
    using namespace MegamorphicLoad;
    auto [uid, holder, structureID] = scratchGPRs;
    GPRReg table = holder;
    GPRReg entry = resultGPR;
    GPRReg offset = uid;
    Address structureIDOfEntry(entry, OBJECT_OFFSETOF(Cache::Entry, structureID));
    Address uidOfEntry(entry, OBJECT_OFFSETOF(Cache::Entry, uid));
    Address offsetOfEntry(entry, OBJECT_OFFSETOF(Cache::Entry, encodedOffset));
    Address kindOfEntry(entry, OBJECT_OFFSETOF(Cache::Entry, kind));
    CCallHelpers jit;
    jit.tagReturnAddress();

    auto loadTable = [&](GPRReg result) {
        jit.loadCurrentVM(result);
        jit.loadPtr(Address(result, VM::offsetOfGroupMember()), result);
        jit.loadPtr(Address(result, OBJECT_OFFSETOF(VMGroupMember, megamorphicCache)), result);
        static_assert(!Cache::offsetOfLoads());
    };
    loadTable(table);
    CCallHelpers::JumpList failed = jit.branchTestPtr(CCallHelpers::Zero, table);
    emitFindPlaces(jit, table, baseGPR, uid, structureID, entry);
    jit.move(baseGPR, holder);
    auto hasPlaces = jit.label();
    CCallHelpers::JumpList isNotFirst = jit.branch32(CCallHelpers::NotEqual, structureID, structureIDOfEntry);
    isNotFirst.append(jit.branchPtr(CCallHelpers::NotEqual, uid, uidOfEntry));

    auto found = jit.label();
    auto hasPrototypes = jit.branchTestPtr(CCallHelpers::NonZero, Address(entry, OBJECT_OFFSETOF(Cache::Entry, prototypes)));

    auto hasHolder = jit.label();
    auto isNotPlain = jit.branchTest8(CCallHelpers::NonZero, kindOfEntry);
    jit.load32SignedExtendTo64(offsetOfEntry, offset);
    auto isAbsent = jit.branchTest32(CCallHelpers::Zero, offset);
    Ordering::makeDependent32(jit, holder, structureID);
    // Each cell has this word.
    jit.loadPtr(Address(holder, JSObject::butterflyOffset()), resultGPR);
    jit.moveConditionally32(CCallHelpers::GreaterThan, offset, CCallHelpers::TrustedImm32(0), holder, resultGPR, resultGPR);
    jit.loadValue(CCallHelpers::BaseIndex(resultGPR, offset, CCallHelpers::TimesEight), resultGPR);
    failed.append(CellLockAssembler::branchIfLockedOrStructureChanged(jit, holder, structureID, resultGPR));
    jit.ret();

    hasPrototypes.link(&jit);
    failed.append(emitCheckPrototypesOfEntry(jit, entry, holder, structureID, offset));
    jit.branchTest32(CCallHelpers::NonZero, offsetOfEntry).linkTo(hasHolder, &jit);
    isAbsent.link(&jit);
    jit.moveTrustedValue(jsUndefined(), resultGPR);
    jit.ret();

    isNotPlain.link(&jit);
    failed.append(jit.branch8(CCallHelpers::NotEqual, kindOfEntry, CCallHelpers::TrustedImm32(static_cast<uint8_t>(Cache::Kind::PolyProto))));
    jit.loadPtr(uidOfEntry, uid);
    failed.append(ThreadsAccess::loadProperty(jit, holder, structureID, knownPolyProtoOffset, resultGPR));
    failed.append(jit.branchIfNotCell(resultGPR, DoNotHaveTagRegisters));
    jit.move(resultGPR, holder);
    // No register is left for the table. If the structure changes between its two loads, the places have no entry or the right one.
    emitFindPlaces(jit, CCallHelpers::TrustedImm32(0), holder, uid, structureID, entry);
    loadTable(structureID);
    jit.addPtr(structureID, entry);
    jit.load32(Address(holder, JSCell::structureIDOffset()), structureID);
    jit.jump().linkTo(hasPlaces, &jit);

    isNotFirst.link(&jit);
    jit.addPtr(CCallHelpers::TrustedImm32(sizeof(Cache::Entry)), entry);
    failed.append(jit.branch32(CCallHelpers::NotEqual, structureID, structureIDOfEntry));
    jit.branchPtr(CCallHelpers::Equal, uid, uidOfEntry).linkTo(found, &jit);
    failed.link(&jit);
    jit.moveTrustedValue(JSValue(), resultGPR);
    jit.ret();

    LinkBuffer buffer(jit, GLOBAL_THUNK_ID, LinkBuffer::Profile::ExtraCTIThunk);
    return FINALIZE_THUNK(buffer, JITThunkPtrTag, "loadMegamorphicProperty"_s, "loadMegamorphicProperty");
}

void MegamorphicLoad::emitCall(CCallHelpers& jit, UniquedStringImpl* uid)
{
    jit.move(CCallHelpers::TrustedImmPtr(uid), scratchGPRs[0]);
    jit.nearCallThunk(CodeLocationLabel { JITThunks::sharedLazyCommonThunk(CommonJITThunkID::LoadMegamorphicPropertyWithThreads).retaggedCode<NoPtrTag>() });
}

// The code of one case. If the case has a shapeOfHandlerWithThreads(), that is all that the code may depend on, and it gets
// the rest from the handler. All threads then run the same code.
class InlineCacheCompiler::CaseWithThreads {
public:
    CaseWithThreads(InlineCacheCompiler& compiler, unsigned index, AccessCase& accessCase, CCallHelpers::JumpList& otherCase)
        : m_compiler(compiler)
        , m_jit(*compiler.m_jit)
        , m_cache(compiler.m_propertyCache)
        , m_case(accessCase)
        , m_index(index)
        , m_isShared(compiler.shapeOfHandlerWithThreads(accessCase))
        , m_base(m_cache.baseGPR())
        , m_value(m_cache.valueGPR())
        , m_scratch(compiler.m_scratchGPR)
        , m_allocator(compiler.makeDefaultScratchAllocator(m_scratch))
        , m_otherCase(otherCase)
    {
    }

    void generateGuard();
    void generate();

private:
    using Address = CCallHelpers::Address;
    using BaseIndex = CCallHelpers::BaseIndex;
    using Jump = CCallHelpers::Jump;
    using JumpList = CCallHelpers::JumpList;
    using TrustedImm32 = CCallHelpers::TrustedImm32;
    using TrustedImmPtr = CCallHelpers::TrustedImmPtr;
    using Entry = MegamorphicCacheWithThreads::Entry;
    using Kind = MegamorphicCacheWithThreads::Kind;
    using Prototype = PolyProtoAccessChain::Prototype;

    static Address inHandler(ptrdiff_t offset) { return Address(GPRInfo::handlerGPR, offset); }
    static Address structureIDOf(GPRReg cell) { return Address(cell, JSCell::structureIDOffset()); }
    static TrustedImm32 immediate(StructureID structureID) { return TrustedImm32(structureID.bits()); }

    // Once for a case, before its first jump to m_mismatch or m_busy.
    std::array<GPRReg, 4> takeRegisters(unsigned count);
    void restoreRegisters() { m_allocator.restoreReusedRegistersByPopping(m_jit, m_preservedState); }
    void succeed();
    void succeedWith(JSValue);
    void succeedWith(GPRReg);
    void continueAsUsual(GPRReg valueForScratch);
    void continueWithCall(GPRReg valueForScratch);

    void loadPolyProto(GPRReg object, GPRReg result);
    void checkPrototypes(GPRReg holder, GPRReg temporary);
    GPRReg findHolder(GPRReg holder, GPRReg temporary);
    void withSlot(GPRReg object, GPRReg temporary, NOESCAPE const auto& access);
    GPRReg loadProperty();
    void callCustomFunction();
    void replaceInGlobalObject();
    void change();
    void allocateStorage(const GrowthOfStorage&, GPRReg storage, GPRReg temporary);
    void moveToStorage(const GrowthOfStorage&, GPRReg storage);
    void walkPrototypesForInstanceOf();

    void loadArrayLength();
    void storeArrayLength();
    void accessLastIndex();
    Jump branchIfNotShape(IndexingType);
    void withIndex(IndexingType shape, NOESCAPE const Invocable<JumpList(GPRReg)> auto& access);
    void loadElement(IndexingType shape);
    void storeElement(IndexingType shape);

    [[nodiscard]] JumpList findEntry(GPRReg object, GPRReg entry, GPRReg temporary, bool passesStore = false);
    void checkPrototypesOfEntry(GPRReg entry, GPRReg holder, GPRReg temporary) { m_mismatch.append(emitCheckPrototypesOfEntry(m_jit, entry, holder, m_scratch, temporary)); }
    Jump branchOnKind(CCallHelpers::RelationalCondition condition, GPRReg entry, Kind kind) { return m_jit.branch8(condition, Address(entry, OBJECT_OFFSETOF(Entry, kind)), TrustedImm32(static_cast<uint8_t>(kind))); }
    void loadMegamorphic();
    void hasMegamorphic();
    void storeMegamorphic();

    InlineCacheCompiler& m_compiler;
    CCallHelpers& m_jit;
    PropertyInlineCache& m_cache;
    AccessCase& m_case;
    const unsigned m_index;
    const bool m_isShared;
    const GPRReg m_base;
    const GPRReg m_value;
    // It has the structure ID that was compared last, for as long as that is needed.
    const GPRReg m_scratch;
    ScratchRegisterAllocator m_allocator;
    ScratchRegisterAllocator::PreservedState m_preservedState;
    JumpList& m_otherCase;
    JumpList m_mismatch;
    // The case is the right one, so there is nothing to add to the cache.
    JumpList m_busy;
};

BEGIN_COMPILE_FOR_SIZE

std::array<GPRReg, 4> InlineCacheCompiler::CaseWithThreads::takeRegisters(unsigned count)
{
    std::array<GPRReg, 4> registers;
    for (unsigned i = 0; i < registers.size(); ++i)
        registers[i] = i < count ? m_allocator.allocateScratchGPR() : InvalidGPRReg;
    m_preservedState = m_allocator.preserveReusedRegistersByPushing(m_jit, ScratchRegisterAllocator::ExtraStackSpace::NoExtraSpace);
    return registers;
}

void InlineCacheCompiler::CaseWithThreads::succeed()
{
    restoreRegisters();
    m_compiler.succeed();
}

// The register of the result can be that of an operand or of the handler, so it is written last.
void InlineCacheCompiler::CaseWithThreads::succeedWith(JSValue result)
{
    m_jit.moveTrustedValue(result, m_value);
    succeed();
}

void InlineCacheCompiler::CaseWithThreads::succeedWith(GPRReg result)
{
    m_jit.move(result, m_value);
    succeed();
}

void InlineCacheCompiler::CaseWithThreads::continueAsUsual(GPRReg valueForScratch)
{
    m_jit.move(valueForScratch, m_scratch);
    restoreRegisters();
    m_compiler.generateAccessCase(m_index, m_case);
}

// The loads of the callee do not depend on those of the lookup.
void InlineCacheCompiler::CaseWithThreads::continueWithCall(GPRReg valueForScratch)
{
    Ordering::fenceLoads(m_jit);
    continueAsUsual(valueForScratch);
}

void InlineCacheCompiler::CaseWithThreads::generateGuard()
{
    if (!m_case.structure() && m_case.type() != AccessCase::ArrayLength)
        return;

    auto checkPointer = [&](GPRReg gpr, ptrdiff_t offsetInHandler, const void* expected) {
        m_otherCase.append(m_isShared ? m_jit.branchPtr(CCallHelpers::NotEqual, gpr, inHandler(offsetInHandler)) : m_jit.branchPtr(CCallHelpers::NotEqual, gpr, TrustedImmPtr(expected)));
    };
    if (JSValue key = primitiveKeyOf(m_case.type()))
        m_otherCase.append(m_jit.branch64(CCallHelpers::NotEqual, m_cache.propertyGPR(), CCallHelpers::TrustedImm64(JSValue::encode(key))));
    else if (m_cache.accessType == AccessType::InstanceOf)
        checkPointer(m_cache.prototypeGPR(), InlineCacheHandler::offsetOfHolder(), m_case.as<InstanceOfAccessCase>().prototype());
    else if (m_case.requiresInt32PropertyCheck())
        m_otherCase.append(m_jit.branch32(CCallHelpers::LessThan, m_cache.propertyGPR(), TrustedImm32(0)));
    else if (!hasConstantIdentifier(m_cache.accessType)) {
        RELEASE_ASSERT(m_case.requiresIdentifierNameMatch());
        m_jit.loadPtr(Address(m_cache.propertyGPR(), m_case.uid()->isSymbol() ? Symbol::offsetOfSymbolImpl() : JSString::offsetOfValue()), m_scratch);
        checkPointer(m_scratch, InlineCacheHandler::offsetOfUid(), m_case.uid());
    }

    if (m_case.type() == AccessCase::ArrayLength) {
        m_otherCase.append(m_jit.branchTest8(CCallHelpers::Zero, Address(m_base, JSCell::indexingTypeAndMiscOffset()), TrustedImm32(IsArray)));
        return;
    }
    if (m_case.viaGlobalProxy()) {
        m_otherCase.append(m_jit.branchIfNotType(m_base, GlobalProxyType));
        return;
    }
    m_jit.load32(structureIDOf(m_base), m_scratch);
    m_otherCase.append(m_isShared ? m_jit.branch32(CCallHelpers::NotEqual, m_scratch, inHandler(InlineCacheHandler::offsetOfStructureID())) : m_jit.branch32(CCallHelpers::NotEqual, m_scratch, immediate(m_case.structureID())));
}

void InlineCacheCompiler::CaseWithThreads::loadPolyProto(GPRReg object, GPRReg result)
{
    m_busy.append(ThreadsAccess::loadProperty(m_jit, object, m_scratch, knownPolyProtoOffset, result));
    m_mismatch.append(m_jit.branchIfNotCell(result));
}

// Leaves the last one in `holder`. That can be m_scratch, unless the chain has a poly proto object.
void InlineCacheCompiler::CaseWithThreads::checkPrototypes(GPRReg holder, GPRReg temporary)
{
    for (unsigned i = 0; i < depthOf(m_case); ++i) {
        bool isLoaded = isPrototypeOfPolyProto(m_case, i);
        if (isLoaded) {
            loadPolyProto(i ? holder : m_base, temporary);
            m_jit.move(temporary, holder);
            m_jit.load32(structureIDOf(holder), m_scratch);
        }

        if (m_isShared) {
            Address prototype(temporary, i * sizeof(Prototype));
            if (!i || isLoaded)
                m_jit.loadPtr(inHandler(InlineCacheHandler::offsetOfPrototypes()), temporary);
            if (isLoaded)
                m_mismatch.append(m_jit.branch32(CCallHelpers::NotEqual, m_scratch, prototype.withOffset(OBJECT_OFFSETOF(Prototype, structureID))));
            else {
                Ordering::makeDependent32(m_jit, temporary, m_scratch);
                m_mismatch.append(ThreadsAccess::checkPrototype(m_jit, prototype, holder, m_scratch));
            }
            continue;
        }

        const Prototype& prototype = m_case.polyProtoAccessChain()->knownPrototypes()[i];
        if (!isLoaded) {
            m_jit.move(TrustedImmPtr(prototype.object), temporary);
            Ordering::makeDependent32(m_jit, temporary, m_scratch);
            m_jit.move(temporary, holder);
            m_jit.load32(structureIDOf(holder), m_scratch);
        }
        m_mismatch.append(m_jit.branch32(CCallHelpers::NotEqual, m_scratch, immediate(prototype.structureID)));
    }
}

GPRReg InlineCacheCompiler::CaseWithThreads::findHolder(GPRReg holder, GPRReg temporary)
{
    if (!m_case.viaGlobalProxy()) {
        checkPrototypes(holder, temporary);
        return depthOf(m_case) ? holder : m_base;
    }
    RELEASE_ASSERT(!m_case.usesPolyProto());
    m_jit.loadPtr(Address(m_base, JSGlobalProxy::targetOffset()), holder);
    m_jit.load32(structureIDOf(holder), m_scratch);
    m_mismatch.append(m_isShared ? m_jit.branch32(CCallHelpers::NotEqual, m_scratch, inHandler(InlineCacheHandler::offsetOfStructureID())) : m_jit.branch32(CCallHelpers::NotEqual, m_scratch, immediate(m_case.structureID())));
    checkPrototypes(holder, temporary);
    return holder;
}

void InlineCacheCompiler::CaseWithThreads::withSlot(GPRReg object, GPRReg temporary, NOESCAPE const auto& access)
{
    bool isInline = isInlineOffset(m_case.offset());
    Address butterfly(object, JSObject::butterflyOffset());
    if (!m_isShared) {
        if (!isInline)
            m_jit.loadPtr(butterfly, temporary);
        return access(Address(isInline ? object : temporary, offsetRelativeToBase(m_case.offset())));
    }
    m_jit.load32SignedExtendTo64(inHandler(InlineCacheHandler::offsetOfEncodedOffset()), temporary);
    if (isInline)
        return access(BaseIndex(object, temporary, CCallHelpers::TimesEight));
    m_jit.lshift64(TrustedImm32(3), temporary);
    m_jit.add64(butterfly, temporary);
    access(Address(temporary));
}

GPRReg InlineCacheCompiler::CaseWithThreads::loadProperty()
{
    auto registers = takeRegisters(depthOf(m_case) || m_case.viaGlobalProxy() ? 2 : 1);
    GPRReg result = registers[0];
    GPRReg holder = findHolder(registers[1], result);
    Ordering::makeDependent32(m_jit, holder, m_scratch);
    withSlot(holder, result, [&](auto slot) {
        m_jit.load64(slot, result);
    });
    m_busy.append(ThreadsAccess::validateProperty(m_jit, holder, m_scratch, result));
    return result;
}

void InlineCacheCompiler::CaseWithThreads::callCustomFunction()
{
    auto registers = takeRegisters(2);
    GPRReg value = registers[0];
    GPRReg holder = findHolder(registers[1], value);
    for (auto& condition : m_case.conditionSet()) {
        if (condition.kind() != PropertyCondition::Equivalence)
            continue;
        PropertyOffset offset = m_case.polyProtoAccessChain()->chain().last().decode()->getConcurrently(m_case.uid());
        m_busy.append(ThreadsAccess::loadProperty(m_jit, holder, m_scratch, offset, value));
        m_mismatch.append(m_jit.branchPtr(CCallHelpers::NotEqual, value, TrustedImmPtr(condition.requiredValue().asCell())));
    }
    continueWithCall(holder);
}

void InlineCacheCompiler::CaseWithThreads::allocateStorage(const GrowthOfStorage& growth, GPRReg storage, GPRReg temporary)
{
    size_t size = growth.to * sizeof(JSValue);
    m_jit.loadPtr(&m_compiler.vm().auxiliarySpace().allocatorsForSizeSteps()[MarkedSpace::sizeClassToIndex(size)], m_scratch);
    m_jit.emitAllocate(storage, JITAllocator::variable(), m_scratch, temporary, m_busy);
    m_jit.emitFillStorageWithJSEmpty(storage, 0, growth.to - growth.from, m_scratch);
    m_jit.addPtr(TrustedImm32(size + sizeof(IndexingHeader)), storage);
}

void InlineCacheCompiler::CaseWithThreads::moveToStorage(const GrowthOfStorage& growth, GPRReg storage)
{
    Address butterfly(m_base, JSObject::butterflyOffset());
    if (growth.from)
        m_jit.loadPtr(butterfly, m_scratch);
    for (PropertyOffset offset = firstOutOfLineOffset; offset < firstOutOfLineOffset + growth.from; ++offset)
        m_jit.transfer64(Address(m_scratch, offsetRelativeToBase(offset)), Address(storage, offsetRelativeToBase(offset)));
    Ordering::storeRelease64(m_jit, storage, butterfly);
}

void InlineCacheCompiler::CaseWithThreads::replaceInGlobalObject()
{
    RELEASE_ASSERT(m_isShared && m_case.type() == AccessCase::Replace);
    auto registers = takeRegisters(2);
    GPRReg state = registers[0];
    GPRReg target = findHolder(registers[1], state);
    ThreadsAccess::Write write(m_jit, target, inHandler(InlineCacheHandler::offsetOfStructureID()), state, m_scratch);
    withSlot(target, m_scratch, [&](auto slot) {
        m_jit.store64(m_value, slot);
    });
    write.end(ThreadsAccess::RunsBarrier::Yes);
    succeed();

    write.linkFailures();
    m_busy.append(m_jit.jump());
}

// The caller of the cache runs the write barrier, for the base.
void InlineCacheCompiler::CaseWithThreads::change()
{
    if (m_case.viaGlobalProxy())
        return replaceInGlobalObject();
    GrowthOfStorage growth(m_case);
    auto registers = takeRegisters(growth.to || m_case.usesPolyProto() ? 2 : 1);
    GPRReg state = registers[0];
    checkPrototypes(m_case.usesPolyProto() ? registers[1] : m_scratch, state);
    if (growth.needsOperation) {
        m_busy.append(m_jit.jump());
        return;
    }
    if (growth.to)
        allocateStorage(growth, registers[1], state);

    RELEASE_ASSERT(m_isShared);
    ThreadsAccess::Write write(m_jit, m_base, inHandler(InlineCacheHandler::offsetOfStructureID()), state, m_scratch);
    if (growth.to)
        moveToStorage(growth, registers[1]);

    if (m_case.type() != AccessCase::SetPrivateBrand) {
        withSlot(m_base, m_scratch, [&](auto slot) {
            m_jit.store64(m_value, slot);
        });
    }

    switch (m_case.type()) {
    case AccessCase::Replace:
    case CASES_OF_PRIMITIVE_KEYS(Replace):
        break;
    default:
        m_jit.load32(inHandler(InlineCacheHandler::offsetOfNewStructureID()), m_scratch);
        write.storeStructureID(m_scratch);
    }
    write.end();
    succeed();

    write.linkFailures();
    m_busy.append(m_jit.jump());
}

void InlineCacheCompiler::CaseWithThreads::walkPrototypesForInstanceOf()
{
    auto registers = takeRegisters(2);
    GPRReg object = registers[0];
    GPRReg prototype = registers[1];
    m_busy.append(m_jit.branchIfNotObject(m_cache.prototypeGPR()));
    Jump isPrimitive = m_jit.branchIfNotObject(m_base);
    m_jit.move(m_base, object);

    auto loop = m_jit.label();
    m_jit.load32(structureIDOf(object), m_scratch);
    m_jit.emitNonNullDecodeZeroExtendedStructureID(m_scratch, prototype);
    m_busy.append(m_jit.branchTest8(CCallHelpers::NonZero, Address(prototype, Structure::indexingModeIncludingHistoryOffset() + JSCell::typeInfoFlagsOffset() - JSCell::indexingTypeAndMiscOffset()), TrustedImm32(OverridesGetPrototype)));
    m_jit.load64(Address(prototype, Structure::prototypeOffset()), prototype);
    Jump hasMonoProto = m_jit.branchIfNotEmpty(prototype);
    m_busy.append(ThreadsAccess::loadProperty(m_jit, object, m_scratch, knownPolyProtoOffset, prototype));
    hasMonoProto.link(&m_jit);
    Jump isInstance = m_jit.branchPtr(CCallHelpers::Equal, prototype, m_cache.prototypeGPR());
    m_jit.move(prototype, object);
    m_jit.branchIfCell(object).linkTo(loop, &m_jit);

    isPrimitive.link(&m_jit);
    succeedWith(jsBoolean(false));
    isInstance.link(&m_jit);
    succeedWith(jsBoolean(true));
}

void InlineCacheCompiler::CaseWithThreads::loadArrayLength()
{
    GPRReg length = takeRegisters(1)[0];
    JumpList mayMove = ElementAssembler::loadLength(m_jit, m_base, length, m_scratch);
    auto hasLength = m_jit.label();
    m_jit.boxInt32(length, m_value);
    succeed();

    mayMove.link(&m_jit);
    m_busy.append(ElementAssembler::loadMovingLength(m_jit, m_base, length, m_scratch));
    m_jit.jump().linkTo(hasLength, &m_jit);
}

void InlineCacheCompiler::CaseWithThreads::accessLastIndex()
{
#if ENABLE(DFG_JIT)
    RELEASE_ASSERT(hasConstantIdentifier(m_cache.accessType));
    m_otherCase.append(m_jit.branchIfNotType(m_base, RegExpObjectType));
    // It is restricted to a thread. That happens with the others stopped.
    m_otherCase.append(m_jit.branchTest8(CCallHelpers::NonZero, Address(m_base, JSCell::typeInfoFlagsOffset()), TrustedImm32(OverridesGetPrototype)));
    GPRReg temporary = takeRegisters(1)[0];
    m_jit.loadCurrentVM(temporary);
    if (m_case.type() == AccessCase::RegExpLastIndexStore)
        m_busy.append(DFG::SharedBuiltins::storeLastIndex(m_jit, temporary, m_base, m_value, m_scratch, temporary));
    else {
        m_busy.append(DFG::SharedBuiltins::loadLastIndex(m_jit, temporary, m_base, temporary, m_scratch));
        m_jit.move(temporary, m_value);
    }
    succeed();
#endif
}

void InlineCacheCompiler::CaseWithThreads::storeArrayLength()
{
    RELEASE_ASSERT(hasConstantIdentifier(m_cache.accessType));
    m_otherCase.append(m_jit.branchIfNotType(m_base, ArrayType));
    GPRReg temporary = takeRegisters(1)[0];
    m_busy.append(m_jit.branchIfNotInt32(m_value));
    m_jit.load8(Address(m_base, JSCell::indexingTypeAndMiscOffset()), m_scratch);
    m_jit.and32(TrustedImm32(IndexingShapeMask | CopyOnWrite), m_scratch);
    for (IndexingType shape : { ContiguousShape, Int32Shape, DoubleShape }) {
        Jump hasOtherShape = m_jit.branch32(CCallHelpers::NotEqual, m_scratch, TrustedImm32(shape));
        m_busy.append(ElementAssembler::shorten(m_jit, shape, m_base, m_value, m_scratch, temporary));
        succeed();
        hasOtherShape.link(&m_jit);
    }
    m_busy.append(m_jit.jump());
}

CCallHelpers::Jump InlineCacheCompiler::CaseWithThreads::branchIfNotShape(IndexingType shape)
{
    m_jit.load8(Address(m_base, JSCell::indexingTypeAndMiscOffset()), m_scratch);
    m_jit.and32(TrustedImm32(IndexingShapeMask), m_scratch);
    return m_jit.branch32(CCallHelpers::NotEqual, m_scratch, TrustedImm32(shape));
}

// The access succeeds or jumps. The operands of a handler only have to be kept if it fails.
void InlineCacheCompiler::CaseWithThreads::withIndex(IndexingType shape, NOESCAPE const Invocable<JumpList(GPRReg)> auto& access)
{
    GPRReg index = m_cache.propertyGPR();
    m_jit.zeroExtend32ToWord(index, index);
    access(index).link(&m_jit);

    m_jit.boxInt32(index, index);
    m_mismatch.append(branchIfNotShape(shape));
    m_busy.append(m_jit.jump());
}

void InlineCacheCompiler::CaseWithThreads::loadElement(IndexingType shape)
{
    auto succeedWithElement = [&] {
        if (m_cache.accessType == AccessType::InByVal)
            succeedWith(jsBoolean(true));
        else
            succeedWith(m_scratch);
    };
    auto registers = takeRegisters(2);
    withIndex(shape, [&](GPRReg index) {
        JumpList failed;
        if (shape != ArrayStorageShape) {
            JumpList mayMove = ElementAssembler::loadElement(m_jit, shape, m_base, index, m_scratch, registers[0], registers[1]);
            succeedWithElement();
            mayMove.link(&m_jit);
            failed.append(m_jit.branchTest8(CCallHelpers::Zero, Address(m_base, JSCell::typeInfoFlagsOffset()), TrustedImm32(TypeInfoPerCellBit)));
        }
        failed.append(branchIfNotShape(shape));
        failed.append(ElementAssembler::loadMovingElement(m_jit, shape, m_base, index, m_scratch, registers[0]));
        succeedWithElement();
        return failed;
    });
}

void InlineCacheCompiler::CaseWithThreads::storeElement(IndexingType shape)
{
    // So that a site with several shapes locks once.
    m_jit.load8(Address(m_base, JSCell::indexingTypeAndMiscOffset()), m_scratch);
    m_jit.and32(TrustedImm32(IndexingShapeMask | CopyOnWrite), m_scratch);
    m_otherCase.append(m_jit.branch32(CCallHelpers::NotEqual, m_scratch, TrustedImm32(shape)));
    if (shape == Int32Shape)
        m_otherCase.append(m_jit.branchIfNotInt32(m_value));

    bool isDouble = shape == DoubleShape;
    auto registers = takeRegisters(1 + isDouble);
    GPRReg bits = isDouble ? registers[1] : m_value;
    if (isDouble)
        m_mismatch.append(ElementAssembler::convertToDoubleElement(m_jit, m_value, bits, m_compiler.m_scratchFPR));

    withIndex(shape, [&](GPRReg index) {
        JumpList failed;
        auto storeBelow = [&](ElementAssembler::Bound bound) {
            failed.append(ElementAssembler::storeElement(m_jit, shape, bound, m_base, index, bits, m_scratch, registers[0]));
            succeed();
        };
        // The first append is left to the slow path, which notes it.
        if (GPRReg profile = m_cache.arrayProfileGPR(); profile != InvalidGPRReg) {
            constexpr OptionSet<ArrayProfileFlag> flags { ArrayProfileFlag::MayStoreHole, ArrayProfileFlag::OutOfBounds };
            Jump hasAppended = m_jit.branchTest32(CCallHelpers::NonZero, Address(profile, ArrayProfile::offsetOfArrayProfileFlags()), TrustedImm32(flags.toRaw()));
            storeBelow(ElementAssembler::Bound::Length);
            hasAppended.link(&m_jit);
        }
        storeBelow(ElementAssembler::Bound::Vector);
        return failed;
    });
}

CCallHelpers::JumpList InlineCacheCompiler::CaseWithThreads::findEntry(GPRReg object, GPRReg entry, GPRReg temporary, bool passesStore)
{
    // An entry holds on to its name, so no rope and no other text has the same pointer.
    GPRReg uid = temporary;
    if (!hasConstantIdentifier(m_cache.accessType)) {
        GPRReg key = m_cache.propertyGPR();
        m_mismatch.append(m_jit.branchIfNotCell(key));
        Jump isString = m_jit.branchIfString(key);
        m_mismatch.append(m_jit.branchIfNotSymbol(key));
        isString.link(&m_jit);
        static_assert(Symbol::offsetOfSymbolImpl() == JSString::offsetOfValue());
        m_jit.loadPtr(Address(key, JSString::offsetOfValue()), uid);
    } else
        m_jit.loadPtr(inHandler(InlineCacheHandler::offsetOfUid()), uid);
    return emitFindEntry(m_jit, inHandler(InlineCacheHandler::offsetOfMegamorphicTable()), object, uid, m_scratch, entry, passesStore);
}

void InlineCacheCompiler::CaseWithThreads::loadMegamorphic()
{
    auto registers = takeRegisters(3);
    GPRReg entry = registers[0];
    GPRReg holder = registers[1];
    GPRReg offset = registers[2];
    GPRReg result = entry;
    m_jit.move(m_base, holder);
    auto lookUp = m_jit.label();
    JumpList hasNoEntry = findEntry(holder, entry, offset);
    checkPrototypesOfEntry(entry, holder, offset);

    m_jit.load32SignedExtendTo64(Address(entry, OBJECT_OFFSETOF(Entry, encodedOffset)), offset);
    Jump isAbsent = m_jit.branchTest32(CCallHelpers::Zero, offset);
    Jump isNotPlain = branchOnKind(CCallHelpers::NotEqual, entry, Kind::Plain);
    m_busy.append(ThreadsAccess::loadPropertyWithEncodedOffset(m_jit, holder, m_scratch, offset, result));
    succeedWith(result);

    isNotPlain.link(&m_jit);
    Jump isAccessor = branchOnKind(CCallHelpers::Equal, entry, Kind::Accessor);
    loadPolyProto(holder, result);
    m_jit.move(result, holder);
    m_jit.jump().linkTo(lookUp, &m_jit);

    bool isPrivate = m_cache.accessType == AccessType::GetPrivateName || m_cache.accessType == AccessType::GetPrivateNameById;
    if (isPrivate)
        m_mismatch.append(hasNoEntry);
    else {
        // A string has the entries of its prototype, since there are none for a length or an index.
        hasNoEntry.link(&m_jit);
        m_mismatch.append(m_jit.branchIfNotString(holder));
        m_jit.loadPtr(Address(m_cache.propertyCacheGPR(), PropertyInlineCache::offsetOfGlobalObject()), holder);
        m_jit.loadPtr(Address(holder, JSGlobalObject::offsetOfStringPrototype()), holder);
        m_jit.jump().linkTo(lookUp, &m_jit);
    }

    if (m_cache.throwsIfAbsent || isPrivate)
        m_busy.append(isAbsent);
    else {
        isAbsent.link(&m_jit);
        succeedWith(jsUndefined());
    }

    if (m_case.type() != AccessCase::LoadMegamorphicGetter) {
        m_mismatch.append(isAccessor);
        return;
    }
    isAccessor.link(&m_jit);
    m_busy.append(ThreadsAccess::loadPropertyWithEncodedOffset(m_jit, holder, m_scratch, offset, result));
    continueWithCall(result);
}

void InlineCacheCompiler::CaseWithThreads::hasMegamorphic()
{
    auto registers = takeRegisters(3);
    GPRReg entry = registers[0];
    GPRReg holder = registers[1];
    GPRReg temporary = registers[2];
    m_jit.move(m_base, holder);
    auto lookUp = m_jit.label();
    m_mismatch.append(findEntry(holder, entry, temporary));
    checkPrototypesOfEntry(entry, holder, temporary);
    Jump goesOn = branchOnKind(CCallHelpers::Equal, entry, Kind::PolyProto);
    m_jit.load32(Address(entry, OBJECT_OFFSETOF(Entry, encodedOffset)), entry);
    m_jit.compare32(CCallHelpers::NotEqual, entry, TrustedImm32(0), entry);
    m_jit.boxBoolean(entry, m_value);
    succeed();

    goesOn.link(&m_jit);
    loadPolyProto(holder, temporary);
    m_jit.move(temporary, holder);
    m_jit.jump().linkTo(lookUp, &m_jit);
}

void InlineCacheCompiler::CaseWithThreads::storeMegamorphic()
{
    auto registers = takeRegisters(3);
    GPRReg entry = registers[0];
    GPRReg state = registers[1];
    GPRReg offset = registers[2];
    m_mismatch.append(findEntry(m_base, entry, offset));
    Jump isNotPlain;
    switch (m_cache.accessType) {
    case AccessType::PutByIdDirectStrict:
    case AccessType::PutByIdDirectSloppy:
    case AccessType::PutByValDirectStrict:
    case AccessType::PutByValDirectSloppy:
        // The entry can be from an ordinary store, which only does the same if it adds to a plain object.
        m_mismatch.append(m_jit.branchIfNotType(m_base, FinalObjectType));
        m_mismatch.append(m_jit.branchTest32(CCallHelpers::Zero, Address(entry, OBJECT_OFFSETOF(Entry, newStructureID))));
        break;
    default:
        isNotPlain = branchOnKind(CCallHelpers::NotEqual, entry, Kind::Plain);
        checkPrototypesOfEntry(entry, m_scratch, offset);
    }

    auto store = m_jit.label();
    for (unsigned capacity = 0; capacity <= MegamorphicCacheWithThreads::maxNewCapacity; capacity = std::max(capacity * outOfLineGrowthFactor, initialOutOfLineCapacity)) {
        Jump needsOtherStorage = m_jit.branch8(CCallHelpers::NotEqual, Address(entry, OBJECT_OFFSETOF(Entry, newCapacity)), TrustedImm32(capacity));
        GrowthOfStorage growth(capacity);
        GPRReg storage = offset;
        if (capacity)
            allocateStorage(growth, storage, state);

        ThreadsAccess::Write write(m_jit, m_base, Address(entry, OBJECT_OFFSETOF(Entry, structureID)), state, m_scratch);
        if (capacity)
            moveToStorage(growth, storage);
        m_jit.load32SignedExtendTo64(Address(entry, OBJECT_OFFSETOF(Entry, encodedOffset)), offset);
        m_jit.storePropertyWithEncodedOffset(m_value, m_base, offset, m_scratch);
        m_jit.load32(Address(entry, OBJECT_OFFSETOF(Entry, newStructureID)), m_scratch);
        Jump replaces = m_jit.branchTest32(CCallHelpers::Zero, m_scratch);
        write.storeStructureID(m_scratch);
        replaces.link(&m_jit);
        write.end();
        succeed();

        write.linkFailures();
        m_busy.append(m_jit.jump());
        needsOtherStorage.link(&m_jit);
    }
    m_busy.append(m_jit.jump());

    if (!isNotPlain.isSet())
        return;
    isNotPlain.link(&m_jit);
    m_mismatch.append(branchOnKind(CCallHelpers::NotEqual, entry, Kind::PolyProto));
    GPRReg prototypeAndItsEntry = state;
    loadPolyProto(m_base, prototypeAndItsEntry);
    m_mismatch.append(findEntry(prototypeAndItsEntry, prototypeAndItsEntry, offset, /* passesStore */ true));
    checkPrototypesOfEntry(prototypeAndItsEntry, m_scratch, offset);
    m_jit.jump().linkTo(store, &m_jit);
}

void InlineCacheCompiler::CaseWithThreads::generate()
{
    switch (m_case.type()) {
    case AccessCase::Load:
    case CASES_OF_PRIMITIVE_KEYS(Load):
        succeedWith(loadProperty());
        break;

    case AccessCase::Getter:
    case AccessCase::Setter:
    case AccessCase::IntrinsicGetter:
        continueWithCall(loadProperty());
        break;

    case AccessCase::CustomValueGetter:
    case AccessCase::CustomAccessorGetter:
    case AccessCase::CustomValueSetter:
        callCustomFunction();
        break;

    // See AccessWithThreads::tryPutByCase().
    case AccessCase::CustomAccessorSetter:
        checkPrototypes(m_scratch, takeRegisters(1)[0]);
        m_busy.append(m_jit.jump());
        break;

    case AccessCase::Miss:
    case CASES_OF_PRIMITIVE_KEYS(Miss):
    case AccessCase::IndexedNoIndexingMiss:
    case AccessCase::IndexedNoIndexingInMiss:
    case AccessCase::InHit:
    case AccessCase::InMiss:
    case AccessCase::InstanceOfHit:
    case AccessCase::InstanceOfMiss:
    case AccessCase::DeleteMiss:
    case AccessCase::DeleteNonConfigurable: {
        auto registers = takeRegisters(m_case.usesPolyProto() ? 2 : !!depthOf(m_case));
        findHolder(m_case.usesPolyProto() ? registers[1] : m_scratch, registers[0]);
        continueAsUsual(m_scratch);
        break;
    }

    case AccessCase::CheckPrivateBrand:
        m_compiler.succeed();
        break;

    case AccessCase::Replace:
    case CASES_OF_PRIMITIVE_KEYS(Replace):
    case AccessCase::Transition:
    case CASES_OF_PRIMITIVE_KEYS(Transition):
    case AccessCase::SetPrivateBrand:
        change();
        break;

    case AccessCase::ArrayLength:
        loadArrayLength();
        break;

    case AccessCase::ArrayLengthStore:
        storeArrayLength();
        break;

    case AccessCase::RegExpLastIndexLoad:
    case AccessCase::RegExpLastIndexStore:
        accessLastIndex();
        break;

    case AccessCase::IndexedArrayStorageLoad:
    case AccessCase::IndexedArrayStorageInHit:
        loadElement(ArrayStorageShape);
        break;

#define ELEMENTS(name) \
    case AccessCase::Indexed##name##Load: \
    case AccessCase::Indexed##name##InHit: \
        loadElement(name##Shape); \
        break; \
    case AccessCase::Indexed##name##Store: \
        storeElement(name##Shape); \
        break;
    ELEMENTS(Int32)
    ELEMENTS(Double)
    ELEMENTS(Contiguous)
#undef ELEMENTS

    case AccessCase::InstanceOfMegamorphic:
        walkPrototypesForInstanceOf();
        break;

    case AccessCase::LoadMegamorphic:
    case AccessCase::LoadMegamorphicGetter:
    case AccessCase::IndexedMegamorphicLoad:
        loadMegamorphic();
        break;

    case AccessCase::InMegamorphic:
    case AccessCase::IndexedMegamorphicIn:
        hasMegamorphic();
        break;

    case AccessCase::StoreMegamorphic:
    case AccessCase::IndexedMegamorphicStore:
        storeMegamorphic();
        break;

    default:
        RELEASE_ASSERT_NOT_REACHED();
    }

    auto leave = [&](JumpList& from, JumpList& to) {
        if (!m_allocator.didReuseRegisters() || from.empty())
            return to.append(from);
        from.link(&m_jit);
        restoreRegisters();
        to.append(m_jit.jump());
    };
    leave(m_mismatch, m_otherCase);
    leave(m_busy, m_compiler.m_failAndIgnore);
}

bool InlineCacheCompiler::tryGenerateWithThreads(unsigned index, AccessCase& accessCase, CCallHelpers::JumpList* failedGuard)
{
    auto kind = accessCaseWithThreads(accessCase.type());
    RELEASE_ASSERT(kind != AccessCaseWithThreads::Generic);
    if (kind == AccessCaseWithThreads::Safe)
        return false;

    CaseWithThreads generator(*this, index, accessCase, failedGuard ? *failedGuard : m_failAndRepatch);
    if (failedGuard)
        generator.generateGuard();
    generator.generate();
    return true;
}

#undef CASES_OF_PRIMITIVE_KEYS
#undef CASES_OF_SHAPES
#undef CASES_OF_TYPED_ARRAY

END_COMPILE_FOR_SIZE

} // namespace JSC

#endif
