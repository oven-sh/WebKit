#pragma once

#include "PyStr.h"
#include <sys/stat.h>

struct rlimit;

namespace JSC::Py {

// Errors
inline bool hasError() { return vm().exceptionForInspection(); }
void clearError();
PyException* currentError(); // Null if there is none.
PyException* takeError();
PyException* extractError(); // With the reference.
JSValue handledException();
Failure restoreError(JSValue exceptionOrEmpty);
PyException* exceptionFromThrownValue(JSValue);
JSValue thrownValueFromException(PyException*);
JSValue exceptionNew(PyType*, const Args&);
Failure raiseInstance(PyException*); // Sets the context.
JSValue defaultUnraisableHook(JSValue args);
bool printTraceback(JSValue traceback, JSValue file);
bool errorMatches(JSValue typeOrTuple);
bool exceptionMatches(JSValue exceptionOrType, JSValue typeOrTuple);
bool swallow(PyType*); // Clears the pending exception if it matches.
Failure raiseObject(JSValue type, JSValue value = { }); // PyErr_SetObject
void normalizeError(JSValue& type, JSValue& value, JSValue& traceback);
Failure restoreError(JSValue type, JSValue value, JSValue traceback);
Failure raiseList(JSValue type, const char*, FormatArguments);
Failure raiseListFromCause(JSValue type, const char*, FormatArguments);
template<typename... Arguments> Failure raise(JSValue type, const char* text, const Arguments&... arguments) { return raiseList(type, text, { arguments... }); }
template<typename... Arguments> Failure raiseFromCause(JSValue type, const char* text, const Arguments&... arguments) { return raiseListFromCause(type, text, { arguments... }); }
#define DEFINE(function, type) template<typename... Arguments> Failure function(const char* text, const Arguments&... arguments) { return raiseList(ty().type, text, { arguments... }); }
DEFINE(typeError, TypeError) DEFINE(valueError, ValueError) DEFINE(overflowError, OverflowError) DEFINE(runtimeError, RuntimeError) DEFINE(systemError, SystemError)
DEFINE(indexError, IndexError) DEFINE(attributeError, AttributeError) DEFINE(zeroDivisionError, ZeroDivisionError) DEFINE(bufferError, BufferError) DEFINE(notImplementedError, NotImplementedError)
#undef DEFINE
Failure keyError(JSValue key);
Failure memoryError();
Failure badInternalCall();
Failure osError(JSValue filename = { }, JSValue filename2 = { }); // From errno.
Failure raiseFromErrno(JSValue type, JSValue filename = { }, JSValue filename2 = { });
Failure raiseStopIteration(JSValue value);
JSValue takeStopIterationValue(); // None if nothing is pending; fails if something else is.
Failure raiseImportError(JSValue type, JSString* message, JSValue name, JSValue path, JSValue nameFrom = { });
Failure raiseNameError(JSValue type, const char* text, JSValue name);
Failure raiseSyntaxError(JSString* message, JSValue filename, int line, int column, int endLine, int endColumn);
bool emitSyntaxWarning(JSString* message, JSValue filename, int line, int column, int endLine, int endColumn, JSValue module);
void setSyntaxErrorMetadata(JSValue error, JSValue metadata);
std::optional<std::string> readSourceFile(JSValue filename);
CString findSourceEncoding(std::string_view source); // Null if none is declared.
JSString* programText(JSValue filename, int line, const char* encoding);
Failure chainError(PyException* earlier); // Makes it the context of the pending exception, or pending again.
Failure noteErrorList(const char*, FormatArguments);
template<typename... Arguments> Failure noteError(const char* text, const Arguments&... arguments) { return noteErrorList(text, { arguments... }); }
bool addNote(PyException*, JSValue note);
Failure setAttributeErrorContext(JSValue object, JSValue name);
void writeUnraisable(JSString* message, JSValue object = { }); // Call format() for the message through reportUnraisable().
template<typename... Arguments> void reportUnraisable(const char* text, const Arguments&... arguments)
{
    PyException* error = takeError();
    JSString* message = format(text, arguments...);
    clearError();
    restoreError(error);
    writeUnraisable(message);
}
void printError(bool setsVariables = true); // PyErr_PrintEx
std::optional<int> takeSystemExit(); // The exit code, if SystemExit was pending.
[[noreturn]] void exitProcess(int code);
bool runBasicREPL(CompilerFlags = { });
JSValue runString(std::string_view source, JSValue nameOrEmpty, char mode, JSValue globals, JSValue locals, CompilerFlags&);
char modeOfStartSymbol(int);
bool setOption(const char* name, JSValue); // PyConfig_Set
bool setFlag(int index, JSValue); // Of sys.flags.
void publishConfig();
void publishEncodings();
PyDict* describeConfig();
void dumpPathConfig();
bool isLegacyLocale();
bool startTracingAllocations(int frameCount);
void stopTracingAllocations();
bool isTracingAllocations();
void rememberOriginOfThread();
void printAllocatorStatistics(bool includesTypes);
ssize numberOfBlocksInUse();
void checkAllocationsOfC();
bool askForMemory(size_t);
inline bool mayAllocate(size_t size) { return !rt().asksForMemory || askForMemory(size); } // Where a failure has to come before a change.
bool checkAllocations(bool hasFailedAnyway); // After an instruction.
const char* versionString();
void displayException(JSValue exception, JSValue file = { });
void dumpObject(JSValue);
PyType* newExceptionType(const char* qualifiedName, JSValue baseOrBases = { }, const char* doc = nullptr, PyDict* = nullptr);
JSValue prepareReraiseStar(JSValue original, PyList* exceptions);
bool warn(JSValue category, JSString* message, ssize stackLevel = 1, JSValue source = { });
bool warnExplicit(JSValue category, JSValue message, JSValue filename, int line, JSValue module, JSValue registry);
template<typename... Arguments> bool deprecationWarning(const char* text, const Arguments&... arguments) { return warn(ty().DeprecationWarning, format(text, arguments...)); }
size_t kilobytesOfStackInUse();
bool growStackForNativeCode();
bool stackOverflow(const char* where); // Unless there is more.
ALWAYS_INLINE bool checkStack(const char* where) { return vm().isSafeToRecurseSoft() || rt().isReadingCode || stackOverflow(where); }
Failure abandonAttempt();
ALWAYS_INLINE bool mayHaveEffects() { return rt().attempt == Runtime::Attempt::None || abandonAttempt(); }
inline bool hasStickyError() { return vm().hasPendingTerminationException() || rt().attempt == Runtime::Attempt::Failed; }
void noteEffects(); // So that the current instruction is not attempted.
inline bool willHaveEffects() { return mayHaveEffects() && (noteEffects(), true); }
bool runPendingWork(bool collects = true);
ALWAYS_INLINE bool checkSignals() { return !rt().hasPendingWork.load(std::memory_order_relaxed) || runPendingWork(); }
bool auditSlow(const char* event, Values);
extern struct NativeAuditHook* firstNativeAuditHook;
inline bool isAudited() { return rt().auditHooks || firstNativeAuditHook; }
#define AUDIT(event, ...) (!isAudited() || auditSlow(event, std::initializer_list<JSValue> { __VA_ARGS__ }))
bool isCommand(std::string_view path);
PyTuple* makeFlags();
[[noreturn]] void fatalError(const char*, Runtime* = currentRuntime ?: mainRuntime, int exitCode = -1);
void dumpTracebacks(Runtime&);
void dumpExtensionModules(int file, Runtime&);

// Saves the pending exception for the duration of a scope.
struct ErrorSaver {
    ~ErrorSaver() { error || hasError() ? void(restoreError(error)) : void(), release(owned); }
    PyException* error { hasError() ? extractError() : nullptr };
    JSValue owned { std::bit_cast<JSValue>(error) };
};

// Types
PyType* typeOfSlow(JSCell*);
PyType* knownTypeOf(JSCell* foreignObject);
PyType* newHiddenType(JSValue name, PyTuple* bases, PyDict*); // The bases do not hear of it.
PyType* newHeapType(const char* qualifiedName, Values bases, PyDict* = nullptr);
PyType* calculateMetaclass(PyType*, PyTuple* bases);
PyType* bestBase(PyTuple* bases);
bool assignVersion(PyType*);
JSValue genericNew(PyType*, const Args&);
JSValue objectRichCompare(JSValue, JSValue, CompareOp);
JSValue objectGetState(JSValue);
JSValue typeGetAttr(JSValue type, JSValue name);
JSValue typeFindAttr(PyType*, JSValue name, bool suppress);
JSValue superLookup(PyType*, JSValue self, JSValue name, bool* isMethod = nullptr);
JSValue typeRepr(JSValue); // As generic aliases and unions show their arguments.
JSValue docWithoutSignature(const char* name, const char* doc);
JSValue signatureFromDoc(const char* name, const char* doc);
JSString* mangle(JSString* privateName, JSString* name);
void slotFinalize(JSValue);
PyList* namesOfSlotWrappers();
const SlotDef* slotDefNamed(JSValue);
void descriptorWillChange();
void descriptorsWillChange(PyType* kind);

// Attributes. Names are instances of str.
JSValue getAttr(JSValue, JSValue name);
Maybe getOptionalAttr(JSValue, JSValue name);
Truth hasAttr(JSValue, JSValue name);
bool setAttr(JSValue, JSValue name, JSValue value);
inline bool delAttr(JSValue object, JSValue name) { return setAttr(object, name, { }); }
JSValue genericGetAttr(JSValue, JSValue name);
JSValue genericGetAttrWithDict(JSValue, JSValue name, PyDict*, bool suppress);
bool genericSetAttr(JSValue, JSValue name, JSValue value);
bool genericSetAttrWithDict(JSValue, JSValue name, JSValue value, PyDict*);
JSValue genericGetDict(JSValue);
bool genericSetDict(JSValue, JSValue);
Structure* structureWithDict(PyType*);
std::optional<int> stackEffectOf(int opcode, int argument, bool jumps);
inline bool hasMaterializedDict(JSObject* object) { return object->structure()->hasReadOnlyOrGetterSetterPropertiesExcludingProto(); }
PyDict* instanceDict(JSObject*);
void startOver(JSObject*, Structure* empty); // Only with the properties that are no attributes.
void setInstanceDict(JSObject*, PyDict*);
ssize sizeOfInstanceDict(JSObject*);
inline bool isInstanceDictEmpty(JSObject* object) { return !sizeOfInstanceDict(object); }
JSValue storedProperty(JSObject*, PropertyName, unsigned& attributes);
bool replaceProperty(JSObject*, PropertyName, JSValue old, JSValue valueOrEmpty, unsigned attributes);
Maybe instanceAttr(JSObject*, JSValue name);
bool setInstanceAttr(JSObject*, JSValue name, JSValue valueOrEmpty);
JSValue getMethod(JSValue, JSValue name, bool& isUnbound, bool willBeCalledWithThis = false);
Maybe lookupSpecial(JSValue, JSString* name); // Bound.
Maybe lookupSpecialMethod(JSValue, JSString* name, bool& isUnbound);
JSValue moduleGetAttr(JSValue, JSValue name);
JSValue moduleFindAttr(PyModule*, JSValue name, bool suppress);
Truth isAbstract(JSValue);
JSValue dir(JSValue);

// Calls
JSValue apply(JSValue callable, const Args&);
JSValue apply(JSValue callable, Values, PyDict* keywordsOrNull);
JSValue applyWithSelf(JSValue callable, JSValue self, const Args&);
JSValue applyMethod(JSValue object, JSValue name, const Args&, bool blamesAttribute = false);
Maybe applySpecial(JSValue object, JSString* name, const Args&); // Empty if the type does not have it.
template<typename... Arguments> JSValue call(JSValue callable, const Arguments&... arguments) { return apply(callable, Args { JSValue(arguments)... }); }
JSValue callableAttr(JSValue object, JSValue name);
template<typename... Arguments> JSValue callAttr(JSValue object, JSString* name, const Arguments&... arguments) { return applyMethod(object, name, Args { JSValue(arguments)... }, true); } // Like PyObject_CallMethod().
template<typename... Arguments> JSValue callMethod(JSValue object, JSString* name, const Arguments&... arguments) { return applyMethod(object, name, Args { JSValue(arguments)... }); }
JSValue applyRequiredSpecial(JSValue object, JSString* name, const Args&);
bool isCallable(JSValue);
JSString* functionStr(JSValue);
bool noKeywords(const char* name, const Args&);
bool noPositional(const char* name, const Args&);
bool checkPositional(const char* name, ssize count, ssize min, ssize max);
inline bool unpackArgs(const char* name, const Args& args, ssize min, ssize max) { return noKeywords(name, args) && checkPositional(name, args.size(), min, max); }
bool checkParseTuple(const char* nameOrNull, const Args&, ssize min, ssize max); // The messages of PyArg_ParseTuple.
JSValue callNative(const MethodDef&, JSValue callable, JSValue self, const Args&);
JSObject* methodFormOf(JSValue method, PyType* typeOfSelf); // What takes `self` as `this`. Null if there is none.
JSValue methodOfForm(JSValue); // Empty if it is not one.
JSValue calculateSuggestion(Values candidates, JSValue name); // Empty if there is none.
size_t editDistance(std::string_view, std::string_view, size_t maxCost);
Failure notCallable(JSValue);
std::optional<int> toFileDescriptor(JSValue);
inline Args argsOf(CallFrame*);
JSC_DECLARE_HOST_FUNCTION(callThroughSlot);
JSC_DECLARE_HOST_FUNCTION(callBuiltin);
// Owns the values of an Args made from a dict of keywords.
struct ArgsBuffer {
    bool initialize(Values, PyDict* keywordsOrNull);
    MarkedArgumentBuffer values;
    Args args;
    PyDict* keywords;
    std::optional<SetForScope<ArgsBuffer*>> hasOddKeywords; // None, or some that are no strings.
};
PyTuple* argumentsAsTuple(JSValue);

// Text
JSValue reprObject(JSValue);
JSValue strObject(JSValue);
JSString* repr(JSValue);
JSString* str(JSValue);
JSValue ascii(JSValue);
JSValue formatObject(JSValue, JSValue specOrEmpty);
JSValue toBytes(JSValue); // bytes(x) without the special cases of the constructor.
PyBytes* bytesFromObject(JSValue);
struct ReprGuard {
    ReprGuard(JSValue);
    ~ReprGuard();
    JSValue object;
    ReprGuard* previous;
    UncheckedKeyHashSet<EncodedJSValue>* all; // If there are many.
    unsigned depth;
    bool isRecursive { false };
};
bool formatStr(StrBuilder&, JSValue, const Str& spec);
bool formatInt(StrBuilder&, JSValue, const Str& spec);
bool formatFloat(StrBuilder&, JSValue, const Str& spec);
bool formatComplex(StrBuilder&, JSValue, const Str& spec);
inline JSValue formatWith(bool (*function)(StrBuilder&, JSValue, const Str&), JSValue value, const Str& spec)
{
    StrBuilder builder;
    TRY(function(builder, value, spec));
    return builder.finishOrReuse();
}
bool writeToFile(JSValue file, JSString*);
bool writeObject(JSValue file, JSValue, JSValue (*convert)(JSValue) = strObject);
void writeToStderr(JSString*);
void flushIgnoringErrors(JSValue file);
std::optional<std::string> readLine(FILE* input, FILE* output, const char* prompt); // PyOS_Readline
extern std::optional<std::string> (*lineEditor)(FILE* input, FILE* output, const char* prompt);
bool hasInputHook();
std::optional<int> runInputHook(int file);
FILE* openStream(JSValue path, const char* mode);
std::string readRest(FILE*);
Size sizeOf(JSValue);
ssize itemCountOf(JSValue); // Of a memory view, or of what C has laid out.

// Identity, comparison, hashing
bool isSameSlow(JSValue, JSValue);
JSValue idOf(JSValue);
uintptr_t addressFromID(uintptr_t);
uintptr_t lastingAddressOf(JSCell* typeOrStandIn);
bool isImmortal(JSValue);
JSValue richCompare(JSValue, JSValue, CompareOp);
Size hashSlow(JSValue);
Truth compareQuickly(JSValue, JSValue, CompareOp); // Unless it could fail or run code.
JSValue compareWithSlots(JSValue, JSValue, CompareOp);
Truth compareSlow(JSValue, JSValue, CompareOp);
Truth isTrueSlow(JSValue);
Size hashNotImplemented(JSValue);
Size identityHash(JSValue);
ssize hashInt(JSValue);
ssize hashDouble(JSValue identity, double);
ssize hashBytes(Bytes);
ssize reproducibleHash(JSString*);
JSValue compareDigests(JSValue, JSValue);
JSValue isInstanceOfAny(Runtime&, PyType*, const JSValue& classes); // If the type tells. On any thread.
Truth isInstance(JSValue, JSValue classInfo);
Truth isSubclass(JSValue, JSValue classInfo);
Truth realIsInstance(JSValue, JSValue cls);
Truth realIsSubclass(JSValue, JSValue cls);

// Numbers
#define FOR_EACH_PY_SIMPLE_OPERATOR(macro) \
    macro(subtract, Subtract, subtract, "-") macro(matrixMultiply, MatrixMultiply, matrix_multiply, "@") macro(floorDivide, FloorDivide, floor_divide, "//") macro(trueDivide, TrueDivide, true_divide, "/") \
    macro(remainder, Remainder, remainder, "%") macro(leftShift, LeftShift, lshift, "<<") macro(rightShift, RightShift, rshift, ">>") macro(bitAnd, BitAnd, and, "&") macro(bitOr, BitOr, or, "|") macro(bitXor, BitXor, xor, "^")
#define DECLARE(name, Name, ...) JSValue name(JSValue, JSValue); JSValue inPlace##Name(JSValue, JSValue);
FOR_EACH_PY_SIMPLE_OPERATOR(DECLARE) DECLARE(add, Add) DECLARE(multiply, Multiply)
#undef DECLARE
JSValue divmod(JSValue, JSValue);
JSValue power(JSValue, JSValue, JSValue modulus = None);
JSValue inPlacePower(JSValue, JSValue, JSValue modulus = None);
JSValue binaryOperation(int oparg, JSValue, JSValue);
JSValue negative(JSValue);
JSValue positive(JSValue);
JSValue invert(JSValue);
JSValue absolute(JSValue);
bool isNumber(JSValue);
JSValue toIndex(JSValue); // An exact int.
Size toSizeSlow(JSValue, PyType* overflowErrorOrNull);
bool toSliceIndexSlow(JSValue, ssize&);
inline bool toSliceIndex(JSValue value, ssize& result) { return value.isInt32() ? result = value.asInt32(), true : isNone(value) || toSliceIndexSlow(value, result); } // Leaves the result alone for None.
JSValue toInt(JSValue);
JSValue toFloat(JSValue);
std::optional<double> toDouble(JSValue);
std::optional<Complex> toComplex(JSValue);
std::optional<int> toCInt(JSValue);
Size intToSize(JSValue); // PyLong_AsSsize_t: does not try __index__.
std::optional<int64_t> toInt64(JSValue, const char* cType = "long");
std::optional<int64_t> toInt64(JSValue, int& overflow);
std::optional<uint64_t> toUInt64(JSValue, const char* cType = "unsigned long");
std::optional<uint64_t> toUnsignedArgument(JSValue, const char* cType); // Negative numbers raise ValueError.
std::optional<uint64_t> toUInt64Masked(JSValue);

// These take instances of int.
JSValue exactInt(JSValue); // Canonical: int32, else double, else JSBigInt.
JSValue pyIntSlow(Int128);
JSValue intFromBigInt(JSValue bigIntOrEmpty);
JSBigInt* toBigInt(JSValue);
std::optional<int64_t> int64IfFits(JSValue); // Does not raise.
int64_t clampToInt64(JSValue);
int intSign(JSValue);
int64_t bitLength(JSValue);
int compareInts(JSValue, JSValue);
std::optional<double> intToDouble(JSValue);
double intFrexp(JSValue, int64_t& exponent);
JSValue intFromDouble(double);
JSValue intFromString(std::string_view, int base);
JSValue intFromStr(JSValue, int base);
JSValue intFromBytesLiteral(Bytes, int base);
JSString* intToStr(JSValue, int base = 10, bool withPrefix = true);
JSValue intFromByteArray(Bytes, bool littleEndian, bool isSigned);
bool intToByteArray(JSValue, std::span<uint8_t>, bool littleEndian, bool isSigned);
JSValue intShiftLeft(JSValue, int64_t);
JSValue intShiftRight(JSValue, int64_t);
JSValue intGCD(JSValue, JSValue);
PyTuple* intDivmodNear(JSValue, JSValue);
JSString* percentFormatInt(JSValue, bool alternate, int precision, char type);

JSValue pyFloatSlow(double);
JSValue floatFromString(JSValue);
enum DoubleFormatFlag { AlwaysSign = 1, AddDotZero = 2, AlternateForm = 4, NoNegativeZero = 8 };
std::string doubleToString(double, char format, int precision, int flags);
double parseDouble(std::string_view, size_t& parsedLength); // The longest prefix that is a number, inf or nan.
JSValue numberFromStringWithUnderscores(std::string_view, const char* what, JSValue original, const ScopedLambda<JSValue(std::string_view)>&);
bool packFloat(double, uint8_t* destination, int size, bool littleEndian);
double unpackFloat(const uint8_t*, int size, bool littleEndian);
double floatMod(double, double);
double floatFloorDivide(double, double);
JSValue newComplex(Complex);
Complex complexProduct(Complex, Complex);
Complex complexQuotient(Complex, Complex); // These set errno.
Complex complexPower(Complex, Complex);
double complexAbs(Complex);

// Containers
Size length(JSValue);
Size lengthHint(JSValue, ssize defaultValue);
JSValue getItem(JSValue, JSValue key);
Maybe getOptionalItem(JSValue, JSValue key);
bool setItem(JSValue, JSValue key, JSValue value);
bool delItem(JSValue, JSValue key);
Truth contains(JSValue container, JSValue);
bool isSequence(JSValue);
bool isMapping(JSValue);
Size sequenceLength(JSValue);
Size mappingLength(JSValue);
JSValue sequenceItem(JSValue, ssize);
bool setSequenceItem(JSValue, ssize, JSValue valueOrEmpty);
JSValue sequenceSlice(JSValue, ssize, ssize);
bool setSequenceSlice(JSValue, ssize, ssize, JSValue valueOrEmpty);
JSValue sequenceConcat(JSValue, JSValue);
JSValue sequenceInPlaceConcat(JSValue, JSValue);
JSValue sequenceRepeat(JSValue, ssize);
JSValue sequenceInPlaceRepeat(JSValue, ssize);
enum class Search { Count, Index, Contains };
Size iterSearch(JSValue, JSValue item, Search);
PyTuple* toTuple(JSValue iterable);
PyTuple* toTuple(JSValue iterable, const char* messageIfNotIterable);

PyList* toList(JSValue iterable);
PyList* mappingKeys(JSValue);
PyList* mappingValues(JSValue);
PyList* mappingItems(JSValue);
bool hasBuffer(JSValue);

JSValue iter(JSValue);
JSValue aiter(JSValue);
bool isIterator(JSValue);
JSValue selfIter(JSValue);
JSValue nextNotImplemented(JSValue);
enum class SendResult { Error, Next, Return };
SendResult iterSend(JSValue iterator, JSValue argument, JSValue& result);
JSValue newSequenceIterator(JSValue);
Shape shapeOf(JSValue);
inline JSValue spent(JSValue);
inline bool isPlainSequence(JSValue value) { return static_cast<unsigned>(shapeOf(value)) - 1 < 4; }
JSValue itemOfPlainSequence(JSValue, int position); // Empty after the last.
JSValue iteratorOfPlainSequence(JSValue, int position);
JSValue newCallIterator(JSValue callable, JSValue sentinel);
JSValue newAnextAwaitable(JSValue awaitable, JSValue defaultValue);

PyTuple* newTuple(Values);
PyList* newList(ssize size = 0); // Full of holes.
PyList* newList(Values);
JSValue dictFromKeys(PyType*, JSValue iterable, JSValue value);
PySet* newSet(JSValue iterable = { });
PySet* newFrozenSet(JSValue iterable = { });
PyBytes* newBytes(Bytes);
inline PyBytes* newBytes(std::string_view text) { return newBytes(bytesOf(text)); }
inline PyBytes* newBytes(ssize size) { return PyBytes::create(ty().bytes, size); }
PyByteArray* newByteArray(Bytes);
bool exportForeignBuffer(JSValue, Buffer&, int flags);
void releaseForeignBuffer(Buffer&);
void exposeView(JSCell*);
bool resizeArray(JSCell*, ssize byteCount);
JSValue newMemoryView(JSValue, int flags = PyBUF_FULL_RO);
std::optional<uint8_t> toByte(JSValue);
JSValue newMemoryView(JSCell* owner, uint8_t*, ssize, bool readOnly);
JSValue newMemoryView(const BufferInfo&);
JSValue holdBuffer(JSValue, int flags = PyBUF_SIMPLE); // In a view that nothing else sees.
JSValue contiguousMemoryView(JSValue, int access, char order);
JSString* translateCharmap(JSString*, JSValue table, const char* errors);
PySlice* newSlice(JSValue start, JSValue stop, JSValue step = { });
PyCell* newCell(JSValue);
JSValue newMappingProxy(JSValue);
JSValue newGenericAlias(JSValue origin, JSValue arguments, bool starred = false);
JSValue genericAliasMethod(JSValue cls, const Args&); // __class_getitem__
JSValue unionOf(JSValue, JSValue);
PyTuple* unionArgs(JSValue);
JSObject* newNamespace(PyDict* = nullptr);
PyMethod* newMethod(JSValue function, JSValue self, bool isFresh = false);
PyBuiltin* newBuiltin(const MethodDef&, JSValue self, JSValue module = { });
JSValue newClassMethod(JSValue);
JSValue newStaticMethod(JSValue);
JSValue newDescriptor(PyType*, const MethodDef&);
JSValue newDescriptor(PyType*, const MemberDef&);
JSValue newDescriptor(PyType*, const GetSetDef&);
JSValue newDescriptor(PyType*, const SlotDef&, void* wrapped);
PyMemberDescriptor* newSlotDescriptor(PyType*, JSString* name);
JSValue newWeakRef(JSValue, JSValue callback = { });
JSValue weakRefTarget(JSValue); // Empty if dead.
JSValue firstWeakRefTo(JSValue);
void clearWeakRef(JSValue);
JSValue newSentinel(JSValue name, JSValue module, JSValue textOrEmpty);
JSValue newStandardPrinter(int file);
BufferInfo* viewOfPickleBuffer(JSValue);
JSValue newCapsule(void*, const char* name, JSValue owner = { });
JSObject* namespaceOf(std::initializer_list<std::pair<const char*, JSValue>>);
JSString* decodeLocale(std::string_view, bool escapes = true);
PyBytes* encodeLocale(JSValue, bool escapes = true);
bool displaySourceLine(JSValue file, JSValue filename, int line, int indent);

PyTuple* newStructSequence(PyType*, std::initializer_list<JSValue>); // Fails if an item is empty.
JSValue structSequenceNew(PyType*, const Args&);
JSValue structSequenceRepr(JSValue);
JSValue structSequenceReduce(JSValue, const Args&);
JSValue structSequenceReplace(JSValue, const Args&);
void describeStructSequence(PyType*, PyDict*);

// Modules
PyModule* newModule(JSValue name);
JSValue importModule(JSValue name);
JSValue importAttr(JSString* module, JSString* name);
JSValue importModuleLevel(JSValue name, JSValue globals, JSValue locals, JSValue fromList, int level);
Maybe loadedModule(JSValue name);
JSValue addModule(JSValue name);
JSValue sysAttr(JSString*); // Raises if it was deleted.
JSValue builtin(JSString*);
JSValue importName(JSValue builtins, JSValue globals, JSValue locals, JSValue name, JSValue fromList, JSValue level);
JSValue lazyImportName(JSValue builtins, JSValue globals, JSValue locals, JSValue name, JSValue fromList, JSValue level, bool isLazy);
JSValue lazyImportModuleLevel(JSValue name, JSValue builtins, JSValue globals, JSValue locals, JSValue fromList, int level);
JSValue importFrom(JSValue module, JSValue name);
bool importStar(JSValue locals, JSValue module);
JSValue resolveLazyImport(JSValue);
JSValue reifyLazyImport(JSValue placeholder, JSValue name, JSValue mapping);
PySet* lazyModules();
Root<JSValue>& lazyImportsFilter();
PyModule* createBuiltinModule(JSString* name); // Null without an exception if there is none.
PyModule* createModule(const ModuleSpec&);
PyTuple* builtinModuleNames();
bool hasLibrariesFor(JSString* builtinModule);
bool installImportlib();
bool installImporters();
JSValue pathImporter(JSValue path);

// Extension modules
void prepareForExtensions();
JSValue createExtensionModule(JSValue spec);
bool executeExtensionModule(JSValue);
bool isExtensionModule(JSValue); // Or built in.
void* allocateNative(PyType*, bool needsDestruction);
PyDict* dictOfNative(JSObject*);
const char* docOfNative(PyType*);
const char* docOfNative(const MethodDef*);
const char* docOfNative(const CMemberDef*);
bool setClass(JSObject*, PyType*);
void countInstances(PyType*, int change);
void willChangeClass(PyStandIn*, PyType*);
JSValue utcZone();
void setDictOfNative(JSObject*, PyDict*);
JSValue callExtensionMethod(const MethodDef&, JSValue callable, JSValue self, const Args&);
JSValue callExtensionWrapper(void* def, void* wrapped, JSValue self, const Args&);
JSValue docOfWrapper(PyWrapperDescriptor*);
JSValue getFromExtension(const GetSetDef&, JSValue);
bool setInExtension(const GetSetDef&, JSValue, JSValue valueOrEmpty);
JSValue getMember(JSObject*, const CMemberDef*);
bool setMember(JSObject*, const CMemberDef*, JSValue valueOrEmpty);
std::optional<SendResult> sendToNative(JSValue iterator, JSValue argument, JSValue& result);
Vector<JSCell*> referentsOfNative(JSObject*, bool&& tellsType = false);
bool isUntracked(JSCell*);
void countReferencesFromC();
ssize countFromC(JSCell*);
void forEachCountedByC(const ScopedLambda<void(JSCell*, ssize)>&);
bool hasDeallocator(PyType*);
bool hasOwnDeallocator(PyType*); // Which sees to the finalizer and the weak references.
bool hasLegacyFinalizer(PyType*);
bool hasReferencesFromC();
bool deathsInterestC();
bool hasExitFunctions();
bool forgetsClass(JSValue callback); // For an abstract base class.
void weakRefsDidChange(JSCell* nativeObject, JSCell* first);
bool deallocateNative(JSObject*); // False if it lives on.
void clearNative(JSObject*);
void forgetDeadStrings();
void forgetAllocation(JSCell*);
PyBytes* replacementFor(PyBytes* unshared, Bytes kept, ssize size);
void* openLibrary(const char* path, int flags);
void* findSymbol(void* library, const char* name);
void* functionOfSystem(const char* name);
#define SYSTEM(name) ({ static auto* function = reinterpret_cast<decltype(&name)>(functionOfSystem(#name)); function; }) // What libraries get, if the embedder has its own.
enum Watched { WatchedDicts, WatchedTypes, WatchedCode, WatchedFunctions, WatchedContexts, numberOfWatchedKinds };
void tellWatchersSlow(Watched, int event, JSValue object, JSValue, JSValue);
inline void tellWatchers(Watched kind, int event, JSValue object, JSValue first = { }, JSValue second = { }) { rt().watchedKinds >> kind & 1 ? tellWatchersSlow(kind, event, object, first, second) : void(); }
void reportDeath(JSCell*); // To the next function.
void tellExtensionsOfDeath(JSCell*);
void tellWatchersOfDeath(JSCell*);
Maybe openCodeWithHook(JSValue path);
bool runPendingCalls();
enum PendingCall { ForAnyThread, ForMainThread, Unlimited };
bool addPendingCall(Runtime&, int (*)(void*), void*, PendingCall);
void finishPendingCalls();
bool refuseInterpreterGuards(); // Or waits for them.
void runExitFunctions();
Vector<RefPtr<Runtime>> allInterpreters();
void registerInterpreter(Runtime*);
void unregisterInterpreter(Runtime*);
void lockInterpreters();
void unlockInterpreters(bool isChild);
bool finalizeInterpreter(); // Whether the standard streams could be flushed.
bool endSubinterpreters(); // Whether there are new ones. // Whether there were any.
void forgetWhatWasSent();
bool checkLegacyExtensionIsAllowed(JSValue name);
PyDict* namespaceOfMain();
PyThread* ensureAttachedTo(Runtime*);
void releaseAttachment(PyThread* former);
void parkThread(int64_t timeoutInNanoseconds);
void wakeThread(PyThread*);
bool setStackForPython(size_t);
void shrinkStack();
constexpr size_t stackMargin = 64 * KB;
PyThread* newThread(Runtime*);
PyThread* ownThread();
inline constinit thread_local PyThread* attached;
inline PyThread* attachedThread() { return attached; }
void inEachThread(const ScopedLambda<void(PyThread*)>&); // As if it were running.
void attachThread(PyThread*);
void forgetThread(PyThread*);
void deleteThread(PyThread*);
Runtime* runtimeOf(PyThread*);
ThreadState& stateOf(PyThread*);
PyFrame* frameOfThread(PyThread*);
uint64_t serialNumberOf(PyThread*);
uint64_t identOf(PyThread*);
int64_t nativeThreadID();
extern const bool supportsRemoteDebugging;
bool executeRemotely(int pid, JSValue script);
int raiseInThread(uint64_t ident, JSValue errorOrEmpty);
void keepToInheritedLimits();
bool checkMemory();
bool hasRoomForTables(size_t);
void giveUpReserve();
int getLimit(int resource, struct ::rlimit&);
int setLimit(int resource, const struct ::rlimit&);
void passLimitsOn(const char* program, bool replacesProcess = true); // Safe after vfork().
void didSpawn(int pid);
std::string limitsForShell();
int withoutHelpers(const ScopedLambda<int()>&); // For what only a process with one thread may do.
void prepareForForksByLibraries();
void willFork();
void didFork(bool isChild);
bool takeInterrupt();

// The standard library is a read-only tree of files in the executable. This process also sees them in the installation, which gets real ones when nothing else will do.
constexpr const char* embeddedPrefix = "/$bunfs/python";
std::optional<int> openFile(int directory, const char* path, int flags, int mode = 0); // Like retryingCall().
void mountLibrary(const char* installationOrNull);
void writeLibraryToDisk();
bool isEmbedded(const char* path);
std::string normalizedPath(std::string_view);
struct EmbeddedFile {
    EmbeddedFile(const char* path);
    bool isDirectory() const { return size == -2; }
    PyBytes* read();
    int open(int flags);
    int writeTo(int file);
    int stat(struct stat&);
    std::optional<Vector<std::pair<CString, bool>>> list(); // Names, and whether they are directories.
    std::string path, filledIn;
    const uint8_t* contents { nullptr }; // Unless they are compressed.
    int64_t size;
};
JSString* localeEncoding();
bool setInheritable(int file, bool);
bool setBlocking(int file, bool);
bool fillRandom(std::span<uint8_t>);
bool hasForeignThreads(); // Which native code has started.
void engineWillFork();
void engineDidFork(bool isChild);
// JavaScript
inline bool isForeign(JSValue value) { return value.isObject() && !value.asCell()->structure()->typeInfo().isPythonObject(); }
PyType* typeBehind(JSCell* function); // If it is a class.
void noticeChangesOfClassesSlow(bool adopts);
inline void noticeChangesOfClasses(bool adopts = true) { rt().changedClasses.isEmpty() ? void() : noticeChangesOfClassesSlow(adopts); }
JSValue errorNumberNamed(JSString*);
JSValue newResolverError(JSString* code, JSValue message);
bool adoptClass(PyType*);
void updatePrototype(PyType*);
PyType* ownerOfPrototype(JSObject*); // If that is a class of Python.
JSValue prototypeOfInstances(PyType*, JSType, const ClassInfo*);
bool leadsTo(JSValue prototype, JSObject*);
Maybe staticProperty(PyType*, JSValue name, PyType* after = nullptr);
Truth setInForeignClass(PyType*, JSString* name, JSValue valueOrEmpty); // False if it belongs in the dict.
PyDict* dictOfForeignClass(PyType*);
Maybe constructWithJS(PyType*, const Args&);
JSValue successorOf(JSValue); // What a constructor has returned instead.
bool setClassOfForeign(JSObject*, PyType*);
Truth isInstanceForJS(JSValue, JSObject* constructor);
bool isSubclassForJS(PyType*, PyType*);
bool isForeignMember(JSValue);
JSObject* functionOfForeignMethod(JSValue);
JSValue callForeign(JSValue function, JSValue thisValue, const Args&);
Maybe foreignAttr(JSObject*, JSValue name, bool bindsThis = true); // What takes precedence over the type.
Maybe lastResort(JSValue object, JSValue name);
bool setForeignAttr(JSObject*, JSValue name, JSValue valueOrEmpty);
bool addForeignNames(JSValue object, PyDict*);
PyDict* viewOfProperties(JSObject*);
bool isArrayForJS(JSValue);
Maybe itemOfClass(JSValue, JSValue key);
bool standsForPythonObject(JSObject* proxy);
Maybe findInForeign(JSObject*, JSValue key, bool needsValue = true);
bool putInForeign(JSObject*, JSValue key, JSValue value);
Maybe popFromForeign(JSObject*, JSValue key, bool needsValue = true);
bool clearForeign(JSObject*);
JSObject* newForeignLike(JSObject* mapOrSet);
enum class Change { Add, Replace, Remove };
bool isGuarded(JSObject*);
bool mayChange(JSObject*, JSValue name, Change);
bool mayChangeItem(PyDict*, JSValue key, Change);
Maybe concealedAttr(JSObject*, JSValue name); // What JavaScript does not enumerate.
Truth setConcealedAttr(JSObject*, JSValue name, JSValue valueOrEmpty);
JSValue javaScriptFinder();
JSValue executorOfNamespaces();
bool addMountedPackages();
Maybe awaitIfThenable(JSValue);
JSValue awaitPromise(JSPromise*);
JSPromise* promiseFor(JSValue awaitable); // Starts it.
PyList* futuresHoldingUp(JSValue promise);
JSValue runEventLoopAsGuest(); // Returns what to wait for, and how long.
bool visitRunningLoop();
inline void didCallJS()
{
    if (++rt().callsOfJS; std::exchange(rt().isEventLoopAsleep, false))
        embedder.wakeEventLoop(global());
    if (rt().hasPutOffYielding && !rt().depthBelowJS)
        rt().requestPendingWork();
}
void waitForLaterScopes();
struct InOrder {
    ~InOrder() { vm().orderedScopeOfThread ? waitForLaterScopes() : void(); }
};
bool runJobsAfterCallback();
void giveUpEventLoop();
void returnEventLoopToEmbedder();
bool mayHelpOtherThreads();
bool helpOtherThreads(int64_t timeout); // Like parkThread().
std::optional<int64_t> helpOtherThreads(std::span<const pollfd>, int64_t timeout); // Like yieldToEventLoop().
int openBell(); // Readable once the thread has been woken.
void closeBell();
PyThread* threadWithSerialNumber(uint64_t);
PyThread* threadOfContext(); // Whose loop has called the JavaScript that calls back, if that is another one.
JSValue runUntilComplete(JSValue awaitable);

void didUseSource(JSValue path);

// Releases the lock around a blocking operation.
PyThread* suspendThread();
void resumeThread(PyThread*); // Preserves errno.
void runWithoutLock(const ScopedLambda<void()>&);
template<typename Function> auto allowingThreads(const Function& function)
{
    if (!rt().mayHaveThreads() || rt().attempt != Runtime::Attempt::None)
        return function();
    if constexpr (std::is_void_v<decltype(function())>)
        runWithoutLock([&] { function(); });
    else {
        std::optional<decltype(function())> result;
        runWithoutLock([&] { result.emplace(function()); });
        return WTF::move(*result);
    }
}
// A system call, again after EINTR. Fails only if a signal handler raises.
template<typename Function> auto retryingCall(const Function& function) -> std::optional<decltype(function())>
{
    while (true) {
        auto result = allowingThreads(function);
        if (result != -1 || (errno != EINTR && !collectForLackOfFiles()))
            return result;
        TRY(checkSignals());
    }
}

using Nanoseconds = int64_t;
enum class Round { Floor, Ceiling, HalfEven, Up };
std::optional<Nanoseconds> timeFromSeconds(JSValue, Round = Round::Up);
std::optional<Nanoseconds> timeFromMilliseconds(JSValue, Round = Round::Up);
int64_t divideTime(Nanoseconds, int64_t unit, Round);
std::optional<std::pair<int64_t, long>> splitTime(JSValue, long denominator, Round); // Seconds and a fraction.
std::optional<int64_t> toTimeT(JSValue, Round = Round::Floor);
double timeToSeconds(Nanoseconds);
Nanoseconds monotonicTime();
struct Deadline {
    Deadline(Nanoseconds timeout) : time(timeout < 0 ? -1 : std::min<uint64_t>(static_cast<uint64_t>(timeout) + monotonicTime(), INT64_MAX)) { }
    static Deadline at(Nanoseconds time) { return std::bit_cast<Deadline>(time); }
    Nanoseconds remaining() const { return time < 0 ? -1 : std::max<Nanoseconds>(time - monotonicTime(), 0); }
    Nanoseconds time;
};

std::optional<Nanoseconds> yieldToEventLoop(std::span<const pollfd>, Nanoseconds timeout); // Returns how long the caller should still wait by itself.
bool mayRunEventLoopAtPrompt();
bool runEventLoopUntilReadable(int file); // Or until a signal has been handled.
bool willUseEventLoop();

struct PySocket : PyObject {
    PY_CELL(PySocket, PyObject)
    static PyType* pythonType();
    bool initialize(int fd, int family, int type, int protocol);
    Truth wait(short events, const Deadline&);
    int fd { -1 };
    int family { 0 };
    int type { 0 };
    int protocol { 0 };
    Nanoseconds timeout { -1 };
};

struct Mutex {
    enum Signals { HandleSignals, IgnoreSignals, AsEvent };
    Truth lock(Nanoseconds timeout = -1, Signals signals = HandleSignals) { return isLocked ? lockSlow(timeout, signals) : Truth(isLocked = true); }
    void unlock() { firstWaiter ? unlockSlow() : void(isLocked = false); }
    Truth lockSlow(Nanoseconds timeout, Signals);
    void unlockSlow();
    bool isLocked { false };
    struct Waiter;
    Waiter* firstWaiter { nullptr };
};
inline uint64_t currentThreadIdent() { return std::bit_cast<uint64_t>(pthread_self()); }
struct RecursiveMutex {
    bool isOwned() const { return owner == currentThreadIdent(); }
    Truth lock(Nanoseconds timeout = -1, Mutex::Signals = Mutex::HandleSignals);
    bool tryUnlock(); // Does not raise.
    Mutex mutex;
    uint64_t owner { 0 };
    size_t count { 0 };
};
void initializeThreads();
bool isMainThread();
void yieldToOtherThreads();
void wakeMainThread(Runtime&); // Safe in a signal handler.
void forEachThreadState(const ScopedLambda<void(ThreadState&)>&);
void threadsDidFork();
void abandonThreads();
bool hasThreadsToWaitFor();
bool runSignalHandlers();
bool tripSignal(int);
void signalsDidFork();
void namesDidFork();
void restoreSignalHandlers();
void prepareForErrands();
void interruptForErrand(int64_t nativeThreadID, const ScopedLambda<void(void* contextOfSignal)>&); // One at a time. It may fail.
void runExitCallbacks();
bool hasExitCallbacks(); // Whether there were any.

JSValue newContextVar(JSString* name, JSValue defaultValue = { });
JSValue contextVarValue(JSValue); // Empty if there is none.
JSValue setContextVar(JSValue, JSValue value);
JSValue copyCurrentContext();
JSValue enterableContext(); // The current one, or else a copy.
bool enterContext(JSValue);
bool exitContext(JSValue);
JSValue exchangeAsyncContext(JSValue); // That of JavaScript.
void publishContext(); // For what JavaScript calls later.
bool resumeContext();
void suspendContext();

PyDict* mapThreads(const ScopedLambda<JSValue()>&); // Calls the function as each thread.

// The collector
ssize collectGarbage();
ssize collectGarbageIfEnabled();
bool isCollectingGarbage();
ssize collectGarbageQuietly(); // Without callbacks.
void emptySlots(int firstStep, int lastStep = 0);
void releaseRoots();
void stopHandlingFaults();
bool deathsCanBeObserved(); // From now until the process ends.
bool deathsCanBeObservedAfter(ssize (*collect)());
bool closesUnnoticed(JSCell* stream);
bool isOnlyFinalizedInCycles(JSCell*);
void finalizeWhatJavaScriptHasSeen();
void reportUncollectable();
PyList* allInstancesOf(PyType*);
PyList* allTrackedObjects();
bool isWeakRef(JSValue);
JSValue underlyingStream(JSValue);

} // namespace JSC::Py
