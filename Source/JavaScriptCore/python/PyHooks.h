#pragma once

#include "BytecodeIndex.h"
#include "EnumerationMode.h"
#include "JSCJSValue.h"
#include "LineColumn.h"
#include "StructureID.h"
#include "VirtualRegister.h"
#include <wtf/ScopedLambda.h>

// What the rest of the engine knows of Python.

namespace JSC {

class ArrayBuffer;
class CallFrame;
class JSArrayBufferView;
class CodeBlock;
class JITCode;
class JSFunction;
class JSGlobalObject;
class FreeList;
class MarkedBlock;
class PropertyNameArrayBuilder;
class SlotVisitor;
class UnlinkedFunctionCodeBlock;
class VM;

// The metadata of the instructions that access attributes.
struct PyAttributeCache {
    struct Entry {
        StructureID structureID;
        int32_t offset; // In bytes from the object or, if negative, from the butterfly. 0: ask the cell. Odd: ~(2 * the index into a tuple), or a store that needs more room.
        union {
            JSCell* cell;
            StructureID newStructureID; // Of a store with an offset.
        };
    };
    WTF_DEPRECATED_MAKE_STRUCT_FAST_ALLOCATED(PyAttributeCache);
    enum Flag : uintptr_t { TookSlowPath = 1, IsMegamorphic = 2 };
    static constexpr unsigned capacityOfMore = 7;
    ~PyAttributeCache() { fastFree(more()); }
    Entry* more() const { return std::bit_cast<Entry*>(moreAndFlags & ~7ULL); } // Ends with an unused entry, whose cell is for whatever is not found.
    Entry first { };
    uintptr_t moreAndFlags { 0 };
};

namespace AOT {
std::span<const uint8_t> pythonCodeOfImage();
}

namespace Py {

// The functions that bytecode calls. The first are in the order of the operands of BINARY_OP, COMPARE_OP, CONVERT_VALUE and CALL_INTRINSIC.
#define FOR_EACH_PY_OPERATION(macro) \
    macro(add) macro(bitAnd) macro(floorDivide) macro(leftShift) macro(matrixMultiply) macro(multiply) macro(remainder) macro(bitOr) macro(power) macro(rightShift) macro(subtract) \
    macro(trueDivide) macro(bitXor) macro(inPlaceAdd) macro(inPlaceBitAnd) macro(inPlaceFloorDivide) macro(inPlaceLeftShift) macro(inPlaceMatrixMultiply) macro(inPlaceMultiply) \
    macro(inPlaceRemainder) macro(inPlaceBitOr) macro(inPlacePower) macro(inPlaceRightShift) macro(inPlaceSubtract) macro(inPlaceTrueDivide) macro(inPlaceBitXor) macro(getItem) \
    macro(compareLT) macro(compareLE) macro(compareEQ) macro(compareNE) macro(compareGT) macro(compareGE) macro(testLT) macro(testLE) macro(testEQ) macro(testNE) macro(testGT) macro(testGE) \
    macro(strObject) macro(reprObject) macro(ascii) \
    macro(printExpression) macro(importStar) macro(stopIterationError) macro(wrapAsyncValue) macro(positive) macro(listToTuple) macro(makeTypeVar) macro(makeParamSpec) macro(makeTypeVarTuple) \
    macro(subscriptGeneric) macro(makeTypeAlias) \
    macro(prepareReraiseStar) macro(makeTypeVarWithBound) macro(makeTypeVarWithConstraints) macro(setFunctionTypeParams) macro(setTypeParamDefault) \
    macro(enter) macro(leave) macro(poll) macro(instrument) macro(completeInstruction) macro(completeSpecialCall) macro(callFromJS) macro(toBool) macro(is) macro(isNot) macro(contains) macro(doesNotContain) macro(negative) macro(invert) macro(length) macro(typeOf) macro(tracebackOf) macro(valuesOf) \
    macro(setItem) macro(delItem) macro(getSlice) macro(delAttr) macro(formatObject) macro(unpack) macro(unpackStarred) \
    macro(getIter) macro(firstIndex) macro(forIter) macro(getDelegate) macro(delegateIterator) macro(send) macro(takeReturnValue) macro(getAsyncIter) macro(getAsyncNext) macro(getAwaitable) \
    macro(newGenerator) macro(finishGenerator) macro(cannotResume) macro(throwInto) macro(cleanupThrow) macro(endAsyncFor) \
    macro(raiseStopIteration) macro(raiseNoItems) macro(addsAsInts) macro(errorOfSum) macro(compensate) macro(finishSum) \
    macro(buildTuple) macro(buildList) macro(buildSet) macro(buildMap) macro(buildString) macro(newSlice) macro(newCell) macro(newTemplate) macro(newInterpolation) macro(makeFunction) \
    macro(listAppend) macro(listExtend) macro(setAdd) macro(setUpdate) macro(mapAdd) macro(dictUpdate) macro(dictMerge) \
    macro(getGlobalCell) macro(putGlobalCell) macro(loadGlobal) macro(deleteGlobal) macro(loadName) macro(storeName) macro(deleteName) macro(loadLocals) \
    macro(loadFromDictOrGlobals) macro(loadFromDictOrCell) macro(loadBuildClass) macro(setUpAnnotations) macro(importName) macro(importFrom) \
    macro(getAttrAtSite) macro(getMethodAtSite) macro(getSuperAtSite) macro(putAttrAtSite) macro(cachedGetAttr) macro(cachedLoadMethod) macro(cachedSetAttr) macro(wrongInitResult) \
    macro(loadSpecial) macro(implicitSuper) macro(explicitSuper) macro(superAttribute) macro(superMethod) macro(keywordCallee) macro(callWithUnpacking) \
    macro(raiseFrom) macro(reraise) macro(seemToBeAt) macro(swapHandledException) macro(caughtAt) macro(matchException) macro(matchExceptionGroup) \
    macro(hasTypeFlag) macro(matchKeys) macro(matchClass) macro(unknownOpcode) macro(invalidBytecode) \
    macro(forIterOfAny) macro(nextIndex) macro(newRange) macro(toInt) macro(toFloat) macro(toList) macro(toTuple) macro(callNative) macro(isInstance) \
    macro(borrowType) macro(dictGetItem) macro(dictGet) macro(dictReplace) macro(moveToList) macro(collectKeywords) macro(dictContains) macro(setContains) macro(setNativeItem) macro(replay) macro(goesFirst) macro(isIterator) \
    macro(step) macro(nextKey) macro(newEnumerate) macro(newZip) macro(newReversed) macro(needsNoInitialization) macro(initialize) macro(newDerivedTuple) \
    macro(createThis) macro(callSlowly) macro(didCallInstance) macro(raiseNotCallable) macro(callDictGet) macro(callIsInstance) macro(callType) macro(callRange) macro(unbind) macro(enterFrame) macro(getItemAndRemember) macro(setItemAndRemember) macro(leaveFrame) macro(putField) macro(retain) macro(letGo) macro(settle) macro(divert)

// Those that optimized code can run on trial. macro(name, reads, writes)
#define FOR_EACH_PY_ATTEMPT(macro) \
    macro(add, Everything, Identities) macro(bitAnd, Everything, Identities) macro(floorDivide, Everything, Identities) macro(leftShift, Everything, Identities) macro(multiply, Everything, Identities) \
    macro(remainder, Everything, Identities) macro(bitOr, Everything, Identities) macro(power, Everything, Identities) macro(rightShift, Everything, Identities) macro(subtract, Everything, Identities) \
    macro(inPlaceAdd, Everything, Identities) macro(inPlaceBitAnd, Everything, Identities) macro(inPlaceFloorDivide, Everything, Identities) macro(inPlaceLeftShift, Everything, Identities) \
    macro(inPlaceMultiply, Everything, Identities) macro(inPlaceRemainder, Everything, Identities) macro(inPlaceBitOr, Everything, Identities) macro(inPlaceRightShift, Everything, Identities) \
    macro(inPlaceSubtract, Everything, Identities) macro(inPlaceTrueDivide, Everything, Identities) macro(inPlaceBitXor, Everything, Identities) \
    macro(trueDivide, Everything, Identities) macro(bitXor, Everything, Identities) macro(getItem, Everything, Identities) macro(getSlice, Everything, Identities) \
    macro(compareLT, Everything, Identities) macro(compareLE, Everything, Identities) macro(compareEQ, Everything, Identities) macro(compareNE, Everything, Identities) macro(compareGT, Everything, Identities) macro(compareGE, Everything, Identities) \
    macro(testLT, Everything, 0) macro(testLE, Everything, 0) macro(testEQ, Everything, 0) macro(testNE, Everything, 0) macro(testGT, Everything, 0) macro(testGE, Everything, 0) \
    macro(strObject, Everything, Identities) macro(reprObject, Everything, Identities) macro(ascii, Everything, Identities) macro(formatObject, Everything, Identities) \
    macro(positive, Everything, Identities) macro(negative, Everything, Identities) macro(invert, Everything, Identities) macro(toBool, Everything, 0) macro(length, Everything, 0) \
    macro(contains, Everything, 0) macro(doesNotContain, Everything, 0) macro(unpack, Everything, Identities) macro(unpackStarred, Everything, Identities) \
    macro(getIter, Everything, Identities) macro(firstIndex, Types, 0) macro(newRange, 0, Identities) macro(newGenerator, Everything, Identities) macro(makeFunction, Everything, Identities) \
    macro(buildTuple, 0, Identities) macro(buildList, 0, Identities) macro(buildSet, Everything, Identities) macro(buildMap, Everything, Identities) macro(buildString, 0, Identities) \
    macro(newSlice, 0, Identities) macro(newCell, 0, Identities) macro(listToTuple, Everything, Identities) macro(listExtend, Lists, Lists) macro(listAppend, Lists, Lists) macro(setAdd, Tables, Tables) macro(mapAdd, Tables, Tables) \
    macro(toInt, Everything, Identities) macro(toFloat, Everything, Identities) macro(toList, Everything, Identities) macro(toTuple, Everything, Identities) macro(callNative, Everything, Identities) \
    macro(isInstance, Types, 0) macro(hasTypeFlag, Types, 0) macro(matchException, Everything, 0) macro(caughtAt, Context, 0) macro(tracebackOf, Everything, Identities) macro(valuesOf, Tables, Identities) macro(keywordCallee, 0, Identities) \
    macro(dictGetItem, Tables, 0) macro(dictGet, Tables, 0) macro(dictContains, Tables, 0) macro(setContains, Tables, 0) macro(setNativeItem, Everything, Lists | Tables) \
    macro(goesFirst, Types, 0) macro(isIterator, Types, 0) macro(step, Everything, Fields | Identities) macro(nextKey, Tables | Fields, Fields) \
    macro(newEnumerate, Everything, Identities) macro(newZip, Everything, Identities) macro(newReversed, Everything, Identities) macro(needsNoInitialization, Types, 0) \
    macro(newDerivedTuple, Everything, Identities) macro(getAwaitable, Everything, Identities) macro(getDelegate, Everything, Identities) macro(delegateIterator, Everything, Identities) macro(wrapAsyncValue, 0, Identities) \
    macro(addsAsInts, 0, 0) macro(errorOfSum, Types, Identities) macro(compensate, 0, Identities) macro(finishGenerator, Everything, Fields) macro(dictReplace, Tables, Tables) macro(moveToList, Lists, Lists) macro(collectKeywords, 0, Identities)

enum class Operation : uint8_t {
#define DECLARE(name) name,
    FOR_EACH_PY_OPERATION(DECLARE)
#undef DECLARE
};

enum Memory : uint8_t { Nothing, Lists = 1, Tables = 2, Fields = 4, Types = 8, Context = 16, Identities = 32, Order = 64, Everything = 128 };

// What an instruction turned out to call. In the profile of a site, this takes the place of the offset of an entry.
enum Indirection : int32_t { SpecialMethod, ReflectedMethod, CallableInstance, BoundMethod, BoundBuiltin, NativeObject, InheritedMethod /* Followed by the type code of an array. */ };
// What becomes of the result of a special method.
enum class Ending : uint8_t { None, Implemented, Boolean, Negated, Length, NonZeroLength, Iterator, Instance };

// In the following nibbles of a NativeObject: what a loop goes through, then what that goes through.
enum class Shape : uint8_t { Other, List, Tuple, Str, Range, ListIterator, TupleIterator, ReversedList, RangeIterator, Keys, Values, Items, Enumerate, Zip, Atomic };

// What op_py_for_iter has gone through, a byte each.
enum class IterationKind : uint8_t { List, Tuple, Range, Iterator };

// The mask of op_py_jcompare and op_py_jis. The low bits are those of COMPARE_OP.
enum JumpCondition : uint8_t { JumpIfUnordered = 1, JumpIfLess = 2, JumpIfGreater = 4, JumpIfEqual = 8, JumpIfTrue = 16, JumpIfFalse = 32 };

// The first argument of a call tells which references the caller hands over: a bit for each slot of the frame, from the callee up. The sign stands for all that have none.
struct Ownership {
    enum : int32_t { Callee = 1, This = 4, All = ~10 };
    static constexpr int numberOfArgumentBits = 27;
    static constexpr int32_t bitOfArgument(int64_t i) { return 16U << std::min<int64_t>(i, numberOfArgumentBits); }
    static constexpr int32_t upToArgument(int64_t end) { return end > numberOfArgumentBits ? All : All & (static_cast<uint32_t>(bitOfArgument(end)) - 1); }
    bool hasArgument(int64_t i) const { return bits & bitOfArgument(i); }
    int32_t bits;
};

// pow() is off by less than 0.514 ULP for these exponents, so that it rounds correctly what is no nearer to a tie than that.
struct PowerShortcut {
    static constexpr uint64_t highHalf = ~0ULL << 27, firstExponent = 1023 - 64;
    static constexpr double margin = 1.03;
#if OS(LINUX)
    static constexpr uint64_t exponentCount = 128;
#else
    static constexpr uint64_t exponentCount = 0;
#endif
};

constexpr ptrdiff_t offsetOfGlobalValue = 8;
constexpr ptrdiff_t offsetOfGlobalIsConstant = 40;
constexpr ptrdiff_t offsetOfAttributeCellAfter = 32;
constexpr ptrdiff_t offsetOfMethodSelf = 40;
constexpr ptrdiff_t offsetOfMethodForm = 48;
constexpr ptrdiff_t offsetOfTypeCallCell = 584;
constexpr ptrdiff_t offsetOfRangeStep = 32;
constexpr ptrdiff_t offsetOfRangeEnd = 48;
constexpr ptrdiff_t offsetOfMonitoredUnits = 88;

UnlinkedFunctionCodeBlock* translate(JSFunction*);
void forEachTemporary(const CodeBlock*, unsigned offset, const ScopedLambda<void(VirtualRegister)>&);
void unwindFrame(CallFrame*);
void unwindForeignFrame(CallFrame*);
void willNotEnter(CallFrame*);
void resizeView(JSArrayBufferView*, size_t);
bool isInstrumented(const CodeBlock*);
bool mayCompile(const CodeBlock*);
extern bool namesMachineCode; // For profilers.
void didInstallCode(CodeBlock*);
bool completeInstruction(JSValue result); // For a frame whose code block was replaced in the middle of an instruction.
void didAllocateCells(VM&, unsigned count);
void willAllocateIn(MarkedBlock&, const FreeList&, bool isResumed);
void didAllocateWhileObserved(VM&, void* cell, void* replacedCell, bool mayCollect);
void didAllocateExtraWhileObserved(VM&, size_t, bool mayCollect);
void didChangeWhileObserved(VM&, const JSCell*);
bool willStartMarking(VM&, CollectionScope); // Whether to tell of edges.
void didFindEdge(SlotVisitor&, JSCell* fromOrNull, JSCell* to);
void didVisit(SlotVisitor&, const JSCell*);
void didScanStacks(VM&, std::span<HeapCell*> roots);
void hidingEdges(auto& visitor, const auto& function)
{
    if constexpr (requires { visitor.hidesEdgesFromPython; })
        SetForScope(visitor.hidesEdgesFromPython, true), function();
    else
        function();
}
void exposeTuple(JSCell*);
bool isHiddenFromJavaScript(JSCell*);
bool isSharedStorage(VM&, const void* butterfly);
void freeAbandonedStorage(VM&, bool isBetweenInstructions = false);
bool postponesCollection(VM&); // Until all references are accounted for.
void markingDidConverge(VM&, SlotVisitor&); // Resurrects the objects that have finalizers.
void didShutDownHeap(VM&);

constexpr unsigned lengthWorthSharing = 512;
StringImpl* roomAfter(VM&, StringImpl& start, unsigned totalLength); // Begins with the same characters.
LineColumn lineColumnAt(const CodeBlock*, BytecodeIndex);
bool raiseNotCallable(JSValue, CallFrame* calleeFrame);
void raiseUnbound(CodeBlock*, int slot);
void reconcileCachesAtGCEnd(CodeBlock*);
JSObject* createThis(JSObject* callee);
JSObject* takeObjectToConstruct(VM&, JSObject* newTarget); // If __new__ has made it.
bool isNoFailure(JSValue reasonForRejection);
std::optional<EncodedJSValue> initializeInstead(VM&, CallFrame*);
JSValue itemsOfDict(JSValue);
void addNamesBesidesElements(JSObject*, PropertyNameArrayBuilder&, DontEnumPropertiesMode);
String classNameOf(JSObject*); // Null unless the class is of Python.
void didChangeClass(VM&, JSObject* prototypeOrConstructor);
void didDerive(VM&, JSObject* constructor);
JSString* sourceText(JSObject* callee);
JSFunction* functionOrNull(JSValue);
bool needsIndirectCall(bool isCalledFromPython, JSValue callee, JSCell*& function);
EncodedJSValue callIndirectly(CallFrame* calleeFrame);
String displayName(JSObject* callee);
void willLinkCall(CodeBlock* caller, BytecodeIndex, JSValue callee);

// What Python needs of the program that embeds the engine.
struct Embedder {
    void (*swapIdentity)(std::array<uintptr_t, 8>&, bool isOwn); // What makes a thread that of a VM.
    void (*saveVariablesOfThread)(JSGlobalObject*, VM::SaveVariable);
    void (*didSwitchThreads)(JSGlobalObject*);
    bool (*mustTerminate)(JSGlobalObject*);
    void (*didGrowStack)();
    void (*exit)(JSGlobalObject*, int code);
    void (*willLoadLibrary)();
    const char* (*installation)(); // The directory that has bin/python3.15, if there is one.
    const char* (*executable)(); // Otherwise, what behaves like it.
    uint64_t (*versionOfLibrary)();
    // For the files in the executable.
    int64_t (*findFile)(const char* path, size_t, const uint8_t*& contentsIfInMemory); // The size, -1 if missing, -2 for a directory.
    bool (*readFile)(const char* path, size_t, uint8_t* contents);
    void (*listDirectory)(const char* path, size_t, void* context, void (*)(void* context, const char* name, size_t, bool isDirectory));
    void (*watchFile)(const char* path, size_t);
    JSValue (*inspect)(JSGlobalObject*, JSValue);
    JSValue (*resolve)(JSGlobalObject*, JSString* location, JSString* name, bool isTopLevel); // Empty if there is no such JavaScript module.
    JSValue (*resolveSpecifier)(JSGlobalObject*, JSString* specifier, JSString* directory);
    JSValue (*bundledOrigin)(JSGlobalObject*, PropertyName);
    JSValue (*require)(JSGlobalObject*, JSString* specifier, JSString* referrer, bool isAsync);
    JSObject* (*contextIn)(JSGlobalObject*, JSValue asyncContext);
    JSValue (*withContext)(JSGlobalObject*, JSValue asyncContext, JSObject* contextOrNull); // And with no other.
    bool (*openEventLoop)(JSGlobalObject*); // It has no file descriptors when runMain() is called.
    void (*runEventLoopOnce)(JSGlobalObject*);
    void (*runJobs)(JSGlobalObject*);
    void (*wakeEventLoop)(JSGlobalObject*); // Safe in a signal handler.
    void (*keepEventLoopAlive)(JSGlobalObject*, bool);
#if OS(LINUX)
    bool (*isOwnThread)(int nativeID); // No library has started it.
#endif
};
JS_EXPORT_PRIVATE extern Embedder embedder;
bool isTerminationForThisThread();
void didLeaveOrderedScope();
void gatherRootsOfThreads(VM&, Thread* conductor, const ScopedLambda<void(void*, void*)>&);
JS_EXPORT_PRIVATE bool waitForThreads(VM&, bool runsEventLoop = true); // False if there is nothing to do.
JS_EXPORT_PRIVATE void reserveWithinLimits(); // Sets options.
extern bool hasLimitOnMemory;
bool hasRoomFor(VM&, size_t, bool mayCollect = true);
Ref<JITCode> codeWithoutJIT(CodeBlock*);
const void* staticEntry(CallFrame*, unsigned bytecodeOffset); // Where the interpreter can hand the frame to machine code.
JS_EXPORT_PRIVATE bool ensureRuntime(JSGlobalObject*);
JS_EXPORT_PRIVATE int runMain(JSGlobalObject*, std::span<const char* const> arguments);
[[noreturn]] JS_EXPORT_PRIVATE void hostProgram(JSGlobalObject*, const char* path, int count, const char* const* arguments); // One that embeds Python.
JS_EXPORT_PRIVATE void willLoadLibraryForJavaScript();
JS_EXPORT_PRIVATE int finalize(VM&, int exitCode);
JS_EXPORT_PRIVATE void didMountPackages(VM&);
JS_EXPORT_PRIVATE JSValue importFromJS(JSGlobalObject*, JSString* pathOrName);
JS_EXPORT_PRIVATE JSValue exportedNames(JSValue module);
JS_EXPORT_PRIVATE void forgetProgram(VM&);
JS_EXPORT_PRIVATE JSObject* toCloneable(JSObject*); // An array, a set, or what is to be taken for a plain object.
JS_EXPORT_PRIVATE TriState areEqual(JSValue&, JSValue&); // Otherwise they are now what is to be compared.
JS_EXPORT_PRIVATE JSString* formatIfException(JSValue); // Null unless it comes from Python.

// For every turn of the event loop, if there is a runtime.
JS_EXPORT_PRIVATE int waitForEvents(int eventLoop, int64_t timeoutInNanoseconds); // Zero if the event loop is to wait by itself, negative if it has no events.
JS_EXPORT_PRIVATE void handleEvents();

} // namespace Py

} // namespace JSC
