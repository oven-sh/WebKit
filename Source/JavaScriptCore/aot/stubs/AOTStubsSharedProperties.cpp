/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTStubsSharedProperties.h"

#if ENABLE(AOT)

#include "AOTInstance.h"
#include "AOTRuntimeTable.h"
#include "AOTStubHelpers.h"
#include "AOTStubProgramTables.h"
#include "AOTStubRegisters.h"
#include "AOTStubsBarriers.h"
#include "AOTStubsClosures.h"
#include "AOTStubsField.h"
#include "AOTStubsKeyed.h"
#include "AOTStubsObjectCopy.h"
#include "AOTStubsOwnership.h"
#include "AOTStubsPropertyAccessors.h"
#include "AOTStubsPropertyExtraProperties.h"
#include "AOTStubsPropertyProbes.h"
#include "AOTStubsSharedArrays.h"
#include "AOTStubsStrings.h"
#include "CellLockAssembler.h"
#include "JSArrayBufferView.h"
#include "JSObject.h"

namespace JSC { namespace AOT {

// The slots come from the thread's hashed table. Their ordinary handlers are of no use here: those load the structure of
// the receiver again, file what they find under it, and go on to stubs that search property tables.
namespace SharedProperties {

using Address = CCallHelpers::Address;
using BaseIndex = CCallHelpers::BaseIndex;
using Jump = CCallHelpers::Jump;
using JumpList = CCallHelpers::JumpList;
using Label = CCallHelpers::Label;
using TrustedImm32 = CCallHelpers::TrustedImm32;
using TrustedImm64 = CCallHelpers::TrustedImm64;

enum class NamedBy : bool { Number, Key };
enum class RunsCode : bool { No, Yes };

static StubSignature signatureFor(NamedBy namedBy, unsigned numberOfOperands, bool hasResult)
{
    StubSignature signature = hasResult ? StubSignature::withGPRResult({ }) : StubSignature::withoutResult({ });
    constexpr std::array registers { firstStubOperandRegister, StubRegister::A1, StubRegister::A2, StubRegister::T9 };
    for (StubRegister operand : std::span { registers }.first(numberOfOperands))
        signature.addOperand(gprOf(operand));
    if (namedBy == NamedBy::Number)
        signature.immediate = gprOf(stubImmediateRegister);
    return signature;
}

// What is added to the StructureID in a KeyedValuePlace for reads. The ordinary stubs add less or more, so neither kind trusts the places of the other.
enum class PlaceForm : uint8_t { WordInCell = 8, WordInCellOrUndefined, Absent, WordInStorage, ExtraProperty };
static_assert(KeyedValuePlace::fieldInExtensionBits < static_cast<uint8_t>(PlaceForm::WordInCell) && static_cast<uint8_t>(PlaceForm::ExtraProperty) < KeyedValuePlace::inheritedValues(true).minKind);

class Access {
public:
    Access(StubAssembler& jit, NamedBy namedBy)
        : jit(jit)
        , namedBy(namedBy)
        , receiver(jit.operand(0))
        , name(namedBy == NamedBy::Number ? jit.immediate() : jit.operand(1))
        , header(jit.allocateScratch(slotHeaderRegister))
        , payload(jit.allocateScratch(slotPayloadRegister))
        , T10(jit.allocateScratch(StubRegister::T10))
        , T11(jit.allocateScratch(StubRegister::T11))
        , T14(jit.allocateScratch(StubRegister::T14))
    {
    }

    void read(RunsCode);
    void store(PutMode);
    void test(PresenceQuestion);

private:
    // As in Reflect.get() and Reflect.set(), the last operand is what an accessor is called with.
    bool hasOtherThis() const { return jit.key().family() == StubFamily::GetSharedForReceiver || jit.key().family() == StubFamily::PutSharedForReceiver; }

    void armForProxy(TrapOfProxy trap, GPRReg value = InvalidGPRReg, bool isStrict = false)
    {
        armFor({ Slot::Kind::Uncacheable }, [&](const CachedSlot&) {
            JumpList isNoProxy;
            loadProxySlotKey(jit, SlotForm::Slot, header, payload, isNoProxy);
            if (trap == TrapOfProxy::Set) {
                jit.move(value, T10);
                jit.move(TrustedImm32(isStrict), T14);
                checkStubOperands(throughSharedProxy(trap), { receiver, payload, T10, T14 });
            } else
                checkStubOperands(throughSharedProxy(trap), { receiver, payload, header });
            jit.jumpToStub(throughSharedProxy(trap));
            isNoProxy.link(&jit);
        });
    }

    void loadNameIntoT10()
    {
        if (namedBy == NamedBy::Number)
            return loadIdentifier(jit, name, T10, slowPath);
        loadNameOfKey(jit, name, T10, T11, slowPath);
        // What is filed under a symbol of prepareHoldersBeforeLookupsUnder() is for looks by name.
        Jump isString = jit.branchIfString(name);
        slowPath.append(jit.branchTest8(CCallHelpers::NonZero, Address(name, JSCell::typeInfoFlagsOffset()), TrustedImm32(TypeInfoPerCellBit)));
        isString.link(&jit);
    }

    // Leaves the kind of the slot in T10, and the name of a key in nameOfKey until an arm is entered.
    static constexpr FPRReg nameOfKey = CCallHelpers::fpTempRegister;
    void findSlot(SlotAccess access, Address structureID, JumpList& hasNoSlot)
    {
        if (namedBy == NamedBy::Key) {
            findNameOfKey(jit, name, T10, { T11, T14, header, payload }, keyHasNoName);
            jit.move64ToDouble(T10, nameOfKey);
        } else
            loadNameIntoT10();
        jit.load32(structureID, T11);
        slowPath.append(branchIfChainChangesArePosted(jit, T14));
        findHashedSlot(jit, access, { .structureID = T11, .uid = T10, .entry = T14, .header = header, .payload = payload, .scratch = payload, .kind = T10 }, hasNoSlot);
    }

    bool usesPlaces() const { return namedBy == NamedBy::Key; }

    static BaseIndex inPlace(GPRReg place, ptrdiff_t offset) { return BaseIndex(instanceGPR, place, CCallHelpers::TimesOne, InstanceLayout::offsetOfKeyedValuePlaces + KeyedValuePlace::offsetOfFirst(SlotAccess::Read) + offset); }

    void locatePlaceIntoT14()
    {
        jit.add32(name, header, T14);
        jit.and32(TrustedImm32(KeyedValuePlace::offsetMask), T14);
    }

    // With the operand in T11. It goes under the structure of the slot, which the receiver may no longer have.
    void filePlace(PlaceForm form)
    {
        locatePlaceIntoT14();
        jit.storePtr(name, inPlace(T14, OBJECT_OFFSETOF(KeyedValuePlace, key)));
        jit.store32(T11, inPlace(T14, OBJECT_OFFSETOF(KeyedValuePlace, wordIndex)));
        jit.add32(TrustedImm32(static_cast<uint8_t>(form)), header, T11);
        jit.store32(T11, inPlace(T14, OBJECT_OFFSETOF(KeyedValuePlace, structureID)));
        if (form == PlaceForm::Absent || form == PlaceForm::WordInCellOrUndefined)
            jit.store8(TrustedImm32(1), Address(instanceGPR, AOT_INSTANCE_OFFSET(propertyCaches.placesSayAbsence)));
    }

    // Of an own value, a field, an extra property or an absence.
    void filePlace(const CachedSlot& slot)
    {
        if (!usesPlaces())
            return;
        JumpList done;
        if (slot.kind() == Slot::Kind::Absent)
            filePlace(PlaceForm::Absent);
        else if (slot.kind() == Slot::Kind::ExtraProperty) {
            slot.loadSecondPayloadWord(jit, T11);
            jit.signExtend16To32(T11, T14);
            done.append(jit.branch32(CCallHelpers::NotEqual, T11, T14));
            jit.lshift32(TrustedImm32(16), T11);
            slot.loadHiddenWordOffset(jit, T14);
            jit.or32(T14, T11);
            filePlace(PlaceForm::ExtraProperty);
        } else {
            const bool isField = slot.kind() == Slot::Kind::Field;
            if (isField) {
                done.append(slot.branchIfFlag(jit, Slot::isOutOfLine));
                done.append(jit.branch32(CCallHelpers::Above, payload, TrustedImm32(SlotData::create(SlotData::maxOffset, representationsReadAsEncodedValues.back()).encoded())));
                jit.and32(TrustedImm32(SlotData::maxOffset), payload, T11);
            } else {
                slot.loadOwnWordIndex(jit, T11);
                jit.lshift32(TrustedImm32(3), T11);
            }
            Jump isPlain = slot.branchUnlessFlag(jit, isField ? Slot::absentIsUndefined : Slot::isOutOfLine);
            filePlace(isField ? PlaceForm::WordInCellOrUndefined : PlaceForm::WordInStorage);
            done.append(jit.jump());
            isPlain.link(&jit);
            filePlace(PlaceForm::WordInCell);
        }
        done.link(&jit);
    }

    // Falls through unless a place answers. An own value is in T10, validated as one from a slot is.
    void askPlace(NOESCAPE const Invocable<void()> auto& returnOwnValue, NOESCAPE const Invocable<void()> auto& returnAbsence)
    {
        if (!usesPlaces())
            return;
        const GPRReg form = T11;
        const GPRReg operand = payload;
        JumpList missed;
        auto branchUnlessForm = [&](PlaceForm expected) { return jit.branch32(CCallHelpers::NotEqual, form, TrustedImm32(static_cast<uint8_t>(expected) - static_cast<uint8_t>(PlaceForm::WordInCell))); };
        auto returnWordAt = [&](BaseIndex word, PlaceForm place) {
            jit.load64(word, T10);
            missed.append(CellLockAssembler::branchIfLockedOrStructureChanged(jit, receiver, header, T10));
            if (place == PlaceForm::ExtraProperty)
                Ordering::fenceLoads(jit); // See fieldIsMovedUnderLock.
            Jump isEmpty = jit.branchTest64(CCallHelpers::Zero, T10);
            returnOwnValue();
            return isEmpty;
        };
        jit.load32(Address(receiver, JSCell::structureIDOffset()), header);
        Ordering::makeDependent32(jit, receiver, header);
        locatePlaceIntoT14();
        missed.append(jit.branchPtr(CCallHelpers::NotEqual, inPlace(T14, OBJECT_OFFSETOF(KeyedValuePlace, key)), name));
        jit.load32(inPlace(T14, OBJECT_OFFSETOF(KeyedValuePlace, structureID)), form);
        jit.load32SignedExtendTo64(inPlace(T14, OBJECT_OFFSETOF(KeyedValuePlace, wordIndex)), operand);
        jit.sub32(header, form);
        jit.sub32(TrustedImm32(static_cast<uint8_t>(PlaceForm::WordInCell)), form);
        Jump isNotInCell = jit.branch32(CCallHelpers::Above, form, TrustedImm32(1));
        returnWordAt(BaseIndex(receiver, operand, CCallHelpers::TimesOne), PlaceForm::WordInCell).link(&jit);
        missed.append(branchUnlessForm(PlaceForm::WordInCellOrUndefined));
        Label isAbsent = jit.label();
        missed.append(branchIfChainChangesArePosted(jit, T14));
        returnAbsence();

        isNotInCell.link(&jit);
        Jump isNotInStorage = branchUnlessForm(PlaceForm::WordInStorage);
        jit.loadPtr(Address(receiver, JSObject::butterflyOffset()), T10);
        missed.append(returnWordAt(BaseIndex(T10, operand, CCallHelpers::TimesOne), PlaceForm::WordInStorage));

        isNotInStorage.link(&jit);
        Jump isNoExtraProperty = branchUnlessForm(PlaceForm::ExtraProperty);
        jit.zeroExtend16To32(operand, T14);
        loadExtraProperties(jit, receiver, T14, T10, missed);
        jit.rshift64(TrustedImm32(16), operand);
        Jump isInCellOfExtraProperties = jit.branchTest64(CCallHelpers::PositiveOrZero, operand);
        jit.loadPtr(Address(T10, JSObject::butterflyOffset()), T10);
        isInCellOfExtraProperties.link(&jit);
        missed.append(returnWordAt(BaseIndex(T10, operand, CCallHelpers::TimesEight), PlaceForm::ExtraProperty));

        isNoExtraProperty.link(&jit);
        missed.append(branchUnlessForm(PlaceForm::Absent));
        jit.jump().linkTo(isAbsent, &jit);
        missed.link(&jit);
    }

    // For a key that has no slot. Jumps with the index in the place of the key if that is the text of one.
    Jump replaceTextOfIndex()
    {
        JumpList isNoIndex { jit.branchIfNotCell(receiver) };
        findIndexOfKey(jit, receiver, name, { T10, T11, T14, header, payload }, isNoIndex);
        jit.recordClobbers(RegisterSet { name });
        boxInt32(jit, T14, name);
        Jump isIndex = jit.jump();
        isNoIndex.link(&jit);
        return isIndex;
    }

    // Goes on with a name that has no slot. The text of an index becomes a key that is no cell.
    void linkNamesWithoutSlot(JumpList& hasNoSlot, JumpList& keyIsNoCell)
    {
        if (namedBy == NamedBy::Number)
            return hasNoSlot.link(&jit);
        keyHasNoName.link(&jit);
        keyIsNoCell.append(replaceTextOfIndex());
        slowPath.append(jit.jump());
        hasNoSlot.link(&jit);
        keyIsNoCell.append(replaceTextOfIndex());
    }

    // Where the arms of these kinds have the object.
    struct StoresInSection {
        JumpList field;
        JumpList fieldCreation;
        JumpList transition;
        JumpList extraPropertyAddition;
    };
    StoresInSection storeAsOwner(PutMode, GPRReg value);

    // For a FieldOrInheritedAccessor that keeps the order word of an object without the field.
    Jump branchUnlessOrderLeavesFieldOut()
    {
        jit.load32(Address(receiver, offsetOfOrderWord), T11);
        jit.and32(TrustedImm32(static_cast<int32_t>(orderAndCountMask | orderWordHasFieldOutsideSlot)), T11);
        return jit.branch32(CCallHelpers::NotEqual, T11, payload);
    }

    void loadNumberOfFunctionIntoT11()
    {
        Jump isSlim = jit.branchIfNotType(receiver, CompiledClosureType);
        jit.load64(Address(receiver, offsetOfClosureEntry), T11);
        Jump hasWord = jit.jump();
        isSlim.link(&jit);
        loadWordOfClosureFoundSlim(jit, receiver, T11);
        hasWord.link(&jit);
        extractBits(jit, T11, ClosureWord::functionShift, ClosureWord::numberOfFunctionBits, T11);
    }

    // The code of an arm does not fall through.
    void armFor(std::initializer_list<Slot::Kind> kinds, NOESCAPE const Invocable<void(const CachedSlot&)> auto& emit)
    {
        JumpList matches;
        for (Slot::Kind kind : std::span { kinds }.subspan(1))
            matches.append(jit.branch32(CCallHelpers::Equal, T10, TrustedImm32(static_cast<uint8_t>(kind))));
        Jump isOther = jit.branch32(CCallHelpers::NotEqual, T10, TrustedImm32(static_cast<uint8_t>(*kinds.begin())));
        matches.link(&jit);
        emit(CachedSlot(SlotForm::Slot, *kinds.begin(), header, payload));
        isOther.link(&jit);
    }

    Jump branchIfStructureChanged() { return jit.branch32(CCallHelpers::NotEqual, header, Address(receiver, JSCell::structureIDOffset())); }

    // The field may have moved to the extra properties, which changes the structure first.
    void validateEmptySlot()
    {
        CellLockAssembler::acquireFence(jit);
        slowPath.append(branchIfStructureChanged());
    }

    void validateT10()
    {
        slowPath.append(CellLockAssembler::branchIfLockedOrStructureChanged(jit, receiver, header, T10));
        slowPath.append(jit.branchTest64(CCallHelpers::Zero, T10));
    }

    void loadPropertyIntoT10(const CachedSlot& slot)
    {
        Ordering::makeDependent32(jit, receiver, Address(receiver, JSCell::structureIDOffset()));
        loadValueBySlot(jit, slot, receiver, T10, T11, T10);
        validateT10();
    }

    // The structure of the receiver stands for that of its extra properties, and its lock covers them.
    void loadExtraPropertyIntoT10(const CachedSlot& slot)
    {
        Ordering::makeDependent32(jit, receiver, Address(receiver, JSCell::structureIDOffset()));
        locateExtraProperty(jit, slot, { .object = receiver, .extraProperties = T10, .wordIndex = T11, .scratch = T14 }, slowPath);
        jit.load64(BaseIndex(T10, T11, CCallHelpers::TimesEight), T10);
        validateT10();
        Ordering::fenceLoads(jit); // See fieldIsMovedUnderLock.
    }

    FieldAddressRegisters locateField(const CachedSlot& slot, JumpList& hasNoStorage)
    {
        const FieldAddressRegisters field { .object = receiver, .slotData = payload, .extensionWordOffset = T11, .address = T11, .representation = T14 };
        Jump isInCell = slot.branchUnlessFlag(jit, Slot::isOutOfLine);
        if (slot.kind() == Slot::Kind::FieldOrInherited || slot.kind() == Slot::Kind::FieldOrInheritedAccessor)
            loadExtensionWordOffset(jit, receiver, field.extensionWordOffset);
        else
            slot.loadHiddenWordOffset(jit, field.extensionWordOffset);
        computeFieldAddress(jit, field, true, hasNoStorage);
        Jump isLocated = jit.jump();
        isInCell.link(&jit);
        computeFieldAddress(jit, field, false, hasNoStorage);
        isLocated.link(&jit);
        return field;
    }

    // For the name in T10 and the structure in the register of the header, which then has the offset and the attributes.
    void searchPropertyTable(JumpList& isAbsent, JumpList& isUnknown)
    {
        findInPropertyTable(jit, { receiver, name, T10, T14, header, T11, payload, IndexRegisterOfObjectLookup(jit) }, isAbsent, isUnknown);
    }

    // Some of the accesses that find no slot go to the operation, which files one. Leaves the name in T10.
    void countMiss()
    {
        jit.moveDoubleTo64(nameOfKey, T10);
        jit.load32(Address(receiver, JSCell::structureIDOffset()), T11);
        countMissOfPair(jit, T11, T10, header, slowPath);
    }

    // Under the lock. Leaves the holder of an own data property that is no field in T14, and its offset in the register of the header.
    void locateInPropertyTable(SlotAccess access, JumpList& isAbsent, JumpList& findsNothing)
    {
        const GPRReg object = T14;
        const GPRReg structureAndEntry = header;
        const bool stores = access != SlotAccess::Read;
        auto loadStructureOf = [&](GPRReg cell) {
            constexpr uint32_t bitsThatForbidStore = Structure::s_mayBePrototypeBits | Structure::s_hasImmutablePropertiesBits | Structure::s_hasListedImmutablePropertiesBits | Structure::s_isWatchingReplacementBits;
            loadStructure(jit, cell, structureAndEntry);
            if (stores)
                findsNothing.append(jit.branchTest32(CCallHelpers::NonZero, Address(structureAndEntry, Structure::bitFieldOffset()), TrustedImm32(bitsThatForbidStore)));
        };
        jit.moveDoubleTo64(nameOfKey, T10);
        jit.move(receiver, object);
        Jump isOrdinary = jit.branchIfNotType(receiver, CompiledObjectType);
        findsNothing.append(jit.branchTest32(CCallHelpers::Zero, Address(receiver, offsetOfOrderWord), TrustedImm32(orderWordHasExtraProperties)));
        if (stores)
            findsNothing.append(jit.branchTest32(CCallHelpers::NonZero, Address(receiver, offsetOfOrderWord), TrustedImm32(orderWordHasFieldOutsideSlot | orderWordIntegrityBits)));
        loadStructureOf(receiver);
        loadExtraPropertiesByStructure(jit, receiver, structureAndEntry, T11, object, findsNothing);
        isOrdinary.link(&jit);
        findsNothing.append(jit.branchIfNotType(object, FinalObjectType));
        findsNothing.append(jit.branchTest8(CCallHelpers::NonZero, Address(object, JSCell::typeInfoFlagsOffset()), TrustedImm32(OverridesGetOwnPropertySlot)));
        loadStructureOf(object);
        searchPropertyTable(isAbsent, findsNothing);
        findsNothing.append(jit.branchTest32(CCallHelpers::NonZero, structureAndEntry, TrustedImm32(stores ? UINT8_MAX : static_cast<int32_t>(PropertyAttribute::AccessorOrCustomAccessorOrValue))));
        jit.urshift32(TrustedImm32(8), structureAndEntry);
    }

    // For the offset in the register of the header, which is lost.
    BaseIndex locatePropertyThroughT10(GPRReg holder)
    {
        constexpr int32_t bias = (firstOutOfLineOffset + offsetInButterfly(firstOutOfLineOffset)) * static_cast<int32_t>(sizeof(EncodedJSValue));
        jit.addPtr(TrustedImm32(static_cast<int32_t>(JSObject::offsetOfInlineStorage()) - bias), holder, T10);
        Jump isInCell = jit.branch32(CCallHelpers::Below, header, TrustedImm32(firstOutOfLineOffset));
        jit.loadPtr(Address(holder, JSObject::butterflyOffset()), T10);
        jit.neg64(header);
        isInCell.link(&jit);
        return BaseIndex(T10, header, CCallHelpers::TimesEight, bias);
    }

    // Leaves in T10 the value, or isNotInTable, or the empty value if it cannot tell.
    static constexpr int32_t isNotInTable = JSValue::ValueDeleted;
    void searchDictionary()
    {
        JumpList isAbsent;
        JumpList findsNothing;
        locateInPropertyTable(SlotAccess::Read, isAbsent, findsNothing);
        jit.load64(locatePropertyThroughT10(T14), T10);
        JumpList isLoaded { jit.jump() };
        isAbsent.link(&jit);
        jit.move(TrustedImm32(isNotInTable), T10);
        isLoaded.append(jit.jump());
        findsNothing.link(&jit);
        jit.move(TrustedImm32(0), T10);
        isLoaded.link(&jit);
    }

    // The slow path of a reader that finds the lock taken makes it a shared one.
    void loadValueInDictionaryIntoT10(JumpList& isAbsent)
    {
        auto loadSlotOfThread = [&] {
            jit.loadPtr(Address(instanceGPR, AOT_INSTANCE_OFFSET(vm)), T11);
            jit.loadPtr(Address(T11, VM::offsetOfSlotOfMachineCode()), T11);
        };
        // Its callers count on it to take no lock.
        if (jit.key() == findSharedById())
            return slowPath.append(jit.jump());
        JumpList isInUse = Ownership::tryEnterOrLock(jit, receiver, T14, T11, Ownership::Use::Read);
        searchDictionary();
        Ownership::leaveOrUnlock(jit, receiver, T11);
        Jump isUnlocked = jit.jump();

        isInUse.link(&jit);
        loadSlotOfThread();
        Jump isNotShared = CellLockAssembler::tryLockShared(jit, receiver, T11, T14);
        searchDictionary();
        Jump hasSearched = jit.jump();
        isNotShared.link(&jit);
        jit.move(TrustedImm32(0), T10);
        hasSearched.link(&jit);
        loadSlotOfThread();
        CellLockAssembler::unlockShared(jit, T11);
        isUnlocked.link(&jit);
        slowPath.append(jit.branchTest64(CCallHelpers::Zero, T10));
        isAbsent.append(jit.branch64(CCallHelpers::Equal, T10, TrustedImm32(isNotInTable)));
    }

    void lookInObjects(ObjectLookupQuestion, FPRReg object, FPRReg structureOfHolder, JumpList& isAbsent);

    void returnWord(auto word)
    {
        jit.move(word, jit.result());
        jit.returnToCaller();
    }

    void jumpToStubForElements(StubKey stub, unsigned numberOfOperands)
    {
        const StubSignature signature = signatureOf(stub);
        for (unsigned index = numberOfOperands; index--;) {
            GPRReg target = signature.operands[index].gpr();
            for (unsigned unmoved = 0; unmoved < index; ++unmoved)
                RELEASE_ASSERT(target != jit.operand(unmoved));
            jit.recordClobbers(RegisterSet { target });
            jit.move(jit.operand(index), target);
        }
        jit.jumpToStub(stub);
    }

    StubAssembler& jit;
    const NamedBy namedBy;
    const GPRReg receiver;
    const GPRReg name;
    const GPRReg header;
    const GPRReg payload;
    const GPRReg T10;
    const GPRReg T11;
    const GPRReg T14;
    JumpList slowPath;
    JumpList keyHasNoName;
};

// lookUpInSharedObject(), for a name that is no field. Falls through if it finds a property, and a read then has the value in T10.
void Access::lookInObjects(ObjectLookupQuestion question, FPRReg object, FPRReg structureOfHolder, JumpList& isAbsent)
{
    const GPRReg uid = T10;
    const GPRReg holder = T14;
    const GPRReg structure = header;
    const Address flags(holder, JSCell::typeInfoFlagsOffset());
    const Address bitsOfStructure(structure, Structure::bitFieldOffset());
    slowPath.append(jit.branchIfNotObject(receiver));
    if (namedBy == NamedBy::Number) {
        loadNameIntoT10();
        jit.move64ToDouble(uid, nameOfKey);
    }
    countMiss();

    JumpList climbs;
    slowPath.append(jit.branchTest32(CCallHelpers::Zero, Address(uid, StringImpl::lengthMemoryOffset())));
    jit.move(receiver, holder);
    Label asksObject = jit.label();
    jit.move64ToDouble(holder, object);
    Jump isOrdinary = jit.branchTest8(CCallHelpers::Zero, flags, TrustedImm32(OverridesGetOwnPropertySlot | OverridesGetPrototype | HasStaticPropertyTable));
    slowPath.append(jit.branchTest8(CCallHelpers::NonZero, flags, TrustedImm32(OverridesGetPrototype)));
    slowPath.append(jit.branchTest32(CCallHelpers::NonZero, Address(uid, StringImpl::hashAndFlagsOffset()), TrustedImm32(StringImpl::flagIsSymbol())));
    slowPath.append(branchIfNotCompiledObjectOfThisImage(jit, holder));
    JumpList isNoField;
    locateFieldOfObject(jit, { .receiver = receiver, .name = T11, .uid = uid, .object = holder, .structure = header, .size = IndexRegisterOfObjectLookup(jit), .vector = payload, .index = header }, ObjectLookupName::IsGivenByUID, isNoField, slowPath);
    slowPath.append(jit.jump());
    isNoField.link(&jit);
    // Object.assign() stores fields ahead of the names that come between them.
    slowPath.append(CellLockAssembler::branchIfLocked(jit, holder, T11));
    climbs.append(jit.branchTest32(CCallHelpers::Zero, Address(holder, offsetOfOrderWord), TrustedImm32(orderWordHasExtraProperties)));
    Ordering::makeDependent32(jit, holder, Address(holder, offsetOfOrderWord));
    loadStructure(jit, holder, structure);
    loadExtraPropertiesByStructure(jit, holder, structure, T11, payload, slowPath);
    slowPath.append(CellLockAssembler::branchIfLocked(jit, holder, T11));
    loadStructure(jit, holder, T11);
    slowPath.append(jit.branchPtr(CCallHelpers::NotEqual, T11, structure));
    jit.move(payload, holder);
    slowPath.append(jit.branchIfNotType(holder, FinalObjectType));

    isOrdinary.link(&jit);
    Ordering::makeDependent32(jit, holder, CellLockAssembler::addressOfLock(holder));
    jit.load32(Address(holder, JSCell::structureIDOffset()), structure);
    Ordering::makeDependent32(jit, holder, structure);
    // That of extra properties can be, since the lock that is held is not theirs.
    slowPath.append(jit.branchTest32(CCallHelpers::NonZero, structure, TrustedImm32(StructureID::nukedStructureIDBit)));
    jit.move64ToDouble(structure, structureOfHolder);
    Jump hasNoElements = jit.branchTest8(CCallHelpers::Zero, Address(holder, JSCell::indexingTypeAndMiscOffset()), TrustedImm32(IndexingShapeMask));
    jit.loadPtr(Address(uid, StringImpl::dataOffset()), T11);
    jit.load8(Address(T11), T11);
    jit.sub32(TrustedImm32('0'), T11);
    slowPath.append(jit.branch32(CCallHelpers::BelowOrEqual, T11, TrustedImm32(9)));
    hasNoElements.link(&jit);
    decodeStructureID(jit, structure);
    Jump isDictionary = jit.branchTest32(CCallHelpers::NonZero, bitsOfStructure, TrustedImm32(Structure::s_dictionaryKindBits));
    // It may have been one just now.
    Ordering::makeDependent32(jit, structure, bitsOfStructure);
    Ordering::makeDependent(jit, holder, structure);

    auto validate = [&] {
        jit.moveDoubleTo64(object, payload);
        slowPath.append(CellLockAssembler::branchIfLocked(jit, payload, T11));
        jit.moveDoubleTo64(structureOfHolder, T11);
        slowPath.append(jit.branch32(CCallHelpers::NotEqual, T11, Address(holder, JSCell::structureIDOffset())));
    };
    JumpList isNotListed;
    searchPropertyTable(isNotListed, slowPath);
    if (question == ObjectLookupQuestion::Read) {
        slowPath.append(jit.branchTest32(CCallHelpers::NonZero, header, TrustedImm32(static_cast<int32_t>(PropertyAttribute::AccessorOrCustomAccessorOrValue))));
        jit.urshift32(TrustedImm32(8), header);
        jit.load64(locatePropertyThroughT10(holder), T10);
        slowPath.append(jit.branchTest64(CCallHelpers::Zero, T10));
    }
    validate();
    JumpList isFound { jit.jump() };

    isDictionary.link(&jit);
    jit.moveDoubleTo64(object, payload);
    slowPath.append(jit.branchPtr(CCallHelpers::NotEqual, payload, receiver));
    JumpList isNotInDictionary;
    loadValueInDictionaryIntoT10(isNotInDictionary);
    isFound.append(jit.jump());
    isNotInDictionary.link(&jit);
    jit.moveDoubleTo64(nameOfKey, uid);
    jit.move(receiver, holder);
    climbs.append(jit.jump());

    isNotListed.link(&jit);
    validate();
    jit.move(payload, holder);
    climbs.link(&jit);
    if (question != ObjectLookupQuestion::HasOwn) {
        Ordering::fenceLoads(jit);
        loadStructure(jit, holder, structure);
        jit.load64(Address(structure, Structure::prototypeOffset()), holder);
        slowPath.append(jit.branchTest64(CCallHelpers::Zero, holder));
        jit.branchIfCell(holder).linkTo(asksObject, &jit);
    }
    isAbsent.append(jit.jump());
    isFound.link(&jit);
}

void Access::read(RunsCode runsCode)
{
    RELEASE_ASSERT(jit.result() == receiver);
    const FPRReg number = jit.allocateScratch(FPRInfo::fpRegT0);
    const FPRReg numberScratch = jit.allocateScratch(FPRInfo::fpRegT1);
    auto returnFieldUnlessAbsent = [&](const CachedSlot& slot) {
        FieldReadExits exits;
        readFieldAndReturn(jit, { .field = locateField(slot, exits.isAbsent), .value = T10, .result = receiver, .number = number, .numberScratch = numberScratch }, exits);
        slowPath.append(exits.cannot);
        exits.isAbsent.link(&jit);
        validateEmptySlot();
    };

    if (hasOtherThis()) {
        slowPath.append(jit.branchIfNotCell(receiver));
        slowPath.append(jit.branchIfNotObject(receiver));
    }
    JumpList keyIsNoCell;
    if (namedBy == NamedBy::Key)
        keyIsNoCell.append(jit.branchIfNotCell(name));
    Label keyIsCell = jit.label();
    Jump receiverIsNoCell = jit.branchIfNotCell(receiver);
    Label asksCell = jit.label();
    askPlace([&] { returnWord(T10); }, [&] { returnWord(TrustedImm64(JSValue::ValueUndefined)); });
    if (namedBy == NamedBy::Number && jit.options().hasOneInstance) {
        JumpList isNoFilledField;
        returnFieldByTable(jit, { .receiver = receiver, .name = name, .index = T14, .table = header, .nameHasColumn = false, .receiverIsCell = true, .loadsSlotOnce = true }, isNoFilledField);
        isNoFilledField.link(&jit);
    }
    JumpList hasNoSlot;
    findSlot(SlotAccess::Read, Address(receiver, JSCell::structureIDOffset()), hasNoSlot);

    armFor({ Slot::Kind::Value }, [&](const CachedSlot& slot) {
        Jump isOwn = jit.branchTest64(CCallHelpers::Zero, payload);
        loadValueBySlot(jit, slot, receiver, T10, T11, receiver);
        jit.returnToCaller();
        isOwn.link(&jit);
        filePlace(slot);
        loadPropertyIntoT10(slot);
        returnWord(T10);
    });
    armFor({ Slot::Kind::Field }, [&](const CachedSlot& slot) {
        filePlace(slot);
        returnFieldUnlessAbsent(slot);
        Jump isUndefined = slot.branchIfFlag(jit, Slot::emptySlotMayBeUndefined);
        slowPath.append(slot.branchUnlessFlag(jit, Slot::absentIsUndefined));
        isUndefined.link(&jit);
        returnWord(TrustedImm64(JSValue::ValueUndefined));
    });
    armFor({ Slot::Kind::Absent }, [&](const CachedSlot& slot) {
        filePlace(slot);
        returnWord(TrustedImm64(JSValue::ValueUndefined));
    });
    if (runsCode == RunsCode::Yes && !hasOtherThis())
        armForProxy(TrapOfProxy::Get);
    armFor({ Slot::Kind::ExtraProperty }, [&](const CachedSlot& slot) {
        filePlace(slot);
        loadExtraPropertyIntoT10(slot);
        returnWord(T10);
    });
    armFor({ Slot::Kind::InheritedField }, [&](const CachedSlot& slot) {
        slot.loadHolder(jit, receiver);
        jit.jump().linkTo(asksCell, &jit);
    });
    armFor({ Slot::Kind::Constant }, [&](const CachedSlot&) {
        returnWord(payload);
    });
    JumpList inheritsGetter;
    armFor({ Slot::Kind::FieldOrInherited }, [&](const CachedSlot& slot) {
        returnFieldUnlessAbsent(slot);
        (runsCode == RunsCode::Yes ? inheritsGetter : slowPath).append(slot.branchIfFlag(jit, Slot::inheritsGetter));
        slowPath.append(slot.branchIfFlag(jit, Slot::emptySlotMayBeUndefined));
        loadInheritedValueBySlot(jit, slot, T10, T11, receiver);
        jit.returnToCaller();
    });

    armFor({ Slot::Kind::FieldOrInheritedField }, [&](const CachedSlot& slot) {
        returnFieldUnlessAbsent(slot);
        slot.loadHolder(jit, receiver);
        jit.jump().linkTo(asksCell, &jit);
    });
    auto returnInt32InT10 = [&] {
        boxInt32(jit, T10, receiver);
        jit.returnToCaller();
    };
    armFor({ Slot::Kind::ArrayLength }, [&](const CachedSlot& slot) {
        slowPath.append(slot.branchIfFlag(jit, Slot::isLastIndexOfRegExp));
        emitLoadLengthIfSharedArray(jit, receiver, T11, T10, slowPath);
        returnInt32InT10();
    });
    armFor({ Slot::Kind::StringLength }, [&](const CachedSlot&) {
        jit.loadPtr(Address(receiver, JSString::offsetOfValue()), T11);
        loadStringLength(jit, receiver, T11, T10);
        returnInt32InT10();
    });
    armFor({ Slot::Kind::ClosureLength }, [&](const CachedSlot&) {
        loadNumberOfFunctionIntoT11();
        loadAddressOfClosureFacts(jit, T11, T10);
        jit.load8(Address(T10, OBJECT_OFFSETOF(ClosureFacts, length)), T10);
        slowPath.append(jit.branch32(CCallHelpers::Equal, T10, TrustedImm32(countsAreListed)));
        returnInt32InT10();
    });
    if (!jit.options().useWideReferences) {
        armFor({ Slot::Kind::ClosureName }, [&](const CachedSlot&) {
            loadNumberOfFunctionIntoT11();
            returnCachedNameOfFunction(jit, T11, T10, T14, slowPath);
        });
    }
    armFor({ Slot::Kind::Variable }, [&](const CachedSlot& slot) {
        // GetValueAtSiteOrAbsent reads no variable, so the compiler moves it past their loads and stores.
        if (runsCode == RunsCode::No)
            return slowPath.append(jit.jump());
        const FieldAddressRegisters variable { .object = header, .slotData = payload, .extensionWordOffset = T11, .address = T11, .representation = T14 };
        FieldReadExits exits;
        slowPath.append(slot.branchIfFlag(jit, Slot::isInModuleInstance));
        slot.loadVariableBase(jit, receiver, header, T11);
        computeFieldAddress(jit, variable, false, exits.isAbsent);
        readFieldAndReturn(jit, { .field = variable, .value = T10, .result = receiver, .number = number, .numberScratch = numberScratch }, exits);
        slowPath.append(exits.isAbsent);
        slowPath.append(exits.cannot);
    });
    // These words change only with the other threads stopped.
    if (!hasOtherThis()) {
        armFor({ Slot::Kind::TypedArrayLength }, [&](const CachedSlot& slot) {
            slowPath.append(jit.branchTest8(CCallHelpers::NonZero, Address(receiver, JSArrayBufferView::offsetOfMode()), TrustedImm32(resizabilityAndAutoLengthMask)));
            Jump readsByteOffset = slot.branchIfFlag(jit, Slot::readsByteOffset);
            jit.load64(Address(receiver, JSArrayBufferView::offsetOfLength()), T10);
            Label hasWord = jit.label();
            slowPath.append(jit.branch64(CCallHelpers::Above, T10, TrustedImm32(std::numeric_limits<int32_t>::max())));
            boxInt32(jit, T10, receiver);
            jit.returnToCaller();
            readsByteOffset.link(&jit);
            jit.load64(Address(receiver, JSArrayBufferView::offsetOfByteOffset()), T10);
            jit.jump().linkTo(hasWord, &jit);
        });
    }
    if (runsCode == RunsCode::Yes && !hasOtherThis()) {
        armFor({ Slot::fieldOfGetter }, [&](const CachedSlot& slot) {
            returnFieldUnlessAbsent(slot);
            slowPath.append(jit.jump());
        });
        armFor({ Slot::Kind::CustomGetter }, [&](const CachedSlot& slot) {
            slot.loadFirstPayloadWord(jit, payload);
            loadNameIntoT10();
            callCustomGetterAndReturn(jit, receiver, payload, T10, namedBy == NamedBy::Key ? std::optional(name) : std::nullopt);
        });
    }
    if (runsCode == RunsCode::Yes) {
        JumpList callsGetter;
        armFor({ Slot::Kind::Getter }, [&](const CachedSlot& slot) {
            loadPropertyIntoT10(slot);
            callsGetter.append(jit.jump());
        });
        armFor({ Slot::Kind::FieldOrInheritedAccessor }, [&](const CachedSlot& slot) {
            slowPath.append(branchUnlessOrderLeavesFieldOut());
            inheritsGetter.link(&jit);
            loadInheritedValueBySlot(jit, slot, T10, T11, T10);
            callsGetter.append(jit.jump());
        });
        armFor({ Slot::Kind::ExtraGetter }, [&](const CachedSlot& slot) {
            loadExtraPropertyIntoT10(slot);
            callsGetter.append(jit.jump());
        });
        armFor({ Slot::Kind::FieldGetter }, [&](const CachedSlot& slot) {
            const FieldAddressRegisters field = locateField(slot, slowPath);
            loadGetterSetterInField(jit, field.address, field.representation, T10, slowPath);
            callsGetter.link(&jit);
            CellLockAssembler::acquireFence(jit);
            branchUnlessAccessorPair(jit, T10, slowPath);
            if (hasOtherThis())
                return callGetterAndReturn(jit, jit.operand(2), T10, slowPath);
            checkStubOperands(callGetterOfAnswer(CallerFrame::HasFrame), { receiver, T10 });
            jit.jumpToStub(callGetterOfAnswer(CallerFrame::HasFrame));
        });
    }
    hasNoSlot.append(jit.jump());

    receiverIsNoCell.link(&jit);
    auto readAbovePrimitive = [&](ptrdiff_t offsetOfStructureID) {
        findSlot(SlotAccess::Read, Address(instanceGPR, offsetOfStructureID), slowPath);
        armFor({ Slot::Kind::Value }, [&](const CachedSlot& slot) {
            loadValueBySlot(jit, slot, receiver, T10, T11, receiver);
            jit.returnToCaller();
        });
        armFor({ Slot::Kind::Absent }, [&](const CachedSlot&) {
            returnWord(TrustedImm64(JSValue::ValueUndefined));
        });
        slowPath.append(jit.jump());
    };
    Jump isNoNumber = jit.branchIfNotNumber(receiver);
    readAbovePrimitive(AOT_INSTANCE_OFFSET(propertyCaches.numberStructureID));
    isNoNumber.link(&jit);
    slowPath.append(jit.branchIfNotBoolean(receiver, T10));
    readAbovePrimitive(AOT_INSTANCE_OFFSET(propertyCaches.booleanStructureID));

    linkNamesWithoutSlot(hasNoSlot, keyIsNoCell);
    JumpList isAbsent;
    lookInObjects(ObjectLookupQuestion::Read, number, numberScratch, isAbsent);
    returnWord(T10);
    isAbsent.link(&jit);
    returnWord(TrustedImm64(JSValue::ValueUndefined));

    if (hasOtherThis()) {
        keyIsNoCell.link(&jit);
        slowPath.append(jit.branchIfNotInt32(name));
        jit.zeroExtend32ToWord(name, T11);
        emitLoadSharedElement(jit, SharedVector::Boxed, receiver, T11, header, T10, slowPath, slowPath);
        slowPath.append(jit.branchTest64(CCallHelpers::Zero, T10));
        returnWord(T10);
        slowPath.link(&jit);
        jit.callOperationAndReturn(Entry::operationAOTSuperGet, { .saves = OperationCall::Saves::CallerSavedRegisters, .secondArgumentIn = receiver, .thirdArgumentIn = name, .fourthArgumentIn = jit.operand(2) });
        return;
    }

    slowPath.link(&jit);
    if (runsCode == RunsCode::Yes) {
        Entry entry = namedBy == NamedBy::Number ? Entry::operationAOTGetSharedById : Entry::operationAOTGetSharedByVal;
        jit.callOperationAndReturn(entry, { .saves = OperationCall::Saves::CallerSavedRegisters, .secondArgumentIn = receiver, .thirdArgumentIn = name });
    } else
        returnWord(TrustedImm64(JSValue::encode(JSValue())));

    if (namedBy == NamedBy::Key) {
        keyIsNoCell.link(&jit);
        JumpList namesElement { jit.branch64(CCallHelpers::AboveOrEqual, name, TrustedImm32(RealmWords::numberOfImmediates)) };
        namesElement.append(jit.branchIfNotCell(receiver));
        jit.loadPtr(BaseIndex(instanceGPR, name, CCallHelpers::TimesEight, AOT_INSTANCE_OFFSET(realm.stringsOfImmediates)), T10);
        namesElement.append(jit.branchTestPtr(CCallHelpers::Zero, T10));
        jit.move(T10, name);
        jit.jump().linkTo(keyIsCell, &jit);
        namesElement.link(&jit);
        jumpToStubForElements(runsCode == RunsCode::Yes ? getSharedElement() : findSharedElement(), 2);
    }
}

// The commonest stores, with no lock and no barrier. Falls through with the slot as it was.
Access::StoresInSection Access::storeAsOwner(PutMode mode, GPRReg value)
{
    StoresInSection others;
    const Address orderWord(receiver, offsetOfOrderWord);
    auto leave = [&] {
        Ownership::emitEndSection(jit);
        jit.returnToCaller();
    };
    Ownership::emitBeginSection(jit, receiver);
    JumpList otherwise = Ownership::branchUnlessOwned(jit, Ownership::Owned::Cell, receiver, T11);
    otherwise.append(branchIfStructureChanged());
    auto storeOwnWord = [&](const CachedSlot& slot) {
        slot.loadOwnWordIndex(jit, T11);
        jit.move(receiver, T14);
        Jump isInCell = slot.branchUnlessFlag(jit, Slot::isOutOfLine);
        jit.loadPtr(Address(receiver, JSObject::butterflyOffset()), T14);
        isInCell.link(&jit);
        jit.store64(value, BaseIndex(T14, T11, CCallHelpers::TimesEight));
    };
    const BaseIndex word(receiver, T11, CCallHelpers::TimesOne);
    auto overwriteField = [&] {
        otherwise.append(jit.branchTest32(CCallHelpers::NonZero, orderWord, TrustedImm32(integrityBitsBlockingStore(operationFor(mode)))));
        jit.store64(value, word);
        leave();
    };
    armFor({ Slot::Kind::FieldCreation }, [&](const CachedSlot& slot) {
        JumpList& isOther = jit.options().hasOneInstance ? others.fieldCreation : otherwise;
        isOther.append(slot.branchUnlessFlag(jit, Slot::remembersOrder));
        isOther.append(slot.branchIfFlag(jit, Slot::isOutOfLine));
        jit.and32(TrustedImm32(SlotData::maxOffset), payload, T11);
        Jump isFilled = jit.branchTest64(CCallHelpers::NonZero, word);
        slot.loadSecondPayloadWord(jit, T14);
        isOther.append(jit.branch32(CCallHelpers::NotEqual, orderWord, T14));
        jit.store64(value, word);
        slot.loadHiddenWordOffset(jit, T11);
        jit.add32(TrustedImm32(1 << orderWordCountShift), T14);
        jit.and32(TrustedImm32(static_cast<int32_t>(~orderWordOrderMask)), T14);
        jit.or32(T11, T14);
        Ordering::storeRelease32(jit, T14, orderWord);
        leave();
        isFilled.link(&jit);
        overwriteField();
    });
    others.extraPropertyAddition.append(jit.branch32(CCallHelpers::Equal, T10, TrustedImm32(static_cast<uint8_t>(Slot::Kind::ExtraPropertyAddition))));
    armFor({ Slot::Kind::Field }, [&](const CachedSlot& slot) {
        (jit.options().hasOneInstance ? others.field : otherwise).append(slot.branchUnlessFlag(jit, Slot::fieldTakesAnyValue));
        jit.and32(TrustedImm32(SlotData::maxOffset), payload, T11);
        otherwise.append(jit.branchTest64(CCallHelpers::Zero, word));
        overwriteField();
    });
    armFor({ Slot::Kind::Value }, [&](const CachedSlot& slot) {
        storeOwnWord(slot);
        leave();
    });
    armFor({ Slot::Kind::Transition }, [&](const CachedSlot& slot) {
        others.transition.append(slot.branchIfFlag(jit, Slot::growsStorage));
        storeOwnWord(slot);
        Ordering::storeRelease32(jit, payload, Address(receiver, JSCell::structureIDOffset()));
        leave();
    });
    armFor({ Slot::Kind::ExtraProperty }, [&](const CachedSlot& slot) {
        slot.loadHiddenWordOffset(jit, T11);
        loadExtraProperties(jit, receiver, T11, T14, otherwise);
        jit.rshift64(TrustedImm32(32), payload);
        jit.move(T14, T10);
        Jump isInCell = slot.branchUnlessFlag(jit, Slot::isOutOfLine);
        jit.loadPtr(Address(T10, JSObject::butterflyOffset()), T14);
        isInCell.link(&jit);
        jit.store64(value, BaseIndex(T14, payload, CCallHelpers::TimesEight));
        Ownership::emitEndSection(jit);
        returnAfterStoring(jit, T10, value);
    });
    otherwise.link(&jit);
    Ownership::emitEndSection(jit);
    return others;
}

void Access::store(PutMode mode)
{
    const GPRReg value = jit.operand(namedBy == NamedBy::Number ? 1 : 2);
    const bool hasSite = jit.key().family() == StubFamily::PutSharedAtSite;
    const GPRReg spare = hasSite ? jit.clobberOperand(2) : hasOtherThis() ? jit.clobberOperand(3) : jit.allocateScratch(namedBy == NamedBy::Number ? StubRegister::A2 : StubRegister::T9);
    const FPRReg number = jit.allocateScratch(FPRInfo::fpRegT0);
    const FPRReg saved = jit.allocateScratch(FPRInfo::fpRegT1);
    const Address orderWord(receiver, offsetOfOrderWord);
    JumpList failedWithLock;
    auto lock = [&] {
        slowPath.append(Ownership::tryEnterOrLock(jit, receiver, spare, T10));
        failedWithLock.append(branchIfStructureChanged());
    };
    auto unlock = [&] {
        Ownership::leaveOrUnlock(jit, receiver, T11);
    };
    auto storeAtWordInT11 = [&](const CachedSlot& slot, GPRReg owner) {
        jit.move(owner, T14);
        Jump isInCell = slot.branchUnlessFlag(jit, Slot::isOutOfLine);
        jit.loadPtr(Address(owner, JSObject::butterflyOffset()), T14);
        isInCell.link(&jit);
        jit.store64(value, BaseIndex(T14, T11, CCallHelpers::TimesEight));
    };

    const FPRReg otherThis = hasOtherThis() ? jit.allocateScratch(FPRInfo::fpRegT2) : InvalidFPRReg;
    if (hasOtherThis()) {
        RELEASE_ASSERT(jit.result() == receiver);
        jit.move64ToDouble(spare, otherThis);
        branchUnlessReceiverDefinesInTarget(jit, receiver, spare, { payload, T10, T11, T14 }, slowPath);
    }

    JumpList keyIsNoCell;
    if (namedBy == NamedBy::Key)
        keyIsNoCell.append(jit.branchIfNotCell(name));
    JumpList hasNoSlot;
    slowPath.append(jit.branchIfNotCell(receiver));
    auto askTableOfFields = [&] {
        if (namedBy == NamedBy::Number && jit.options().hasOneInstance)
            storeFieldByTableAsOwner(jit, { .receiver = receiver, .name = name, .index = T14, .table = header, .nameHasColumn = false, .receiverIsCell = true }, value, T10, operationFor(mode));
    };
    Jump siteHasOtherStructure;
    if (hasSite) {
        const GPRReg site = spare;
        jit.load64(Address(site), header);
        siteHasOtherStructure = branchIfStructureChanged();
        jit.load64(Address(site, Slot::offsetOfPayload()), payload);
        jit.load8(Address(site, Slot::offsetOfKind()), T10);
        slowPath.append(branchIfChainChangesArePosted(jit, T14));
    } else {
        askTableOfFields();
        findSlot(accessFor(mode), Address(receiver, JSCell::structureIDOffset()), hasNoSlot);
    }
    Label hasSlot = jit.label();
    StoresInSection inSection = storeAsOwner(mode, value);

    armFor({ Slot::Kind::Value }, [&](const CachedSlot& slot) {
        lock();
        slot.loadOwnWordIndex(jit, T11);
        storeAtWordInT11(slot, receiver);
        unlock();
        returnAfterStoring(jit, receiver, value);
    });
    auto storeInField = [&](const CachedSlot& slot, const FieldAddressRegisters& field) {
        JumpList isStored;
        FieldStoreExits exits;
        // Such a slot holds any value, and has an order word in the place of the type.
        Jump takesAnyValue = slot.branchIfFlag(jit, Slot::remembersOrder);
        slot.loadSecondPayloadWord(jit, payload);
        storeField(jit, { .field = field, .value = value, .type = payload, .scratch = T10, .secondScratch = header, .number = number }, FieldStoreEnd::JoinList, FieldTypeTest::IsEmitted, &isStored, exits);
        failedWithLock.append(exits.wasAbsentAndIsNotAccepted);
        failedWithLock.append(exits.cannot);
        takesAnyValue.link(&jit);
        jit.store64(value, Address(field.address));
        isStored.link(&jit);
    };
    JumpList isPresent;
    auto lockAndLocateField = [&](const CachedSlot& slot, JumpList& isAbsent) {
        // storeField() tests the value's type for a holder of this realm.
        if (!jit.options().hasOneInstance) {
            loadStructure(jit, receiver, T11);
            slowPath.append(branchIfNotOfThisRealm(jit, T11));
        }
        lock();
        (slot.kind() == Slot::Kind::Field ? inSection.field : inSection.fieldCreation).link(&jit);
        failedWithLock.append(jit.branchTest32(CCallHelpers::NonZero, orderWord, TrustedImm32(integrityBitsBlockingStore(operationFor(mode)))));
        Label locates = jit.label();
        JumpList hasNoStorage;
        const FieldAddressRegisters field = locateField(slot, hasNoStorage);
        if (slot.kind() == Slot::Kind::FieldCreation) {
            Jump hasStorage = jit.jump();
            hasNoStorage.link(&jit);
            // The field may not need storage for that.
            failedWithLock.append(jit.branchIfUndefined(value));
            addGranuleToLockedObject(jit, receiver, payload, T11, failedWithLock);
            jit.jump().linkTo(locates, &jit);
            hasStorage.link(&jit);
        } else
            failedWithLock.append(hasNoStorage);
        branchOnFieldPresence(jit, field, T10, isPresent, isAbsent, failedWithLock);
        return field;
    };
    armFor({ Slot::Kind::FieldCreation }, [&](const CachedSlot& slot) {
        JumpList isAbsent;
        lockAndLocateField(slot, isAbsent);
        isAbsent.link(&jit);
        failedWithLock.append(jit.branchTest32(CCallHelpers::NonZero, orderWord, TrustedImm32(orderWordIntegrityBits)));
        failedWithLock.append(jit.branchTest32(CCallHelpers::NonZero, payload, TrustedImm32(offsetBitsWithoutSlotKey)));
        jit.and32(TrustedImm32(SlotData::maxOffset), payload, T10);
        Jump isInCell = slot.branchUnlessFlag(jit, Slot::isOutOfLine);
        jit.or32(TrustedImm32(outOfLineSlotKey), T10);
        isInCell.link(&jit);
        jit.move64ToDouble(header, saved);
        loadOrderWordAfterCreation(jit, { .object = receiver, .slotKey = T10, .entry = T11, .words = spare, .scratch = T14 }, header, failedWithLock);
        jit.moveDoubleTo64(saved, header);
        storeInField(slot, locateField(slot, failedWithLock));
        Ordering::storeRelease32(jit, spare, orderWord);
        unlock();
        returnAfterStoring(jit, receiver, value);
    });
    armFor({ Slot::Kind::Field }, [&](const CachedSlot& slot) {
        const FieldAddressRegisters field = lockAndLocateField(slot, failedWithLock);
        isPresent.link(&jit);
        storeInField(slot, field);
        unlock();
        returnAfterStoring(jit, receiver, value);
    });
    armFor({ Slot::Kind::ExtraPropertyAddition }, [&](const CachedSlot& slot) {
        const ExtraPropertyRegisters registers { .object = receiver, .extraProperties = T10, .wordIndex = T11, .scratch = T14, .objectIsLocked = true };
        ExtraPropertyAdditionExits exits;
        lock();
        inSection.extraPropertyAddition.link(&jit);
        addExtraProperty(jit, slot, registers, value, exits);
        failedWithLock.append(exits.isNotExtensible);
        failedWithLock.append(exits.cannot);

        JumpList cannotGrow;
        exits.growsStorage.link(&jit);
        jit.recordClobbers(RegisterSet { name });
        jit.move64ToDouble(name, saved);
        addExtraPropertyInNewStorage(jit, slot, { .access = registers, .oldCapacity = spare, .storage = name, .scratch = header }, value, cannotGrow);
        cannotGrow.link(&jit);
        jit.moveDoubleTo64(saved, name);
        failedWithLock.append(jit.jump());
    });
    armFor({ Slot::Kind::Transition }, [&](const CachedSlot& slot) {
        lock();
        inSection.transition.link(&jit);
        Jump growsStorage = slot.branchIfFlag(jit, Slot::growsStorage);
        slot.loadOwnWordIndex(jit, T11);
        storeAtWordInT11(slot, receiver);
        Ordering::storeRelease32(jit, payload, Address(receiver, JSCell::structureIDOffset()));
        Label isAdded = jit.label();
        unlock();
        checkStubOperands(writeBarrier(), { receiver });
        jit.jumpToStub(writeBarrier());

        const GPRReg oldCapacity = T11;
        const GPRReg newCapacity = T14;
        growsStorage.link(&jit);
        Jump hasElements = slot.branchIfFlag(jit, Slot::storageHasIndexingHeader);
        JumpList isFunction { jit.branchIfType(receiver, JSFunctionType) };
        isFunction.append(jit.branchIfType(receiver, CompiledClosureType));
        failedWithLock.append(jit.branchIfNotType(receiver, FinalObjectType));
        isFunction.link(&jit);
        slot.loadSecondPayloadWord(jit, newCapacity);
        jit.urshift32(newCapacity, TrustedImm32(1), oldCapacity);
        Jump hasStorage = jit.branch32(CCallHelpers::NotEqual, newCapacity, TrustedImm32(initialOutOfLineCapacity));
        jit.move(TrustedImm32(0), oldCapacity);
        hasStorage.link(&jit);
        growOutOfLineStorage(jit, { .object = receiver, .newStructureID = payload, .oldCapacity = oldCapacity, .newCapacity = newCapacity, .storage = T10, .scratch = spare, .addedValue = value, .objectIsLocked = true }, failedWithLock);
        jit.jump().linkTo(isAdded, &jit);

        hasElements.link(&jit);
        failedWithLock.append(slot.branchIfFlag(jit, Slot::clearsPristineFlag));
        failedWithLock.append(slot.branchUnlessFlag(jit, Slot::copiesElements));
        failedWithLock.append(jit.branchIfNotType(receiver, ArrayType));
        // elementsMayMove().
        failedWithLock.append(jit.branchTest8(CCallHelpers::NonZero, Address(receiver, JSCell::typeInfoFlagsOffset()), TrustedImm32(TypeInfoPerCellBit)));
        jit.loadPtr(Address(receiver, JSObject::butterflyOffset()), T11);
        failedWithLock.append(jit.branchTestPtr(CCallHelpers::Zero, T11));
        slot.loadSecondPayloadWord(jit, newCapacity);
        growStorageWithElements(jit, { .object = receiver, .newStructureID = payload, .butterfly = T11, .newCapacity = newCapacity, .storage = T10, .allocator = spare, .scratch = header, .addedValue = value, .objectIsLocked = true }, failedWithLock);
        jit.jump().linkTo(isAdded, &jit);
    });
    armFor({ Slot::Kind::ArrayLength }, [&](const CachedSlot& slot) {
        constexpr int32_t mostElementsCleared = 64;
        const GPRReg butterfly = T11;
        const GPRReg length = T10;
        const GPRReg hole = T14;
        slowPath.append(slot.branchIfFlag(jit, Slot::isLastIndexOfRegExp));
        slowPath.append(jit.branchIfNotInt32(value));
        lock();
        jit.loadPtr(Address(receiver, JSObject::butterflyOffset()), butterfly);
        jit.load32(Address(butterfly, Butterfly::offsetOfPublicLength()), length);
        failedWithLock.append(jit.branch32(CCallHelpers::Above, value, length));
        jit.sub32(length, value, hole);
        failedWithLock.append(jit.branch32(CCallHelpers::Above, hole, TrustedImm32(mostElementsCleared)));
        jit.load8(Address(receiver, JSCell::indexingTypeAndMiscOffset()), spare);
        jit.and32(TrustedImm32(IndexingShapeMask), spare);
        jit.move(TrustedImm32(0), hole);
        Jump holdsNoDoubles = jit.branch32(CCallHelpers::NotEqual, spare, TrustedImm32(DoubleShape));
        jit.move(TrustedImm64(std::bit_cast<int64_t>(PNaN)), hole);
        holdsNoDoubles.link(&jit);
        Label clears = jit.label();
        Jump isCleared = jit.branch32(CCallHelpers::Equal, length, value);
        jit.sub32(TrustedImm32(1), length);
        jit.store64(hole, BaseIndex(butterfly, length, CCallHelpers::TimesEight));
        jit.jump().linkTo(clears, &jit);
        isCleared.link(&jit);
        jit.store32(length, Address(butterfly, Butterfly::offsetOfPublicLength()));
        Ordering::fenceStores(jit);
        unlock();
        jit.returnToCaller();
    });
    armFor({ Slot::Kind::ExtraProperty }, [&](const CachedSlot& slot) {
        lock();
        slot.loadHiddenWordOffset(jit, T14);
        loadExtraProperties(jit, receiver, T14, T10, failedWithLock);
        slot.loadSecondPayloadWord(jit, T11);
        jit.signExtend32ToPtr(T11, T11);
        storeAtWordInT11(slot, T10);
        unlock();
        returnAfterStoring(jit, T10, value);
    });
    // That takes one atomic step, which fails if the closure is locked or has got a property.
    if (!hasOtherThis()) {
        armFor({ Slot::closureAddition }, [&](const CachedSlot&) {
            loadNameIntoT10();
            addFirstPropertyOfClosureAndReturn(jit, { .closure = receiver, .name = InvalidGPRReg, .value = value, .addition = T14, .storage = spare, .allocator = T11, .scratch = T10, .pair = number }, SlotOrigin::ByVal, slowPath);
        });
    }
    if (mode != PutMode::Define && !hasOtherThis()) {
        armForProxy(TrapOfProxy::Set, value, mode == PutMode::Strict);
        Jump callsSetter;
        armFor({ Slot::Kind::FieldOrInheritedAccessor }, [&](const CachedSlot& slot) {
            JumpList isAbsent;
            Jump keepsOrderWord = slot.branchIfFlag(jit, Slot::emptySlotMayBeUndefined);
            branchOnFieldPresence(jit, locateField(slot, isAbsent), T10, slowPath, isAbsent, slowPath);
            keepsOrderWord.link(&jit);
            slowPath.append(branchUnlessOrderLeavesFieldOut());
            isAbsent.link(&jit);
            validateEmptySlot();
            loadInheritedValueBySlot(jit, slot, T10, T11, T10);
            callsSetter = jit.jump();
        });
        armFor({ Slot::Kind::Setter }, [&](const CachedSlot& slot) {
            loadPropertyIntoT10(slot);
            callsSetter.link(&jit);
            CellLockAssembler::acquireFence(jit);
            branchUnlessAccessorPair(jit, T10, slowPath);
            callSetterAndReturn(jit, receiver, value, T10, slowPath);
        });
        // It takes its own locks, and may publish the value without one.
        armFor({ Slot::Kind::CustomSetter }, [&](const CachedSlot& slot) {
            Ordering::fenceStores(jit);
            slot.loadFirstPayloadWord(jit, payload);
            loadNameIntoT10();
            jit.move(T10, T14);
            callCustomSetterAndReturn(jit, receiver, value, payload, T14, namedBy == NamedBy::Key ? std::optional(name) : std::nullopt);
        });
    }
    hasNoSlot.append(jit.jump());

    if (hasSite) {
        const GPRReg site = spare;
        siteHasOtherStructure.link(&jit);
        askTableOfFields();
        JumpList isDue;
        Jump isEmpty = jit.branchTest64(CCallHelpers::Zero, Address(site));
        countSiteCacheMiss(jit, site, T10, isDue);
        Label asksTable = jit.label();
        findSlot(accessFor(mode), Address(receiver, JSCell::structureIDOffset()), hasNoSlot);
        jit.jump().linkTo(hasSlot, &jit);
        isEmpty.link(&jit);
        countMissOfEmptySite(jit, site, T10, isDue);
        jit.jump().linkTo(asksTable, &jit);
        isDue.link(&jit);
        refillSiteCache(jit, receiver, name, site, accessFor(mode));
        jit.jump().linkTo(asksTable, &jit);
    }

    if (namedBy == NamedBy::Key) {
        linkNamesWithoutSlot(hasNoSlot, keyIsNoCell);
        slowPath.append(jit.branchIfNotObject(receiver));
        slowPath.append(jit.branchIfNotString(name));
        countMiss();
        slowPath.append(Ownership::tryEnterOrLock(jit, receiver, spare, T10));
        locateInPropertyTable(accessFor(mode), failedWithLock, failedWithLock);
        jit.store64(value, locatePropertyThroughT10(T14));
        unlock();
        returnAfterStoring(jit, T14, value);
    } else
        slowPath.append(hasNoSlot);

    if (hasOtherThis())
        slowPath.append(keyIsNoCell);
    else if (namedBy == NamedBy::Key && mode != PutMode::Define) {
        keyIsNoCell.link(&jit);
        jumpToStubForElements(putSharedElement(mode == PutMode::Strict), 3);
    } else if (namedBy == NamedBy::Key) {
        // In the writable vector of a pristine array, to define an element is to store it.
        keyIsNoCell.link(&jit);
        slowPath.append(jit.branchIfNotInt32(name));
        slowPath.append(jit.branchTest32(CCallHelpers::Signed, name));
        slowPath.append(jit.branchIfNotType(receiver, ArrayType));
        slowPath.append(jit.branchTest8(CCallHelpers::Zero, Address(receiver, JSCell::typeInfoFlagsOffset()), TrustedImm32(IsPristine)));
        jit.load8(Address(receiver, JSCell::indexingTypeAndMiscOffset()), T10);
        jit.and32(TrustedImm32(IndexingShapeAndWritabilityMask), T10);
        jit.sub32(TrustedImm32(Int32Shape), T10);
        slowPath.append(jit.branch32(CCallHelpers::Above, T10, TrustedImm32(ContiguousShape - Int32Shape)));
        jumpToStubForElements(putSharedElement(true), 3);
    }

    failedWithLock.link(&jit);
    unlock();
    slowPath.link(&jit);
    if (hasOtherThis()) {
        jit.moveDoubleTo64(otherThis, jit.reuseScratch(StubRegister::A4));
        jit.callOperationAndReturn(Entry::operationAOTReflectSetOfShared, { .saves = OperationCall::Saves::CallerSavedRegisters, .secondArgumentIn = receiver, .thirdArgumentIn = name, .fourthArgumentIn = value });
        return;
    }
    OperationCall call { .returns = OperationCall::Returns::Void, .saves = OperationCall::Saves::CallerSavedRegisters, .secondArgumentIn = receiver, .thirdArgumentIn = name, .fourthArgumentIn = value };
    call.constantArguments[0] = OperationCall::ConstantArgument { operationArgumentGPR(4), static_cast<uint32_t>(mode) };
    jit.callOperationAndReturn(namedBy == NamedBy::Number ? Entry::operationAOTPutSharedById : Entry::operationAOTPutSharedByVal, call);
}

void Access::test(PresenceQuestion question)
{
    JumpList isPresent;
    JumpList isAbsent;
    slowPath.append(jit.branchIfNotCell(receiver));
    slowPath.append(jit.branchIfNotObject(receiver));
    JumpList keyIsNoCell;
    if (namedBy == NamedBy::Key)
        keyIsNoCell.append(jit.branchIfNotCell(name));
    askPlace([&] { returnWord(TrustedImm32(1)); }, [&] { returnWord(TrustedImm32(0)); });
    JumpList hasNoSlot;
    findSlot(SlotAccess::Read, Address(receiver, JSCell::structureIDOffset()), hasNoSlot);

    armFor({ Slot::Kind::Absent }, [&](const CachedSlot& slot) {
        filePlace(slot);
        isAbsent.append(jit.jump());
    });
    armFor({ Slot::Kind::Value, Slot::Kind::Getter }, [&](const CachedSlot& slot) {
        if (question == PresenceQuestion::HasOwn) {
            // Its own properties are filed with the global object as their holder.
            slowPath.append(jit.branchIfType(receiver, GlobalProxyType));
            isAbsent.append(slot.branchUnlessFlag(jit, Slot::isOwn));
        }
        isPresent.append(jit.jump());
    });
    armFor({ Slot::Kind::ExtraProperty, Slot::Kind::ExtraGetter, Slot::Kind::ArrayLength }, [&](const CachedSlot&) {
        isPresent.append(jit.jump());
    });
    armFor({ Slot::Kind::Field }, [&](const CachedSlot& slot) {
        filePlace(slot);
        JumpList isEmpty;
        branchOnFieldPresence(jit, locateField(slot, slowPath), T10, isPresent, isEmpty, slowPath);
        isEmpty.link(&jit);
        validateEmptySlot();
        slowPath.append(slot.branchIfFlag(jit, Slot::isOutOfLine));
        isAbsent.append(slot.branchIfFlag(jit, Slot::absentIsUndefined));
        slowPath.append(jit.jump());
    });

    if (question == PresenceQuestion::In)
        armForProxy(TrapOfProxy::Has);
    hasNoSlot.append(jit.jump());
    linkNamesWithoutSlot(hasNoSlot, keyIsNoCell);
    lookInObjects(question == PresenceQuestion::In ? ObjectLookupQuestion::In : ObjectLookupQuestion::HasOwn, jit.allocateScratch(FPRInfo::fpRegT0), jit.allocateScratch(FPRInfo::fpRegT1), isAbsent);
    isPresent.append(jit.jump());

    if (namedBy == NamedBy::Key) {
        keyIsNoCell.link(&jit);
        slowPath.append(jit.branchIfNotInt32(name));
        JumpList looksAgain;
        jit.zeroExtend32ToWord(name, T11);
        emitLoadSharedElement(jit, SharedVector::Boxed, receiver, T11, header, T10, looksAgain, looksAgain);
        isPresent.append(jit.branchTest64(CCallHelpers::NonZero, T10));
        looksAgain.link(&jit);
        JumpList isDouble;
        JumpList isNotOwn;
        emitFindOwnSharedElement(jit, { receiver, name, T10, { T11, T14, header, payload } }, isDouble, isNotOwn, slowPath);
        isPresent.append(jit.jump());
        isDouble.link(&jit);
        isPresent.append(jit.branch64(CCallHelpers::NotEqual, T10, TrustedImm64(std::bit_cast<int64_t>(PNaN))));
        isNotOwn.link(&jit);
        if (question == PresenceQuestion::In)
            emitRequireNoElementsAbove(jit, receiver, T10, T11, slowPath);
        isAbsent.append(jit.jump());
    }

    slowPath.link(&jit);
    if (namedBy == NamedBy::Key && question == PresenceQuestion::In)
        jumpThroughSharedProxyAtIndex(jit, TrapOfProxy::Has);
    OperationCall call { .secondArgumentIn = receiver, .thirdArgumentIn = name };
    if (jit.key() != hasOwnSharedByValBoxed())
        call.saves = OperationCall::Saves::CallerSavedRegisters;
    call.constantArguments[0] = OperationCall::ConstantArgument { operationArgumentGPR(3), question == PresenceQuestion::In };
    jit.callOperationAndReturn(namedBy == NamedBy::Number ? Entry::operationAOTHasSharedById : Entry::operationAOTHasSharedByVal, call);

    isPresent.link(&jit);
    returnWord(TrustedImm32(1));
    isAbsent.link(&jit);
    returnWord(TrustedImm32(0));
}

template<typename Parameter>
static void generate(StubAssembler& jit, NamedBy namedBy, void (Access::*emit)(Parameter), Parameter parameter)
{
    if (jit.options().usesThreads)
        (Access(jit, namedBy).*emit)(parameter);
    else
        jit.breakpoint();
}

struct CalledOperation {
    Entry entry;
    unsigned numberOfOperands;
    bool hasResult { true };
};

static CalledOperation operationCalledBy(StubKey key)
{
    switch (static_cast<OperationOnSharedObject>(key.form())) {
    case OperationOnSharedObject::DeleteById:
        return { Entry::operationAOTDeleteById, 2 };
    case OperationOnSharedObject::DeleteByIdSloppy:
        return { Entry::operationAOTDeleteByIdSloppy, 2 };
    case OperationOnSharedObject::DeleteByVal:
        return { Entry::operationAOTDeleteByVal, 2 };
    case OperationOnSharedObject::DeleteByValSloppy:
        return { Entry::operationAOTDeleteByValSloppy, 2 };
    case OperationOnSharedObject::CopyObject:
        return { Entry::operationAOTCopyObject, 4 };
    case OperationOnSharedObject::AssignToNewObject:
        return { Entry::operationAOTAssignToNewObject, 4 };
    case OperationOnSharedObject::CopyObjectAndDefine:
        return { Entry::RawCopyObjectAndDefine, 4 };
    case OperationOnSharedObject::CopyAllDataProperties:
        return { Entry::operationAOTCopyDataProperties, 2, false };
    case OperationOnSharedObject::CopyDataProperties:
        return { Entry::operationAOTCopyDataProperties, 5, false };
    }
    RELEASE_ASSERT_NOT_REACHED();
}

} // namespace SharedProperties

StubSignature signatureOfGetSharedById(StubKey) { return SharedProperties::signatureFor(SharedProperties::NamedBy::Number, 1, true); }
StubSignature signatureOfGetSharedByVal(StubKey) { return SharedProperties::signatureFor(SharedProperties::NamedBy::Key, 2, true); }
StubSignature signatureOfGetSharedForReceiver(StubKey) { return SharedProperties::signatureFor(SharedProperties::NamedBy::Key, 3, true); }
StubSignature signatureOfPutSharedForReceiver(StubKey) { return SharedProperties::signatureFor(SharedProperties::NamedBy::Key, 4, true); }
StubSignature signatureOfFindSharedById(StubKey key) { return signatureOfGetSharedById(key); }
StubSignature signatureOfFindSharedByVal(StubKey key) { return signatureOfGetSharedByVal(key); }
StubSignature signatureOfHasSharedById(StubKey key) { return signatureOfGetSharedById(key); }
StubSignature signatureOfHasSharedByVal(StubKey key) { return signatureOfGetSharedByVal(key); }
StubSignature signatureOfHasOwnSharedByValBoxed(StubKey key) { return signatureOfGetSharedByVal(key); }
StubSignature signatureOfPutSharedById(StubKey) { return SharedProperties::signatureFor(SharedProperties::NamedBy::Number, 2, false); }
StubSignature signatureOfPutSharedAtSite(StubKey) { return SharedProperties::signatureFor(SharedProperties::NamedBy::Number, 3, false); }
StubSignature signatureOfPutSharedByVal(StubKey) { return SharedProperties::signatureFor(SharedProperties::NamedBy::Key, 3, false); }

void generateGetSharedById(StubAssembler& jit) { SharedProperties::generate(jit, SharedProperties::NamedBy::Number, &SharedProperties::Access::read, SharedProperties::RunsCode::Yes); }
void generateGetSharedByVal(StubAssembler& jit) { SharedProperties::generate(jit, SharedProperties::NamedBy::Key, &SharedProperties::Access::read, SharedProperties::RunsCode::Yes); }
void generateGetSharedForReceiver(StubAssembler& jit) { generateGetSharedByVal(jit); }
// Where it has stored, it returns the target, which is not zero.
void generatePutSharedForReceiver(StubAssembler& jit) { SharedProperties::generate(jit, SharedProperties::NamedBy::Key, &SharedProperties::Access::store, PutMode::Strict); }
void generateFindSharedById(StubAssembler& jit) { SharedProperties::generate(jit, SharedProperties::NamedBy::Number, &SharedProperties::Access::read, SharedProperties::RunsCode::No); }
void generateFindSharedByVal(StubAssembler& jit) { SharedProperties::generate(jit, SharedProperties::NamedBy::Key, &SharedProperties::Access::read, SharedProperties::RunsCode::No); }
void generateHasSharedById(StubAssembler& jit) { SharedProperties::generate(jit, SharedProperties::NamedBy::Number, &SharedProperties::Access::test, static_cast<PresenceQuestion>(jit.key().form())); }
void generateHasSharedByVal(StubAssembler& jit) { SharedProperties::generate(jit, SharedProperties::NamedBy::Key, &SharedProperties::Access::test, static_cast<PresenceQuestion>(jit.key().form())); }

void generateHasOwnSharedByValBoxed(StubAssembler& jit)
{
    jit.boxBooleanAtEveryReturn();
    SharedProperties::generate(jit, SharedProperties::NamedBy::Key, &SharedProperties::Access::test, PresenceQuestion::HasOwn);
}

void generatePutSharedById(StubAssembler& jit) { SharedProperties::generate(jit, SharedProperties::NamedBy::Number, &SharedProperties::Access::store, static_cast<PutMode>(jit.key().form())); }
void generatePutSharedAtSite(StubAssembler& jit) { generatePutSharedById(jit); }
void generatePutSharedByVal(StubAssembler& jit) { SharedProperties::generate(jit, SharedProperties::NamedBy::Key, &SharedProperties::Access::store, static_cast<PutMode>(jit.key().form())); }

StubSignature signatureOfTryAtomicOnField(StubKey key)
{
    StubSignature signature = StubSignature::withGPRResult({ });
    constexpr std::array registers { StubRegister::A1, StubRegister::A2, StubRegister::A3, StubRegister::A4 };
    for (StubRegister operand : std::span { registers }.first(numberOfArgumentsOf(static_cast<AtomicOnField>(key.form()))))
        signature.addOperand(gprOf(operand));
    return signature;
}

// tryAtomicOnSlotWithoutLock() fills the table. Only int32s are stored, so there is no barrier.
void generateTryAtomicOnField(StubAssembler& jit)
{
    using Address = CCallHelpers::Address;
    using TrustedImm32 = CCallHelpers::TrustedImm32;
    const auto operation = static_cast<AtomicOnField>(jit.key().form());
    const unsigned numberOfArguments = numberOfArgumentsOf(operation);
    const GPRReg object = jit.operand(0);
    const GPRReg key = jit.operand(1);
    const GPRReg current = jit.result();
    const GPRReg slot = jit.allocateScratch(StubRegister::T9);
    const GPRReg scratch = jit.allocateScratch(StubRegister::T11);
    CCallHelpers::JumpList failed;

    failed.append(jit.branchIfNotCell(object));
    for (unsigned index = 2; index < numberOfArguments; ++index)
        failed.append(jit.branchIfNotInt32(jit.operand(index)));

    static_assert(hasOneBitSet(AtomicField::numberInTable) && hasOneBitSet(sizeof(AtomicField)));
    jit.load32(Address(object, JSCell::structureIDOffset()), scratch);
    const GPRReg position = current;
    const Address keyOfEntry(slot, OBJECT_OFFSETOF(AtomicField, key));
    CCallHelpers::JumpList isOtherEntry;
    jit.xor32(key, scratch, position);
    CCallHelpers::Label probe = jit.label();
    jit.and32(TrustedImm32((AtomicField::numberInTable - 1) * sizeof(AtomicField)), position, slot);
    jit.addPtr(AOT_OWNERSHIP_WORD(atomicFields), slot);
    isOtherEntry.append(jit.branchPtr(CCallHelpers::NotEqual, key, keyOfEntry));
    isOtherEntry.append(jit.branch32(CCallHelpers::NotEqual, scratch, Address(slot, OBJECT_OFFSETOF(AtomicField, structureID))));
    jit.load32(Address(slot, OBJECT_OFFSETOF(AtomicField, offset)), slot);

    auto performAndReturn = [&](bool isNarrow) {
        const Address word(slot);
        auto failIfMarker = [&](GPRReg integer) { failed.append(jit.branch32(CCallHelpers::LessThan, integer, TrustedImm32(minInlineInt32))); };
        jit.addPtr(object, slot);
        auto loadBehindFence = [&](GPRReg result) {
            Ordering::fenceFully(jit);
#if CPU(X86_64)
            isNarrow ? jit.load32(word, result) : jit.load64(word, result);
#else
            isNarrow ? jit.loadAcq32(word, result) : jit.loadAcq64(word, result);
#endif
        };
        if (operation == AtomicOnField::Load) {
            loadBehindFence(current);
            if (isNarrow)
                failIfMarker(current);
        } else {
            failed.append(jit.branchTest32(CCallHelpers::NonZero, Address(object, offsetOfOrderWord), TrustedImm32(orderWordIsFrozen)));
#if CPU(X86_64)
            isNarrow ? jit.load32(word, current) : jit.load64(word, current);
            CCallHelpers::Label retry = jit.label();
#else
            CCallHelpers::Label retry = jit.label();
            isNarrow ? jit.loadAcq32(word, current) : jit.loadAcq64(word, current);
#endif
            isNarrow ? failIfMarker(current) : failed.append(jit.branchIfNotInt32(current));
            CCallHelpers::JumpList isDone;
            GPRReg next = jit.operand(numberOfArguments - 1);
            if (operation == AtomicOnField::CompareExchange) {
                CCallHelpers::Jump matches = jit.branch32(CCallHelpers::Equal, current, jit.operand(2));
                loadBehindFence(scratch);
                isDone.append(jit.branch64(CCallHelpers::Equal, scratch, current));
                failed.append(jit.jump());
                matches.link(&jit);
            } else if (operation == AtomicOnField::Add || operation == AtomicOnField::Sub) {
                jit.move(current, scratch);
                failed.append(operation == AtomicOnField::Add ? jit.branchAdd32(CCallHelpers::Overflow, next, scratch) : jit.branchSub32(CCallHelpers::Overflow, next, scratch));
                if (!isNarrow)
                    boxInt32(jit, scratch, scratch);
                next = scratch;
            }
            if (isNarrow)
                failIfMarker(next);
            (isNarrow ? Ordering::branchCompareAndSwap<32>(jit, CCallHelpers::Failure, current, next, word) : Ordering::branchCompareAndSwap<64>(jit, CCallHelpers::Failure, current, next, word)).linkTo(retry, &jit);
            if (operation == AtomicOnField::Store)
                jit.move(next, current);
            isDone.link(&jit);
        }
        if (isNarrow)
            boxInt32(jit, current, current);
        jit.returnToCaller();
    };
    CCallHelpers::Jump isNarrow = jit.branchTest32(CCallHelpers::NonZero, slot, TrustedImm32(AtomicField::isNarrow));
    performAndReturn(false);
    isNarrow.link(&jit);
    jit.and32(TrustedImm32(~AtomicField::isNarrow), slot);
    performAndReturn(true);

    isOtherEntry.link(&jit);
    jit.add32(TrustedImm32(sizeof(AtomicField)), position);
    jit.branchTestPtr(CCallHelpers::NonZero, keyOfEntry).linkTo(probe, &jit);
    failed.link(&jit);
    jit.move(TrustedImm32(0), current);
    jit.returnToCaller();
}

void jumpThroughSharedProxyAtIndex(StubAssembler& jit, TrapOfProxy trap, bool isStrict)
{
    const GPRReg text = jit.reuseScratch(StubRegister::T11);
    const GPRReg scratch = jit.reuseScratch(StubRegister::T10);
    const StubSignature signature = signatureOf(throughSharedProxy(trap));
    auto pass = [&](auto word, unsigned index) {
        if constexpr (std::is_same_v<decltype(word), GPRReg>) {
            if (word == signature.operands[index].gpr())
                return;
        }
        jit.recordClobbers(RegisterSet { signature.operands[index].gpr() });
        jit.move(word, signature.operands[index].gpr());
    };
    CCallHelpers::JumpList isOther;
    loadTextOfIndexForTrap(jit, jit.operand(0), jit.operand(1), text, scratch, text, isOther);
    if (trap == TrapOfProxy::Set)
        pass(jit.operand(2), 2);
    pass(jit.operand(0), 0);
    pass(text, 1);
    pass(CCallHelpers::TrustedImm32(isStrict), trap == TrapOfProxy::Set ? 3 : 2);
    jit.jumpToStub(throughSharedProxy(trap));
    isOther.link(&jit);
}

StubSignature signatureOfCallForSharedObject(StubKey key)
{
    const SharedProperties::CalledOperation operation = SharedProperties::operationCalledBy(key);
    StubSignature signature = operation.hasResult ? StubSignature::withGPRResult({ }) : StubSignature::withoutResult({ });
    for (unsigned index = 0; index < operation.numberOfOperands; ++index)
        signature.addOperand(operationArgumentGPR(index + 1));
    return signature;
}

void generateCallForSharedObject(StubAssembler& jit)
{
    const SharedProperties::CalledOperation operation = SharedProperties::operationCalledBy(jit.key());
    if (jit.key() == callForSharedObject(OperationOnSharedObject::CopyAllDataProperties)) {
        for (StubRegister exclusion : { StubRegister::A3, StubRegister::A4, StubRegister::A5 })
            jit.move(CCallHelpers::TrustedImm32(0), jit.allocateScratch(exclusion));
    }
    if (operation.entry == Entry::operationAOTCopyDataProperties)
        return emitCopyDataPropertiesOfSharedObject(jit);
    if (operation.entry == Entry::operationAOTCopyObject)
        return generateCopyObjectFrontEnd(jit);
    if (operation.entry == Entry::operationAOTAssignToNewObject)
        return generateAssignToNewObjectFrontEnd(jit);
    if (operation.entry == Entry::RawCopyObjectAndDefine)
        return generateCopyObjectAndDefineFrontEnd(jit);
    jit.callOperationAndReturn(operation.entry, { .returns = operation.hasResult ? OperationCall::Returns::Value : OperationCall::Returns::Void });
}

CCallHelpers::Jump branchIfChainChangesArePosted(StubAssembler& jit, GPRReg scratch)
{
    jit.loadPtr(CCallHelpers::Address(instanceGPR, AOT_INSTANCE_OFFSET(vm)), scratch);
    return jit.branchTest8(CCallHelpers::NonZero, CCallHelpers::Address(scratch, VM::offsetOfAOTState() + OBJECT_OFFSETOF(VMState, hasPostedChainChanges)));
}

StubKey stubForSharedReceiver(StubKey key)
{
    auto isOf = [&](auto... families) { return ((key.family() == families) || ...); };
    using enum StubFamily;
    using Operation = OperationOnSharedObject;
    const bool isStrict = static_cast<PutMode>(key.form()) == PutMode::Strict;

    if (isOf(GetById, GetByIdKeepingRegisters, GetByIdCheckingColumn, GetByIdHashed, GetByIdOfSymbolOfRealm, ReadOwnSlot, ReadOwnSlotKeepingRegisters, GetLengthAtSite, GetSizeOfTable))
        return getSharedById();
    if (isOf(GetByValCached, GetByValCachedCells, GetByValCachedKeepingRegisters, GetByValCachedCellsKeepingRegisters, GetByValCachedOrOwnAccessor))
        return getSharedByVal();
    if (isOf(GetByValRunningNoCode))
        return findSharedByVal();
    if (isOf(PutByIdOnce, PutByIdHashed, PutByIdOfSymbolOfRealm))
        return putSharedById(static_cast<PutMode>(key.form()));
    if (isOf(PutByValCached))
        return putSharedByVal(static_cast<PutMode>(key.form()));
    if (isOf(DefineByValCached))
        return putSharedByVal(PutMode::Define);
    if (isOf(InById, InByValCached))
        return StubKey(isOf(InById) ? HasSharedById : HasSharedByVal).withForm(key.form());
    if (isOf(DeleteByIdCached))
        return callForSharedObject(isStrict ? Operation::DeleteById : Operation::DeleteByIdSloppy);
    if (isOf(DeleteByValCached))
        return callForSharedObject(isStrict ? Operation::DeleteByVal : Operation::DeleteByValSloppy);
    if (isOf(GetSuperByVal))
        return StubKey(GetSharedForReceiver);
    if (isOf(ReflectSet))
        return StubKey(PutSharedForReceiver);
    if (isOf(CopyObjectFrontEnd))
        return callForSharedObject(Operation::CopyObject);
    if (isOf(AssignToNewObjectFrontEnd))
        return callForSharedObject(Operation::AssignToNewObject);
    if (isOf(CopyAllDataProperties))
        return callForSharedObject(Operation::CopyAllDataProperties);
    return key;
}

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
