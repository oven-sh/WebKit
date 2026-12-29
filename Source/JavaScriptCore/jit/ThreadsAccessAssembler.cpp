/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "ThreadsAccessAssembler.h"

#if ENABLE(JIT)

#include "AOTOwnership.h"
#include "CCallHelpers.h"
#include "CompileForSize.h"
#include "ElementAssembler.h"
#include "InlineCacheCompiler.h"
#include "JSCInlines.h"
#include "LinkBuffer.h"
#include "LoopHolds.h"
#include "ScratchRegisterAllocator.h"

namespace JSC::ThreadsAccess {

namespace Ownership = AOT::Ownership;
using Jump = MacroAssembler::Jump;
using TrustedImm32 = MacroAssembler::TrustedImm32;

#define OWNERSHIP_WORD(vm, name) Address(vm, VM::offsetOfOwnership() + OBJECT_OFFSETOF(AOT::OwnershipWords, name))

// In OwnershipWords::lockedCellAndHow. With neither, the thunk has set the held bit.
static constexpr int32_t lockedBySlot = 1;
static constexpr int32_t lockedByOperation = 2;

BEGIN_COMPILE_FOR_SIZE

static void callThunk(MacroAssembler& jit, CommonJITThunkID thunk)
{
#if CPU(ARM64)
    jit.pushToSave(MacroAssembler::linkRegister);
#endif
    jit.nearCallThunk(CodeLocationLabel { JITThunks::sharedLazyCommonThunk(thunk).retaggedCode<NoPtrTag>() });
#if CPU(ARM64)
    jit.popToRestore(MacroAssembler::linkRegister);
#endif
}

void SlowPath::generate(MacroAssembler& jit) const
{
    m_from.link(&jit);
    callThunk(jit, m_thunk);
    jit.jump().linkTo(m_to, &jit);
}

SlowPath beginWrite(MacroAssembler& jit, GPRReg vm, GPRReg cell, GPRReg scratch, WriteMode mode)
{
    ASSERT(noOverlap(vm, cell, scratch));
    jit.storePtr(cell, OWNERSHIP_WORD(vm, section));
    jit.load32(CellLockAssembler::addressOfLock(cell), scratch);
    jit.and32(TrustedImm32(Ownership::tagMask | Ownership::lockBits), scratch);
    Jump isNotOwner = jit.branch32(MacroAssembler::NotEqual, scratch, OWNERSHIP_WORD(vm, owned));
    return { jit, isNotOwner, mode == WriteMode::Shared ? CommonJITThunkID::BeginSharedWrite : CommonJITThunkID::BeginExclusiveWrite };
}

SlowPath endWrite(MacroAssembler& jit, GPRReg vm, RunsBarrier runsBarrier)
{
    jit.store64(TrustedImm32(0), OWNERSHIP_WORD(vm, section));
    Jump hasLocked = jit.branchTestPtr(MacroAssembler::NonZero, OWNERSHIP_WORD(vm, lockedCellAndHow));
    return { jit, hasLocked, runsBarrier == RunsBarrier::Yes ? CommonJITThunkID::EndWriteWithBarrier : CommonJITThunkID::EndWrite };
}

void endWriteOnRarePath(MacroAssembler& jit)
{
    callThunk(jit, CommonJITThunkID::EndWriteWithBarrier);
}

END_COMPILE_FOR_SIZE

JSC_DECLARE_NOEXCEPT_JIT_OPERATION(operationBeginWrite, void, (VM*, uintptr_t, int32_t));
JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationBeginWrite, void, (VM* vm, uintptr_t cellBits, int32_t isShared))
{
    ASSERT(!ThreadLocks::holdsAny());
    auto* cell = std::bit_cast<JSCell*>(cellBits);
    LoopHolds::releaseVectors(*vm);
    if (vm->ownership().locksUntilReview < 0)
        Ownership::reviewWrite(*vm, cell, isShared);
    if (isShared)
        ThreadLocks::lockCellShared(ThreadLocks::wordOf(cell));
    else
        ThreadLocks::lockCell(ThreadLocks::wordOf(cell));
    vm->ownership().lockedCellAndHow = cellBits | lockedByOperation;
}

JSC_DECLARE_NOEXCEPT_JIT_OPERATION(operationEndWrite, void, (VM*, uintptr_t, int32_t));
JSC_DEFINE_NOEXCEPT_JIT_OPERATION(operationEndWrite, void, (VM* vm, uintptr_t cellAndHow, int32_t runsBarrier))
{
    auto* cell = std::bit_cast<JSCell*>(cellAndHow & ~static_cast<uintptr_t>(lockedByOperation));
    if (cellAndHow & lockedByOperation)
        ThreadLocks::unlock(ThreadLocks::wordOf(cell));
    if (runsBarrier)
        vm->writeBarrier(cell);
}

namespace {

BEGIN_COMPILE_FOR_SIZE

// For a thunk that keeps all registers.
class WriteThunkAssembler : public CCallHelpers {
public:
    static constexpr GPRReg vmGPR = GPRInfo::argumentGPR0;
    static constexpr GPRReg cellGPR = GPRInfo::argumentGPR1;
    static constexpr GPRReg scratchGPR = GPRInfo::argumentGPR2;
    static constexpr GPRReg headerGPR = isX86() ? GPRInfo::returnValueGPR : GPRInfo::argumentGPR3;

    WriteThunkAssembler()
    {
        if constexpr (isARM64())
            emitFunctionPrologue();
        m_bytesSaved = ScratchRegisterAllocator::preserveRegistersToStackForCall(*this, m_own, 0);
        loadCurrentVM(vmGPR);
    }

    void leave()
    {
        ScratchRegisterAllocator::restoreRegistersFromStackForCall(*this, m_own, { }, m_bytesSaved, 0);
        if constexpr (isARM64())
            emitFunctionEpilogue();
        ret();
    }

    MacroAssemblerCodeRef<JITThunkPtrTag> finishWithCall(decltype(operationBeginWrite) operation, bool argument, ASCIILiteral name)
    {
        if constexpr (isX86()) {
            emitFunctionPrologue();
            andPtr(TrustedImm32(-static_cast<int32_t>(stackAlignmentBytes())), stackPointerRegister);
        }
        RegisterSet others = RegisterSet::registersToSaveForCCall(RegisterSet::allScalarRegisters());
        others.exclude(m_own);
        others.exclude(RegisterSet::macroClobberedGPRs());
        unsigned bytesSaved = ScratchRegisterAllocator::preserveRegistersToStackForCall(*this, others, 0);
        move(TrustedImm32(argument), GPRInfo::argumentGPR2);
        move(TrustedImmPtr(tagCFunction<OperationPtrTag>(operation)), headerGPR);
        call(headerGPR, OperationPtrTag);
        ScratchRegisterAllocator::restoreRegistersFromStackForCall(*this, others, { }, bytesSaved, 0);
        if constexpr (isX86())
            emitFunctionEpilogue();
        leave();

        LinkBuffer buffer(*this, GLOBAL_THUNK_ID, LinkBuffer::Profile::ExtraCTIThunk);
        return FINALIZE_THUNK(buffer, JITThunkPtrTag, name, "%s", name.characters());
    }

    MacroAssemblerCodeRef<JITThunkPtrTag> generateBegin(WriteMode mode)
    {
        JumpList callsOperation;
        loadPtr(OWNERSHIP_WORD(vmGPR, section), cellGPR);
        if (mode == WriteMode::Shared) {
            load8(Address(cellGPR, JSCell::cellStateOffset()), scratchGPR);
            lshift32(TrustedImm32(Ownership::tagShift), scratchGPR);
            Ordering::fenceLoads(*this);
            Jump isNotOpen = branch32(NotEqual, scratchGPR, OWNERSHIP_WORD(vmGPR, sharedRead));
            leave();
            isNotOpen.link(this);
        }
        store64(TrustedImm32(0), OWNERSHIP_WORD(vmGPR, section));
        load32(OWNERSHIP_WORD(vmGPR, locksUntilReview), scratchGPR);
        sub32(TrustedImm32(1), scratchGPR);
        store32(scratchGPR, OWNERSHIP_WORD(vmGPR, locksUntilReview));
        callsOperation.append(branch32(LessThan, scratchGPR, TrustedImm32(0)));

        load32(CellLockAssembler::addressOfLock(cellGPR), headerGPR);
        Jump hasLockBit = branchTest32(NonZero, headerGPR, CellLockAssembler::bothBits);

        JumpList keepsState;
        urshift32(headerGPR, TrustedImm32(Ownership::tagShift), scratchGPR);
        Jump hasOwnTag = branch32(Equal, scratchGPR, OWNERSHIP_WORD(vmGPR, tag));
        callsOperation.append(branch32(Above, scratchGPR, TrustedImm32(mode == WriteMode::Shared ? Ownership::SharedRead : Ownership::Closed)));
        keepsState.append(branchTest32(Zero, scratchGPR));
        keepsState.append(branch32(AboveOrEqual, scratchGPR, TrustedImm32(Ownership::Unowned)));
        static_assert(static_cast<int8_t>(Ownership::NoTag) < 0);
        keepsState.append(branch32(LessThan, OWNERSHIP_WORD(vmGPR, owned), TrustedImm32(0)));
        keepsState.append(branchTest64(Zero, OWNERSHIP_WORD(vmGPR, bitsOfBirth)));
        keepsState.append(branchTestPtr(NonZero, cellGPR, TrustedImm32(PreciseAllocation::halfAlignment)));
        move(cellGPR, scratchGPR);
        andPtr(TrustedImm32(static_cast<int32_t>(MarkedBlock::blockMask)), scratchGPR);
        keepsState.append(branchPtr(NotEqual, Address(scratchGPR, MarkedBlock::offsetOfHeader + MarkedBlock::Header::offsetOfVM()), vmGPR));
        urshift32(headerGPR, TrustedImm32(Ownership::tagShift), scratchGPR);
        xor32(OWNERSHIP_WORD(vmGPR, tag), scratchGPR);
        lshift32(TrustedImm32(Ownership::tagShift), scratchGPR);
        xor32(headerGPR, scratchGPR);
        Jump adopts = jump();

        // A strip may hold the cell by that tag. The plain unlock could wipe out the bit of LoopHolds::keepHoldWithoutTag().
        hasOwnTag.link(this);
        keepsState.append(branchTest32(Zero, headerGPR, TrustedImm32(IsArray)));
        JumpList isHeld = ElementAssembler::branchIfVectorIsHeld(*this, vmGPR, cellGPR, scratchGPR);
        keepsState.append(jump());
        isHeld.link(this);
        ElementAssembler::releaseVectors(*this, HeldVector::count, vmGPR, scratchGPR);
        keepsState.link(this);
        move(headerGPR, scratchGPR);
        adopts.link(this);
        or32(CellLockAssembler::heldBit, scratchGPR);
        callsOperation.append(branchAtomicWeakCAS32(Failure, headerGPR, scratchGPR, CellLockAssembler::addressOfLock(cellGPR)));
        Ordering::fenceStores(*this);
        Label hasLocked = label();
        storePtr(cellGPR, OWNERSHIP_WORD(vmGPR, lockedCellAndHow));
        leave();

        hasLockBit.link(this);
        if (mode == WriteMode::Shared) {
            loadPtr(Address(vmGPR, VM::offsetOfSlotOfMachineCode()), scratchGPR);
            Jump failed = CellLockAssembler::tryLockShared(*this, cellGPR, scratchGPR, headerGPR);
            orPtr(TrustedImm32(lockedBySlot), cellGPR);
            jump().linkTo(hasLocked, this);
            failed.link(this);
            CellLockAssembler::unlockShared(*this, scratchGPR);
        }
        callsOperation.link(this);
        return finishWithCall(operationBeginWrite, mode == WriteMode::Shared, "beginWrite"_s);
    }

    MacroAssemblerCodeRef<JITThunkPtrTag> generateEnd(RunsBarrier runsBarrier)
    {
        JumpList done;
        JumpList callsOperation;
        store64(TrustedImm32(0), OWNERSHIP_WORD(vmGPR, section));
        loadPtr(OWNERSHIP_WORD(vmGPR, lockedCellAndHow), cellGPR);
        done.append(branchTestPtr(Zero, cellGPR));
        store64(TrustedImm32(0), OWNERSHIP_WORD(vmGPR, lockedCellAndHow));
        callsOperation.append(branchTestPtr(NonZero, cellGPR, TrustedImm32(lockedByOperation)));
        Jump hasSlot = branchTestPtr(NonZero, cellGPR, TrustedImm32(lockedBySlot));
        CellLockAssembler::unlockWithoutBits(*this, cellGPR, scratchGPR);

        Label hasUnlocked = label();
        if (runsBarrier == RunsBarrier::Yes) {
            Jump isNotMarking = branchTest32(Zero, Address(vmGPR, VM::offsetOfHeapBarrierThreshold()));
            memoryFence();
            isNotMarking.link(this);
            callsOperation.append(branchTest8(Zero, Address(cellGPR, JSCell::cellStateOffset())));
            static_assert(!blackThreshold);
        }
        done.link(this);
        leave();

        hasSlot.link(this);
        subPtr(TrustedImm32(lockedBySlot), cellGPR);
        loadPtr(Address(vmGPR, VM::offsetOfSlotOfMachineCode()), scratchGPR);
        CellLockAssembler::unlockShared(*this, scratchGPR);
        jump().linkTo(hasUnlocked, this);

        callsOperation.link(this);
        return finishWithCall(operationEndWrite, runsBarrier == RunsBarrier::Yes, "endWrite"_s);
    }

private:
    const RegisterSet m_own { vmGPR, cellGPR, scratchGPR, headerGPR };
    unsigned m_bytesSaved { 0 };
};

END_COMPILE_FOR_SIZE

} // anonymous namespace

#undef OWNERSHIP_WORD

} // namespace JSC::ThreadsAccess

namespace JSC {

MacroAssemblerCodeRef<JITThunkPtrTag> beginExclusiveWriteThunk()
{
    return ThreadsAccess::WriteThunkAssembler().generateBegin(ThreadsAccess::WriteMode::Exclusive);
}

MacroAssemblerCodeRef<JITThunkPtrTag> beginSharedWriteThunk()
{
    return ThreadsAccess::WriteThunkAssembler().generateBegin(ThreadsAccess::WriteMode::Shared);
}

MacroAssemblerCodeRef<JITThunkPtrTag> endWriteThunk()
{
    return ThreadsAccess::WriteThunkAssembler().generateEnd(ThreadsAccess::RunsBarrier::No);
}

MacroAssemblerCodeRef<JITThunkPtrTag> endWriteWithBarrierThunk()
{
    return ThreadsAccess::WriteThunkAssembler().generateEnd(ThreadsAccess::RunsBarrier::Yes);
}

} // namespace JSC

#endif // ENABLE(JIT)
