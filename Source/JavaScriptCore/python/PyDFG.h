#pragma once

#if ENABLE(DFG_JIT)

#include "CodeOrigin.h"
#include "DFGNodeFlags.h"
#include "ExitKind.h"
#include "InlineCallFrame.h"
#include "Operands.h"
#include "OperationResult.h"
#include "PyHooks.h"
#include "SpeculatedType.h"

// What the optimizing compilers know of Python.

namespace JSC {

class CCallHelpers;
class ExecutableBase;
class InlineWatchpointSet;
class Structure;

namespace DFG {
class Graph;
class PromotedLocationDescriptor;
struct AbstractValue;
struct Node;
struct OSRExitBase;
}

namespace Py {

// macro(name, representation of the result, type of the result, reads, writes, may exit)
#define FOR_EACH_PY_INTRINSIC(macro) \
    macro(FloorDivide, Int32, SpecInt32Only, 0, 0, true) \
    macro(Remainder, Int32, SpecInt32Only, 0, 0, true) \
    macro(LeftShift, Int32, SpecInt32Only, 0, 0, true) \
    macro(RightShift, Int32, SpecInt32Only, 0, 0, true) \
    macro(WideFloorDivide, Int52, SpecInt52Any, 0, 0, true) \
    macro(WideRemainder, Int52, SpecInt52Any, 0, 0, true) \
    macro(WideLeftShift, Int52, SpecInt52Any, 0, 0, true) \
    macro(WideRightShift, Int52, SpecInt52Any, 0, 0, true) \
    macro(WideBitAnd, Int52, SpecInt52Any, 0, 0, false) \
    macro(WideBitOr, Int52, SpecInt52Any, 0, 0, false) \
    macro(WideBitXor, Int52, SpecInt52Any, 0, 0, false) \
    macro(FloatFunction, Double, SpecDoubleReal, 0, 0, true) /* Calls the payload. Exits unless the result is finite. */ \
    macro(FloatMin, Double, SpecFullDouble, 0, 0, false) \
    macro(FloatMax, Double, SpecFullDouble, 0, 0, false) \
    macro(FreshNaN, Double, SpecFullDouble, Identities, Identities, false) \
    macro(CheckTrue, Nothing, SpecNone, 0, 0, true) /* The payload is the kind of exit, if not PyFailure. */ \
    macro(CheckFalse, Nothing, SpecNone, 0, 0, true) \
    macro(WrapIndex, Int32, SpecInt32Only, 0, 0, false) \
    macro(RangeLength, Int32, SpecInt32Only, 0, 0, true) \
    macro(TupleStorage, Storage, SpecNone, 0, 0, false) \
    macro(LoadSize, Int32, SpecInt32Only, Tables, 0, true) /* The payload is the offset. */ \
    macro(LoadByte, Int32, SpecInt32Only, Tables, 0, true) \
    macro(StoreByte, Nothing, SpecNone, Tables, Tables, true) \
    macro(LoadInt, Int32, SpecInt32Only, Tables, 0, true) /* The payload is the type code of the array. */ \
    macro(LoadWideInt, Int52, SpecInt52Any, Tables, 0, true) \
    macro(LoadFloat, Double, SpecDoubleReal, Tables, 0, true) \
    macro(StoreNumber, Nothing, SpecNone, Tables, Tables, true) \
    macro(HasSameBits, Boolean, SpecBoolean, 0, 0, false) \
    macro(HasDefinition, Boolean, SpecBoolean, 0, 0, false) \
    macro(LastValue, JS, SpecHeapTop, Everything, 0, false) /* Of the entry that an iterator has just passed. */ \
    macro(ListPop, JS, SpecHeapTop, Lists, Lists, true) \
    macro(NextBirth, JS, SpecBytecodeDouble, Identities, Identities, false) \
    macro(SwapHandledException, JS, SpecObject | SpecOther, Context, Context, false) \
    macro(CheckNoInterrupt, Nothing, SpecNone, 0, Order, true) \
    macro(IsInterrupted, Boolean, SpecBoolean, 0, Order, false) \
    macro(Hold, Nothing, SpecNone, 0, Order, false) /* Stores a temporary where the runtime finds it. The payload is the StackAccessData. */ \
    macro(Expect, Nothing, SpecNone, 0, Order, true) /* Becomes a check that the value does not count, if it never has. */ \
    macro(CheckAtom, Nothing, SpecNone, 0, 0, true) \
    macro(CheckNotLazy, Nothing, SpecNone, 0, 0, true) \
    macro(CheckFlags, Nothing, SpecNone, 0, 0, true) /* The payload is the flag that a cell must not have. */ \
    macro(CheckMode, Nothing, SpecNone, 0, 0, true) /* If it is a view of a buffer. The payload is the kind of exit, and above it the bits that must be clear. */ \
    macro(CheckNotOverloaded, Nothing, SpecNone, Types, 0, true) /* The payload is the Operator. */ \
    macro(Retain, Nothing, SpecNone, 0, Order, false) /* Value, and what the caller has handed over. The payload is a Counting. */ \
    macro(Release, Nothing, SpecNone, 0, Order, false) \
    macro(Borrow, Nothing, SpecNone, 0, Order, true) /* Takes a retain back. */ \
    macro(HasToSettle, Boolean, SpecBoolean, 0, Order, false) \
    macro(HasFrameObject, Boolean, SpecBoolean, Context, 0, false) /* The payload is the depth of inlining. */ \
    macro(IsCounting, Boolean, SpecBoolean, Types, 0, false) \
    macro(IsSpecial, Boolean, SpecBoolean, Types, 0, false) /* The payload is the flag. */ \
    macro(OrNone, JS, SpecHeapTop, 0, 0, false) /* The value if the condition is the payload. */ \
    macro(Lend, Nothing, SpecNone, 0, Order, true) \
    macro(IsUnique, Boolean, SpecBoolean, 0, Order, false) \
    macro(TakesThis, Boolean, SpecBoolean, Types, 0, false) \
    macro(SetCount, Nothing, SpecNone, 0, Order, false) /* Of a new object, which makes a list of an array. */ \
    macro(ExitAtRandom, Nothing, SpecNone, 0, Order, true) \
    macro(CheckNoSurrogates, Nothing, SpecNone, 0, 0, true) /* From here on, there is a slow path that can collect garbage. */ \
    macro(IsSame, Boolean, SpecBoolean, 0, 0, false) \
    macro(IsTrue, Boolean, SpecBoolean, Everything, 0, true) \
    macro(TypeOf, JS, SpecObject, Types, 0, false) \
    macro(ListAppend, Nothing, SpecNone, Lists, Lists, true) /* Like all stores, it does not count. */

enum class Intrinsic : uint8_t {
#define DECLARE(name, ...) name,
    FOR_EACH_PY_INTRINSIC(DECLARE)
#undef DECLARE
};

struct IntrinsicInfo {
    const char* name;
    DFG::NodeFlags result;
    SpeculatedType type;
    uint8_t reads;
    uint8_t writes;
    bool mayExit;
};
const IntrinsicInfo& infoOf(Intrinsic);
std::pair<uint8_t, uint8_t> readsAndWritesOf(DFG::Node*); // PyIntrinsic, PyTry and PyTryVarargs

// The OpInfo of the nodes.
struct NodeData {
    NodeData(Operation operation, auto payload) : kind(static_cast<uint8_t>(operation)), payload((uint64_t)payload) { }
    NodeData(Intrinsic intrinsic, auto payload) : kind(static_cast<uint8_t>(intrinsic)), payload((uint64_t)payload) { }
    Operation operation() const { return static_cast<Operation>(kind); }
    Intrinsic intrinsic() const { return static_cast<Intrinsic>(kind); }
    template<typename T> T* pointer() const { return reinterpret_cast<T*>(payload); }
    uint64_t kind : 8;
    uint64_t payload : 56;
};

constexpr SpeculatedType SpecFloat = SpecNonIntAsDouble | SpecDoublePureNaN;
inline bool isFloatSpeculation(SpeculatedType type) { return isSubtypeSpeculation(type, SpecFloat); }
constexpr uint64_t immutableField = 1ULL << 32, lengthOfTuple = 3ULL << 32; // In the OpInfo of GetInternalField and PutInternalField.
JSCell* guaranteeOfBoundary(VM&);
constexpr SpeculatedType SpecCounting = (SpecObject & ~SpecPyRange) | SpecCellOther;
inline SpeculatedType typesThatMayOverload(Operator op)
{
    constexpr SpeculatedType neverFalsy = SpecPyDict | SpecPyTuple;
    return op.kind >= op.Test ? SpecObject & ~neverFalsy : op.asksBase() ? SpecObject & ~SpecProxyObject : SpecObject;
}
constexpr SpeculatedType SpecQuickToDie = SpecPyInstance | SpecPyTuple | SpecArray;
constexpr SpeculatedType SpecAtom = SpecBytecodeTop & ~(SpecObject | SpecCellOther);
constexpr unsigned minFrameSize = 80;
constexpr uint64_t signBit = 1ULL << 63;
constexpr uint64_t firstOddMagnitude = (1ULL << 51) - 1; // Integral floats below it take the short way in and out of their boxes.
constexpr uint64_t firstLargeFloat = std::bit_cast<uint64_t>(0x1p51) + 1; // From here to infinity, a float is boxed like any double.
constexpr uint64_t largeFloatCount = JSValue::IntegralFloatBase - firstLargeFloat;
constexpr uint64_t notUnboxed = ~0ULL;

struct TypeCode {
    unsigned log2Size() const { return (code | 32) == 'b' ? 0 : (code | 32) == 'h' ? 1 : (code | 32) == 'i' || code == 'f' ? 2 : 3; }
    bool isSigned() const { return code & 32; }
    int64_t min() const { return isSigned() ? INT64_MIN >> (64 - (8 << log2Size())) : 0; }
    uint64_t range() const { return UINT64_MAX >> (64 - (8 << log2Size()) ?: !isSigned()); } // As far as signed numbers go.
    uint64_t code;
};

struct Counting {
    enum Death : uint8_t { IsUnexpected, IsQuiet /* Both exit otherwise. */, IsSettledLater, IsHarmless };
    Counting(uint64_t payload) : bit(payload), death(static_cast<Death>(payload >> 32 & 3)), mayBeEmpty(payload >> 34 & 1) { }
    operator uint64_t() const { return static_cast<uint32_t>(bit) | static_cast<uint64_t>(death | mayBeEmpty << 2) << 32; }
    bool exits() const { return death <= IsQuiet; }
    int32_t bit; // Of a parameter.
    Death death;
    bool mayBeEmpty;
};
// The first tmps tell an exit what has not been retained yet, and what the instruction has not released yet. A number is the bit of the next one.
constexpr unsigned maxPendingRetains = 16, maxPendingReleases = 32, numberOfAdjustments = maxPendingRetains + maxPendingReleases;
inline bool isAdjustment(Operand operand) { return operand.isTmp() && static_cast<unsigned>(operand.value()) < numberOfAdjustments; }
inline unsigned firstTmpOf(InlineCallFrame* inlineCallFrame) { return inlineCallFrame ? inlineCallFrame->tmpOffset : numberOfAdjustments; }
bool mayDieQuietly(DFG::Node* value);
bool neverFails(DFG::Node*);
bool borrowsResult(DFG::Node*);
bool clobbersExitState(DFG::Node*);
Operand slotOfTemporary(DFG::Graph&, CodeOrigin, unsigned index);
bool chooseTemporariesToHold(DFG::Graph&);
bool placeCounting(DFG::Graph&);
std::optional<Vector<DFG::PromotedLocationDescriptor>> referencesOf(DFG::Graph&, DFG::Node* allocation, Structure*); // If releasing them is all there is to its death.
bool hasToBeClosed(DFG::Graph&, DFG::Node* allocation); // Unless it has finished.
bool finishes(DFG::Node* firstField);
bool isAtom(DFG::Node* value);
void setCount(JSCell* materialized, unsigned);

enum class Arithmetic : uint8_t { Generic, Int32, Int52, Double };
Arithmetic arithmeticFor(DFG::Graph&, DFG::Node*);
SpeculatedType predict(DFG::Graph&, DFG::Node*);
void chooseFormats(DFG::Graph&);
void flushVariablesBeforeLoops(DFG::Graph&);
bool execute(DFG::Graph&, DFG::Node*, const DFG::AbstractValue* children[3], DFG::AbstractValue& result); // Whether the node has no effect.
bool isRedundant(DFG::Graph&, DFG::Node* intrinsic, const DFG::AbstractValue& operand, const DFG::AbstractValue& other);
JSValue constantField(DFG::Node*, const DFG::AbstractValue& base);
JSValue fieldIfAny(JSCell*, unsigned index); // A check that it is the right kind of object may be bound to fail.
bool canRelyOnCodeOf(DFG::Graph&, ExecutableBase*); // The function has to be asked for its executable again afterwards.
bool watch(DFG::Graph&, JSCell* owner, InlineWatchpointSet&);
const void* functionFor(VM&, DFG::Node*);
unsigned indexOfPayload(DFG::Node*); // Among the arguments of the function.
ExitKind exitKindOf(DFG::Node*); // Of checks and attempts.
const void* attributeThunkFor(VM&, Operation);
void dump(PrintStream&, DFG::Node*);

JSValue boxFloat(double); // As compiled code does it.
std::optional<double> unboxFloat(JSValue);
JSCell* newFieldObject(VM&, Structure*, unsigned fieldCount);
JSC_DECLARE_NOEXCEPT_JIT_OPERATION(operationBoxFloat, EncodedJSValue, (VM*, double));
JSC_DECLARE_NOEXCEPT_JIT_OPERATION(operationUnboxFloat, uint64_t, (EncodedJSValue, SpeculatedType wanted));
JSC_DECLARE_NOEXCEPT_JIT_OPERATION(operationNewFieldObject, JSCell*, (VM*, Structure*, unsigned fieldCount));
JSC_DECLARE_NOEXCEPT_JIT_OPERATION(operationMayOverload, size_t, (EncodedJSValue, EncodedJSValue, unsigned));
JSC_DECLARE_NOEXCEPT_JIT_OPERATION(operationLend, size_t, (JSCell*));
JSC_DECLARE_NOEXCEPT_JIT_OPERATION(operationHasNoSurrogates, size_t, (VM*, JSCell*));
JSC_DECLARE_NOEXCEPT_JIT_OPERATION(operationRetain, size_t, (JSCell*));
JSC_DECLARE_NOEXCEPT_JIT_OPERATION(operationRelease, size_t, (JSCell*, unsigned unretainedCount));
bool canEnter(CallFrame*, CodeBlock* optimized);
bool didFailToEnterLoop(CodeBlock* optimized); // Whether it would now be compiled differently.
void emitPrologue(DFG::Graph&, CCallHelpers&);
void emitExitPrologue(VM&, CCallHelpers&, const DFG::OSRExitBase&);
void emitAdjustments(CCallHelpers&, EncodedJSValue* tmps, const ScopedLambda<JSValue(unsigned)>& constantOrEmpty);
void emitExitEpilogue(VM&, CCallHelpers&, const DFG::OSRExitBase&);

} // namespace Py

} // namespace JSC

#endif // ENABLE(DFG_JIT)
