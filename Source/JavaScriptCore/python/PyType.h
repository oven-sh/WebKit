#pragma once

#include "PyLife.h"
#include "PyHooks.h"
#include "WeakInlines.h"

namespace JSC::Py {

using NativeMethod = JSValue (*)(JSValue self, const Args&);
using Getter = JSValue (*)(JSValue);
using Setter = bool (*)(JSValue, JSValue valueOrEmpty);

struct MethodDef {
    enum Kind : uint8_t { Def, Classmethod, Staticmethod };
    enum Convention : uint8_t { Generic, Positional, Extension, NoArguments = Extension + 2, OneArgument }; // Checked by the caller.
    const char* name;
    NativeMethod function;
    Kind kind;
    Convention convention;
    const char* signature;
    const char* doc;
    uint8_t writes { Everything };
    enum Style : uint8_t { Usual, Unpack, DefiningClass, UnpackTuple, ParseTuple, ParseKeywords } style { Usual }; // Of the complaints about arguments.
    uint32_t id { 0 };
};
constexpr uint32_t nativeID(std::string_view qualifiedName) { return std::ranges::fold_left(qualifiedName, 2166136261U, [](uint32_t hash, char c) { return (hash ^ c) * 16777619; }); }

enum MemberFlag : uint8_t { Writable = 0, ReadOnly = 1, AuditRead = 2, MayBeUnset = 4 }; // MayBeUnset: empty raises AttributeError instead of reading as None.
struct MemberDef {
    enum Kind : uint8_t { Object, Bool, Char, Int, Unsigned, Int64, UInt64, Double, Property, Extension, Computed };
    const char* name;
    Kind kind;
    uint8_t flags;
    uint16_t offset;
    const char* doc;
    const CMemberDef* extension;
    Getter get;
};

struct GetSetDef {
    const char* name;
    Getter get;
    Setter set;
    const char* doc;
    void** closure; // If the functions follow the conventions of the C API.
};

// The C++ class of the instances of a type.
struct Layout {
    const ClassInfo* classInfo;
    JSObject* (*allocate)(PyType*);
    JSType exactJSType;
    JSType derivedJSType;
    IndexingType indexingType;
};

struct TypeSpec {
    const char* name;
    const char* signature;
    const char* doc;
    TypeSpec* base;
    Layout layout;
    void (*fillSlots)(Slots&);
    void (*addConstants)(PyDict*);
    const MethodDef* methods;
    const MemberDef* members;
    const GetSetDef* getsets;
    unsigned long flags;
    int basicSize; // These four are what Python code can observe, and decide which bases are compatible.
    int itemSize;
    int dictOffset;
    int weakListOffset;
    const char* file;
    LazySlot slot { };
};

struct ModuleSpec {
    const char* name;
    const char* doc;
    const MethodDef* methods;
    bool (*exec)(PyModule*);
    const char* file;
};

enum TypeFlag : unsigned long {
    StaticBuiltin = 1 << 1, InlineValues = 1 << 2, ManagedWeakRef = 1 << 3, ManagedDict = 1 << 4, Sequence = 1 << 5, Mapping = 1 << 6, DisallowInstantiation = 1 << 7, ImmutableType = 1 << 8,
    HeapType = 1 << 9, BaseType = 1 << 10, HaveVectorcall = 1 << 11, Ready = 1 << 12, Readying = 1 << 13, HaveGC = 1 << 14, MethodDescriptor = 1 << 17, IsAbstract = 1 << 20,
    MatchSelf = 1 << 22, ItemsAtEnd = 1 << 23, LongSubclass = 1 << 24, ListSubclass = 1 << 25, TupleSubclass = 1 << 26, BytesSubclass = 1 << 27, UnicodeSubclass = 1 << 28,
    DictSubclass = 1 << 29, BaseExceptionSubclass = 1 << 30, TypeSubclass = 1UL << 31,
};

struct NativeTypeBase {
    ssize dictOffset; // 0 unless C has a field for it.
};

struct PyType : PyCallee, Slots {
    PY_CELL(PyType, PyCallee)
    PY_FIELDS(AttributeCell*, callCell, PyType*, metatype, Structure*, structureIfMade, PyType*, base, PyTuple*, bases, PyTuple*, mro, PyDict*, dictIfFilled, Untraversed<JSValue>, heapName, Untraversed<JSValue>, qualname, PyTuple*, slotNames, Unowned<PyTuple*>, staticAttributes, Untraversed<PyList*>, slotNamesOfSubclasses, JSValue, module,
        ValueArray*, attributeCells, AttributeCell*, ownCell, AttributeCell*, newCell /* If calling the type only takes __new__. */, JSObject*, jsPrototype, PyList*, mirroredNames /* Of properties. */, PyDict*, variants /* With more bases. */,
        AttributeCell*, getItemCell, AttributeCell*, setItemCell /* If they are functions. */, Unowned<PyType*>, shownAs /* By type(). */, JSObject*, storageInfo /* Of ctypes. */, Untraversed<JSValue>, refFromBases, Structure*, structureOfStandIns, Structure*, structureWithDict /* And nothing else. */,
        Unowned<PyType*>, follows /* In an order whose rest it stands for. */, PyDict*, rests /* By the classes that they follow. */)

    static PyType* create(TypeSpec&);
    static CallData getConstructData(JSCell*);
    void visitMoreReferences(ReferenceVisitor&);
    template<typename Visitor> void visitMore(Visitor& visitor) { visitor.appendUnbarriered(face); }
    JSObject* cell() { return this; }

    bool has(unsigned long flag) const { return flags & flag; }
    const char* name() const { return fullName; }
    const char* shortName() const;
    bool hasDict() const { return dictOffset; }
    PyDict* dict() { return dictIfFilled ? dictIfFilled.get() : fillDict(); }
    bool isSubtypeOf(PyType* other) { return this == other || isSubtypeOfSlow(other); }
    Values order(); // Empty while the class is being made.
    Values keptOrder();
    bool isSubtypeOfSlow(PyType*); // The MRO can lack the type itself.
    inline JSValue lookup(JSValue name); // Through the MRO. Never raises.
    static PyType* of(const Structure* structure) { return static_cast<PyType*>(structure->pythonType()); }
    Structure* newStructure(const TypeInfo&, const ClassInfo*, IndexingType = NonArray, unsigned inlineCapacity = 0);
    Structure* instanceStructure() { return structureIfMade ? structureIfMade.get() : makeInstanceStructure(); }
    JSObject* allocate() { return layout.allocate(this); }
    bool hasSequenceSlots() const { return has(HeapType) || sq_length || sq_item || sq_contains || sq_concat; }
    static JSObject* allocateDefault(PyType* metatype);
    bool ready(bool isClassStatement, const ScopedLambda<bool()>& addDescriptors = [] { return true; });
    void modified(JSValue nameOrEmpty = { });
    void metatypeDidChange();
    void tryToConstructDirectly(); // Makes the code of __init__ the code of the type.
    void stopConstructingDirectly();
    JSValue findInMRO(JSValue name, bool* failed = nullptr);
    void setFlagsRecursively(unsigned long mask, unsigned long value);
    void*& slot(SlotID id) { return reinterpret_cast<void**>(static_cast<Slots*>(this))[static_cast<unsigned>(id)]; }
    struct LiveSubclasses {
        LiveSubclasses begin() const { return *this; }
        std::nullptr_t end() const { return nullptr; }
        bool operator!=(std::nullptr_t)
        {
            while (index < all.size() && (!all[index] || isDead(all[index].get())))
                ++index;
            return index < all.size();
        }
        void operator++() { ++index; }
        PyType* operator*() const { return static_cast<PyType*>(all[index].get()); }
        Vector<Weak<JSObject>>& all;
        size_t index { 0 };
    };
    LiveSubclasses liveSubclasses() { return { subclasses }; }
    JSValue nameObject();
    JSValue qualnameObject();
    JSValue moduleName();
    JSString* fullyQualifiedName(char separator = '.');

    JSCell* face { this }; // What programs get hold of: the constructor, for a class of JavaScript.
    unsigned long flags { 0 };
    unsigned version { 0 }; // Keys the method cache. 0: to be assigned.
    bool isUncacheable { false };
    bool isDefinedInJS { false }, isVariant { false }, involvesJS { false }; // Itself, for what an object owns, or any class in the MRO.
    bool isHidden { false }, isPartOfSupport { false };
    bool hidesItems { false }; // JavaScript has to ask the methods of this heir of a built-in sequence.
    bool isStale { false }, waitsToRunCode { false }; // The prototype has changed.
    bool slotsFollowDict { false }; // Made by type.__new__.
    bool hasDependentCaches { false };
    bool isKnownToMetatype { false };
    bool isInSharedCache { false };
    bool hasInstancesInClasses { false };
    uint8_t changesOfInstances { 0 }; // Of what they do as descriptors.
    uint64_t namesInCaches { 0 }; // A Bloom filter.
    uint64_t namesInSights { 0 }, namesChangedInSight[2] { }; // Once and twice.
    uint64_t lastInvalidation { 0 };
    bool hasUniqueStructure { false };
    bool triedToConstructDirectly { false };
    bool hasNoSubclasses { false }; // As long as any cell is valid.
    bool tellsItsClass { false }; // `__class__` is the type. As long as the own cell is valid.
    const char* fullName { nullptr };
    const char* registeredAs { nullptr }; // An abstract class that JavaScript has a counterpart of.
    CString ownedName;
    CString ownedDoc;
    const TypeSpec* spec { nullptr };
    Layout layout { };
    ssize basicSize { 0 };
    ssize sizeForC { 0 }; // More, if the cells are larger.
    ssize itemSize { 0 };
    ssize dictOffset { 0 };
    ssize weakListOffset { 0 };
    Vector<Weak<JSObject>> subclasses;
    Vector<Weak<JSObject>> classesInCaches; // Its instances.
    Vector<CodeBlock*> usersOfOwnCell; // Some may be dead.
    void didChangeForC() { forC && !std::exchange(isStaleForC, true) ? noteChangeForC() : void(); }
    void noteChangeForC();
    void setVersion(unsigned value) { version = *versionForC = value; }
    CType* forC { nullptr };
    unsigned* versionForC { &version };
    bool isStaleForC { false };
    uintptr_t checksumForC { 0 };
    ssize instancesToDeallocate { 0 }; // They share a reference from C.
    std::unique_ptr<void, decltype([](void* memory) { free(memory); })> ownedForC;
    NativeTypeBase* native { nullptr }; // Of the nearest base that an extension module made.
    std::unique_ptr<NativeTypeBase, void (*)(NativeTypeBase*)> ownedNative { nullptr, nullptr };

private:
    PyDict* fillDict();
    JSValue lookupSlow(JSValue);
    Structure* makeInstanceStructure();
};

// How the special methods and the slots stand in for each other.
struct SlotDef {
    enum Wrapper : uint8_t { NoWrapper, Length, Inquiry, Binary, BinaryLeft, BinaryRight, Ternary, TernaryRight, Unary, IndexArgument, SequenceItem, SequenceSetItem, SequenceDelItem, Contains, SetItem,
        DelItem, SetAttr, DelAttr, Hash, Call, Del, CompareLT, CompareLE, CompareEQ, CompareNE, CompareGT, CompareGE, Next, DescriptorGet, DescriptorSet, DescriptorDelete, GetBuffer, ReleaseBuffer, Init, Extension };
    JSValue call(void* wrapped, JSValue self, const Args&) const;
    const char* name;
    SlotID slot;
    Wrapper wrapper;
    void* function;
    const char* signature;
    const char* doc;
};
void addOperators(PyType*, PyDict*, Slots& own);
void addNewWrapper(PyType*, PyDict*);
void fixupSlots(PyType*);
void updateSlot(PyType*, JSValue name);
void updateAllSlots(PyType*);
bool checkInitResult(JSValue);
bool slotInit(JSValue, const Args&);
JSValue slotNew(PyType*, const Args&);
JSValue slotGetAttrHook(JSValue, JSValue name);
JSValue slotIterNext(JSValue);
JSValue slotCall(JSValue, const Args&);
JSValue objectNew(PyType*, const Args&);
bool objectInit(JSValue, const Args&);
JSValue typeCall(JSValue, const Args&);
JSValue typeCallThroughSlots(PyType*, const Args&);

#define FOR_EACH_PY_EXCEPTION(macro) \
    macro(BaseException) macro(BaseExceptionGroup) macro(Exception) macro(GeneratorExit) macro(KeyboardInterrupt) macro(SystemExit) macro(ArithmeticError) macro(AssertionError) \
    macro(AttributeError) macro(BufferError) macro(EOFError) macro(ImportError) macro(LookupError) macro(MemoryError) macro(NameError) macro(OSError) macro(ReferenceError) \
    macro(RuntimeError) macro(StopAsyncIteration) macro(StopIteration) macro(SyntaxError) macro(SystemError) macro(TypeError) macro(ValueError) macro(Warning) \
    macro(FloatingPointError) macro(OverflowError) macro(ZeroDivisionError) macro(BytesWarning) macro(DeprecationWarning) macro(EncodingWarning) macro(FutureWarning) \
    macro(ImportWarning) macro(PendingDeprecationWarning) macro(ResourceWarning) macro(RuntimeWarning) macro(SyntaxWarning) macro(UnicodeWarning) macro(UserWarning) \
    macro(BlockingIOError) macro(ChildProcessError) macro(ConnectionError) macro(FileExistsError) macro(FileNotFoundError) macro(InterruptedError) macro(IsADirectoryError) \
    macro(NotADirectoryError) macro(PermissionError) macro(ProcessLookupError) macro(TimeoutError) macro(IndentationError) macro(_IncompleteInputError) macro(IndexError) macro(KeyError) \
    macro(ImportCycleError) macro(ModuleNotFoundError) macro(NotImplementedError) macro(PythonFinalizationError) macro(RecursionError) macro(UnboundLocalError) macro(UnicodeError) \
    macro(BrokenPipeError) macro(ConnectionAbortedError) macro(ConnectionRefusedError) macro(ConnectionResetError) macro(TabError) macro(UnicodeDecodeError) macro(UnicodeEncodeError) \
    macro(UnicodeTranslateError)

// Made when the runtime starts. Every other native type is made by TYPE() when first needed.
#define FOR_EACH_PY_CORE_TYPE(macro) \
    macro(object) macro(type) macro(tuple) macro(dict) macro(str) macro(int_) macro(bool_) macro(float_) macro(complex) macro(list) macro(set) macro(frozenset) macro(frozendict) \
    macro(bytes) macro(bytearray) macro(memoryview) macro(NoneType) macro(NotImplementedType) macro(ellipsis) macro(slice) macro(range) macro(function) macro(method) \
    macro(builtin_function_or_method) macro(method_descriptor) macro(classmethod_descriptor) macro(wrapper_descriptor) macro(method_wrapper) macro(member_descriptor) \
    macro(getset_descriptor) macro(property) macro(classmethod) macro(staticmethod) macro(super) macro(mappingproxy) macro(module) macro(code) macro(cell) macro(frame) \
    macro(traceback) macro(generator) macro(coroutine) macro(async_generator) macro(GenericAlias) macro(Union) macro(Template) macro(lazy_import) \
    FOR_EACH_PY_EXCEPTION(macro)

struct CoreTypes {
#define DECLARE(name) PyType* name;
    FOR_EACH_PY_CORE_TYPE(DECLARE)
    DECLARE(ExceptionGroup)
#undef DECLARE
};
#define DECLARE(name) extern TypeSpec name##_spec;
FOR_EACH_PY_CORE_TYPE(DECLARE)
#undef DECLARE

} // namespace JSC::Py
