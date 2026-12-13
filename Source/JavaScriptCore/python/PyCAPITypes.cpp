#include "config.h"
#include "PyInterpreters.h"

#include "MarkedSpaceInlines.h"
#include "PreventCollectionScope.h"
#include <dlfcn.h>
#if OS(DARWIN)
#include <mach-o/dyld.h>
#include <mach/mach.h>
#endif
#include <sys/mman.h>
#ifdef __ELF__
#include <link.h>
#endif
#include <map>
#include <sys/resource.h>
#include <wtf/Condition.h>
#include <wtf/InlineASM.h>
#include <wtf/SegmentedVector.h>

namespace JSC::Py {

// Symbols

#define FOR_EACH_TYPE_SYMBOL(macro) \
    macro(PyBaseObject_Type, object) macro(PyBool_Type, bool_) macro(PyByteArrayIter_Type, bytearray_iterator) macro(PyByteArray_Type, bytearray) macro(PyBytesIter_Type, bytes_iterator) macro(PyBytes_Type, bytes) \
    macro(PyCFunction_Type, builtin_function_or_method) macro(PyCallIter_Type, callable_iterator) macro(PyCapsule_Type, capsule) macro(PyClassMethodDescr_Type, classmethod_descriptor) macro(PyComplex_Type, complex) \
    macro(PyDictItems_Type, dict_items) macro(PyDictIterItem_Type, dict_itemiterator) macro(PyDictIterKey_Type, dict_keyiterator) macro(PyDictIterValue_Type, dict_valueiterator) macro(PyDictKeys_Type, dict_keys) \
    macro(PyDictProxy_Type, mappingproxy) macro(PyDictRevIterItem_Type, dict_reverseitemiterator) macro(PyDictRevIterKey_Type, dict_reversekeyiterator) macro(PyDictRevIterValue_Type, dict_reversevalueiterator) \
    macro(PyDictValues_Type, dict_values) macro(PyDict_Type, dict) macro(PyEllipsis_Type, ellipsis) macro(PyEnum_Type, enumerate) macro(PyFilter_Type, filter) macro(PyFloat_Type, float_) macro(PyFrozenSet_Type, frozenset) \
    macro(PyGetSetDescr_Type, getset_descriptor) macro(PyListIter_Type, list_iterator) macro(PyListRevIter_Type, list_reverseiterator) macro(PyList_Type, list) macro(PyLongRangeIter_Type, longrange_iterator) \
    macro(PyLong_Type, int_) macro(PyMap_Type, map) macro(PyMemberDescr_Type, member_descriptor) macro(PyMemoryView_Type, memoryview) macro(PyMethodDescr_Type, method_descriptor) macro(PyModuleDef_Type, moduledef) \
    macro(PyModule_Type, module) macro(PyProperty_Type, property) macro(PyRangeIter_Type, range_iterator) macro(PyRange_Type, range) macro(PyReversed_Type, reversed) macro(PySeqIter_Type, iterator) \
    macro(PySetIter_Type, set_iterator) macro(PySet_Type, set) macro(PySlice_Type, slice) macro(PySuper_Type, super) macro(PyTraceBack_Type, traceback) macro(PyTupleIter_Type, tuple_iterator) macro(PyTuple_Type, tuple) \
    macro(PyType_Type, type) macro(PyUnicodeIter_Type, str_iterator) macro(PyUnicode_Type, str) macro(PyWrapperDescr_Type, wrapper_descriptor) macro(PyZip_Type, zip) macro(Py_GenericAliasType, GenericAlias) \
    macro(_PyWeakref_CallableProxyType, callable_proxy) macro(_PyWeakref_ProxyType, proxy) macro(_PyWeakref_RefType, ref) \
    macro(PyAsyncGen_Type, async_generator) macro(PyCMethod_Type, builtin_method) macro(PyCell_Type, cell) macro(PyClassMethod_Type, classmethod) macro(PyCode_Type, code) macro(PyContextToken_Type, Token) \
    macro(PyContextVar_Type, ContextVar) macro(PyContext_Type, Context) macro(PyCoro_Type, coroutine) macro(PyFrameLocalsProxy_Type, FrameLocalsProxy) macro(PyFrame_Type, frame) macro(PyFrozenDict_Type, frozendict) \
    macro(PyFunction_Type, function) macro(PyGen_Type, generator) macro(PyInstanceMethod_Type, instancemethod) macro(PyMethod_Type, method) macro(PyODictItems_Type, odict_items) macro(PyODictIter_Type, odict_iterator) \
    macro(PyODictKeys_Type, odict_keys) macro(PyODictValues_Type, odict_values) macro(PyODict_Type, OrderedDict) macro(PyPickleBuffer_Type, pickleBuffer) macro(PySentinel_Type, sentinel) \
    macro(PyStaticMethod_Type, staticmethod) macro(PyStdPrinter_Type, stderrprinter) macro(_PyAsyncGenASend_Type, asend) macro(_PyNone_Type, NoneType) macro(_PyNotImplemented_Type, NotImplementedType) \
    macro(_PyNamespace_Type, SimpleNamespace) macro(_PyUnion_Type, Union)
#define FOR_EACH_FIELD(macro) macro(ob_refcnt) macro(ob_type) macro(ob_size) macro(tp_name) macro(tp_basicsize) macro(tp_itemsize) macro(tp_dealloc) macro(tp_vectorcall_offset) macro(tp_getattr) macro(tp_setattr) \
    macro(tp_as_async) macro(tp_repr) macro(tp_as_number) macro(tp_as_sequence) macro(tp_as_mapping) macro(tp_hash) macro(tp_call) macro(tp_str) macro(tp_getattro) macro(tp_setattro) macro(tp_as_buffer) macro(tp_flags) \
    macro(tp_doc) macro(tp_traverse) macro(tp_clear) macro(tp_richcompare) macro(tp_weaklistoffset) macro(tp_iter) macro(tp_iternext) macro(tp_methods) macro(tp_members) macro(tp_getset) macro(tp_base) macro(tp_dict) \
    macro(tp_descr_get) macro(tp_descr_set) macro(tp_dictoffset) macro(tp_init) macro(tp_alloc) macro(tp_new) macro(tp_free) macro(tp_is_gc) macro(tp_bases) macro(tp_mro) macro(tp_cache) macro(tp_subclasses) \
    macro(tp_weaklist) macro(tp_del) macro(tp_version_tag) macro(tp_finalize) macro(tp_vectorcall) macro(tp_watched) macro(tp_iteritem) macro(am_await) macro(am_aiter) macro(am_anext) macro(am_send) macro(nb_add) \
    macro(nb_subtract) macro(nb_multiply) macro(nb_remainder) macro(nb_divmod) macro(nb_power) macro(nb_negative) macro(nb_positive) macro(nb_absolute) macro(nb_bool) macro(nb_invert) macro(nb_lshift) macro(nb_rshift) \
    macro(nb_and) macro(nb_xor) macro(nb_or) macro(nb_int) macro(nb_reserved) macro(nb_float) macro(nb_inplace_add) macro(nb_inplace_subtract) macro(nb_inplace_multiply) macro(nb_inplace_remainder) macro(nb_inplace_power) \
    macro(nb_inplace_lshift) macro(nb_inplace_rshift) macro(nb_inplace_and) macro(nb_inplace_xor) macro(nb_inplace_or) macro(nb_floor_divide) macro(nb_true_divide) macro(nb_inplace_floor_divide) \
    macro(nb_inplace_true_divide) macro(nb_index) macro(nb_matrix_multiply) macro(nb_inplace_matrix_multiply) macro(mp_length) macro(mp_subscript) macro(mp_ass_subscript) macro(sq_length) macro(sq_concat) macro(sq_repeat) \
    macro(sq_item) macro(was_sq_slice) macro(sq_ass_item) macro(was_sq_ass_slice) macro(sq_contains) macro(sq_inplace_concat) macro(sq_inplace_repeat) macro(bf_getbuffer) macro(bf_releasebuffer) macro(ht_name) \
    macro(ht_slots) macro(ht_qualname) macro(ht_cached_keys) macro(ht_module) macro(ht_tpname) macro(tp_token) macro(getitem) macro(getitem_version) macro(init)
// PyHeapTypeObject. A PyTypeObject ends before am_await.
struct CType {
#define ENUMERATOR(name) name,
    enum Field { FOR_EACH_FIELD(ENUMERATOR) size };
#undef ENUMERATOR
    struct Group {
        bool has(unsigned field) const { return field - first < end - first; }
        unsigned pointer, first, end;
    };
    static constexpr Group groups[] = { { tp_as_async, am_await, nb_add }, { tp_as_number, nb_add, mp_length }, { tp_as_mapping, mp_length, sq_length }, { tp_as_sequence, sq_length, bf_getbuffer }, { tp_as_buffer, bf_getbuffer, ht_name } };
    template<typename T = void*> T& get(unsigned field) { return *reinterpret_cast<T*>(words + field); }
    void** placeOf(unsigned field)
    {
        auto* group = std::ranges::find_if(groups, [&](auto& group) { return group.has(field); });
        return group != std::end(groups) ? TRY(get<void**>(group->pointer)) + (field - group->first) : field < am_await || (field < size && (words[tp_flags] & HeapType)) ? &get(field) : nullptr;
    }
    CObject& head() { return get<CObject>(0); }
    uintptr_t words[size];
};
#define DEFINE(symbol, ...) VARIABLE(CType, symbol, { })
#define DEFINE_EXCEPTION(name) static CType typeOf##name; VARIABLE(CType*, PyExc_##name, &typeOf##name)
FOR_EACH_TYPE_SYMBOL(DEFINE) FOR_EACH_PY_EXCEPTION(DEFINE_EXCEPTION) DEFINE_EXCEPTION(InterpreterError) DEFINE_EXCEPTION(InterpreterNotFoundError) VARIABLE(CType*, PyExc_IOError, &typeOfOSError) VARIABLE(CType*, PyExc_EnvironmentError, &typeOfOSError)
#undef DEFINE
VARIABLE(CObject, _Py_NoneStruct, { }) VARIABLE(CObject, _Py_FalseStruct, { }) VARIABLE(CObject, _Py_TrueStruct, { }) VARIABLE(CObject, _Py_EllipsisObject, { }) VARIABLE(CObject, _Py_NotImplementedStruct, { })
static CObject utcForC;
static constexpr std::pair<CObject*, JSValue (*)()> singletons[] = { { &_Py_NoneStruct, [] { return None; } }, { &_Py_FalseStruct, [] { return False; } }, { &_Py_TrueStruct, [] { return True; } }, { &_Py_EllipsisObject, ellipsis },
    { &_Py_NotImplementedStruct, [] { return NotImplemented; } }, { &utcForC, utcZone } };
JSValue bindToSymbol(JSValue standIn, unsigned index) { return as<PyStandIn>(standIn)->forC = singletons[index].first, standIn; }
#define DECLARE(symbol, name) extern TypeSpec name##_spec;
FOR_EACH_TYPE_SYMBOL(DECLARE)
#undef DECLARE
PY_TYPE(moduledef, "moduledef", PyObject, object)
VARIABLE(unsigned long, Py_Version, 0x030f02f0) VARIABLE(const char*, PyStructSequence_UnnamedField, "unnamed field") VARIABLE(int, _Py_SwappedOp[6], { GT, GE, EQ, NE, LT, LE })

extern TypeSpec InterpreterError_spec, InterpreterNotFoundError_spec;
struct StaticObject {
    CObject* address;
    TypeSpec* spec { nullptr };
    CType* definition { nullptr }; // What a type was before it was ready.
    Vector<uintptr_t> bases { };
    int64_t describedBy { -1 }; // The interpreter that the fields refer to.
};
static Lock staticsLock;
static auto& statics()
{
    static NeverDestroyed<std::pair<SegmentedVector<StaticObject, 256>, UncheckedKeyHashMap<const TypeSpec*, CObject*>>> all;
    return all.get();
}
static StaticObject& staticAt(CObject* address, TypeSpec* spec = nullptr)
{
    Locker locker { staticsLock };
    if (spec)
        address = statics().second.ensure(spec, [&] { return address ?: &(new CType { })->head(); }).iterator->value;
    if (!(address->word & CObject::IsSymbol))
        address->word = statics().first.size() << 4 | CObject::IsSymbol | CObject::IsNoCell, statics().first.append(StaticObject { address, spec });
    return statics().first[address->word >> 4];
}
#define SPEC(symbol, name) std::pair { &symbol, &name##_spec },
#define EXCEPTION_SPEC(name) SPEC(typeOf##name, name)
static constexpr std::pair<CType*, TypeSpec*> exportedTypes[] = { FOR_EACH_TYPE_SYMBOL(SPEC) FOR_EACH_PY_EXCEPTION(EXCEPTION_SPEC) EXCEPTION_SPEC(InterpreterError) EXCEPTION_SPEC(InterpreterNotFoundError) };
static void registerSymbols()
{
    static std::once_flag once;
    std::call_once(once, [] {
        describeBuiltinModules();
        for (auto [address, value] : singletons)
            staticAt(address);
        for (auto [type, spec] : exportedTypes)
            staticAt(&type->head(), spec);
    });
}
void prepareForExtensions()
{
    TRY_VOID(!rt().extensions);
    rt().extensions = new Extensions;
    registerSymbols();
    TRY_VOID(isMainInterpreter() || !findInterpreter(staticAt(&PyType_Type.head()).describedBy));
    for (auto [address, value] : singletons)
        address->type = toC(typeOf(value()));
    for (auto [type, spec] : exportedTypes)
        valueOf(&type->head());
}
void Runtime::destroyExtensions()
{
    for (auto& text : TRY_VOID(extensions)->texts.values())
        text.didDie();
    delete extensions;
}

// Slots

#define FOR_EACH_C_SLOT(macro) \
    macro(mp_subscript) macro(nb_absolute) macro(nb_add) macro(nb_and) macro(nb_bool) macro(nb_divmod) macro(nb_float) macro(nb_floor_divide) macro(nb_index) macro(nb_inplace_add) macro(nb_inplace_and) \
    macro(nb_inplace_floor_divide) macro(nb_inplace_lshift) macro(nb_inplace_multiply) macro(nb_inplace_or) macro(nb_inplace_power) macro(nb_inplace_remainder) macro(nb_inplace_rshift) macro(nb_inplace_subtract) \
    macro(nb_inplace_true_divide) macro(nb_inplace_xor) macro(nb_int) macro(nb_invert) macro(nb_lshift) macro(nb_multiply) macro(nb_negative) macro(nb_or) macro(nb_positive) macro(nb_power) macro(nb_remainder) \
    macro(nb_rshift) macro(nb_subtract) macro(nb_true_divide) macro(nb_xor) macro(sq_ass_item) macro(sq_concat) macro(sq_contains) macro(sq_inplace_concat) macro(sq_inplace_repeat) macro(sq_item) macro(sq_length) \
    macro(sq_repeat) macro(tp_alloc) macro(tp_base) macro(tp_bases) macro(tp_call) macro(tp_clear) macro(tp_dealloc) macro(tp_del) macro(tp_descr_get) macro(tp_descr_set) macro(tp_doc) macro(tp_getattr) \
    macro(tp_getattro) macro(tp_hash) macro(tp_init) macro(tp_is_gc) macro(tp_iter) macro(tp_iternext) macro(tp_methods) macro(tp_new) macro(tp_repr) macro(tp_richcompare) macro(tp_setattr) macro(tp_setattro) \
    macro(tp_str) macro(tp_traverse) macro(tp_members) macro(tp_getset) macro(tp_free) macro(nb_matrix_multiply) macro(nb_inplace_matrix_multiply) macro(am_await) macro(am_aiter) macro(am_anext) macro(tp_finalize) \
    macro(am_send) macro(tp_vectorcall) macro(tp_token) macro(mod_create) macro(mod_exec) macro(mod_multiple_interpreters) macro(mod_gil) macro(bf_getbuffer) macro(bf_releasebuffer) macro(mp_ass_subscript) \
    macro(mp_length) macro(slot_subslots) macro(tp_slots) macro(mod_slots) macro(tp_name) macro(tp_basicsize) macro(tp_extra_basicsize) macro(tp_itemsize) macro(tp_flags) macro(mod_name) macro(mod_doc) \
    macro(mod_state_size) macro(mod_methods) macro(mod_state_traverse) macro(mod_state_clear) macro(mod_state_free) macro(tp_metaclass) macro(tp_module) macro(mod_abi) macro(mod_token)
#define ENUMERATOR(name) Py_##name,
#define NAME(name, ...) "Py_" #name,
enum { lastAmbiguousSlot = 4, FOR_EACH_C_SLOT(ENUMERATOR) numberOfCSlots };
static constexpr std::string_view slotNames[] = { "", "", "", "", "", FOR_EACH_C_SLOT(NAME) };
static constexpr auto placesOfSlotsIn(std::initializer_list<std::string_view> names)
{
    std::array<uint8_t, numberOfCSlots> result;
    return std::ranges::transform(slotNames, result.begin(), [&](auto name) { return std::ranges::find(names, name) - names.begin(); }), result;
}
static constexpr auto ownSlotOf = placesOfSlotsIn({ FOR_EACH_PY_SLOT(NAME) }), fieldOf = placesOfSlotsIn({ FOR_EACH_FIELD(NAME) });
static auto slotsOfTypes() { return std::views::iota(+Py_mp_subscript, +Py_slot_subslots) | std::views::filter([](unsigned id) { return fieldOf[id] < CType::size; }); }
static unsigned resolveSlot(unsigned id, bool ofModule) { return id - 1 < lastAmbiguousSlot ? id - 1 + (ofModule ? Py_mod_create : Py_bf_getbuffer) : id; }
static bool isSlotOf(unsigned id, bool ofModule) { return id < numberOfCSlots && (id == Py_slot_subslots || slotNames[id].starts_with("Py_mod") == ofModule); }
static Failure badSlot(const char* kind, unsigned id) { return id < numberOfCSlots ? systemError("invalid %s slot %d (%s)", kind, id, slotNames[id]) : id == 0xffff ? systemError("invalid slot (Py_slot_invalid, %d)", id) : systemError("unknown %s slot ID %d", kind, id); }

// PySlot. With a flag of its own, PyType_Slot and PyModuleDef_Slot.
struct CSlot {
    enum { IsOptional = 1, IsStatic = 2 };
    uint16_t id;
    uint16_t flags;
    uint32_t reserved;
    void* value;
};
struct SlotTable {
    bool read(const CSlot* slot, bool isLegacy, int depth = 0)
    {
        for (const char* kind = ofModule ? "module" : "type"; slot; ++slot) {
            unsigned flags = isLegacy ? CSlot::IsStatic : slot->flags, id = resolveSlot(slot->id, ofModule);
            if (!id)
                return !(flags & CSlot::IsOptional) || systemError("invalid flags for Py_slot_end: 0x%x", flags);
            if (!isSlotOf(id, ofModule)) {
                TRY((flags & CSlot::IsOptional) || badSlot(kind, slot->id));
                continue;
            }
            if (id >= Py_slot_subslots && id <= Py_mod_slots) {
                TRY(!slot->value || !ofModule || !isLenient || (flags & CSlot::IsStatic) || systemError("slots included from PyModuleDef must be static"));
                TRY(!slot->value || depth < 4 || systemError("%s (slot %d): too many levels of nested slots", slotNames[id], id));
                TRY(read(static_cast<CSlot*>(slot->value), id != Py_slot_subslots, depth + 1));
                continue;
            }
            auto isAny = [&](auto... ids) { return ((id == ids) || ...); };
            bool isOld = (id < Py_tp_token && !isAny(Py_tp_doc, Py_tp_members)) || id - Py_bf_getbuffer < lastAmbiguousSlot;
            TRY((flags & CSlot::IsStatic) || !isAny(Py_tp_methods, Py_tp_members, Py_tp_getset, Py_mod_methods) || systemError("%s requires PySlot_STATIC", slotNames[id]));
            if (!slot->value && !isAny(Py_tp_doc, Py_tp_token, Py_mod_multiple_interpreters, Py_mod_gil, Py_tp_basicsize, Py_tp_extra_basicsize, Py_tp_itemsize, Py_tp_flags, Py_mod_state_size))
                TRY(isOld || id == Py_mod_create ? isLenient || deprecationWarning("NULL value in slot %s is deprecated", slotNames[id]) : systemError("NULL not allowed for slot %s", slotNames[id]));
            if (std::exchange(saw[id], true) && !isAny(Py_mod_exec, Py_mod_abi)) {
                JSString* message = format("%s%s%s has multiple %s (%d) slots", kind, name ? " " : "", name, slotNames[id], id);
                TRY(isOld ? isLenient || deprecationWarning("%U. This is deprecated.", message) : raiseObject(ty().SystemError, message));
            }
            all.append({ id, values[id] = slot->value });
            name = id == Py_tp_name ? get<const char*>(id) : name;
        }
        return true;
    }
    template<typename T> T get(unsigned id) { return std::bit_cast<T>(values[id]); }
    bool ofModule;
    bool isLenient;
    const char* name;
    void* values[numberOfCSlots] { };
    bool saw[numberOfCSlots] { };
    Vector<std::pair<unsigned, void*>, 16> all;
};

struct NativeType : NativeTypeBase {
    void*& operator[](unsigned id) { return slots[id - Py_tp_alloc]; }
    PyType* owner;
    void* slots[Py_tp_token + 1 - Py_tp_alloc]; // As C sees them.
    ssize vectorcallOffset;
    bool needsDeallocation;
    JSObject* (*allocate)(PyType*);
    Vector<CMemberDef> members;
    Vector<GetSetDef> getsets;
};
static NativeType& nativeOf(PyType* type) { return *static_cast<NativeType*>(type->native); }
static void* ownSlot(PyType* type, unsigned id) { return type->native && nativeOf(type).owner == type ? nativeOf(type)[id] : nullptr; }
template<typename T> static T& at(Object object, ssize offset) { return *std::bit_cast<T*>(object.bits + offset); }


struct CModuleDef : CObject {
    void* init;
    ssize index;
    New copy;
    const char* name;
    const char* doc;
    ssize size;
    CMethodDef* methods;
    CSlot* slots;
    void* traverse;
    void* clear;
    void* free;
};
struct NativeModule : CModuleDef {
    void* token;
    CModuleDef* original;
    void* exec;
    void* state;
};
static NativeModule* nativeModuleOf(JSValue object) { return object && isModule(object) ? as<PyModule>(object)->native : nullptr; }
uintptr_t hookOfModule(JSValue object, char letter) { return std::bit_cast<uintptr_t>(TRY(nativeModuleOf(object))->*(letter == 't' ? &CModuleDef::traverse : letter == 'c' ? &CModuleDef::clear : &CModuleDef::free)); }
static void* hookOfModule(JSObject* object, void* CModuleDef::* hook)
{
    auto* module = TRY(nativeModuleOf(object));
    return module->size <= 0 || module->state ? module->*hook : nullptr;
}

// From the runtime to C

NEVER_INLINE uintptr_t callCWith(void* function, const std::array<uintptr_t, 5>& words)
{
#if ASSERT_ENABLED
    SetForScope wasCalledWithError(rt().wasCalledWithError, false);
#endif
    Reentry reentry;
    willReturnToC();
    SetForScope isWatched(FloatStatus::isWatched, false);
    Debts outer = std::exchange(rt().life.debts, { });
    uintptr_t result = callPureC(function, words[0], words[1], words[2], words[3], words[4]);
    didRunC();
    return rt().life.debts = WTF::move(outer), ext().onlyKnownToC = 0, result;
}
PY_EXPORT int _Py_WillTestFloatStatus(int flags) { return FloatStatus::isWatched = true, flags; }
static void noticeChanges(PyType*);
JSValue checkResult(JSValue callable, uintptr_t newReference)
{
    JSValue result = decRef(newReference);
    if (result && isProperType(result)) [[unlikely]]
        tellNews(), noticeChanges(asType(result));
    if (result && result.isCell() && isUnique(result.asCell()) && isExactly(result, ty().bytes))
        neverCount(result.asCell());
    if (!result == hasError()) [[likely]]
        return result;
    return result ? raiseFromCause(ty().SystemError, "%R returned a result with an exception set", callable) : systemError("%R returned NULL without setting an exception", callable);
}
static bool mayCallC() { return mayHaveEffects() && checkStack(" while calling a Python object"); }
static uintptr_t callWithTuple(void* function, JSValue self, const Args& args)
{
    PoolScope poolScope;
    PyTuple* given = rt().unpackedArguments;
    PyTuple* tuple = args.size() && given && given->data() == args.values && given->size() == args.size() ? given : newTuple(args.positional());
    auto* call = rt().life.callWithOddKeywords;
    PyDict* dict = call && &call->args == &args ? call->keywords : args.keywords ? TRY(args.keywordsAsDict()) : nullptr;
    uintptr_t result = callC(function, toC(self), tuple, dict);
    ensureStillAliveHere(tuple), ensureStillAliveHere(dict);
    return result;
}
static uintptr_t wordOf(JSValue value) { return toC(value); }
static uintptr_t wordOf(ssize value) { return value; }
static uintptr_t wordOf(Buffer& buffer) { return std::bit_cast<uintptr_t>(&buffer); }
template<typename Result, typename... Parameters> Result callExtensionSlot(void* function, Parameters... arguments)
{
    constexpr bool isCall = (std::same_as<Parameters, const Args&> || ...);
    if constexpr (std::is_void_v<Result>)
        callC(function, wordOf(arguments)...);
    else {
        TRY(mayCallC());
        noteEffects();
        ssize result;
        if constexpr (isCall)
            result = callWithTuple(function, arguments...);
        else
            result = callC(function, wordOf(arguments)...);
        auto failure = [] { return hasError() ? Failure() : systemError("error return without exception set"); };
        JSValue self = std::get<0>(std::tie(arguments...));
        if constexpr (std::same_as<Result, JSValue>)
            return isCall ? checkResult(self, result) : result || (sizeof...(arguments) == 1 && typeOf(self)->tp_iternext) ? decRef(result) : failure();
        else if constexpr (std::same_as<Result, Size>)
            return result == -1 ? failure() : Size(result);
        else if constexpr ((std::same_as<Parameters, Buffer&> || ...))
            return static_cast<int>(result) < 0 ? std::get<1>(std::tie(arguments...)).object = { }, failure() : (adoptBuffer(std::get<1>(std::tie(arguments...))), true);
        else
            return static_cast<int>(result) < 0 ? failure() : Result(std::same_as<Result, bool> || static_cast<int>(result));
    }
}
template<typename Result, typename... Parameters> constexpr auto instantiate(Slot<Result(Parameters...)>*) { return callExtensionSlot<Result, Parameters...>; }
#define INSTANTIATE(name, ...) extern const auto name##Extension = instantiate(static_cast<__VA_ARGS__*>(nullptr));
FOR_EACH_PY_SLOT(INSTANTIATE)

bool isZeroForC(JSObject* scalar) { return !std::bit_cast<int (*)(uintptr_t)>(std::bit_cast<intptr_t>(typeOf(scalar)->nb_bool) & std::numeric_limits<intptr_t>::max())(toC(scalar)); }
static JSValue vectorcall(void* function, JSValue callable, const Args& args) { return args.checkKeywords() && mayCallC() ? checkResult(callable, callC(function, toC(callable), Translated<Object>(args.all()).items, args.size() | ssizeMin, args.keywords)) : JSValue(); }
static void* vectorcallOf(JSValue callable) { return at<void*>(callable, TRY(static_cast<NativeType*>(TRY(typeOf(callable)->native))->vectorcallOffset)); }
static JSValue callInstance(JSValue self, const Args& args) { return vectorcall(TRY_OR(return tp_callExtension(nativeOf(typeOf(self))[Py_tp_call], self, args), vectorcallOf(self)), self, args); }
extern "C" uintptr_t PyObject_Vectorcall(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
// Such a function gets code that no one sees, which calls this.
struct PyRedirection : PyObject {
    PY_CELL(PyRedirection, PyObject)
    PY_FIELDS(Unowned<PyFunction*>, from, PyFunction*, original)
    void* target { nullptr };
};
PY_TYPE(redirection, "redirection", PyRedirection, object, HaveGC | DisallowInstantiation | ImmutableType)
SLOT(redirection, tp_call)(PyRedirection* self, const Args& args) { return vectorcall(self->target, self->from, args); }
static PyRedirection* redirectionOf(PyFunction* function) { return (function->code()->flags & CO_NO_MONITORING_EVENTS) && function->code()->name == ID(__redirection__) ? as<PyRedirection>(function->code()->constants->at(0)) : nullptr; }
PyFunction* unlessRedirected(PyFunction* function) { return TRY_OR(return function, redirectionOf(function))->original; }
API(_PyFunction_Vectorcall)(PyFunction* function, Object* args, ssize count, Optional names)
{
    PyFunction* original = unlessRedirected(function);
    original->defaults = function->defaults, original->keywordDefaults = function->keywordDefaults, original->name = function->name, original->qualname = function->qualname;
    return apply(original, { Translated<JSValue>(std::span(args, (count & ssizeMax) + (names ? asTuple(names)->size() : 0))).items, count & ssizeMax, asOrNull<PyTuple>(names) });
}
API(PyFunction_SetVectorcall)(PyFunction* function, void* target)
{
    if (!redirectionOf(function)) {
        using enum Op;
        auto* self = make<PyRedirection>(TYPE(redirection));
        SetForScope isUnwatched(rt().watchedKinds, 0);
        self->from = function, (self->original = PyFunction::create(function->linked, function->globals, function->builtins))->setClosure(function->closure);
        auto unit = [](Op op, int arg = 0) { return static_cast<uint16_t>(static_cast<int>(op) | arg << 8); };
        uint16_t code[] = { unit(LOAD_CONST), unit(PUSH_NULL), unit(LOAD_FAST), unit(LOAD_FAST, 1), unit(CALL_FUNCTION_EX), unit(CACHE), unit(RETURN_VALUE) };
        replaceCode(function, PyCode::create({ emptyStr(), ID(__redirection__), function->qualname, CO_OPTIMIZED | CO_NEWLOCALS | CO_VARARGS | CO_VARKEYWORDS | CO_NO_MONITORING_EVENTS, newBytes(asByteSpan(code)), 0, newBytes(""),
            tupleOf(self), emptyTuple(), tupleOf(ID(args), ID(kwargs)), newBytes("\x2a\x2c"), 0, 0, 0, 4, newBytes("") }));
    }
    redirectionOf(function)->target = target;
}
extern "C" uintptr_t _PyFunction_Vectorcall(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
static void* vectorcallOfFunction(PyFunction* function) { return TRY_OR(return reinterpret_cast<void*>(_PyFunction_Vectorcall), redirectionOf(function))->target; }
API(PyVectorcall_Function)(JSValue callable) { return isFunction(callable) ? vectorcallOfFunction(as<PyFunction>(callable)) : !typeOf(callable)->has(HaveVectorcall) ? nullptr : typeOf(callable)->native ? vectorcallOf(callable) : reinterpret_cast<void*>(PyObject_Vectorcall); }
API(PyVectorcall_Call)(JSValue callable, PyTuple* args, Optional keywords) -> JSValue
{
    ArgsBuffer buffer;
    TRY_KEEPING(buffer.initialize(args->span(), asOrNull<PyDict>(keywords)));
    if (void* function = vectorcallOf(callable))
        return vectorcall(function, callable, buffer.args);
    return !typeOf(callable)->native && typeOf(callable)->has(HaveVectorcall) ? apply(callable, buffer.args) : typeError("'%.200s' object does not support vectorcall", callable);
}
std::optional<SendResult> sendToNative(JSValue iterator, JSValue argument, JSValue& result)
{
    New value;
    int status = callC(TRY(nativeOf(typeOf(iterator))[Py_am_send]), toC(iterator), toC(argument), &value);
    result = value.take();
    return status < 0 ? SendResult::Error : status ? SendResult::Next : SendResult::Return;
}

// From C to the slots of the runtime

template<typename T> static T parameterOf(uintptr_t word) { return static_cast<T>(word); }
template<> JSValue parameterOf(uintptr_t word) { return fromC(word); }
template<> PyType* parameterOf(uintptr_t word) { return asType(fromC(word)); }
template<typename Result, typename... Parameters> static uintptr_t callSlot(Slot<Result(Parameters...)> slot, uintptr_t* words)
{
    return [&]<size_t... i>(std::index_sequence<i...>) { return convertToC(slot(parameterOf<Parameters>(words[i])...)); }(std::index_sequence_for<Parameters...>());
}
template<typename Result, typename Self> static uintptr_t callSlot(Slot<Result(Self, const Args&)> slot, uintptr_t* words)
{
    ArgsBuffer buffer;
    return convertToC(buffer.initialize(words[1] ? asTuple(fromC(words[1]))->span() : Values(), asOrNull<PyDict>(fromC(words[2]))) ? slot(parameterOf<Self>(words[0]), buffer.args) : Result { });
}
static uintptr_t callSlot(decltype(Slots::tp_finalize) slot, uintptr_t* words) { return slot(fromC(words[0])), 0; }
static uintptr_t callSlot(decltype(Slots::bf_getbuffer) slot, uintptr_t* words)
{
    SetForScope inherited(typeOf(fromC(words[0]))->bf_getbuffer, slot);
    return convertToC(getBuffer(fromC(words[0]), std::bit_cast<CBuffer*>(words[1]), words[2]));
}
static uintptr_t callSlot(decltype(Slots::bf_releasebuffer) slot, uintptr_t* words) { return slot(fromC(words[0]), *std::bit_cast<Buffer*>(words[1])), 0; }
using Adapter = uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, void*);
#define ADAPTER(name, ...) [](uintptr_t a, uintptr_t b, uintptr_t c, void* function) { return CallFromC(), showWhatCWrote(std::array { a, b, c }), callSlot(std::bit_cast<__VA_ARGS__>(function == ty().list->slot(SlotID::name) && a && isArrayLike(fromC(a)) ? rt().arrayLike->slot(SlotID::name) : function), std::array { a, b, c }.data()); },
static uintptr_t allocateWith(uintptr_t type, uintptr_t count, uintptr_t, void* function);
static constexpr Adapter adapters[] = { FOR_EACH_PY_SLOT(ADAPTER) allocateWith };
static std::pair<Adapter, void*> targets[4096];
extern "C" const uint64_t pythonSlotThunks[] WTF_INTERNAL;
static size_t indexOfThunk(void* address) { return (std::bit_cast<uintptr_t>(address) - std::bit_cast<uintptr_t>(+pythonSlotThunks)) / 8; }
extern "C" REFERENCED_FROM_ASM WTF_INTERNAL uintptr_t pythonCallSlot(uintptr_t a, uintptr_t b, uintptr_t c, void* thunk) { return targets[indexOfThunk(thunk)].first(a, b, c, targets[indexOfThunk(thunk)].second); }
#if CPU(X86_64)
asm(".text\n1: pop %rcx\njmp " SYMBOL_STRING(pythonCallSlot) "\n.balign 8\n" SYMBOL_STRING(pythonSlotThunks) ":\n.rept 4096\ncall 1b\n.balign 8\n.endr\n");
#else
asm(".text\n.balign 8\n" SYMBOL_STRING(pythonSlotThunks) ":\n.rept 4096\nadr x3, .\nb " SYMBOL_STRING(pythonCallSlot) "\n.endr\n");
#endif

#define FOR_EACH_EXPORTED_SLOT(macro) macro(PyObject_GenericGetAttr, tp_getattro, genericGetAttr) macro(PyObject_GenericSetAttr, tp_setattro, genericSetAttr) macro(PyType_GenericNew, tp_new, genericNew) \
    macro(PyObject_SelfIter, tp_iter, selfIter) macro(PyObject_HashNotImplemented, tp_hash, hashNotImplemented)
#define DEFINE(name, slot, function) PY_EXPORT uintptr_t name(uintptr_t a, uintptr_t b, uintptr_t c) { return adapters[static_cast<int>(SlotID::slot)](a, b, c, reinterpret_cast<void*>(function)); }
FOR_EACH_EXPORTED_SLOT(DEFINE)
#undef DEFINE
static void* slotFromC(void* function)
{
#define CHECK(name, slot, own) if (function == name) return reinterpret_cast<void*>(own);
    FOR_EACH_EXPORTED_SLOT(CHECK)
#undef CHECK
    return indexOfThunk(function) < std::size(targets) ? targets[indexOfThunk(function)].second : function ? std::bit_cast<void*>(std::bit_cast<ssize>(function) | ssizeMin) : nullptr;
}
static void* slotToC(unsigned slot, void* function)
{
    if (auto bits = std::bit_cast<ssize>(function); bits <= 0)
        return std::bit_cast<void*>(bits & ssizeMax);
#define CHECK(name, slot, own) if (function == own) return reinterpret_cast<void*>(name);
    FOR_EACH_EXPORTED_SLOT(CHECK)
#undef CHECK
    static Lock lock;
    static NeverDestroyed<UncheckedKeyHashMap<std::pair<void*, unsigned>, void*>> known;
    Locker locker { lock };
    return known->ensure({ function, slot }, [&, index = known->size()] {
        RELEASE_ASSERT(index < std::size(targets));
        targets[index] = { adapters[slot], function };
        return const_cast<uint64_t*>(pythonSlotThunks + index);
    }).iterator->value;
}

// References

constexpr ssize isInFreeList = 1LL << 40;
void countReferencesFromC()
{
    for (auto& state = *TRY_VOID(rt().extensions); JSCell* cell : std::span(state.log, std::exchange(state.logSize, 0))) {
        if (!state.counts.add(cell, 0).iterator->value++)
            state.newlyCounted.append(cell);
    }
}
bool hasReferencesFromC() { return countReferencesFromC(), rt().extensions && !ext().counts.isEmpty(); }
ssize countFromC(JSCell* cell) { return rt().extensions ? std::count(ext().log, ext().log + ext().logSize, cell) + ext().counts.get(cell) : 0; }
void forEachCountedByC(const ScopedLambda<void(JSCell*, ssize)>& function)
{
    for (countReferencesFromC(); auto [cell, count] : TRY_VOID(rt().extensions)->counts)
        count == isInFreeList || isDead(cell) ? void() : function(cell, count);
}
bool isOwnedByC(JSValue value) { return countFromC(value.asCell()) == 1 && (isCounting(value) ? isUnique(value.asCell()) : !isTuple(value) || referenceCount(value) == 1); }
bool decRefSlow(JSCell* cell, Surrender surrender)
{
    auto& state = ext();
    for (JSCell*& entry : std::span(state.log, state.logSize) | std::views::reverse | std::views::take(8)) {
        if (entry == cell)
            return entry = state.log[--state.logSize];
    }
    auto found = state.counts.find(cell);
    if (found == state.counts.end())
        countReferencesFromC(), found = state.counts.find(cell);
    if (found != state.counts.end())
        return --found->value || state.counts.remove(found);
    auto& debts = rt().life.debts;
    TRY(surrender != Surrender::Returned && !isImmortal(cell) && (surrender == Surrender::Stolen || !isProperType(cell) || debts.all.contains(cell)));
    auto& debt = debts.all.add(cell, Debts::Debt { }).iterator->value;
    if (surrender == Surrender::Stolen && !debt.wasStolen)
        debt = { 0, true };
    return ++debt.count, debts.stolenCount += debt.wasStolen, false;
}
static bool payDebt(JSValue value, bool isItem)
{
    auto& debts = rt().life.debts;
    auto found = debts.all.find(TRY(value.isCell() ? value.asCell() : nullptr));
    return found != debts.all.end() && found->value.count && (isItem || found->value.wasStolen) && (--found->value.count, debts.stolenCount -= found->value.wasStolen, true);
}
void leaveToC(JSValue item) { payDebt(item, true) || incRef(toC(item)); }
#define DEFINE(name) PY_EXPORT uintptr_t name(uintptr_t bits) { return rt().life.debts.stolenCount && payDebt(fromC(bits), false) ? bits : incRef(bits); }
DEFINE(Py_IncRef) DEFINE(_Py_IncRef) DEFINE(Py_NewRef) DEFINE(Py_XNewRef)
#undef DEFINE
API(Py_DecRef)(uintptr_t bits) { decRef(bits, Surrender::Dropped); }
EXPORT(_Py_DecRef, Py_DecRef_)
static ssize reporting(Object object, ssize count) { return ext().lastCounted = { object.bits, isCounted(object.bits) ? count - countFromC((*object).asCell()) : 0 }, count; }
API(Py_REFCNT)(Object object) { return reporting(object, referenceCountForC(object)); }
API(_Py_ExactRefcnt)(Object object) { return reporting(object, referenceCountForC(object, true)); }
ssize referenceCountForC(Object object, bool maySearchHeap)
{
    if (isAddress(object.bits) ? !isCounted(object.bits) || isImmortal(*object) : isImmortal(*object))
        return 3LL << 30;
    if (rt().isOnlyLooking)
        return isCounting(*object) ? countOf((*object).asCell()) : 1;
    ssize count = isCounted(object.bits) ? countFromC((*object).asCell()) : 3LL << 30;
    if (bool isKnown = (object.bits == ext().onlyKnownToC && !(isStr(*object) && implOf(asStr(*object))->isAtom())) || object.bits == ext().declaredDead;
        count != isInFreeList && *object != ext().beingDeallocated && (isKnown || (!maySearchHeap && (isProperType(*object) || (!isCounting(*object) && count != 1)))))
        return count + (isKnown ? 0 : count > 1 && !isProperType(*object) && ext().lastCounted.first == object.bits ? ext().lastCounted.second : 1);
    return count == isInFreeList ? 0 : *object == ext().beingDeallocated ? (isCounting(*object) ? countOf(ext().beingDeallocated) - 1 : count) : isCounted(object.bits) ? referenceCount(*object) : count;
}
static JSObject* takeFromFreeList(JSObject* object, PyType* type)
{
    TRY(ext().counts.get(object) == isInFreeList && ext().counts.remove(object));
    if (type->layout.classInfo == PyNativeObject::info())
        (new (object) PyNativeObject(vm(), type->instanceStructure()))->setCellState(vm().heap.isMarked(object) ? CellState::PossiblyBlack : CellState::DefinitelyWhite), vm().writeBarrier(object);
    lifeOf(object) = Life::newborn, rt().owners.didBecomeInstance(object, type);
    return didAllocate(type, noteNew(object));
}
static bool isInHeap(const void* address)
{
    auto& space = vm().heap.objectSpace();
    auto* cell = static_cast<HeapCell*>(const_cast<void*>(address));
    if (!cell->isPreciseAllocation())
        return !space.blocks().filter().ruleOut(std::bit_cast<uintptr_t>(&cell->markedBlock())) && space.blocks().set().contains(&cell->markedBlock());
    if (!space.preciseAllocationSet())
        space.enablePreciseAllocationTracking();
    return space.preciseAllocationSet()->contains(cell);
}
// The memory can be uninitialized.
static JSObject* objectAt(CObject* memory)
{
    if (isInHeap(memory))
        return reinterpret_cast<JSObject*>(memory);
    auto* cell = std::bit_cast<JSObject*>(memory->word - CObject::IsNoCell);
    bool isBound = (memory->word & 7) == CObject::IsNoCell && isInHeap(cell) && cell->structureID() && (isProperType(cell) ? &asType(cell)->forC->head() : cell->type() == PyStandInType ? as<PyStandIn>(cell)->forC : nullptr) == memory;
    return isBound ? cell : nullptr;
}
static bool isSymbol(CObject* memory)
{
    Locker locker { staticsLock };
    return memory->word >> 4 < statics().first.size() && statics().first[memory->word >> 4].address == memory;
}
API(_Py_SetType)(CObject* memory, Object type)
{
    if (JSObject* object = objectAt(memory) ?: isSymbol(memory) ? asObject(valueOf(memory)) : nullptr)
        return ext().counts.get(object) == isInFreeList ? void(New(takeFromFreeList(object, asType(*type)))) : void((New(typeOf(object)), setClass(object, asType(*type)), willReturnToC()));
    *memory = { memory->word == CObject::Fresh ? CObject::Fresh : CObject::Static, type.bits };
}
void willChangeClass(PyStandIn* object, PyType* type) { TRY_VOID(object->forC)->type = toC(type); }
API(_Py_SetRefcnt)(Object object, ssize count)
{
    if (auto* memory = std::bit_cast<CObject*>(object); isCounted(object.bits) && !objectAt(memory) && (memory->word = CObject::Fresh, count == 1))
        return;
    bool isReused = count && isCounted(object.bits) && *object != ext().beingDeallocated && takeFromFreeList(as<JSObject>(*object), typeOf(*object));
    auto [last, others] = std::exchange(ext().lastCounted, { });
    ext().declaredDead = count ? 0 : object.bits;
    bool isKnown = last == object.bits && isCounted(last) && !isCounting(*object);
    for (ssize missing = count >= 1 << 29 ? 1 : count - (isReused ? 0 : isKnown ? others + countFromC((*object).asCell()) : referenceCountForC(object)); missing && isCounted(object.bits) && !wasFreed((*object).asCell()); missing += missing > 0 ? -1 : 1)
        missing > 0 ? void(incRef(object.bits)) : void(decRef(object.bits));
}
API(_Py_AddToRefcnt)(Object object, int step, int givesOldCount) -> ssize
{
    ssize count = referenceCountForC(object);
    return _Py_SetRefcnt_(object, count + step), givesOldCount ? count : count + step;
}

// Memory

EXPORT(PyLongWriter_Discard, free)
void* allocateNative(PyType* type, bool needsDestruction)
{
    size_t size = roundUpToMultipleOf<16>(type->has(TypeSubclass) ? sizeof(PyType) : std::max<size_t>(nativeOf(type).owner->sizeForC, type->layout.classInfo->staticClassSize) + std::exchange(ext().extraBytes, 0));
    void* memory = needsDestruction ? isoSubspace(type->layout.classInfo, size)->allocate(vm(), size, nullptr, AllocationFailureMode::Assert) : vm().cellSpace().allocate(vm(), size, nullptr, AllocationFailureMode::Assert);
    return memset(memory, 0, size);
}
static JSObject* allocateWithItems(PyType* type, ssize count)
{
    if (type->has(TupleSubclass | BytesSubclass))
        return type->has(TupleSubclass) ? static_cast<JSObject*>(PyTuple::create(type, count)) : PyBytes::create(type, count);
    if (type->forC && type->forC->get<ssize>(CType::tp_basicsize) > type->sizeForC) [[unlikely]]
        noticeChanges(type);
    bool hasItems = type->itemSize && type->layout.classInfo == PyNativeObject::info();
    TRY(!hasItems || isValidIndex(count, GB / type->itemSize) || memoryError());
    ext().extraBytes += hasItems * (count + 1) * type->itemSize;
    JSObject* object = type->native ? nativeOf(type).allocate(type) : type->allocate();
    if (hasItems)
        at<ssize>(object, sizeof(PyObject)) = count;
    if (type->layout.classInfo == PyBox::info())
        as<PyBox>(object)->value = type->has(LongSubclass) ? jsNumber(0) : emptyStr();
    return object;
}
API(PyObject_GC_Track)(JSObject* object) { ext().untracked.remove(object); }
API(PyObject_GC_UnTrack)(JSObject* object) { object != ext().beingDeallocated && typeOf(object)->native ? void(ext().untracked.add(object)) : void(); }
EXPORT(PyType_GenericAlloc, allocateWithItems) EXPORT(_PyObject_NewVar, allocateWithItems)
API(_PyObject_New)(PyType* type) { return allocateWithItems(type, 0); }
API(_PyObject_GC_NewVar)(PyType* type, ssize count) -> JSObject*
{
    JSObject* object = TRY(allocateWithItems(type, count));
    return PyObject_GC_UnTrack_(object), object;
}
API(_PyObject_GC_New)(PyType* type) { return _PyObject_GC_NewVar_(type, 0); }
API(PyUnstable_Object_GC_NewWithExtraData)(PyType* type, size_t size) -> JSObject*
{
    JSObject* object = TRY(size < GB ? ext().extraBytes = size + type->sizeForC - nativeOf(type).owner->sizeForC, nativeOf(type).allocate(type) : memoryError());
    return PyObject_GC_UnTrack_(object), object;
}
API(PyObject_GetItemData_DuringGC)(JSValue object) { return typeOf(object)->has(ItemsAtEnd) ? &at<uint8_t>(object, typeOf(object)->sizeForC) : nullptr; }
API(PyObject_GetItemData)(JSValue object) { return PyObject_GetItemData_DuringGC_(object) ?: typeError("type '%T' does not have Py_TPFLAGS_ITEMS_AT_END", object); }
API(_PyObject_GetDictPtr)(JSValue object) -> Object*
{
    static thread_local Object onlyToBeRead;
    PyType* type = typeOf(object);
    return type->native && type->native->dictOffset ? &at<Object>(object, type->native->dictOffset) : type->hasDict() && object != ext().beingDeallocated ? &(onlyToBeRead = isProperType(object) ? asType(object)->dict() : instanceDict(asObject(object))) : nullptr;
}
static bool isLaidOutByC(Object object) { return unlessCell(object.bits) || (*object).inherits<PyNativeObject>(); }
API(Py_SIZE)(Object object) { return isLaidOutByC(object) ? at<ssize>(object, sizeof(PyObject)) : isTuple(*object) ? asTuple(*object)->size() : isList(*object) ? asList(*object)->size() : isBytes(*object) ? as<PyBytes>(*object)->size() : typeOf(*object)->sq_length ? length(*object) ?: (deferError(), 0) : 0; }
API(Py_SET_SIZE)(Object object, ssize size)
{
    auto* bytes = std::bit_cast<PyBytes*>(object);
    for (ssize i = isLaidOutByC(object) || !(isList(*object) || isTuple(*object)) ? 0 : FastSequence(*object).size(); i-- > size;)
        isList(*object) ? leaveToC(asList(*object)->at(i)) : (leaveToC(asTuple(*object)->at(i)), asTuple(*object)->set(i, { }));
    isLaidOutByC(object) ? void(at<ssize>(object, sizeof(PyObject)) = size) : isList(*object) ? void(asList(*object)->resize(size)) : isTuple(*object) ? asTuple(*object)->length = jsNumber(size), asTuple(*object)->expose()
        : isBytes(*object) ? bytes->expose(bytes->data(), size) : isForeign(*object) ? void() : as<PyByteArray>(*object)->setSize(size);
}
// What is left of an object may still be seen, but not as an instance of its type.
static PyType* typeOfRemains(PyType* type)
{
    if (PyType* remains = ext().typesOfRemains.get(type->layout.classInfo))
        return remains;
    JSValue base = *std::ranges::find_if(*type->mro, [&](JSValue base) { return asType(base)->spec && (asType(base)->layout.classInfo == type->layout.classInfo || base == ty().object); });
    ErrorSaver saver;
    PyType* remains = asType(*New(TRY(newHeapType("builtins.deallocated", { &base, 1 }))));
    ext().typesOfRemains.add(type->layout.classInfo, remains);
    asType(base)->subclasses.removeLast();
    remains->layout.classInfo = type->layout.classInfo, remains->layout.derivedJSType = type->layout.derivedJSType, remains->tp_new = nullptr;
    return remains;
}
static void abandon(JSObject* object)
{
    if (object == ext().beingDeallocated)
        ext().beingDeallocated = nullptr;
    else
        countReferencesFromC(), ext().counts.remove(object) ? release(object) : void();
    ext().untracked.remove(object);
    if (isProperType(object))
        return asType(object)->metatype = ty().type, asType(object)->metatypeDidChange();
    if (object->type() == PyStandInType)
        as<PyStandIn>(object)->forC = nullptr;
    PyType* type = typeOf(object);
    PyType* remains = TRY_VOID(typeOfRemains(type));
    DeferredStructureTransitionWatchpointFire deferred(vm(), object->structure());
    bool isBare = object->structure() == type->instanceStructure() && !type->hidesItems && object->structure()->inlineCapacity() == remains->instanceStructure()->inlineCapacity();
    object->setStructure(vm(), isBare ? remains->instanceStructure() : Structure::changePrototypeTransition(vm(), object->structure(), remains->instanceStructure()->storedPrototype(), deferred, remains));
}
EXPORT(PyObject_GC_Del, abandon)
bool wasFreed(JSCell* cell) { return cell->isObject() && std::ranges::contains(ext().typesOfRemains.values(), typeOf(cell)); }
API(PyObject_Free)(CObject* memory)
{
    JSObject* object = TRY_VOID(memory) == static_cast<void*>(ext().beingDeallocated) ? ext().beingDeallocated : objectAt(memory);
    if (object ? abandon(object) : void(); !object || object->type() == PyStandInType)
        freeForC(memory, ObjectDomain);
}
static uintptr_t moveInto(JSObject* object, CObject* old, size_t size) { return memcpy(reinterpret_cast<CObject*>(TRY(object)) + 1, old + 1, size - sizeof(CObject)), PyObject_Free_(old), convertToC(object); }
static bool hasFieldsOfRuntime(PyType* type) { return type->layout.classInfo->staticClassSize > sizeof(PyObject) || type->has(ListSubclass); }
API(PyObject_InitVar)(CObject* memory, PyType* type, ssize count) -> uintptr_t
{
    if (!memory || isInHeap(memory))
        return memory && ext().counts.get(reinterpret_cast<JSCell*>(memory)) != isInFreeList ? std::bit_cast<uintptr_t>(memory) : convertToC(memory ? takeFromFreeList(reinterpret_cast<JSObject*>(memory), type) : memoryError());
    if (*memory = { CObject::Fresh, toC(type) }; type->itemSize)
        memory[1].word = count;
    return hasFieldsOfRuntime(type) && !ext().isAllocating && !type->has(TypeSubclass) ? moveInto(allocateWithItems(type, count), memory, sizeof(CObject)) : std::bit_cast<uintptr_t>(memory);
}
API(PyObject_Init)(CObject* memory, PyType* type) { return PyObject_InitVar_(memory, type, memory && type->itemSize && !hasFieldsOfRuntime(type) ? memory[1].word : 0); }
static uintptr_t allocateWith(uintptr_t type, uintptr_t count, uintptr_t, void* function)
{
    SetForScope isAllocating(ext().isAllocating, true);
    auto* memory = std::bit_cast<CObject*>(TRY(callPureC(function, type, count)));
    auto [last, size] = lastBlockForObject;
    if (memory != last || memory->word != CObject::Fresh)
        return std::bit_cast<uintptr_t>(memory);
    auto& native = nativeOf(asType(fromC(type)));
    return ext().extraBytes = std::max<ssize>(size - native.owner->sizeForC, 0), moveInto(native.allocate(asType(fromC(type))), memory, size);
}
API(_PyObject_GC_Resize)(JSObject* object, ssize count) -> uintptr_t
{
    auto result = std::bit_cast<Object>(TRY(moveInto(_PyObject_GC_NewVar_(typeOf(object), count), reinterpret_cast<CObject*>(object), typeOf(object)->sizeForC + std::min(count, *Py_SIZE_(object)) * typeOf(object)->itemSize)));
    return Py_SET_SIZE_(result, count), result.bits;
}
extern "C" uintptr_t PyObject_Free(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);

static void* freeFunctionOf(PyType* type) { return (type->native ? nativeOf(type)[Py_tp_free] : nullptr) ?: reinterpret_cast<void*>(type->has(HaveGC) ? PyObject_GC_Del : PyObject_Free); }
static void baseDealloc(Object object) { callC(freeFunctionOf(typeOf(*object)), object.bits); }
static void subtypeDealloc(Object object)
{
    PyType* type = typeOf(*object);
    PyType*& next = ext().nextToDeallocate;
    for (next = next ?: type; next->native && !ownSlot(next, Py_tp_dealloc); next = next->base) {
        for (auto& member : nativeOf(next).members) {
            if (member.type == CMemberDef::ObjectEx && !(member.flags & ReadOnly))
                at<New>(object, member.offset).take();
        }
        if (ssize offset = next->native->dictOffset; offset && !next->base->dictOffset)
            at<New>(object, offset).take();
    }
    if (next->native && next != type)
        clearProperties(asObject(*object)), settle();
    bool releasesType = next->native && next->has(HeapType);
    next->native ? void(callC(ownSlot(std::exchange(next, next->base), Py_tp_dealloc), object.bits)) : baseDealloc(object);
    releasesType || decRef(toC(type));
}
void PyCapsule::willDie() { destructor && callC(destructor, this); }
bool PyModule::needsFinalizing() { return native || rt().config.verbose; }
void PyModule::willDie()
{
    if (rt().config.verbose && name)
        writeToStderr(format("# destroy %U\n", name.get()));
    if (void* hook = hookOfModule(this, &CModuleDef::free))
        callC(hook, this);
    if (native)
        freeForC(native->state), delete std::exchange(native, nullptr);
}
bool hasDeallocator(PyType* type) { return type->native && nativeOf(type).needsDeallocation; }
void countInstances(PyType* type, int change)
{
    if (ssize& count = type->instancesToDeallocate; type->has(HeapType) && hasDeallocator(type) && count + change >= 0 && mayHaveEffects() && (count += change) == (change > 0))
        count ? void(incRef(toC(type))) : void(decRef(toC(type)));
}
void weakRefsDidChange(JSCell* target, JSCell* first) { at<JSCell*>(target, typeOf(target)->weakListOffset) = TRY_VOID(target->type() != PyStandInType || as<PyStandIn>(target)->forC) ? first : nullptr; }
bool hasOwnDeallocator(PyType* type) { return ownSlot(type, Py_tp_dealloc); }
bool hasLegacyFinalizer(PyType* type) { return type->native && nativeOf(type)[Py_tp_del]; }
static bool wasResurrected(JSObject* object) { return drainPool(), settle(), isCounting(object) && countOf(object) > 1; }
bool deallocateNative(JSObject* object)
{
    PyType* type = typeOf(object);
    SetForScope beingDeallocated(ext().beingDeallocated, object);
    SetForScope nextToDeallocate(ext().nextToDeallocate, nullptr);
    if (void* del = hasOwnDeallocator(type) ? nullptr : nativeOf(type)[Py_tp_del])
        TRY((callC(del, toC(object)), !wasResurrected(object)));
    incRef(toC(type));
    subtypeDealloc(object);
    if (hasError())
        reportUnraisable("Exception ignored in tp_dealloc");
    if (ext().beingDeallocated && wasResurrected(object))
        return decRef(toC(type)), false;
    countInstances(type, -1);
    if (!ext().beingDeallocated || object->type() == PyStandInType)
        return ext().beingDeallocated ? abandon(object) : void(), true;
    if (!std::exchange(vm().heap.mayLoseCellHeaders, true))
        PreventCollectionScope waitsForCollector(vm().heap);
    return ext().newlyCounted.append(object), ext().counts.add(object, isInFreeList).isNewEntry;
}
API(PyObject_ClearWeakRefs)(JSObject* object)
{
    ErrorSaver saver;
    clearWeakRefs(object);
}
API(PyObject_CallFinalizerFromDealloc)(JSObject* object) { return !hasFinalizer(object) || (markAsFinalized(object), callFinalizer(object), !wasResurrected(object)); }
static std::array<void*, 2> hooksOf(JSObject* object, unsigned slot, void* CModuleDef::* hook)
{
    PyType* type = typeOf(object);
    bool isTracked = type->native && type->has(HaveGC) && !ext().untracked.contains(object) && (!nativeOf(type)[Py_tp_is_gc] || static_cast<int>(callObserver(nativeOf(type)[Py_tp_is_gc], toC(object))));
    return { isTracked ? nativeOf(type)[slot] : nullptr, hookOfModule(object, hook) };
}
void clearNative(JSObject* object)
{
    for (void* hook : hooksOf(object, Py_tp_clear, &CModuleDef::clear)) {
        if (hook && (callC(hook, toC(object)), hasError()))
            reportUnraisable("Exception ignored in tp_clear of %s", object);
    }
}
Vector<JSCell*> referentsOfNative(JSObject* object, bool&& tellsType)
{
    Vector<JSCell*> result;
    for (void* hook : hooksOf(object, Py_tp_traverse, &CModuleDef::traverse)) {
        if (hook)
            callObserver(hook, toC(object), +[](uintptr_t bits, Vector<JSCell*>* result) { return isCounted(bits) ? result->append(fromC(bits).asCell()), 0 : 0; }, &result);
    }
    PyType* type = typeOf(object);
    tellsType = result.removeFirst(type) || (type->native && type->slotsFollowDict && type->has(HaveGC) && !(nativeOf(type)[Py_tp_traverse] && nativeOf(type).owner->has(HeapType)));
    return result;
}
bool isUntracked(JSCell* cell) { return ext().untracked.contains(cell); }

template<typename Visitor> void Runtime::visitExtensions(Visitor& visitor)
{
    auto visit = [&](JSCell* cell) { visitor.appendUnbarriered(cell); };
    auto visitCounted = [&](JSCell* cell, ssize count) {
        if (count == isInFreeList && cell->classInfo() == PyNativeObject::info())
            visitor.markAuxiliary(cell), visit(cell->structure()); // C may overwrite the header.
        else if (count > owners.explainedByNatives.get(cell))
            visit(cell);
    };
    std::for_each_n(TRY_VOID(extensions)->log, extensions->logSize, visit);
    if constexpr (std::same_as<Visitor, SlotVisitor>) {
        auto newlyCounted = std::exchange(extensions->newlyCounted, { });
        if (std::exchange(extensions->lastFullVisit, visitor.markingVersion()) == visitor.markingVersion())
            return void(std::ranges::for_each(newlyCounted, [&](JSCell* cell) { visitCounted(cell, extensions->counts.get(cell)); }));
    }
    for (auto [cell, count] : extensions->counts)
        visitCounted(cell, count);
}
template void Runtime::visitExtensions(SlotVisitor&);
template void Runtime::visitExtensions(AbstractSlotVisitor&);

void forgetDeadStrings()
{
    auto& state = *TRY_VOID(rt().extensions);
    VM& vm = Py::vm();
    state.lastPlainTuple = nullptr;
    state.staleTypes.removeAllMatching([&](JSCell* type) { return !vm.heap.isMarked(type); });
    forEachThreadState([&](ThreadState& thread) { thread.life.debts.all.removeIf([&](auto& entry) { return !entry.value.count || (!vm.heap.isMarked(entry.key) && (thread.life.debts.stolenCount -= entry.value.wasStolen * entry.value.count, true)); }); });
    for (JSCell* string : std::exchange(state.newTexts, { })) {
        if (!vm.heap.isMarked(string))
            state.texts.take(string).didDie();
    }
    if (vm.heap.collectionScope() == CollectionScope::Full)
        state.texts.removeIf([&](auto& entry) { return !vm.heap.isMarked(entry.key) && (entry.value.didDie(), true); });
}

// Descriptors

struct NativeMethodDef : MethodDef {
    CMethodDef* original;
    CMethodDef copy;
    PyType* definingClass;
};
constexpr int conventionMask = METH_VARARGS | METH_KEYWORDS | METH_NOARGS | METH_O | METH_FASTCALL | METH_METHOD;
static const MethodDef* methodDefFor(CMethodDef* def, PyType* definingClass, MethodDef::Kind kind)
{
    if (!std::ranges::contains(std::array<int, 7> { METH_VARARGS, METH_VARARGS | METH_KEYWORDS, METH_NOARGS, METH_O, METH_FASTCALL, METH_FASTCALL | METH_KEYWORDS, METH_METHOD | METH_FASTCALL | METH_KEYWORDS }, def->flags & conventionMask))
        return systemError("%s() method: bad call flags", def->name);
    auto& known = ext().methods.add({ def, definingClass = def->flags & METH_METHOD ? definingClass : nullptr }, nullptr).iterator->value;
    if (!known || known->kind != kind || std::tie(def->name, def->function, def->flags) != std::tie(known->name, known->copy.function, known->copy.flags)) {
        constexpr const char* signatures[][3] = { { "($self, /)", "($type, /)", "()" }, { "($self, object, /)", "($type, object, /)", "(object, /)" } };
        known = new NativeMethodDef { { def->name, nullptr, kind, MethodDef::Extension, def->flags & (METH_NOARGS | METH_O) ? signatures[!!(def->flags & METH_O)][kind] : nullptr, def->doc, Everything,
            def->flags & METH_METHOD ? MethodDef::DefiningClass : MethodDef::Usual }, def, *def, definingClass };
    }
    return known;
}
ssize argumentCountOfExtensionMethod(const MethodDef& def) { return static_cast<const NativeMethodDef&>(def).copy.flags & METH_O ? 1 : static_cast<const NativeMethodDef&>(def).copy.flags & METH_NOARGS ? 0 : -1; }
JSValue callExtensionMethod(const MethodDef& base, JSValue callable, JSValue self, const Args& args)
{
    auto& def = static_cast<const NativeMethodDef&>(base);
    auto [name, function, flags, doc] = def.copy;
    TRY(((flags & METH_VARARGS) && isBuiltin(callable)) || args.checkKeywords());
    if (ssize expected = !!(flags & METH_O); (args.keywords && !(flags & METH_KEYWORDS)) || ((flags & (METH_NOARGS | METH_O)) && args.size() != expected)) {
        JSString* shown = flags & METH_VARARGS && isBuiltin(callable) ? format("%.200s()", name) : TRY(functionStr(callable));
        return typeError(args.keywords ? "%U takes no keyword arguments" : expected ? "%U takes exactly one argument (%zd given)" : "%U takes no arguments (%zd given)", shown, args.size());
    }
    TRY(mayCallC());
    self = flags & METH_STATIC ? JSValue() : self;
    auto didCall = makeScopeExit([first = args.get(0)] { first && isProperType(first) && asType(first)->slotsFollowDict && asType(first)->forC ? noticeChanges(asType(first)) : void(); });
    if (!(flags & METH_FASTCALL))
        return checkResult(callable, flags & METH_VARARGS ? callWithTuple(function, self, args) : callC(function, toC(self), toC(args.get(0))));
    Translated<Object> values(args.all());
    return checkResult(callable, flags & METH_METHOD ? callC(function, toC(self), toC(def.definingClass), values.items, args.size(), args.keywords) : callC(function, toC(self), values.items, args.size(), args.keywords));
}
API(PyCMethod_New)(CMethodDef* def, Optional self, Optional module, PyType* definingClass) -> JSValue
{
    if (!(def->flags & METH_METHOD) != !definingClass)
        return systemError(definingClass ? "attempting to create PyCFunction with class but no METH_METHOD flag" : "attempting to create PyCMethod with a METH_METHOD flag but no class");
    return incRef(toC(definingClass)), newBuiltin(*TRY(methodDefFor(def, definingClass, static_cast<MethodDef::Kind>(def->flags >> 4 & 3))), self, module);
}
API(PyCFunction_NewEx)(CMethodDef* def, Optional self, Optional module) { return PyCMethod_New_(def, self, module, nullptr); }
API(PyCFunction_New)(CMethodDef* def, Optional self) { return PyCMethod_New_(def, self, { }, nullptr); }
template<typename T> static const T* rememberedFor(const void* key, T&& value)
{
    static NeverDestroyed<UncheckedKeyHashMap<const void*, std::unique_ptr<T>>> known;
    Locker locker { staticsLock };
    return known->ensure(key, [&] { return std::make_unique<T>(value); }).iterator->value.get();
}
// The functions of the runtime follow none of the conventions.
static const CMethodDef* describe(const MethodDef* def)
{
    return def->convention == MethodDef::Extension ? static_cast<const NativeMethodDef*>(def)->original : rememberedFor(def, CMethodDef { def->name, reinterpret_cast<void*>(def->function), def->kind << 4, def->doc });
}
static const CMethodDef& describe(JSValue function) { return *describe(as<PyBuiltin>(function)->def); }
const char* docOfNative(const MethodDef* def) { return describe(def)->doc; }
const char* docOfNative(const CMemberDef* def) { return def->doc; }
const char* docOfNative(PyType* type) { return type->forC->get<const char*>(CType::tp_doc); }
API(_PyCFunction_GetClass)(JSValue function) -> Object { return describe(function).flags & METH_METHOD ? static_cast<const NativeMethodDef*>(as<PyBuiltin>(function)->def)->definingClass : nullptr; }
API(PyCFunction_GetFunction)(JSValue function) { return isBuiltin(function) ? describe(function).function : badInternalCall(); }
API(PyCFunction_GetFlags)(JSValue function) { return isBuiltin(function) ? Size(describe(function).flags) : badInternalCall(); }
API(PyCFunction_GetSelf)(JSValue function) -> Object { return !isBuiltin(function) ? badInternalCall() : describe(function).flags & METH_STATIC ? JSValue() : as<PyBuiltin>(function)->self; }
API(PyDescr_NewMethod)(PyType* type, CMethodDef* def) -> JSValue { return newDescriptor(type, *TRY(methodDefFor(def, type, MethodDef::Def))); }
API(PyDescr_NewClassMethod)(PyType* type, CMethodDef* def) -> JSValue { return newDescriptor(type, *TRY(methodDefFor(def, type, MethodDef::Classmethod))); }
API(PyDescr_NewGetSet)(PyType* type, CGetSetDef* def) { return newDescriptor(type, *new GetSetDef { def->name, reinterpret_cast<Getter>(def->get), reinterpret_cast<Setter>(def->set), def->doc, &def->closure }); }
API(PyDescr_NewMember)(PyType* type, CMemberDef* def)
{
    return def->type == CMemberDef::OfRuntime ? newDescriptor(type, *std::bit_cast<MemberDef*>(def->offset)) : def->flags & CMemberDef::relativeOffset ? systemError("PyDescr_NewMember used with Py_RELATIVE_OFFSET") : newDescriptor(type, MemberDef { def->name, MemberDef::Extension, static_cast<uint8_t>(def->flags & AuditRead), 0, def->doc, def });
}
API(PyWrapper_New)(JSValue descriptor, JSValue self) { return ty().wrapper_descriptor->tp_descr_get(descriptor, self, { }); }
JSValue getFromExtension(const GetSetDef& def, JSValue object) { return sq_itemExtension(reinterpret_cast<void*>(def.get), object, std::bit_cast<ssize>(*def.closure)); }
bool setInExtension(const GetSetDef& def, JSValue object, JSValue value) { return mayCallC() && static_cast<int>(callC(reinterpret_cast<void*>(def.set), toC(object), toC(value), *def.closure)) >= 0; }

#define FOR_EACH_INTEGER_MEMBER(macro) macro(Byte, char) macro(UByte, unsigned char) macro(Short, short) macro(UShort, unsigned short) macro(Int, int) macro(UInt, unsigned int) macro(Long, long) \
    macro(ULong, unsigned long) macro(LongLong, long long) macro(ULongLong, unsigned long long)
API(PyMember_GetOne)(Object object, const CMemberDef* def) -> JSValue
{
    TRY(!(def->flags & CMemberDef::relativeOffset) || systemError("PyMember_GetOne used with Py_RELATIVE_OFFSET"));
    switch (def->type) {
#define CASE(name, T) case CMemberDef::name: return pyInt(at<T>(object, def->offset));
    FOR_EACH_INTEGER_MEMBER(CASE) CASE(SSize, ssize)
#undef CASE
    case CMemberDef::Bool: return pyBool(at<char>(object, def->offset));
    case CMemberDef::Float: return pyFloat(at<float>(object, def->offset));
    case CMemberDef::Double: return pyFloat(at<double>(object, def->offset));
    case CMemberDef::String: return at<char*>(object, def->offset) ? JSValue(strFromC(at<char*>(object, def->offset))) : None;
    case CMemberDef::StringInPlace: return strFromC(&at<char>(object, def->offset));
    case CMemberDef::Char: return decodeUTF8({ &at<uint8_t>(object, def->offset), 1 });
    case CMemberDef::Object: return orNone(*at<New>(object, def->offset));
    case CMemberDef::ObjectEx: return *at<New>(object, def->offset) ?: attributeError("'%T' object has no attribute '%s'", *object, def->name);
    case CMemberDef::NoneType: return None;
    default: return systemError("bad memberdescr type");
    }
}
template<typename T> static bool setInteger(T& field, JSValue value, const char* name)
{
    constexpr bool isWideUnsigned = std::is_unsigned_v<T> && sizeof(T) >= 4;
    Int128 number = isWideUnsigned && intSign(value = TRY(toIndex(value))) >= 0 ? Int128(TRY(toUInt64(value, sizeof(T) == 8 ? name : "unsigned long"))) : TRY(toInt64(value, std::same_as<T, long long> ? name : "long"));
    return (field = number) == number || warn(ty().RuntimeWarning, isWideUnsigned && number < 0 ? STR("Writing negative value into unsigned field") : format("Truncation of value to %s", name));
}
API(PyMember_SetOne)(Object object, const CMemberDef* def, Optional value) -> bool
{
    TRY(!(def->flags & CMemberDef::relativeOffset) || systemError("PyMember_SetOne used with Py_RELATIVE_OFFSET"));
    TRY(!(def->flags & ReadOnly) || attributeError("readonly attribute"));
    TRY(value || def->type == CMemberDef::Object || def->type == CMemberDef::ObjectEx || typeError("can't delete numeric/char attribute"));
    switch (def->type) {
#define CASE(name, T) case CMemberDef::name: return setInteger(at<T>(object, def->offset), value, #T);
    FOR_EACH_INTEGER_MEMBER(CASE)
#undef CASE
    case CMemberDef::SSize: return at<ssize>(object, def->offset) = TRY(intToSize(value)), true;
    case CMemberDef::Bool: return value.isBoolean() ? at<char>(object, def->offset) = value.isTrue(), true : typeError("attribute value type must be bool");
    case CMemberDef::Float: return at<float>(object, def->offset) = TRY(toDouble(value)), true;
    case CMemberDef::Double: return at<double>(object, def->offset) = TRY(toDouble(value)), true;
    case CMemberDef::Char: return isStr(value) && asStr(value)->length() == 1 && isASCII(asStr(value)) ? at<char>(object, def->offset) = Str(value)[0], true : badArgument();
    case CMemberDef::Object: case CMemberDef::ObjectEx: return std::exchange(at<New>(object, def->offset), value).take() || value || def->type == CMemberDef::Object || attributeError("%s", def->name);
    case CMemberDef::String: case CMemberDef::StringInPlace: return typeError("readonly attribute");
    default: return systemError("bad memberdescr type for %s", def->name);
    }
}
JSValue getMember(JSObject* object, const CMemberDef* def) { return PyMember_GetOne_(object, def); }
bool setMember(JSObject* object, const CMemberDef* def, JSValue value) { return PyMember_SetOne_(object, def, { value }); }
PyDict* dictOfNative(JSObject* object) { return at<PyDict*>(object, typeOf(object)->native->dictOffset); }
void setDictOfNative(JSObject* object, PyDict* dict) { std::exchange(at<New>(object, typeOf(object)->native->dictOffset), dict).take(); }

// Types

struct CTypeSpec {
    const char* name;
    int basicSize;
    int itemSize;
    unsigned flags;
    CSlot* slots;
};
static bool checkImmutableBases(const char* name, Values bases) { return std::ranges::all_of(bases, [&](JSValue base) { return asType(base)->has(ImmutableType) || typeError("Creating immutable type %s from mutable base %N", name, base); }); }
static ssize offsetOfTypeData(PyType* base) { return roundUpToMultipleOf<16>(base->sizeForC); }
template<typename T> static auto untilEnd(void* defs) { return std::views::iota(static_cast<T*>(defs)) | std::views::take_while([](T* def) { return def && def->name; }); }

static NativeType& makeNative(PyType* type)
{
    auto& native = *new NativeType { };
    type->ownedNative = { type->native = &native, [](NativeTypeBase* native) { delete static_cast<NativeType*>(native); } };
    native.owner = type;
    native.allocate = type->base->native && type->base->layout.classInfo == type->layout.classInfo ? nativeOf(type->base).allocate : type->layout.allocate;
    return native;
}
static void setSlot(PyType* type, unsigned id, void* value)
{
    auto& native = nativeOf(type);
    if (id >= Py_tp_alloc && id <= Py_tp_token)
        native[id] = id == Py_tp_alloc ? std::bit_cast<void*>(std::bit_cast<ssize>(slotFromC(value)) & ssizeMax) : value;
    if (ownSlotOf[id] < numberOfSlots)
        type->slot(static_cast<SlotID>(ownSlotOf[id])) = slotFromC(value);
    native.needsDeallocation |= id == Py_tp_dealloc || id == Py_tp_members || id == Py_tp_free || id == Py_tp_traverse || id == Py_tp_del || !type->has(HeapType);
    if (id == Py_tp_alloc && value && value != PyType_GenericAlloc)
        type->layout.allocate = [](PyType* type) { return asOrNull<JSObject>(sq_itemExtension(slotToC(numberOfSlots, nativeOf(type)[Py_tp_alloc]), type, 0)); };
    if (id == Py_tp_vectorcall && value)
        type->tp_vectorcall = +[](PyType* type, const Args& args) { return vectorcall(nativeOf(type)[Py_tp_vectorcall], type, args); };
    if (id == Py_tp_call && value && type->has(HaveVectorcall))
        type->tp_call = callInstance;
}
static void inheritNativeSlots(PyType* type)
{
    auto &native = nativeOf(type), &inherited = *static_cast<NativeType*>(TRY_VOID(type->base->native));
    for (unsigned id : { Py_tp_alloc, Py_tp_call, Py_tp_clear, Py_tp_del, Py_tp_getattr, Py_tp_is_gc, Py_tp_setattr, Py_tp_traverse, Py_tp_free, Py_am_send }) {
        if (!native[id] && inherited[id] && (id != Py_tp_free || type->has(HaveGC) <= type->base->has(HaveGC)))
            id == Py_tp_alloc ? setSlot(type, id, inherited[id]) : void(native[id] = inherited[id]);
    }
    native.dictOffset = native.dictOffset ?: inherited.dictOffset;
    native.vectorcallOffset = native.vectorcallOffset ?: inherited.vectorcallOffset;
    native.needsDeallocation |= inherited.needsDeallocation;
}
static bool finishType(PyType* type, SlotTable& table, ssize size, CType* definition = nullptr)
{
    PyType* base = type->base;
    auto flags = type->flags;
    type->basicSize = (size = size ?: base->sizeForC) - (base->sizeForC - base->basicSize);
    auto* model = std::ranges::find_if(*type->bases, [](JSValue base) { return hasFieldsOfRuntime(asType(base)); });
    bool hasData = size > base->sizeForC || type->itemSize || !(flags & HeapType) || table.values[Py_tp_new];
    type->layout = model != type->bases->end() ? asType(*model)->layout : hasData && base->layout.classInfo == PyInstance::info() ? layoutOf<PyNativeObject> : base->layout;
    auto& native = makeNative(type);
    for (auto [id, value] : table.all)
        setSlot(type, id, table.values[id]);
    native.vectorcallOffset = definition ? definition->words[CType::tp_vectorcall_offset] : 0;
    for (auto* member : untilEnd<CMemberDef>(flags & HeapType ? native[Py_tp_members] : nullptr)) {
        native.members.append({ member->name, member->type, member->offset + !!(member->flags & CMemberDef::relativeOffset) * offsetOfTypeData(base), member->flags & ~CMemberDef::relativeOffset, member->doc });
        for (auto [special, offset] : { std::pair { "__weaklistoffset__", &type->weakListOffset }, { "__dictoffset__", &type->dictOffset }, { "__vectorcalloffset__", &native.vectorcallOffset } }) {
            if (strcmp(member->name, special))
                continue;
            TRY(member->type == CMemberDef::SSize || systemError("type of %s must be Py_T_PYSSIZET", special));
            TRY(native.members.last().flags == ReadOnly || systemError("flags for %s must be Py_READONLY or (Py_READONLY | Py_RELATIVE_OFFSET)", special));
            *offset = native.members.last().offset;
        }
    }
    if (native.members.append({ }); native[Py_tp_members] && !definition)
        native[Py_tp_members] = native.members.begin();
    if (!definition && (!native[Py_tp_alloc] || native[Py_tp_alloc] == PyType_GenericAlloc)) {
        TRY(base->sizeForC <= size || typeError("tp_basicsize for type '%s' (%zd) is too small for base '%s' (%zd)", type, size, base, base->sizeForC));
        for (auto [what, offset] : { std::pair { "weaklist", type->weakListOffset }, { "dict", type->dictOffset }, { "vectorcall", native.vectorcallOffset } })
            TRY(offset + 8 <= size || typeError("%s offset %zd is out of bounds for type '%s' (tp_basicsize = %zd)", what, offset, type, size));
    }
    for (auto [flag, offset, managed, what] : { std::tuple { ManagedDict, &type->dictOffset, -1, "DICT flag but tp_dictoffset" }, { ManagedWeakRef, &type->weakListOffset, -32, "WEAKREF flag but tp_weaklistoffset" } })
        TRY(!((flags | base->flags) & flag) || *offset == managed || !std::exchange(*offset, managed) || typeError("type %s has the Py_TPFLAGS_MANAGED_%s is set", type, what));
    TRY(!(flags & (ManagedDict | ManagedWeakRef)) || ((flags | base->flags) & HaveGC) || systemError("type %s has the Py_TPFLAGS_MANAGED_%s flag but not Py_TPFLAGS_HAVE_GC flag", type, flags & ManagedDict ? "DICT" : "WEAKREF"));
    native.dictOffset = type->dictOffset > 0 ? type->dictOffset : type->dictOffset < -1 && !type->itemSize ? size + type->dictOffset : 0;
    TRY(!(flags & ManagedDict) || (flags & HeapType) || systemError("type %s has the Py_TPFLAGS_MANAGED_DICT flag but not Py_TPFLAGS_HEAPTYPE flag", type));
    TRY(!(flags & HaveGC) || native[Py_tp_traverse] || base->has(HaveGC) || systemError("type %s has the Py_TPFLAGS_HAVE_GC flag but has no traverse function", type));
    if (native[Py_tp_getattr] && !type->tp_getattro)
        type->tp_getattro = +[](JSValue self, JSValue name) -> JSValue { return sq_itemExtension(nativeOf(typeOf(self))[Py_tp_getattr], self, std::bit_cast<ssize>(TRY(utf8ForC(name)))); };
    if (native[Py_tp_setattr] && !type->tp_setattro)
        type->tp_setattro = +[](JSValue self, JSValue name, JSValue value) -> bool { return sq_ass_itemExtension(nativeOf(typeOf(self))[Py_tp_setattr], self, std::bit_cast<ssize>(TRY(utf8ForC(name))), value); };
    inheritNativeSlots(type);
    PyDict* dict = type->dict();
    return type->ready(false, [&] -> bool {
        for (JSValue ancestor : *type->mro)
            TRY((flags & HeapType) || !asType(ancestor)->has(HeapType) || typeError("type '%.100s' is not dynamically allocated but its base type '%.100s' is dynamically allocated", type, asType(ancestor)));
        for (auto* def : untilEnd<CMethodDef>(native[Py_tp_methods])) {
            TRY((~def->flags & (METH_CLASS | METH_STATIC)) || valueError("method cannot be both class and static"));
            JSValue descriptor = newDescriptor(type, *TRY(methodDefFor(def, type, static_cast<MethodDef::Kind>(def->flags >> 4 & 3))));
            TRY(def->flags & METH_COEXIST ? dict->set(intern(newStr(def->name)), descriptor) : !!dict->setDefault(intern(newStr(def->name)), descriptor));
        }
        for (auto* def : untilEnd<CMemberDef>(native[Py_tp_members]))
            TRY(!strcmp(def->name, "__weaklistoffset__") || !strcmp(def->name, "__dictoffset__") || dict->setDefault(intern(newStr(def->name)), PyDescr_NewMember_(type, def)));
        for (auto* def : untilEnd<CGetSetDef>(native[Py_tp_getset]))
            native.getsets.append({ def->name, reinterpret_cast<Getter>(def->get), reinterpret_cast<Setter>(def->set), def->doc, &def->closure });
        return std::ranges::all_of(native.getsets, [&](auto& def) { return !!dict->setDefault(intern(newStr(def.name)), newDescriptor(type, def)); });
    }) && (type->has(TypeSubclass) || typeOfRemains(type), true);
}

static JSValue typeFromSlots(CSlot* slots, CTypeSpec* spec, PyType* metatype, JSValue module, JSValue bases)
{
    SlotTable table { false, !!spec, spec ? spec->name : nullptr };
    TRY(table.read(slots, spec));
    for (auto [id, value] : table.all) {
        TRY(!spec || id < Py_tp_name || systemError("%s must not be used with PyType_Spec", slotNames[id]));
        TRY(id < Py_tp_basicsize || id > Py_tp_itemsize || std::bit_cast<ssize>(value) > 0 || systemError("%s must be positive", slotNames[id]));
    }
    if (void*& token = table.values[Py_tp_token]; table.saw[Py_tp_token] && !token)
        token = TRY(spec ?: systemError("Py_tp_token: Py_TP_USE_SPEC (NULL) can only be used with PyType_Spec"));
    const char* name = TRY(table.name ?: systemError(spec ? "Type spec does not define the name field." : "Py_tp_name slot is required."));
    ssize basicSize = spec ? std::max(spec->basicSize, 0) : table.get<ssize>(Py_tp_basicsize), extraSize = spec ? std::max(-spec->basicSize, 0) : table.get<ssize>(Py_tp_extra_basicsize);
    unsigned flags = spec ? spec->flags : table.get<uint64_t>(Py_tp_flags);
    TRY(!basicSize || !extraSize || systemError("type %s: Py_tp_basicsize and Py_tp_extra_basicsize are mutually exclusive", name));
    for (auto* member : untilEnd<CMemberDef>(table.values[Py_tp_members])) {
        if ((member->flags & CMemberDef::relativeOffset) && !isValidIndex(member->offset, extraSize))
            return systemError(member->offset < 0 ? "Member offset must not be negative" : extraSize ? "Member offset out of range (0..extra_basicsize)" : "With Py_RELATIVE_OFFSET, basicsize must be extended");
    }
    if (bases = bases ?: *table.get<Object>(Py_tp_bases) ?: *table.get<Object>(Py_tp_base) ?: ty().object; !isTuple(bases))
        bases = tupleOf(bases);
    bases = properTypes(asTuple(bases));
    PyType* base = TRY(bestBase(asTuple(bases)));
    TRY(!(flags & ImmutableType) || checkImmutableBases(name, asTuple(bases)->span()));
    metatype = TRY(calculateMetaclass(metatype ?: asType(*table.get<Object>(Py_tp_metaclass) ?: ty().type), asTuple(bases)));
    TRY(!metatype->tp_new || metatype->tp_new == ty().type->tp_new || typeError("Metaclasses with custom tp_new are not supported."));
    TRY(!extraSize || !base->itemSize || ((base->flags | flags) & ItemsAtEnd) || systemError("Cannot extend variable-size class without Py_TPFLAGS_ITEMS_AT_END."));

    PyType* type = TRY(allocateAs<PyType>(metatype));
    type->flags = (flags & ~Ready) | HeapType;
    type->module = module ?: *table.get<Object>(Py_tp_module);
    type->base = base;
    type->bases = asTuple(bases);
    type->fullName = type->ownedName = name;
    type->qualname = type->heapName = TRY(strFromC(type->shortName()));
    type->ownedDoc = table.get<const char*>(Py_tp_doc);
    type->itemSize = spec ? spec->itemSize : table.get<ssize>(Py_tp_itemsize);
    TRY(finishType(type, table, extraSize ? offsetOfTypeData(base) + roundUpToMultipleOf<16>(extraSize) : basicSize));
    PyDict* dict = type->dict();
    if (JSValue doc = docWithoutSignature(name, type->ownedDoc); !type->ownedDoc.isNull())
        dict->set(ID(__doc__), isNone(TRY(doc)) ? emptyStr() : doc);
    if (const char* dot = strrchr(name, '.'); !dict->get(ID(__module__)))
        TRY(dot ? dict->set(ID(__module__), newStr(std::string_view(name, dot))) : deprecationWarning("builtin type %.200s has no __module__ attribute", name));
    return type->modified(), type;
}
API(PyType_FromSlots)(CSlot* slots) { return typeFromSlots(slots, nullptr, nullptr, { }, { }); }
API(PyType_FromMetaclass)(PyType* metatype, Optional module, CTypeSpec* spec, Optional bases) { return typeFromSlots(spec->slots, spec, metatype, module, bases); }
API(PyType_FromModuleAndSpec)(Optional module, CTypeSpec* spec, Optional bases) { return typeFromSlots(spec->slots, spec, nullptr, module, bases); }
API(PyType_FromSpecWithBases)(CTypeSpec* spec, Optional bases) { return typeFromSlots(spec->slots, spec, nullptr, { }, bases); }
API(PyType_FromSpec)(CTypeSpec* spec) { return typeFromSlots(spec->slots, spec, nullptr, { }, { }); }
static CMemberDef* membersOf(const TypeSpec* spec)
{
    return ext().members.ensure(spec, [&] {
        auto* result = new Vector<CMemberDef>;
        for (auto* member = spec->members; result->append({ member->name, CMemberDef::OfRuntime, std::bit_cast<ssize>(member), member->flags & ReadOnly, member->doc }), member->name;)
            ++member;
        return result->begin();
    }).iterator->value;
}
API(PyType_GetSlot)(PyType* type, unsigned id) -> void*
{
    TRY(((id = resolveSlot(id, false)) && isSlotOf(id, false) && id < Py_slot_subslots) || badSlot("type", id));
    void* inherited = type->native && id >= Py_tp_alloc && id <= Py_tp_token ? nativeOf(type)[id] : nullptr;
    switch (id) {
    case Py_tp_base: return std::bit_cast<void*>(toC(type->base.get()));
    case Py_tp_bases: return type->bases;
    case Py_tp_doc: return const_cast<char*>(type->spec ? type->spec->doc : type->has(HeapType) ? type->ownedDoc.data() : docOfNative(type));
    case Py_tp_alloc: return inherited && inherited != PyType_GenericAlloc ? slotToC(numberOfSlots, inherited) : reinterpret_cast<void*>(PyType_GenericAlloc);
    case Py_tp_free: return freeFunctionOf(type);
    case Py_tp_dealloc: return ownSlot(type, id) ?: type->has(HeapType) ? reinterpret_cast<void*>(subtypeDealloc) : type->native ? PyType_GetSlot_(type->base, id) : reinterpret_cast<void*>(baseDealloc);
    case Py_tp_traverse: case Py_tp_clear: return inherited || !type->has(HaveGC) ? inherited : reinterpret_cast<void*>(+[] { return 0; });
    case Py_tp_is_gc: return inherited || !type->has(TypeSubclass) ? inherited : reinterpret_cast<void*>(+[](CType* type) -> int { return type->words[CType::tp_flags] & HeapType; });
    case Py_tp_members: return type->spec && type->spec->members->name ? membersOf(type->spec) : ownSlot(type, id);
    case Py_tp_methods: case Py_tp_getset: case Py_tp_token: case Py_tp_vectorcall: return ownSlot(type, id);
    default: return ownSlotOf[id] == numberOfSlots || (id == Py_tp_call && type->tp_call == callInstance) ? inherited : slotToC(ownSlotOf[id], type->slot(static_cast<SlotID>(ownSlotOf[id])));
    }
}

// Types as C sees them

static constexpr const char* builtForOtherABI = "built for CPython, but not for abi3t";
static uintptr_t checksumOf(CType& fields)
{
    uintptr_t result = fields.words[CType::tp_flags] + fields.words[CType::tp_basicsize];
    for (unsigned id : slotsOfTypes())
        result = result * 31 + std::bit_cast<uintptr_t>(*(fields.placeOf(fieldOf[id]) ?: &fields.get(CType::tp_cache)));
    return result;
}
static void describe(PyType* type)
{
    using enum CType::Field;
    CType& fields = *type->forC;
    type->isStaleForC = false;
    fields.head().type = toC(typeOf(type));
    TRY_VOID(type->mro && type->versionForC != &type->version);
    bool isStatic = !type->has(HeapType) && (!type->spec || type->layout.classInfo == PyStructSequence::info());
    if (type->checksumForC)
        noticeChanges(type);
    auto* base = std::bit_cast<CType*>(toC(type->base.get()));
    for (auto& group : CType::groups) {
        if (auto& pointer = fields.get(group.pointer); !pointer)
            pointer = isStatic ? base->get(group.pointer) : type->has(HeapType) || std::ranges::any_of(slotsOfTypes(), [&](unsigned id) { return group.has(fieldOf[id]) && PyType_GetSlot_(type, id); }) ? &fields.get(group.first) : nullptr;
    }
    fields.words[tp_flags] = type->flags;
    for (unsigned id : slotsOfTypes()) {
        if (void **place = fields.placeOf(fieldOf[id]), *value = PyType_GetSlot_(type, id); place && *place != value)
            *place = value;
    }
    bool hasFieldForDict = (type->native && type->native->dictOffset) || type->has(TypeSubclass) || type->layout.classInfo == PyModule::info();
    for (auto [field, value] : { std::pair { tp_basicsize, type->sizeForC }, { tp_itemsize, type->itemSize }, { tp_vectorcall_offset, type->native ? nativeOf(type).vectorcallOffset : 0 }, { tp_weaklistoffset, type->weakListOffset },
             { tp_dictoffset, hasFieldForDict ? type->dictOffset : -type->hasDict() }, { tp_version_tag, type->version }, { tp_name, std::bit_cast<ssize>(type->name()) } })
        fields.words[field] = value;
    fields.get<Object>(tp_mro) = type->mro.get(), fields.get<Object>(tp_dict) = type->has(StaticBuiltin) ? nullptr : type->dict();
    type->checksumForC = checksumOf(fields);
    TRY_VOID(type->has(HeapType));
    for (auto [field, value] : { std::pair { ht_name, type->nameObject() }, { ht_qualname, type->qualnameObject() }, { ht_module, type->module.get() }, { ht_slots, type->slotNames.get() } })
        fields.get<Object>(field) = value;
}
void PyType::noteChangeForC() { ext().staleTypes.append(this), ext().hasNews = true; }
void tellNews()
{
    TRY_VOID(!rt().isOnlyLooking);
    ext().hasNews = false, announceNewObjects();
    while (!ext().staleTypes.isEmpty())
        describe(ext().staleTypes.takeLast());
}
static void noticeChanges(PyType* type)
{
    TRY_VOID(!type->spec && type->has(Ready) && type->versionForC != &type->version);
    uintptr_t checksum = checksumOf(*type->forC);
    TRY_VOID(checksum != std::exchange(type->checksumForC, checksum));
    type->flags = type->forC->words[CType::tp_flags];
    if (ssize more = type->forC->words[CType::tp_basicsize] - type->sizeForC; more > 0 && type->layout.classInfo == PyNativeObject::info())
        type->basicSize += more, type->sizeForC += more;
    for (unsigned id : slotsOfTypes()) {
        void** place = type->forC->placeOf(fieldOf[id]);
        TRY_OR(continue, place && *place != PyType_GetSlot_(type, id));
        if (!type->ownedNative)
            makeNative(type), inheritNativeSlots(type);
        setSlot(type, id, *place), type->modified();
    }
}
static JSValue bind(JSObject* object, CObject* memory)
{
    bool describes = true;
    if (size_t index = memory->word >> 4; memory->word & CObject::IsSymbol) {
        ext().symbols.grow(std::max(index + 1, ext().symbols.size())), ext().symbols[index] = asObject(faceOf(object)), incRef(JSValue::encode(object)), ext().immortals.add(object);
        if (auto& describedBy = staticAt(memory).describedBy; (describes = isMainInterpreter() || !findInterpreter(describedBy)))
            describedBy = rt().id;
    } else
        memory->word = JSValue::encode(faceOf(object)) | CObject::IsNoCell;
    if (!isProperType(object))
        return as<PyStandIn>(object)->forC = memory, object;
    if (asType(object)->forC = reinterpret_cast<CType*>(memory); describes)
        asType(object)->versionForC = &asType(object)->forC->get<unsigned>(CType::tp_version_tag);
    return describe(asType(object)), faceOf(object);
}
// A module can pass a type around before it has filled it in.
static bool ready(CType* fields, bool isProvisional)
{
    using enum CType::Field;
    CObject& head = fields->head();
    PyType* type = objectAt(&head) ? asType(objectAt(&head)) : nullptr;
    bool isKnown = !type && isSymbol(&head);
    if (isKnown && (staticAt(&head).spec || (head.word >> 4 < ext().symbols.size() && ext().symbols[head.word >> 4])))
        type = asType(valueOf(&head));
    if (type && type->has(Ready | Readying))
        return noticeChanges(type), true;
    if (type && ext().provisionalTypes.removeFirst(type)) {
        std::ranges::for_each(*type->bases, [&](JSValue base) { asType(base)->subclasses.removeAllMatching([&](auto& subclass) { return subclass.get() == type; }); });
        static_cast<Slots&>(*type) = { }, type->mro = nullptr, type->structureIfMade = nullptr, std::ignore = type->ownedNative.release();
        type->versionForC = &fields->get<unsigned>(tp_version_tag), delete std::exchange(staticAt(&head).definition, nullptr);
    }
    TRY(ext().trustsDefinitions || static_cast<uint32_t>(head.word) != 3U << 30 || raise(ty().ImportError, builtForOtherABI));
    TRY(fields->words[tp_name] || systemError("Type does not define the tp_name field."));
    CType* definition = fields;
    if (head.word = type || isKnown ? head.word : CObject::Static; !type || isKnown) {
        auto& entry = staticAt(&head);
        if (isKnown = entry.definition; !isKnown) {
            memcpy(entry.definition = new CType { }, fields, (fields->words[tp_flags] & HeapType ? size : am_await) * sizeof(void*));
            for (auto& group : CType::groups)
                fields->words[group.pointer] && memcpy(entry.definition->get(group.pointer) = &entry.definition->get(group.first), fields->get(group.pointer), (group.end - group.first) * sizeof(void*));
            entry.bases = WTF::map((fields->get<PyTuple*>(tp_bases) ?: emptyTuple())->span(), toC);
        }
        definition = entry.definition;
    }
    auto take = [&](unsigned field) { return isKnown ? JSValue() : New(fields->get<New>(field)).take(); };
    PyType* base = asType(New(definition->get<New>(tp_base)).take() ?: ty().object);
    isProvisional &= !isKnown;
    TRY(base->has(Ready) || isProvisional || ready(base->forC, false));
    if (!type) {
        type = asType(allocateWithItems(definition->head().type ? asType(fromC(definition->head().type)) : typeOf(base), 0));
        bind(immortal(type), &head);
    }
    if (isProvisional)
        type->versionForC = &type->version, ext().provisionalTypes.append(type);
    type->flags = definition->words[tp_flags], type->itemSize = definition->words[tp_itemsize], type->dictOffset = definition->words[tp_dictoffset], type->weakListOffset = definition->words[tp_weaklistoffset];
    type->fullName = definition->get<const char*>(tp_name), type->ownedDoc = definition->get<const char*>(tp_doc);
    type->base = base, type->dictIfFilled = isProvisional ? nullptr : asOrNull<PyDict>(take(tp_dict));
    type->bases = asTuple(take(tp_bases) ?: definition->words[tp_bases] ? newTuple(staticAt(&head).bases.map(fromC).span()) : tupleOf(base));
    if (type->has(HeapType))
        type->heapName = take(ht_name), type->qualname = take(ht_qualname), type->module = take(ht_module);
    else
        type->flags |= ImmutableType | (base == ty().object && !definition->words[tp_new] ? DisallowInstantiation : 0);
    SlotTable table { };
    for (unsigned id : slotsOfTypes()) {
        if (void** place = definition->placeOf(fieldOf[id]); place && *place)
            table.all.append({ id, table.values[id] = *place });
    }
    TRY(finishType(type, table, definition->words[tp_basicsize], definition));
    for (unsigned id : slotsOfTypes()) {
        if (auto slot = static_cast<SlotID>(ownSlotOf[id]); ownSlotOf[id] < numberOfSlots && !definition->placeOf(fieldOf[id]))
            type->slot(slot) = base->slot(slot);
    }
    if (isProvisional)
        type->flags &= ~Ready;
    if (ext().isRunningModule && (isProvisional || !type->has(HeapType)))
        ext().typesOfModule.append(type);
    return type->modified(), willReturnToC(), true;
}
API(PyType_Ready)(CType* fields) { return ready(fields, false); }
bool finishProvisionalType(PyType* type) { return !rt().extensions || !ext().provisionalTypes.contains(type) || ready(type->forC, false); }
JSValue valueOf(CObject* memory)
{
    uintptr_t word = memory->word;
    if (word > CObject::Fresh && !(word & CObject::IsSymbol))
        return word & CObject::IsBeingWritten ? finishDraft(memory) : void(), JSValue::decode(word & ~3);
    if (auto& symbols = ext().symbols; (word & CObject::IsSymbol) && word >> 4 < symbols.size() && symbols[word >> 4])
        return symbols[word >> 4];
    if ((word & CObject::IsSymbol) && word >> 4 < std::size(singletons))
        return singletons[word >> 4].second();
    DeferGC deferGC(vm());
    if (TypeSpec* spec = word & CObject::IsSymbol ? staticAt(memory).spec : nullptr)
        return bind(typeFromSpec(*spec), memory);
    PyType* type = memory->type ? asType(fromC(memory->type)) : ty().type;
    if (ErrorSaver saver; type->has(TypeSubclass))
        return ready(reinterpret_cast<CType*>(memory), ext().isRunningModule) ? valueOf(memory) : (printError(), fatalError("a type that cannot be made ready is being used"), JSValue());
    if (!type->structureOfStandIns) {
        type->structureOfStandIns = type->newStructure(TypeInfo(PyStandInType, JSView::structureFlags), PyStandIn::info());
        type->instanceStructure()->hasReadOnlyOrGetterSetterPropertiesExcludingProto() ? type->structureOfStandIns->setContainsReadOnlyProperties() : void();
    }
    auto* object = makeCell<PyStandIn>(type->structureOfStandIns, sizeof(PyStandIn));
    return word == CObject::Fresh ? *New(bind(didAllocate(type, object), memory)) : bind(immortal(object), staticAt(memory).address);
}
struct CWrapperDef {
    const char* name;
    ssize offset;
    void* function;
    void* wrapper;
    const char* doc;
    int flags;
    Object nameObject;
};
JSValue callExtensionWrapper(void* definition, void* wrapped, JSValue self, const Args& args)
{
    auto* def = static_cast<CWrapperDef*>(definition);
    TRY(((def->flags & 1) || !args.keywords || typeError("wrapper %s() takes no keyword arguments", def->name)) && mayCallC());
    return checkResult(self, callC(def->wrapper, toC(self), newTuple(args.positional()), wrapped, TRY(args.keywordsAsDict())));
}
API(PyDescr_NewWrapper)(PyType* type, CWrapperDef* def, void* wrapped) -> JSValue
{
    auto* result = as<PyWrapperDescriptor>(def->wrapper ? newDescriptor(type, *rememberedFor(def, SlotDef { def->name, { }, SlotDef::Extension, def }), wrapped) : newDescriptor(type, *slotDefNamed(TRY(nameFromC(def->name))), slotFromC(wrapped)));
    return result->ownerForC = type->forC, result->defForC[0] = def, result->defForC[1] = wrapped, result;
}
JSValue docOfWrapper(PyWrapperDescriptor* self) { return docWithoutSignature(self->def->name, static_cast<const CWrapperDef*>(self->defForC[0])->doc); }
static CObject* placeFor(PyType* type)
{
    if (type->spec)
        return registerSymbols(), staticAt(nullptr, const_cast<TypeSpec*>(type->spec)).address;
    if (!type->ownedForC)
        type->ownedForC.reset(new (calloc(typeOf(type)->sizeForC + sizeof(CMemberDef), 1)) CObject { JSValue::encode(type) | CObject::IsNoCell });
    return static_cast<CObject*>(type->ownedForC.get());
}
uintptr_t lastingAddressOf(JSCell* cell) { return standsForType(cell) ? std::bit_cast<uintptr_t>(cell) : rt().extensions || !isType(cell) ? addressOf(cell) : std::bit_cast<uintptr_t>(placeFor(asType(cell))); }
uintptr_t addressOf(JSCell* cell)
{
    auto* info = cell->classInfo();
    if (cell->type() == PyStandInType)
        return std::bit_cast<uintptr_t>(as<PyStandIn>(cell)->forC) ?: std::bit_cast<uintptr_t>(cell);
    if (PyType* type = isType(cell) ? asType(cell) : nullptr) {
        if (type->follows)
            type = type->base;
        if (!type->forC)
            bind(type, placeFor(type));
        return std::bit_cast<uintptr_t>(type->forC);
    }
    if (auto* function = static_cast<PyBuiltin*>(cell); info == PyBuiltin::info())
        function->defForC = function->defForC ?: typeOf(cell)->isSubtypeOf(ty().builtin_function_or_method) ? describe(function->def) : nullptr;
    else if (auto* descriptor = static_cast<PyDescriptor*>(cell); info->parentClass == PyDescriptor::info() && !descriptor->ownerForC) {
        descriptor->ownerForC = std::bit_cast<void*>(toC(descriptor->owner.get()));
        if (auto* def = static_cast<PyWrapperDescriptor*>(cell)->def; info == PyWrapperDescriptor::info())
            descriptor->defForC[0] = rememberedFor(def, CWrapperDef { .name = def->name, .doc = def->doc }), descriptor->defForC[1] = slotToC(static_cast<unsigned>(def->slot), as<PyWrapperDescriptor>(cell)->wrapped);
        else if (auto* def = static_cast<PyGetSetDescriptor*>(cell)->def; info == PyGetSetDescriptor::info())
            descriptor->defForC[0] = def->closure ? reinterpret_cast<CGetSetDef*>(def->closure + 1) - 1 : rememberedFor(def, CGetSetDef { .name = def->name, .doc = def->doc });
        else if (auto& def = static_cast<PyMemberDescriptor*>(cell)->def; info == PyMemberDescriptor::info())
            descriptor->defForC[0] = def.extension ?: new CMemberDef { utf8ForC(descriptor->name), CMemberDef::OfRuntime, std::bit_cast<ssize>(&def), def.flags & ReadOnly, def.doc };
        else
            descriptor->defForC[0] = describe(as<PyMethodDescriptor>(cell)->def);
    }
    return std::bit_cast<uintptr_t>(cell);
}
API(Py_TYPE)(uintptr_t bits) { return unlessCell(bits) ? unlessCell(bits)->type : std::bit_cast<uintptr_t>(typeForC(JSValue::decode(bits))->forC) ?: toC(typeForC(JSValue::decode(bits))); }
API(Py_IS_TYPE)(uintptr_t object, uintptr_t type) -> int { return Py_TYPE_(object) == type; }
API(PyType_IsSubtype)(PyType* type, PyType* other) -> int { return type->isSubtypeOf(other); }
API(PyType_GetFlags)(PyType* type) { return type->flags; }
API(PyType_GetName)(PyType* type) { return type->nameObject(); }
API(PyType_GetQualName)(PyType* type) { return type->qualnameObject(); }
API(PyType_GetModuleName)(PyType* type) { return type->moduleName(); }
API(PyType_GetFullyQualifiedName)(PyType* type) { return type->fullyQualifiedName(); }
API(PyType_Modified)(PyType* type) { noticeChanges(type), type->modified(); }
API(PyType_ClearCache)() { return rt().nextTypeVersion - 1; }
API(PyType_Freeze)(PyType* type) { return checkImmutableBases(type->name(), type->mro->span().subspan(1)) && (type->flags |= ImmutableType, type->modified(), true); }
API(PyObject_GetTypeData)(uint8_t* object, PyType* type) { return object + offsetOfTypeData(type->base); }
API(PyType_GetTypeDataSize)(PyType* type) { return std::max<ssize>(type->sizeForC - offsetOfTypeData(type->base), 0); }
API(PyModule_GetState_DuringGC)(Optional module) -> void* { return TRY(nativeModuleOf(module))->state; }
API(PyType_GetModule_DuringGC)(PyType* type) -> Object { return type->module.get(); }
API(PyType_GetModule)(PyType* type) -> Object { return type->module.get() ?: typeError("PyType_GetModule: Type '%s' %s", type, type->has(HeapType) ? "has no associated module" : "is not a heap type"); }
API(PyType_GetModuleState_DuringGC)(PyType* type) { return PyModule_GetState_DuringGC_({ type->module }); }
API(PyType_GetModuleState)(PyType* type) { return PyModule_GetState_DuringGC_({ *PyType_GetModule_(type) }); }
static PyType* findBase(PyType* type, const auto& predicate)
{
    if (predicate(type))
        return type;
    for (JSValue base : *(type->mro ? type->mro.get() : type->bases.get())) {
        if (PyType* found = !type->mro ? findBase(asType(base), predicate) : predicate(asType(base)) ? asType(base) : nullptr)
            return found;
    }
    return nullptr;
}
API(PyType_GetModuleByToken_DuringGC)(PyType* type, void* token) -> Object { return TRY(findBase(type, [&](PyType* base) { return nativeModuleOf(base->module) && nativeModuleOf(base->module)->token == token; }))->module.get(); }
API(PyType_GetModuleByToken)(PyType* type, void* token) { return *PyType_GetModuleByToken_DuringGC_(type, token) ?: typeError("PyType_GetModuleByDef: No superclass of '%s' has the given module", type); }
API(PyType_GetModuleByDef)(PyType* type, void* token) -> Object { return PyType_GetModuleByToken_(type, token); }
template<typename Reference> static Truth baseByToken(JSValue type, void* token, Reference* result)
{
    bool isValid = token && isType(type);
    PyType* found = isValid ? findBase(asType(type), [&](PyType* base) { return ownSlot(base, Py_tp_token) == token; }) : nullptr;
    if (result)
        *result = found;
    return isValid ? Truth(!!found) : std::same_as<Reference, Object> ? Failure() : token ? typeError("expected a type, got a '%T' object", type) : systemError("PyType_GetBaseByToken called with token=NULL");
}
EXPORT(PyType_GetBaseByToken, baseByToken<New>) EXPORT(PyType_GetBaseByToken_DuringGC, baseByToken<Object>) EXPORT(PyObject_GetTypeData_DuringGC, PyObject_GetTypeData_)

struct CStructSequenceDescription {
    const char* name;
    const char* doc;
    std::pair<const char*, const char*>* fields;
    int visibleCount;
};
static TypeSpec* specFor(CStructSequenceDescription* description)
{
    auto* members = new Vector<MemberDef>;
    int count = 0;
    for (; description->fields[count].first; ++count) {
        if (auto [name, doc] = description->fields[count]; name != PyStructSequence_UnnamedField)
            members->append({ name, MemberDef::Object, ReadOnly, static_cast<uint16_t>(sizeof(PyTuple) + count * sizeof(JSValue)), doc });
    }
    members->append({ .offset = static_cast<uint16_t>(sizeof(PyTuple) + count * sizeof(JSValue)) });
    auto* spec = new TypeSpec(*asType(TRY(importAttr(ID(posix), ID(terminal_size))))->spec);
    spec->name = strdup(description->name), spec->doc = description->doc ? strdup(description->doc) : nullptr, spec->members = members->begin(), spec->basicSize = 32 + 8 * (count - description->visibleCount), spec->file = nullptr, spec->slot = { };
    return spec;
}
API(PyStructSequence_NewType)(CStructSequenceDescription* description) -> PyType* { return typeFromSpec(*TRY(specFor(description))); }
API(PyStructSequence_InitType2)(CObject* type, CStructSequenceDescription* description) -> bool
{
    TypeSpec* spec = TRY(isSymbol(type) ? badInternalCall() : specFor(description));
    return spec->flags = (spec->flags & ~HeapType) | ImmutableType, !!valueOf(staticAt(type, spec).address);
}
EXPORT(PyStructSequence_InitType, PyStructSequence_InitType2_)

// Capsules

static bool namesMatch(const char* a, const char* b) { return a && b ? !strcmp(a, b) : a == b; }
static PyCapsule* capsuleOf(JSValue value, const char* function) { return value && isExactly(value, TYPE(capsule)) ? as<PyCapsule>(value) : valueError("PyCapsule_%s called with invalid PyCapsule object", function); }
#define ACCESSORS(Name, field) \
    EXPORT(PyCapsule_Get##Name, +[](Optional capsule) -> const void* { return TRY(capsuleOf(capsule, "Get" #Name))->field; }) \
    EXPORT(PyCapsule_Set##Name, +[](Optional capsule, char* value) -> bool { return TRY(capsuleOf(capsule, "Set" #Name))->field = value, watch(capsule.asCell()), true; })
ACCESSORS(Context, context) ACCESSORS(Name, name) ACCESSORS(Destructor, destructor)
API(PyCapsule_New)(void* pointer, const char* name, void* destructor) -> JSValue
{
    auto* capsule = as<PyCapsule>(newCapsule(TRY(pointer ?: valueError("PyCapsule_New called with null pointer")), name));
    capsule->destructor = destructor;
    return watch(capsule), capsule;
}
static void* pointerOf(JSValue capsule) { return as<PyCapsule>(capsule)->willBeUsed ? as<PyCapsule>(capsule)->willBeUsed(as<PyCapsule>(capsule)) : void(), as<PyCapsule>(capsule)->pointer; }
API(PyCapsule_IsValid)(Optional capsule, const char* name) -> int { return capsule && isExactly(capsule, TYPE(capsule)) && namesMatch(as<PyCapsule>(capsule)->name, name); }
API(PyCapsule_GetPointer)(Optional capsule, const char* name) -> void* { return namesMatch(TRY(capsuleOf(capsule, "GetPointer"))->name, name) ? pointerOf(capsule) : valueError("PyCapsule_GetPointer called with incorrect name"); }
API(PyCapsule_SetPointer)(Optional capsule, void* pointer) -> bool { return pointer ? !!(TRY(capsuleOf(capsule, "SetPointer"))->pointer = pointer) : valueError("PyCapsule_SetPointer called with null pointer"); }
API(PyCapsule_Import)(const char* name) -> void*
{
    Optional object;
    for (auto piece : std::string_view(*name ? name : ".") | std::views::split('.')) {
        JSString* part = decodeUTF8(bytesOf(std::string_view(piece)));
        object = { TRY(object ? getAttr(object, TRY(part)) : (part ? importModule(part) : JSValue()) ?: raise(ty().ImportError, "PyCapsule_Import could not import module \"%s\"", std::string_view(piece))) };
    }
    return PyCapsule_IsValid_(object, name) ? pointerOf(object) : attributeError("PyCapsule_Import \"%s\" is not valid", name);
}

// Modules

struct CABIInfo {
    enum { Stable = 1, GIL = 2, FreeThreaded = 4, Internal = 8, AdaptedHeaders = 0x4000 };
    uint8_t major;
    uint8_t minor;
    uint16_t flags;
    uint32_t buildVersion;
    uint32_t version;
};
API(PyABIInfo_Check)(CABIInfo* info, const char* module) -> bool
{
    auto fail = [&](const char* message) { return raise(ty().ImportError, "%s%s%U", module, module ? ": " : "", format(message, info ? info->version >> 24 : 0, info ? info->version >> 16 & 0xff : 0)); };
    if (!info || info->major != 1)
        return (info && !info->major) || fail(info ? "PyABIInfo version too high" : "NULL PyABIInfo");
    bool isStable = info->flags & CABIInfo::Stable, isCurrent = info->version >> 16 == Py_Version >> 16;
    if ((info->flags & CABIInfo::Internal) && (isStable || (info->version && info->version != Py_Version)))
        return isStable ? fail("cannot use both internal and stable ABI") : raise(ty().ImportError, "%s%sincompatible internal ABI (0x%x != 0x%x)", module, module ? ": " : "", info->version, Py_Version);
    if (info->version && (isStable ? info->version >> 16 > Py_Version >> 16 || info->version < 0x03020000 : !isCurrent))
        return fail(!isStable ? "incompatible ABI version (%d.%d)" : info->version > Py_Version ? "incompatible future stable ABI version (%d.%d)" : "invalid stable ABI version (%d.%d)");
    if ((info->flags & (CABIInfo::GIL | CABIInfo::FreeThreaded)) == CABIInfo::FreeThreaded)
        return fail("only compatible with free-threaded CPython");
    return ext().trustsDefinitions || !info->version || (info->flags & CABIInfo::AdaptedHeaders) || (isStable && ((info->flags & CABIInfo::FreeThreaded) || isCurrent)) || fail(builtForOtherABI);
}
EXPORT(PyModule_NewObject, newModule)
API(PyModule_New)(const char* name) -> JSValue { return newModule(TRY(strFromC(name))); }
API(PyModule_GetDict)(JSValue module) -> Object { return isModule(module) ? as<PyModule>(module)->dict.get() : badInternalCall(); }
static JSString* textIn(PyModule* module, JSString* name, const char* message) { return isStr(orNone(module->dict->get(name))) ? as<JSString>(module->dict->get(name)) : systemError(message); }
API(PyModule_GetNameObject)(PyModule* module) { return textIn(module, ID(__name__), "nameless module"); }
API(PyModule_GetFilenameObject)(PyModule* module) { return textIn(module, ID(__file__), "module filename missing"); }
API(PyModule_GetName)(PyModule* module) -> const char* { return utf8ForC(TRY(PyModule_GetNameObject_(module))); }
API(PyModule_GetFilename)(PyModule* module) -> const char* { return utf8ForC(TRY(PyModule_GetFilenameObject_(module))); }
API(PyModule_GetState)(PyModule* module) -> void* { return TRY(module->native)->state; }
API(PyModule_GetDef)(PyModule* module) -> void* { return TRY(module->native)->original; }
static bool checkModule(JSValue module) { return isModule(module) || typeError("expected module, got %T", module); }
API(PyModule_GetStateSize)(JSValue module, ssize* size) { return *size = nativeModuleOf(module) ? nativeModuleOf(module)->size : -(!isModule(module) || as<PyModule>(module)->dict == rt().sys || as<PyModule>(module)->dict == rt().builtins), checkModule(module); }
API(PyModule_GetToken_DuringGC)(JSValue module, void** token) { return *token = nativeModuleOf(module) ? nativeModuleOf(module)->token : nullptr, isModule(module); }
API(PyModule_GetToken)(JSValue module, void** token) { return PyModule_GetToken_DuringGC_(module, token) || checkModule(module); }
API(PyModule_AddObjectRef)(JSValue module, const char* name, Optional value) -> bool
{
    TRY(isModule(module) || typeError("PyModule_AddObjectRef() first argument must be a module"));
    return value ? as<PyModule>(module)->dict->set(intern(TRY(strFromC(name))), value) : !hasError() && systemError("PyModule_AddObjectRef() must be called with an exception raised if value is NULL");
}
API(PyModule_Add)(JSValue module, const char* name, Stolen value) { return PyModule_AddObjectRef_(module, name, { value }); }
API(PyModule_AddObject)(JSValue module, const char* name, New value) { return PyModule_AddObjectRef_(module, name, { *value }) && value.take(); }
API(PyModule_AddIntConstant)(JSValue module, const char* name, long value) { return PyModule_AddObjectRef_(module, name, { pyInt(value) }); }
API(PyModule_AddStringConstant)(JSValue module, const char* name, const char* value) { return PyModule_AddObjectRef_(module, name, { strFromC(value) }); }
API(PyModule_AddType)(JSValue module, PyType* type) { return finishProvisionalType(type) && PyModule_AddObjectRef_(module, type->shortName(), { type }); }
API(PyModule_SetDocString)(JSValue module, const char* doc) -> bool { return setAttr(module, ID(__doc__), TRY(strFromC(doc))); }
static bool addFunctions(JSValue module, JSValue name, CMethodDef* functions)
{
    for (auto* def : untilEnd<CMethodDef>(functions))
        TRY(def->flags & (METH_CLASS | METH_STATIC) ? valueError("module functions cannot set METH_CLASS or METH_STATIC") : setAttr(module, intern(newStr(def->name)), TRY(PyCFunction_NewEx_(def, { module }, { name }))));
    return true;
}
API(PyModule_AddFunctions)(PyModule* module, CMethodDef* functions) -> bool { return addFunctions(module, TRY(PyModule_GetNameObject_(module)), functions); }
static JSValue finishModule(JSValue module, JSValue name, const NativeModule& def)
{
    if (isModule(module))
        delete std::exchange(as<PyModule>(module)->native, new NativeModule(def)), watch(module.asCell());
    return addFunctions(module, name, def.methods) && (!def.doc || PyModule_SetDocString_(module, def.doc)) ? module : JSValue();
}
static bool checkOutcome(bool succeeded, const char* what, JSValue name, const char* verb = "setting")
{
    return succeeded ? !hasError() || raiseFromCause(ty().SystemError, "%s %S raised unreported exception", what, name) : !hasError() && systemError("%s %S failed without %s an exception", what, name, verb);
}
static JSValue moduleFromSlots(CSlot* slots, JSValue spec, CModuleDef* original)
{
    JSValue name = TRY(getAttr(spec, ID(name)));
    SlotTable table { true, !!original, TRY(isStr(name) ? utf8ForC(name) : badArgument()) };
    TRY(table.read(slots, original));
    NativeModule def { original ? *original : CModuleDef { }, table.values[Py_mod_token] ?: original, original };
    for (auto [id, value] : table.all) {
        constexpr const char* members[] = { "name", "doc", "size", "methods", "traverse", "clear", "free" };
        if (unsigned index = id - Py_mod_name; index < std::size(members) && std::exchange(std::bit_cast<void**>(&def.name)[index + (id > Py_mod_methods)], value) != value && original)
            return systemError("module %U: %s conflicts with PyModuleDef.m_%s", name, slotNames[id], members[index]);
        TRY(id != Py_mod_exec || original || !std::exchange(def.exec, value) || systemError("module %U has multiple Py_mod_exec slots", name));
        TRY(id != Py_mod_abi || PyABIInfo_Check_(static_cast<CABIInfo*>(value), table.name));
    }
    TRY(!original || def.token == original || systemError("module %U: arbitrary Py_mod_token not allowed with PyModuleDef", name));
    TRY(original || table.saw[Py_mod_abi] || systemError("module %U does not define Py_mod_abi, which is mandatory for modules defined from slots only.", name));
    TRY(def.size >= 0 || systemError("module %U: m_size may not be negative for multi-phase initialization", name));
    ssize support = table.saw[Py_mod_multiple_interpreters] ? table.get<ssize>(Py_mod_multiple_interpreters) : 1;
    TRY((!rt().isSubinterpreter || support > rt().config.ownsLock || checkLegacyExtensionIsAllowed(name)) && claimLibrary(original ?: static_cast<void*>(slots), name, support > 1 ? WithOthers : support && table.saw[Py_mod_multiple_interpreters] ? ForLife : ForGood));
    JSValue module = table.values[Py_mod_create] ? decRef(callC(table.values[Py_mod_create], toC(spec), original)) : newModule(name);
    TRY(checkOutcome(!!module, "creation of module", name));
    if (!isModule(module) && (def.size || def.traverse || def.clear || def.free))
        return systemError("module %U is not a module object, but requests module state", name);
    if (!isModule(module) && (table.saw[Py_mod_exec] || table.saw[Py_mod_token]))
        return systemError("module %U specifies %s, but did not create a ModuleType instance", name, table.saw[Py_mod_exec] ? "execution slots" : "a token");
    return finishModule(module, name, def);
}
API(PyModule_FromSlotsAndSpec)(CSlot* slots, JSValue spec) { return slots ? moduleFromSlots(slots, spec, nullptr) : systemError("PyModule_FromSlotsAndSpec called with NULL slots"); }
API(PyModuleDef_Init)(CModuleDef* def) -> CModuleDef*
{
    static std::atomic<ssize> count;
    TRY(ext().trustsDefinitions || def->word == CObject::Static || isSymbol(def) || raise(ty().ImportError, "%s: %s", def->name, builtForOtherABI));
    return _Py_SetType_(def, TYPE(moduledef)), def->index = def->index ?: ++count, def;
}
static bool checkDefinition(CModuleDef* def, JSValue name, int version)
{
    return SUCCEEDS(PyModuleDef_Init_(def)) && name && (version == 1013 || version == 3 || warn(ty().RuntimeWarning, format("Python C API version mismatch for module %.100S: This Python has API version 1013, module %.100S has version %d.", name, name, version)));
}
API(PyModule_FromDefAndSpec2)(CModuleDef* def, JSValue spec, int version) { return checkDefinition(def, getAttr(spec, ID(name)), version) ? moduleFromSlots(def->slots, spec, def) : JSValue(); }
API(PyModule_Create2)(CModuleDef* def, int version) -> JSValue
{
    TRY(!ext().packageContext || claimLibrary(def, newStr(ext().packageContext), ForGood));
    TRY(checkDefinition(def, strFromC(def->name), version));
    TRY(!def->slots || systemError("module %s: PyModule_Create is incompatible with m_slots", def->name));
    const char* dot = strrchr(ext().packageContext ?: "", '.');
    JSString* name = TRY(strFromC(dot && !strcmp(dot + 1, def->name) ? std::exchange(ext().packageContext, nullptr) : def->name));
    return finishModule(newModule(name), name, { *def, def, def, nullptr, def->size > 0 ? allocateZeroedForC(def->size, 1) : nullptr });
}
API(PyModule_ExecDef)(JSValue module, CModuleDef* def) -> bool
{
    SlotTable table { true, true };
    TRY(checkModule(module) && (!def || table.read(def->slots, true)));
    if (NativeModule* native = nativeModuleOf(module); native && native->size >= 0) {
        native->state = native->state ?: allocateZeroedForC(native->size, 1);
        table.all.append({ def ? 0 : Py_mod_exec, native->exec });
    }
    return std::ranges::all_of(table.all, [&](auto slot) {
        bool succeeded = slot.first != Py_mod_exec || !slot.second || !static_cast<int>(callC(slot.second, toC(module)));
        return checkOutcome(succeeded, succeeded ? "execution of module" : "execution of", module);
    });
}
API(PyModule_Exec)(JSValue module) { return PyModule_ExecDef_(module, nativeModuleOf(module) ? nativeModuleOf(module)->original : nullptr); }
static std::optional<std::string> nameInSymbols(JSString* name)
{
    std::string result = (isASCII(name) ? "_" : "U_") + std::string(TRY(encode(name, isASCII(name) ? "ascii" : "punycode", nullptr))->chars());
    return std::ranges::replace(result, '-', '_'), result;
}
static PyDict* modulesByIndex() { return asDict(UNTIL(EndOfModules, newDict())); }
API(PyState_FindModule)(CModuleDef* def) -> Object { return def->slots ? JSValue() : *modulesByIndex()->find(pyInt(def->index)); }
API(_PyState_AddModule)(void*, JSValue module, CModuleDef* def) { return def->slots ? systemError("PyState_AddModule called on module with slots") : modulesByIndex()->set(pyInt(def->index), module); }
API(PyState_AddModule)(JSValue module, CModuleDef* def)
{
    if (!def || *PyState_FindModule_(def) == module)
        fatalError(def ? utf8ForC(format("PyState_AddModule: module %p already added", module)) : "PyState_AddModule: module definition is NULL");
    return _PyState_AddModule_(nullptr, module, def);
}
API(PyState_RemoveModule)(CModuleDef* def) { return def->slots ? systemError("PyState_RemoveModule called on module with slots") : !!modulesByIndex()->pop(pyInt(def->index)); }

static auto runModule(const auto& function)
{
    SetForScope isRunningModule(ext().isRunningModule, true);
    size_t first = ext().typesOfModule.size();
    auto result = function();
    for (ErrorSaver saver; ext().typesOfModule.size() > first;)
        ready(ext().typesOfModule.takeLast()->forC, false);
    return result;
}
struct Extension {
    static Maybe find(JSValue name, JSValue path) { return TRY(of(name, path)).reload(); }
    static std::optional<Extension> of(JSValue name, JSValue path) { return Extension { TRY(utf8(name)), path ? TRY(fsConvert(path))->chars() : nullptr, TRY(nameInSymbols(Str(name).substring(Str(name).reverseFind('.') + 1))) }; }
    static auto& cache()
    {
        static NeverDestroyed<std::map<std::string, std::pair<CModuleDef*, ssize>>> all;
        return all.get();
    }
    // The definition and the index, if it is known to be initialized in a single phase.
    std::pair<CModuleDef*, ssize>& cached()
    {
        Locker locker { staticsLock };
        return cache()[std::string(path.view()) + '\0' + name.data()];
    }
    void inMainInterpreter(const auto& function) { inInterpreter(rt().root, [&] { prepareForExtensions(), function(); }); }
    CModuleDef* run(void* hook, JSValue& module)
    {
        SetForScope packageContext(ext().packageContext, name.data());
        SetForScope trusts(ext().trustsDefinitions, !path || path.view().contains(".abi3t"));
        const char* shown = strchr(suffix.c_str(), '_') + 1;
        uintptr_t result = runModule([&] { return callC(hook); });
        TRY(checkOutcome(result, "initialization of", newStr(shown), "raising") && (Py_TYPE_(result) || systemError("init function of %s returned uninitialized object", shown)));
        if (Py_TYPE_(result) == toC(TYPE(moduledef)))
            return std::bit_cast<CModuleDef*>(result);
        if (module = decRef(result); !nativeModuleOf(module) || !nativeModuleOf(module)->original || suffix[0] == 'U')
            return systemError("initialization of %s did not return %s", shown, suffix[0] == 'U' ? "PyModuleDef" : isModule(module) ? "a valid extension module" : "an extension module");
        return path && as<PyModule>(module)->add("__file__", intern(fsDecode(path.view()))), nativeModuleOf(module)->original;
    }
    JSValue load(void* hook, JSValue spec)
    {
        CModuleDef* def;
        JSValue module;
        TRY(claimLibrary(hook, newStr(name), WithOthers));
        inMainInterpreter([&, origin = currentRuntime] {
            if ((def = run(hook, module)) && module)
                cached() = { def, def->index }, def->size == -1 ? void(std::exchange(def->copy, as<PyModule>(module)->dict->copy()).take()) : void(def->init = hook);
            if (!def && origin != currentRuntime)
                reportUnraisable("Exception while importing from subinterpreter");
        });
        TRY(def || (!hasError() && raise(ty().ImportError, "failed to import from subinterpreter due to exception")));
        if (!module || rt().isSubinterpreter)
            return module ? TRY(reload()) : moduleFromSlots(def->slots, spec, def);
        return modulesByIndex()->set(pyInt(def->index), module) && setItem(rt().modules, newStr(name), module) ? module : JSValue();
    }
    Maybe reload()
    {
        auto [def, index] = cached();
        TRY_OR(return JSValue(), def && TRY((!rt().isSubinterpreter || checkLegacyExtensionIsAllowed(newStr(name))) && claimLibrary(def, newStr(name), WithOthers)) && (def->size == -1 ? !!def->copy.bits : !!def->init));
        JSValue module;
        TRY_KEEPING(def->size == -1 ? (module = addModule(newStr(name))) && fill(as<PyModule>(module), def) : run(def->init, module) && setItem(rt().modules, newStr(name), module));
        return modulesByIndex()->set(pyInt(index), module), module;
    }
    // Another interpreter gets what it can have an equivalent of.
    bool fill(PyModule* module, CModuleDef* def)
    {
        if (!rt().isSubinterpreter)
            return module->dict->merge(*def->copy);
        Vector<std::pair<CString, Function<JSValue()>>> items;
        inMainInterpreter([&] {
            for (auto [key, value] : *asDict(*def->copy)) {
                if (uintptr_t bits = toC(value); !isCounted(bits))
                    items.append({ *utf8(key), [=] { return fromC(bits); } });
                else if (isBuiltin(value))
                    items.append({ *utf8(key), [&, def = const_cast<CMethodDef*>(&describe(value))] { return PyCFunction_NewEx_(def, { module }, { module->name }); } });
                else if (isExceptionClass(value) && asType(value)->base->spec)
                    items.append({ *utf8(key), [name = *utf8(asType(value)->fullyQualifiedName()), base = toC(asType(value)->base.get())] { return newExceptionType(name, fromC(base)); } });
                else if (auto shared = Shared::of(value, true))
                    items.append({ *utf8(key), [shared = WTF::move(shared)] mutable { return shared->restore(); } });
                clearError();
            }
        });
        return finishModule(module, module->name, { *def, def, def }) && std::ranges::all_of(items, [&](auto& item) { return module->add(item.first, item.second()); });
    }
    CString name, path;
    std::string suffix;
};
API(_PyImport_ClearExtension)(JSString* name, JSString* path) -> bool
{
    Extension extension = TRY(Extension::of(name, path));
    auto [def, index] = std::exchange(extension.cached(), { });
    return !def || (extension.inMainInterpreter([&] { def->init = nullptr, def->index = 0, def->copy.take(); }), modulesByIndex()->pop(pyInt(index)));
}
API(PyImport_CreateModuleFromInitfunc)(JSValue spec, void* hook) -> JSValue
{
    JSValue name = TRY(hook ? getAttr(spec, ID(name)) : badInternalCall());
    return TRY(isStr(name) ? Extension::find(name, { }) : typeError("spec name must be string, not %T", name)) ?: TRY(Extension::of(name, { })).load(hook, spec);
}
JSValue createModuleWith(void* hook, JSValue spec) { return PyImport_CreateModuleFromInitfunc_(spec, hook); }
static bool wasFinalized;
void forgetExtensions()
{
    wasFinalized = true;
    for (auto [def, index] : std::exchange(Extension::cache(), { }) | std::views::values)
        def && (def->init = nullptr, def->copy.take());
    for (auto& object : statics().first)
        object.describedBy = -1;
    forgetOpenCodeHook();
}

#ifdef __ELF__
static auto dynamicEntries(uintptr_t section)
{
    std::array<uintptr_t, DT_JMPREL + 1> result { };
    for (auto* entry = std::bit_cast<const Elf64_Dyn*>(section); entry->d_tag; ++entry)
        result[entry->d_tag <= DT_JMPREL ? entry->d_tag : 0] = entry->d_un.d_val;
    return result;
}
#endif

// JavaScript may load another implementation, whose functions have the same names.
static void showSymbols(bool areShown)
{
    static Lock lock;
    static bool wereShown = true;
    Locker locker { lock };
    TRY_VOID(std::exchange(wereShown, areShown) != areShown);
    auto rename = [&](char* name) { (name += strspn(name, "_"))[0] == (areShown ? '?' : 'P') && strchr("yY", name[1]) && (*name ^= '?' ^ 'P'); };
#if OS(DARWIN)
    auto* header = std::bit_cast<const mach_header_64*>(_dyld_get_image_header(0));
    uintptr_t base = 0, offset = 0, size = 0;
    for (auto* command = std::bit_cast<const uint32_t*>(header + 1); command < std::bit_cast<const uint32_t*>(header + 1) + header->sizeofcmds / 4; command += command[1] / 4) {
        if (auto* segment = std::bit_cast<const segment_command_64*>(command); *command == LC_SEGMENT_64 && !strcmp(segment->segname, SEG_LINKEDIT))
            base = _dyld_get_image_vmaddr_slide(0) + segment->vmaddr - segment->fileoff;
        else if (*command == LC_DYLD_EXPORTS_TRIE || *command == LC_DYLD_INFO_ONLY)
            offset = command[command[1] / 4 - 2], size = command[command[1] / 4 - 1];
    }
    char* trie = std::bit_cast<char*>(base + offset);
    TRY_VOID(size && !vm_protect(mach_task_self(), base + offset, size, false, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY));
    [&](this const auto& self, char* node) -> void {
        node += 1 + *node;
        for (int count = static_cast<uint8_t>(*node++); count--;) {
            char* label = std::exchange(node, node + strlen(node) + 1);
            size_t child = 0;
            for (int shift = 0; child |= (*node & 127) << shift, *node++ & 128;)
                shift += 7;
            label[strspn(label, "_")] ? rename(label) : self(trie + child);
        }
    }(trie);
    vm_protect(mach_task_self(), base + offset, size, false, VM_PROT_READ);
#else
    dl_iterate_phdr([](dl_phdr_info* program, size_t, void* function) {
        auto entries = dynamicEntries(program->dlpi_addr + std::ranges::find(std::span(program->dlpi_phdr, program->dlpi_phnum), PT_DYNAMIC, &Elf64_Phdr::p_type)->p_vaddr);
        char *name = std::bit_cast<char*>(entries[DT_STRTAB] + (entries[DT_STRTAB] < program->dlpi_addr ? program->dlpi_addr : 0)), *end = name + entries[DT_STRSZ], *page = roundDownToMultipleOf(pageSize(), name);
        TRY_OR(return 1, !mprotect(page, end - page, PROT_READ | PROT_WRITE));
        for (; name < end; name += strlen(name) + 1)
            (*static_cast<decltype(rename)*>(function))(name);
        return mprotect(page, end - page, PROT_READ), 1;
    }, &rename);
#endif
}
static std::atomic<bool> hasOpenedLibraries;
void willLoadLibraryForJavaScript() { hasOpenedLibraries ? void() : showSymbols(false); }
static void* withSymbolsShown(const auto& function)
{
    bool hasRival = dlsym(RTLD_NEXT, "Py_Version");
    hasOpenedLibraries = true, registerSymbols(), showSymbols(true), dlerror();
    void* result = function(hasRival);
    return showSymbols(!hasRival), result;
}
void* functionOfSystem(const char* name) { return dlsym(RTLD_DEFAULT, name); }
void* findSymbol(void* library, const char* name)
{
    void* result = withSymbolsShown([&](bool) { return dlsym(library, name); });
#if OS(LINUX)
    if (result == functionOfSystem("unshare"))
        return std::bit_cast<void*>(+[](int flags) { return withoutHelpers([&] { return unshare(flags); }); });
    if (result == functionOfSystem("setns"))
        return std::bit_cast<void*>(+[](int file, int kind) { return withoutHelpers([&] { return setns(file, kind); }); });
#endif
    return result;
}

// The embedder exports its own idea of libuv, which would take the place of the one that a library brings.
void* openLibrary(const char* path, int flags)
{
    embedder.willLoadLibrary(), prepareForForksByLibraries();
    void* library = TRY(withSymbolsShown([&](bool hasRival) { return dlopen(path ? realFile(path).c_str() : path, hasRival ? (flags & ~RTLD_LAZY) | RTLD_NOW : flags); }));
#if defined(__ELF__) && !OS(ANDROID)
    link_map* object = nullptr;
    for (path && dlsym(library, "uv_version") && dlinfo(library, RTLD_DI_LINKMAP, &object); object; object = object->l_next) {
        uintptr_t base = std::bit_cast<uintptr_t>(object->l_addr);
        auto entries = dynamicEntries(std::bit_cast<uintptr_t>(object->l_ld));
        auto address = [&](int tag) { return entries[tag] + (entries[tag] < base ? base : 0); };
        for (auto [table, size] : { std::pair { DT_JMPREL, DT_PLTRELSZ }, { DT_RELA, DT_RELASZ } }) {
            for (auto& relocation : std::span(std::bit_cast<Elf64_Rela*>(address(table)), entries[size] / sizeof(Elf64_Rela))) {
                const char* name = std::bit_cast<char*>(address(DT_STRTAB) + std::bit_cast<Elf64_Sym*>(address(DT_SYMTAB))[ELF64_R_SYM(relocation.r_info)].st_name);
                void** place = std::bit_cast<void**>(base + relocation.r_offset);
                if (void* own = strncmp(name, "uv_", 3) || !dlsym(RTLD_DEFAULT, name) ? nullptr : dlsym(library, name); own && !mprotect(roundDownToMultipleOf(pageSize(), place), pageSize(), PROT_READ | PROT_WRITE))
                    *place = own;
            }
        }
    }
#endif
    return library;
}

JSValue createExtensionModule(JSValue spec)
{
    prepareForExtensions();
    JSValue name = TRY(getAttr(spec, ID(name)));
    JSValue path = TRY(getAttr(spec, ID(origin)));
    TRY((isStr(name) || typeError("module name must be a string")) && (isStr(path) || typeError("module filename must be a string")));
    TRY((Str(name).find(0) < 0 && Str(path).find(0) < 0) || valueError("embedded null character"));
    if (JSValue module = TRY(Extension::find(name, path)))
        return rt().config.verbose ? writeToStderr(format("import %U # previously loaded (%R)\n", name, path)) : void(), module;
    TRY(AUDIT("import", name, path, None, None, None));
    JSString* last = Str(name).substring(Str(name).reverseFind('.') + 1);
    std::string suffix = TRY(nameInSymbols(last)), file = TRY(fsConvert(path))->chars();
    void* library = openLibrary((file.contains('/') ? file : "./" + file).c_str(), rt().config.dlopenFlags);
    if (!library)
        return raiseImportError(ty().ImportError, fsDecode(dlerror() ?: "unknown dlopen() error"), last, path);
    if (void* hook = dlsym(library, ("PyModExport" + suffix).c_str())) {
        SetForScope trusts(ext().trustsDefinitions, false);
        JSString* shown = TRY(repr(name));
        auto* slots = std::bit_cast<CSlot*>(callC(hook));
        JSValue module = TRY(checkOutcome(slots, "module export hook for module", shown) ? moduleFromSlots(slots, spec, nullptr) : JSValue());
        if (NativeModule* native = nativeModuleOf(module))
            native->token = native->token ?: slots;
        return module;
    }
    void* hook = dlsym(library, ("PyInit" + suffix).c_str());
    return hook ? TRY(Extension::of(name, path)).load(hook, spec) : raiseImportError(ty().ImportError, format("dynamic module does not define module export function (PyModExport%s or PyInit%s)", suffix, suffix), name, path);
}
bool isExtensionModule(JSValue module) { return isModule(module) && (as<PyModule>(module)->file || nativeModuleOf(module)); }
bool executeExtensionModule(JSValue module) { return !nativeModuleOf(module) || nativeModuleOf(module)->state || runModule([&] { return PyModule_Exec_(module); }); }

// Threads and the interpreter

API(Py_IsInitialized)() -> int { return mainRuntime && mainRuntime->isInitialized && !mainRuntime->isFinalizing; }
API(Py_IsFinalizing)() -> int { return mainRuntime ? (currentRuntime ?: mainRuntime)->root->isFinalizing : wasFinalized; }
API(Py_FatalError)(const char* message) { fatalError(message); }
API(_Py_FatalErrorFunc)(const char* function, const char* message) { fatalError((function + std::string(": ") + message).c_str()); }
static void (*exitFunctions[32])();
static std::atomic<unsigned> exitFunctionCount;
API(Py_AtExit)(void (*function)()) { return exitFunctionCount < std::size(exitFunctions) && (exitFunctions[exitFunctionCount++] = function); }
bool hasExitFunctions() { return exitFunctionCount; }
void runExitFunctions()
{
    while (exitFunctionCount)
        exitFunctions[--exitFunctionCount]();
    fflush(stdout), fflush(stderr);
}
// With a global lock, these have nothing to do.
#define NOTHING(name) EXPORT(name, +[] { })
NOTHING(PyCriticalSection_Begin) NOTHING(PyCriticalSection_End) NOTHING(PyCriticalSection2_Begin) NOTHING(PyCriticalSection2_End) NOTHING(Py_LeaveRecursiveCall) NOTHING(PyEval_InitThreads)
NOTHING(PyCriticalSection_BeginMutex) NOTHING(PyCriticalSection2_BeginMutex) NOTHING(_Py_NewReference) NOTHING(_Py_NewReferenceNoTotal) NOTHING(_Py_ResurrectReference) NOTHING(_Py_ForgetReference) NOTHING(_Py_BreakPoint)
NOTHING(_Py_Dealloc) NOTHING(_PyTrash_thread_deposit_object) NOTHING(_PyTrash_thread_destroy_chain) NOTHING(_PyEval_StopTheWorld) NOTHING(_PyEval_StartTheWorld) NOTHING(PyThread_init_thread) NOTHING(PyThread_ReInitTLS)
VARIABLE(long long, PY_TIMEOUT_MAX, LLONG_MAX / 1000)

struct CLock {
    Lock lock;
    Condition condition;
    bool isLocked { false };
};
API(PyThread_allocate_lock)() { return new CLock; }
API(PyThread_free_lock)(CLock* lock) { delete lock; }
API(PyThread_acquire_lock_timed)(CLock* lock, int64_t microseconds) -> int
{
    Locker locker { lock->lock };
    lock->condition.waitFor(lock->lock, microseconds < 0 ? Seconds::infinity() : Seconds::fromMicroseconds(microseconds), [&] { return !lock->isLocked; });
    return !std::exchange(lock->isLocked, true);
}
API(PyThread_acquire_lock)(CLock* lock, int waits) { return PyThread_acquire_lock_timed_(lock, -!!waits); }
API(PyThread_release_lock)(CLock* lock)
{
    Locker locker { lock->lock };
    lock->isLocked = false;
    lock->condition.notifyOne();
}
API(PyThread_get_stacksize)() { return rt().stackSizeOfThreads; }
API(PyThread_set_stacksize)(size_t size) { return (!size || size >= 32 * KB) && (rt().stackSizeOfThreads = size, true); }
API(PyThread_start_new_thread)(void* (*function)(void*), void* argument)
{
    pthread_t thread;
    return SYSTEM(pthread_create)(&thread, nullptr, function, argument) || SYSTEM(pthread_detach)(thread) ? -1 : std::bit_cast<uintptr_t>(thread);
}
API(PyThread_exit_thread)() { callPureC(dlsym(RTLD_DEFAULT, "pthread_exit"), nullptr); }
EXPORT(PyThread_get_thread_ident, currentThreadIdent) EXPORT(PyThread_get_thread_native_id, nativeThreadID)
using Key = std::pair<int, pthread_key_t>;
API(PyThread_tss_alloc)() { return new Key; }
API(PyThread_tss_is_created)(Key* key) { return key->first; }
API(PyThread_tss_create)(Key* key) { return key->first || (key->first = !pthread_key_create(&key->second, nullptr)); }
API(PyThread_tss_delete)(Key* key) { return std::exchange(key->first, 0) && pthread_key_delete(key->second); }
API(PyThread_tss_free)(Key* key) { key && PyThread_tss_delete_(key), delete key; }
API(PyThread_tss_get)(Key* key) { return pthread_getspecific(key->second); }
API(PyThread_tss_set)(Key* key, void* value) { return !pthread_setspecific(key->second, value); }
API(PyThread_create_key)(pthread_key_t key) -> int { return pthread_key_create(&key, nullptr) ? -1 : key; }
API(PyThread_delete_key)(int key) { pthread_key_delete(key); }
API(PyThread_delete_key_value)(int key) { pthread_setspecific(key, nullptr); }
API(PyThread_get_key_value)(int key) { return pthread_getspecific(key); }
API(PyThread_set_key_value)(int key, void* value) { return !pthread_setspecific(key, value); }

#include "PyCAPITypes.inc"

} // namespace JSC::Py
