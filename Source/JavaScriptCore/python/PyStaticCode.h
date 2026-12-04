#pragma once

#include "CCallHelpers.h"
#include "PyRemoteDebugging.h"

// Machine code that is made ahead of time. Its frames are those of the interpreter, which can take over at any instruction.

namespace JSC::Py {

#define FOR_EACH_PY_FLOAT_FUNCTION(macro) macro(sin) macro(cos) macro(tan) macro(atan) macro(exp) macro(log)
#define FOR_EACH_PY_KNOWN_NATIVE(macro) \
    macro(builtins, len) macro(builtins, isinstance) macro(builtins, abs) macro(builtins, min) macro(builtins, max) macro(list, append) macro(list, pop) macro(dict, get) macro(math, sqrt) \
    macro(math, sin) macro(math, cos) macro(math, tan) macro(math, atan) macro(math, exp) macro(math, log)
#define FOR_EACH_PY_KNOWN_TYPE(macro) macro(range, range) macro(int, int_) macro(float, float_) macro(type, type) macro(super, super)

constexpr unsigned maxAllocationStep = 8;

// What VM::pythonWords holds.
enum class Word : uint8_t {
    Throw, Complete, Reload, SlowEntry, PrepareMethodForm, WriteBarrier, Retain, OwnedOperands, BoxFloat, BoxInt, Power, FloorDivide, Remainder,
#define DECLARE(name) name##Function,
    FOR_EACH_PY_FLOAT_FUNCTION(DECLARE)
#undef DECLARE
    StructureBase, TupleHeader, CodeStart, CodeSize, Allocators, LastAllocator = Allocators + maxAllocationStep,
#define DECLARE(owner, name) name,
    FOR_EACH_PY_KNOWN_NATIVE(DECLARE) FOR_EACH_PY_KNOWN_TYPE(DECLARE)
#undef DECLARE
    Count
};
constexpr Word firstKnownCallee = Word::len;
static_assert(static_cast<size_t>(Word::Count) <= std::extent_v<decltype(VM::pythonWords)>);

// The code starts with the number of buckets, then the offset of a function or 0 for each. This precedes the function.
struct StaticFunction {
    struct Entry {
        uint32_t bytecodeOffset;
        uint32_t offset;
    };
    const uint8_t* code() const { return reinterpret_cast<const uint8_t*>(this + 1); }
    std::span<const Entry> entries() const { return { reinterpret_cast<const Entry*>(this) - entryCount, entryCount }; }
    // Pairs of differences: where code for another line starts, and the offset of its bytecode.
    struct Extent {
        uint32_t size, distanceFromLines, sizeOfLines;
    };
    static const Extent* extentOf(const StaticFunction* function, uint32_t entryCount) { return reinterpret_cast<const Extent*>(reinterpret_cast<const Entry*>(function) - entryCount) - 1; }
    uint64_t hash;
    uint32_t frameSize;
    uint32_t entryCount;
};
inline size_t offsetOfStubs(uint32_t bucketCount) { return roundUpToMultipleOf<16>((bucketCount + 1) * sizeof(uint32_t)) + sizeof(StaticFunction); } // The first one is a function without entries.
constexpr unsigned guaranteedArgumentCountIncludingThis = 11; // What every call leaves room for.

inline VirtualRegister vmRegister() { return virtualRegisterForLocal(CodeBlock::llintBaselineCalleeSaveSpaceAsVirtualRegisters()); } // Anything else in it hands the frame to the interpreter.
inline bool runsStaticCode(CallFrame* callFrame) { return callFrame->uncheckedR(vmRegister()).pointer() == &vm(); }
const StaticFunction* staticFunctionOf(CodeBlock*);
void leaveStaticCode(CallFrame*);
void returnToInterpreter(CallFrame* callee);
void initializeWords();
void noteIfKnown(PyBuiltin*);
uint64_t hashOf(UnlinkedCodeBlock*, unsigned offsetOfCaches);
unsigned offsetOfCaches(MetadataTable*);
UnlinkedFunctionCodeBlock* translate(LinkedCode*, Form);
Vector<uint8_t> compileStatically(std::span<UnlinkedCodeBlock* const>, bool isForImage);
JSValue compileProgram(PyList* codesAndForms);

void emitGetAttr(CCallHelpers&, Operation, const ScopedLambda<void()>& tailCall);
// These jump if the runtime has to do it.
CCallHelpers::JumpList emitRetain(CCallHelpers&, GPRReg value, GPRReg scratch, SpeculatedType = SpecBytecodeTop, TagRegistersMode = HaveTagRegisters);
CCallHelpers::JumpList emitRelease(CCallHelpers&, GPRReg value, GPRReg scratch, SpeculatedType = SpecBytecodeTop, TagRegistersMode = HaveTagRegisters);
CCallHelpers::JumpList loadCount(CCallHelpers&, GPRReg value, GPRReg count, SpeculatedType = SpecBytecodeTop, TagRegistersMode = HaveTagRegisters); // Jumps if there is none.
CCallHelpers::JumpList branchIfForeign(CCallHelpers&, GPRReg cell, GPRReg scratch);
CCallHelpers::JumpList branchIfTakesThis(CCallHelpers&, VM&, GPRReg callee, GPRReg scratch);
CCallHelpers::JumpList emitCounting(CCallHelpers&, VM&, bool retains, struct Counting, GPRReg value, GPRReg ownership, GPRReg scratch, SpeculatedType);
void emitQuickDeath(CCallHelpers&, GPRReg cell, const ScopedLambda<void(GPRReg)>& loadStructure);
CCallHelpers::Jump branchIfDiesQuickly(CCallHelpers&, VM&, GPRReg cell, GPRReg scratch);
void emitLeave(CCallHelpers&, const ScopedLambda<void()>& tailCall);
void emitPutAttr(CCallHelpers&, const ScopedLambda<void()>& tailCall);

} // namespace JSC::Py
