#include "config.h"
#include "PyStaticCode.h"

#if ENABLE(JIT)

#include "JITInlines.h"
#include "JITThunks.h"
#include "LLIntData.h"
#include "LinkBuffer.h"
#include "PyDFG.h"
#include "ThunkGenerators.h"

namespace JSC {

using Py::Operation;
using Entry = PyAttributeCache::Entry;
constexpr GPRReg lhsGPR = GPRInfo::argumentGPR0, rhsGPR = GPRInfo::argumentGPR1, thirdGPR = GPRInfo::argumentGPR2, scratchGPR = GPRInfo::argumentGPR3, resultGPR = GPRInfo::argumentGPR4, entryGPR = GPRInfo::argumentGPR5, countGPR = GPRInfo::nonArgGPR0;
constexpr int32_t offsetOfTupleLength = sizeof(Py::PyObject), offsetOfTupleItems = sizeof(Py::PyTuple);

static void jumpToTrampoline(CCallHelpers& jit, OpcodeID trampoline) { jit.farJump(CCallHelpers::TrustedImmPtr(LLInt::getCodePtr<JSEntryPtrTag>(trampoline).taggedPtr()), JSEntryPtrTag); }

static void loadOperation(VM& vm, CCallHelpers& jit, Operation operation) { jit.move(CCallHelpers::TrustedImmPtr(vm.pythonOperations[static_cast<unsigned>(operation)]), scratchGPR); }
static CCallHelpers::Address lifeOf(GPRReg cell) { return CCallHelpers::Address(cell, JSCell::typeInfoFlagsOffset()); }

// The operation is in scratchGPR.
static void emitTailCallOfOperation(VM& vm, CCallHelpers& jit, bool resultMayBeEmpty = false)
{
    jit.emitCTIThunkPrologue();
    jit.storePtr(GPRInfo::callFrameRegister, &vm.topCallFrame);
    jit.call(scratchGPR, HostFunctionPtrTag);
    jit.loadPtr(CCallHelpers::addressFor(CallFrameSlot::codeBlock), scratchGPR);
    auto wasReplaced = jit.branchPtr(CCallHelpers::NotEqual, CCallHelpers::Address(scratchGPR, CodeBlock::offsetOfJITData()), GPRInfo::jitDataRegister);
    (resultMayBeEmpty ? jit.emitNonPatchableExceptionCheck(vm) : jit.branchIfEmpty(GPRInfo::returnValueGPR)).linkThunk(CodeLocationLabel(vm.getCTIStub(popThunkStackPreservesAndHandleExceptionGenerator).retaggedCode<NoPtrTag>()), &jit);
    jit.move(GPRInfo::returnValueGPR, resultGPR);
    jit.emitCTIThunkEpilogue();
    jit.ret();
    wasReplaced.link(&jit);
    jumpToTrampoline(jit, py_complete_instruction_trampoline);
}

template<auto emit> static MacroAssemblerCodeRef<JITThunkPtrTag> thunk(VM& vm)
{
    CCallHelpers jit;
    emit(vm, jit);
    LinkBuffer patchBuffer(jit, GLOBAL_THUNK_ID, LinkBuffer::Profile::ExtraCTIThunk);
    return FINALIZE_THUNK(patchBuffer, JITThunkPtrTag, "Python"_s, "Baseline: Python");
}

static void callOperationThunk(VM& vm, CCallHelpers& jit) { emitTailCallOfOperation(vm, jit); }
static void forIterThunk(VM& vm, CCallHelpers& jit)
{
    loadOperation(vm, jit, Operation::forIter);
    emitTailCallOfOperation(vm, jit, true);
}

// entryGPR is the cache, then the entry.
static CCallHelpers::JumpList findEntry(CCallHelpers& jit)
{
    CCallHelpers::JumpList miss(jit.branchIfNotCell(lhsGPR, DoNotHaveTagRegisters)), found;
    jit.load32(CCallHelpers::Address(lhsGPR, JSCell::structureIDOffset()), scratchGPR);
    found.append(jit.branch32(CCallHelpers::Equal, scratchGPR, CCallHelpers::Address(entryGPR)));
    jit.loadPtr(CCallHelpers::Address(entryGPR, sizeof(Entry)), entryGPR);
    jit.and64(CCallHelpers::TrustedImm32(~7), entryGPR);
    miss.append(jit.branchTestPtr(CCallHelpers::Zero, entryGPR));
    auto loop = jit.label();
    found.append(jit.branch32(CCallHelpers::Equal, scratchGPR, CCallHelpers::Address(entryGPR)));
    jit.addPtr(CCallHelpers::TrustedImm32(sizeof(Entry)), entryGPR);
    jit.branchTest32(CCallHelpers::NonZero, CCallHelpers::Address(entryGPR)).linkTo(loop, &jit);
    miss.append(jit.branchTestPtr(CCallHelpers::Zero, CCallHelpers::Address(entryGPR, OBJECT_OFFSETOF(Entry, cell))));
    found.link(&jit);
    jit.load32(CCallHelpers::Address(entryGPR, OBJECT_OFFSETOF(Entry, offset)), scratchGPR);
    jit.signExtend32ToPtr(scratchGPR, scratchGPR);
    return miss;
}

static void returnFromLeaf(CCallHelpers& jit)
{
    jit.move(resultGPR, GPRInfo::returnValueGPR);
    jit.tagReturnAddress();
    jit.ret();
}

void Py::emitGetAttr(CCallHelpers& jit, Operation operation, const ScopedLambda<void()>& tailCall)
{
    auto miss = findEntry(jit);
    auto notInCell = jit.branchTest32(CCallHelpers::NonZero, scratchGPR);
    jit.loadPtr(CCallHelpers::Address(entryGPR, OBJECT_OFFSETOF(Entry, cell)), rhsGPR);
    if (operation == Operation::getSuperAtSite)
        miss.append(jit.branchPtr(CCallHelpers::NotEqual, CCallHelpers::Address(rhsGPR, Py::offsetOfAttributeCellAfter), thirdGPR));
    jit.load64(CCallHelpers::Address(rhsGPR, Py::offsetOfGlobalValue), resultGPR);
    auto slow = jit.branchIfEmpty(resultGPR);
    auto found = jit.jump();
    notInCell.link(&jit);
    jit.move(lhsGPR, resultGPR);
    auto isInline = jit.branchTest32(CCallHelpers::PositiveOrZero, scratchGPR);
    jit.loadPtr(CCallHelpers::Address(lhsGPR, JSObject::butterflyOffset()), resultGPR);
    auto isOutOfLine = jit.branchTest32(CCallHelpers::Zero, scratchGPR, CCallHelpers::TrustedImm32(1));
    jit.not32(scratchGPR);
    jit.urshift32(CCallHelpers::TrustedImm32(1), scratchGPR);
    miss.append(jit.branch32(CCallHelpers::AboveOrEqual, scratchGPR, CCallHelpers::Address(lhsGPR, offsetOfTupleLength)));
    jit.lshift32(CCallHelpers::TrustedImm32(3), scratchGPR);
    jit.addPtr(CCallHelpers::TrustedImm32(offsetOfTupleItems), lhsGPR, resultGPR);
    isInline.link(&jit);
    isOutOfLine.link(&jit);
    jit.load64(CCallHelpers::BaseIndex(resultGPR, scratchGPR, CCallHelpers::TimesOne), resultGPR);
    miss.append(jit.branchIfEmpty(resultGPR));
    found.link(&jit);
    miss.append(emitRetain(jit, resultGPR, scratchGPR, SpecHeapTop, DoNotHaveTagRegisters));
    returnFromLeaf(jit);
    miss.link(&jit);
    jit.move(CCallHelpers::TrustedImmPtr(nullptr), rhsGPR);
    slow.link(&jit);
    tailCall();
}

void Py::emitPutAttr(CCallHelpers& jit, const ScopedLambda<void()>& tailCall)
{
    auto miss = findEntry(jit);
    auto found = jit.jump();
    miss.link(&jit);
    jit.move(CCallHelpers::TrustedImmPtr(nullptr), entryGPR);
    found.link(&jit);
    jit.move(entryGPR, thirdGPR);
    tailCall();
}

CCallHelpers::JumpList Py::loadCount(CCallHelpers& jit, GPRReg value, GPRReg count, SpeculatedType type, TagRegistersMode mode)
{
    CCallHelpers::JumpList result;
    if (type & ~(SpecCell | SpecEmpty))
        result.append(jit.branchIfNotCell(value, mode));
    if (type & SpecEmpty)
        result.append(jit.branchIfEmpty(value));
    jit.load8(JSC::lifeOf(value), count);
    result.append(jit.branchTest32(CCallHelpers::Zero, count, CCallHelpers::TrustedImm32(CountsReferences)));
    return result;
}

CCallHelpers::JumpList Py::emitRetain(CCallHelpers& jit, GPRReg value, GPRReg scratch, SpeculatedType type, TagRegistersMode mode)
{
    auto done = loadCount(jit, value, scratch, type, mode);
    jit.sub32(CCallHelpers::TrustedImm32(Life::one), scratch);
    auto slow = jit.branch32(CCallHelpers::AboveOrEqual, scratch, CCallHelpers::TrustedImm32(Life::full - Life::one));
    jit.add32(CCallHelpers::TrustedImm32(2 * Life::one), scratch);
    jit.store8(scratch, JSC::lifeOf(value));
    done.link(&jit);
    return slow;
}

CCallHelpers::JumpList Py::emitRelease(CCallHelpers& jit, GPRReg value, GPRReg scratch, SpeculatedType type, TagRegistersMode mode)
{
    auto done = loadCount(jit, value, scratch, type, mode);
    jit.sub32(CCallHelpers::TrustedImm32(Life::one), scratch);
    auto slow = jit.branch32(CCallHelpers::LessThan, scratch, CCallHelpers::TrustedImm32(Life::one));
    jit.store8(scratch, JSC::lifeOf(value));
    done.link(&jit);
    return slow;
}

// A leaf that clears the register if the young object that it points to has died without taking another one along.
void Py::emitQuickDeath(CCallHelpers& jit, GPRReg cell, const ScopedLambda<void(GPRReg)>& loadStructure)
{
    using Jit = CCallHelpers;
    GPRReg start = Jit::selectScratchGPR(cell), next = Jit::selectScratchGPR(cell, start), end = Jit::selectScratchGPR(cell, start, next), value = Jit::selectScratchGPR(cell, start, next, end);
    auto loadUnlessIgnored = [&] {
        jit.load64(Jit::Address(next), value);
        Jit::JumpList result(jit.branchIfNotCell(value));
        result.append(jit.branchIfEmpty(value));
        result.append(jit.branchTest8(Jit::Zero, JSC::lifeOf(value), Jit::TrustedImm32(CountsReferences)));
        return result;
    };
    auto isOdd = jit.branch16(Jit::NotEqual, JSC::lifeOf(cell), Jit::TrustedImm32(Life::newborn | static_cast<int>(CellState::DefinitelyWhite) << 8));
    jit.pushPair(start, next), jit.pushPair(end, value);
    auto notInstance = jit.branchIfNotType(cell, PyInstanceType);
    loadStructure(end);
    jit.loadPtr(Jit::Address(end, Structure::pythonTypeOffset()), start);
    jit.loadPtr(Jit::Address(start, OBJECT_OFFSETOF(PyType, tp_finalize)), value);
    jit.or64(Jit::Address(start, OBJECT_OFFSETOF(PyType, native)), value);
    Jit::JumpList done(jit.branchTestPtr(Jit::NonZero, value));
    jit.load16(Jit::Address(end, Structure::maxOffsetOffset()), end);
    jit.add32(Jit::TrustedImm32(1), end);
    jit.addPtr(Jit::TrustedImm32(sizeof(PyObject)), cell, start);
    auto hasItems = jit.label();
    done.append(jit.branch32(Jit::Above, end, Jit::TrustedImm32(firstOutOfLineOffset)));
    jit.getEffectiveAddress(Jit::BaseIndex(start, end, Jit::TimesEight), end);
    jit.move(start, next);
    auto isEmpty = jit.branchPtr(Jit::Equal, next, end);
    auto loop = jit.label();
    auto isIgnored = loadUnlessIgnored();
    auto isLast = jit.branch8(Jit::Below, JSC::lifeOf(value), Jit::TrustedImm32(2 * Life::one));
    jit.add8(Jit::TrustedImm32(-Life::one), JSC::lifeOf(value));
    isIgnored.link(&jit);
    jit.addPtr(Jit::TrustedImm32(sizeof(JSValue)), next);
    jit.branchPtr(Jit::NotEqual, next, end).linkTo(loop, &jit);
    isEmpty.link(&jit);
    jit.store8(Jit::TrustedImm32(CountsReferences), JSC::lifeOf(cell));
    jit.move(Jit::TrustedImm32(0), cell);
    auto leave = jit.label();
    done.link(&jit);
    jit.popPair(end, value), jit.popPair(start, next);
    isOdd.link(&jit);
    jit.tagReturnAddress();
    jit.ret();

    notInstance.link(&jit);
    auto notTuple = jit.branchIfNotType(cell, PyTupleType);
    jit.load32(Jit::Address(cell, offsetOfTupleLength), end);
    jit.addPtr(Jit::TrustedImm32(offsetOfTupleItems), cell, start);
    jit.jump().linkTo(hasItems, &jit);
    notTuple.link(&jit);
    jit.branch16(Jit::NotEqual, Jit::Address(cell, JSCell::indexingTypeAndMiscOffset()), Jit::TrustedImm32(ArrayWithContiguous | ArrayType << 8)).linkTo(leave, &jit);
    jit.loadPtr(Jit::Address(cell, JSObject::butterflyOffset()), start);
    jit.load32(Jit::Address(start, Butterfly::offsetOfPublicLength()), end);
    jit.branch32(Jit::Below, Jit::Address(start, Butterfly::offsetOfVectorLength()), Jit::TrustedImm32(32)).linkTo(hasItems, &jit);
    jit.jump().linkTo(leave, &jit);

    isLast.link(&jit);
    auto undo = jit.label();
    jit.branchPtr(Jit::Equal, next, start).linkTo(leave, &jit);
    jit.subPtr(Jit::TrustedImm32(sizeof(JSValue)), next);
    loadUnlessIgnored().linkTo(undo, &jit);
    jit.add8(Jit::TrustedImm32(Life::one), JSC::lifeOf(value));
    jit.jump().linkTo(undo, &jit);
}

CCallHelpers::JumpList Py::branchIfForeign(CCallHelpers& jit, GPRReg cell, GPRReg scratch)
{
    jit.load8(CCallHelpers::Address(cell, JSCell::typeInfoTypeOffset()), scratch);
    CCallHelpers::JumpList done(jit.branch32(CCallHelpers::Below, scratch, CCallHelpers::TrustedImm32(ObjectType)));
    jit.sub32(CCallHelpers::TrustedImm32(PyCallableType), scratch);
    done.append(jit.branch32(CCallHelpers::BelowOrEqual, scratch, CCallHelpers::TrustedImm32(LastPythonType - PyCallableType)));
    auto result = jit.branchTest8(CCallHelpers::Zero, JSC::lifeOf(cell), CCallHelpers::TrustedImm32(CountsReferences));
    done.link(&jit);
    return result;
}

// Takes the arguments of the operation, and the count at which a local is spared.
void Py::emitLeave(CCallHelpers& jit, const ScopedLambda<void()>& tailCall)
{
    constexpr GPRReg resultGPR = GPRInfo::argumentGPR4;
    CCallHelpers::JumpList slow(jit.branchTest32(CCallHelpers::Signed, rhsGPR));
    auto hasNoLocals = jit.branchTest32(CCallHelpers::Zero, lhsGPR);
    jit.lshiftPtr(lhsGPR, CCallHelpers::TrustedImm32(3), scratchGPR);
    jit.subPtr(GPRInfo::callFrameRegister, scratchGPR, entryGPR);
    auto local = jit.label();
    auto isSpared = jit.branch32(CCallHelpers::Equal, lhsGPR, thirdGPR);
    jit.load64(CCallHelpers::Address(entryGPR, vmRegister().offsetInBytes()), resultGPR);
    slow.append(emitRelease(jit, resultGPR, scratchGPR, SpecBytecodeTop, DoNotHaveTagRegisters));
    isSpared.link(&jit);
    jit.addPtr(CCallHelpers::TrustedImm32(sizeof(Register)), entryGPR);
    jit.branchSub32(CCallHelpers::NonZero, CCallHelpers::TrustedImm32(1), lhsGPR).linkTo(local, &jit);
    hasNoLocals.link(&jit);
    auto done = jit.branchTest32(CCallHelpers::Zero, rhsGPR);
    auto argument = jit.label();
    jit.countLeadingZeros32(rhsGPR, thirdGPR);
    jit.xor32(CCallHelpers::TrustedImm32(31), thirdGPR);
    jit.load64(CCallHelpers::BaseIndex(GPRInfo::callFrameRegister, thirdGPR, CCallHelpers::TimesEight, VirtualRegister(CallFrameSlot::callee).offsetInBytes()), resultGPR);
    slow.append(emitRelease(jit, resultGPR, scratchGPR, SpecBytecodeTop, DoNotHaveTagRegisters));
    jit.lshift32(CCallHelpers::TrustedImm32(1), thirdGPR, resultGPR);
    jit.branchSub32(CCallHelpers::NonZero, resultGPR, rhsGPR).linkTo(argument, &jit);
    done.link(&jit);
    jit.tagReturnAddress();
    jit.ret();
    slow.link(&jit);
    tailCall();
}
static void leaveThunk(VM& vm, CCallHelpers& jit)
{
    auto hasObject = jit.branchPtr(CCallHelpers::BelowOrEqual, CCallHelpers::AbsoluteAddress(&vm.pythonFrameKey), GPRInfo::callFrameRegister);
    Py::emitLeave(jit, [&] { hasObject.link(&jit), loadOperation(vm, jit, Operation::leave), emitTailCallOfOperation(vm, jit); });
}

// Optimized code calls these like the operation, with the cache in place of what is found there.
template<Operation operation, bool isForOptimizedCode = false> static void attributeThunk(VM& vm, CCallHelpers& jit)
{
    auto tailCall = [&] {
        loadOperation(vm, jit, operation);
        isForOptimizedCode ? jit.farJump(scratchGPR, HostFunctionPtrTag) : emitTailCallOfOperation(vm, jit);
    };
    if (isForOptimizedCode)
        jit.move(operation == Operation::putAttrAtSite ? thirdGPR : rhsGPR, entryGPR);
    operation == Operation::putAttrAtSite ? Py::emitPutAttr(jit, tailCall) : Py::emitGetAttr(jit, operation, tailCall);
}

const void* Py::attributeThunkFor(VM& vm, Operation operation)
{
    using enum Operation;
    return vm.getCTIStub(TRY_KEEPING(operation == getAttrAtSite ? thunk<attributeThunk<getAttrAtSite, true>> : operation == getMethodAtSite ? thunk<attributeThunk<getMethodAtSite, true>>
        : operation == getSuperAtSite ? thunk<attributeThunk<getSuperAtSite, true>> : operation == putAttrAtSite ? thunk<attributeThunk<putAttrAtSite, true>> : nullptr)).code().untaggedPtr();
}

struct JIT::Python {
    template<auto emit> void callThunk()
    {
        jit.store32(TrustedImm32(CallSiteIndex(jit.m_bytecodeIndex).bits()), highWordFor(CallFrameSlot::argumentCountIncludingThis));
        jit.nearCallThunk(CodeLocationLabel { jit.vm().getCTIStub(thunk<emit>).template retaggedCode<NoPtrTag>() });
    }
    void call(auto operation)
    {
        loadOperation(jit.vm(), jit, static_cast<Operation>(operation));
        callThunk<callOperationThunk>();
    }
    void slowIf(auto jump) { jit.addSlowCase(jump); }
    void jumpIf(auto jump, const auto& bytecode) { jit.addJump(jump, jit.jumpTarget(instruction, BoundLabel(bytecode.m_targetLabel))); }
    void jumpFromSlowIf(Jump jump, const auto& bytecode) { jit.emitJumpSlowToHot(jump, jit.jumpTarget(instruction, BoundLabel(bytecode.m_targetLabel))); }
    void loadOperands(const auto& bytecode)
    {
        jit.emitGetVirtualRegister(bytecode.m_lhs, lhsGPR);
        jit.emitGetVirtualRegister(bytecode.m_rhs, rhsGPR);
        if constexpr (requires { bytecode.m_third; })
            jit.emitGetVirtualRegister(bytecode.m_third, thirdGPR);
    }
    void loadInts(const auto& bytecode)
    {
        loadOperands(bytecode);
        slowIf(jit.isOperandConstantInt(bytecode.m_rhs) ? jit.branchIfNotInt32(lhsGPR) : jit.emitJumpIfNotInt(lhsGPR, rhsGPR, scratchGPR));
    }
    void finish(const auto& bytecode, GPRReg result = resultGPR)
    {
        jit.emitValueProfilingSite(bytecode, result);
        jit.emitPutVirtualRegister(bytecode.m_dst, result);
    }
    void finishInt(const auto& bytecode, GPRReg result = resultGPR)
    {
        jit.boxInt32(result, result);
        jit.emitPutVirtualRegister(bytecode.m_dst, result);
    }
    void loadList(IndexingType mask = IndexingShapeMask | CopyOnWrite)
    {
        jit.load8(Address(lhsGPR, JSCell::indexingTypeAndMiscOffset()), scratchGPR);
        jit.and32(TrustedImm32(mask), scratchGPR);
        slowIf(jit.branch32(NotEqual, scratchGPR, TrustedImm32(ContiguousShape)));
        jit.loadPtr(Address(lhsGPR, JSObject::butterflyOffset()), scratchGPR);
    }
    Jump branchOnList(RelationalCondition condition) { return jit.branch32(condition, Address(lhsGPR, JSCell::structureIDOffset()), TrustedImm32(jit.vm().pythonListStructure.bits())); }
    void barrier(GPRReg value)
    {
        auto notCell = jit.branchIfNotCell(value);
        jit.emitWriteBarrier(lhsGPR);
        notCell.link(&jit);
    }
    void retain(GPRReg value, SpeculatedType type = SpecHeapTop) { slowIf(Py::emitRetain(jit, value, countGPR, type)); }
    void release(GPRReg value) { slowIf(Py::emitRelease(jit, value, countGPR)); }
    // The reference might as well move.
    const JSInstruction* next() { return reinterpret_cast<const JSInstruction*>(reinterpret_cast<const uint8_t*>(instruction) + instruction->size()); }
    bool isReleasedNext(VirtualRegister reg) { return next()->is<OpPyRelease>() && next()->as<OpPyRelease>().m_value == reg; }
    void skipRelease(VirtualRegister reg) { isReleasedNext(reg) ? jit.addJump(jit.jump(), instruction->size() + next()->size()) : void(); }
    void store(GPRReg value, auto slot, bool moves, bool replaces = true, bool isItem = false)
    {
        slowIf(jit.branchTest8(isItem ? NonZero : Zero, lifeOf(lhsGPR), TrustedImm32(isItem ? Py::Life::isLent : CountsReferences)));
        if (replaces)
            jit.load64(slot, resultGPR);
        if (replaces && !moves) {
            auto isIgnored = Py::loadCount(jit, resultGPR, countGPR);
            slowIf(jit.branch32(Below, countGPR, TrustedImm32(2 * Py::Life::one)));
            isIgnored.link(&jit);
        }
        if (!moves)
            retain(value);
        if (replaces)
            release(resultGPR);
        jit.store64(value, slot);
    }
    bool needsNoReference(VirtualRegister value) { return isReleasedNext(value) || (value.isConstant() && !jit.isKnownCell(value)); }
    // The index goes to entryGPR.
    void checkIndex(const auto& bytecode, Address length)
    {
        jit.zeroExtend32ToWord(rhsGPR, entryGPR);
        if (jit.isOperandConstantInt(bytecode.m_rhs) && jit.getOperandConstantInt(bytecode.m_rhs) < 0)
            jit.add32(length, entryGPR);
        slowIf(jit.branch32(AboveOrEqual, entryGPR, length));
    }
    Address entryField(const auto& bytecode, ptrdiff_t offset) { return Address(GPRInfo::metadataTableRegister, jit.m_profiledCodeBlock->metadataTable()->offsetInMetadataTable(bytecode) + offset); }
    void checkFirstEntry(const auto& bytecode)
    {
        jit.emitGetVirtualRegister(bytecode.m_base, lhsGPR);
        slowIf(jit.branchIfNotCell(lhsGPR));
        jit.load32(Address(lhsGPR, JSCell::structureIDOffset()), scratchGPR);
        slowIf(jit.branch32(NotEqual, scratchGPR, entryField(bytecode, 0)));
    }

    void slow(const auto& bytecode) requires(requires { bytecode.m_function, bytecode.m_valueProfile; })
    {
        call(bytecode.m_function);
        finish(bytecode);
    }
    void generic(const auto& bytecode)
    {
        loadOperands(bytecode);
        slow(bytecode);
    }
    void fast(const OpPyBinary& bytecode) { generic(bytecode); }
    void fast(const OpPyTernary& bytecode) { generic(bytecode); }
    void fast(const OpPyProfile& bytecode)
    {
        jit.emitGetVirtualRegister(bytecode.m_lhs, resultGPR);
        finish(bytecode);
    }
#define INT_OPERATION(Opcode, ...) \
    void fast(const Opcode& bytecode) \
    { \
        loadInts(bytecode); \
        __VA_ARGS__; \
        finishInt(bytecode); \
    }
    INT_OPERATION(OpPyAdd, slowIf(jit.branchAdd32(Overflow, lhsGPR, rhsGPR, resultGPR)))
    INT_OPERATION(OpPySub, slowIf(jit.branchSub32(Overflow, lhsGPR, rhsGPR, resultGPR)))
    INT_OPERATION(OpPyMul, slowIf(jit.branchMul32(Overflow, lhsGPR, rhsGPR, resultGPR)))
    INT_OPERATION(OpPyBitand, jit.and32(lhsGPR, rhsGPR, resultGPR))
    INT_OPERATION(OpPyBitor, jit.or32(lhsGPR, rhsGPR, resultGPR))
    INT_OPERATION(OpPyBitxor, jit.xor32(lhsGPR, rhsGPR, resultGPR))
    INT_OPERATION(OpPyRshift, slowIf(jit.branch32(Above, rhsGPR, TrustedImm32(31))), jit.rshift32(lhsGPR, rhsGPR, resultGPR))
    INT_OPERATION(OpPyFloordiv, divide(false))
    INT_OPERATION(OpPyMod, divide(true))
#undef INT_OPERATION
    void divide(bool wantsRemainder)
    {
        slowIf(jit.branch32(LessThanOrEqual, rhsGPR, TrustedImm32(0)));
        slowIf(jit.branch32(LessThan, lhsGPR, TrustedImm32(0)));
#if CPU(X86_64)
        jit.move(lhsGPR, X86Registers::eax);
        jit.x86ConvertToDoubleWord32();
        jit.x86Div32(rhsGPR);
        jit.move(wantsRemainder ? X86Registers::edx : X86Registers::eax, resultGPR);
#else
        jit.div32(lhsGPR, rhsGPR, resultGPR);
        if (wantsRemainder)
            jit.multiplySub32(resultGPR, rhsGPR, lhsGPR, resultGPR);
#endif
    }

    void fast(const OpPyGetItem& bytecode)
    {
        if (jit.isKnownCell(bytecode.m_rhs))
            return generic(bytecode);
        loadOperands(bytecode);
        slowIf(jit.branchIfNotCell(lhsGPR));
        slowIf(jit.branchIfNotInt32(rhsGPR));
        auto isList = branchOnList(Equal);
        slowIf(jit.branchIfNotType(lhsGPR, PyTupleType));
        jit.addPtr(TrustedImm32(offsetOfTupleItems), lhsGPR, scratchGPR);
        auto isTuple = jit.jump();
        isList.link(&jit);
        jit.loadPtr(Address(lhsGPR, JSObject::butterflyOffset()), scratchGPR);
        isTuple.link(&jit);
        static_assert(offsetOfTupleLength - offsetOfTupleItems == Butterfly::offsetOfPublicLength());
        checkIndex(bytecode, Address(scratchGPR, Butterfly::offsetOfPublicLength()));
        jit.load64(BaseIndex(scratchGPR, entryGPR, TimesEight), resultGPR);
        slowIf(jit.branchIfEmpty(resultGPR));
        retain(resultGPR);
        finish(bytecode);
    }
    void fast(const OpPyPutItem& bytecode)
    {
        if (jit.isKnownCell(bytecode.m_rhs))
            return generic(bytecode);
        loadOperands(bytecode);
        slowIf(jit.branchIfNotCell(lhsGPR));
        slowIf(jit.branchIfNotInt32(rhsGPR));
        slowIf(branchOnList(NotEqual));
        jit.loadPtr(Address(lhsGPR, JSObject::butterflyOffset()), scratchGPR);
        checkIndex(bytecode, Address(scratchGPR, Butterfly::offsetOfPublicLength()));
        store(thirdGPR, BaseIndex(scratchGPR, entryGPR, TimesEight), needsNoReference(bytecode.m_third), true, true);
        barrier(thirdGPR);
        skipRelease(bytecode.m_third);
    }
    void fast(const OpPyUnpack& bytecode)
    {
        loadOperands(bytecode);
        slowIf(jit.branchIfNotCell(lhsGPR));
        slowIf(jit.branchIfNotType(lhsGPR, PyTupleType));
        slowIf(jit.branch32(NotEqual, Address(lhsGPR, offsetOfTupleLength), rhsGPR));
        if (!isReleasedNext(bytecode.m_lhs))
            retain(lhsGPR, SpecCell);
        finish(bytecode, lhsGPR);
        skipRelease(bytecode.m_lhs);
    }
    void fast(const OpPyGetGlobal& bytecode)
    {
        jit.emitGetVirtualRegister(bytecode.m_lhs, lhsGPR);
        jit.load64(Address(lhsGPR, Py::offsetOfGlobalValue), resultGPR);
        if (bytecode.m_lhs != bytecode.m_rhs) {
            auto found = jit.branchIfNotEmpty(resultGPR);
            slowIf(jit.branchTest64(NonZero, Address(lhsGPR, Py::GlobalCell::lazyImportOffset::get())));
            jit.load64(&Py::as<Py::GlobalCell>(jit.getConstantOperand(bytecode.m_rhs))->value, resultGPR);
            found.link(&jit);
        }
        slowIf(jit.branchIfEmpty(resultGPR));
        retain(resultGPR);
        finish(bytecode);
    }
    void fast(const OpPyPutGlobal& bytecode)
    {
        loadOperands(bytecode);
        slowIf(jit.branchTest64(Zero, Address(lhsGPR, Py::offsetOfGlobalValue)));
        jit.addPtr(TrustedImm32(Py::offsetOfGlobalIsConstant), lhsGPR, scratchGPR);
        slowIf(jit.branchIfInlineWatchpointSetIsStillValid(scratchGPR));
        slowIf(jit.branchTest64(NonZero, Address(lhsGPR, Py::offsetOfGlobalBindings)));
        auto isNoCell = jit.branchIfNotCell(rhsGPR);
        slowIf(jit.branchIfType(rhsGPR, PyLazyImportType));
        isNoCell.link(&jit);
        store(rhsGPR, Address(lhsGPR, Py::offsetOfGlobalValue), needsNoReference(bytecode.m_rhs));
        barrier(rhsGPR);
        skipRelease(bytecode.m_rhs);
    }
    void fast(const OpPyAppend& bytecode)
    {
        loadOperands(bytecode);
        loadList();
        jit.load32(Address(scratchGPR, Butterfly::offsetOfPublicLength()), entryGPR);
        slowIf(jit.branch32(AboveOrEqual, entryGPR, Address(scratchGPR, Butterfly::offsetOfVectorLength())));
        store(rhsGPR, BaseIndex(scratchGPR, entryGPR, TimesEight), needsNoReference(bytecode.m_rhs), false, true);
        jit.add32(TrustedImm32(1), Address(scratchGPR, Butterfly::offsetOfPublicLength()));
        barrier(rhsGPR);
        skipRelease(bytecode.m_rhs);
    }
    void fast(const OpPyKeywordCallee& bytecode)
    {
        jit.emitGetVirtualRegister(bytecode.m_lhs, lhsGPR);
        slowIf(jit.branchIfNotCell(lhsGPR));
        jit.emitLoadStructure(lhsGPR, scratchGPR);
        jit.load16(Address(scratchGPR, Structure::outOfLineTypeFlagsOffset()), scratchGPR);
        slowIf(jit.branchTest32(Zero, scratchGPR, TrustedImm32(IsPythonObject >> numberOfInlineBits)));
        finish(bytecode, lhsGPR);
    }

    void fast(const OpPyBuild& bytecode)
    {
        if (bytecode.m_function != static_cast<unsigned>(Operation::buildTuple) || !bytecode.m_argc || bytecode.m_argc > 8)
            return slow(bytecode);
        JumpList slowCases;
        jit.emitAllocateJSObjectWithKnownSize<JSFinalObject>(jit.vm(), resultGPR, TrustedImmPtr(jit.vm().pythonRuntime->tupleStructure), TrustedImmPtr(nullptr), lhsGPR, scratchGPR, slowCases,
            offsetOfTupleItems + (bytecode.m_argc + 1) * sizeof(JSValue), SlowAllocationResult::UndefinedBehavior);
        slowIf(slowCases);
        jit.storeTrustedValue(jsNumber(bytecode.m_argc), Address(resultGPR, offsetOfTupleLength));
        for (unsigned i = 0; i < bytecode.m_argc; ++i) {
            jit.load64(addressFor(bytecode.m_argv + i), lhsGPR);
            jit.store64(lhsGPR, Address(resultGPR, offsetOfTupleItems + i * sizeof(JSValue)));
        }
        jit.store64(TrustedImm32(0), Address(resultGPR, offsetOfTupleItems + bytecode.m_argc * sizeof(JSValue)));
        jit.mutatorFence(jit.vm());
        jit.emitPutVirtualRegister(bytecode.m_dst, resultGPR);
    }
    void slow(const OpPyBuild& bytecode)
    {
        jit.addPtr(TrustedImm32(bytecode.m_argv.offsetInBytes()), GPRInfo::callFrameRegister, lhsGPR);
        jit.move(TrustedImm32(bytecode.m_argc), rhsGPR);
        call(bytecode.m_function);
        jit.emitPutVirtualRegister(bytecode.m_dst, resultGPR);
    }

    void fast(const OpPyJcompare& bytecode)
    {
        loadInts(bytecode);
        constexpr RelationalCondition conditions[] = { Equal, LessThan, GreaterThan, NotEqual, Equal, LessThanOrEqual, GreaterThanOrEqual };
        jumpIf(jit.branch32(conditions[bytecode.m_mask >> 1 & 7], lhsGPR, rhsGPR), bytecode);
    }
    void fast(const OpPyJis& bytecode)
    {
        loadOperands(bytecode);
        auto isSame = jit.branch64(Equal, lhsGPR, rhsGPR);
        slowIf(jit.branchIfNotCell(rhsGPR));
        slowIf(jit.branchIfNotObject(rhsGPR));
        if (bytecode.m_mask & Py::JumpIfTrue)
            return jumpIf(isSame, bytecode);
        jumpIf(jit.jump(), bytecode);
        isSame.link(&jit);
    }
    void slow(const auto& bytecode) requires(requires { bytecode.m_mask; })
    {
        call(bytecode.m_function);
        jumpFromSlowIf(jit.branchTest32(bytecode.m_mask & Py::JumpIfTrue ? NonZero : Zero, resultGPR, TrustedImm32(1)), bytecode);
    }
    void fast(const auto& bytecode) requires(requires { bytecode.m_condition; })
    {
        jit.emitGetVirtualRegister(bytecode.m_condition, lhsGPR);
        slowIf(jit.branchTest64(NonZero, lhsGPR, TrustedImm32(~0xf)));
        jumpIf(jit.branchTest32(bytecode.opcodeID == op_py_jtrue ? NonZero : Zero, lhsGPR, TrustedImm32(1)), bytecode);
    }
    void slow(const auto& bytecode) requires(requires { bytecode.m_condition; })
    {
        auto isInt = jit.branchIfInt32(lhsGPR);
        call(Operation::toBool);
        jit.and32(TrustedImm32(1), resultGPR, lhsGPR);
        isInt.link(&jit);
        jumpFromSlowIf(jit.branchTest32(bytecode.opcodeID == op_py_jtrue ? NonZero : Zero, lhsGPR), bytecode);
    }

    void saw(const OpPyForIter& bytecode, Py::IterationKind kind) { jit.store8ToMetadata(TrustedImm32(1), bytecode, static_cast<size_t>(kind)); }
    void fast(const OpPyForIter& bytecode)
    {
        jit.emitGetVirtualRegister(bytecode.m_iterator, lhsGPR);
        jit.emitGetVirtualRegister(bytecode.m_index, rhsGPR);
        slowIf(jit.branchIfNotInt32(rhsGPR));
        auto notRange = jit.branchIfNotType(lhsGPR, PyRangeType);
        saw(bytecode, Py::IterationKind::Range);
        jumpIf(jit.branch64(Equal, Address(lhsGPR, Py::offsetOfRangeEnd), rhsGPR), bytecode);
        jit.move(rhsGPR, resultGPR);
        jit.load32(Address(lhsGPR, Py::offsetOfRangeStep), scratchGPR);
        jit.store32ToMetadata(scratchGPR, bytecode, OpPyForIter::Metadata::offsetOfLastStep());
        jit.add32(scratchGPR, rhsGPR);
        jit.boxInt32(rhsGPR, rhsGPR);
        auto isRange = jit.jump();
        notRange.link(&jit);
        auto isList = jit.branchIfNotType(lhsGPR, PyTupleType);
        saw(bytecode, Py::IterationKind::Tuple);
        jit.addPtr(TrustedImm32(offsetOfTupleItems), lhsGPR, scratchGPR);
        auto isTuple = jit.jump();
        isList.link(&jit);
        loadList();
        saw(bytecode, Py::IterationKind::List);
        isTuple.link(&jit);
        jit.zeroExtend32ToWord(rhsGPR, entryGPR);
        jumpIf(jit.branch32(AboveOrEqual, entryGPR, Address(scratchGPR, Butterfly::offsetOfPublicLength())), bytecode);
        jit.load64(BaseIndex(scratchGPR, entryGPR, TimesEight), resultGPR);
        slowIf(jit.branchIfEmpty(resultGPR));
        retain(resultGPR);
        jit.add64(TrustedImm32(1), rhsGPR);
        isRange.link(&jit);
        jit.emitPutVirtualRegister(bytecode.m_index, rhsGPR);
        finish(bytecode);
    }
    void slow(const OpPyForIter& bytecode)
    {
        auto notGenerator = jit.branchIfNotCell(rhsGPR);
        jit.store8ToMetadata(TrustedImm32(1), bytecode, OpPyForIter::Metadata::offsetOfSawGenerator());
        jumpFromSlowIf(jit.jump(), bytecode);
        notGenerator.link(&jit);
        saw(bytecode, Py::IterationKind::Iterator);
        callThunk<forIterThunk>();
        jumpFromSlowIf(jit.branchIfEmpty(resultGPR), bytecode);
        jit.emitGetVirtualRegister(bytecode.m_index, rhsGPR);
        auto notIndexed = jit.branchIfNotInt32(rhsGPR);
        jit.add64(TrustedImm32(1), addressFor(bytecode.m_index));
        notIndexed.link(&jit);
        finish(bytecode);
    }

    void fast(const OpPyGetAttr& bytecode)
    {
        checkFirstEntry(bytecode);
        jit.load32(entryField(bytecode, OBJECT_OFFSETOF(Entry, offset)), scratchGPR);
        slowIf(jit.branch32(LessThanOrEqual, scratchGPR, TrustedImm32(0)));
        jit.load64(BaseIndex(lhsGPR, scratchGPR, TimesOne), resultGPR);
        slowIf(jit.branchIfEmpty(resultGPR));
        retain(resultGPR);
        jit.setFastPathResumePoint();
        finish(bytecode);
    }
    void fast(const OpPyGetMethod& bytecode)
    {
        checkFirstEntry(bytecode);
        jit.loadPtr(entryField(bytecode, OBJECT_OFFSETOF(Entry, cell)), scratchGPR);
        jit.load64(Address(scratchGPR, Py::offsetOfGlobalValue), resultGPR);
        slowIf(jit.branchIfEmpty(resultGPR));
        retain(resultGPR);
        jit.setFastPathResumePoint();
        finish(bytecode);
    }
    void fast(const OpPyGetSuper& bytecode)
    {
        jit.emitGetVirtualRegister(bytecode.m_base, lhsGPR);
        jit.emitGetVirtualRegister(bytecode.m_type, thirdGPR);
        callWithCache<attributeThunk<Operation::getSuperAtSite>>(bytecode);
        finish(bytecode);
    }
    void fast(const OpPyPutAttr& bytecode)
    {
        jit.emitGetVirtualRegister(bytecode.m_value, rhsGPR);
        checkFirstEntry(bytecode);
        jit.load32(entryField(bytecode, OBJECT_OFFSETOF(Entry, offset)), scratchGPR);
        slowIf(jit.branch32(LessThanOrEqual, scratchGPR, TrustedImm32(0)));
        store(rhsGPR, BaseIndex(lhsGPR, scratchGPR, TimesOne), needsNoReference(bytecode.m_value));
        jit.load32(entryField(bytecode, OBJECT_OFFSETOF(Entry, newStructureID)), scratchGPR);
        auto isReplace = jit.branchTest32(Zero, scratchGPR);
        jit.store32(scratchGPR, Address(lhsGPR, JSCell::structureIDOffset()));
        isReplace.link(&jit);
        jit.emitWriteBarrier(lhsGPR);
        skipRelease(bytecode.m_value);
    }
    template<auto emit> void callWithCache(const auto& bytecode)
    {
        jit.materializePointerIntoMetadata(bytecode, 0, entryGPR);
        callThunk<emit>();
    }
    void slow(const OpPyGetAttr& bytecode) { callWithCache<attributeThunk<Operation::getAttrAtSite>>(bytecode); }
    void slow(const OpPyGetMethod& bytecode) { callWithCache<attributeThunk<Operation::getMethodAtSite>>(bytecode); }
    void slow(const OpPyGetSuper&) { }
    void slow(const OpPyPutAttr& bytecode) { callWithCache<attributeThunk<Operation::putAttrAtSite>>(bytecode); }

    void fast(const OpPyPoll&) { slowIf(jit.branchPtr(Above, AbsoluteAddress(&jit.vm().pythonStackLimit), GPRInfo::callFrameRegister)); }
    void slow(const OpPyPoll&) { call(Operation::poll); }

    void fast(const OpPyCopy& bytecode)
    {
        jit.emitGetVirtualRegister(bytecode.m_src, lhsGPR);
        jit.emitPutVirtualRegister(bytecode.m_dst, lhsGPR);
        retain(lhsGPR, SpecBytecodeTop);
    }
    void fast(const OpPyGetField& bytecode)
    {
        jit.emitGetVirtualRegister(bytecode.m_base, lhsGPR);
        jit.load64(Address(lhsGPR, sizeof(Py::PyObject) + bytecode.m_index * sizeof(JSValue)), lhsGPR);
        finish(bytecode, lhsGPR);
        retain(lhsGPR, SpecBytecodeTop);
    }
    void fast(const OpPyOwn& bytecode)
    {
        JumpList done;
        if (bytecode.m_bit)
            done.append(jit.branchTest32(NonZero, lowWordFor(CallFrameSlot::firstArgument), TrustedImm32(bytecode.m_bit)));
        jit.emitGetVirtualRegister(bytecode.m_value, lhsGPR);
        retain(lhsGPR);
        done.link(&jit);
    }
    void slow(const OpPyCopy&) { call(Operation::retain); }
    void slow(const OpPyGetField&) { call(Operation::retain); }
    void slow(const OpPyOwn&) { call(Operation::retain); }
    void fast(const OpPyStore& bytecode)
    {
        jit.emitGetVirtualRegister(bytecode.m_dst, lhsGPR);
        jit.emitGetVirtualRegister(bytecode.m_src, rhsGPR);
        jit.emitPutVirtualRegister(bytecode.m_dst, rhsGPR);
        release(lhsGPR);
    }
    void fast(const OpPyRelease& bytecode)
    {
        jit.emitGetVirtualRegister(bytecode.m_value, lhsGPR);
        release(lhsGPR);
    }
    void fast(const OpPyUnbind& bytecode)
    {
        jit.emitGetVirtualRegister(bytecode.m_callee, rhsGPR);
        auto done = Py::branchIfTakesThis(jit, jit.vm(), rhsGPR, scratchGPR);
        jit.emitGetVirtualRegister(bytecode.m_thisValue, lhsGPR);
        jit.storeTrustedValue(jsUndefined(), addressFor(bytecode.m_thisValue));
        release(lhsGPR);
        done.link(&jit);
    }
    void slow(const OpPyStore&) { call(Operation::letGo); }
    void slow(const OpPyRelease&) { call(Operation::letGo); }
    void slow(const OpPyUnbind&) { call(Operation::letGo); }
    void fast(const OpPyJcounts& bytecode)
    {
        jit.emitGetVirtualRegister(bytecode.m_condition, lhsGPR);
        auto notCell = jit.branchIfNotCell(lhsGPR);
        jumpIf(jit.branchIfObject(lhsGPR), bytecode);
        notCell.link(&jit);
    }
    void fast(const OpPyLeave& bytecode)
    {
        if (!bytecode.m_kept)
            return slowIf(jit.branchPtr(CCallHelpers::BelowOrEqual, AbsoluteAddress(&jit.vm().pythonFrameKey), GPRInfo::callFrameRegister));
        slow(bytecode);
    }
    void slow(const OpPyLeave& bytecode)
    {
        jit.move(TrustedImm32(bytecode.m_count), lhsGPR);
        jit.load32(lowWordFor(CallFrameSlot::firstArgument), rhsGPR);
        jit.and32(TrustedImm32(bytecode.m_kept), rhsGPR);
        if (bytecode.m_owned)
            jit.or32(TrustedImm32(bytecode.m_owned), rhsGPR);
        if (bytecode.m_count)
            jit.move(TrustedImm32(Py::vmRegister().offset() - bytecode.m_spared.offset()), thirdGPR);
        callThunk<leaveThunk>();
    }
    void fast(const OpPyPutField& bytecode)
    {
        jit.emitGetVirtualRegister(bytecode.m_base, lhsGPR);
        jit.emitGetVirtualRegister(bytecode.m_value, thirdGPR);
        store(thirdGPR, Address(lhsGPR, sizeof(Py::PyObject) + bytecode.m_index * sizeof(JSValue)), true);
        barrier(thirdGPR);
    }
    void slow(const OpPyPutField& bytecode)
    {
        jit.move(TrustedImm32(bytecode.m_index), rhsGPR);
        call(Operation::putField);
    }

    void emit(bool isSlow)
    {
        switch (instruction->opcodeID()) {
#define CASE(Opcode) case Opcode::opcodeID: return isSlow ? slow(instruction->as<Opcode>()) : fast(instruction->as<Opcode>());
        FOR_EACH_PY_BINARY_OPCODE(CASE) CASE(OpPyTernary) CASE(OpPyPutItem) CASE(OpPyBuild) CASE(OpPyJcompare) CASE(OpPyJis) CASE(OpPyJtrue) CASE(OpPyJfalse) CASE(OpPyForIter)
        CASE(OpPyGetAttr) CASE(OpPyGetMethod) CASE(OpPyGetSuper) CASE(OpPyPutAttr) CASE(OpPyPoll) FOR_EACH_PY_COUNTING_OPCODE(CASE)
#undef CASE
        default:
            RELEASE_ASSERT_NOT_REACHED();
        }
    }

    JIT& jit;
    const JSInstruction* instruction;
};

void JIT::emitPythonInstruction(const JSInstruction* instruction, bool isSlow) { Python { *this, instruction }.emit(isSlow); }

void JIT::emitPythonPrologueSlowCase()
{
    SetForScope bytecodeIndex(m_bytecodeIndex, BytecodeIndex(0));
    Python { *this, nullptr }.call(Operation::enter);
}

CCallHelpers::JumpList AssemblyHelpers::branchIfPythonArgumentsAreNotBound(UnlinkedCodeBlock* codeBlock)
{
    unsigned count = codeBlock->numParameters();
    bool isMarked = codeBlock->pythonArgumentCountIncludingThis() != count;
    JumpList result(branch32(NotEqual, lowWordFor(CallFrameSlot::argumentCountIncludingThis), TrustedImm32(count + 2 * isMarked)));
    if (isMarked || count > 4)
        result.append(branchTest64(isMarked ? NonZero : Zero, addressFor(virtualRegisterForArgumentIncludingThis(count - !isMarked))));
    return result;
}

} // namespace JSC

#endif // ENABLE(JIT)
