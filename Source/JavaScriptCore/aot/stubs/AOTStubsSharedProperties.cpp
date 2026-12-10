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
#include "AOTStubsPropertyAccessors.h"
#include "AOTStubsPropertyExtraProperties.h"
#include "AOTStubsPropertyProbes.h"
#include "AOTStubsSharedArrays.h"
#include "CellLockAssembler.h"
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
    // Leaves the kind of the slot in T10.
    void findSlot(SlotAccess access)
    {
        if (namedBy == NamedBy::Number)
            loadIdentifier(jit, name, T10, slowPath);
        else
            loadNameOfKey(jit, name, T10, T11, slowPath);
        findHashedSlot(jit, access, { .structureID = T11, .uid = T10, .entry = T14, .header = header, .payload = payload, .scratch = payload, .kind = T10 }, slowPath);
    }

    void findSlotOfCell(SlotAccess access)
    {
        slowPath.append(jit.branchIfNotCell(receiver));
        jit.load32(Address(receiver, JSCell::structureIDOffset()), T11);
        findSlot(access);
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
        jit.loadFence();
        loadValueBySlot(jit, slot, receiver, T10, T11, T10);
        validateT10();
    }

    // The structure of the receiver stands for that of its extra properties, and its lock covers them.
    void loadExtraPropertyIntoT10(const CachedSlot& slot)
    {
        jit.loadFence();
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
    bool usesSlots { false };
};

void Access::read(RunsCode runsCode)
{
    if (!usesSlots) {
        if (runsCode == RunsCode::No)
            return returnWord(TrustedImm64(0));
        return jit.callOperationAndReturn(namedBy == NamedBy::Number ? Entry::operationAOTGetSharedById : Entry::operationAOTGetSharedByVal, { .saves = OperationCall::Saves::CallerSavedRegisters, .secondArgumentIn = receiver, .thirdArgumentIn = name });
    }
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
    jit.load32(Address(receiver, JSCell::structureIDOffset()), T11);
    findSlot(SlotAccess::Read);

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

    if (runsCode == RunsCode::Yes) {
        armFor({ Slot::fieldOfGetter }, [&](const CachedSlot& slot) {
            returnFieldUnlessAbsent(slot);
            slowPath.append(jit.jump());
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
    slowPath.append(jit.jump());

    // A method of a number.
    receiverIsNoCell.link(&jit);
    slowPath.append(jit.branchIfNotNumber(receiver));
    jit.load32(Address(instanceGPR, AOT_INSTANCE_OFFSET(propertyCaches.numberStructureID)), T11);
    findSlot(SlotAccess::Read);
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
    if (!usesSlots) {
        OperationCall call { .returns = OperationCall::Returns::Void, .saves = OperationCall::Saves::CallerSavedRegisters, .secondArgumentIn = receiver, .thirdArgumentIn = name, .fourthArgumentIn = jit.operand(namedBy == NamedBy::Number ? 1 : 2) };
        call.constantArguments[0] = OperationCall::ConstantArgument { operationArgumentGPR(4), static_cast<uint32_t>(mode) };
        return jit.callOperationAndReturn(namedBy == NamedBy::Number ? Entry::operationAOTPutSharedById : Entry::operationAOTPutSharedByVal, call);
    }
    const GPRReg value = jit.operand(namedBy == NamedBy::Number ? 1 : 2);
    const GPRReg bits = jit.allocateScratch(namedBy == NamedBy::Number ? StubRegister::A2 : StubRegister::T9);
    JumpList failedWithLock;
    auto lock = [&] {
        slowPath.append(CellLockAssembler::tryLock(jit, receiver, bits, T10));
        failedWithLock.append(branchIfStructureChanged());
    };
    auto unlock = [&] {
        CellLockAssembler::unlock(jit, receiver, bits, T11);
    };
    auto storeAtWordInT11 = [&](const CachedSlot& slot, GPRReg owner) {
        jit.move(owner, T14);
        Jump isInCell = slot.branchUnlessFlag(jit, Slot::isOutOfLine);
        jit.loadPtr(Address(owner, JSObject::butterflyOffset()), T14);
        isInCell.link(&jit);
        jit.store64(value, BaseIndex(T14, T11, CCallHelpers::TimesEight));
    };

    Jump keyIsNoCell = namedBy == NamedBy::Key ? jit.branchIfNotCell(name) : Jump();
    findSlotOfCell(accessFor(mode));

    armFor({ Slot::Kind::Value }, [&](const CachedSlot& slot) {
        lock();
        slot.loadOwnWordIndex(jit, T11);
        storeAtWordInT11(slot, receiver);
        unlock();
        returnAfterStoring(jit, receiver, value);
    });
    armFor({ Slot::Kind::Field, Slot::Kind::FieldCreation }, [&](const CachedSlot& slot) {
        const FieldStoreRegisters registers {
            .field = { .object = receiver, .slotData = T10, .extensionWordOffset = T11, .address = T11, .representation = payload },
            .value = value, .type = T14, .scratch = T10, .secondScratch = bits, .number = jit.allocateScratch(FPRInfo::fpRegT0),
        };
        slowPath.append(slot.branchIfFlag(jit, Slot::isOutOfLine));
        slowPath.append(jit.branchTest32(CCallHelpers::NonZero, Address(receiver, offsetOfOrderWord), TrustedImm32(integrityBitsBlockingStore(operationFor(mode)))));
        slot.loadFirstPayloadWord(jit, registers.field.slotData);
        slot.loadSecondPayloadWord(jit, registers.type);
        computeFieldAddress(jit, registers.field, false, slowPath);
        // Such a slot holds any value, and has an order word in the place of the type.
        Jump hasType = slot.branchUnlessFlag(jit, Slot::remembersOrder);
        slowPath.append(jit.branchTest64(CCallHelpers::Zero, Address(registers.field.address)));
        jit.store64(value, Address(registers.field.address));
        returnAfterStoring(jit, receiver, value);
        hasType.link(&jit);
        FieldStoreExits exits;
        storeField(jit, registers, FieldStoreEnd::ReturnAfterBarrier, FieldTypeTest::IsEmittedForSlot, nullptr, exits);
        slowPath.append(exits.wasAbsent);
        slowPath.append(exits.wasAbsentAndIsNotAccepted);
        slowPath.append(exits.cannot);
    });
    armFor({ Slot::Kind::Transition }, [&](const CachedSlot& slot) {
        slowPath.append(slot.branchIfFlag(jit, Slot::growsStorage));
        lock();
        slot.loadOwnWordIndex(jit, T11);
        storeAtWordInT11(slot, receiver);
        jit.storeFence();
        jit.store32(payload, Address(receiver, JSCell::structureIDOffset()));
        unlock();
        checkStubOperands(writeBarrier(), { receiver });
        jit.jumpToStub(writeBarrier());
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
    slowPath.append(jit.jump());

    if (keyIsNoCell.isSet() && mode != PutMode::Define) {
        keyIsNoCell.link(&jit);
        jumpToStubForElements(putSharedElement(mode == PutMode::Strict), 3);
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
    if (!usesSlots) {
        OperationCall call { .saves = OperationCall::Saves::CallerSavedRegisters, .secondArgumentIn = receiver, .thirdArgumentIn = name };
        call.constantArguments[0] = OperationCall::ConstantArgument { operationArgumentGPR(3), question == PresenceQuestion::In };
        return jit.callOperationAndReturn(namedBy == NamedBy::Number ? Entry::operationAOTHasSharedById : Entry::operationAOTHasSharedByVal, call);
    }
    JumpList isPresent;
    JumpList isAbsent;
    if (namedBy == NamedBy::Key)
        slowPath.append(jit.branchIfNotCell(name));
    findSlotOfCell(SlotAccess::Read);
    slowPath.append(jit.branchIfNotObject(receiver));

    armFor({ Slot::Kind::Absent }, [&](const CachedSlot&) {
        isAbsent.append(jit.jump());
    });
    armFor({ Slot::Kind::Value, Slot::Kind::Getter }, [&](const CachedSlot& slot) {
        if (question == PresenceQuestion::HasOwn)
            isAbsent.append(slot.branchUnlessFlag(jit, Slot::isOwn));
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

    slowPath.link(&jit);
    OperationCall call { .saves = OperationCall::Saves::CallerSavedRegisters, .secondArgumentIn = receiver, .thirdArgumentIn = name };
    call.constantArguments[0] = OperationCall::ConstantArgument { operationArgumentGPR(3), question == PresenceQuestion::In };
    jit.callOperationAndReturn(namedBy == NamedBy::Number ? Entry::operationAOTHasSharedById : Entry::operationAOTHasSharedByVal, call);

    isPresent.link(&jit);
    returnWord(TrustedImm32(1));
    isAbsent.link(&jit);
    returnWord(TrustedImm32(0));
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
StubSignature signatureOfPutSharedById(StubKey) { return SharedProperties::signatureFor(SharedProperties::NamedBy::Number, 2, false); }
StubSignature signatureOfPutSharedByVal(StubKey) { return SharedProperties::signatureFor(SharedProperties::NamedBy::Key, 3, false); }

void generateGetSharedById(StubAssembler& jit) { if (!jit.options().usesThreads) return jit.breakpoint(); SharedProperties::Access(jit, SharedProperties::NamedBy::Number).read(SharedProperties::RunsCode::Yes); }
void generateGetSharedByVal(StubAssembler& jit) { if (!jit.options().usesThreads) return jit.breakpoint(); SharedProperties::Access(jit, SharedProperties::NamedBy::Key).read(SharedProperties::RunsCode::Yes); }
void generateFindSharedById(StubAssembler& jit) { if (!jit.options().usesThreads) return jit.breakpoint(); SharedProperties::Access(jit, SharedProperties::NamedBy::Number).read(SharedProperties::RunsCode::No); }
void generateFindSharedByVal(StubAssembler& jit) { if (!jit.options().usesThreads) return jit.breakpoint(); SharedProperties::Access(jit, SharedProperties::NamedBy::Key).read(SharedProperties::RunsCode::No); }
void generateHasSharedById(StubAssembler& jit) { if (!jit.options().usesThreads) return jit.breakpoint(); SharedProperties::Access(jit, SharedProperties::NamedBy::Number).test(static_cast<PresenceQuestion>(jit.key().form())); }
void generateHasSharedByVal(StubAssembler& jit) { if (!jit.options().usesThreads) return jit.breakpoint(); SharedProperties::Access(jit, SharedProperties::NamedBy::Key).test(static_cast<PresenceQuestion>(jit.key().form())); }
void generatePutSharedById(StubAssembler& jit) { if (!jit.options().usesThreads) return jit.breakpoint(); SharedProperties::Access(jit, SharedProperties::NamedBy::Number).store(static_cast<PutMode>(jit.key().form())); }
void generatePutSharedByVal(StubAssembler& jit) { if (!jit.options().usesThreads) return jit.breakpoint(); SharedProperties::Access(jit, SharedProperties::NamedBy::Key).store(static_cast<PutMode>(jit.key().form())); }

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
    if (!jit.options().usesThreads)
        return jit.breakpoint();
    const SharedProperties::CalledOperation operation = SharedProperties::operationCalledBy(jit.key());
    if (jit.key() == callForSharedObject(OperationOnSharedObject::CopyAllDataProperties)) {
        for (StubRegister exclusion : { StubRegister::A3, StubRegister::A4, StubRegister::A5 })
            jit.move(CCallHelpers::TrustedImm32(0), jit.allocateScratch(exclusion));
    }
    jit.callOperationAndReturn(operation.entry, { .returns = operation.hasResult ? OperationCall::Returns::Value : OperationCall::Returns::Void });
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
