#include "config.h"
#include "PyStaticCode.h"

#include "BytecodeStructs.h"
#include "CompleteSubspaceInlines.h"
#include "FunctionCodeBlock.h"
#include "LLIntData.h"
#include "UnlinkedFunctionCodeBlock.h"
#include <wtf/OSAllocator.h>

namespace JSC::Py {

static uintptr_t& word(Word word) { return vm().pythonWords[static_cast<unsigned>(word)]; }
static SYSV_ABI void prepareMethodForm(PyFunction* function)
{
    DeferGCForAWhile deferGC(vm());
    FunctionExecutable* executable = function->methodForm()->jsExecutable();
    CodeBlock* codeBlock = nullptr;
    executable->prepareForExecution<FunctionExecutable>(vm(), function->methodForm(), global(), CodeSpecializationKind::CodeForCall, codeBlock);
    RELEASE_ASSERT(executable->entrypointFor(CodeSpecializationKind::CodeForCall, ArityCheckMode::MustCheckArity));
}
static SYSV_ABI void writeBarrier(JSCell* cell) { vm().writeBarrierSlowPath(cell); }
static SYSV_ABI EncodedJSValue boxOddFloat(double value) { return JSValue::encode(pyFloat(std::isnan(value) ? copysign(PNaN, value) : value)); }
static SYSV_ABI EncodedJSValue boxLargeInt(int64_t value) { return JSValue::encode(pyInt(value)); }
template<double function(double, double)> static SYSV_ABI double adapt(double x, double y) { return function(x, y); }
template<double function(double)> static SYSV_ABI double adapt(double x, double) { return function(x); }

void initializeWords()
{
    Bytes code;
#if ENABLE(AOT)
    code = AOT::pythonCodeOfImage();
#endif
    if (constexpr size_t room = 1 * GB; Options::compilePythonStatically())
        code = { static_cast<uint8_t*>(OSAllocator::reserveUncommitted(room, OSAllocator::UnknownUsage, nullptr, true, true)), sizeof(StaticFunction) };
    TRY_VOID(rt().linksLikeStaticCode = !code.empty());
    auto set = [](Word name, auto value) { word(name) = std::bit_cast<uintptr_t>(value); };
    for (auto [name, trampoline] : { std::pair { Word::Throw, llint_throw_from_slow_path_trampoline }, { Word::Complete, py_complete_instruction_trampoline }, { Word::Reload, py_reload_frame_trampoline }, { Word::SlowEntry, py_arity_check } })
        set(name, LLInt::getCodePtr<JSEntryPtrTag>(trampoline).taggedPtr());
    set(Word::PrepareMethodForm, &prepareMethodForm);
    set(Word::WriteBarrier, &writeBarrier);
    set(Word::Retain, &retainSlow);
    set(Word::BoxFloat, &boxOddFloat);
    set(Word::BoxInt, &boxLargeInt);
    set(Word::Power, &adapt<floatPower>);
    set(Word::FloorDivide, &adapt<floatFloorDivide>);
    set(Word::Remainder, &adapt<floatMod>);
#define SET(name) set(Word::name##Function, &adapt<::name>);
    FOR_EACH_PY_FLOAT_FUNCTION(SET)
#undef SET
#define SET(text, name) set(Word::name, ty().name);
    FOR_EACH_PY_KNOWN_TYPE(SET)
#undef SET
    set(Word::StructureBase, structureIDBase());
    set(Word::TupleHeader, static_cast<uint64_t>(rt().tupleStructure->typeInfoBlob()) << 32 | rt().tupleStructure->id().bits());
    set(Word::CodeStart, code.data());
    set(Word::CodeSize, code.size());
    for (unsigned step = 1; step <= maxAllocationStep; ++step)
        (&word(Word::Allocators))[step] = std::bit_cast<uintptr_t>(vm().cellSpace().allocatorFor(step * MarkedSpace::sizeStep, AllocatorForMode::EnsureAllocator).localAllocator());
}

void noteIfKnown(PyBuiltin* function)
{
    switch (function->def->id) {
#define CASE(owner, name) case nativeID(#owner "." #name): return void(word(Word::name) = std::bit_cast<uintptr_t>(immortal(function)));
    FOR_EACH_PY_KNOWN_NATIVE(CASE)
#undef CASE
    }
}

unsigned offsetOfCaches(MetadataTable* table)
{
    auto offsetOf = [&](auto* metadata) { return std::bit_cast<uintptr_t>(metadata) - std::bit_cast<uintptr_t>(table); };
    return table ? std::min({ offsetOf(table->get<OpPyGetAttr::Metadata>()), offsetOf(table->get<OpPyGetMethod::Metadata>()), offsetOf(table->get<OpPyGetSuper::Metadata>()), offsetOf(table->get<OpPyPutAttr::Metadata>()) }) : 0;
}

uint64_t hashOf(UnlinkedCodeBlock* codeBlock, unsigned offsetOfCaches)
{
    uint64_t hash = offsetOfCaches;
    auto add = [&](uint64_t value) {
        UInt128 product = static_cast<UInt128>(hash ^ value ^ 0x2d358dccaa6c78a5ULL) * 0x8bb84b93962eacc9ULL;
        hash = static_cast<uint64_t>(product) ^ static_cast<uint64_t>(product >> 64);
    };
    PyCode* code = as<LinkedCode>(codeBlock->constantRegisters()[0].get())->code;
    for (Bytes bytes : { Bytes { static_cast<const uint8_t*>(codeBlock->instructions().rawPointer()), codeBlock->instructions().size() }, code->code->span(), code->exceptionTable->span() }) {
        for (add(bytes.size()); bytes.size() >= 8; skip(bytes, 8))
            add(WTF::unalignedLoad<uint64_t>(bytes.data()));
        std::ranges::for_each(bytes, add);
    }
    for (unsigned count : { codeBlock->numParameters(), codeBlock->numVars(), codeBlock->numCalleeLocals(), codeBlock->pythonArgumentCountIncludingThis(), static_cast<unsigned>(code->slotCount()) })
        add(count);
    for (auto& constant : codeBlock->constantRegisters())
        add(constant.get() && constant.get().isCell() ? constant.get().asCell()->type() : JSValue::encode(constant.get()));
    for (JSValue name : *code->names)
        add(implOf(asStr(name))->hash());
    return hash;
}

static const StaticFunction* find(const uint8_t* code, uint64_t hash)
{
    auto* buckets = reinterpret_cast<const uint32_t*>(code) + 1;
    for (uint32_t index = hash, count = buckets[-1]; count && buckets[index &= count - 1]; ++index) {
        if (auto* function = reinterpret_cast<const StaticFunction*>(code + buckets[index]) - 1; function->hash == hash)
            return function;
    }
    return nullptr;
}

Ref<JITCode> codeWithoutJIT(CodeBlock* codeBlock)
{
    if (auto* code = std::bit_cast<uint8_t*>(word(Word::CodeStart)); code && !isInstrumented(codeBlock)) {
        LinkedCode* linked = LinkedCode::of(codeBlock);
        bool isMethodCalledAsFunction = (linked->code->flags & CO_METHOD) && linked->code->argCount && linked->formOf(codeBlock->ownerExecutable()) == Form::Plain;
#if ENABLE(AOT)
        if (auto* unlinked = codeBlock->unlinkedCodeBlock(); Options::compilePythonStatically()) [[unlikely]] {
            auto bytes = compileStatically({ &unlinked, !isMethodCalledAsFunction }, false);
            memcpy(code += word(Word::CodeSize), bytes.span().data(), bytes.size());
            MacroAssembler::cacheFlush(code, bytes.size());
            word(Word::CodeSize) += roundUpToMultipleOf<16>(bytes.size());
        }
#endif
        auto* function = find(code, hashOf(codeBlock->unlinkedCodeBlock(), offsetOfCaches(codeBlock->metadataTable())));
        if (!function && isMethodCalledAsFunction)
            function = reinterpret_cast<const StaticFunction*>(code + offsetOfStubs(*reinterpret_cast<uint32_t*>(code))) - 1;
        if (function) {
            dataLogLnIf(Options::verboseOSR(), "Machine code for ", *codeBlock, " at ", RawPointer(function->code()));
            auto entry = CodePtr<JSEntryPtrTag>::fromUntaggedPtr(const_cast<uint8_t*>(function->code()));
            return adoptRef(*new DirectJITCode(MacroAssemblerCodeRef<JSEntryPtrTag>::createSelfManagedCodeRef(entry), entry, JITType::InterpreterThunk, JITCode::ShareAttribute::Shared));
        }
        dataLogLnIf(Options::verboseOSR(), "No machine code for ", *codeBlock);
    }
    static NeverDestroyed<Ref<JITCode>> interpreter = adoptRef(*new DirectJITCode(LLInt::getCodeRef<JSEntryPtrTag>(py_prologue), LLInt::getCodePtr<JSEntryPtrTag>(py_arity_check), JITType::InterpreterThunk, JITCode::ShareAttribute::Shared));
    return interpreter.get();
}

const StaticFunction* staticFunctionOf(CodeBlock* codeBlock)
{
    auto entry = std::bit_cast<uintptr_t>(untagCodePtr<JSEntryPtrTag>(codeBlock->jitCode()->addressForCall()));
    return entry - word(Word::CodeStart) < word(Word::CodeSize) ? std::bit_cast<const StaticFunction*>(entry) - 1 : nullptr;
}

const void* staticEntry(CallFrame* callFrame, unsigned bytecodeOffset)
{
    auto* function = TRY(staticFunctionOf(callFrame->codeBlock()));
    callFrame->uncheckedR(vmRegister()) = JSValue();
    vm().writeBarrier(callFrame->codeBlock()); // The interpreter fills its profiles.
    auto entry = std::ranges::find(function->entries(), bytecodeOffset, &StaticFunction::Entry::bytecodeOffset);
    TRY(entry != function->entries().end() && reinterpret_cast<uint8_t*>(callFrame) - function->frameSize >= vm().softStackLimit());
    return tagCodePtr<JSEntryPtrTag>(function->code() + entry->offset);
}

void leaveStaticCode(CallFrame* target)
{
    TRY_VOID(runsStaticCode(target));
    target->uncheckedR(vmRegister()) = JSValue();
    forEachRunningFrame([&](CallFrame* callFrame, CallFrame* callee) {
        if (callFrame == target && callee)
            returnToInterpreter(callee);
    });
}

} // namespace JSC::Py
