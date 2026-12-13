#include "config.h"
#include "PyStaticAnalysis.h"

#if ENABLE(AOT)

#include "AOTDataBehindCode.h"
#include "AirCode.h"
#include "AirStackSlot.h"
#include "AllowMacroScratchRegisterUsage.h"
#include "B3ArgumentRegValue.h"
#include "B3BasicBlockInlines.h"
#include "B3BlockWorklist.h"
#include "B3CompilationReport.h"
#include "B3FixSSA.h"
#include "B3Generate.h"
#include "B3RelocatableValue.h"
#include "B3SwitchValue.h"
#include "B3VariableValue.h"
#include "PyDFG.h"
#include "UnlinkedFunctionCodeBlock.h"
#include <queue>
#include <wtf/NumberOfCores.h>
#include <wtf/SegmentedVector.h>

namespace JSC::Py::Static {

using namespace B3;
using Jit = CCallHelpers;
using Address = Jit::Address;
using Imm32 = Jit::TrustedImm32;
using Imm64 = Jit::TrustedImm64;
using CacheEntry = PyAttributeCache::Entry;
using Params = StackmapGenerationParams;

constexpr GPRReg lhsGPR = GPRInfo::argumentGPR0, rhsGPR = GPRInfo::argumentGPR1, thirdGPR = GPRInfo::argumentGPR2, scratchGPR = GPRInfo::argumentGPR3, vmGPR = GPRInfo::argumentGPR4, entryGPR = GPRInfo::argumentGPR5;
constexpr GPRReg cachesGPR = GPRInfo::metadataTableRegister, constantsGPR = GPRInfo::jitDataRegister, framePointer = GPRInfo::callFrameRegister, stackPointer = Jit::stackPointerRegister;
// The site is the offset of the instruction, then the operation or the number of arguments in a byte. The stubs that preserve registers talk through the two others.
#if CPU(X86_64)
constexpr GPRReg siteGPR = X86Registers::eax, leafGPR = X86Registers::r10;
constexpr FPRReg leafFPR = X86Registers::xmm14;
#else
constexpr GPRReg siteGPR = ARM64Registers::x8, leafGPR = ARM64Registers::x9;
constexpr FPRReg leafFPR = ARM64Registers::q30;
#endif
constexpr int32_t offsetOfFields = sizeof(PyObject), offsetOfTupleItems = sizeof(PyTuple), offsetOfLength = Butterfly::offsetOfPublicLength();
static constexpr int32_t offsetOf(Word word, unsigned index = 0) { return OBJECT_OFFSETOF(VM, pythonWords) + (static_cast<unsigned>(word) + index) * sizeof(void*); }
constexpr int32_t offsetOfFrameKey = OBJECT_OFFSETOF(VM, pythonFrameKey), offsetOfLife = JSCell::typeInfoFlagsOffset();
constexpr unsigned firstArgumentWord = CallFrameSlot::thisArgument - CallerFrameAndPC::sizeInRegisters, minArgumentArea = (firstArgumentWord + guaranteedArgumentCountIncludingThis) * sizeof(Register);
static Address calleeSlot(VirtualRegister slot) { return Address(stackPointer, slot.offsetInBytes() - prologueStackPointerDelta()); }
static void loadVM(Jit& jit, GPRReg result) { jit.loadPtr(Jit::addressFor(vmRegister()), result); }
static AssemblerPolicy assemblerPolicy() { return AssemblerPolicy::forImage(CPUFeatureSet::buildTarget()); }

static void emitMutatorFence(Jit& jit)
{
    TRY_VOID(!isX86());
    loadVM(jit, leafGPR);
    auto done = jit.branchTest8(Jit::Zero, Address(leafGPR, VM::offsetOfHeapMutatorShouldBeFenced()));
    jit.storeFence();
    done.link(&jit);
}

#define FOR_EACH_STUB(macro) \
    macro(viaMethodForm) macro(operation) macro(forIter) macro(release) macro(leave) macro(call) macro(callPrepared) macro(getAttr) macro(getSuper) macro(putAttr) macro(getItem) macro(setItem) macro(isTrue) macro(createThis) macro(exit) macro(slowEntry) \
    macro(barrier) macro(retain) macro(allocate) macro(boxFloat) macro(boxInt) macro(unboxFloat) macro(unboxLong) macro(decodeFloat)
enum class Stub : uint8_t {
#define DECLARE(name) name,
    FOR_EACH_STUB(DECLARE)
#undef DECLARE
};

struct Stubs {
    Stubs()
    {
#define EMIT(name) labels.append(jit.align()), name();
        FOR_EACH_STUB(EMIT)
#undef EMIT
        AOT::ImageLinkBuffer buffer(jit, LinkBuffer::Profile::Thunk);

        buffer.finalize(false, "Python stubs"_s);
        offsets = labels.map([&](auto label) { return buffer.linkBuffer().offsetOf(label); });
        code = { Vector<uint8_t>(buffer.bytes()), *recorder.link(buffer, nullptr) };
    }

    void jumpTo(Stub stub) { jit.jump().linkTo(labels[static_cast<int>(stub)], &jit); }
    void jumpTo(Word word) { jit.farJump(Address(vmGPR, offsetOf(word)), JSEntryPtrTag); }
    void splitSite()
    {
        jit.and32(Imm32(0xff), siteGPR, scratchGPR);
        jit.urshift32(Imm32(8), siteGPR);
        jit.store32(siteGPR, Jit::highWordFor(CallFrameSlot::argumentCountIncludingThis));
    }
    void loadType(GPRReg object, GPRReg result)
    {
        loadVM(jit, vmGPR);
        jit.load32(Address(object, JSCell::structureIDOffset()), result);
        jit.addPtr(Address(vmGPR, offsetOf(Word::StructureBase)), result);
        jit.loadPtr(Address(result, Structure::pythonTypeOffset()), result);
    }
    // All the code of a method that is called as a function.
    void viaMethodForm()
    {
        auto argument = [](GPRReg index, int offset) { return Jit::BaseIndex(framePointer, index, Jit::TimesEight, (CallFrameSlot::thisArgument + offset) * sizeof(Register)); };
        jit.emitFunctionPrologue();
        auto start = jit.label();
        jit.loadPtr(Jit::addressFor(CallFrameSlot::codeBlock), vmGPR);
        jit.loadPtr(Address(vmGPR, CodeBlock::offsetOfVM()), vmGPR);
        jit.load32(Jit::lowWordFor(CallFrameSlot::argumentCountIncludingThis), rhsGPR);
        jit.sub32(Imm32(1), rhsGPR);
        Jit::JumpList slow(jit.branch32(Jit::Equal, rhsGPR, Imm32(1)));
        slow.append(jit.branchPtr(Jit::Above, Address(vmGPR, VM::offsetOfSoftStackLimit()), framePointer));
        Jit::JumpList hasSelf(jit.branchTest64(Jit::NonZero, argument(rhsGPR, 0)));
        jit.loadPtr(argument(rhsGPR, -1), thirdGPR);
        hasSelf.append(jit.branchTestPtr(Jit::Zero, thirdGPR));
        jit.load32(Address(thirdGPR, offsetOfFields), thirdGPR);
        jit.add32(Imm32(3), thirdGPR);
        slow.append(jit.branch32(Jit::Equal, rhsGPR, thirdGPR));
        hasSelf.link(&jit);
        jit.loadPtr(Jit::addressFor(CallFrameSlot::callee), lhsGPR);
        jit.loadPtr(Address(lhsGPR, PyFunction::methodFormIfMadeOffset::get()), scratchGPR);
        Jit::JumpList prepare(jit.branchTestPtr(Jit::Zero, scratchGPR));
        jit.loadPtr(Address(scratchGPR, JSFunction::offsetOfExecutableOrRareData()), thirdGPR);
        slow.append(jit.branchTestPtr(Jit::NonZero, thirdGPR, Imm32(JSFunction::rareDataTag)));
        jit.loadPtr(Address(thirdGPR, ExecutableBase::offsetOfJITCodeWithArityCheckFor(CodeSpecializationKind::CodeForCall)), entryGPR);
        prepare.append(jit.branchTestPtr(Jit::Zero, entryGPR));
        jit.load32(Jit::lowWordFor(CallFrameSlot::firstArgument), siteGPR);
        slow.append(jit.branchTest32(Jit::Signed, siteGPR));
        auto isBorrowed = jit.branchTest32(Jit::Zero, siteGPR, Imm32(Ownership::Callee));
        slow.append(jit.branch8(Jit::AboveOrEqual, Address(scratchGPR, offsetOfLife), Imm32(Life::full)));
        slow.append(emitRelease(jit, lhsGPR, leafGPR, SpecCell));
        emitRetain(jit, scratchGPR, leafGPR, SpecCell).link(&jit);
        jit.or32(Imm32(2 * Ownership::Callee), siteGPR);
        isBorrowed.link(&jit);
        jit.and32(Imm32(Ownership::bitOfArgument(0)), siteGPR, leafGPR);
        jit.urshift32(Imm32(1), leafGPR);
        jit.or32(leafGPR, siteGPR);
        jit.urshift32(Imm32(1), siteGPR);
        jit.and32(Imm32(Ownership::All), siteGPR);
        jit.store32(siteGPR, Jit::lowWordFor(CallFrameSlot::firstArgument));
        jit.loadPtr(Address(thirdGPR, FunctionExecutable::offsetOfCodeBlockForCall()), thirdGPR);
        jit.storePtr(thirdGPR, Jit::addressFor(CallFrameSlot::codeBlock));
        jit.storePtr(scratchGPR, Jit::addressFor(CallFrameSlot::callee));
        jit.store32(rhsGPR, Jit::lowWordFor(CallFrameSlot::argumentCountIncludingThis));
        jit.move(Imm32(2), thirdGPR);
        jit.load64(argument(thirdGPR, 0), lhsGPR);
        jit.store64(lhsGPR, argument(thirdGPR, -2));
        auto loop = jit.label();
        jit.load64(argument(thirdGPR, 1), lhsGPR);
        jit.store64(lhsGPR, argument(thirdGPR, 0));
        jit.add32(Imm32(1), thirdGPR);
        jit.branch32(Jit::Below, thirdGPR, rhsGPR).linkTo(loop, &jit);
        jit.emitFunctionEpilogueWithEmptyFrame();
        jit.farJump(entryGPR, JSEntryPtrTag);
        prepare.link(&jit);
        jit.call(Address(vmGPR, offsetOf(Word::PrepareMethodForm)), HostFunctionPtrTag);
        jit.jump().linkTo(start, &jit);
        slow.link(&jit);
        jit.emitFunctionEpilogueWithEmptyFrame();
        jumpTo(Word::SlowEntry);
    }
    void operation(bool resultMayBeEmpty = false)
    {
        splitSite();
        loadVM(jit, vmGPR);
        callFromLeaf();
        finishOperation(resultMayBeEmpty);
    }
    void loadOperation()
    {
        jit.storePtr(framePointer, Address(vmGPR, OBJECT_OFFSETOF(VM, topCallFrame)));
        jit.loadPtr(Address(vmGPR, OBJECT_OFFSETOF(VM, pythonOperations)), entryGPR);
        jit.loadPtr(Jit::BaseIndex(entryGPR, scratchGPR, Jit::TimesEight), entryGPR);
    }
    void callFromLeaf()
    {
        loadOperation();
#if CPU(X86_64)
        jit.push(vmGPR);
        jit.call(entryGPR, HostFunctionPtrTag);
        jit.pop(vmGPR);
#else
        jit.pushPair(vmGPR, Jit::linkRegister);
        jit.call(entryGPR, HostFunctionPtrTag);
        jit.popPair(vmGPR, Jit::linkRegister);
#endif
    }
    void finishOperation(bool resultMayBeEmpty = false)
    {
        auto wasHandedOver = jit.branchPtr(Jit::NotEqual, Jit::addressFor(vmRegister()), vmGPR);
        auto failed = resultMayBeEmpty ? jit.branchTestPtr(Jit::NonZero, Address(vmGPR, VM::exceptionOffset())) : jit.branchIfEmpty(GPRInfo::returnValueGPR);
        jit.ret();
        wasHandedOver.link(&jit);
        jumpTo(Word::Complete);
        failed.link(&jit);
        jit.addPtr(Imm32(isX86() * sizeof(void*)), stackPointer);
        jumpTo(Word::Throw);
    }
    void forIter() { operation(true); }
    void release()
    {
        auto slow = emitRelease(jit, lhsGPR, leafGPR);
        jit.ret();
        slow.link(&jit);
        jumpTo(Stub::operation);
    }
    void leave()
    {
        loadVM(jit, vmGPR);
        jit.branchPtr(Jit::BelowOrEqual, Address(vmGPR, offsetOfFrameKey), framePointer).linkTo(labels[static_cast<int>(Stub::operation)], &jit);
        emitLeave(jit, [&] { jumpTo(Stub::operation); });
    }
    void call()
    {
        splitSite();
        jit.store64(scratchGPR, calleeSlot(CallFrameSlot::argumentCountIncludingThis));
        preparedCall = jit.label();
        jit.store64(lhsGPR, calleeSlot(CallFrameSlot::callee));
        Jit::JumpList notObject(jit.branchIfNotCell(lhsGPR)), slow;
        Jit::JumpList notFunction(jit.branchIfNotType(lhsGPR, PyCallableType));
        jit.loadPtr(Address(lhsGPR, JSFunction::offsetOfExecutableOrRareData()), rhsGPR);
        auto hasRareData = jit.branchTestPtr(Jit::NonZero, rhsGPR, Imm32(JSFunction::rareDataTag));
        auto hasExecutable = jit.label();
        jit.loadPtr(Address(rhsGPR, ExecutableBase::offsetOfJITCodeWithArityCheckFor(CodeSpecializationKind::CodeForCall)), thirdGPR);
        auto isNative = jit.branchIfNotType(rhsGPR, FunctionExecutableType);
        notFunction.append(jit.branchTestPtr(Jit::Zero, thirdGPR));
        jit.loadPtr(Address(rhsGPR, FunctionExecutable::offsetOfCodeBlockForCall()), rhsGPR);
        jit.storePtr(rhsGPR, calleeSlot(CallFrameSlot::codeBlock));
        jit.farJump(thirdGPR, JSEntryPtrTag);
        isNative.link(&jit);
        jit.farJump(thirdGPR, JSEntryPtrTag);
        hasRareData.link(&jit);
        jit.loadPtr(Address(rhsGPR, FunctionRareData::offsetOfExecutable() - JSFunction::rareDataTag), rhsGPR);
        jit.jump().linkTo(hasExecutable, &jit);
        // The rest has a frame like a native function, which keeps the arguments.
        notFunction.link(&jit);
        notObject.append(jit.branchIfNotObject(lhsGPR));
        loadVM(jit, vmGPR);
        jit.emitFunctionPrologue();
        jit.load32(Jit::lowWordFor(CallFrameSlot::argumentCountIncludingThis), scratchGPR);
        jit.lshift32(scratchGPR, Imm32(4), thirdGPR);
        jit.add32(Imm32(roundUpToMultipleOf<stackAlignmentBytes()>(minArgumentArea - vmRegister().offsetInBytes())), thirdGPR);
        jit.subPtr(framePointer, thirdGPR, rhsGPR);
        jit.move(rhsGPR, stackPointer);
        jit.storePtr(Jit::TrustedImmPtr(nullptr), Jit::addressFor(CallFrameSlot::codeBlock));
        jit.storePtr(vmGPR, Jit::addressFor(vmRegister()));
        slow.append(jit.branchIfType(lhsGPR, PyCallableType));
        slow.append(jit.branchIfNotType(lhsGPR, JSTypeRange { PyStandInType, LastPythonType }));
        loadType(lhsGPR, rhsGPR);
        jit.loadPtr(Address(rhsGPR, offsetOfTypeCallCell), rhsGPR);
        slow.append(jit.branchTestPtr(Jit::Zero, rhsGPR));
        jit.load64(Address(rhsGPR, offsetOfGlobalValue), rhsGPR);
        slow.append(jit.branchIfEmpty(rhsGPR));
        slow.append(jit.branchIfNotCell(rhsGPR));
        slow.append(jit.branchIfNotType(rhsGPR, PyCallableType));
        auto isCounted = jit.branchTest8(Jit::NonZero, Address(rhsGPR, offsetOfLife), Imm32(CountsReferences));
        slow.append(jit.branch32(Jit::NotEqual, Address(rhsGPR, JSCell::structureIDOffset()), (jit.load32(Address(vmGPR, OBJECT_OFFSETOF(VM, pythonFormStructures) + sizeof(StructureID)), thirdGPR), thirdGPR)));
        jit.store64(lhsGPR, Jit::addressFor(CallFrameSlot::thisArgument));
        jit.load32(Jit::lowWordFor(CallFrameSlot::firstArgument), thirdGPR);
        jit.and32(Imm32(~Ownership::This), thirdGPR);
        jit.and32(Imm32(Ownership::Callee), thirdGPR, scratchGPR);
        jit.getEffectiveAddress(Jit::BaseIndex(thirdGPR, scratchGPR, Jit::TimesFour), thirdGPR);
        jit.store32(thirdGPR, Jit::lowWordFor(CallFrameSlot::firstArgument));
        jit.emitFunctionEpilogue();
        jit.untagReturnAddress();
        jit.move(rhsGPR, lhsGPR);
        jit.jump().linkTo(preparedCall, &jit);
        isCounted.link(&jit);
        slow.append(jit.branch32(Jit::NotEqual, Address(rhsGPR, JSCell::structureIDOffset()), (jit.load32(Address(vmGPR, OBJECT_OFFSETOF(VM, pythonFormStructures)), thirdGPR), thirdGPR)));
        slow.append(emitRetain(jit, rhsGPR, leafGPR, SpecCell));
        jit.store64(scratchGPR, Jit::calleeFrameSlot(CallFrameSlot::argumentCountIncludingThis));
        auto loop = jit.label();
        jit.load64(Jit::BaseIndex(framePointer, scratchGPR, Jit::TimesEight, (CallFrameSlot::thisArgument - 1) * sizeof(Register)), thirdGPR);
        jit.store64(thirdGPR, Jit::BaseIndex(stackPointer, scratchGPR, Jit::TimesEight, (firstArgumentWord - 1) * sizeof(Register)));
        jit.branchSub32(Jit::NonZero, Imm32(1), scratchGPR).linkTo(loop, &jit);
        jit.store64(lhsGPR, Jit::calleeFrameSlot(CallFrameSlot::thisArgument));
        jit.store32(Imm32(Ownership::Callee), Jit::calleeFrameSlot(CallFrameSlot::firstArgument));
        jit.move(rhsGPR, lhsGPR);
        recorder.call({ AOT::SymbolSpace::Stub, static_cast<uint32_t>(Stub::callPrepared) });
        loadVM(jit, vmGPR);
        auto done = jit.branchTest32(Jit::Zero, Jit::lowWordFor(CallFrameSlot::firstArgument));
        jit.move(GPRInfo::returnValueGPR, lhsGPR);
        jit.move(Imm32(static_cast<int>(F::didCallInstance)), scratchGPR);
        auto releases = jit.jump();
        slow.link(&jit);
        jit.move(framePointer, lhsGPR);
        jit.move(Imm32(static_cast<int>(F::callSlowly)), scratchGPR);
        releases.link(&jit);
        loadOperation();
        jit.call(entryGPR, HostFunctionPtrTag);
        auto failed = jit.branchIfEmpty(GPRInfo::returnValueGPR);
        done.link(&jit);
        jit.emitFunctionEpilogue();
        jit.ret();
        failed.link(&jit);
        loadVM(jit, vmGPR);
        jumpTo(Word::Throw);
        notObject.link(&jit);
        jit.lshift32(Imm32(8), siteGPR);
        jit.or32(Imm32(static_cast<int>(F::raiseNotCallable)), siteGPR);
        jit.addPtr(Imm32(calleeSlot(VirtualRegister(0)).offset), stackPointer, rhsGPR);
        jumpTo(Stub::operation);
    }
    void callPrepared() { labels.last() = preparedCall; }
    // In place of the operation, calls the method form in a field of the cell in entryGPR.
    void callMethodOrOperation(Jit::JumpList slow, AttributeCell::Kind kind, unsigned countIncludingThis, bool ignoresResult)
    {
        slow.append(jit.branchTestPtr(Jit::Zero, entryGPR));
        slow.append(jit.branch8(Jit::NotEqual, Address(entryGPR, OBJECT_OFFSETOF(AttributeCell, kind)), Imm32(kind)));
        jit.loadPtr(Address(entryGPR, kind == AttributeCell::Value ? AttributeCell::valueOffset::get() : AttributeCell::targetOffset::get()), entryGPR);
        jit.loadPtr(Address(entryGPR, JSFunction::offsetOfExecutableOrRareData()), vmGPR);
        slow.append(jit.branchTestPtr(Jit::NonZero, vmGPR, Imm32(JSFunction::rareDataTag)));
        jit.loadPtr(Address(vmGPR, ExecutableBase::offsetOfJITCodeWithArityCheckFor(CodeSpecializationKind::CodeForCall)), leafGPR);
        slow.append(jit.branchTestPtr(Jit::Zero, leafGPR));
        jit.loadPtr(Address(vmGPR, FunctionExecutable::offsetOfCodeBlockForCall()), vmGPR);
        slow.append(jit.branch32(Jit::NotEqual, Address(vmGPR, CodeBlock::offsetOfNumParameters()), Imm32(countIncludingThis + 1)));
        slow.append(emitRetain(jit, entryGPR, scratchGPR, SpecCell));
        splitSite();
        jit.storePtr(vmGPR, calleeSlot(CallFrameSlot::codeBlock));
        jit.storePtr(entryGPR, calleeSlot(CallFrameSlot::callee));
        jit.store64(Imm64(JSValue::encode(jsNumber(Ownership::Callee))), calleeSlot(CallFrameSlot::firstArgument));
        jit.store64(Imm32(countIncludingThis + 1), calleeSlot(CallFrameSlot::argumentCountIncludingThis));
        for (unsigned i = 0; i < countIncludingThis; ++i)
            jit.store64(GPRInfo::toArgumentRegister(i), calleeSlot(virtualRegisterForArgumentIncludingThis(i + !!i)));
        Address returnAddress(stackPointer, minArgumentArea - sizeof(Register));
        jit.preserveReturnAddressAfterCall(scratchGPR);
        jit.storePtr(scratchGPR, returnAddress);
        jit.call(leafGPR, JSEntryPtrTag);
        jit.loadPtr(returnAddress, scratchGPR);
        jit.restoreReturnAddressBeforeReturn(scratchGPR);
        loadVM(jit, vmGPR);
        if (ignoresResult) {
            auto done = jit.branchIfNotCell(GPRInfo::returnValueGPR);
            jit.move(GPRInfo::returnValueGPR, lhsGPR);
            jit.move(Imm32(static_cast<int>(F::letGo)), scratchGPR);
            callFromLeaf();
            done.link(&jit);
        }
        finishOperation();
        slow.link(&jit);
        jumpTo(Stub::operation);
    }
    void getAttr()
    {
        emitGetAttr(jit, F::getAttrAtSite, [&] {
            jit.move(rhsGPR, entryGPR);
            callMethodOrOperation({ }, AttributeCell::Accessor, 1, false);
        });
    }
    void getSuper() { emitGetAttr(jit, F::getSuperAtSite, [&] { jumpTo(Stub::operation); }); }
    void putAttr()
    {
        emitPutAttr(jit, [&] {
            Jit::JumpList slow(jit.branchTestPtr(Jit::Zero, entryGPR));
            slow.append(jit.branchTest32(Jit::NonZero, scratchGPR));
            jit.loadPtr(Address(entryGPR, OBJECT_OFFSETOF(CacheEntry, cell)), entryGPR);
            callMethodOrOperation(slow, AttributeCell::Accessor, 2, true);
        });
    }
    void getItem(ptrdiff_t offsetOfCell = PyType::getItemCellOffset::get(), unsigned countIncludingThis = 2)
    {
        Jit::JumpList slow(jit.branchIfNotCell(lhsGPR));
        slow.append(jit.branchIfNotType(lhsGPR, PyInstanceType));
        loadType(lhsGPR, entryGPR);
        jit.loadPtr(Address(entryGPR, offsetOfCell), entryGPR);
        callMethodOrOperation(slow, AttributeCell::Value, countIncludingThis, countIncludingThis == 3);
    }
    void setItem() { getItem(PyType::setItemCellOffset::get(), 3); }
    void isTrue()
    {
        auto answer = [&](auto count) {
            jit.test32(Jit::NonZero, count, Imm32(-1), GPRInfo::returnValueGPR);
            jit.ret();
        };
        auto notInt = jit.branchIfNotInt32(lhsGPR);
        answer(lhsGPR);
        notInt.link(&jit);
        Jit::JumpList slow(jit.branchIfNotCell(lhsGPR));
        auto forType = [&](JSType type, const auto& emit) {
            auto next = jit.branchIfNotType(lhsGPR, type);
            emit();
            next.link(&jit);
        };
        forType(PyInstanceType, [&] {
            loadType(lhsGPR, rhsGPR);
            for (ptrdiff_t slot : { OBJECT_OFFSETOF(PyType, nb_bool), OBJECT_OFFSETOF(PyType, mp_length), OBJECT_OFFSETOF(PyType, sq_length) })
                slow.append(jit.branchTestPtr(Jit::NonZero, Address(rhsGPR, slot)));
            answer(Address(lhsGPR, JSCell::structureIDOffset()));
        });
        forType(StringType, [&] {
            jit.loadPtr(Address(lhsGPR, JSString::offsetOfValue()), rhsGPR);
            slow.append(jit.branchIfRopeStringImpl(rhsGPR));
            answer(Address(rhsGPR, StringImpl::lengthMemoryOffset()));
        });
        forType(ArrayType, [&] {
            loadVM(jit, rhsGPR);
            jit.load32(Address(rhsGPR, OBJECT_OFFSETOF(VM, pythonListStructure)), rhsGPR);
            slow.append(jit.branch32(Jit::NotEqual, rhsGPR, Address(lhsGPR, JSCell::structureIDOffset())));
            jit.loadPtr(Address(lhsGPR, JSObject::butterflyOffset()), rhsGPR);
            answer(Address(rhsGPR, offsetOfLength));
        });
        forType(PyTupleType, [&] { answer(Address(lhsGPR, offsetOfFields)); });
        forType(PyDictType, [&] { answer(Address(lhsGPR, OBJECT_OFFSETOF(PyDict, used))); });
        slow.link(&jit);
        jumpTo(Stub::operation);
    }
    void createThis()
    {
        constexpr ptrdiff_t profile = FunctionRareData::offsetOfObjectAllocationProfile() - JSFunction::rareDataTag;
        jit.loadPtr(Address(lhsGPR, JSFunction::offsetOfExecutableOrRareData()), scratchGPR);
        Jit::JumpList slow(jit.branchTestPtr(Jit::Zero, scratchGPR, Imm32(JSFunction::rareDataTag)));
        jit.loadPtr(Address(scratchGPR, profile + ObjectAllocationProfileWithPrototype::offsetOfAllocator()), rhsGPR);
        jit.loadPtr(Address(scratchGPR, profile + ObjectAllocationProfileWithPrototype::offsetOfStructure()), thirdGPR);
        jit.emitAllocateJSObject(entryGPR, JITAllocator::variable(), rhsGPR, thirdGPR, Jit::TrustedImmPtr(nullptr), scratchGPR, slow, Jit::SlowAllocationResult::UndefinedBehavior);
        jit.load8(Address(thirdGPR, Structure::inlineCapacityOffset()), scratchGPR);
        jit.emitInitializeInlineStorage(entryGPR, scratchGPR);
        emitMutatorFence(jit);
        jit.move(entryGPR, GPRInfo::returnValueGPR);
        jit.ret();
        slow.link(&jit);
        jumpTo(Stub::operation);
    }
    void exit()
    {
        splitSite();
        loadVM(jit, vmGPR);
        jit.store64(Imm32(0), Jit::addressFor(vmRegister()));
        jumpTo(Word::Reload);
    }
    // The site is the number of parameters, negative if they are not simple. scratchGPR is the end of the frame.
    void slowEntry()
    {
        Address argumentCount = Jit::lowWordFor(CallFrameSlot::argumentCountIncludingThis);
        auto setUpFrame = [&] {
            jit.move(scratchGPR, stackPointer);
            jit.emitSaveCalleeSavesFor(&RegisterAtOffsetList::llintBaselineCalleeSaveRegisters());
            jit.emitMaterializeTagCheckRegisters();
        };
        Jit::JumpList slow(jit.branchPtr(Jit::Above, Address(vmGPR, VM::offsetOfSoftStackLimit()), scratchGPR));
        jit.load32(argumentCount, rhsGPR);
        jit.and32(Imm32(INT_MAX), siteGPR, thirdGPR);
        Jit::JumpList bind(jit.branch32(Jit::AboveOrEqual, rhsGPR, thirdGPR));
        slow.append(jit.branch32(Jit::Above, thirdGPR, Imm32(guaranteedArgumentCountIncludingThis)));
#if CPU(X86_64)
        jit.loadPtr(Address(framePointer, CallFrame::returnPCOffset()), lhsGPR);
        jit.sub64(Address(vmGPR, offsetOf(Word::CodeStart)), lhsGPR);
#else
        jit.loadPtr(Address(vmGPR, offsetOf(Word::CodeStart)), lhsGPR);
        jit.subPtr(Jit::linkRegister, lhsGPR, lhsGPR);
#endif
        slow.append(jit.branchPtr(Jit::AboveOrEqual, lhsGPR, Address(vmGPR, offsetOf(Word::CodeSize))));
        bind.append(jit.branchTest32(Jit::Signed, siteGPR));
        bind.append(jit.branchTest64(Jit::Zero, Jit::BaseIndex(framePointer, rhsGPR, Jit::TimesEight, (CallFrameSlot::thisArgument - 1) * sizeof(Register))));
        bind.append(jit.branchPtr(Jit::Above, Address(vmGPR, OBJECT_OFFSETOF(VM, pythonStackLimit)), framePointer));
        jit.loadPtr(Jit::addressFor(CallFrameSlot::callee), lhsGPR);
        jit.loadPtr(Address(lhsGPR, PyCallee::functionOffset::get()), lhsGPR);
        jit.loadPtr(Address(lhsGPR, PyFunction::defaultsOffset::get()), lhsGPR);
        bind.append(jit.branchTestPtr(Jit::Zero, lhsGPR));
        jit.load32(Address(lhsGPR, offsetOfFields), thirdGPR);
        jit.add32(rhsGPR, thirdGPR);
        bind.append(jit.branchSub32(Jit::Signed, siteGPR, thirdGPR));
        auto loop = jit.label();
        jit.load64(Jit::BaseIndex(lhsGPR, thirdGPR, Jit::TimesEight, offsetOfTupleItems), leafGPR);
        auto notCell = jit.branchIfNotCell(leafGPR, DoNotHaveTagRegisters);
        bind.append(jit.branchTest8(Jit::NonZero, Address(leafGPR, offsetOfLife), Imm32(CountsReferences)));
        notCell.link(&jit);
        jit.store64(leafGPR, Jit::BaseIndex(framePointer, rhsGPR, Jit::TimesEight, CallFrameSlot::thisArgument * sizeof(Register)));
        jit.add32(Imm32(1), thirdGPR);
        jit.add32(Imm32(1), rhsGPR);
        jit.branch32(Jit::Below, rhsGPR, siteGPR).linkTo(loop, &jit);
        jit.store32(rhsGPR, argumentCount);
        setUpFrame();
        jit.farJump(entryGPR, NoPtrTag);
        bind.link(&jit);
        setUpFrame();
        jit.storePtr(vmGPR, Jit::addressFor(vmRegister()));
        jit.move(entryGPR, constantsGPR);
        jit.move(Imm32(static_cast<int>(F::enterFrame)), siteGPR);
        recorder.call({ AOT::SymbolSpace::Stub, static_cast<uint32_t>(Stub::operation) });
        jit.farJump(constantsGPR, NoPtrTag);
        slow.link(&jit);
        jit.emitFunctionEpilogueWithEmptyFrame();
        jumpTo(Word::SlowEntry);
    }

    void tailCall(Word function)
    {
        RegisterSet saved = RegisterSet::registersToSaveForCCall(RegisterSet::allScalarRegisters());
        saved.remove(leafGPR);
        loadVM(jit, jit.scratchRegister());
        jit.storePtr(framePointer, Address(jit.scratchRegister(), OBJECT_OFFSETOF(VM, topCallFrame)));
        jit.loadPtr(Address(jit.scratchRegister(), offsetOf(function)), jit.scratchRegister());
        jit.emitFunctionPrologue();
        jit.subPtr(Imm32(roundUpToMultipleOf<stackAlignmentBytes()>(saved.numberOfSetRegisters() * sizeof(void*))), stackPointer);
        int32_t offset = 0;
        saved.forEach([&](JSC::Reg reg) { jit.storeReg(reg, Address(stackPointer, offset++ * sizeof(void*))); });
        jit.move(leafGPR, GPRInfo::argumentGPR0);
        jit.moveDouble(leafFPR, FPRInfo::argumentFPR0);
        jit.call(jit.scratchRegister(), HostFunctionPtrTag);
        jit.move(GPRInfo::returnValueGPR, leafGPR);
        offset = 0;
        saved.forEach([&](JSC::Reg reg) { jit.loadReg(Address(stackPointer, offset++ * sizeof(void*)), reg); });
        jit.emitFunctionEpilogue();
        jit.ret();
    }
    void popAndReturn()
    {
        jit.popToRestore(lhsGPR);
        jit.ret();
    }
    void fail()
    {
        jit.move64ToDouble(GPRInfo::numberTagRegister, leafFPR);
        popAndReturn();
    }
    Jit::Jump branchIfLarge(GPRReg magnitude, uint64_t bias)
    {
        jit.add64(Imm64(bias - firstLargeFloat), magnitude);
        return jit.branch64(Jit::Below, magnitude, Imm64(largeFloatCount));
    }
    Jit::Jump branchIfNotInt52(GPRReg value)
    {
        jit.rshift64(value, Imm32(51), lhsGPR);
        jit.add64(Imm32(1), lhsGPR);
        return jit.branch64(Jit::Above, lhsGPR, Imm32(1));
    }
    void barrier()
    {
        jit.memoryFence();
        auto isNeeded = jit.barrierBranchWithoutFence(leafGPR, true);
        jit.ret();
        isNeeded.link(&jit);
        tailCall(Word::WriteBarrier);
    }
    void retain()
    {
        jit.pushToSave(lhsGPR);
        auto slow = emitRetain(jit, leafGPR, lhsGPR);
        popAndReturn();
        slow.link(&jit);
        jit.popToRestore(lhsGPR);
        tailCall(Word::Retain);
    }
    void allocate()
    {
        Jit::JumpList failed;
        jit.emitAllocateWithNonNullAllocator(lhsGPR, JITAllocator::variable(), leafGPR, rhsGPR, failed);
        failed.link(&jit);
        jit.ret();
    }
    void boxFloat()
    {
        jit.pushToSave(lhsGPR);
        jit.moveDoubleTo64(leafFPR, leafGPR);
        jit.and64(Imm64(~signBit), leafGPR, lhsGPR);
        auto notSmall = jit.branch64(Jit::AboveOrEqual, lhsGPR, Imm64(std::bit_cast<uint64_t>(static_cast<double>(firstOddMagnitude))));
        jit.roundTowardZeroDouble(leafFPR, Jit::fpTempRegister);
        auto hasFraction = jit.branchDouble(Jit::DoubleNotEqualAndOrdered, leafFPR, Jit::fpTempRegister);
        jit.xor64(lhsGPR, leafGPR);
        jit.move64ToDouble(lhsGPR, leafFPR);
        jit.truncateDoubleToInt64(leafFPR, lhsGPR);
        jit.add64(lhsGPR, leafGPR);
        jit.add64(Imm64(JSValue::IntegralFloatBase), leafGPR);
        hasFraction.link(&jit);
        auto isPlain = jit.label();
        jit.sub64(GPRInfo::numberTagRegister, leafGPR);
        popAndReturn();
        notSmall.link(&jit);
        branchIfLarge(lhsGPR, 0).linkTo(isPlain, &jit);
        jit.popToRestore(lhsGPR);
        tailCall(Word::BoxFloat);
    }
    void boxInt()
    {
        jit.pushToSave(lhsGPR);
        jit.signExtend32To64(leafGPR, lhsGPR);
        auto notSmall = jit.branch64(Jit::NotEqual, leafGPR, lhsGPR);
        jit.zeroExtend32ToWord(leafGPR, leafGPR);
        jit.or64(GPRInfo::numberTagRegister, leafGPR);
        popAndReturn();
        notSmall.link(&jit);
        auto isLarge = branchIfNotInt52(leafGPR);
        jit.convertInt64ToDouble(leafGPR, leafFPR);
        jit.boxDouble(leafFPR, leafGPR);
        popAndReturn();
        isLarge.link(&jit);
        jit.popToRestore(lhsGPR);
        tailCall(Word::BoxInt);
    }
    // These take the bits of a double. The first two answer NaN if the type is another.
    void unboxFloat()
    {
        jit.pushToSave(lhsGPR);
        jit.and64(Imm64(~signBit), leafGPR, lhsGPR);
        jit.sub64(Imm64(JSValue::IntegralFloatBase), lhsGPR);
        auto notSmall = jit.branch64(Jit::AboveOrEqual, lhsGPR, Imm64(firstOddMagnitude));
        jit.convertInt64ToDouble(lhsGPR, leafFPR);
        jit.moveDoubleTo64(leafFPR, lhsGPR);
        jit.and64(Imm64(signBit), leafGPR);
        jit.or64(lhsGPR, leafGPR);
        auto isPlain = jit.label();
        jit.move64ToDouble(leafGPR, leafFPR);
        popAndReturn();
        notSmall.link(&jit);
        branchIfLarge(lhsGPR, JSValue::IntegralFloatBase).linkTo(isPlain, &jit);
        fail();
    }
    void unboxLong()
    {
        jit.pushToSave(lhsGPR);
        jit.move64ToDouble(leafGPR, leafFPR);
        jit.truncateDoubleToInt64(leafFPR, lhsGPR);
        jit.convertInt64ToDouble(lhsGPR, leafFPR);
        Jit::JumpList failed(branchIfNotInt52(lhsGPR));
        jit.moveDoubleTo64(leafFPR, lhsGPR);
        failed.append(jit.branch64(Jit::NotEqual, lhsGPR, leafGPR));
        popAndReturn();
        failed.link(&jit);
        fail();
    }
    void decodeFloat()
    {
        jit.move64ToDouble(leafGPR, leafFPR);
        jit.decodeBoxedNaN(leafGPR, leafFPR);
        jit.ret();
    }

    AOT::ImageAssembler jit;
    AOT::RelocationRecorder recorder { jit, assemblerPolicy() };
    Vector<Jit::Label> labels;
    Jit::Label preparedCall;
    Vector<uint32_t> offsets;
    AOT::RelocatableCode code;
};

enum Kind : uint8_t { Unknown, Int, Long, Wide, Real, Range, Bool }; // Integers of up to 32, 52 and 64 bits.
static bool isInteger(Kind kind) { return kind >= Int && kind <= Wide; }
static bool fitsIn(Kind kind, Kind wanted) { return kind == wanted || (isInteger(kind) && isInteger(wanted) && kind < wanted); }
using Context = Vector<std::pair<Reg, Kind>, 8>; // Sorted.
using SteadyStates = UncheckedKeyHashMap<int, Vector<Context>>; // By the start of the loop.

struct Compiled {
    StaticFunction header;
    Vector<StaticFunction::Entry> entries;
    AOT::RelocatableCode code;
    Vector<uint8_t> lines;
};

// Emits a version of an instruction for each likely combination of types, the likeliest first. No value stays in a register across a call.
class Generator final : public AOT::DataBehindCode {
public:
    Generator(const Function& function, const SteadyStates* steadyStates)
        : m_function(function)
        , m_given(steadyStates)
        , m_proc(policy())
        , m_points(function.code.size() * 2)
        , m_variables(FillWith { }, function.registerCount() * 3, nullptr)
    {
        RegisterSet pinned { RegisterSet::vmCalleeSaveRegisters(), RegisterSet::macroClobberedGPRs(), RegisterSet::macroClobberedFPRs(), leafGPR };
        pinned.add(leafFPR, IgnoreVectors);
        pinned.filter(m_proc.code().mutableRegs());
        pinned.forEach([&](JSC::Reg reg) { m_proc.pinRegister(reg); });
        m_proc.addStackSlot(function.localCount * sizeof(Register))->setOffsetFromFP(-static_cast<intptr_t>(function.localCount * sizeof(Register)));
        BasicBlock* root = m_block = m_proc.addBlock();
        m_frame = make(FramePointer);
        m_caches = root->appendNew<ArgumentRegValue>(m_proc, Origin(), cachesGPR);
        m_constants = root->appendNew<ArgumentRegValue>(m_proc, Origin(), constantsGPR);
        make(EntrySwitch);
        for (m_index = 0; m_index < std::ssize(function.code); ++m_index) {
            if ((m_index && current().opcode != op_catch) || !current().isWarm)
                continue;
            m_entries.append(current().offset);
            root->appendSuccessor(m_block = m_proc.addBlock());
            m_versionIsRare = m_index;
            jumpTo(m_index + !!m_index, m_index ? 0.01 : 1);
        }
        while (!m_queue.empty()) {
            Edge& edge = m_edges[-m_queue.top().second];
            m_queue.pop();
            resolve(edge);
        }
    }

    // The versions of the start of a loop that are likely to come back to themselves.
    SteadyStates steadyStates()
    {
        SteadyStates result;
        std::ranges::stable_sort(m_backEdges, std::greater { }, &Edge::weight);
        for (Edge* edge : m_backEdges) {
            auto& versions = m_points[edge->point].versions;
            auto& target = *std::ranges::find(versions, edge->block->successorBlock(0), &Version::block);
            BlockWorklist worklist;
            for (worklist.push(target.block); BasicBlock* block = worklist.pop();) {
                for (auto& successor : block->successors()) {
                    if (!successor.isRare() && !std::ranges::contains(versions, successor.block(), &Version::block))
                        worklist.push(successor.block());
                }
            }
            if (auto* found = worklist.saw(edge->block) && !target.context.isEmpty() ? &result.add(edge->point / 2, Vector<Context>()).iterator->value : nullptr; found && found->size() < 2)
                found->appendIfNotContains(target.context);
        }
        return result;
    }

    std::optional<Compiled> compile()
    {
        Vector<Jit::Label> labels(m_entries.size());
        m_proc.setNumEntrypoints(m_entries.size());
        for (unsigned i = 0; i < m_entries.size(); ++i)
            m_proc.code().setPrologueForEntrypoint(i, createSharedTask<Air::PrologueGeneratorFunction>([&, i](Jit&, Air::Code&, Air::GenerationContext&) { labels[i] = emitPrologue(!i); }));
        m_proc.setNeedsUsedRegisters(false);
        m_proc.setNeedsPCToOriginMap();
        m_proc.resetReachability();
        fixSSA(m_proc);
        prepareForGeneration(m_proc);
        TRY(!m_proc.report().failure);
        generate(m_proc, m_jit);
        for (auto& label : labels)
            label = emitEntryFromInterpreter(label);
        emitSlowEntry(labels[0]);
        AOT::ImageLinkBuffer buffer(m_jit, LinkBuffer::Profile::Baseline);
        buffer.finalize(false, "Python function"_s);
        fillJumpTables(m_proc, buffer);
        auto relocations = m_recorder.link(buffer, nullptr);
        RELEASE_ASSERT(relocations && !m_proc.calleeSaveRegisterAtOffsetList().registerCount() && !buffer.linkBuffer().offsetOf(m_proc.code().entrypointLabel(0)));
        Vector<uint8_t> lines;
        const Instruction* last = &m_function.code[0];
        for (unsigned start = 0; auto& [label, origin] : m_proc.pcToOriginMap().ranges()) {
            if (auto* instruction = origin ? &m_function.code[origin.instructionNumber()] : last; instruction->line != last->line)
                appendVarint(lines, buffer.linkBuffer().offsetOf(label) - start), start = buffer.linkBuffer().offsetOf(label), appendSignedVarint(lines, instruction->offset - std::exchange(last, instruction)->offset);
        }
        return Compiled { { m_function.hash, m_proc.frameSize(), static_cast<uint32_t>(labels.size()) },
            { labels.size(), [&](size_t i) { return StaticFunction::Entry { m_entries[i], buffer.linkBuffer().offsetOf(labels[i]) }; } }, { Vector<uint8_t>(buffer.bytes()), WTF::move(*relocations) }, WTF::move(lines) };
    }

private:
    struct Entry {
        Reg reg;
        Kind kind { Unknown };
        uint8_t bits { 0 };
        bool isDirty { false }; // Not in the frame.
        int node { 0 };
        int lazyUntil { 0 };
        Value* boxed { nullptr };
        Value* raw { nullptr };
    };
    using State = Vector<Entry, 8>;
    struct Edge {
        int point; // Before or after an instruction.
        double weight;
        bool isBackward;
        bool isRare;
        BasicBlock* block;
        State state;
    };
    struct Version {
        Context context;
        BasicBlock* block;
        double weight;
    };
    struct Point {
        double maxWeight { 0 };
        Vector<Version, 1> versions;
    };
    enum Space : uint32_t { ConstantSpace = 1, JumpTableSpace };
    enum Memory : unsigned { Heap, Settings, Counts, FirstSlot };

    Policy policy()
    {
        Policy policy;
        policy.selection.extendsInstructionSelection = policy.optimization.foldsImpliedComparisons = policy.optimization.sinksValues = policy.optimization.placesConstantsByFrequency = true;
        policy.air.layout.mergesIdenticalBlocks = policy.air.peepholes.hoistsCommonMoves = policy.air.peepholes.emitsShufflesInPairOrder = policy.air.peepholes.reusesConditionFlags = true;
        policy.air.registers.usesSecondPreferredRegister = policy.air.registers.hintsTwoAddressOperands = true;
        policy.air.layout.placesRareBlocksInGaps = policy.air.layout.makesGapsForRareBlocks = policy.air.layout.placesRareBlocksAfterGuards = true;
        policy.upstream.duplicatesTails = false;
        policy.addressing = { true, true, ConstantSpace, JumpTableSpace, this, [](uint64_t bits) -> std::optional<PinnedConstant> {
            TRY(bits == static_cast<uint64_t>(JSValue::NumberTag) || bits == static_cast<uint64_t>(JSValue::NotCellMask));
            return PinnedConstant { bits & JSValue::OtherTag ? GPRInfo::notCellMaskRegister : GPRInfo::numberTagRegister };
        } };
        policy.targetFeatures = assemblerPolicy().features;
        return policy;
    }
    Value* lower(Procedure& procedure, InsertionSet& insertionSet, size_t index, const RelocatableValue& value) final
    {
        Value* start = value.symbol().space == ConstantSpace ? insertConstantsAddress(procedure, insertionSet, index, value.origin(), value.symbol().index) : insertJumpTableAddress(procedure, insertionSet, index, value.origin(), value.symbol().index);
        return value.addend() ? insertionSet.insert<Value>(index, Add, value.origin(), start, insertionSet.insertIntConstant(index, start, value.addend())) : start;
    }

    void loadCodeBlock()
    {
        m_jit.loadPtr(Jit::addressFor(CallFrameSlot::codeBlock), rhsGPR);
        m_jit.loadPtr(Address(rhsGPR, CodeBlock::offsetOfVM()), vmGPR);
    }
    Jit::Label emitEntryFromInterpreter(Jit::Label target)
    {
        auto entry = m_jit.label();
        m_jit.addPtr(Imm32(-m_proc.frameSize()), framePointer, stackPointer);
        loadCodeBlock();
        m_jit.jump().linkTo(target, &m_jit);
        return entry;
    }
    Jit::Label emitPrologue(bool isMain)
    {
        AllowMacroScratchRegisterUsage allowScratch(m_jit);
        if (unsigned count = m_function.parameterCount; isMain) {
            m_jit.emitFunctionPrologue();
            loadCodeBlock();
            m_jit.addPtr(Imm32(-m_proc.frameSize()), framePointer, scratchGPR);
            m_slowEntry.append(m_jit.branch32(Jit::NotEqual, Jit::lowWordFor(CallFrameSlot::argumentCountIncludingThis), Imm32(count + 2 * m_function.needsBinding)));
            if (m_function.needsBinding || count > 4)
                m_slowEntry.append(m_jit.branchTest64(m_function.needsBinding ? Jit::NonZero : Jit::Zero, Jit::addressFor(virtualRegisterForArgumentIncludingThis(count - !m_function.needsBinding))));
            m_slowEntry.append(m_jit.branchPtr(Jit::Above, Address(vmGPR, OBJECT_OFFSETOF(VM, pythonStackLimit)), framePointer));
            m_slowEntry.append(m_jit.branchPtr(Jit::Above, Address(vmGPR, VM::offsetOfSoftStackLimit()), scratchGPR));
            m_jit.move(scratchGPR, stackPointer);
            m_jit.emitSaveCalleeSavesFor(&RegisterAtOffsetList::llintBaselineCalleeSaveRegisters());
            m_jit.move(Imm64(JSValue::NumberTag), GPRInfo::numberTagRegister);
            m_jit.add64(Imm32(JSValue::OtherTag), GPRInfo::numberTagRegister, GPRInfo::notCellMaskRegister);
        }
        auto entry = m_jit.label();
        m_jit.storePtr(vmGPR, Jit::addressFor(vmRegister()));
        m_jit.loadPtr(Address(rhsGPR, CodeBlock::offsetOfConstantsVectorBuffer()), constantsGPR);
        if (m_usesCaches) {
            m_jit.loadPtr(Address(rhsGPR, CodeBlock::offsetOfMetadataTable()), cachesGPR);
            m_jit.addPtr(Imm32(m_function.cachesOffset), cachesGPR);
        }
        return entry;
    }
    void emitSlowEntry(Jit::Label entry)
    {
        m_slowEntry.link(&m_jit);
        m_jit.move(Imm32(m_function.parameterCount | m_function.needsBinding << 31), siteGPR);
        linkAddress(m_jit, entryGPR, Box<Jit::Label>::create(entry));
        m_recorder.jump(symbolOf(Stub::slowEntry));
    }

    // Values

    const Instruction& current() { return m_function.code[m_index]; }
    Value* make(B3::Opcode opcode, auto... children) { return m_block->appendNew<Value>(m_proc, opcode, Origin::ofInstruction(m_index), children...); }
    Value* make(B3::Opcode opcode, Value* left, std::integral auto right) { return make(opcode, left, opcode == Shl || opcode == SShr || opcode == ZShr ? int32(right) : m_block->appendIntConstant(m_proc, left, right)); }
    Value* word(uint64_t bits) { return m_block->appendIntConstant(m_proc, Origin(), Int64, bits); }
    Value* int32(int32_t value) { return m_block->appendIntConstant(m_proc, Origin(), Int32, value); }
    Value* real(double value) { return m_block->appendNew<ConstDoubleValue>(m_proc, Origin(), value); }
    Value* load(Value* base, int32_t offset, B3::Type type = Int64, unsigned memory = Heap) { return m_block->appendNew<MemoryValue>(m_proc, Load, type, Origin::ofInstruction(m_index), base, offset, HeapRange(memory)); }
    Value* loadSmall(B3::Opcode opcode, Value* base, int32_t offset) { return m_block->appendNew<MemoryValue>(m_proc, opcode, Origin::ofInstruction(m_index), base, offset, HeapRange(Heap)); }
    Value* loadSize(Value* base, int32_t offset) { return make(ZExt32, load(base, offset, Int32)); }
    void store(Value* value, Value* base, int32_t offset, unsigned memory = Heap) { m_block->appendNew<MemoryValue>(m_proc, Store, Origin::ofInstruction(m_index), value, base, offset, HeapRange(memory)); }
    Value* vmValue() { return load(m_frame, vmRegister().offsetInBytes(), Int64, Settings); }
    Value* fromVM(int32_t offset) { return load(vmValue(), offset, Int64, Settings); }
    Value* isZero(Value* value) { return make(Equal, value, 0); }
    Value* isInt32(Value* value) { return make(AboveEqual, value, JSValue::NumberTag); }
    Value* isNotCell(Value* value) { return make(NotEqual, make(BitAnd, value, JSValue::NotCellMask), 0); }
    Value* typeOf(Value* cell) { return loadSmall(Load8Z, cell, JSCell::typeInfoTypeOffset()); }
    Value* isType(Value* cell, JSType type) { return make(Equal, typeOf(cell), static_cast<int>(type)); }
    Value* isList(Value* cell) { return make(Equal, load(cell, JSCell::structureIDOffset(), Int32), load(vmValue(), OBJECT_OFFSETOF(VM, pythonListStructure), Int32, Settings)); }
    Value* butterflyOf(Value* object) { return load(object, JSObject::butterflyOffset()); }
    Value* item(Value* storage, Value* index) { return make(Add, storage, make(Shl, index, 3)); }
    Value* unboxInt(Value* value) { return make(SExt32, make(Trunc, value)); }
    Value* fitsInBits(Value* value, unsigned bits) { return make(Equal, value, make(SShr, make(Shl, value, 64 - bits), 64 - bits)); }
    Value* get(Variable* variable) { return m_block->appendNew<VariableValue>(m_proc, B3::Get, Origin(), variable); }
    void set(Variable* variable, Value* value) { m_block->appendNew<VariableValue>(m_proc, B3::Set, Origin::ofInstruction(m_index), variable, value); }

    BasicBlock* newBlock() { return m_proc.addBlock(std::pow(10, std::min<int>(current().loopDepth, 4)) * (m_isRare ? 0.01 : 1)); }
    void jump(BasicBlock* target)
    {
        make(Jump);
        m_block->setSuccessors(target);
    }
    // Goes on where the condition does not hold.
    BasicBlock* branchOff(Value* condition, FrequencyClass frequency = FrequencyClass::Normal, BasicBlock* target = nullptr)
    {
        make(Branch, condition);
        BasicBlock* next = newBlock();
        std::exchange(m_block, next)->setSuccessors({ target = target ?: newBlock(), frequency }, next);
        return target;
    }
    // `emit` does not come back.
    void when(Value* condition, const auto& emit, FrequencyClass frequency = FrequencyClass::Normal)
    {
        BasicBlock* taken = branchOff(condition, frequency);
        SetForScope block(m_block, taken);
        SetForScope state(m_state, m_state);
        SetForScope isRare(m_isRare, m_isRare || frequency == FrequencyClass::Rare);
        emit();
    }
    Value* either(Value* condition, const auto& ifTrue, const auto& ifFalse)
    {
        Variable* result = m_proc.addVariable(Int64);
        BasicBlock* done = newBlock();
        when(condition, [&] { set(result, ifTrue()), jump(done); });
        SetForScope state(m_state, m_state);
        set(result, ifFalse());
        jump(done);
        m_block = done;
        return get(result);
    }
    BasicBlock* slowBlock() { return m_slow = m_slow ?: newBlock(); }
    void slowIf(Value* condition) { branchOff(condition, FrequencyClass::Rare, slowBlock()); }
    void require(Value* condition) { slowIf(isZero(condition)); }
    void exitIf(Value* condition) { when(condition, [&] { exitAt(m_index); }, FrequencyClass::Rare); }

    static AOT::CodeSymbol symbolOf(Stub stub) { return { AOT::SymbolSpace::Stub, static_cast<uint32_t>(stub) }; }
    PatchpointValue* patchpoint(B3::Type type, Effects effects, std::initializer_list<Value*> children, auto generate)
    {
        auto* result = m_block->appendNew<PatchpointValue>(m_proc, type, Origin::ofInstruction(m_index));
        result->effects = effects;
        for (Value* child : children)
            result->appendSomeRegister(child);
        result->setGenerator([=](Jit& jit, const Params& params) {
            AllowMacroScratchRegisterUsage allowScratch(jit);
            generate(jit, params);
        });
        return result;
    }
    static void later(Jit& jit, const Params& params, Jit::Jump from, auto generate)
    {
        params.addLatePath([=, done = jit.label()](Jit& jit) {
            AllowMacroScratchRegisterUsage allowScratch(jit);
            from.link(&jit);
            generate(jit);
            jit.jump().linkTo(done, &jit);
        });
    }
    // `generate` gets the label of the failure, which late paths can use.
    PatchpointValue* attempt(B3::Type type, std::initializer_list<Value*> children, BasicBlock* failure, auto generate)
    {
        PatchpointValue* result = patchpoint(type, Effects::none(), children, [=](Jit& jit, const Params& params) {
            generate(jit, params, params.successorLabels()[1]);
            if (!params.fallsThroughToSuccessor(0))
                params.addLatePath([from = jit.jump(), to = params.successorLabels()[0]](Jit& jit) { from.linkTo(*to, &jit); });
        });
        result->effects.terminal = true;
        if (type != Void)
            result->resultConstraints = { ValueRep::SomeEarlyRegister };
        BasicBlock* next = newBlock();
        std::exchange(m_block, next)->setSuccessors(next, { failure, FrequencyClass::Rare });
        return result;
    }

    // Without a block for the failure, the value is known to be a float.
    Value* unboxFloat(Value* value, BasicBlock* failure = nullptr, bool takesInts = false)
    {
        auto generate = [=, this](Jit& jit, const Params& params, Box<Jit::Label> failed = nullptr) {
            auto [result, boxed] = std::pair { params[0].fpr(), params[1].gpr() };
            jit.add64(GPRInfo::numberTagRegister, boxed, leafGPR);
            jit.move64ToDouble(leafGPR, result);
            if (failed && !takesInts)
                jit.roundTowardZeroDouble(result, leafFPR);
            later(jit, params, failed && !takesInts ? jit.branchDouble(Jit::DoubleEqualOrUnordered, result, leafFPR) : jit.branchIfNaN(result), [=, this](Jit& jit) {
                Jit::JumpList isInt;
                if (takesInts) {
                    jit.convertInt32ToDouble(boxed, result);
                    isInt.append(jit.branchIfInt32(boxed));
                }
                m_recorder.call(symbolOf(failed ? Stub::unboxFloat : Stub::decodeFloat));
                if (failed)
                    jit.branchIfNaN(leafFPR).linkTo(*failed, &jit);
                jit.moveDouble(leafFPR, result);
                isInt.link(&jit);
            });
        };
        return failure ? attempt(Double, { value }, failure, generate) : patchpoint(Double, Effects::none(), { value }, generate);
    }
    Value* unboxLong(Value* value, BasicBlock* failure = nullptr)
    {
        auto generate = [=, this](Jit& jit, const Params& params, Box<Jit::Label> failed = nullptr) {
            auto notSmall = jit.branchIfNotInt32(params[1].gpr());
            jit.signExtend32To64(params[1].gpr(), params[0].gpr());
            later(jit, params, notSmall, [=, this, result = params[0].gpr(), boxed = params[1].gpr()](Jit& jit) {
                jit.add64(GPRInfo::numberTagRegister, boxed, leafGPR);
                m_recorder.call(symbolOf(Stub::unboxLong));
                if (failed)
                    jit.branchIfNaN(leafFPR).linkTo(*failed, &jit);
                jit.truncateDoubleToInt64(leafFPR, result);
            });
        };
        return failure ? attempt(Int64, { value }, failure, generate) : patchpoint(Int64, Effects::none(), { value }, generate);
    }
    Value* box(Kind kind, Value* value)
    {
        if (kind == Int || kind == Bool)
            return make(BitOr, make(ZExt32, kind == Int ? make(Trunc, value) : value), kind == Int ? JSValue::NumberTag : JSValue::ValueFalse);
        Effects effects;
        effects.reads = kind == Real ? HeapRange::top() : HeapRange(); // Each NaN gets an identity.
        return patchpoint(Int64, effects, { value }, [=, this, isRare = m_isRare](Jit& jit, const Params& params) {
            GPRReg result = params[0].gpr();
            auto callStub = [=, this, input = params[1]](Jit& jit) {
                kind == Real ? jit.moveDouble(input.fpr(), leafFPR) : jit.move(input.gpr(), leafGPR);
                m_recorder.call(symbolOf(kind == Real ? Stub::boxFloat : Stub::boxInt));
                jit.move(leafGPR, result);
            };
            if (isRare)
                return callStub(jit);
            kind == Real ? jit.roundTowardZeroDouble(params[1].fpr(), leafFPR) : jit.signExtend32To64(params[1].gpr(), leafGPR);
            auto slow = kind == Real ? jit.branchDouble(Jit::DoubleEqualOrUnordered, params[1].fpr(), leafFPR) : jit.branch64(Jit::NotEqual, params[1].gpr(), leafGPR);
            kind == Real ? jit.moveDoubleTo64(params[1].fpr(), result) : jit.zeroExtend32ToWord(leafGPR, result);
            kind == Real ? jit.sub64(GPRInfo::numberTagRegister, result) : jit.or64(GPRInfo::numberTagRegister, result);
            later(jit, params, slow, callStub);
        });
    }
    Value* checked(B3::Opcode opcode, Value* a, Value* b)
    {
        return attempt(Int64, { a, b }, slowBlock(), [=](Jit& jit, const Params& params, Box<Jit::Label> failed) {
            auto [result, x, y] = std::tuple { params[0].gpr(), params[1].gpr(), params[2].gpr() };
            jit.move(x, result);
            params.addLatePath([=, overflow = opcode == Add ? jit.branchAdd64(Jit::Overflow, y, result) : opcode == Sub ? jit.branchSub64(Jit::Overflow, y, result) : jit.branchMul64(Jit::Overflow, x, y, result)](Jit& jit) { overflow.linkTo(*failed, &jit); });
        });
    }
    static Effects heapEffects(Memory memory = Heap)
    {
        Effects effects;
        effects.reads = effects.writes = HeapRange(memory);
        effects.controlDependent = true;
        return effects;
    }
    void barrier(Value* cell)
    {
        patchpoint(Void, heapEffects(), { cell, vmValue() }, [this](Jit& jit, const Params& params) {
            jit.load8(Address(params[0].gpr(), JSCell::cellStateOffset()), leafGPR);
            later(jit, params, jit.branch32(Jit::BelowOrEqual, leafGPR, Address(params[1].gpr(), VM::offsetOfHeapBarrierThreshold())), [this, cell = params[0].gpr()](Jit& jit) {
                jit.move(cell, leafGPR);
                m_recorder.call(symbolOf(Stub::barrier));
            });
        });
    }
    bool mayBeCell(Reg reg) { return reg.isConstant() ? m_function.isConstantCell(reg) : kindOf(reg) == Unknown || kindOf(reg) == Wide || kindOf(reg) == Range; }
    bool mayCount(Reg reg) { return reg.isConstant() ? isCounting(m_function.constant(reg)) : kindOf(reg) == Unknown; }
    void slowIfLent(Value* list, std::initializer_list<Value*> items)
    {
        Value* isLent = make(BitAnd, loadSmall(Load8Z, list, offsetOfLife), Life::isLent);
        for (Value* item : items)
            item ? slowIf(make(Select, isLent, isZero(isNotCell(item)), isLent)) : void();
    }
    Value* retained(Value* value, SpeculatedType type = SpecHeapTop)
    {
        patchpoint(Void, heapEffects(Counts), { value }, [=, this, isRare = m_isRare](Jit& jit, const Params& params) {
            auto callStub = [this, value = params[0].gpr()](Jit& jit) { jit.move(value, leafGPR), m_recorder.call(symbolOf(Stub::retain)); };
            isRare ? callStub(jit) : later(jit, params, emitRetain(jit, params[0].gpr(), leafGPR, type).jumps()[0], callStub);
        });
        return value;
    }
    // It is the last thing that can fail.
    void release(Value* value)
    {
        attempt(Void, { value }, slowBlock(), [](Jit& jit, const Params& params, Box<Jit::Label> failed) {
            params.addLatePath([=, from = emitRelease(jit, params[0].gpr(), leafGPR)](Jit& jit) { from.linkTo(*failed, &jit); });
        })->effects.writes = HeapRange(Counts);
    }
    void release(Reg reg) { mayCount(reg) ? release(boxed(reg)) : void(); }
    void willReplace(Value* list, Value* old, Reg value, bool moves = false)
    {
        if (list)
            slowIfLent(list, { old == list ? nullptr : old, mayCount(value) ? boxed(value) : nullptr });
        if (old)
            release(old);
        if (mayCount(value) && !moves && value != current().moved)
            retained(boxed(value));
    }
    void replaceIn(Value* cell, Value* address, int32_t offset, Reg value, bool moves = false) { willReplace(cell == address ? nullptr : cell, load(address, offset), value, moves), storeInto(cell, address, offset, value); }
    void storeInto(Value* cell, Value* address, int32_t offset, Reg value)
    {
        store(boxed(value), address, offset);
        if (mayBeCell(value))
            barrier(cell);
    }
    Value* callFloatFunction(Word function, Value* a, Value* b)
    {
        auto* result = patchpoint(Double, Effects::none(), { fromVM(offsetOf(function)) }, [](Jit& jit, const Params& params) { jit.call(params[1].gpr(), HostFunctionPtrTag); });
        result->append(a, ValueRep::reg(FPRInfo::argumentFPR0));
        result->append(b, ValueRep::reg(FPRInfo::argumentFPR1));
        result->resultConstraints = { ValueRep::reg(FPRInfo::returnValueFPR) };
        result->clobberLate(RegisterSet::registersToSaveForCCall(RegisterSet::allScalarRegisters()));
        return finite(result);
    }
    Value* finite(Value* value) { return require(make(LessEqual, make(Abs, value), real(DBL_MAX))), value; }

    // Registers

    Entry* find(Reg reg)
    {
        auto* found = std::ranges::find(m_state, reg, &Entry::reg);
        return found == m_state.end() ? nullptr : found;
    }
    Entry& entryFor(Reg reg)
    {
        if (!find(reg))
            m_state.append({ reg });
        return *find(reg);
    }
    Kind kindOf(Reg reg)
    {
        if (!reg.isConstant())
            return find(reg) ? find(reg)->kind : Unknown;
        JSValue value = m_function.constant(reg);
        return value.isInt32() ? Int : !value.isNumber() || std::isnan(value.asDouble()) ? Unknown : value.isIntegralFloat() || !isInt52(value.asDouble()) ? Real : Long;
    }
    unsigned bitsOf(Reg reg)
    {
        int64_t value = reg.isConstant() ? m_function.constant(reg).asNumber() : 0;
        return reg.isConstant() ? std::bit_width<uint64_t>(value ^ value >> 63) + 1 : find(reg)->bits;
    }
    bool isSlotOfGenerator(Reg reg) { return reg >= m_function.firstSlot(); }
    Value* baseOf(Reg reg) { return isSlotOfGenerator(reg) ? boxed(Function::thisRegister) : m_frame; }
    int32_t offsetOfSlot(Reg reg) { return isSlotOfGenerator(reg) ? sizeof(PyGenerator) + (reg - m_function.firstSlot()).offsetInBytes() : reg.offsetInBytes(); }
    Value* boxed(Reg reg)
    {
        if (reg.isConstant())
            return m_function.isConstantCell(reg) ? load(m_constants, reg.toConstantIndex() * sizeof(JSValue), Int64, Settings) : word(JSValue::encode(m_function.constant(reg)));
        Entry entry = entryFor(reg);
        Value* result = entry.boxed ?: entry.isDirty || (entry.kind == Int && entry.raw) ? box(entry.kind, entry.raw) : load(baseOf(reg), offsetOfSlot(reg), Int64, FirstSlot + m_function.indexOf(reg));
        return find(reg)->boxed = result;
    }
    Value* raw(Reg reg)
    {
        Kind kind = kindOf(reg);
        if (reg.isConstant())
            return kind == Real ? real(m_function.constant(reg).asDouble()) : word(static_cast<int64_t>(m_function.constant(reg).asNumber()));
        Value* result = find(reg)->raw ?: kind == Int ? unboxInt(boxed(reg)) : kind == Long ? unboxLong(boxed(reg)) : kind == Real ? unboxFloat(boxed(reg)) : make(BitAnd, make(Trunc, boxed(reg)), 1);
        return find(reg)->raw = result;
    }
    void flush(Reg reg)
    {
        Value* value = boxed(reg);
        Value* base = baseOf(reg);
        store(value, base, offsetOfSlot(reg), FirstSlot + m_function.indexOf(reg));
        if (isSlotOfGenerator(reg) && mayBeCell(reg) && !value->hasInt())
            barrier(base);
        find(reg)->isDirty = false;
    }
    void flushIf(const auto& isNeeded)
    {
        for (size_t i = 0; i < m_state.size(); ++i) {
            if (m_state[i].isDirty && isNeeded(m_state[i].reg))
                flush(m_state[i].reg);
        }
    }
    static uint8_t bitsIn(Kind kind) { return kind == Int ? 32 : kind == Long ? 52 : 64; }
    // An instruction with a slow path stores its result after the paths have met.
    void define(Value* boxed, Kind kind = Unknown, Value* raw = nullptr, unsigned bits = 32)
    {
        Reg dst = current().dst;
        TRY_VOID(dst.isValid() && (m_function.isNamed(dst) || m_function.isIn(m_function.live, m_index + 1, dst)));
        entryFor(dst) = { dst, kind, static_cast<uint8_t>(bits), true, current().nodes[0], current().lazyUntil, boxed, raw };
    }
    void define(Kind kind, Value* raw) { define(nullptr, kind, raw); }
    void keepIdentityOfNaN(Value* raw, const auto& boxed) { when(make(NotEqual, raw, raw), [&] { define(boxed()), goOn(0.01); }, FrequencyClass::Rare); }
    void defineFloat(Value* value)
    {
        if (m_function.isPassedOnTwice(m_index))
            keepIdentityOfNaN(value, [&] { return box(Real, value); });
        define(Real, value);
    }
    void defineInteger(Value* value, unsigned bits)
    {
        if (bits > 52 && !m_function.isUsedAtOnce(m_index) && current().dst.isValid() && m_function.isIn(m_function.useful, m_index + 1, current().dst)) {
            when(isZero(fitsInBits(value, bits = 52)), [&] {
                define(box(Wide, value));
                goOn(0.01);
            }, FrequencyClass::Rare);
        }
        define(nullptr, bits <= 32 ? Int : bits <= 52 ? Long : Wide, value, bits);
    }
    void learn(Reg reg, Kind kind, Value* raw, int node)
    {
        Entry& entry = entryFor(reg);
        std::tie(entry.kind, entry.bits, entry.raw, entry.node) = std::tuple { kind, bitsIn(kind), raw, node ?: entry.node };
    }
    void expect(Reg reg, Kind kind, BasicBlock* failure, int node = 0)
    {
        Value* value = boxed(reg);
        if (kind == Int || kind == Range)
            branchOff(kind == Int ? isZero(isInt32(value)) : isNotCell(value), FrequencyClass::Rare, failure);
        if (kind == Range)
            branchOff(isZero(isType(value, PyRangeType)), FrequencyClass::Rare, failure);
        learn(reg, kind, kind == Long ? unboxLong(value, failure) : kind == Real ? unboxFloat(value, failure) : nullptr, node);
    }

    // Control flow

    void addEdge(int point, double probability)
    {
        bool isBackward = point / 2 < m_index && m_function.code[point / 2].opcode == op_loop_hint;
        m_edges.append(Edge { point, m_weight * probability * (isBackward ? 8 : 1), isBackward, m_versionIsRare, std::exchange(m_block, nullptr), m_state });
        m_queue.push({ m_edges.last().weight, -static_cast<int>(m_edges.size() - 1) });
    }
    void jumpTo(int index, double probability = 1) { addEdge(index * 2, probability); }
    void goOn(double probability = 1) { addEdge(m_index * 2 + 1, probability); }
    void branch(Value* shouldJump, double probability = 1)
    {
        if (shouldJump->hasInt())
            return shouldJump->asInt() ? jumpTo(current().target, probability) : goOn(probability);
        bool jumpIsLikely = !m_function.code[m_index + 1].isWarm;
        when(jumpIsLikely ? isZero(shouldJump) : shouldJump, [&] { jumpIsLikely ? goOn() : jumpTo(current().target, probability / 2); }, jumpIsLikely || !m_function.code[current().target].isWarm ? FrequencyClass::Rare : FrequencyClass::Normal);
        jumpIsLikely ? jumpTo(current().target, probability) : goOn(probability / 2);
    }
    PatchpointValue* transfer(B3::Type type, Stub stub, int index, unsigned detail)
    {
        return patchpoint(type, Effects::forCall(), { }, [=, this](Jit& jit, const Params&) {
            jit.move(Imm32(m_function.code[index].offset << 8 | detail), siteGPR);
            stub == Stub::exit ? m_recorder.jump(symbolOf(stub)) : m_recorder.call(symbolOf(stub));
            if (stub == Stub::call)
                jit.addPtr(Imm32(-m_proc.frameSize()), framePointer, stackPointer);
        });
    }
    void exitAt(int index)
    {
        flushIf([&](Reg reg) { return m_function.isNamed(reg) || m_function.isIn(m_function.live, index, reg); });
        transfer(Void, Stub::exit, index, 0)->effects.terminal = true;
        m_block = nullptr;
    }
    PatchpointValue* call(Stub stub, auto detail, std::initializer_list<Value*> arguments)
    {
        m_didCall = true;
        flushIf([&](Reg reg) { return m_function.isLiveAfter(m_index, reg) || current().survivors.contains(reg) || (stub != Stub::call && current().operands.contains(reg)); });
        if (stub >= Stub::getAttr && stub <= Stub::setItem)
            m_proc.requestCallArgAreaSizeInBytes(minArgumentArea);
        auto* result = transfer(Int64, stub, m_index, static_cast<unsigned>(detail));
        for (unsigned i = 0; Value* argument : arguments) {
            if (GPRReg reg = GPRInfo::toArgumentRegister(i++); argument)
                result->append(argument, ValueRep::reg(reg));
        }
        result->resultConstraints = { ValueRep::reg(GPRInfo::returnValueGPR) };
        result->clobberLate(RegisterSet::registersToSaveForJSCall(RegisterSet::allScalarRegisters()));
        m_state.removeAllMatching([](Entry& entry) { return entry.boxed = entry.raw = nullptr, entry.kind = entry.kind == Wide ? Unknown : entry.kind, entry.isDirty; });
        return result;
    }
    Value* call(F operation, Reg a, Reg b = { }, Reg c = { }) { return call(Stub::operation, operation, { a.isValid() ? boxed(a) : nullptr, b.isValid() ? boxed(b) : nullptr, c.isValid() ? boxed(c) : nullptr }); }

    Variable* variable(Reg reg, Kind kind)
    {
        Variable*& result = m_variables[m_function.indexOf(reg) * 3 + (kind == Real ? 2 : kind != Unknown)];
        return result = result ?: m_proc.addVariable(kind == Real ? Double : Int64);
    }
    static Kind kindIn(const Context& context, Reg reg)
    {
        auto* found = std::ranges::find(context, reg, &Context::ValueType::first);
        return found == context.end() ? Unknown : found->second;
    }
    static bool implies(const Context& context, const Context& other) { return std::ranges::all_of(other, [&](auto& pair) { return fitsIn(kindIn(context, pair.first), pair.second); }); }
    bool isPending(int point, Reg reg) { return point % 2 && reg == m_function.code[point / 2].dst; }
    bool isLazyAt(int point, Reg reg) { return point % 2 && find(reg) && find(reg)->lazyUntil > point / 2; }
    bool keepsType(int point, const Entry& entry)
    {
        int next = (point + 1) / 2;
        return entry.kind != Unknown && entry.kind != Bool && m_function.isIn(m_function.useful, next, entry.reg) && (m_function.code[next].keepsTypes || isLazyAt(point, entry.reg));
    }

    void resolve(Edge& edge)
    {
        int point = edge.point, next = (point + 1) / 2;
        std::tie(m_block, m_state, m_weight, m_index) = std::tuple { edge.block, WTF::move(edge.state), edge.weight, point / 2 };
        if (!m_function.code[next].isWarm)
            return exitAt(next);
        auto& [maxWeight, versions] = m_points[point];
        bool startsLoop = !(point % 2) && current().opcode == op_loop_hint;
        m_isRare = m_weight < (maxWeight = std::max(maxWeight, m_weight)) * 0.06 || (edge.isRare && (!startsLoop || !versions.isEmpty()));
        Context wanted;
        for (auto& entry : m_state) {
            if (keepsType(point, entry))
                wanted.append({ entry.reg, entry.kind == Int && m_function.isNamed(entry.reg) && m_function.grows[m_function.indexOf(entry.reg)] ? Long : entry.kind });
        }
        std::ranges::sort(wanted);
        if (startsLoop && m_given)
            return enterLoop(point, wanted);
        auto lasting = [&](const Context& context) { return context | std::views::filter([&](auto& pair) { return !isLazyAt(point, pair.first); }); };
        const Version* best = nullptr;
        for (auto& version : versions) {
            if (implies(wanted, version.context) && (!best || version.context.size() > best->context.size()))
                best = &version;
        }
        bool isGoodEnough = best && (m_isRare || std::ranges::all_of(wanted, [&](auto& pair) { return kindIn(best->context, pair.first) != Unknown || (!isLazyAt(point, pair.first) && pair.second != Real && !startsLoop && m_weight < best->weight * 2); }));
        if (isGoodEnough || versions.size() >= 4)
            wanted = best ? best->context : Context();
        else if (bool rejoins = std::ranges::any_of(versions, [&](auto& version) { return std::ranges::equal(lasting(version.context), lasting(wanted)); }); m_isRare)
            wanted.removeAllMatching([&](auto& pair) { return !rejoins || isLazyAt(point, pair.first); });
        if (edge.isBackward && !m_isRare)
            m_backEdges.append(&edge);
        enter(point, wanted);
    }

    void enterLoop(int point, const Context& wanted)
    {
        double weight = m_weight;
        for (auto& steady : m_given->get(point / 2)) {
            if (!std::ranges::all_of(steady, [&](auto& pair) { return kindOf(pair.first) == Unknown || fitsIn(kindOf(pair.first), pair.second); }))
                continue;
            BasicBlock* failure = implies(wanted, steady) ? nullptr : newBlock();
            State state = m_state;
            for (auto [reg, kind] : steady) {
                if (kindOf(reg) == Unknown)
                    expect(reg, kind, failure);
            }
            std::tie(m_weight, m_isRare) = std::pair { weight * 8, false };
            enter(point, steady);
            std::tie(m_block, m_state, m_index) = std::tuple { TRY_VOID(failure), WTF::move(state), point / 2 };
        }
        m_isRare = m_given->contains(point / 2);
        m_weight = weight * (m_isRare ? 0.01 : 1);
        enter(point, { });
    }

    void enter(int point, const Context& context)
    {
        State next;
        for (size_t i = 0; i < m_state.size(); ++i) {
            auto [reg, kind] = std::pair { m_state[i].reg, kindIn(context, m_state[i].reg) };
            bool isDirty = isLazyAt(point, reg) || isPending(point, reg);
            if (kind == Unknown ? !isDirty : kind == Range && isDirty)
                continue;
            if (kind != Range)
                set(variable(reg, kind), kind == Unknown ? boxed(reg) : raw(reg));
            if (kind != Unknown && isDirty && !isLazyAt(point, reg) && m_state[i].isDirty)
                flush(reg);
            next.append({ reg, kind, bitsIn(kind), kind == Unknown || isLazyAt(point, reg), m_state[i].node, m_state[i].lazyUntil });
        }
        auto& versions = m_points[point].versions;
        if (auto* found = std::ranges::find(versions, context, &Version::context); found != versions.end())
            return jump(found->block);
        dataLogLnIf(Options::verboseCompilation(), point % 2 ? "After " : "Before ", current().opcode, " at ", current().offset, ", weight ", m_weight, m_isRare ? " (rare): " : ": ", listDump(context.map([](auto& pair) { return makeString(pair.first.offset(), "?ILWFRB"[pair.second]); })));
        versions.append({ context, newBlock(), m_weight });
        jump(versions.last().block);
        m_block = versions.last().block;
        m_versionIsRare = m_isRare;
        m_state = WTF::move(next);
        for (auto& entry : m_state)
            (entry.kind == Unknown ? entry.boxed : entry.raw) = entry.kind == Range ? nullptr : get(variable(entry.reg, entry.kind));
        for (bool isDone = point % 2;; isDone = false) {
            if (!isDone) {
                emit();
                TRY_VOID(m_block);
                if (m_didCall || std::ranges::any_of(context, [&](auto& pair) { return !find(pair.first) || !keepsType(m_index * 2 + 1, *find(pair.first)); }))
                    return goOn();
            }
            flushIf([&](Reg reg) { return reg == current().dst && !current().lazyUntil; });
            if (m_function.code[m_index + 1].isTarget)
                return jumpTo(m_index + 1);
            ++m_index;
        }
    }

    void emit()
    {
        State start = m_state;
        m_slow = nullptr;
        m_didCall = false;
        m_slowProbability = 0.05;
        emitFast(current());
        TRY_VOID(m_slow);
        if (m_block)
            goOn();
        std::tie(m_block, m_state) = std::pair { m_slow, WTF::move(start) };
        m_isRare = true;
        emitSlow(current());
        if (m_block)
            goOn(m_slowProbability);
    }

    // Numbers

    Guess guess(Reg reg, int node)
    {
        if (Kind kind = kindOf(reg); kind != Unknown || reg.isConstant())
            return isInteger(kind) ? Guess::Int : kind == Real ? Guess::Float : Guess::Other;
        for (auto& entry : m_state) {
            if (m_function.guess(node) == Guess::Either && (isInteger(entry.kind) || entry.kind == Real) && m_function.root(entry.node) == m_function.root(node))
                return entry.kind == Real ? Guess::Float : Guess::Int;
        }
        return m_function.guess(node);
    }
    Value* toInteger(Reg reg, int node, BasicBlock* failure = nullptr)
    {
        if (kindOf(reg) == Unknown)
            expect(reg, !failure && !m_isRare && m_function.mayBeLarge(node) ? Long : Int, failure ?: slowBlock(), node);
        return raw(reg);
    }
    Value* toDouble(Reg reg, int node, bool mustBeFloat = false)
    {
        if (kindOf(reg) == Unknown && (mustBeFloat || (!m_isRare && current().keepsTypes && guess(reg, node) != Guess::Int && reg != current().dst && m_function.isIn(m_function.useful, m_index + 1, reg))))
            expect(reg, Real, slowBlock(), node);
        return kindOf(reg) == Real ? raw(reg) : isInteger(kindOf(reg)) ? make(IToD, raw(reg)) : unboxFloat(boxed(reg), slowBlock(), true);
    }
    void withNumbers(Reg a, Reg b, const auto& withIntegers, const auto& withFloats, bool takesFloats = true)
    {
        auto [ignored, left, right] = current().nodes;
        Guess first = guess(a, left), second = guess(b, right);
        bool hasFloat = kindOf(a) == Real || kindOf(b) == Real, mayHaveFloat = takesFloats && (first != Guess::Int || second != Guess::Int);
        bool isShort = !mayHaveFloat && (current().isComparison() || current().plain() == F::add || current().plain() == F::subtract);
        if (first == Guess::Other || second == Guess::Other || (hasFloat && !takesFloats) || (m_isRare && !isShort && (kindOf(a) == Unknown || kindOf(b) == Unknown)))
            return emitSlow(current());
        if (!mayHaveFloat || (first != Guess::Float && second != Guess::Float)) {
            State state = m_state;
            BasicBlock* otherwise = mayHaveFloat ? newBlock() : nullptr;
            Value* x = toInteger(a, left, otherwise);
            withIntegers(x, toInteger(b, right, otherwise));
            TRY_VOID(otherwise);
            if (m_block)
                goOn(0.5);
            std::tie(m_block, m_state) = std::pair { otherwise, WTF::move(state) };
            m_weight *= 0.4;
        }
        bool trustsFirst = first == Guess::Float || second == Guess::Int || first == second;
        Value* x = toDouble(a, left, !hasFloat && trustsFirst);
        withFloats(x, toDouble(b, right, !hasFloat && !trustsFirst));
    }

    void divide(Value* x, Value* y, unsigned left, unsigned right, bool wantsRemainder)
    {
        if (y->hasInt() && y->asInt() > 0 && hasOneBitSet(y->asInt()))
            return wantsRemainder ? defineInteger(make(BitAnd, x, y->asInt() - 1), right) : defineInteger(make(SShr, x, ctz(y->asInt())), left);
        if (!y->hasInt() || y->asInt() <= 0)
            require(make(GreaterThan, y, 0));
        auto narrow = [&] { return make(SExt32, make(Div, make(Trunc, x), make(Trunc, y))); };
        Value* quotient = std::max(left, right) <= 32 ? narrow() : either(isZero(make(ZShr, make(BitOr, x, y), 31)), narrow, [&] { return make(Div, x, y); });
        Value* remainder = make(Sub, x, make(Mul, quotient, y));
        Value* isNegative = make(SShr, remainder, 63);
        wantsRemainder ? defineInteger(make(Add, remainder, make(BitAnd, y, isNegative)), right) : defineInteger(make(Add, quotient, isNegative), left);
    }
    void computeWithIntegers(F operation, Value* x, Value* y, unsigned left, unsigned right)
    {
        auto compute = [&](B3::Opcode opcode, unsigned bits) { defineInteger(bits > 64 ? checked(opcode, x, y) : make(opcode, x, y), std::min(bits, 64U)); };
        switch (operation) {
        case F::add: return compute(Add, std::max(left, right) + 1);
        case F::negative: x = word(0); [[fallthrough]];
        case F::subtract: return compute(Sub, std::max(left, right) + 1);
        case F::power: y = x, right = left; [[fallthrough]];
        case F::multiply: return compute(Mul, left + right);
        case F::bitAnd: return compute(BitAnd, y->hasInt() && y->asInt() >= 0 ? right : std::max(left, right));
        case F::bitOr: return compute(BitOr, std::max(left, right));
        case F::invert: y = word(-1); [[fallthrough]];
        case F::bitXor: return compute(BitXor, std::max(left, right));
        case F::floorDivide: case F::remainder: return divide(x, y, left, right, operation == F::remainder);
        default: break;
        }
        bool isKnown = y->hasInt() && static_cast<uint64_t>(y->asInt()) < 64;
        if (!isKnown)
            require(make(Below, y, 64));
        if (operation == F::rightShift)
            return defineInteger(make(SShr, x, make(Trunc, y)), isKnown ? std::max<int>(left - y->asInt(), 1) : left);
        Value* result = make(Shl, x, make(Trunc, y));
        if (!isKnown || left + y->asInt() > 64)
            require(make(Equal, make(SShr, result, make(Trunc, y)), x));
        defineInteger(result, isKnown ? std::min<int>(left + y->asInt(), 64) : 64);
    }
    Value* computeWithFloats(F operation, Value* x, Value* y)
    {
        switch (operation) {
        case F::add: return make(Add, x, y);
        case F::subtract: return make(Sub, x, y);
        case F::multiply: return make(Mul, x, y);
        case F::negative: return make(Neg, x);
        case F::floorDivide: return callFloatFunction(Word::FloorDivide, x, y);
        case F::remainder: return callFloatFunction(Word::Remainder, x, y);
        default: return callFloatFunction(Word::Power, x, y);
        }
    }
    void compute(const Instruction& instruction)
    {
        F operation = instruction.plain();
        Reg a = instruction.a, b = operation == F::negative || operation == F::invert ? a : instruction.b;
        bool isSquare = operation == F::power && b.isConstant() && m_function.constant(b) == jsNumber(2);
        if (operation == F::trueDivide) {
            if (guess(a, instruction.nodes[1]) == Guess::Other || guess(b, instruction.nodes[2]) == Guess::Other || kindOf(a) == Wide || kindOf(b) == Wide)
                return emitSlow(instruction);
            Value* x = toDouble(a, instruction.nodes[1]);
            Value* y = toDouble(b, instruction.nodes[2]);
            exitIf(make(Equal, y, real(0)));
            return defineFloat(make(Div, x, y));
        }
        withNumbers(a, b, [&](Value* x, Value* y) {
            operation == F::power && !isSquare ? define(call(instruction.function, a, b)) : computeWithIntegers(operation, x, y, bitsOf(a), bitsOf(b));
        }, [&](Value* x, Value* y) {
            defineFloat(computeWithFloats(operation, x, y));
        }, std::ranges::contains(std::array { F::add, F::subtract, F::multiply, F::negative, F::floorDivide, F::remainder, F::power }, operation));
    }
    void conclude(Value* truth, double probability = 1) { current().target < 0 ? define(Bool, truth) : branch(current().extra & JumpIfTrue ? truth : isZero(truth), probability); }
    void compare(const Instruction& instruction)
    {
        constexpr B3::Opcode opcodes[] = { LessThan, LessEqual, Equal, NotEqual, GreaterThan, GreaterEqual };
        auto finish = [&](Value* x, Value* y) { conclude(make(opcodes[static_cast<int>(instruction.plain()) - static_cast<int>(F::compareLT)], x, y)); };
        withNumbers(instruction.a, instruction.b, finish, finish, kindOf(instruction.a) != Wide && kindOf(instruction.b) != Wide);
    }

    // Containers

    Value* cell(Reg reg)
    {
        if (!m_function.isConstantCell(reg))
            slowIf(isNotCell(boxed(reg)));
        return boxed(reg);
    }
    Value* storageOf(Value* sequence) { return either(isList(sequence), [&] { return butterflyOf(sequence); }, [&] { return require(isType(sequence, PyTupleType)), make(Add, sequence, offsetOfTupleItems); }); }
    Value* writableStorageOf(Value* list) { return require(isList(list)), butterflyOf(list); }
    Value* notEmpty(Value* value) { return slowIf(isZero(value)), value; }
    void accessItem(const Instruction& instruction)
    {
        if (guess(instruction.b, instruction.nodes[2]) != Guess::Int)
            return emitSlow(instruction);
        m_slowProbability = 0.3;
        Value* index = toInteger(instruction.b, instruction.nodes[2], slowBlock());
        Value* base = cell(instruction.a);
        Value* storage = instruction.c.isValid() ? writableStorageOf(base) : storageOf(base);
        Value* length = loadSize(storage, offsetOfLength);
        if (index->hasInt() && index->asInt() < 0)
            index = make(Add, length, index);
        require(make(Below, index, length));
        instruction.c.isValid() ? replaceIn(base, item(storage, index), 0, instruction.c) : define(retained(notEmpty(load(item(storage, index), 0))));
    }
    // The instructions that follow can do with a list.
    void unpack(const Instruction& instruction)
    {
        Value* sequence = cell(instruction.a);
        int count = m_function.constant(instruction.b).asInt32();
        require(make(Equal, load(either(isType(sequence, PyTupleType), [&] { return make(Add, sequence, offsetOfTupleItems); }, [&] {
            require(isList(sequence));
            Value* storage = butterflyOf(sequence);
            require(make(Equal, load(storage, offsetOfLength, Int32), count));
            for (int i = count; i--;)
                notEmpty(load(storage, i * sizeof(JSValue)));
            return storage;
        }), offsetOfLength, Int32), count));
        define(instruction.moved.isValid() ? sequence : retained(sequence, SpecCell));
    }
    void append(Value* list, Reg value, Ownership owned = { })
    {
        require(make(Equal, make(BitAnd, loadSmall(Load8Z, list, JSCell::indexingTypeAndMiscOffset()), IndexingShapeMask | CopyOnWrite), ContiguousShape));
        Value* storage = butterflyOf(list);
        Value* length = load(storage, offsetOfLength, Int32);
        require(make(Below, length, load(storage, Butterfly::offsetOfVectorLength(), Int32)));
        willReplace(list, owned.bits & owned.This ? list : nullptr, value, owned.hasArgument(0));
        store(make(Add, length, 1), storage, offsetOfLength);
        storeInto(list, item(storage, make(ZExt32, length)), 0, value);
    }
    void buildTuple(const Instruction& instruction)
    {
        Vector<Value*, 8> items(instruction.count, [&](size_t i) { return boxed(instruction.first + i); });
        auto* tuple = patchpoint(Int64, heapEffects(), { vmValue() }, [this, step = MarkedSpace::sizeClassToIndex(offsetOfTupleItems + (items.size() + 1) * sizeof(JSValue))](Jit& jit, const Params& params) {
            jit.loadPtr(Address(params[1].gpr(), offsetOf(Word::Allocators, step)), leafGPR);
            m_recorder.call(symbolOf(Stub::allocate));
        });
        tuple->resultConstraints = { ValueRep::reg(lhsGPR) };
        tuple->clobberLate(RegisterSet { rhsGPR });
        notEmpty(tuple);
        items.insertVector(0, Vector { fromVM(offsetOf(Word::TupleHeader)), word(0), word(JSValue::encode(jsNumber(instruction.count))) });
        items.append(word(0));
        for (unsigned i = 0; i < items.size(); ++i)
            store(items[i], tuple, i * sizeof(JSValue));
        if (!isX86())
            patchpoint(Void, heapEffects(), { }, [](Jit& jit, const Params&) { emitMutatorFence(jit); });
        define(tuple);
    }
    void startIteration(const Instruction& instruction)
    {
        bool wantsIndex = instruction.function == F::firstIndex;
        Value* iterable = cell(instruction.a);
        m_slowProbability = 0.3;
        if (!m_function.isRange(instruction.nodes[1])) {
            require(make(BitOr, isList(iterable), isType(iterable, PyTupleType)));
            return define(wantsIndex ? word(JSValue::encode(jsNumber(0))) : retained(iterable, SpecCell));
        }
        require(isType(iterable, PyRangeType));
        notEmpty(load(iterable, offsetOfRangeEnd));
        define(wantsIndex ? load(iterable, PyRange::startOffset::get()) : iterable);
    }
    int endOfLoop(const Instruction& instruction) { return m_function.code[instruction.target + 1].target; }
    void setIndex(Value* boxed, Value* raw = nullptr)
    {
        entryFor(current().b) = { current().b, raw ? Int : Unknown, 32, true, 0, 0, boxed, raw };
        flush(current().b);
    }
    void iterate(const Instruction& instruction)
    {
        Value* iterator = boxed(instruction.a);
        auto count = [&] {
            learn(instruction.b, Int, entryFor(instruction.b).raw, 0);
            Value* index = raw(instruction.b);
            when(make(Equal, make(Trunc, index), load(iterator, offsetOfRangeEnd, Int32)), [&] { jumpTo(endOfLoop(instruction), 0.3); });
            setIndex(nullptr, make(Add, index, make(SExt32, load(iterator, offsetOfRangeStep, Int32))));
            define(Int, index);
        };
        if (m_function.isRange(instruction.nodes[1])) {
            if (kindOf(instruction.b) != Int)
                exitIf(isZero(isInt32(boxed(instruction.b))));
            if (kindOf(instruction.a) != Range)
                exitIf(isZero(isType(iterator, PyRangeType)));
            learn(instruction.a, Range, nullptr, 0);
            count();
            return goOn();
        }
        m_slowProbability = 0.3;
        Value* index = boxed(instruction.b);
        require(isInt32(index));
        Value* storage = either(isList(iterator), [&] { return butterflyOf(iterator); }, [&] {
            when(isType(iterator, PyRangeType), [&] { count(), goOn(0.05); });
            require(isType(iterator, PyTupleType));
            return make(Add, iterator, offsetOfTupleItems);
        });
        when(make(AboveEqual, make(Trunc, index), load(storage, offsetOfLength, Int32)), [&] { jumpTo(endOfLoop(instruction), 0.3); });
        Value* result = notEmpty(load(item(storage, make(ZExt32, make(Trunc, index))), 0));
        setIndex(make(Add, index, 1));
        define(retained(result));
    }

    // Attributes and calls

    Value* inCache(ptrdiff_t offset, B3::Type type = Int32) { return load(m_caches, current().extra + offset, type, Settings); }
    void accessAttribute(const Instruction& instruction)
    {
        if (m_isRare && instruction.opcode != op_py_put_attr)
            return emitSlow(instruction);
        Value* base = cell(instruction.a);
        Value* structureAndOffset = inCache(0, Int64);
        require(make(Equal, load(base, JSCell::structureIDOffset(), Int32), make(Trunc, structureAndOffset)));
        if (instruction.opcode == op_py_get_method)
            return define(retained(notEmpty(load(inCache(OBJECT_OFFSETOF(CacheEntry, cell), Int64), offsetOfGlobalValue))));
        Value* offset = make(SShr, structureAndOffset, 32);
        require(make(GreaterThan, offset, 0));
        Value* address = make(Add, base, offset);
        if (instruction.opcode == op_py_get_attr)
            return define(retained(notEmpty(load(address, 0))));
        willReplace(nullptr, load(address, 0), instruction.b);
        store(boxed(instruction.b), address, 0);
        Value* newStructure = inCache(OBJECT_OFFSETOF(CacheEntry, newStructureID));
        store(make(Select, isZero(newStructure), make(Trunc, structureAndOffset), newStructure), base, JSCell::structureIDOffset());
        barrier(base);
    }
    Value* typeOfInstance(Value* object)
    {
        require(isType(object, PyInstanceType));
        return load(make(BitOr, loadSize(object, JSCell::structureIDOffset()), fromVM(offsetOf(Word::StructureBase))), Structure::pythonTypeOffset());
    }
    void callKnown(const Instruction& instruction)
    {
        Reg self = instruction.first, x = self + 2, y = self + 3;
        require(make(Equal, boxed(instruction.a), fromVM(offsetOf(instruction.callee))));
        auto handOver = [&](F operation, Reg first) {
            auto argument = [&](Reg reg) { return reg < self + instruction.count ? boxed(reg) : word(first == self ? JSValue::ValueUndefined : 0); };
            store(word(instruction.owned.bits), vmValue(), offsetOf(Word::OwnedOperands));
            define(call(Stub::operation, operation, { boxed(first), argument(x + (first == x)), argument(y + (first == x)) }));
        };
        auto pick = [&](Value* first, Value* second) { return make(Select, make(instruction.callee == Word::min ? LessThan : GreaterThan, second, first), second, first); };
        switch (instruction.callee) {
        case Word::len: {
            Value* object = cell(x);
            define(Int, either(isType(object, StringType), [&] {
                Value* impl = load(object, JSString::offsetOfValue());
                slowIf(make(Trunc, make(BitAnd, impl, JSString::isRopeInPointer)));
                require(make(BitAnd, load(impl, StringImpl::flagsOffset(), Int32), StringImpl::flagIs8Bit()));
                return loadSize(impl, StringImpl::lengthMemoryOffset());
            }, [&] { return loadSize(storageOf(object), offsetOfLength); }));
            return instruction.owned.hasArgument(0) ? release(object) : void();
        }
        case Word::isinstance: return handOver(F::callIsInstance, x);
        case Word::type: return handOver(F::callType, x);
        case Word::get: return handOver(F::callDictGet, self);
        case Word::range: return handOver(F::callRange, x);
        case Word::append: return append(boxed(self), x, instruction.owned), define(word(JSValue::encode(None)));
        case Word::pop: {
            Value* storage = writableStorageOf(boxed(self));
            Value* length = make(Sub, notEmpty(load(storage, offsetOfLength, Int32)), 1);
            Value* last = item(storage, make(ZExt32, length));
            Value* result = notEmpty(load(last, 0));
            slowIfLent(boxed(self), { result });
            if (instruction.owned.bits & Ownership::This)
                release(self);
            define(result);
            store(word(0), last, 0);
            return store(length, storage, offsetOfLength);
        }
        case Word::abs:
            return withNumbers(x, x, [&](Value* value, Value*) {
                Value* sign = make(SShr, value, 63);
                computeWithIntegers(F::subtract, make(BitXor, value, sign), sign, bitsOf(x), 1);
            }, [&](Value* value, Value*) { defineFloat(make(Abs, value)); });
        case Word::min: case Word::max:
            return withNumbers(x, y, [&](Value* a, Value* b) { defineInteger(pick(a, b), std::max(bitsOf(x), bitsOf(y))); }, [&](Value* a, Value* b) {
                kindOf(x) == Wide || kindOf(y) == Wide ? emitSlow(instruction) : define(make(Select, make(instruction.callee == Word::min ? LessThan : GreaterThan, b, a), boxed(y), boxed(x)));
            });
        default: break;
        }
        if (guess(x, instruction.nodes[1]) == Guess::Other)
            return emitSlow(instruction);
        if (instruction.callee == Word::int_ && isInteger(kindOf(x)))
            return defineInteger(raw(x), bitsOf(x));
        Value* value = toDouble(x, instruction.nodes[1]);
        if (instruction.callee == Word::int_) {
            require(make(LessThan, make(Abs, value), real(0x1p51)));
            return defineInteger(patchpoint(Int64, Effects::none(), { value }, [](Jit& jit, const Params& params) { jit.truncateDoubleToInt64(params[1].fpr(), params[0].gpr()); }), 52);
        }
        require(make(GreaterEqual, value, instruction.callee == Word::sqrt ? real(0) : value));
        define(Real, instruction.callee == Word::float_ ? value : instruction.callee == Word::sqrt ? make(Sqrt, value)
            : callFloatFunction(static_cast<Word>(static_cast<int>(Word::sinFunction) + static_cast<int>(instruction.callee) - static_cast<int>(Word::sin)), value, value));
    }
    void callAnything(const Instruction& instruction)
    {

        Vector<Value*, 8> arguments(instruction.count, [&](size_t i) { return boxed(instruction.first + i); });
        auto* result = call(Stub::call, instruction.count, { boxed(instruction.a) });
        for (unsigned i = 0; i < arguments.size(); ++i)
            result->append(arguments[i], ValueRep::stackArgument<int32_t>((firstArgumentWord + i) * sizeof(Register)));
        m_proc.requestCallArgAreaSizeInBytes((firstArgumentWord + std::max(instruction.count | 1, guaranteedArgumentCountIncludingThis)) * sizeof(Register));
        define(result);
    }

    Value* truthOf(Reg boolean) { return kindOf(boolean) == Bool ? raw(boolean) : make(BitAnd, make(Trunc, boxed(boolean)), 1); }
    void jumpIf(Value* truth, double probability = 1) { branch(current().opcode == op_jtrue || current().opcode == op_py_jtrue || current().opcode == op_jundefined_or_null ? truth : isZero(truth), probability); }
    Value* cellTest(Reg reg, B3::Opcode opcode, int type) { return make(Trunc, either(isNotCell(boxed(reg)), [&] { return word(0); }, [&] { return make(ZExt32, make(opcode, typeOf(boxed(reg)), type)); })); }

    void move(Reg source)
    {
        if (kindOf(source) == Real && !source.isConstant() && (!find(source)->isDirty || m_function.isPassedOnTwice(m_index)))
            keepIdentityOfNaN(raw(source), [&] { return boxed(source); });
        if (Kind kind = kindOf(source); kind != Unknown && kind != Range && (kind != Wide || current().lazyUntil))
            return define(source.isConstant() || !find(source)->isDirty ? boxed(source) : nullptr, kind, raw(source), bitsOf(source));
        define(boxed(source));
    }
    Value* ownership() { return make(Trunc, boxed(CallFrameSlot::firstArgument)); }
    void letGoOf(Value* value) { call(m_block == m_slow ? Stub::operation : Stub::release, F::letGo, { value }); }
    void reload(Kind kind = Unknown) { define(boxed(current().dst), kind, nullptr, bitsIn(kind)); }

    void emitFast(const Instruction& instruction)
    {
        Reg a = instruction.a, b = instruction.b;
        if (instruction.isArithmetic())
            return compute(instruction);
        if (instruction.isComparison())
            return compare(instruction);
        switch (instruction.opcode) {
        case op_loop_hint: return;
        case op_enter:
            for (Reg reg = vmRegister() - 1; m_function.isNamed(reg); reg -= 1)
                store(word(0), m_frame, reg.offsetInBytes(), FirstSlot + m_function.indexOf(reg));
            return;
        case op_mov: return move(a);
        case op_py_copy: return mayCount(a) && retained(boxed(a), SpecBytecodeTop), move(a);
        case op_py_store: return m_isRare && mayCount(b) ? emitSlow(instruction) : (release(b), move(a));
        case op_py_release: return (&instruction)[-1].moved == a ? void() : m_isRare && mayCount(a) ? emitSlow(instruction) : release(a);
        case op_py_own: return void(either(isZero(make(BitAnd, ownership(), static_cast<int32_t>(instruction.extra))), [&] { return retained(boxed(a)); }, [&] { return word(0); }));
        case op_py_unbind: {
            Value* structure = load(cell(a), JSCell::structureIDOffset(), Int32);
            auto isForm = [&](int i) { return make(Equal, structure, load(vmValue(), OBJECT_OFFSETOF(VM, pythonFormStructures) + i * sizeof(StructureID), Int32, Settings)); };
            when(make(BitOr, isForm(0), isForm(1)), [&] { reload(), goOn(); });
            require(isType(boxed(a), PyCallableType));
            return release(b), define(word(JSValue::encode(None)));
        }
        case op_py_jcounts:
            return !mayCount(a) ? void() : when(cellTest(a, AboveEqual, ObjectType), [&] {
                flushIf([&](Reg reg) { return m_function.isIn(m_function.live, instruction.target, reg); });
                jumpTo(instruction.target, 0.2);
            });
        case op_py_get_field: {
            Value* base = instruction.followsUnpacking ? make(Select, isType(boxed(a), PyTupleType), boxed(a), make(Sub, butterflyOf(boxed(a)), offsetOfTupleItems)) : boxed(a);
            return define(retained(load(base, offsetOfFields + instruction.extra * sizeof(JSValue)), instruction.extra ? SpecHeapTop : SpecBytecodeTop));
        }
        case op_jmp: return jumpTo(instruction.target);
        case op_jtrue: case op_jfalse: return jumpIf(truthOf(a));
        case op_jundefined_or_null: case op_jnundefined_or_null: return jumpIf(make(Equal, make(BitAnd, boxed(a), ~JSValue::UndefinedTag), JSValue::ValueNull));
        case op_jless: return branch(make(LessThan, make(Trunc, boxed(a)), 0));
        case op_jneq_ptr: return branch(make(NotEqual, boxed(a), boxed(b)));
        case op_is_empty: return define(Bool, isZero(boxed(a)));
        case op_is_object: return define(Bool, cellTest(a, AboveEqual, ObjectType));
        case op_is_cell_with_type: return define(Bool, cellTest(a, Equal, instruction.extra));
        case op_not: return define(Bool, isZero(truthOf(a)));
        case op_check_tdz: return exitIf(isZero(boxed(a)));
        case op_get_internal_field: return define(load(boxed(a), offsetOfFields + instruction.extra * sizeof(JSValue)));
        case op_put_internal_field: return storeInto(boxed(a), boxed(a), offsetOfFields + instruction.extra * sizeof(JSValue), b);
        case op_py_put_field: return replaceIn(boxed(a), boxed(a), offsetOfFields + instruction.extra * sizeof(JSValue), b, true);
        case op_switch_imm: {
            BasicBlock* start = m_block;
            auto* cases = start->appendNew<SwitchValue>(m_proc, Origin(), make(Trunc, boxed(a)));
            cases->setFallThrough(start, { m_block = newBlock(), FrequencyClass::Rare });
            exitAt(m_index);
            for (int i = 0; int target : m_function.resumePoints) {
                cases->appendCase(start, SwitchCase(i++, m_block = newBlock()));
                jumpTo(target);
            }
            return;
        }
        case op_ret: {
            Value* result = boxed(a);
            auto* epilogue = patchpoint(Void, Effects::forCall(), { }, [](Jit& jit, const Params&) {
                jit.emitRestoreCalleeSavesFor(&RegisterAtOffsetList::llintBaselineCalleeSaveRegisters());
                jit.emitFunctionEpilogue();
                jit.ret();
            });
            epilogue->append(result, ValueRep::reg(GPRInfo::returnValueGPR));
            epilogue->effects.terminal = true;
            return void(m_block = nullptr);
        }
        case op_py_leave: return instruction.kept.bits ? emitSlow(instruction) : slowIf(make(BelowEqual, fromVM(offsetOfFrameKey), m_frame));
        case op_py_poll: return slowIf(make(Above, fromVM(OBJECT_OFFSETOF(VM, pythonStackLimit)), m_frame));
        case op_py_jtrue: case op_py_jfalse:
            if (Kind kind = kindOf(a); kind != Unknown && kind != Range)
                return jumpIf(kind == Bool ? raw(a) : make(NotEqual, raw(a), kind == Real ? real(0) : word(0)));
            m_slowProbability = 0.5;
            slowIf(make(Above, boxed(a), 0xf));
            return jumpIf(truthOf(a));
        case op_py_for_iter: return iterate(instruction);
        case op_py_get_item: case op_py_put_item: return accessItem(instruction);
        case op_py_unpack: return unpack(instruction);
        case op_py_append: return append(boxed(a), b);
        case op_py_get_attr: case op_py_get_method: case op_py_put_attr: return accessAttribute(instruction);
        case op_py_get_global:
            if (a != b) {
                when(isZero(make(BitOr, load(boxed(a), offsetOfGlobalValue), load(boxed(a), GlobalCell::lazyImportOffset::get()))), [&] {
                    define(retained(notEmpty(load(boxed(b), offsetOfGlobalValue))));
                    goOn();
                });
            }
            return define(retained(notEmpty(load(boxed(a), offsetOfGlobalValue))));
        case op_py_put_global:
            notEmpty(load(boxed(a), offsetOfGlobalValue));
            require(isZero(load(boxed(a), offsetOfGlobalBindings)));
            if (mayCount(b))
                slowIf(cellTest(b, Equal, PyLazyImportType));
            return replaceIn(boxed(a), boxed(a), offsetOfGlobalValue, b);
        case op_py_keyword_callee:
            require(isType(cell(a), PyCallableType));
            return define(boxed(a));
        default: break;
        }
        if (instruction.function == F::is || instruction.function == F::isNot) {
            Value* difference = make(BitXor, boxed(a), boxed(b));
            slowIf(make(Equal, difference, JSValue::UndefinedTag));
            slowIf(make(NotEqual, make(BitAnd, difference, JSValue::NumberTag), 0));
            return conclude(make(instruction.function == F::is ? Equal : NotEqual, difference, 0));
        }
        if (instruction.function == F::implicitSuper) {
            require(make(Equal, boxed(a), fromVM(offsetOf(Word::super))));
            require(make(Equal, load(make(BitOr, loadSize(cell(b), JSCell::structureIDOffset()), fromVM(offsetOf(Word::StructureBase))), Structure::pythonTypeOffset()), 0));
            require(isType(boxed(b), PyCallableType));
            return define(retained(boxed(b), SpecCell));
        }
        instruction.alwaysCalls() || !(instruction.isCall() || instruction.opcode == op_py_build || instruction.opcode == op_py_binary) ? emitSlow(instruction)
            : instruction.isCall() ? callKnown(instruction) : instruction.count ? buildTuple(instruction) : startIteration(instruction);
    }

    void emitSlow(const Instruction& instruction)
    {
        callOperation(instruction);
        TRY_VOID(instruction.moved.isValid() && mayCount(instruction.moved));
        {
            SetForScope index(m_index, m_index + 1);
            call(Stub::release, F::letGo, { boxed(instruction.moved) });
        }
        if (instruction.opcode == op_py_unpack)
            reload();
    }
    void callOperation(const Instruction& instruction)
    {
        Reg a = instruction.a, b = instruction.b, c = instruction.c;
        double probability = m_block == m_slow ? m_slowProbability : 1;
        auto isTrue = [&](Value* result) { return make(BitAnd, make(Trunc, result), 1); };
        switch (instruction.opcode) {
        case op_call: return callAnything(instruction);
        case op_create_this: return define(call(Stub::createThis, instruction.function, { boxed(a) }));
        case op_py_jtrue: case op_py_jfalse: return jumpIf(isTrue(call(Stub::isTrue, instruction.function, { boxed(a) })), probability);
        case op_py_jcompare: case op_py_jis: return conclude(isTrue(call(instruction.function, a, b)), probability);
        case op_py_get_global: return define(call(instruction.function, a));
        case op_py_leave:
            return void(call(Stub::leave, F::leave, { word(instruction.extra), make(BitOr, make(BitAnd, ownership(), instruction.kept.bits), instruction.owned.bits), instruction.extra ? int32(vmRegister().offset() - a.offset()) : nullptr }));
        case op_py_release: return letGoOf(boxed(a));
        case op_py_unbind: return flushIf([&](Reg reg) { return reg == b; }), call(Stub::operation, F::unbind, { make(Add, m_frame, b.offsetInBytes()), boxed(a) }), reload();
        case op_py_put_field: return void(call(Stub::operation, instruction.function, { boxed(a), word(instruction.extra), boxed(b) }));
        case op_py_store: {
            Value* old = boxed(b);
            move(a), flushIf([&](Reg reg) { return reg == b; }), letGoOf(old);
            return reload(kindOf(b));
        }
        case op_py_get_item: return define(call(Stub::getItem, F::getItemAndRemember, { boxed(a), boxed(b) }));
        case op_py_put_item: return define(call(Stub::setItem, F::setItemAndRemember, { boxed(a), boxed(b), boxed(c) }));
        case op_py_get_attr: case op_py_get_method: case op_py_get_super: case op_py_put_attr:
            m_usesCaches = true;
            return define(call(b.isValid() ? Stub::putAttr : c.isValid() ? Stub::getSuper : Stub::getAttr, instruction.function,
                { boxed(a), b.isValid() ? boxed(b) : nullptr, c.isValid() ? boxed(c) : nullptr, nullptr, nullptr, make(Add, m_caches, instruction.extra) }));
        case op_py_build:
            flushIf([&](Reg reg) { return reg >= instruction.first && reg < instruction.first + instruction.count; });
            return define(call(Stub::operation, instruction.function, { make(Add, m_frame, instruction.first.offsetInBytes()), word(instruction.count) }));
        case op_py_for_iter: {
            when(isZero(isNotCell(boxed(b))), [&] { jumpTo(instruction.target + 2, 0.2); });
            Value* result = call(Stub::forIter, F::forIter, { boxed(a), boxed(b) });
            when(isZero(result), [&] { jumpTo(endOfLoop(instruction), 0.1); });
            setIndex(make(Add, boxed(b), make(ZExt32, isInt32(boxed(b)))));
            return define(result);
        }
        default: return define(call(instruction.function, a, b, c));
        }
    }

    const Function& m_function;
    const SteadyStates* m_given;
    Vector<Edge*> m_backEdges;
    AOT::ImageAssembler m_jit;
    AOT::RelocationRecorder m_recorder { m_jit, assemblerPolicy() };
    Procedure m_proc;
    Vector<Point> m_points;
    Vector<Variable*> m_variables;
    SegmentedVector<Edge, 32> m_edges;
    std::priority_queue<std::pair<double, int>> m_queue;
    Vector<unsigned> m_entries;
    Value* m_frame;
    Value* m_caches;
    Value* m_constants;
    BasicBlock* m_block;
    BasicBlock* m_slow { nullptr };
    State m_state;
    int m_index { 0 };
    double m_weight { 1 };
    double m_slowProbability { 0 };
    bool m_isRare { false };
    bool m_versionIsRare { false };
    bool m_didCall { false };
    bool m_usesCaches { false };

    Jit::JumpList m_slowEntry;
};

static std::optional<Compiled> compile(Function& function)
{
    TRY(function.canBeCompiled && function.code.size() * function.registerCount() < 32 * MB);
    function.analyze();
    TRY(function.code[0].isWarm);
    SteadyStates steadyStates = function.hasTypedLoops ? Generator(function, nullptr).steadyStates() : SteadyStates();
    return Generator(function, &steadyStates).compile();
}

} // namespace JSC::Py::Static

namespace JSC::Py {

Vector<uint8_t> compileStatically(std::span<UnlinkedCodeBlock* const> codeBlocks, bool isForImage)
{
    SegmentedVector<Static::Function, 16> functions;
    UncheckedKeyHashSet<uint64_t> hashes;
    for (auto* codeBlock : codeBlocks) {
        auto& function = functions.alloc(codeBlock, isForImage);
        function.canBeCompiled &= hashes.add(function.hash).isNewEntry;
    }
    Vector<std::optional<Static::Compiled>> results(functions.size());
    std::atomic<size_t> next { 0 };
    auto work = [&] {
        for (size_t i; (i = next++) < results.size();)
            results[i] = Static::compile(functions[i]);
    };
    for (auto& thread : Vector<Ref<Thread>>(std::min<size_t>(WTF::numberOfProcessorCores(), results.size()), [&](size_t) { return Thread::create("Python compiler"_s, auto(work), ThreadType::Compiler); }))
        thread->waitForCompletion();

    Static::Stubs stubs;
    uint32_t bucketCount = std::bit_ceil(results.size() * 3 / 2 + 1);
    size_t stubsStart = offsetOfStubs(bucketCount);
    Vector<uint8_t> bytes(FillWith { }, stubsStart, 0);
    auto append = [&](auto& code) {
        bytes.appendVector(code.bytes);
        for (auto& relocation : code.relocations)
            RELEASE_ASSERT(AOT::applyRelocation(bytes.mutableSpan(), bytes.size() - code.bytes.size(), relocation, stubsStart + stubs.offsets[relocation.symbol]));
    };
    append(stubs.code);
    auto word = [&](size_t index) -> uint32_t& { return spanReinterpretCast<uint32_t>(bytes.mutableSpan().first(stubsStart))[index]; };
    word(0) = bucketCount;
    size_t nextLines = bytes.size();
    for (auto& result : results)
        result ? bytes.appendVector(result->lines) : void();
    for (auto& result : results) {
        auto& [header, entries, code, lines] = *TRY_OR(continue, result ? &*result : nullptr);
        bytes.insertFill(bytes.size(), 0, -(bytes.size() + sizeof(StaticFunction::Extent) + entries.sizeInBytes()) % 16);
        bytes.append(asByteSpan(StaticFunction::Extent(code.bytes.size(), bytes.size() - std::exchange(nextLines, nextLines + lines.size()), lines.size())));
        bytes.append(asBytes(entries.span()));
        bytes.append(asByteSpan(header));
        uint32_t bucket = header.hash;
        while (word(1 + (bucket &= bucketCount - 1)))
            ++bucket;
        word(1 + bucket) = bytes.size();
        append(code);
    }
    return bytes;
}

JSValue compileProgram(PyList* program)
{
    DeferGC deferGC(vm());
    SetForScope linksLikeStaticCode(rt().linksLikeStaticCode, true);
    Vector<UnlinkedCodeBlock*> codeBlocks;
    PyDict* globals = newDict();
    for (JSValue pair : program->span()) {
        auto* code = as<PyCode>(asTuple(pair)->at(0));
        code->linkCount = 0;
        codeBlocks.append(TRY(translate(LinkedCode::link(code, globals, rt().builtins), static_cast<Form>(asTuple(pair)->at(1).asInt32()))));
    }
    return newBytes(compileStatically(codeBlocks.span(), true).span());
}

} // namespace JSC::Py

#endif // ENABLE(AOT)
