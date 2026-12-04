#include "config.h"
#include "PyInterop.h"

#include "AOTCompiledCallee.h"
#include "ArrayConstructor.h"
#include "ArrayPrototype.h"
#include "ErrorConstructor.h"
#include "ErrorPrototype.h"
#include "FrameTracers.h"
#include "FunctionPrototype.h"
#include "JSArrayBufferViewInlines.h"
#include "JSBoundFunction.h"
#include "JSMapInlines.h"
#include "JSSetInlines.h"
#include "MapPrototype.h"
#include "NativeErrorConstructor.h"
#include "ParserError.h"
#include "ProxyObject.h"
#include "SetPrototype.h"
#include "SymbolObject.h"
#include "UnlinkedFunctionCodeBlock.h"

// How Python sees the objects of JavaScript.

namespace JSC::Py {

// Properties

static PropertyName keyOf(JSValue name) { return atomOf(asStr(name)); }
static bool isPropertyKey(JSValue key) { return key.isString() || key.isNumber() || key.isSymbol() || isStr(key) || (isInt(key) && !key.isBoolean()); }
static std::optional<Identifier> toKey(JSValue key)
{
    if (!isPropertyKey(key))
        return typeError("property keys must be str, int, float or Symbol, not %T", key);
    return (isStr(key) ? JSValue(asStr(key)) : isInt(key) ? exactInt(key) : key).toPropertyKey(global());
}
static JSString* withoutUnderscore(JSString* name) // Null unless that makes a keyword.
{
    JSString* result = view(name).endsWith('_') ? Str(name).substring(0, Str(name).size() - 1) : nullptr;
    return result && as<PySet>(supportAttr(ID(keywords)))->contains(result) == true ? result : nullptr;
}

JSValue peek(JSObject* object, PropertyName name)
{
    PropertySlot slot(object, PropertySlot::InternalMethodType::VMInquiry, &vm());
    TRY(object->methodTable()->getOwnPropertySlot(object, global(), name, slot));
    return slot.isValue() ? slot.getValue(global(), name) : slot.isAccessor() ? slot.getterSetter() : JSValue(object);
}

static Maybe findProperty(JSObject* object, PropertyName name, JSValue receiver = { }, bool mustBeOwn = false)
{
    TRY(willHaveEffects());
    PropertySlot slot(lent(receiver ?: object), mustBeOwn ? PropertySlot::InternalMethodType::GetOwnProperty : PropertySlot::InternalMethodType::Get);
    bool isFound = mustBeOwn ? object->methodTable()->getOwnPropertySlot(object, global(), name, slot) : (SetForScope(rt().objectAskedByPython, slot.thisValue()), object->getPropertySlot(global(), name, slot));
    JSValue result = isFound && !hasError() ? slot.getValue(global(), name) : JSValue();
    if (result.isUndefined() && !mustBeOwn && slot.isTaintedByOpaqueObject() && !hasError() && !object->hasProperty(global(), name))
        result = { };
    return hasError() ? std::nullopt : Maybe(noted(checked(result)));
}
JSValue getProperty(JSValue object, PropertyName name) { return object ? checked(lent(object).get(global(), name)) : JSValue(); }
static Truth hasOwn(JSObject* object, PropertyName name)
{
    bool result = TRY(willHaveEffects()) && object->hasOwnProperty(global(), name);
    return hasError() ? Truth() : result;
}
static bool define(JSObject* object, PropertyName name, JSValue value, unsigned attributes)
{
    PropertyDescriptor descriptor;
    descriptor.setDescriptor(lent(value), attributes | (value.isGetterSetter() ? PropertyAttribute::Accessor : PropertyAttribute::None));
    return object->methodTable()->defineOwnProperty(object, global(), name, descriptor, true), !!checked(None);
}

static bool putProperty(JSObject* object, PropertyName name, JSValue key, JSValue value, JSValue receiver = { })
{
    TRY(willHaveEffects());
    if (PutPropertySlot slot(lent(receiver ?: object), true); value)
        return SetForScope(rt().objectAskedByPython, slot.thisValue()), object->methodTable()->put(object, global(), name, lent(value), slot), !!checked(None);
    if (!TRY(hasOwn(object, name)))
        return keyError(key);
    return JSCell::deleteProperty(object, global(), name) ? !!checked(None) : !hasError() && typeError("property %R cannot be deleted", key);
}

static JSValue ownKeys(JSObject* object, DontEnumPropertiesMode mode = DontEnumPropertiesMode::Exclude) { return willHaveEffects() ? checked(ownPropertyKeys(global(), object, PropertyNameMode::Strings, mode)) : JSValue(); }
static JSValue namesIn(JSObject* object, DontEnumPropertiesMode mode) // Without the elements.
{
    if (!isJSArray(object) && !isTypedArrayType(object->type()) && !object->inherits<StringObject>())
        return ownKeys(object, mode);
    PropertyNameArrayBuilder found(vm(), PropertyNameMode::Strings, PrivateSymbolMode::Exclude);
    object->getOwnNonIndexPropertyNames(global(), found, mode);
    PyList* result = newList();
    for (auto& name : found)
        result->append(strOf(name));
    return checked(result);
}
static JSObject* unproxied(JSObject* object)
{
    while (object->type() == ProxyObjectType || object->type() == GlobalProxyType)
        object = object->type() == ProxyObjectType ? as<ProxyObject>(object)->target() : as<JSGlobalProxy>(object)->target();
    return object;
}
bool standsForPythonObject(JSObject* proxy) { return !isForeign(unproxied(proxy)); }
bool isArrayForJS(JSValue value) { return isForeign(value) && isArray(global(), unproxied(asObject(value))); }

JSValue deferError()
{
    if (hasError() && !hasStickyError())
        rt().asynchronousError = takeError(), rt().requestPendingWork();
    return None;
}

// Calls

static Symbol* keywordsKey() { return HIDDEN_KEY; }
bool hasKeywords(JSValue value) { return hasJSType(value, FinalObjectType) && hidden(asObject(value), keywordsKey()); }
static JSObject* markAsKeywords(JSObject* object, bool lacksUnderscores) { return object->putDirect(vm(), &keywordsKey()->uid(), pyBool(lacksUnderscores), dontEnum), object; }
PyDict* keywordsIn(JSObject* object)
{
    TRY_OR(return asDict(object), hidden(object, keywordsKey()) == True);
    PyDict* result = newDict();
    for (auto [name, value] : *TRY(asDict(object)->copy()))
        TRY(result->set(as<PySet>(supportAttr(ID(keywords)))->contains(name) == true ? format("%U_", name) : name, value));
    return result;
}
static bool derivesFromPython(JSValue object)
{
    while (isForeign(object) && !ownerOfPrototype(asObject(object)))
        object = asObject(object)->getPrototypeDirect();
    return object.isObject();
}

JSValue callJS(JSValue function, JSValue thisValue, const Args& args, JSValue newTarget)
{
    TRY(function && willHaveEffects());
    if (rt().context)
        publishContext();
    lent(function), lent(thisValue), lent(newTarget);
    std::ranges::for_each(args.all(), lent<JSValue>);
    MarkedArgumentBuffer values;
    if (TRY(args.checkKeywords()) && args.keywords) {
        JSObject* options = constructEmptyObject(global());
        for (ssize i = 0; i < args.keywordCount(); ++i)
            options->putDirectMayBeIndex(global(), atomOf(withoutUnderscore(args.keywordName(i)) ?: args.keywordName(i)), args.keywordValue(i));
        for (JSValue value : args.positional())
            values.appendWithCrashOnOverflow(value);
        values.appendWithCrashOnOverflow(newTarget && !derivesFromPython(function) ? options : markAsKeywords(options, std::ranges::any_of(*args.keywords, withoutUnderscore, asStr)));
    }
    auto data = newTarget ? getConstructData(function) : getCallData(function);
    if (data.type == CallData::Type::None)
        return newTarget ? typeError("%R is not a constructor", function) : notCallable(function);
    Values given = args.keywords ? spanOf(values) : args.positional();
    ArgList list { reinterpret_cast<EncodedJSValue*>(const_cast<JSValue*>(given.data())), static_cast<unsigned>(given.size()) };
    JSValue result = (Departure(), newTarget ? construct(global(), function, data, list, newTarget) : JSC::call(global(), function, data, thisValue, list));
    return checked(result);
}
JSValue invokeJS(JSValue object, PropertyName name, const Args& args) { return callJS(orNone(TRY(findProperty(TRY(object.toObject(global())), name, object))), object, args); }

static bool usesThis(UnlinkedFunctionExecutable* executable, const SourceCode& source)
{
    StringView text = source.view();
    TRY(text.contains("this"_s) || text.contains("super"_s) || text.contains("eval"_s));
    ParserError error;
    auto* code = TRY_OR(return true, vm().isSafeToRecurseSoft() ? executable->unlinkedCodeBlockFor(vm(), source, CodeSpecializationKind::CodeForCall, global()->defaultCodeGenerationMode(), error, executable->parseMode()) : nullptr);
    bool result = executable->features() & (ThisFeature | EvalFeature | SuperPropertyFeature);
    for (size_t i = 0; !result && i < code->numberOfFunctionExprs(); ++i) {
        auto* inner = code->functionExpr(i);
        result = (isArrowFunctionParseMode(inner->parseMode()) || isGeneratorOrAsyncFunctionBodyParseMode(inner->parseMode())) && usesThis(inner, inner->linkedSourceCode(source));
    }
    return result;
}
static bool usesThis(JSObject* callee)
{
#if ENABLE(AOT)
    if (isCompiledCalleeType(callee->type()))
        return AOT::hasThis(callee);
#endif
    auto* function = TRY_OR(return true, callee->type() == JSFunctionType ? as<JSFunction>(callee) : nullptr);
    if (function->isHostFunction())
        return !function->inherits<JSBoundFunction>();
    FunctionExecutable* executable = function->jsExecutable();
    auto& known = rt().foreign.usesThis[(std::bit_cast<uintptr_t>(executable) >> 4) % std::size(rt().foreign.usesThis)];
    if (DeferGC deferGC(vm()); known.first != executable)
        known = { executable, !executable->isArrowFunction() && usesThis(executable->unlinkedExecutable(), executable->source()) };
    return known.second;
}

enum class Written { Natively, AsMethod, AsFunction };
static Written styleOf(JSObject* callee)
{
#if ENABLE(AOT)
    if (isCompiledCalleeType(callee->type()))
        return AOT::isWrittenAsMethod(callee) ? Written::AsMethod : Written::AsFunction;
#endif
    auto* executable = TRY(callee->type() == JSFunctionType && !as<JSFunction>(callee)->isHostFunction() ? as<JSFunction>(callee)->jsExecutable() : nullptr);
    return isMethodParseMode(executable->parseMode()) ? Written::AsMethod : executable->parseMode() != SourceParseMode::NormalFunctionMode || callee->isConstructor() ? Written::AsFunction : Written::Natively;
}

static JSObject* prototypeOfClass(JSObject* function)
{
    JSValue result = peek(function, names().prototype);
    return result && result != function ? result.getObject() : nullptr;
}

// Python has no `new`.
static bool isClass(JSObject* function)
{
    if (function->type() == ProxyObjectType || function->inherits<JSBoundFunction>())
        return vm().isSafeToRecurseSoft() && isClass(function->type() == ProxyObjectType ? unproxied(function) : as<JSBoundFunction>(function)->targetFunction());
    auto* plain = function->type() == JSFunctionType && !as<JSFunction>(function)->isHostFunction() ? as<JSFunction>(function) : nullptr;
    String name = plain ? plain->jsExecutable()->ecmaName().string() : String();
#if ENABLE(AOT)
    if (isCompiledCalleeType(function->type()) && AOT::declaredAs(function) == AOT::DeclaredAs::Class)
        return true;
    if (isCompiledCalleeType(function->type()))
        name = AOT::CompiledCallee::name(function);
#endif
    TRY(function->isConstructor());
    if (function->type() == InternalFunctionType || isTypeCell(function) || (plain && plain->isClassConstructorFunction()) || (!name.isEmpty() && isASCIIUpper(name[0]) && usesThis(function)))
        return true;
    JSObject* prototype = TRY(plain && !plain->getDirect(vm(), names().prototype) ? nullptr : prototypeOfClass(function));
    return prototype->type() != FinalObjectType || prototype->getPrototypeDirect() != global()->objectPrototype() || prototype->structure()->maxOffset() > 0 || !prototype->getDirect(vm(), names().constructor);
}
static bool makesPrimitives(JSObject* function)
{
    JSObject* prototype = TRY(function->type() == InternalFunctionType || (function->type() == JSFunctionType && as<JSFunction>(function)->isHostFunction()) ? prototypeOfClass(function) : nullptr);
    JSGlobalObject* realm = function->realm();
    return std::ranges::contains(std::initializer_list<JSObject*> { realm->stringPrototype(), realm->numberPrototype(), realm->booleanPrototype(), realm->symbolPrototype(), realm->bigIntPrototype() }, prototype);
}
static bool initializesNothing(JSObject* constructor)
{
#if ENABLE(AOT)
    if (isCompiledCalleeType(constructor->type()))
        return AOT::declaredAs(constructor) == AOT::DeclaredAs::Class && !AOT::hasThis(constructor);
#endif
    auto* executable = TRY(constructor->type() == JSFunctionType && !as<JSFunction>(constructor)->isHostFunction() ? as<JSFunction>(constructor)->jsExecutable()->unlinkedExecutable() : nullptr);
    return executable->isBuiltinDefaultClassConstructor() && executable->needsClassFieldInitializer() == NeedsClassFieldInitializer::No && executable->privateBrandRequirement() == PrivateBrandRequirement::None;
}
bool isConstructedByPython(PyType* type)
{
    JSValue constructor = type;
    while (isForeign(constructor) && initializesNothing(asObject(constructor)))
        constructor = asObject(constructor)->getPrototypeDirect();
    return isTypeCell(constructor) && type->isSubtypeOf(asType(constructor));
}
JSValue callForeign(JSValue function, JSValue thisValue, const Args& args)
{
    if (isType(function) && isConstructedByPython(asType(function)))
        return checkStack(" while calling a Python object") ? typeOf(function)->tp_call(function, args) : JSValue();
    if (isType(function) || isClass(asObject(function)))
        return callJS(function, None, args, makesPrimitives(asObject(function)) ? JSValue() : function);
    return callJS(function, isCounting(thisValue) && !usesThis(asObject(function)) ? None : thisValue, args);
}

JSFunction* functionOrNull(JSValue value) { return value && hasJSType(value, PyCallableType) ? as<JSFunction>(value) : nullptr; }
bool needsIndirectCall(bool isCalledFromPython, JSValue callee, JSCell*& function)
{
    if (hasJSType(callee, PyCallableType))
        return !isCalledFromPython || !(function = callee.asCell());
    return isCalledFromPython && callee.isObject() && (isForeign(callee) || (prepareToCallInstances(callee), true));
}
static EncodedJSValue forward(CallFrame* callFrame, JSValue callee) { return returnFromNative(callFrame, isForeign(callee) && callee.isCallable() ? callForeign(callee, callFrame->thisValue(), argsOf(callFrame)) : apply(callee, argsOf(callFrame))); }
EncodedJSValue callIndirectly(CallFrame* callFrame) { return forward(callFrame, callFrame->jsCallee()); }
static JSC_DECLARE_HOST_FUNCTION(callWithKeywords);
JSC_DEFINE_HOST_FUNCTION(callWithKeywords, (JSGlobalObject*, CallFrame* callFrame))
{
    return forward(callFrame, static_cast<PyMethod*>(callFrame->jsCallee())->function);
}
JSValue adaptToKeywords(JSObject* function)
{
    auto* adapter = make<PyMethod>(ty().method, vm().getHostFunction(callWithKeywords, ImplementationVisibility::Private, callHostFunctionAsConstructor, 0, String()));
    adapter->function = adapter->self = function;
    return isCounting(function) ? adapter : neverCount(adapter);
}

// What a class has, in the dict of its type

struct PyJSMember : PyObject {
    PY_CELL(PyJSMember, PyObject)
    PY_FIELDS(JSObject*, holder, JSString*, name) // Without a name, it stands for the holder.
    bool isStatic { false };
};
static PyJSMember* newMember(PyType* type, JSObject* holder, JSString* name = nullptr, bool isStatic = false)
{
    auto* member = make<PyJSMember>(type);
    member->holder = holder;
    member->name = name;
    member->isStatic = isStatic;
    return holder && isCounting(holder) ? member : neverCount(member);
}
bool isForeignMember(JSValue value) { return isLaidOutAs<PyJSMember>(value); }

PY_TYPE(js_method, "js.method", PyJSMember, object, MethodDescriptor | ImmutableType | DisallowInstantiation)
SLOT(js_method, tp_call)(PyJSMember* self, const Args& args) { return args.size() ? callJS(self->holder, successorOf(args[0]), args.dropFirst()) : typeError("unbound method needs an argument"); }
SLOT(js_method, tp_descr_get)(JSValue self, JSValue object, JSValue) { return object ? newMethod(self, object) : self; }
SLOT(js_method, tp_getattro)(PyJSMember* self, JSValue name) { return genericGetAttrWithDict(self, name, nullptr, true) ?: hasError() ? JSValue() : rt().askedByJS.first == self && peek(global()->functionPrototype(), keyOf(name)) ? raiseObject(ty().AttributeError, name) : getAttr(self->holder, name); }
SLOT(js_method, tp_repr)(PyJSMember* self) { return reprObject(self->holder); }
GETTER(js_method, __code__)(PyJSMember* self) { return call(supportAttr(ID(code_of)), self->holder, ID(self)); }
static bool isPlainFunction(JSValue value) { return value && isForeign(value) && value.isCallable() && !isType(value) && !isClass(asObject(value)); }
bool takesSelf(JSValue value) { return isPlainFunction(value) && (isFunction(unproxied(asObject(value))) || styleOf(unproxied(asObject(value))) == Written::AsFunction); }
static JSValue methodOf(JSObject* function) // Takes `this` as its first argument.
{
    JSWeakMap* known = WEAK_MAP;
    if (JSValue descriptor = descriptorOfForm(function))
        return descriptor;
    if (!known->has(function))
        known->set(vm(), function, newMember(TYPE(js_method), function));
    return known->get(function);
}

static JSValue bindThis(JSValue value, JSValue object)
{
    if (!isPlainFunction(value) || !usesThis(asObject(value)))
        return value;
    JSObject* holder = isForeign(object) ? unproxied(asObject(object)) : nullptr;
    bool isNoReceiver = holder && (holder->type() == ModuleNamespaceObjectType || holder->isGlobalObject() || (holder->mayBePrototype() && (ownerOfPrototype(holder) || peek(holder, names().constructor))));
    return isNoReceiver ? value : newMethod(methodOf(asObject(value)), object);
}

PY_TYPE(js_property, "js.property", PyJSMember, object, MethodDescriptor | ImmutableType | DisallowInstantiation)
SLOT(js_property, tp_descr_get)(PyJSMember* self, JSValue object, JSValue type)
{
    if (self->isStatic)
        object = type ?: typeOf(object);
    JSValue value = self->name ? orNone(TRY(findProperty(self->holder, keyOf(self->name), object, true))) : self->holder;
    return object ? bindThis(value, object) : isPlainFunction(value) ? methodOf(asObject(value)) : value;
}
SLOT(js_property, tp_call)(PyJSMember* self, const Args& args) { return args.size() ? apply(js_property_tp_descr_get(self, args[0], { }), args.dropFirst()) : typeError("unbound method needs an argument"); }
JSValue memberFor(JSValue value, bool isStatic) { return !isPlainFunction(value) ? value : isStatic ? newMember(TYPE(js_property), asObject(value), nullptr, true) : methodOf(asObject(value)); }
JSValue assignedValueOf(JSValue member, bool isStatic) { return member && isForeignMember(member) && typeOf(member)->spec == (isStatic ? &js_property_spec : &js_method_spec) && !as<PyJSMember>(member)->name ? as<PyJSMember>(member)->holder : member; }
bool isStaticMember(JSValue value) { return isForeignMember(value) && as<PyJSMember>(value)->isStatic; }
JSObject* functionOfForeignMethod(JSValue method)
{
    auto* member = as<PyJSMember>(method);
    if (typeOf(method)->spec == &js_method_spec)
        return member->holder;
    JSValue value = typeOf(method)->spec == &js_property_spec && !member->isStatic ? peek(member->holder, keyOf(member->name)) : JSValue();
    return value && isForeign(value) && value.isCallable() ? asObject(value) : nullptr;
}

PY_TYPE(js_accessor, "js.accessor", PyJSMember, object, ImmutableType | DisallowInstantiation)
static bool answersItself(JSValue object, JSString* name) { return isForeign(object) && (hasJSType(object, ProxyObjectType) || peek(asObject(object), keyOf(name))); }
static bool shadows(JSValue object, JSString* name) { return object.isObject() && !isForeign(object) && hasInstanceAttr(asObject(object), name); }
SLOT(js_accessor, tp_descr_get)(PyJSMember* self, JSValue object, JSValue)
{
    if (object && shadows(object, self->name))
        return orNone(TRY(instanceAttr(asObject(object), self->name)));
    return object ? bindThis(orNone(TRY(findProperty(answersItself(object, self->name) ? asObject(object) : self->holder.get(), keyOf(self->name), successorOf(object)))), object) : self;
}
SLOT(js_accessor, tp_descr_set)(PyJSMember* self, JSValue object, JSValue value)
{
    if (answersItself(object, self->name) || shadows(object, self->name))
        return setInstanceAttr(asObject(object), self->name, value);
    PropertyDescriptor descriptor;
    if (self->holder->getOwnPropertyDescriptor(global(), keyOf(self->name), descriptor); !value || (descriptor.isAccessorDescriptor() && !descriptor.setter().isObject()))
        return attributeError("property '%U' of '%T' object has no %s", self->name, object, value ? "setter" : "deleter");
    return putProperty(self->holder, keyOf(self->name), self->name, value, successorOf(object));
}

PY_TYPE(js_forwarder, "js.forwarder", PyJSMember, object, ImmutableType | DisallowInstantiation)
SLOT(js_forwarder, tp_descr_get)(PyJSMember* self, JSValue object, JSValue)
{
    JSValue found = object && object.isObject() ? TRY(findProperty(asObject(object), keyOf(self->name))) : JSValue();
    return !object ? self : self->name == ID(__call__) && object.isCallable() ? object : found ? bindThis(found, object) : attributeError("'%T' object has no attribute '%U'", object, self->name);
}
SLOT(js_forwarder, tp_call)(PyJSMember* self, const Args& args)
{
    if (self->name == ID(__get__) && args.size() > 1 && takesSelf(args[0]))
        return ty().function->tp_descr_get(args[0], args[1], { });
    return args.size() ? apply(js_forwarder_tp_descr_get(self, args[0], { }), args.dropFirst()) : typeError("unbound method needs an argument");
}

// __init__

static Symbol* successorKey() { return HIDDEN_KEY; }
JSValue successorOf(JSValue object) { return (object.isObject() ? hidden(asObject(object), successorKey()) : JSValue()) ?: object; }
JSObject* takeObjectToConstruct(VM& vm, JSObject* newTarget)
{
    auto& [object, target] = vm.pythonRuntime->objectToConstruct;
    return object && target == newTarget ? lent(std::exchange(object, nullptr)) : nullptr;
}

PY_TYPE(js_constructor, "js.constructor", PyJSMember, js_method, MethodDescriptor | ImmutableType | DisallowInstantiation)
GETTER(js_constructor, __name__)(JSValue) { return ID(__init__); }
GETTER(js_constructor, __qualname__)(PyJSMember* self) { return format("%U.__init__", asType(self->holder)->qualnameObject()); }
GETTER(js_constructor, __defaults__)(PyJSMember* self) { return call(supportAttr(ID(defaults_of)), self->holder); }
GETTER(js_constructor, __kwdefaults__)(JSValue) { return None; }
GETTER(js_constructor, __annotations__)(JSValue) { return newDict(); }
SLOT(js_constructor, tp_repr)(PyJSMember* self) { return format("<constructor of %R>", self->holder); }
SLOT(js_constructor, tp_call)(PyJSMember* self, const Args& args)
{
    if (!args.size() || !args[0].isObject() || !isInstanceOf(args[0], asType(self->holder)))
        return typeError("descriptor '__init__' requires a '%N' object", asType(self->holder));
    JSObject* object = asObject(successorOf(args[0]));
    PyType* type = typeOf(object);
    if (auto& [instantiated, called] = rt().superCall; instantiated == type && called && asType(self->holder)->isSubtypeOf(called))
        return noneIf(initializeAs(std::exchange(called, nullptr), object, args.dropFirst()));
    if (auto* function = dynamicDowncast<JSFunction>(type->face); function && function->rareData())
        function->rareData()->clear("Python has made the object");
    SetForScope pending(rt().objectToConstruct, std::pair { object, asObject(type->face) });
    ssize attributeCount = sizeOfInstanceDict(object);
    JSObject* result = asObject(TRY(callJS(self->holder, None, args.dropFirst(), type)));
    if (result == object)
        return None;
    if (isForeign(result) && result->getPrototypeDirect() == prototypeFor(type) && (!isInstanceOf(result, type) || (isForeign(object) && object->type() != FinalObjectType)))
        return typeError("%N cannot initialize a '%T' object that exists", asType(self->holder), object);
    object->putDirect(vm(), &successorKey()->uid(), result, dontEnum);
    TRY_OR(return call(supportAttr(ID(replace_in_frames)), object, result), rt().objectToConstruct.first);
    markAsFinalized(object), didAllocate(typeOf(result), result);
    for (JSCell* method : rt().owners.lentMethods.values())
        isMethod(method) && as<PyMethod>(method)->self == object ? void(as<PyMethod>(method)->self = result) : void();
    JSValue forwarder = TRY(call(supportAttr(ID(succeed)), object, result, pyInt(attributeCount)));
    return noneIf(object->type() != PyInstanceType || !isTypeCell(forwarder) || !worksOnAnyObject(asType(forwarder)) || setClass(object, asType(forwarder)));
}

static PyType* foreignBaseOf(PyType* type)
{
    auto* found = std::ranges::find_if(*type->mro, isForeign);
    return found == type->mro->end() ? nullptr : asType(*found);
}
Maybe constructWithJS(PyType* type, const Args& args)
{
    PyType* base = foreignBaseOf(type);
    if (!base || base->jsPrototype != type->jsPrototype || (rt().superCall.first == type && rt().superCall.second) || isConstructedByPython(base))
        return JSValue();
    SetForScope hasAskedMetatype(rt().superCall, std::pair<PyType*, PyType*> { type, nullptr });
    return TRY(callForeign(base, None, args));
}

// Types

PY_TYPE(js_object, "js.Object", PyInstance, object, BaseType | HaveGC | ImmutableType)
PY_TYPE(js_Callable, "js.Callable", PyInstance, object, BaseType)
PY_TYPE(js_Symbol, "js.Symbol", PyInstance, object, BaseType | ImmutableType)
static JSWeakMap* typesByPrototype() { return WEAK_MAP; }
static JSWeakMap* typesByClass() { return WEAK_MAP; }
static PyType* knownType(JSWeakMap* map, JSCell* key) { return asOrNull<PyType>(map->get(key)); }
static PyDict* mixins() { return asDict(supportAttr(ID(mixins))); }
bool isMixin(PyType* type) { return type->has(HeapType) ? type->dict()->get(ID(__module__)) == ID(js) : !strncmp(type->name(), "js.", 3); }
static bool hasLayoutOfContainer(JSObject* prototype) { return std::ranges::contains(std::array { ArrayPrototype::info(), MapPrototype::info(), SetPrototype::info() }, prototype->classInfo()); }
bool isErrorPrototype(JSObject* object) { return object->classInfo() == ErrorPrototype::info() || (object->type() == ObjectType && object->getPrototypeDirect().inherits<ErrorPrototype>()); }

static bool canBeFound(JSObject* object, PropertyName name)
{
    PropertySlot slot(object, PropertySlot::InternalMethodType::VMInquiry, &vm());
    return object->getPropertySlot(global(), name, slot);
}

// For an object with all the keys, of which it has to own one unless the parent says nothing of its prototypes.
static PyList* mixinsFor(JSObject* object, PyType* parent, bool mustOwn, bool needsSymbol = false)
{
    PyList* result = newList();
    auto owns = [&](JSValue key) { return !hasLayoutOfContainer(object) && (!needsSymbol || key.isSymbol()) && peek(object, key.toPropertyKey(global())); };
    auto has = [&](JSValue key) { return canBeFound(object, key.toPropertyKey(global())); };
    for (auto [mixin, keys] : *mixins()) {
        if ((!mustOwn || std::ranges::any_of(*asTuple(keys), owns)) && std::ranges::all_of(*asTuple(keys), has) && (!needsSymbol || std::ranges::any_of(*asTuple(keys), &JSValue::isSymbol)) && !parent->isSubtypeOf(asType(mixin)))
            result->append(mixin);
    }
    return result;
}

static PyTuple* basesFor(JSObject* prototype)
{
    PyType* parent = TRY(typeForPrototype(prototype->getPrototypeDirect()));
    PyList* bases = mixinsFor(prototype, parent, true);
    JSValue constructor = peek(prototype, names().constructor);
    PyDict* builtins = asDict(supportAttr(ID(builtins)));
    JSValue first = builtins->get(newStr(prototype->classInfo()->className.characters()));
    if ((!first || parent->isSubtypeOf(asType(first))) && constructor && hasJSType(constructor, InternalFunctionType) && prototypeOfClass(asObject(constructor)) == prototype)
        first = builtins->get(newStr(as<InternalFunction>(constructor)->name()));
    if (first && !parent->isSubtypeOf(asType(first)))
        bases->insert(0, first);
    return bases->append(parent), bases->toTuple();
}

static bool hidesKeys(PyType* type) { return type->has(Sequence) || type->isSubtypeOf(ty().set) || type->isSubtypeOf(ty().bytearray); } // They would make it a mapping.
static bool isRestricted(JSObject* holder, JSString* name) { return (equalStrings(name, "arguments") || equalStrings(name, "caller")) && holder->isCallable(); }
static bool isAutomatic(JSObject* constructor, PropertyName name)
{
    TRY_OR(return name == names().prototype, name == names().name || name == names().length);
    PropertySlot slot(constructor, PropertySlot::InternalMethodType::VMInquiry, &vm());
    return constructor->methodTable()->getOwnPropertySlot(constructor, global(), name, slot) && (slot.attributes() & PropertyAttribute::ReadOnly);
}
static PyDict* membersOf(JSObject* prototype, JSObject* face, PyTuple* bases)
{
    PyDict* result = newDict();
    auto isTaken = [&](JSString* name) {
        return std::ranges::any_of(bases->span().first(bases->size() - 1), [&](JSValue base) { return hasLayoutOfContainer(prototype) ? !!asType(base)->lookup(name) : isDataDescriptor(orNone(asType(base)->lookup(name))); })
            || (name == ID(keys) && std::ranges::any_of(*bases, hidesKeys, asType));
    };
    for (JSObject* holder : { prototype, face }) {
        for (JSValue key : tidily(holder ? TRY(toTuple(ownKeys(holder, DontEnumPropertiesMode::Include)))->span() : Values { })) {
            JSString* name = intern(asStr(key));
            JSValue value = peek(holder, keyOf(name));
            bool isStatic = holder == face, isAccessor = !value || value.isGetterSetter() || value == holder;
            if (isTaken(name) || isRestricted(holder, name) || (isStatic ? isAutomatic(face, keyOf(name)) || canBeFound(prototype, keyOf(name)) : name == ID(constructor) || isErrorPrototype(holder)))
                continue;
            bool isForPython = !isAccessor && (isForeign(value) ? isDunder(view(name)) && !value.isCallable() : isDunder(view(name)) || (isStatic && typeOf(value)->tp_descr_get));
            TRY(!!result->setDefault(name, descriptorOfForm(value) ?: isForPython ? value : newMember(isAccessor && !isStatic ? TYPE(js_accessor) : TYPE(js_property), holder, name, isStatic)));
        }
    }
    return result;
}

static bool refresh(PyType* type)
{
    PoolScope scope;
    type->isStale = false;
    JSObject* face = type->face == type ? nullptr : asObject(type->face);
    if (JSObject* prototype = face ? prototypeOfClass(face) : nullptr; prototype && prototype != type->jsPrototype) {
        typesByPrototype()->remove(type->jsPrototype), typesByPrototype()->set(vm(), type->jsPrototype = prototype, type->cell());
        prototype->didBecomePrototype(vm());
        type->modified(), type->structureIfMade = type->structureWithDict = type->structureOfStandIns = nullptr;
    }
    PyTuple* bases = TRY(basesFor(type->jsPrototype));
    if (!std::ranges::equal(*bases, *type->bases))
        TRY(ty().type->tp_setattro(type, ID(__bases__), bases) || swallow(ty().TypeError));
    PyDict* members = TRY(membersOf(type->jsPrototype, face, type->bases));
    for (JSValue name : type->mirroredNames.exchange(members->keys())->span())
        TRY(members->get(asStr(name)) || (type->dict()->pop(name) && (updateSlot(type, name), true)));
    for (auto [name, member] : *members) {
        JSValue old = type->dict()->get(asStr(name));
        bool isSame = old == member || (old && isForeignMember(old) && typeOf(old) == typeOf(member) && as<PyJSMember>(old)->holder == as<PyJSMember>(member)->holder);
        TRY(isSame || (type->dict()->set(name, member) && (updateSlot(type, name), true)));
    }
    ++rt().abcInvalidationCount;
    if (type->has(IsAbstract) && !rt().isOnlyLooking)
        TRY(!!call(importAttr(ID(abc), ID(update_abstractmethods)), type));
    for (PyType* subclass : type->liveSubclasses())
        TRY(!subclass->isDefinedInJS || (checkStack("") && refresh(subclass)));
    return true;
}

struct Adoption {
    JSObject* prototype;
    JSObject* face;
    PyTuple* bases;
    PyDict* members;
    PyType* type { nullptr };
};
template<typename T> static JSObject* allocateTable(PyType* type) { return didAllocate<JSObject>(type, T::create(vm(), InternalFunction::createSubclassStructure(global(), asObject(lent(JSValue(type))), std::same_as<T, JSMap> ? global()->mapStructure() : global()->setStructure()))); }
static JSObject* allocateObject(PyType* type) { return didAllocate<JSObject>(type, constructEmptyObject(global(), prototypeFor(type))); }
static void adopt(PyType* type, JSObject* prototype, JSObject* face)
{
    type->isDefinedInJS = type->involvesJS = true;
    prototype->didBecomePrototype(vm());
    typesByPrototype()->set(vm(), type->jsPrototype = prototype, type->cell());
    TRY_VOID(face);
    face->didBecomePrototype(vm());
    typesByClass()->set(vm(), type->face = face, type->cell());
    vm().writeBarrier(type);
}
bool adoptClass(PyType* type)
{
    if (Adoption* adoption = rt().adoption; adoption && !adoption->type && std::ranges::equal(*adoption->bases, *type->bases)) {
        stopCounting(adoption->type = type), adopt(type, adoption->prototype, adoption->face);
        type->mirroredNames = adoption->members->keys();
        if (const ClassInfo* info = adoption->prototype->classInfo(); info == MapPrototype::info() || info == SetPrototype::info())
            type->layout.allocate = info == MapPrototype::info() ? allocateTable<JSMap> : allocateTable<JSSet>;
    } else if (type->layout.allocate == allocateObject && !isMixin(type))
        type->layout.allocate = PyInstance::allocateDefault;
    return true;
}

static PyType* makeType(JSObject* prototype, JSObject* face)
{
    TRY(checkStack(""));
    PyTuple* bases = TRY(basesFor(prototype));
    PyType* parent = asType(bases->span().back());
    if (rt().adoption && rt().adoption->prototype == prototype)
        return parent;
    PyDict* members = TRY(membersOf(prototype, face, bases));
    JSValue constructor = face ?: peek(prototype, names().constructor), tag = peek(prototype, names().toStringTagSymbol);
    JSValue name = constructor && isForeign(constructor) && constructor.isCallable() ? newStr(getCalculatedDisplayName(vm(), asObject(constructor))) : tag && tag.isString() ? tag : parent->nameObject();
    if (JSValue given = face ? peek(face, names().name) : JSValue(); given && given.isString() && (!asStr(name)->length() || isAutomatic(face, names().name)))
        name = given;
    Adoption adoption { prototype, face, bases, members };
    SetForScope current(rt().adoption, &adoption);
    if (!face)
        return newHiddenType(name, bases, members->copy());
    SetForScope hasNoHooks(rt().isOnlyLooking, rt().isOnlyLooking && !derivesFromPython(prototype));
    PyType* metatype = TRY(calculateMetaclass(ty().type, bases));
    JSValue dict = TRY(callMethod(metatype, ID(__prepare__), name, bases));
    // A metaclass expects what a class statement assigns.
    for (auto [key, member] : *members)
        TRY(setItem(dict, key, metatype != ty().type && isStaticMember(member) && !isPlainFunction(peek(face, keyOf(key))) ? TRY(getProperty(face, keyOf(key))) : member));
    TRY(members->get(ID(__module__)) || setItem(dict, ID(__module__), ID(js)));
    bool isInitializedByBase = initializesNothing(face) || hasLayoutOfContainer(prototype) || face->inherits<ErrorConstructor>() || face->inherits<NativeErrorConstructorBase>();
    TRY(isInitializedByBase || setItem(dict, ID(__init__), newMember(TYPE(js_constructor), face)));
    if (call(metatype, name, bases, dict) && adoption.type)
        return metatype == ty().type || refresh(adoption.type) ? adoption.type : nullptr;
    typesByPrototype()->remove(prototype), typesByClass()->remove(face), std::ranges::fill(rt().foreign.classes, std::pair<JSCell*, PyType*> { });
    return hasError() ? nullptr : typeError("%N did not create a class", metatype);
}

static PyType* typeForPrototype(JSObject* prototype, JSObject* candidate)
{
    PyType* known = knownType(typesByPrototype(), prototype);
    if (known && known->face != known)
        return known;
    JSValue constructor = peek(prototype, names().constructor);
    if (constructor == prototype)
        constructor = TRY(getProperty(prototype, names().constructor));
    JSObject* face = constructor && mayBeForeignClass(constructor) && isClass(asObject(constructor)) && prototypeOfClass(asObject(constructor)) == prototype ? asObject(constructor) : candidate;
    return known && !face ? known : makeType(prototype, face);
}
static bool canBeMirrored(JSValue prototype) { return isForeign(prototype) && !hasJSType(prototype, ProxyObjectType) && (!prototype.isCallable() || prototype.inherits<FunctionPrototype>()); }
static PyType* remembered(PyType* type, JSValue key, const auto& create)
{
    JSValue known = TRY((type->variants = type->variants ?: newDict())->find(key));
    return asType(known ?: TRY(type->variants->setDefault(key, TRY(create()))));
}
static PyType* typeOfProxies(PyType* type)
{
    PyDict* dict = newDict();
    for (JSValue base : *type->mro) {
        for (auto [name, value] : *asType(base)->dict()) {
            bool isSpecial = base == ty().object ? name == ID(__class__) : name.isString() && isDunder(view(asStr(name))) && (isNone(value) || (isForeign(value) ? value.isCallable() : typeOf(value)->tp_descr_get && isCallable(value)));
            if (isSpecial && !std::ranges::contains(std::array { ID(__new__), ID(__init__), ID(__del__), ID(__getattribute__), ID(__getattr__), ID(__setattr__), ID(__delattr__) }, asStr(name)))
                dict->setDefault(name, isNone(value) ? None : newMember(TYPE(js_forwarder), nullptr, asStr(name)));
        }
    }
    return remembered(type, dict->keys()->toTuple(), [&] { return newHiddenType(type->nameObject(), tupleOf(TYPE(js_object)), dict); });
}
PyType* typeForPrototype(JSValue value)
{
    if (!canBeMirrored(value) || value.inherits<ObjectPrototype>())
        return value.isObject() && !isForeign(value) && !isExactAnyDict(value) ? typeOfProxies(typeOf(value)) : TYPE(js_object);
    return ownerOfPrototype(asObject(value)) ?: typeForPrototype(asObject(value), nullptr);
}

// In the middle of something.
struct Inquiry {
    ~Inquiry() { deferError(); }
    DeferGC deferGC { vm() };
    SuspendExceptionScope suspendException { vm() };
    SetForScope<Runtime::Attempt> noAttempt { rt().attempt, Runtime::Attempt::None, rt().attempt == Runtime::Attempt::Running ? Runtime::Attempt::ChangedStructure : rt().attempt };
    SetForScope<bool> runsNoCode { rt().isOnlyLooking, true }, isBusy { rt().isFindingType, true };
    PoolScope poolScope;
};

static JSObject* prototypeToMirror(JSObject* function)
{
    JSObject* prototype = TRY(isClass(function) ? prototypeOfClass(function) : nullptr);
    return canBeMirrored(prototype) && !ownerOfPrototype(prototype) ? prototype : nullptr;
}
PyType* typeBehind(JSCell* cell)
{
    TRY(rt().seesJavaScript && !isCompilationThread());
    auto& entry = rt().foreign.classes[(std::bit_cast<uintptr_t>(cell) >> 4) % std::size(rt().foreign.classes)];
    if (entry.first == cell)
        return entry.second;
    PyType* type = knownType(typesByClass(), cell);
    if (JSObject* prototype = type ? nullptr : prototypeToMirror(asObject(cell)))
        type = (Inquiry(), typeForPrototype(prototype, asObject(cell)));
    return type && type->face == cell ? (entry = { cell, type }).second : nullptr;
}

void didChangeClass(VM& vm, JSObject* object)
{
    TRY_VOID(vm.pythonRuntime->seesJavaScript && ++rt().epochOfPrototypes && isForeign(object));
    for (PyType* type : { knownType(typesByPrototype(), object), knownType(typesByClass(), object) }) {
        if (type && type->mirroredNames && !std::exchange(type->isStale, true))
            rt().changedClasses.constructAndAppend(vm, type), rt().requestPendingWork();
    }
}
void didDerive(VM& vm, JSObject* object)
{
    JSValue constructor = object->type() == FinalObjectType ? object->getDirect(vm, vm.propertyNames->constructor) : object;
    if (constructor && mayBeForeignClass(constructor) && derivesFromPython(object))
        rt().changedClasses.constructAndAppend(vm, asObject(constructor)), rt().requestPendingWork();
}
static bool isBeingDefined(JSObject* constructor)
{
    bool result = !constructor->getDirect(vm(), names().prototype);
    JSC::StackVisitor::visit(vm().topCallFrame, vm(), [&](auto& visitor) {
        result |= visitor->codeBlock() && !visitor->isInlinedDFGFrame() && visitor->codeBlock()->unlinkedCodeBlock()->parseMode() == SourceParseMode::ClassFieldInitializerMode && visitor->callFrame()->thisValue() == constructor;
        return IterationStatus::Continue;
    });
    return result;
}
void noticeChangesOfClassesSlow(bool adopts)
{
    SuspendExceptionScope suspendException(vm());
    PoolScope poolScope;
    for (auto& changed : std::exchange(rt().changedClasses, { })) {
        if (JSObject* object = changed.get(); isTypeCell(object))
            !as<PyType>(object)->isStale || refresh(as<PyType>(object)) || deferError();
        else if (!adopts || rt().isFindingType || (rt().depthBelowJS && isBeingDefined(object)))
            rt().changedClasses.append(changed);
        else if (JSObject* prototype = knownType(typesByClass(), object) ? nullptr : prototypeToMirror(object))
            typeForPrototype(prototype, object) || deferError();
    }
}

struct PyPropertyView : JSNonFinalObject {
    PY_CELL(PyPropertyView, JSNonFinalObject)
    PY_FIELDS(JSObject*, target)
    PyPropertyView(VM& vm, Structure* structure) : Base(vm, structure) { }
#define FORWARD(method) template<typename... Arguments> static auto method(auto* self, Arguments... arguments) { return as<Self>(self)->target->methodTable()->method(as<Self>(self)->target, arguments...); }
    FORWARD(getOwnPropertySlotByIndex) FORWARD(putByIndex) FORWARD(deleteProperty) FORWARD(deletePropertyByIndex) FORWARD(defineOwnProperty) FORWARD(getOwnPropertyNames) FORWARD(preventExtensions) FORWARD(isExtensible)
#undef FORWARD
    static bool getOwnPropertySlot(JSObject* self, JSGlobalObject* global, PropertyName name, PropertySlot& slot)
    {
        bool result = as<Self>(self)->target->methodTable()->getOwnPropertySlot(as<Self>(self)->target, global, name, slot);
        return slot.disableCaching(), result;
    }
    static bool put(JSCell* self, JSGlobalObject* global, PropertyName name, JSValue value, PutPropertySlot& slot) { return slot.disableCaching(), ordinarySetSlow(global, asObject(self), name, value, slot.thisValue(), slot.isStrictMode()); }
};
static bool isView(const JSCell* cell) { return cell->type() == ObjectType && cell->classInfo() == PyPropertyView::info(); }
PyDict* viewOfProperties(JSObject* object)
{
    JSWeakMap* known = WEAK_MAP;
    constexpr unsigned flags = (JSView::structureFlags & ~(IsPythonObject | OverridesGetCallData | OverridesGetPrototype | OverridesGetOwnSpecialPropertyNames | ImplementsHasInstance)) | OverridesIsExtensible;
    if (!known->has(object)) {
        auto* view = makeCell<PyPropertyView>(as<Structure>(LAZY(Structure::create(vm(), global(), global()->objectPrototype(), TypeInfo(ObjectType, flags), PyPropertyView::info()))), sizeof(PyPropertyView));
        known->set(vm(), view->target = object, view);
    }
    return asDict(known->get(object));
}

static bool isPlain(JSObject* object)
{
    if (object->type() == ModuleNamespaceObjectType || isView(object))
        return true;
    TRY(mayBeForeignDict(object) && object->type() != JSMapType && !object->isCallable() && !ownerOfPrototype(object) && !peek(object, names().toStringTagSymbol));
    JSValue prototype = object->getPrototypeDirect();
    while (hasJSType(prototype, FinalObjectType) && prototype.asCell()->structure()->maxOffset() == invalidOffset)
        prototype = asObject(prototype)->getPrototypeDirect();
    return prototype.isNull() || prototype == object->realm()->objectPrototype();
}

static bool fits(JSObject* object, PyType* type)
{
    const ClassInfo* layout = type->layout.classInfo;
    switch (type->native ? CellType : object->type()) {
    case ErrorInstanceType: return layout == PyException::info();
    case ArrayType: case DerivedArrayType: return layout == PyList::info();
    case Uint8ArrayType: return layout == PyByteArray::info();
    case JSMapType: return layout == PyDict::info();
    case JSSetType: return type->layout.allocate == allocateTable<JSSet>;
    case CellType: return false;
    default: return (layout == PyInstance::info() || (layout == PyDict::info() && object->type() == FinalObjectType)) && object->isCallable() == type->isSubtypeOf(TYPE(js_Callable));
    }
}

PyType* variantOf(PyType* type, Values moreBases)
{
    TRY_OR(return type, !moreBases.empty());
    PyList* list = newList(moreBases);
    PyTuple* bases = (list->append(type), list->toTuple());
    PyType* variant = TRY(remembered(type, bases, [&] { return newHiddenType(type->nameObject(), bases, newDict()); }));
    return variant->jsPrototype = prototypeFor(type), variant;
}
static PyType* variantOf(PyType* type, PyList* moreBases) { return variantOf(type, moreBases->span()); }

static PyType* computeType(JSObject* object)
{
    noticeChangesOfClasses();
    JSObject* target = unproxied(object);
    if (target != object && isArray(global(), target))
        return asType(supportAttr(ID(ArrayLike)));
    if (PyType* type = isForeign(target) ? nullptr : typeOf(target))
        return isExactAnyDict(target) ? ty().dict : worksOnAnyObject(type) && type->tp_getattro == genericGetAttr && type->tp_setattro == genericSetAttr && !type->tp_call ? type : typeOfProxies(type);
    if (PyList* bases = isPlain(target) ? mixinsFor(target, ty().dict, true, true) : nullptr)
        return bases->size() ? variantOf(TYPE(js_object), bases) : ty().dict;
    PyType* type = TRY(typeForPrototype(target->getPrototypeDirect()));
    if (fits(object, type) && (type != TYPE(js_object) || !hasJSType(target->getPrototypeDirect(), ProxyObjectType)))
        return variantOf(isJSArray(object) && type->jsPrototype->inherits<ArrayPrototype>() ? ty().list : type, mixinsFor(target, type, true, object->isCallable() || isJSArray(object) || type == TYPE(js_object)));
    for (JSObject* prototype : std::initializer_list<JSObject*> { global()->objectPrototype(), global()->functionPrototype(), global()->errorPrototype(), global()->arrayPrototype(), global()->mapPrototype(), global()->jsSetPrototype(), global()->typedArrayPrototype(TypeUint8) }) {
        if (fits(object, type = TRY(typeForPrototype(prototype))))
            break;
    }
    return variantOf(type, mixinsFor(target, type, type != TYPE(js_object), object->isCallable()));
}

static NEVER_INLINE __attribute__((preserve_all)) PyType* typeOfForeign(JSCell* cell) { return typeOfSlow(cell); }
__attribute__((preserve_all)) PyType* typeOfOther(JSCell* cell)
{
    Structure* structure = cell->structure();
    if (!structure->typeInfo().isPythonObject())
        return structure == rt().listStructure ? ty().list : typeOfForeign(cell);
    return PyType::of(structure) ?: static_cast<PyType*>(cell)->metatype.get();
}
__attribute__((preserve_all)) PyType* typeOfOther(EncodedJSValue bits)
{
    JSValue value = JSValue::decode(bits);
    return value.isNumber() ? isSmallInt(value) ? ty().int_ : ty().float_ : value.isBoolean() ? ty().bool_ : ty().NoneType;
}
static JSWeakMap* twins() { return WEAK_MAP; }
PyException* PyException::twin() { return as<PyException>(twins()->get(this)); }
void PyException::updateProperties()
{
    TRY_VOID(isStructureExtensible());
    if (args && args->size() == 1 && args->at(0).isString())
        putDirect(Py::vm(), names().message, args->at(0), dontEnum);
    if (cause || getDirect(Py::vm(), names().cause))
        putDirect(Py::vm(), names().cause, cause ? lent(thrownValueFromException(cause)) : None, dontEnum);
}
static JSValue newTwin(PyException* error, const auto& stored) // It has the fields for an error that is also an OSError or an ExceptionGroup.
{
    JSValue message = error->args->size() == 1 && error->args->at(0).isString() ? error->args->at(0) : emptyStr(), code = stored(atomOf(ID(code)));
    if (JSValue errors = error->errorType() == ErrorType::AggregateError ? stored(names().errors) : JSValue(); errors && isExactList(errors) && asList(errors)->size() && TRY(checkStack(""))) {
        PyList* exceptions = newList();
        for (JSValue item : asList(errors)->span())
            exceptions->append(exceptionFromThrownValue(item));
        JSValue group = TRY(call(ty().BaseExceptionGroup, message, exceptions));
        return isInstanceOf(group, ty().Exception) ? group : JSValue();
    }
    JSString* name = TRY(code && code.isString() ? asStr(code) : nullptr);
    if (equalStrings(name, "ENOTFOUND") || view(name).startsWith("EAI_"_s))
        return newResolverError(name, message);
    JSValue number = equalStrings(name, "ConnectionRefused") ? pyInt(ECONNREFUSED) : equalStrings(name, "ConnectionClosed") ? pyInt(ECONNRESET) : TRY(errorNumberNamed(name));
    auto path = [&](JSString* key) { return orNone(stored(atomOf(key))).isString() ? stored(atomOf(key)) : None; };
    return call(ty().OSError, number, message, path(ID(path)), None, path(ID(dest)));
}
static PyType* typeOfError(PyException* error, PyType* type)
{
    auto stored = [&](PropertyName name) {
        JSValue value = error->getDirect(vm(), name);
        return value && !value.isGetterSetter() && !value.isCustomGetterSetter() ? unlessNone(value) : JSValue();
    };
    if (JSValue message = stored(names().message); message && message.isString() && error->args->size() == 1 && error->args->at(0) != message && error->args->at(0).isString())
        error->args = tupleOf(message);
    if (JSValue cause = stored(names().cause); cause != error->cause && (!cause || !error->cause || isForeign(error->cause) || cause != thrownValueFromException(error->cause)))
        Inquiry(), error->cause = !cause || hasJSType(cause, ErrorInstanceType) ? asOrNull<PyException>(cause) : exceptionFromThrownValue(cause), error->suppressContext = true;
    TRY_OR(return type, stored(atomOf(ID(code))) || error->errorType() == ErrorType::AggregateError);
    JSValue twin = twins()->get(error), tried = pyInt(error->structureID().bits());
    if (twin.isObject() ? typeOf(twin)->bases->span().back() == type : twin == tried)
        return twin.isObject() ? typeOf(twin) : type;
    Inquiry inquiry;
    if (!twin.isObject()) {
        twins()->set(vm(), error, tried);
        twins()->set(vm(), error, twin = lent(TRY_OR(return type, newTwin(error, stored))));
        error->args = as<PyException>(twin)->args;
    }
    PyType* variant = TRY_OR(return (clearError(), type), variantOf(type, Values { { supportAttr(ID(_Twinned)), typeOf(twin)->involvesJS ? typeOf(twin)->bases->at(1) : typeOf(twin) } }));
    return setClass(asObject(twin), variant), variant;
}

static PyType* typeByStructure(JSObject* object, bool mayCompute = true)
{
    Structure* structure = unproxied(object)->structure();
    uintptr_t prototype = structure->hasMonoProto() ? 0 : JSValue::encode(unproxied(object)->getPrototypeDirect());
    uint64_t key = (static_cast<uint64_t>(structure->id().bits()) << 32 | structure->propertyHash()) ^ (object->type() == ProxyObjectType) * (1ULL << 32);
    auto& entry = rt().foreign.types[((key >> 36) ^ (prototype >> 4)) % std::size(rt().foreign.types)];
    if (entry.key == key && entry.prototype == prototype && entry.epoch == rt().epochOfPrototypes)
        return entry.type;
    TRY(mayCompute);
    Inquiry inquiry;
    PyType* type = TRY_OR(return object->type() == ErrorInstanceType ? ty().Exception : isJSArray(object) ? ty().list : TYPE(js_object), computeType(object));
    return (entry = { key, prototype, rt().epochOfPrototypes, type }).type;
}

PyType* typeOfSlow(JSCell* cell)
{
    if (!cell->isObject())
        return cell->isHeapBigInt() ? ty().int_ : cell->isSymbol() && !isCompilationThread() ? TYPE(js_Symbol) : ty().object;
    auto isUnusual = [](ArrayStorage* storage) { return storage->length() > MAX_STORAGE_VECTOR_LENGTH || (storage->m_sparseMap && storage->m_sparseMap->hasAnyKindOfGetterSetterProperties()); };
    bool isUnusualArray = isJSArray(cell) && hasAnyArrayStorage(cell->indexingType()) && (isCompilationThread() || isUnusual(asArray(cell)->butterfly()->arrayStorage()));
    if (cell->type() == ArrayType && !isUnusualArray && (!rt().seesJavaScript || global()->isOriginalArrayStructure(cell->structure())))
        return ty().list;
    if (!rt().seesJavaScript || isCompilationThread())
        return ty().object;
    if (isUnusualArray)
        return asType(supportAttr(ID(ArrayLike)));
    if (PyType* type = mayBeForeignClass(cell) ? typeBehind(cell) : nullptr)
        return type->metatype;
    if (cell->type() != ErrorInstanceType)
        return typeByStructure(asObject(cell));
    if (auto* error = as<PyException>(cell); !error->args)
        error->args = tupleOf(newStr(error->tryGetMessageForDebugging()));
    return typeOfError(as<PyException>(cell), typeByStructure(asObject(cell)));
}

PyType* knownTypeOf(JSCell* cell) { return cell->structure() == rt().listStructure ? ty().list : cell->inherits<JSArray>() || mayBeForeignClass(cell) || cell->type() == ErrorInstanceType ? nullptr : typeByStructure(asObject(cell), false); }

Truth isInstanceForJS(JSValue instance, JSObject* constructor)
{
    bool result = TRY(willHaveEffects()) && constructor->hasInstance(global(), lent(instance));
    return hasError() ? Truth() : result;
}
bool isSubclassForJS(PyType* derived, PyType* base) { return JSObject::defaultHasInstance(global(), prototypeFor(derived), prototypeFor(base)) || (deferError(), false); }
bool setClassOfForeign(JSObject* object, PyType* type)
{
    TRY((rt().seesJavaScript || importModule(ID(_js))) && object->setPrototype(vm(), global(), prototypeFor(type), true));
    return type->tp_finalize ? watch(object) : void(), true;
}

// Attributes

Maybe foreignAttr(JSObject* object, JSValue name, bool bindsThis)
{
    if (object->structure() == rt().listStructure || isView(object))
        return JSValue();
    PyType* type = typeOf(object);
    if (type == ty().list && !object->getDirect(vm(), keyOf(name)))
        return JSValue();
    JSValue descriptor = type->lookup(name);
    bool isPythons = descriptor && !isForeignMember(descriptor), isProxy = object->type() == ProxyObjectType;
    if (isPythons ? (type == ty().dict || isProxy) && isDunder(view(asStr(name))) : isProxy && keyOf(name) == names().keys && hidesKeys(type))
        return JSValue();
    JSValue found = TRY(findProperty(object, keyOf(name), { }, !isProxy || (isPythons && type != ty().dict && !standsForPythonObject(object))));
    return found && isPythons && type == ty().dict && !isCallable(found) ? JSValue() : bindsThis && !(object->isCallable() && isDunder(view(asStr(name)))) ? bindThis(found, object) : found;
}

Maybe lastResort(JSValue object, JSValue name)
{
    if (!rt().seesJavaScript || !object.isCell() || !isStr(name) || isView(object.asCell()) || rt().askedByJS == std::pair { object, name })
        return JSValue();
    PyType* type = typeOf(object);
    PropertyName key = keyOf(name);
    JSObject* holder = isForeign(object) ? asObject(object) : type->involvesJS && object.isObject() ? asObject(object)->getPrototypeDirect().getObject() : nullptr;
    if (object.isSymbol())
        holder = global()->symbolPrototype();
    if (holder && hasJSType(object, ErrorInstanceType) && (key == names().message || key == names().stack || key == names().cause || key == names().name))
        holder = asObject(object);
    if (holder && type == ty().dict && key == keyOf(ID(__dict__)))
        return viewOfProperties(holder);
    if (!holder)
        return object.isObject() ? concealedAttr(asObject(object), name) : JSValue();
    if (isType(object) && key == names().newKeyword)
        return newMethod(TYPE(js_Callable)->lookup(ID(__construct__)), object);
    if ((key == names().keys && hidesKeys(type)) || (type == ty().list && !holder->getDirect(vm(), key)))
        return JSValue();
    if (JSValue found = TRY(findProperty(holder, key, object)))
        return bindThis(found, object);
    JSString* other = withoutUnderscore(asStr(name));
    return other ? getOptionalAttr(object, other) : JSValue();
}

bool setForeignAttr(JSObject* object, JSValue name, JSValue value)
{
    if (isView(object))
        return attributeError("'dict' object has no attribute '%U' and no __dict__ for setting new attributes", name);
    if (value && isDunder(view(asStr(name))) && !isExactDict(object) && !object->hasProperty(global(), keyOf(name)))
        return !hasError() && define(object, keyOf(name), value, dontEnum);
    JSString* other = withoutUnderscore(asStr(name));
    return other && !peek(object, keyOf(name)) ? setAttr(object, other, value) : putProperty(object, keyOf(name), name, value);
}

bool addForeignNames(JSValue object, PyDict* result)
{
    for (bool isClass = isType(object); isForeign(object) && !isExactList(object) && !isView(object.asCell()) && !(isClass && object.inherits<FunctionPrototype>()); object = TRY(checked(asObject(object)->getPrototype(global())))) {
        for (JSValue key : *TRY(toTuple(namesIn(asObject(object), DontEnumPropertiesMode::Include))))
            TRY(isRestricted(asObject(object), asStr(key)) || (isClass && isAutomatic(asObject(object), keyOf(key))) || (object.inherits<ObjectPrototype>() && isDunder(view(asStr(key)))) || result->set(key, None));
    }
    return true;
}

Maybe staticProperty(PyType* type, JSValue name, PyType* after)
{
    if (JSValue found = after || type->isDefinedInJS ? JSValue() : TRY(concealedAttr(type, name)); found || !type->involvesJS || !isStr(name))
        return found;
    JSValue member = type->lookup(name);
    bool isUpToPython = !isForeign(type) || (member && !isForeignMember(member));
    for (JSValue base : asTuple(noted(type->mro))->span() | std::views::drop_while([&](JSValue base) { return after && base != after; }) | std::views::drop(!!after)) {
        JSValue found = isForeign(base) && (base != TYPE(js_object) || base == type) && !(isUpToPython && isAutomatic(asObject(base), keyOf(name))) ? TRY(findProperty(asObject(base), keyOf(name), type, true)) : JSValue();
        if (found)
            return rt().askedByJS == std::pair { JSValue(type), name } ? found : isForeign(found) || !typeOf(found)->tp_descr_get ? bindThis(found, type) : TRY(typeOf(found)->tp_descr_get(found, { }, type));
        if (!isForeign(base) && TRY(asType(base)->dict()->contains(name)))
            break;
    }
    return JSValue();
}

Truth setInForeignClass(PyType* type, JSString* name, JSValue value)
{
    JSObject* face = type->face == type ? nullptr : asObject(type->face);
    JSValue form = face ? descriptorOfForm(peek(type->jsPrototype, keyOf(name))) : JSValue();
    bool wasInBoth = form && form == peek(face, keyOf(name)) && TRY(putProperty(face, keyOf(name), name, { }));
    JSObject* holder = face && peek(face, keyOf(name)) ? face : peek(type->jsPrototype, keyOf(name)) ? type->jsPrototype.get() : nullptr;
    if (name == ID(__init__) || name == ID(__new__))
        return type->layout.allocate == allocateObject ? typeError("cannot replace the constructor of %N", type) : Truth(false);
    if (!value)
        return holder && TRY(putProperty(holder, keyOf(name), name, value));
    if (value.isCell() && typeOf(value)->spec == &js_method_spec)
        return TRY(define(type->jsPrototype, keyOf(name), as<PyJSMember>(value)->holder, dontEnum));
    if (isForeignMember(value))
        return false;
    bool isForClass = face && (isInstanceOf(value, ty().classmethod) || isInstanceOf(value, ty().staticmethod));
    if ((isForeign(value) ? takesSelf(value) : !isMethod(value) && typeOf(value)->tp_descr_get) && (isForClass || holder != face || !face))
        return TRY(define(isForClass ? face : type->jsPrototype.get(), keyOf(name), formOf(value), dontEnum) && (!face || (holder && !wasInBoth) || !value.isCallable() || canBeFound(face, keyOf(name)) || define(face, keyOf(name), value, dontEnum))), false;
    if (!holder && (isDunder(view(name)) || name == ID(_abc_impl)) && !isPlainFunction(value))
        return false;
    if (holder && !descriptorOfForm(peek(holder, keyOf(name))))
        return TRY(putProperty(holder, keyOf(name), name, value) && refresh(type));
    bool isMethod = !face || (isPlainFunction(value) && usesThis(asObject(value)));
    return TRY(define(holder ?: isMethod ? type->jsPrototype.get() : face, keyOf(name), value, isMethod * dontEnum) && refresh(type));
}

PyDict* dictOfForeignClass(PyType* type)
{
    PyDict* result = newDict();
    for (auto [name, value] : *type->dict()) {
        auto* member = typeOf(value)->spec == &js_property_spec ? as<PyJSMember>(value) : nullptr;
        TRY(result->set(name, !member ? value : member->isStatic ? getProperty(member->holder, keyOf(name)) : js_property_tp_descr_get(member, { }, type)));
    }
    return result;
}

// Containers

static JSObject* holderOf(const JSObject* object) { return isView(object) ? as<PyPropertyView>(object)->target.get() : const_cast<JSObject*>(object); }
static JSValue namesOfItems(const JSObject* self)
{
    JSObject* object = holderOf(self);
    if (object == self || !object->structure()->hasNonEnumerableProperties())
        return object == self ? ownKeys(object) : namesIn(object, DontEnumPropertiesMode::Exclude);
    PyList* result = TRY(toList(namesIn(object, DontEnumPropertiesMode::Exclude)));
    for (JSValue key : *TRY(toTuple(namesIn(object, DontEnumPropertiesMode::Include))))
        isDunder(view(asStr(key))) && contains(result, key) == false && result->append(key);
    return result;
}

static JSString* lastingNameOf(JSValue key) { return (key.isObject() ? typeOf(key)->tp_hash == (isStr(key) ? ty().str : ty().int_)->tp_hash : !key.isDouble() || !std::isnan(key.asDouble())) ? nameOfKey(key) : nullptr; }
// The place of a key is the name of a property, or a dict if it has no name. The places are in the order of insertion.
struct OtherKeys {
    OtherKeys(const JSObject* object, bool creates = false)
    {
        JSWeakMap* known = WEAK_MAP;
        JSObject* target = unproxied(const_cast<JSObject*>(object));
        if (!isForeign(target) && isAnyDict(target))
            values = asDict(target);
        else if (creates && !known->has(target))
            known->set(vm(), target, lent(tupleOf(newDict(), newDict())));
        if (auto* both = asOrNull<PyTuple>(known->get(target)))
            places = asDict(both->at(0)), values = asDict(both->at(1));
    }
    Maybe placeOf(JSValue key)
    {
        if (key.isSymbol() || (key.isString() && !places))
            return key;
        JSValue known = TRY((places ?: rt().noCells)->find(key));
        return known ?: JSValue(isStr(key) && (places || !values) ? asStr(key) : lastingNameOf(key)) ?: values;
    }
    bool add(JSValue key, JSString* name)
    {
        JSValue old = TRY(existingKey(places, name));
        return (!old || places->pop(old)) && places->set(key, name);
    }
    PyDict* places { nullptr };
    PyDict* values { nullptr };
};
static JSValue keysOf(const JSObject* self)
{
    JSValue names = TRY(namesOfItems(self));
    OtherKeys others(self);
    if (!others.values || (!others.places && others.values->table->hasOnlyStringKeys))
        return names;
    PyDict* rest = newDict();
    PyList* result = newList();
    for (JSValue name : *TRY(toTuple(names)))
        rest->set(name, name);
    PyList* keys = (others.places ?: others.values)->keys();
    for (auto [key, known] : std::views::zip(keys->span(), (others.places ? others.places->values() : keys)->span())) {
        JSValue place = others.places ? known : orNone(nameOfKey(key));
        TRY(!place.isString() || *rest->pop(place) || (!others.places && !lastingNameOf(key)) ? result->append(key) : !others.places || others.places->pop(key));
    }
    return (!others.places || others.places->merge(rest)) && result->extend(rest) ? result : JSValue();
}
static bool isTable(const JSObject* object) { return object->type() == JSMapType || object->type() == JSSetType; }
static auto withTable(const JSObject* object, const auto& function) { return object->type() == JSMapType ? function(as<JSMap>(object)) : function(as<JSSet>(object)); }
JSObject* newForeignLike(JSObject* object) { return object->type() == JSMapType ? asObject(JSMap::create(vm(), global()->mapStructure())) : JSSet::create(vm(), global()->setStructure()); }

// JavaScript finds what is the same, Python what is equal.
static bool isPlainKey(JSValue key) { return key.isString() || key.isUndefined() || (key.isNumber() ? std::abs(key.asNumber()) <= maxInt52 : typeOf(key)->tp_hash == identityHash || typeOf(key)->tp_hash == hashNotImplemented); }
template<typename T> static Maybe keyIn(T* table, JSValue key, bool adds)
{
    if (table->has(global(), key) || hasError() || !table->size())
        return hasError() ? Maybe() : table->size() ? key : JSValue();
    if (JSValue plain = isPlainKey(key) ? JSValue() : isStr(key) ? asStr(key) : key.isNull() ? None : hasIndex(key) ? toIndex(key) : typeOf(key)->nb_float ? toFloat(key) : isComplex(key) ? getAttr(key, ID(real)) : JSValue(); plain && table->has(global(), plain) && TRY(equals(key, plain)))
        return plain;
    TRY(!hasError() || swallow(ty().Exception));
    auto index = rt().oddKeys.getOptional(table).value_or(Runtime::OddKeys { table->storage() });
    for (typename T::Helper::AnyTransitionResult next; (next = T::Helper::transitAndNext(vm(), *index.storage, index.position)).storage; index.storage = next.storage, index.position = next.entry + 1) {
        if (!index.keys && !isPlainKey(next.key))
            stopCounting(index.keys = newDict());
        TRY(isPlainKey(next.key) || index.keys->set(next.key, next.key) || swallow(ty().TypeError));
    }
    rt().oddKeys.set(table, index);
    if (index.keys && !adds && table->type() == JSSetType && isSet(key) && typeOf(key)->tp_hash == hashNotImplemented)
        key = TRY(newFrozenSet(key) ?: swallow(ty().TypeError) ? key : JSValue());
    JSValue other = index.keys && typeOf(key)->tp_hash != hashNotImplemented ? TRY(index.keys->find(key)) : JSValue();
    return other && table->has(global(), other) ? other : JSValue();
}
static Maybe keyIn(JSObject* table, JSValue key, bool adds = false) { return TRY(willHaveEffects()), withTable(table, [&]<typename T>(T* table) { return keyIn<T>(table, key, adds); }); }

Maybe findInForeign(JSObject* object, JSValue key, bool needsValue)
{
    if (isTable(object))
        return (key = TRY(keyIn(object, key))) && object->type() == JSMapType ? noted(as<JSMap>(object)->get(global(), key)) : key;
    JSValue place = TRY(OtherKeys(object).placeOf(key));
    if (!place || place.isObject())
        return place ? asDict(place)->find(key) : JSValue();
    Identifier name = *toKey(place);
    object = holderOf(object);
    if (!needsValue && object->type() != ProxyObjectType)
        return TRY(hasOwn(object, name)) ? key : JSValue();
    JSValue found = TRY(findProperty(object, name, { }, object->type() != ProxyObjectType));
    return found && object->type() == ProxyObjectType && (peek(global()->objectPrototype(), name) || isDunder(name.string())) && !TRY(hasOwn(object, name)) ? JSValue() : found;
}

static bool checkExtensible(JSObject* object) { return (object->isExtensible(global()) || hasError() || typeError("the object is not extensible")) && !hasError(); }
bool putInForeign(JSObject* object, JSValue key, JSValue value)
{
    if (isTable(object))
        return key = TRY(keyIn(object, key, true)) ?: lent(key), withTable(object, [&](auto* table) { table->add(global(), key, lent(value)); }), !hasError();
    bool isName = key.isString() || key.isSymbol();
    OtherKeys others(object, !isName || (!isView(object) && parseIndex(*toKey(key))));
    TRY(!others.places || others.places->used || keysOf(object));
    JSValue place = TRY(others.placeOf(key));
    if (place.isObject())
        return checkExtensible(object) && asDict(place)->set(key, value) && (!others.places || others.places->setDefault(key, place));
    Identifier name = *toKey(place);
    TRY(key.isSymbol() || !others.places || TRY(hasOwn(holderOf(object), name)) || others.add(key, asStr(place)));
    if (!isName && !others.places && !TRY(existingKey(others.values, asStr(place))))
        return putInForeign(object, place, value) && (!(value = TRY(others.values->pop(place))) || others.values->set(key, value));
    bool definesNew = isView(object) || object->type() == FinalObjectType || object->type() == CompiledObjectType || name == names().underscoreProto;
    unsigned attributes = isView(object) && isDunder(name.string()) ? dontEnum : 0;
    object = holderOf(object);
    return definesNew && !TRY(hasOwn(object, name)) ? define(object, name, value, attributes) : putProperty(object, name, key, value);
}

Maybe popFromForeign(JSObject* object, JSValue key, bool needsValue)
{
    JSValue value = TRY_OR(return hasError() ? Maybe() : JSValue(), findInForeign(object, key, needsValue).value_or(JSValue()));
    if (!isTable(object)) {
        OtherKeys others(object);
        JSValue place = TRY(others.placeOf(key));
        return TRY((place.isObject() ? (!others.places || checkExtensible(object)) && asDict(place)->remove(key) : putProperty(holderOf(object), *toKey(place), key, { })) && (!others.places || others.places->pop(key))), value;
    }
    if ((key = TRY(keyIn(object, key))))
        withTable(object, [&](auto* table) { table->remove(global(), key); });
    return TRY(checked(value));
}

bool clearForeign(JSObject* object)
{
    if (isTable(object))
        return willHaveEffects() && (withTable(object, [](auto* table) { table->clear(global()); }), !hasError());
    for (JSValue name : *TRY(toTuple(namesOfItems(object))))
        TRY(putProperty(holderOf(object), keyOf(name), name, { }) || swallow(ty().KeyError));
    OtherKeys others(object);
    if (others.places)
        return (!others.values->used || checkExtensible(object)) && (others.places->clear(), others.values->clear(), true);
    return !others.values || std::ranges::all_of(others.values->keys()->span(), [&](JSValue key) { return lastingNameOf(key) || others.values->pop(key); });
}

ssize sizeOfForeign(const JSObject* self)
{
    if (isTable(self))
        return withTable(self, [](auto* table) { return table->size(); });
    JSObject* object = holderOf(self);
    if (Structure* structure = object->structure(); object->type() == FinalObjectType && structure->isQuickPropertyAccessAllowedForEnumeration() && !object->inSparseIndexingMode()) {
        auto* storage = hasAnyArrayStorage(object->indexingType()) ? object->butterfly()->arrayStorage() : nullptr;
        ssize elements = storage ? storage->m_numValuesInVector + (storage->m_sparseMap ? storage->m_sparseMap->size() : 0) : std::ranges::count_if(std::views::iota(0U, object->getArrayLength()), [&](unsigned i) { return object->canGetIndexQuickly(i); });
        return structure->propertyTableInOrderOfAddition(vm())->size() + elements + (OtherKeys(self).values ?: rt().noCells)->used;
    }
    TRY(mayHaveEffects());
    ErrorSaver saver;
    return asArray(TRY_OR(return (deferError(), 0), keysOf(self)))->length();
}

bool ForeignCursor::start(JSObject* object, bool isReversed)
{
    source = object;
    if (isTable(object) && !isReversed)
        return state = withTable(object, [](auto* table) { return table->tryGetStorage(global()); }), count = sizeOfForeign(object), !hasError();
    PyList* keys = asList(TRY(isTable(object) ? asDict(object)->keys() : keysOf(object)));
    if (isCounting(keys))
        std::ranges::for_each(keys->span(), lent<JSValue>), keys = asList(TRY(checked(constructArray(global(), static_cast<ArrayAllocationProfile*>(nullptr), keys->data(), keys->size()))));
    return state = keys, count = keys->length(), !isReversed || keys->reverse();
}

Truth ForeignCursor::next(JSValue& key, JSValue& value, bool needsValue)
{
    TRY(willHaveEffects());
    if (isJSArray(state))
        return position < asArray(state)->length() && (value = TRY(findInForeign(source, key = asArray(state)->getIndexQuickly(position++), needsValue)), true);
    return withTable(source, [&]<typename T>(T*) {
        auto entry = T::Helper::transitAndNext(vm(), *state, position);
        return entry.storage && (state = entry.storage, position = entry.entry + 1, key = entry.key, value = entry.value ?: key);
    });
}

// The position counts the steps.
bool ForeignCursor::next(const JSObject* object, ssize& position, JSValue& key, JSValue& value)
{
    TRY(mayHaveEffects());
    ErrorSaver saver;
    auto& cursors = rt().foreign.cursors;
    ForeignCursor cursor;
    if (size_t found = cursors.reverseFindIf([&](auto& other) { return other.source == object && other.count == position; }); found != notFound)
        cursor = cursors[found], cursors.removeAt(found);
    else {
        TRY_OR(return (deferError(), false), cursor.start(const_cast<JSObject*>(object)));
        for (cursor.count = 0; cursor.count < position; ++cursor.count)
            TRY(isJSArray(cursor.state) ? ++cursor.position : cursor.next(key, value) == true);
    }
    do {
        TRY_OR(return (deferError(), false), cursor.next(key, value) == true);
        position = ++cursor.count;
    } while (!value);
    if (cursors.size() == 16)
        cursors.removeAt(0);
    return cursors.append(cursor), true;
}

// What all objects can do

SLOT(js_object, tp_repr)(JSValue self)
{
    ReprGuard guard(self);
    return !willHaveEffects() ? JSValue() : rt().ownsVM || !isForeign(self) || (guard.isRecursive && !self.isCallable()) ? ty().object->tp_repr(self) : checked(embedder.inspect(global(), self));
}
SLOT(js_object, tp_str)(JSObject* self)
{
    JSValue method = TRY(findProperty(isForeign(self) ? self : self->getPrototypeDirect().getObject() ?: global()->objectPrototype(), names().toString, self));
    return !method || method == global()->objectProtoToStringFunction() || method == global()->arrayProtoToStringFunction() ? reprObject(self) : str(TRY(callJS(method, self, { })));
}
bool isUpToToString(PyType* type) { return type->lookup(ID(__str__)) == TYPE(js_object)->lookup(ID(__str__)); }
SLOT(js_object, mp_subscript)(JSObject* self, JSValue key)
{
    Identifier name = TRY(toKey(key));
    JSValue found = TRY(findProperty(self, name));
    return !found ? isForeign(self) || key.isCell() ? keyError(key) : typeError("'%.200s' object is not subscriptable", self) : peek(self, name) && !key.isSymbol() ? found : bindThis(found, self);
}
SLOT(js_object, mp_ass_subscript)(JSObject* self, JSValue key, JSValue value) { return putProperty(self, TRY(toKey(key)), key, value); }
Maybe itemOfClass(JSValue type, JSValue key) { return key.isString() || key.isSymbol() ? bindThis(TRY(findProperty(asObject(type), *toKey(key))), type) : JSValue(); }
CLASSMETHOD(js_object, __class_getitem__, "($type, item, /)")(PyType* type, JSValue item) { return newGenericAlias(type, item); }
GETTER(js_object, __dict__)(JSValue self) { return genericGetDict(self); }
SETTER(js_object, __dict__)(JSValue self, JSValue value) { return genericSetDict(self, value ?: newDict()); }
GETTER(js_object, __weakref__)(JSValue self) { return firstWeakRefTo(self); }
DEF(js_object, __reduce_ex__, "($self, protocol, /)")(JSObject* self, int protocol)
{
    bool isBare = !isForeign(self) || self->type() == FinalObjectType || self->type() == CompiledObjectType || typeOf(self)->layout.classInfo != PyInstance::info() || typeOf(self)->lookup(ID(__reduce__)) != ty().object->lookup(ID(__reduce__));
    TRY(!!call(supportAttr(ID(find_home)), typeOf(self)));
    return isBare ? call(ty().object->lookup(ID(__reduce_ex__)), self, pyInt(std::max(protocol, 2))) : typeError("cannot pickle '%T' object", self);
}

static PyType* typeOfInstances(JSValue function) { return typeForPrototype(TRY(getProperty(function, names().prototype))); }
SLOT(js_Callable, tp_call)(JSValue self, const Args& args) { return isForeign(self) ? callForeign(self, None, args) : notCallable(self); }
SLOT(js_Callable, tp_descr_get)(JSValue self, JSValue object, JSValue)
{
    if (takesSelf(self))
        return ty().function->tp_descr_get(self, object, { });
    return object ? bindThis(self, object) : styleOf(unproxied(asObject(self))) == Written::AsMethod && usesThis(asObject(self)) ? methodOf(asObject(self)) : self;
}
SLOT(js_Callable, tp_str)(JSValue self) { return reprObject(self); }
DEF(js_Callable, new)(JSValue self, const Args& args) { return callJS(self, None, args, self); }
STATICMETHOD(js_Callable, __construct__)(const Args& args) { return callJS(orNone(args.get(0)), None, args.size() ? args.dropFirst() : args, orNone(args.get(0))); }
DEF(js_Callable, __mro_entries__, "($self, bases, /)")(JSValue self, JSValue) { return tupleOf(TRY(typeOfInstances(self))); }
DEF(js_Callable, __instancecheck__, "($self, instance, /)")(JSObject* self, JSValue instance) { return pyBool(isInstanceForJS(instance, lent(self))); }
DEF(js_Callable, __subclasscheck__, "($self, subclass, /)")(JSValue self, JSValue subclass) { return pyBool(isSubclass(subclass, TRY(typeOfInstances(self)))); }

static Symbol* symbolOf(JSValue self) { return self.isSymbol() ? asSymbol(self) : self.inherits<SymbolObject>() ? as<SymbolObject>(self)->internalValue() : nullptr; }
SLOT(js_Symbol, tp_repr)(JSValue self) { return symbolOf(self) ? newStr(makeString("Symbol("_s, StringView(symbolOf(self)->uid()), ')')) : ty().object->tp_repr(self); }
DEF(js_Symbol, __copy__, "($self, /)")(JSValue self) { return self; }
DEF(js_Symbol, __deepcopy__, "($self, memo, /)")(JSValue self, JSValue) { return self; }

// JavaScript closes an iterator when a loop is left, Python when nothing refers to it.
struct PyJSIterator : PyObject {
    PY_CELL(PyJSIterator, PyObject)
    PY_FIELDS(JSValue, iterator, JSValue, nextMethod)
    bool needsFinalizing() { return !isDone; }
    bool isDone { false };
};
JSValue valueOfResult(JSValue result)
{
    if (!TRY(result).isObject())
        return typeError("iterator result %R is not an object", result);
    bool isDone = TRY(getProperty(result, names().done)).toBoolean(global());
    JSValue value = TRY(getProperty(result, names().value));
    return !isDone ? value : isNone(value) ? JSValue() : raiseStopIteration(value);
}
PY_TYPE(js_iterator, "js.iterator", PyJSIterator, object, HaveGC | DisallowInstantiation)
USE_SLOT(js_iterator, tp_iter, selfIter)
SLOT(js_iterator, tp_iternext)(PyJSIterator* self)
{
    JSValue result = self->isDone ? JSValue() : valueOfResult(callJS(self->nextMethod, self->iterator, { }));
    return self->isDone = !result && !hasStickyError(), result;
}
SLOT(js_iterator, tp_finalize)(PyJSIterator* self)
{
    ErrorSaver saver;
    JSValue method = TRY_VOID(!std::exchange(self->isDone, true) && self->nextMethod) ? getProperty(self->iterator, names().returnKeyword) : JSValue();
    if (!method || (!isNone(method) && !callJS(method, self->iterator, { })))
        reportUnraisable("Exception ignored while closing iterator %R", self);
}

PY_TYPE(js_Iterable, "js.Iterable", PyInstance, object, BaseType)
SLOT(js_Iterable, tp_iter)(JSValue self)
{
    JSValue iterator = TRY(invokeJS(self, names().iteratorSymbol));
    if (!isForeign(iterator))
        return iterator;
    auto* result = make<PyJSIterator>(TYPE(js_iterator));
    result->iterator = iterator;
    result->nextMethod = TRY(getProperty(iterator, names().next));
    return result;
}

PY_TYPE(js_Iterator, "js.Iterator", PyInstance, object, BaseType)
SLOT(js_Iterator, tp_iter)(JSObject* self) { return isForeign(self) && typeOf(self)->tp_finalize ? watch(self) : void(), self; }
SLOT(js_Iterator, tp_iternext)(JSValue self) { return valueOfResult(typeOf(self)->isDefinedInJS ? invokeJS(self, names().next) : callMethod(self, ID(next))); }

PY_TYPE(js_Thenable, "js.Thenable", PyInstance, object, BaseType)
SLOT(js_Thenable, am_await)(JSValue self) { return willHaveEffects() ? awaitPromise(as<JSPromise>(TRY(checked(JSPromise::resolvedPromise(global(), lent(self)))))) : JSValue(); }
Maybe awaitIfThenable(JSValue object) { return isForeign(object) && !isCounting(object) && isCallable(TRY(findProperty(asObject(object), names().then))) ? TRY(js_Thenable_am_await(object)) : JSValue(); }

void PinnedMemory::pin()
{
    buffer->pin();
    if ((handle = buffer->isShared() ? nullptr : buffer->memoryHandle()))
        handle->ref(), ++handle->exportCount();
}
void PinnedMemory::unpin()
{
    buffer->unpin();
    if (handle)
        --handle->exportCount(), handle->deref();
}
struct BufferExport {
    RefPtr<ArrayBuffer> unlessOwned;
    PinnedMemory memory;
    ssize count;
};
bool exportForeignBuffer(JSValue self, Buffer& result, int flags)
{
    auto* view = dynamicDowncast<JSArrayBufferView>(self);
    ArrayBuffer* buffer = view ? TRY(mayHaveEffects()), view->possiblySharedBuffer() : toPossiblySharedArrayBuffer(vm(), self);
    if (!buffer || !isForeign(self))
        return typeError("a bytes-like object is required, not '%T'", self);
    if (view ? view->isOutOfBounds() : buffer->isDetached())
        return bufferError("the buffer is detached or too small");
    TRY(result.fill(self, (view ? view->vector() : buffer->data()) ?: "", view ? view->byteLength() : buffer->byteLength(), buffer->isImmutable(), flags));
    auto type = typedArrayType(self.asCell()->type());
    result.itemSize = isTypedView(type) ? elementSize(type) : 1;
    auto* held = new BufferExport { buffer->owner() ? nullptr : buffer, buffer, result.length / result.itemSize };
    result.internal = held;
    if (result.shape)
        result.shape = &held->count;
    if (result.format && isTypedView(type))
        result.format = &"b\0B\0B\0h\0H\0i\0I\0e\0f\0d\0q\0Q"[2 * toIndex(type)];
    return true;
}
void releaseForeignBuffer(Buffer& buffer) { delete static_cast<BufferExport*>(std::exchange(buffer.internal, nullptr)); }
PY_TYPE(js_Buffer, "js.Buffer", PyInstance, object, BaseType)
USE_SLOT(js_Buffer, bf_getbuffer, exportForeignBuffer)
SLOT(js_Buffer, bf_releasebuffer)(JSValue, Buffer&) { }

bool addForeignTypes(PyModule* module)
{
    static constexpr MethodDef keywords { "new_keywords", [](JSValue, const Args&) -> JSValue { return markAsKeywords(constructEmptyObject(global()), false); } };
    static constexpr MethodDef item { "item", [](JSValue, const Args& args) -> JSValue { return args.size() == 2 && args[0].isObject() ? js_object_mp_subscript(asObject(args[0]), args[1]) : typeError("item() takes an object and a key"); } };
    static constexpr MethodDef successor { "successor", [](JSValue, const Args& args) -> JSValue { return successorOf(orNone(args.get(0))); } };
    for (auto [type, prototype] : { std::pair<PyType*, JSObject*> { TYPE(js_object), global()->objectPrototype() }, { TYPE(js_Symbol), global()->symbolPrototype() } })
        adopt(type, prototype, asObject(peek(prototype, names().constructor))), type->mro->set(0, type);
    TYPE(js_object)->flags |= ManagedDict | ManagedWeakRef;
    TYPE(js_object)->dictOffset = -1;
    TYPE(js_object)->weakListOffset = TYPE(js_Symbol)->weakListOffset = -32;
    TYPE(js_object)->layout.allocate = allocateObject;
    for (PyType* type : { TYPE(js_object), TYPE(js_Symbol), TYPE(js_Callable), TYPE(js_Iterable), TYPE(js_Iterator), TYPE(js_Thenable), TYPE(js_Buffer) })
        TRY(module->add(type));
    return module->add("new_keywords", newBuiltin(keywords, None)) && module->add("item", newBuiltin(item, None)) && module->add("successor", newBuiltin(successor, None));
}

#include "PyForeign.inc"

} // namespace JSC::Py
