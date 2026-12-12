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
#include "AOTStubRegisters.h"
#include "AOTStubsBarriers.h"
#include "AOTStubsField.h"
#include "AOTStubsKeyed.h"
#include "AOTStubsObjectCopy.h"
#include "AOTStubsOwnership.h"
#include "AOTStubsPropertyAccessors.h"
#include "AOTStubsPropertyExtraProperties.h"
#include "AOTStubsPropertyProbes.h"
#include "AOTStubsSharedArrays.h"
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
    constexpr std::array registers { firstStubOperandRegister, StubRegister::A1, StubRegister::A2 };
    for (StubRegister operand : std::span { registers }.first(numberOfOperands))
        signature.addOperand(gprOf(operand));
    if (namedBy == NamedBy::Number)
        signature.immediate = gprOf(stubImmediateRegister);
    return signature;
}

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
            findNameOfKey(jit, name, T10, { T11, T14, header, payload }, slowPath);
            jit.move64ToDouble(T10, nameOfKey);
        } else
            loadNameIntoT10();
        jit.load32(structureID, T11);
        slowPath.append(branchIfChainChangesArePosted(jit, T14));
        findHashedSlot(jit, access, { .structureID = T11, .uid = T10, .entry = T14, .header = header, .payload = payload, .scratch = payload, .kind = T10 }, hasNoSlot);
    }

    void findSlotOfCell(SlotAccess access, JumpList& hasNoSlot)
    {
        slowPath.append(jit.branchIfNotCell(receiver));
        findSlot(access, Address(receiver, JSCell::structureIDOffset()), hasNoSlot);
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

    void validateT10()
    {
        slowPath.append(CellLockAssembler::branchIfLocked(jit, receiver, T11));
        slowPath.append(branchIfStructureChanged());
        slowPath.append(jit.branchTest64(CCallHelpers::Zero, T10));
    }

    void loadPropertyIntoT10(const CachedSlot& slot)
    {
        CellLockAssembler::acquireFence(jit);
        loadValueBySlot(jit, slot, receiver, T10, T11, T10);
        validateT10();
    }

    // The structure of the receiver stands for that of its extra properties, and its lock covers them.
    void loadExtraPropertyIntoT10(const CachedSlot& slot)
    {
        CellLockAssembler::acquireFence(jit);
        locateExtraProperty(jit, slot, { .object = receiver, .extraProperties = T10, .wordIndex = T11, .scratch = T14 }, slowPath);
        jit.load64(BaseIndex(T10, T11, CCallHelpers::TimesEight), T10);
        validateT10();
    }

    FieldAddressRegisters locateField(const CachedSlot& slot, JumpList& hasNoStorage)
    {
        const FieldAddressRegisters field { .object = receiver, .slotData = payload, .extensionWordOffset = T11, .address = T11, .representation = T14 };
        Jump isInCell = slot.branchUnlessFlag(jit, Slot::isOutOfLine);
        if (slot.kind() == Slot::Kind::FieldOrInherited)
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

    // Under the lock. Leaves the holder of an own data property of a dictionary in T14, and its offset in the register of the header.
    void locateInDictionary(SlotAccess access, JumpList& findsNothing)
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
        findsNothing.append(jit.branchTest32(CCallHelpers::Zero, Address(structureAndEntry, Structure::bitFieldOffset()), TrustedImm32(Structure::s_dictionaryKindBits)));
        findInPropertyTable(jit, { receiver, name, T10, object, structureAndEntry, T11, payload, jit.reuseScratch(StubRegister::T9) }, findsNothing, findsNothing);
        findsNothing.append(jit.branchTest32(CCallHelpers::NonZero, structureAndEntry, TrustedImm32(stores ? UINT8_MAX : static_cast<int32_t>(PropertyAttribute::AccessorOrCustomAccessorOrValue))));
        jit.urshift32(TrustedImm32(8), structureAndEntry);
    }

    // Leaves the value in T10, or else the empty value.
    void searchDictionary()
    {
        JumpList findsNothing;
        locateInDictionary(SlotAccess::Read, findsNothing);
        jit.loadProperty(T14, header, T10);
        Jump isLoaded = jit.jump();
        findsNothing.link(&jit);
        jit.move(TrustedImm32(0), T10);
        isLoaded.link(&jit);
    }

    // The slow path of a reader that finds the lock taken makes it a shared one.
    void loadValueInDictionaryIntoT10()
    {
        auto loadSlotOfThread = [&] {
            jit.loadPtr(Address(instanceGPR, AOT_INSTANCE_OFFSET(vm)), T11);
            jit.loadPtr(Address(T11, VM::offsetOfSlotOfMachineCode()), T11);
        };
        slowPath.append(jit.branchIfNotObject(receiver));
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
    }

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
};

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
    };

    Jump keyIsNoCell = namedBy == NamedBy::Key ? jit.branchIfNotCell(name) : Jump();
    Jump receiverIsNoCell = jit.branchIfNotCell(receiver);
    Label asksCell = jit.label();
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
        loadPropertyIntoT10(slot);
        returnWord(T10);
    });
    armFor({ Slot::Kind::Field }, [&](const CachedSlot& slot) {
        returnFieldUnlessAbsent(slot);
        Jump isUndefined = slot.branchIfFlag(jit, Slot::emptySlotMayBeUndefined);
        slowPath.append(slot.branchUnlessFlag(jit, Slot::absentIsUndefined));
        isUndefined.link(&jit);
        returnWord(TrustedImm64(JSValue::ValueUndefined));
    });
    armFor({ Slot::Kind::Absent }, [&](const CachedSlot&) {
        returnWord(TrustedImm64(JSValue::ValueUndefined));
    });
    armFor({ Slot::Kind::ExtraProperty }, [&](const CachedSlot& slot) {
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
    armFor({ Slot::Kind::FieldOrInherited }, [&](const CachedSlot& slot) {
        returnFieldUnlessAbsent(slot);
        slowPath.append(slot.branchIfFlag(jit, Slot::inheritsGetter));
        slowPath.append(slot.branchIfFlag(jit, Slot::emptySlotMayBeUndefined));
        loadInheritedValueBySlot(jit, slot, T10, T11, receiver);
        jit.returnToCaller();
    });

    armFor({ Slot::Kind::Variable }, [&](const CachedSlot& slot) {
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
    if (runsCode == RunsCode::Yes) {
        armFor({ Slot::fieldOfGetter }, [&](const CachedSlot& slot) {
            returnFieldUnlessAbsent(slot);
            slowPath.append(jit.jump());
        });
        armFor({ Slot::Kind::CustomGetter }, [&](const CachedSlot& slot) {
            slot.loadFirstPayloadWord(jit, payload);
            loadNameIntoT10();
            callCustomGetterAndReturn(jit, receiver, payload, T10, namedBy == NamedBy::Key ? std::optional(name) : std::nullopt);
        });
        JumpList callsGetter;
        armFor({ Slot::Kind::Getter }, [&](const CachedSlot& slot) {
            loadPropertyIntoT10(slot);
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
            branchUnlessAccessorPair(jit, T10, slowPath);
            checkStubOperands(callGetterOfAnswer(CallerFrame::HasFrame), { receiver, T10 });
            jit.jumpToStub(callGetterOfAnswer(CallerFrame::HasFrame));
        });
    }
    hasNoSlot.link(&jit);
    if (namedBy == NamedBy::Key) {
        loadValueInDictionaryIntoT10();
        returnWord(T10);
    } else
        slowPath.append(jit.jump());

    // A method of a number.
    receiverIsNoCell.link(&jit);
    slowPath.append(jit.branchIfNotNumber(receiver));
    findSlot(SlotAccess::Read, Address(instanceGPR, AOT_INSTANCE_OFFSET(propertyCaches.numberStructureID)), slowPath);
    armFor({ Slot::Kind::Value }, [&](const CachedSlot& slot) {
        loadValueBySlot(jit, slot, receiver, T10, T11, receiver);
        jit.returnToCaller();
    });

    slowPath.link(&jit);
    if (runsCode == RunsCode::Yes) {
        Entry entry = namedBy == NamedBy::Number ? Entry::operationAOTGetSharedById : Entry::operationAOTGetSharedByVal;
        jit.callOperationAndReturn(entry, { .saves = OperationCall::Saves::CallerSavedRegisters, .secondArgumentIn = receiver, .thirdArgumentIn = name });
    } else
        returnWord(TrustedImm64(JSValue::encode(JSValue())));

    if (keyIsNoCell.isSet()) {
        keyIsNoCell.link(&jit);
        jumpToStubForElements(runsCode == RunsCode::Yes ? getSharedElement() : findSharedElement(), 2);
    }
}

void Access::store(PutMode mode)
{
    const GPRReg value = jit.operand(namedBy == NamedBy::Number ? 1 : 2);
    const GPRReg spare = jit.allocateScratch(namedBy == NamedBy::Number ? StubRegister::A2 : StubRegister::T9);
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

    Jump keyIsNoCell = namedBy == NamedBy::Key ? jit.branchIfNotCell(name) : Jump();
    JumpList hasNoSlot;
    slowPath.append(jit.branchIfNotCell(receiver));
    if (namedBy == NamedBy::Number && jit.options().hasOneInstance && Ownership::isOn())
        storeFieldByTableAsOwner(jit, { .receiver = receiver, .name = name, .index = T14, .table = header, .nameHasColumn = false, .receiverIsCell = true }, value, T10, operationFor(mode));
    findSlot(accessFor(mode), Address(receiver, JSCell::structureIDOffset()), hasNoSlot);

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
        jit.storeFence();
        jit.store32(spare, orderWord);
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
        Jump growsStorage = slot.branchIfFlag(jit, Slot::growsStorage);
        slot.loadOwnWordIndex(jit, T11);
        storeAtWordInT11(slot, receiver);
        jit.storeFence();
        jit.store32(payload, Address(receiver, JSCell::structureIDOffset()));
        Label isAdded = jit.label();
        unlock();
        checkStubOperands(writeBarrier(), { receiver });
        jit.jumpToStub(writeBarrier());

        const GPRReg oldCapacity = T11;
        const GPRReg newCapacity = T14;
        growsStorage.link(&jit);
        Jump hasElements = slot.branchIfFlag(jit, Slot::storageHasIndexingHeader);
        failedWithLock.append(jit.branchIfNotType(receiver, FinalObjectType));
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
    if (mode != PutMode::Define) {
        armFor({ Slot::Kind::Setter }, [&](const CachedSlot& slot) {
            loadPropertyIntoT10(slot);
            branchUnlessAccessorPair(jit, T10, slowPath);
            callSetterAndReturn(jit, receiver, value, T10, slowPath);
        });
    }
    hasNoSlot.link(&jit);
    if (namedBy == NamedBy::Key) {
        slowPath.append(jit.branchIfNotObject(receiver));
        slowPath.append(jit.branchIfNotString(name));
        slowPath.append(Ownership::tryEnterOrLock(jit, receiver, spare, T10));
        locateInDictionary(accessFor(mode), failedWithLock);
        jit.storeProperty(value, T14, header, T10);
        unlock();
        returnAfterStoring(jit, T14, value);
    } else
        slowPath.append(jit.jump());

    if (keyIsNoCell.isSet() && mode != PutMode::Define) {
        keyIsNoCell.link(&jit);
        jumpToStubForElements(putSharedElement(mode == PutMode::Strict), 3);
    } else if (keyIsNoCell.isSet() && Ownership::isOn()) {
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
    } else if (keyIsNoCell.isSet())
        slowPath.append(keyIsNoCell);

    failedWithLock.link(&jit);
    unlock();
    slowPath.link(&jit);
    OperationCall call { .returns = OperationCall::Returns::Void, .saves = OperationCall::Saves::CallerSavedRegisters, .secondArgumentIn = receiver, .thirdArgumentIn = name, .fourthArgumentIn = value };
    call.constantArguments[0] = OperationCall::ConstantArgument { operationArgumentGPR(4), static_cast<uint32_t>(mode) };
    jit.callOperationAndReturn(namedBy == NamedBy::Number ? Entry::operationAOTPutSharedById : Entry::operationAOTPutSharedByVal, call);
}

void Access::test(PresenceQuestion question)
{
    JumpList isPresent;
    JumpList isAbsent;
    if (namedBy == NamedBy::Key)
        slowPath.append(jit.branchIfNotCell(name));
    JumpList hasNoSlot;
    findSlotOfCell(SlotAccess::Read, hasNoSlot);
    slowPath.append(jit.branchIfNotObject(receiver));

    armFor({ Slot::Kind::Absent }, [&](const CachedSlot&) {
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
    armFor({ Slot::Kind::ExtraProperty, Slot::Kind::ExtraGetter }, [&](const CachedSlot&) {
        isPresent.append(jit.jump());
    });
    armFor({ Slot::Kind::Field }, [&](const CachedSlot& slot) {
        JumpList isEmpty;
        branchOnFieldPresence(jit, locateField(slot, slowPath), T10, isPresent, isEmpty, slowPath);
        isEmpty.link(&jit);
        slowPath.append(slot.branchIfFlag(jit, Slot::isOutOfLine));
        isAbsent.append(slot.branchIfFlag(jit, Slot::absentIsUndefined));
        slowPath.append(jit.jump());
    });

    hasNoSlot.link(&jit);
    if (namedBy == NamedBy::Key) {
        loadValueInDictionaryIntoT10();
        isPresent.append(jit.jump());
    }

    slowPath.link(&jit);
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
    case OperationOnSharedObject::SuperGet:
        return { Entry::operationAOTSuperGet, 3 };
    case OperationOnSharedObject::ReflectSet:
        return { Entry::operationAOTReflectSetOfShared, 4 };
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
StubSignature signatureOfFindSharedById(StubKey key) { return signatureOfGetSharedById(key); }
StubSignature signatureOfFindSharedByVal(StubKey key) { return signatureOfGetSharedByVal(key); }
StubSignature signatureOfHasSharedById(StubKey key) { return signatureOfGetSharedById(key); }
StubSignature signatureOfHasSharedByVal(StubKey key) { return signatureOfGetSharedByVal(key); }
StubSignature signatureOfHasOwnSharedByValBoxed(StubKey key) { return signatureOfGetSharedByVal(key); }
StubSignature signatureOfPutSharedById(StubKey) { return SharedProperties::signatureFor(SharedProperties::NamedBy::Number, 2, false); }
StubSignature signatureOfPutSharedByVal(StubKey) { return SharedProperties::signatureFor(SharedProperties::NamedBy::Key, 3, false); }

void generateGetSharedById(StubAssembler& jit) { SharedProperties::generate(jit, SharedProperties::NamedBy::Number, &SharedProperties::Access::read, SharedProperties::RunsCode::Yes); }
void generateGetSharedByVal(StubAssembler& jit) { SharedProperties::generate(jit, SharedProperties::NamedBy::Key, &SharedProperties::Access::read, SharedProperties::RunsCode::Yes); }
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

    static_assert(hasOneBitSet(sizeof(VMState::atomicFields)) && hasOneBitSet(sizeof(VMState::AtomicField)));
    const ptrdiff_t table = VM::offsetOfAOTState() + OBJECT_OFFSETOF(VMState, atomicFields);
    jit.load32(Address(object, JSCell::structureIDOffset()), scratch);
    const GPRReg position = current;
    const Address keyOfEntry(slot, table + OBJECT_OFFSETOF(VMState::AtomicField, key));
    CCallHelpers::JumpList isOtherEntry;
    jit.xor32(key, scratch, position);
    CCallHelpers::Label probe = jit.label();
    jit.and32(TrustedImm32(sizeof(VMState::atomicFields) - sizeof(VMState::AtomicField)), position, slot);
    jit.addPtr(Address(instanceGPR, AOT_INSTANCE_OFFSET(vm)), slot);
    isOtherEntry.append(jit.branchPtr(CCallHelpers::NotEqual, key, keyOfEntry));
    isOtherEntry.append(jit.branch32(CCallHelpers::NotEqual, scratch, Address(slot, table + OBJECT_OFFSETOF(VMState::AtomicField, structureID))));
    jit.load32(Address(slot, table + OBJECT_OFFSETOF(VMState::AtomicField, offset)), slot);
    jit.addPtr(object, slot);

    if (operation == AtomicOnField::Load) {
#if CPU(X86_64)
        jit.load64(Address(slot), current);
#else
        jit.loadAcq64(Address(slot), current);
#endif
    } else {
        failed.append(jit.branchTest32(CCallHelpers::NonZero, Address(object, offsetOfOrderWord), TrustedImm32(orderWordIsFrozen)));
#if CPU(X86_64)
        jit.load64(Address(slot), current);
        CCallHelpers::Label retry = jit.label();
#else
        CCallHelpers::Label retry = jit.label();
        jit.loadLinkAcq64(Address(slot), current);
#endif
        failed.append(jit.branchIfNotInt32(current));
        CCallHelpers::JumpList isDone;
        GPRReg next = jit.operand(numberOfArguments - 1);
        if (operation == AtomicOnField::CompareExchange)
            isDone.append(jit.branch64(CCallHelpers::NotEqual, current, jit.operand(2)));
        else if (operation == AtomicOnField::Add || operation == AtomicOnField::Sub) {
            jit.move(current, scratch);
            failed.append(operation == AtomicOnField::Add ? jit.branchAdd32(CCallHelpers::Overflow, next, scratch) : jit.branchSub32(CCallHelpers::Overflow, next, scratch));
            boxInt32(jit, scratch, scratch);
            next = scratch;
        }
#if CPU(X86_64)
        jit.branchAtomicStrongCAS64(CCallHelpers::Failure, current, next, Address(slot)).linkTo(retry, &jit);
#else
        const GPRReg status = jit.allocateScratch(StubRegister::T10);
        jit.storeCondRel64(next, Address(slot), status);
        jit.branchTest32(CCallHelpers::NonZero, status).linkTo(retry, &jit);
#endif
        if (operation == AtomicOnField::Store)
            jit.move(next, current);
        isDone.link(&jit);
    }
    jit.returnToCaller();

    isOtherEntry.link(&jit);
    jit.add32(TrustedImm32(sizeof(VMState::AtomicField)), position);
    jit.branchTestPtr(CCallHelpers::NonZero, keyOfEntry).linkTo(probe, &jit);
    failed.link(&jit);
    jit.move(TrustedImm32(0), current);
    jit.returnToCaller();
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
    if (Ownership::isOn()) {
        if (operation.entry == Entry::operationAOTCopyDataProperties)
            return emitCopyDataPropertiesOfSharedObject(jit);
        if (operation.entry == Entry::operationAOTCopyObject)
            return generateCopyObjectFrontEnd(jit);
        if (operation.entry == Entry::operationAOTAssignToNewObject)
            return generateAssignToNewObjectFrontEnd(jit);
        if (operation.entry == Entry::RawCopyObjectAndDefine)
            return generateCopyObjectAndDefineFrontEnd(jit);
    }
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
        return callForSharedObject(Operation::SuperGet);
    if (isOf(ReflectSet))
        return callForSharedObject(Operation::ReflectSet);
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
