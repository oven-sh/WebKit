#include "config.h"
#include "PyInterop.h"

#include "FunctionCodeBlock.h"
#include "LLIntThunks.h"
#include "AOTCompiledCallee.h"
#include "AOTObject.h"
#include "AOTRuntimeHooks.h"
#include "ArrayConstructor.h"
#include "ArrayPrototype.h"
#include "AsyncGeneratorPrototype.h"
#include "ErrorConstructor.h"
#include "DatePrototype.h"
#include "ErrorPrototype.h"
#include "AOTModuleHost.h"
#include "JSModuleNamespaceObject.h"
#include "JSTypedArrayViewPrototype.h"
#include "RegExpPrototype.h"
#include "FrameTracers.h"
#include "FunctionPrototype.h"
#include "GeneratorPrototype.h"
#include "HeapIterationScope.h"
#include "JSArrayBufferViewInlines.h"
#include "JSBoundFunction.h"
#include "JSMapInlines.h"
#include "JSSetInlines.h"
#include "MapConstructor.h"
#include "MapPrototype.h"
#include "MarkedSpaceInlines.h"
#include "SubspaceInlines.h"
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

static JSValue peekAtAnything(JSObject* object, PropertyName name)
{
    GoingByResults goingByResults;
    PropertySlot slot(object, PropertySlot::InternalMethodType::VMInquiry, &vm());
    TRY(object->methodTable()->getOwnPropertySlot(object, global(), name, slot));
    return slot.isValue() ? slot.getValue(global(), name) : slot.isAccessor() ? slot.getterSetter() : JSValue(object);
}
static bool hasWindow(JSObject* object, PropertyName name) { return holderOfWindow(peekAtAnything(object, name)) == object; }
JSValue peek(JSObject* object, PropertyName name)
{
    JSValue found = peekAtAnything(object, name);
    return holderOfWindow(found) == object ? JSValue() : found;
}

static Maybe findProperty(JSObject* object, PropertyName name, JSValue receiver = { }, bool mustBeOwn = false)
{
    TRY(willHaveEffects() && checkStack(""));
    PropertySlot slot(lent(receiver ?: object), mustBeOwn ? PropertySlot::InternalMethodType::GetOwnProperty : PropertySlot::InternalMethodType::Get);
    bool isFound = mustBeOwn ? object->methodTable()->getOwnPropertySlot(object, global(), name, slot) : (SetForScope(rt().objectAskedByPython, slot.thisValue()), object->getPropertySlot(global(), name, slot));
    JSValue result = isFound && !hasError() ? slot.getValue(global(), name) : JSValue();
    if (result.isUndefined() && !mustBeOwn && slot.isTaintedByOpaqueObject() && !hasError() && !(SetForScope(rt().objectAskedByPython, slot.thisValue()), object->hasProperty(global(), name)))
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
    TRY(willHaveEffects() && checkStack(""));
    if (value && object->type() == ModuleNamespaceObjectType && (as<JSModuleNamespaceObject>(object)->overrideExportValue(global(), name, lent(value)) || !checked(None)))
        return !hasError();
#if ENABLE(AOT)
    if (value && AOT::isModuleNamespace(object) && (AOT::tryReplaceExport(object, name.uid(), lent(value)) || !checked(None)))
        return !hasError();
#endif
    if (PutPropertySlot slot(lent(receiver ?: object), true); value)
        return SetForScope(rt().objectAskedByPython, slot.thisValue()), object->methodTable()->put(object, global(), name, lent(value), slot), !!checked(None);
    if (!(rt().request && rt().request->proxy == object && rt().request->name == name && standsForPythonObject(object)) && !TRY(hasOwn(object, name)))
        return keyError(key);
    return JSCell::deleteProperty(object, global(), name) ? !!checked(None) : !hasError() && typeError("property %R cannot be deleted", key);
}

Maybe ownProperty(JSObject* object, PropertyName name) { return findProperty(object, name, { }, true); }
bool setOwnProperty(JSObject* object, PropertyName name, JSValue value) { return value && !TRY(hasOwn(object, name)) ? define(object, name, value, 0) : putProperty(object, name, None, value); }

static JSValue ownKeys(JSObject* object, DontEnumPropertiesMode mode = DontEnumPropertiesMode::Exclude) { return willHaveEffects() ? checked(ownPropertyKeys(global(), object, PropertyNameMode::Strings, mode)) : JSValue(); }
static JSValue namesIn(JSObject* object, DontEnumPropertiesMode mode) // Without the elements.
{
    bool isProxy = object->type() == ProxyObjectType;
    if (isProxy ? !isArrayLike(object) : !isJSArray(object) && !isTypedArrayType(object->type()) && !object->inherits<StringObject>())
        return ownKeys(object, mode);
    PropertyNameArrayBuilder found(vm(), PropertyNameMode::Strings, PrivateSymbolMode::Exclude);
    isProxy && TRY(willHaveEffects()) ? object->methodTable()->getOwnPropertyNames(object, global(), found, mode) : object->getOwnNonIndexPropertyNames(global(), found, mode);
    PyList* result = newList();
    for (auto& name : found)
        parseIndex(name) || result->append(strOf(name));
    return checked(result);
}
JSObject* unproxied(JSObject* object)
{
    while (object->type() == ProxyObjectType || object->type() == GlobalProxyType)
        object = object->type() == ProxyObjectType ? as<ProxyObject>(object)->target() : as<JSGlobalProxy>(object)->target();
    return object;
}
static bool mayTrap(JSObject* proxy, std::initializer_list<const Identifier*> traps)
{
    for (; proxy->type() == ProxyObjectType; proxy = as<ProxyObject>(proxy)->target()) {
        JSObject* handler = TRY_OR(return true, as<ProxyObject>(proxy)->handler().getObject());
        for (auto* trap : traps) {
            if (SlotOfJS slot; handler->structure()->typeInfo().involvesPython() || handler->getPropertySlot(global(), *trap, slot) || slot.isTaintedByOpaqueObject())
                return true;
        }
    }
    return false;
}
static bool isKindOfTable(const JSObject* object) { return object->type() == JSMapType || object->type() == JSSetType; }
bool isMap(JSObject* object) { return unproxied(object)->type() == JSMapType; }
bool standsForPythonObject(JSObject* proxy) { return !isForeign(unproxied(proxy)); }
bool isProxyOfStr(JSObject* proxy) { return isStr(unproxied(proxy)); }
static_assert(ProxyObject::offsetOfInternalField(static_cast<unsigned>(ProxyObject::Field::Target)) == JSWrapperObject::internalValueOffset());
static JSObject* ownerOfAttributes(JSValue proxy)
{
    JSObject* target = TRY(hasJSType(proxy, ProxyObjectType) ? unproxied(asObject(proxy)) : nullptr);
    return (isForeign(target) ? target->type() == ErrorInstanceType || target->type() == JSDateType || isStr(target) || (isList(target) && typeOf(target) != ty().list) : !isExactAnyDict(target)) ? target : nullptr;
}
static bool isRevoked(JSObject* proxy)
{
    while (proxy->type() == ProxyObjectType && !as<ProxyObject>(proxy)->isRevoked())
        proxy = as<ProxyObject>(proxy)->target();
    return proxy->type() == ProxyObjectType;
}
JSValue selfForNativeCode(JSValue value) { return ownerOfAttributes(value) && typeOf(value)->shownAs && !isRevoked(asObject(value)) ? ownerOfAttributes(value) : wrappedBy(value) ?: properType(value); }
void keepWithTarget(JSObject* proxy, JSObject* holder)
{
    auto* keeper = JSWeakMap::create(vm(), global()->weakMapStructure());
    keeper->set(vm(), unproxied(proxy), proxy), holder->putDirect(vm(), &HIDDEN_KEY->uid(), keeper, dontEnum);
}
bool canBeSelf(JSObject* proxy) { return worksOnAnyObject(typeOf(unproxied(proxy))) || isAnyDict(proxy) || isAnySet(proxy) || isArrayLike(proxy); }
PyType* imitatedBy(PyType* type)
{
    JSValue found = TRY(type->involvesJS ? type->lookup(ID(__imitates__)) : JSValue());
    return isType(found) ? asType(found) : nullptr;
}
bool imitates(JSValue object, PyType* type) { return rt().seesJavaScript && isForeign(object) && realIsInstance(object, type) == true; }

static void postponeError(Root<JSValue>& place) { hasError() && !hasStickyError() ? place = takeError(), rt().requestPendingWork() : void(); }
JSValue deferError() { return rt().deferredError ? clearError() : postponeError(rt().deferredError), None; }

// Calls

static Symbol* keywordsKey() { return HIDDEN_KEY; }
bool hasKeywords(JSValue value) { return hasJSType(value, FinalObjectType) && hidden(asObject(value), keywordsKey()); }
bool isMadeByKw(JSValue keywords) { return hidden(asObject(keywords), keywordsKey()).isNumber(); }
static JSObject* markAsKeywords(JSObject* object, JSValue lacksUnderscores) { return object->putDirect(vm(), &keywordsKey()->uid(), lacksUnderscores, dontEnum), object; }
static JSWeakMap* overridden() { return WEAK_MAP; }
static JSWeakMap* orders() { return WEAK_MAP; }
JSValue overriddenBy(JSValue function) { return function.isObject() ? unlessNone(overridden()->get(function.asCell())) : JSValue(); }
PyDict* keywordsIn(JSObject* object)
{
    TRY_OR(return asDict(object), hidden(object, keywordsKey()) == True);
    PyDict* result = newDict();
    for (auto [name, value] : *TRY(asDict(object)->copy()))
        TRY(result->set(as<PySet>(supportAttr(ID(keywords)))->contains(name) == true ? format("%U_", name) : name, value));
    return result;
}
bool belongsToPython(JSObject* object) { return !isForeign(object) || ownerOfPrototype(object); }
bool mayLeadToPython(JSValue prototype) { return prototype.isObject() && (prototype.asCell()->structure()->typeInfo().isBelowPython() || belongsToPython(asObject(prototype))); }
JSObject* firstOfPython(JSValue object)
{
    while (object.isObject() && !belongsToPython(asObject(object)))
        object = asObject(object)->getPrototypeDirect();
    return object.getObject();
}
static JSValue findBeforePython(JSObject* object, PropertyName name)
{
    while (object && !belongsToPython(object) && !peekAtAnything(object, name))
        object = object->getPrototypeDirect().getObject();
    return object && !belongsToPython(object) ? peek(object, name) : JSValue();
}
bool isFoundBeforePython(JSObject* object, PropertyName name) { return !!findBeforePython(object, name); }

static FunctionExecutable* codeOf(JSValue function) { return hasJSType(function, JSFunctionType) && !as<JSFunction>(function)->isHostFunction() ? as<JSFunction>(function)->jsExecutable() : nullptr; }
static ALWAYS_INLINE void handOver(JSValue thisValue, const Args& args)
{
    if (rt().context)
        publishContext();
    lent(thisValue), std::ranges::for_each(args.all(), lent<JSValue>);
}
static ALWAYS_INLINE JSValue enterJS(JSFunction* function, JSValue thisValue, const Args& args)
{
    FunctionExecutable* executable = function->jsExecutable();
    auto enter = [&](auto thunk, auto... values) ALWAYS_INLINE_LAMBDA { return JSValue::decode(thunk(executable->generatedJITCodeWithArityCheckForCall().taggedPtr(), &vm(), executable->codeBlockForCall(), function, thisValue, nullptr, values...)); };
    JSValue result = (Departure(), !args.size() ? enter(vmEntryToJavaScriptWith0Arguments) : args.size() == 1 ? enter(vmEntryToJavaScriptWith1Arguments, args[0]) : args.size() == 2 ? enter(vmEntryToJavaScriptWith2Arguments, args[0], args[1]) : enter(vmEntryToJavaScriptWith3Arguments, args[0], args[1], args[2]));
    return vm().didEnterVM = true, checked(result);
}
static NEVER_INLINE JSValue settleAndCallJS(JSValue function, JSValue thisValue, const Args& args, JSValue newTarget)
{
    MarkedArgumentBuffer copy;
    for (JSValue value : args.all())
        copy.appendWithCrashOnOverflow(value);
    return noted(args.keywords), settle(), callJS(function, thisValue, { spanOf(copy).data(), args.size(), args.keywords }, newTarget);
}
static PyTuple* orderFor(JSValue function, PyTuple* keywords) // The names of what precedes them, with what fills a gap.
{
    if (!isForeign(function) || !function.isCallable() || (hasJSType(function, JSFunctionType) ? as<JSFunction>(function)->isHostOrBuiltinFunction() && !function.inherits<JSBoundFunction>() : hasJSType(function, InternalFunctionType)))
        return emptyTuple();
    if (!orders()->has(function.asCell()))
        orders()->set(vm(), function.asCell(), lent(TRY(call(supportAttr(ID(order_of)), function))));
    auto* known = asTuple(orders()->get(function.asCell()));
    return isNone(known->at(1)) || std::ranges::all_of(*keywords, [&](JSValue name) { return !!asDict(known->at(1))->get(asStr(name)); }) ? asTuple(known->at(0)) : emptyTuple();
}
JSValue callJS(JSValue function, JSValue thisValue, const Args& args, JSValue newTarget)
{
    TRY(function && willHaveEffects());
    UNLESS_FAILED(callJS(function, thisValue, args, newTarget));
    lent(function), lent(newTarget), handOver(thisValue, args);
    if (hasWork() && !rt().isOnlyLooking) [[unlikely]]
        return settleAndCallJS(function, thisValue, args, newTarget);
    if (auto* executable = newTarget || args.keywords || args.size() > 3 || !vm().entryScope ? nullptr : codeOf(function); executable && executable->generatedJITCodeWithArityCheckForCall())
        return enterJS(as<JSFunction>(function), thisValue, args);
    MarkedArgumentBuffer values;
    if (TRY(args.checkKeywords()) && args.keywords) {
        JSObject* options = constructEmptyObject(global());
        Values order = TRY(orderFor(function, args.keywords))->span();
        size_t used = args.size();
        for (JSValue value : args.positional())
            values.appendWithCrashOnOverflow(value);
        for (JSValue parameter : order | std::views::drop(args.size()))
            values.appendWithCrashOnOverflow(asTuple(parameter)->at(1));
        for (ssize i = 0; i < args.keywordCount(); ++i) {
            if (ssize place = std::ranges::find_if(order, [&](JSValue parameter) { return equalStrings(asStr(asTuple(parameter)->at(0)), args.keywordName(i)); }) - order.begin(); place >= args.size() && place < std::ssize(order) && args.keywordName(i)->length())
                values[place] = args.keywordValue(i), used = std::max<size_t>(used, place + 1);
            else
                options->putDirectMayBeIndex(global(), atomOf(withoutUnderscore(args.keywordName(i)) ?: args.keywordName(i)), args.keywordValue(i)), used = values.size() + 1;
        }
        values.appendWithCrashOnOverflow(newTarget && !derivesFromPython(function.isObject() ? properType(unproxied(asObject(function))) : function) ? options : markAsKeywords(options, pyBool(std::ranges::any_of(*args.keywords, withoutUnderscore, asStr))));
        while (values.size() > used)
            values.removeLast();
    }
    auto data = newTarget ? getConstructData(function) : getCallData(function);
    if (data.type == CallData::Type::None)
        return newTarget ? typeError("%R is not a constructor", function) : notCallable(function);
    Values given = args.keywords ? spanOf(values) : args.positional();
    if (newTarget && given.size() == 1 && function.inherits<MapConstructor>() && isExactDict(given[0]))
        return callJS(function, thisValue, { TRY(callMethod(ty().dict, ID(items), given[0])) }, newTarget);
    ArgList list { reinterpret_cast<EncodedJSValue*>(const_cast<JSValue*>(given.data())), static_cast<unsigned>(given.size()) };
    JSValue result = (Departure(), newTarget ? construct(global(), function, data, list, newTarget) : JSC::call(global(), function, data, thisValue, list));
    if (data.type == CallData::Type::JS && data.js.functionExecutable->hasJITCodeForCall())
        data.js.functionExecutable->entrypointFor(CodeSpecializationKind::CodeForCall, ArityCheckMode::MustCheckArity);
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
    if (DeferGCForAWhile deferGC(vm()); known.first != executable)
        known = { executable, !executable->isArrowFunction() && usesThis(executable->unlinkedExecutable(), executable->source()) };
    return known.second;
}

JSValue modelOf(JSValue function) { return hasJSType(function, InternalFunctionType) && !rt().ownsVM ? embedder.modelOf(asObject(function)) : function; }
JSObject* wrappedBy(JSValue mock)
{
    JSObject* above = TRY_KEEPING(hasJSType(mock, InternalFunctionType) ? asObject(mock)->getPrototypeDirect().getObject() : nullptr);
    return !isForeign(above) && modelOf(mock) == above ? above : nullptr;
}

enum class Written { Natively, AsMethod, AsFunction };
static Written styleOf(JSObject* callee)
{
#if ENABLE(AOT)
    if (isCompiledCalleeType(callee->type()))
        return AOT::isWrittenAsMethod(callee) ? Written::AsMethod : Written::AsFunction;
#endif
    if (modelOf(callee) != callee)
        return Written::AsFunction;
    auto* executable = TRY(callee->type() == JSFunctionType && !as<JSFunction>(callee)->isHostFunction() ? as<JSFunction>(callee)->jsExecutable() : nullptr);
    return isMethodParseMode(executable->parseMode()) ? Written::AsMethod : executable->parseMode() != SourceParseMode::NormalFunctionMode || callee->isConstructor() ? Written::AsFunction : Written::Natively;
}

static ALWAYS_INLINE bool hasPrototype(JSValue function) { return isValidOffset(function.asCell()->structure()->get(vm(), names().prototype)); }
static bool isNewClass(JSObject* function) { return codeOf(function) && codeOf(function)->isClassConstructorFunction() && !hasPrototype(function); }
static JSObject* prototypeOfClass(JSObject* function)
{
    JSValue result = TRY(isNewClass(function) ? JSValue() : peek(function, names().prototype));
    return result != function ? result.getObject() : nullptr;
}

static bool isPlainHostFunction(JSValue function) { return hasJSType(function, JSFunctionType) && function.asCell()->classInfo() == JSFunction::info() && as<JSFunction>(function)->nativeConstructor() == toTagged(callHostFunctionAsConstructor) && !hasPrototype(function); }
static ALWAYS_INLINE bool isSurelyNoClass(JSValue function)
{
    FunctionExecutable* executable = TRY_OR(return isPlainHostFunction(function), codeOf(function));
    auto* name = executable->constructAbility() == ConstructAbility::CannotConstruct ? nullptr : executable->ecmaName().impl();
    return !executable->isClassConstructorFunction() && !(name && name->length() && isASCIIUpper((*name)[0])) && !hasPrototype(function);
}
bool isConstructorOfJS(JSValue value)
{
    JSObject* target = TRY(isForeign(value) && value.isConstructor() ? unproxied(asObject(value)) : nullptr);
    while (target->inherits<JSBoundFunction>())
        target = unproxied(as<JSBoundFunction>(target)->targetFunction());
    return isForeign(target) || isTypeCell(target);
}
// Python has no `new`.
static bool isClass(JSObject* function)
{
    TRY(!isSurelyNoClass(function));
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
    TRY(isTypeCell(function) || isConstructorOfJS(function));
    if (JSValue model = modelOf(function); model != function)
        return model.isObject() && vm().isSafeToRecurseSoft() && (isForeign(model) ? isClass(asObject(model)) : isTypeCell(model));
    if ((function->type() == InternalFunctionType && isASCIIUpper(as<InternalFunction>(function)->name()[0])) || isTypeCell(function) || (plain && plain->isClassConstructorFunction()) || (!name.isEmpty() && isASCIIUpper(name[0]) && usesThis(function)))
        return true;
    JSObject* prototype = TRY(plain && !plain->getDirect(vm(), names().prototype) ? nullptr : prototypeOfClass(function));
    for (JSObject* above = prototype; above; above = above->getPrototypeDirect().getObject())
        TRY(!above->inherits<GeneratorPrototype>() && !above->inherits<AsyncGeneratorPrototype>());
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
static bool hasConstructor(JSObject* face) { return derivesFromPython(face) && !initializesNothing(face); }
bool hasConstructor(PyType* type) { return type->face != type && hasConstructor(asObject(type->face)); }
static JSValue firstToInitialize(JSValue constructor)
{
    while (isForeign(constructor) && initializesNothing(asObject(constructor)))
        constructor = asObject(constructor)->getPrototypeDirect();
    return constructor;
}
bool isConstructedByPython(PyType* type)
{
    JSValue constructor = firstToInitialize(type);
    return isTypeCell(constructor) && type->isSubtypeOf(asType(constructor));
}
JSValue callForeign(JSValue function, JSValue thisValue, const Args& args)
{
    bool isPlain = isSurelyNoClass(function), hasType = !isPlain && isProperType(function);
    if (JSObject* target = hasJSType(function, ProxyObjectType) ? unproxied(asObject(function)) : nullptr; target && (isType(target) || !(isForeign(target) || takesThis(target)))) {
        bool isCalled = !isType(target) || makesPrimitives(target) || (isTypeCell(target) && !mayTrap(asObject(function), { &names().construct }));
        bool isTrapped = isCalled ? mayTrap(asObject(function), { &names().builtinNames().applyPublicName() }) : mayTrap(asObject(function), { &names().construct, &names().get });
        return isTrapped ? callJS(function, thisValue, args, isCalled ? JSValue() : function) : apply(target, args);
    }
    if (hasType && isConstructedByPython(asType(function)))
        return checkStack(" while calling a Python object") ? typeOf(function)->tp_call(function, args) : JSValue();
    if (hasType && args.size() == 1 && args[0].isObject() && typeOf(args[0])->tp_iter && !isStr(args[0]) && firstToInitialize(function).inherits<ArrayConstructor>())
        return invokeJS(function, names().from, { TRY(iter(args[0])) });
    if (hasType || (!isPlain && isClass(asObject(function))))
        return callJS(function, None, args, makesPrimitives(asObject(function)) || wrappedBy(function) ? JSValue() : function);
    return callJS(function, isCounting(thisValue) && !usesThis(asObject(function)) ? None : thisValue, args);
}

JSFunction* functionOrNull(JSValue value) { return value && hasJSType(value, PyCallableType) ? as<JSFunction>(value) : nullptr; }
bool needsIndirectCall(bool isCalledFromPython, JSValue callee, JSCell*& function)
{
    if (hasJSType(callee, PyCallableType))
        return !isCalledFromPython || !(function = callee.asCell());
    return isCalledFromPython && callee.isObject() && (isForeign(callee) || (prepareToCallInstances(callee), true));
}
static EncodedJSValue forward(CallFrame* callFrame, JSValue callee) { return GoingByResults(), returnFromNative(callFrame, isForeign(callee) && callee.isCallable() ? callForeign(callee, callFrame->thisValue(), argsOf(callFrame)) : apply(callee, argsOf(callFrame))); }
EncodedJSValue callFunctionOfJS(CallFrame* callFrame)
{
    auto* function = static_cast<JSFunction*>(callFrame->jsCallee());
    Args args = argsOf(callFrame);
    if (args.keywords || args.size() > 3 || !isSurelyNoClass(function)) [[unlikely]]
        return forward(callFrame, function);
    JSValue thisValue = isCounting(callFrame->thisValue()) && !usesThis(function) ? None : callFrame->thisValue();
    if (handOver(thisValue, args); !function->isHostFunction())
        return returnFromNative(callFrame, function->jsExecutable()->generatedJITCodeWithArityCheckForCall() ? enterJS(function, thisValue, args) : callJS(function, thisValue, args));
    alignas(16) EncodedJSValue registers[CallFrame::headerSizeInRegisters + 4] { };
    auto* callee = reinterpret_cast<CallFrame*>(registers);
    callee->setCallerFrame(callFrame), callee->setCallee(function), callee->setArgumentCountIncludingThis(args.size() + 1), callee->setThisValue(thisValue);
    std::copy_n(args.values, args.size(), callee->addressOfArgumentsStart());
    JSValue result = checkStack("") ? (Departure(), SetForScope(vm().topCallFrame, callee), JSValue::decode(function->nativeFunction()(function->realm(), callee))) : JSValue();
    return returnFromNative(callFrame, checked(result));
}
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
    StaticRole role;
};
extern TypeSpec js_constructor_spec;
static PyJSMember* newMember(PyType* type, JSObject* holder, JSString* name = nullptr, bool isStatic = false)
{
    auto* member = make<PyJSMember>(type);
    member->holder = holder;
    member->name = name;
    member->isStatic = isStatic;
    member->role.isShared = type == TYPE(js_constructor);
    return holder && isCounting(holder) ? member : neverCount(member);
}
bool isForeignMember(JSValue value) { return isLaidOutAs<PyJSMember>(value); }
String displayNameOfMember(JSValue member) { return as<PyJSMember>(member)->name ? as<PyJSMember>(member)->name->tryGetValueWithoutGC() : getCalculatedDisplayName(member.asCell()->vm(), as<PyJSMember>(member)->holder); }

PY_TYPE(js_method, "js.method", PyJSMember, object, MethodDescriptor | ImmutableType | DisallowInstantiation)
SLOT(js_method, tp_call)(PyJSMember* self, const Args& args) { return args.size() ? callJS(self->holder, successorOf(args[0]), args.dropFirst()) : typeError("unbound method needs an argument"); }
SLOT(js_method, tp_descr_get)(JSValue self, JSValue object, JSValue) { return object ? newMethod(self, object) : self; }
SLOT(js_method, tp_getattro)(PyJSMember* self, JSValue name) { return name == ID(__module__) && isType(ownerOfMethod(self->holder)) && !peek(self->holder, keyOf(name)) ? getAttr(ownerOfMethod(self->holder), name) : genericGetAttrWithDict(self, name, nullptr, true) ?: hasError() ? JSValue() : rt().askedByJS.first == self && peek(global()->functionPrototype(), keyOf(name)) ? raiseObject(ty().AttributeError, name) : getAttr(self->holder, name == ID(__wrapped__) && modelOf(self->holder) != self->holder ? ID(__func__) : name); }
SLOT(js_method, tp_repr)(PyJSMember* self) { return reprObject(self->holder); }
SLOT(js_method, tp_setattro)(PyJSMember* self, JSValue name, JSValue value) { return setAttr(self->holder, name, value); }
DEF(js_method, __reduce__, "($self, /)")(PyJSMember* self) { return callMethod(self->holder, ID(__reduce__)); }
DEF(js_method, __deepcopy__, "($self, memo, /)")(JSValue self, JSValue) { return self; }
CONSTANT(js_method, __imitates__, ty().function)
GETTER(js_method, __doc__)(PyJSMember* self) { return getAttr(self->holder, ID(__doc__)); }
GETTER(js_method, __code__)(PyJSMember* self) { return call(supportAttr(ID(code_of)), self->holder, self, self->isStatic ? ID(cls) : ID(self)); }
bool isPlainFunction(JSValue value) { return value && isForeign(value) && value.isCallable() && !isType(value) && !isClass(asObject(value)); }
bool takesSelf(JSValue value) { return isPlainFunction(value) && (isFunction(unproxied(asObject(value))) || styleOf(unproxied(asObject(value))) == Written::AsFunction); }
static JSValue methodOf(JSObject* function) // Takes `this` as its first argument.
{
    JSWeakMap* known = WEAK_MAP;
    if (JSValue descriptor = descriptorOfForm(function); descriptor && (typeOf(descriptor)->has(MethodDescriptor) || takesSelf(descriptor)))
        return descriptor;
    if (!known->has(function))
        known->set(vm(), function, newMember(TYPE(js_method), function));
    return known->get(function);
}

bool needsThis(JSValue value) { return isPlainFunction(value) && usesThis(asObject(value)) && !wrappedBy(value); }
JSValue bindThis(JSValue value, JSValue object)
{
    if (!needsThis(value))
        return value;
    JSObject* holder = isForeign(object) ? unproxied(asObject(object)) : nullptr;
    bool isNoReceiver = holder && (holder->type() == ModuleNamespaceObjectType || holder->isGlobalObject() || (holder->mayBePrototype() && (ownerOfPrototype(holder) || peek(holder, names().constructor))));
    return isNoReceiver ? value : newMethod(methodOf(asObject(value)), object);
}

static JSObject* unlessDefinedByJS(JSObject* proxy, JSValue name)
{
    JSValue member = orNone(typeOf(unproxied(proxy))->lookup(name));
    return isForeignMember(member) && as<PyJSMember>(member)->name && !as<PyJSMember>(member)->isStatic ? nullptr : unproxied(proxy);
}
static bool hidesKeys(PyType* type) { return type->has(Sequence) || type->isSubtypeOf(ty().set) || type->isSubtypeOf(ty().bytearray); } // They would make it a mapping.
static bool isUpToHandler(const Request& request, JSValue name, bool isStore)
{
    if (!request.target || isRevoked(request.proxy))
        return true;
    TRY(isStore || (request.name != keyOf(ID(__class__)) && !(request.name == keyOf(ID(__dict__)) && canBeSelf(request.proxy))));
    if (!isForeign(request.target))
        return meansAttribute(request.target, asStr(name), isStore);
    PyType* type = typeOf(request.target);
    return (!type->lookup(name) || (isStore && isForeignMember(type->lookup(name)))) && (isStore ? type->hasDict() && type->tp_setattro == genericSetAttr : type->tp_getattro == genericGetAttr && !(request.name == names().keys && hidesKeys(type)));
}
static JSValue getThroughProxy(JSObject* proxy, JSValue name, Request::Kind kind)
{
    Request request { proxy, unlessDefinedByJS(proxy, name), keyOf(name), kind };
    auto isMissing = [&] { return hasError() ? Failure() : (attributeError("'%.100s' object has no attribute '%U'", proxy, name), setAttributeErrorContext(proxy, name)); };
    if (TRY(willHaveEffects() && checkStack("")) && !isUpToHandler(request, name, false))
        return reboundTo(proxy, TRY(getFor(request, proxy) ?: isMissing()));
    JSValue found = TRY(noted(getProperty(proxy, request.name)));
    if (auto* bound = found.inherits<JSBoundFunction>() ? as<JSBoundFunction>(found) : nullptr; bound && !bound->boundArgsLength() && (!takesThis(bound->targetFunction()) || isType(bound->targetFunction())))
        return bound->targetFunction();
    if (found == request.answer || !found.isUndefined())
        return found == request.answer || !isForeign(identityOf(found)) ? reboundTo(proxy, found) : bindThis(found, proxy);
    return request.error ? restoreError(request.error.take()) : !request.answer && proxy->hasProperty(global(), request.name) ? checked(None) : isMissing();
}
static bool setThroughProxy(JSObject* proxy, JSValue name, JSValue value, Request::Kind kind)
{
    Request request { proxy, value && isDataDescriptor(orNone(typeOf(unproxied(proxy))->lookup(name))) ? unlessDefinedByJS(proxy, name) : unproxied(proxy), keyOf(name), kind };
    if (!isUpToHandler(request, name, true))
        return setFor(request, proxy, value);
    if (JSValue member = request.target ? JSValue() : typeOf(unproxied(proxy))->lookup(name))
        return typeOf(member)->tp_descr_set(member, proxy, value);
    return putProperty(proxy, request.name, name, value) || (!standsForPythonObject(proxy) && !value && errorMatches(ty().KeyError) && attributeError("'%.100s' object has no attribute '%U'", proxy, name));
}

PY_TYPE(js_property, "js.property", PyJSMember, object, MethodDescriptor | ImmutableType | DisallowInstantiation)
SLOT(js_property, tp_descr_get)(PyJSMember* self, JSValue object, JSValue type)
{
    if (self->isStatic && !(object && self->role.prefersInstance))
        object = type ?: typeOf(object);
    JSValue value = self->name ? orNone(TRY(findProperty(self->holder, keyOf(self->name), object, true))) : self->holder;
    return object ? bindThis(value, object) : isPlainFunction(value) ? methodOf(asObject(value)) : value;
}
SLOT(js_property, tp_call)(PyJSMember* self, const Args& args) { return args.size() ? apply(js_property_tp_descr_get(self, args[0], { }), args.dropFirst()) : typeError("unbound method needs an argument"); }
JSValue memberFor(JSValue value) { return !isPlainFunction(value) ? value : descriptorOfForm(value) ?: methodOf(asObject(value)); }
JSValue staticMemberFor(JSValue value, StaticRole role, JSString* name)
{
    auto* member = TRY_OR(return value, name || isPlainFunction(value) ? newMember(TYPE(js_property), asObject(value), name, true) : nullptr);
    return member->role = role, member;
}
bool isStaticField(JSValue member) { return isStaticMember(member) && as<PyJSMember>(member)->name && !orNone(peek(as<PyJSMember>(member)->holder, keyOf(as<PyJSMember>(member)->name))).isCallable(); }
StaticRole roleOf(JSValue member) { return member && isForeignMember(member) ? as<PyJSMember>(member)->role : StaticRole { .isShared = !!member }; }
JSValue methodToDecorate(JSValue function, bool isStatic) { return !isStatic || !isPlainFunction(function) || descriptorOfForm(function) ? memberFor(function) : usesThis(asObject(function)) ? newMember(TYPE(js_method), asObject(function), nullptr, true) : function; }
JSValue assignedValueOf(JSValue member, bool isStatic)
{
    auto* self = TRY_OR(return member, member && isForeignMember(member) ? as<PyJSMember>(member) : nullptr);
    if (isStatic && self->role.isInOverlay)
        return orNone(peek(self->holder, keyOf(self->name)));
    return typeOf(member)->spec == (isStatic || self->role.prefersInstance ? &js_property_spec : &js_method_spec) && !self->name ? self->holder : member;
}
bool isStaticMember(JSValue value) { return isForeignMember(value) && as<PyJSMember>(value)->isStatic; }
JSObject* functionOfForeignMethod(JSValue method)
{
    auto* member = as<PyJSMember>(method);
    if (typeOf(method)->spec == &js_method_spec)
        return member->holder;
    JSValue value = typeOf(method)->spec == &js_property_spec && !member->isStatic ? peek(member->holder, keyOf(member->name)) : JSValue();
    return value && isForeign(value) && value.isCallable() ? asObject(value) : nullptr;
}

void noteOverride(JSValue function, PyType* type, JSString* name)
{
    JSValue old = TRY_VOID(function && isForeign(function) && function.isCallable() && !ty().object->lookup(name) ? lookUpPastJS(type, name) : JSValue());
    if (auto* member = isForeignMember(old) ? as<PyJSMember>(old) : nullptr)
        old = TRY_VOID(overriddenBy(orNone(member->name && member->holder ? peek(member->holder, keyOf(member->name)) : member->holder.get())));
    if (isFunction(old) || isLaidOutAs<PyMethodDecorator>(old) || (!isForeign(old) && typeOf(old)->has(MethodDescriptor)))
        overridden()->set(vm(), function.asCell(), lent(old)), orders()->remove(function.asCell());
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
CONSTANT(js_accessor, __imitates__, ty().property)
SLOT(js_accessor, tp_getattro)(PyJSMember* self, JSValue name)
{
    if (JSValue found = genericGetAttrWithDict(self, name, nullptr, true); found || hasError())
        return found;
    PropertyDescriptor descriptor;
    self->holder->getOwnPropertyDescriptor(global(), keyOf(self->name), descriptor);
    TRY(!hasError());
    auto part = [&](auto get) { return descriptor.isAccessorDescriptor() && (descriptor.*get)().isObject() ? methodOf(asObject((descriptor.*get)())) : None; };
    return getAttr(TRY(call(ty().property, part(&PropertyDescriptor::getter), part(&PropertyDescriptor::setter))), name);
}
MEMBER(js_accessor, __name__, name)
GETTER(js_accessor, __isabstractmethod__)(PyJSMember* self)
{
    JSValue accessor = orNone(peek(self->holder, keyOf(self->name)));
    return pyBool(accessor.isGetterSetter() && std::ranges::any_of(std::array { as<GetterSetter>(accessor)->getter(), as<GetterSetter>(accessor)->setter() }, [](JSObject* part) { return peek(part, keyOf(ID(__isabstractmethod__))) == True; }));
}
JSValue callGetter(JSValue accessor, JSValue object) { return as<GetterSetter>(accessor)->isGetterNull() ? None : bindThis(noted(callJS(as<GetterSetter>(accessor)->getter(), successorOf(object), { })), object); }
JSObject* holderOfMember(JSValue member, bool& isAccessor)
{
    isAccessor = typeOf(member)->spec == &js_accessor_spec;
    JSObject* holder = TRY(isAccessor || (typeOf(member)->spec == &js_property_spec && !as<PyJSMember>(member)->isStatic) ? as<PyJSMember>(member)->holder.get() : nullptr);
    return holder->structure()->typeInfo().overridesGetOwnPropertySlot() || holder->structure()->isCompiledStructure() || !holder->getDirect(vm(), keyOf(as<PyJSMember>(member)->name)) ? nullptr : holder;
}
SLOT(js_accessor, tp_descr_set)(PyJSMember* self, JSValue object, JSValue value)
{
    bool isProxy = hasJSType(object, ProxyObjectType);
    if (!isProxy && (answersItself(object, self->name) || shadows(object, self->name)))
        return setInstanceAttr(asObject(object), self->name, value);
    PropertyDescriptor descriptor;
    self->holder->getOwnPropertyDescriptor(global(), keyOf(self->name), descriptor);
    bool refuses = !value || (descriptor.isAccessorDescriptor() && !descriptor.setter().isObject());
    if (isProxy && (putProperty(asObject(object), keyOf(self->name), self->name, value) || !refuses || !errorMatches(value ? ty().TypeError : ty().KeyError)))
        return !hasError();
    if (refuses)
        return attributeError("property '%U' of '%T' object has no %s", self->name, object, value ? "setter" : "deleter");
    return descriptor.isAccessorDescriptor() ? SUCCEEDS(callJS(descriptor.setter(), successorOf(object), { value })) : putProperty(self->holder, keyOf(self->name), self->name, value, successorOf(object));
}

PY_TYPE(js_forwarder, "js.forwarder", PyJSMember, object, MethodDescriptor | ImmutableType | DisallowInstantiation)
SLOT(js_forwarder, tp_descr_get)(PyJSMember* self, JSValue object, JSValue)
{
    if (object && ownerOfAttributes(object) && self->name != ID(__call__))
        return getThroughProxy(asObject(object), self->name, Request::SpecialMethod);
    if (JSValue found = object && isType(object) && self->name != ID(__call__) ? asType(object)->metatype->lookup(self->name) : JSValue(); found && typeOf(found)->tp_descr_get)
        return typeOf(found)->tp_descr_get(found, asType(object), asType(object)->metatype);
    JSValue found = object && object.isObject() ? TRY(findProperty(asObject(object), keyOf(self->name))) : JSValue();
    return !object ? self : self->name == ID(__call__) && object.isCallable() ? object : found ? bindThis(found, object) : attributeError("'%T' object has no attribute '%U'", object, self->name);
}
SLOT(js_forwarder, tp_call)(PyJSMember* self, const Args& args)
{
    if (auto* get = as<PyWrapperDescriptor>(ty().function->lookup(ID(__get__))); self->name == get->name && args.size() && takesSelf(args[0]))
        return get->def->call(get->wrapped, args[0], args.dropFirst());
    if (PyDict* found = self->name == ID(__dir__) && args.size() == 1 && mayBeForeignClass(args[0]) ? newDict() : nullptr) {
        for (JSValue name : *TRY(toTuple(dir(isType(args[0]) ? asType(args[0]) : asObject(args[0])->getPrototypeDirect()))))
            TRY(found->set(name, None));
        return addForeignNames(args[0], found) ? found->keys() : nullptr;
    }
    if (args.size() && isType(args[0]) && self->name != ID(__call__))
        return applyRequiredSpecial(asType(args[0]), self->name, args.dropFirst());
    JSValue method = TRY(args.size() ? js_forwarder_tp_descr_get(self, args[0], { }) : typeError("unbound method needs an argument"));
    JSValue result = TRY(self->name == ID(__add__) && args.size() == 2 && isExactly(orNone(shownTypeOf(args[0])->lookup(self->name)), ty().wrapper_descriptor) ? call(method, selfForNativeCode(args[1])) : apply(method, args.dropFirst()));
    if (identityOf(result) == NotImplemented && args.size() == 2 && hasJSType(args[1], ProxyObjectType))
        result = call(method, unproxied(asObject(args[1])));
    if (result && (identityOf(result) == NotImplemented || self->name == ID(__buffer__) || isTuple(identityOf(result)) || isBytes(identityOf(result))))
        result = identityOf(result);
    return result == unproxied(asObject(args[0])) && !typeOf(result)->has(UnicodeSubclass | BytesSubclass | LongSubclass) && !isFloat(result) ? args[0] : result;
}

// __init__

static Symbol* successorKey() { return HIDDEN_KEY; }
JSValue successorOf(JSValue object) { return (object.isObject() ? hidden(asObject(object), successorKey()) : JSValue()) ?: object; }
static Symbol* viewKey() { return HIDDEN_KEY; }
bool isViewOfClass(JSObject* object) { return !!hidden(object, viewKey()); }
JSObject* takeObjectToConstruct(VM& vm, JSObject* newTarget)
{
    auto& [object, target] = vm.pythonRuntime->objectToConstruct;
    return object && target == newTarget ? lent(std::exchange(object, nullptr)) : nullptr;
}

PY_TYPE(js_constructor, "js.constructor", PyJSMember, js_method, MethodDescriptor | ImmutableType | DisallowInstantiation)
GETTER(js_constructor, __name__)(JSValue) { return ID(__init__); }
GETTER(js_constructor, __qualname__)(PyJSMember* self) { return format("%U.__init__", asType(self->holder)->qualnameObject()); }
GETTER(js_constructor, __defaults__)(PyJSMember* self) { return call(supportAttr(ID(defaults_of)), self->holder); }
GETTER(js_constructor, __kwdefaults__)(PyJSMember* self) { return call(supportAttr(ID(defaults_of)), self->holder, True); }
GETTER(js_constructor, __closure__)(JSValue) { return None; }
GETTER(js_constructor, __globals__)(JSValue) { return newDict(); }
GETTER(js_constructor, __annotations__)(JSValue) { return newDict(); }
SLOT(js_constructor, tp_repr)(PyJSMember* self) { return format("<constructor of %R>", self->holder); }
SLOT(js_constructor, tp_call)(PyJSMember* self, const Args& args)
{
    if (!args.size() || !args[0].isObject() || !isInstanceOf(args[0], asType(self->holder)))
        return typeError("descriptor '__init__' requires a '%N' object", asType(self->holder));
    JSObject* object = asObject(successorOf(args[0]));
    PyType* type = typeOf(object);
    if (auto& [instantiated, called] = rt().superCall; instantiated == type && called && std::ranges::find(type->order(), JSValue(self->holder)) < std::ranges::find(type->order(), JSValue(firstOf(called))))
        return noneIf(initializeAs(std::exchange(called, nullptr), object, args.dropFirst(), asType(self->holder)));
    if (auto* function = dynamicDowncast<JSFunction>(type->face); function && function->rareData())
        function->rareData()->clear("Python has made the object");
    SetForScope pending(rt().objectToConstruct, std::pair { object, asObject(type->face) });
    SetForScope first(rt().classToConstructIt, asType(self->holder));
    ssize attributeCount = sizeOfInstanceDict(object);
    JSObject* result = asObject(TRY(callJS(self->holder, None, args.dropFirst(), type)));
    if (result == object)
        return None;
    if (isForeign(result) && result->getPrototypeDirect() == prototypeFor(type) && (!isInstanceOf(result, type) || (isForeign(object) && !hasPlainLayout(object))))
        return typeError("%N cannot initialize a '%T' object that exists", asType(self->holder), object);
    object->putDirect(vm(), &successorKey()->uid(), result, dontEnum);
    TRY_OR(return call(supportAttr(ID(replace_in_frames)), object, result), rt().objectToConstruct.first);
    markAsFinalized(object), didAllocate(typeOf(result), result);
    if (isTypedArrayType(result->type()) && result->getPrototypeDirect() == prototypeFor(type))
        result->putDirect(vm(), &viewKey()->uid(), True, dontEnum), type->hidesItems ? as<JSArrayBufferView>(result)->intercept() : void();
    for (JSCell* method : rt().owners.lentMethods.values())
        isMethod(method) && as<PyMethod>(method)->self == object ? void(as<PyMethod>(method)->self = result) : void();
    JSValue forwarder = TRY(call(supportAttr(ID(succeed)), object, result, pyInt(attributeCount)));
    return noneIf(object->type() != PyInstanceType || !isTypeCell(forwarder) || !worksOnAnyObject(asType(forwarder)) || setClass(object, asType(forwarder)));
}

JSObject* constructorIn(JSValue initializer) { return initializer && isExactly(initializer, TYPE(js_constructor)) ? as<PyJSMember>(initializer)->holder.get() : nullptr; }

static PyType* foreignBaseOf(PyType* type)
{
    auto found = std::ranges::find_if(type->order(), isForeign);
    return found == type->order().end() ? nullptr : asType(*found);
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
PY_TYPE(js_Proxy, "js.Proxy", PyInstance, object, BaseType | ImmutableType | DisallowInstantiation)
static JSWeakMap* typesByPrototype() { return WEAK_MAP; }
static JSWeakMap* typesByClass() { return WEAK_MAP; }
static PyType* knownType(JSWeakMap* map, JSCell* key) { return asOrNull<PyType>(map->get(key)); }
PyType* knownClass(JSCell* cell) { return isTypeCell(cell) ? as<PyType>(cell) : knownType(typesByClass(), cell); }
static PyDict* mixins() { return asDict(supportAttr(ID(mixins))); }
bool isMixin(PyType* type) { return type->has(HeapType) ? type->isPartOfSupport || type->isDefinedInJS : !strncmp(type->name(), "js.", 3); }
bool derivesFromObjectOfJS(PyType* type) { return type->involvesJS && (type->isHidden || type->isSubtypeOf(TYPE(js_object))); }
bool standsIn(PyType* base) { return isMixin(base) && !((base->isDefinedInJS || base->isVariant) && base->has(HeapType)); }
JSValue lookUpPastJS(PyType* type, JSString* name)
{
    JSValue found = type->lookup(name);
    for (JSValue item : found && type->involvesJS ? type->order() : Values { }) {
        PyType* base = asType(item);
        if ((found = standsIn(base) ? JSValue() : base->dict()->get(name)) && !keyOfTwin(found))
            return base->spec && std::ranges::any_of(type->order(), [&](PyType* other) { return other->base == base && standsIn(other); }, asType) ? JSValue() : found;
    }
    return found;
}
static bool hasLayoutOfContainer(const JSObject* prototype) { return std::ranges::contains(std::array { ArrayPrototype::info(), MapPrototype::info(), SetPrototype::info() }, prototype->classInfo()); }
bool derivesFromTable(PyType* type) { return type->isSubtypeOf(asType(supportAttr(ID(_Map)))) || type->isSubtypeOf(asType(supportAttr(ID(_Set)))); }
bool isErrorPrototype(JSObject* object) { return object->classInfo() == ErrorPrototype::info() || (object->type() == ObjectType && object->getPrototypeDirect().inherits<ErrorPrototype>()); }

bool canBeFound(JSObject* object, PropertyName name)
{
    SlotOfJS slot;
    return object->getPropertySlot(global(), name, slot);
}

// A class overrides such a method under either name, and `super` leads from one language to the other.

struct PyTwin : PyObject {
    PY_CELL(PyTwin, PyObject)
    PY_FIELDS(JSString*, name, JSValue, key, JSValue, adapter, JSValue, namesake, JSObject*, holder /* if a class has it in place of the namesake */)
};
JSValue namesakeOf(JSValue value) { return value && isLaidOutAs<PyTwin>(value) ? as<PyTwin>(value)->namesake.get() : JSValue(); }
JSValue keyOfTwin(JSValue value) { return value && isLaidOutAs<PyTwin>(value) ? as<PyTwin>(value)->key.get() : JSValue(); }
static Values twinsOf(JSValue key) { return asTuple(*asDict(supportAttr(ID(twins)))->find(key) ?: emptyTuple())->span(); }
static PyTwin* twinOf(JSValue key, JSString* name)
{
    Values twins = twinsOf(key);
    auto found = std::ranges::find(twins, name, [](JSValue twin) { return as<PyTwin>(twin)->name.get(); });
    return found == twins.end() ? nullptr : as<PyTwin>(*found);
}
static bool isLeftOpen(JSValue method) { return isFunction(method) && getOptionalAttr(method, ID(__isabstractmethod__)) == True; }
JSValue definedBy(PyType* type, JSString* name)
{
    JSValue found = standsIn(type) ? JSValue() : type->dict()->get(name);
    return !found || keyOfTwin(found) || isLeftOpen(found) ? namesakeOf(found) : found;
}
JSValue applyTo(JSValue method, JSValue self, const Args& args)
{
    PyType* kind = typeOf(noted(method));
    return kind->has(MethodDescriptor) ? applyWithSelf(method, self, args) : apply(kind->tp_descr_get ? TRY(kind->tp_descr_get(method, self, typeOf(self))) : method, args);
}
static Maybe findIn(Values classes, JSObject* self, PropertyName name, JSString* nameInPython)
{
    for (PyType* base : classes | std::views::transform(asType)) {
        JSObject* prototype = base->jsPrototype;
        if (JSValue value = !prototype ? JSValue() : base->isDefinedInJS ? peek(prototype, name) : prototype->getDirect(vm(), name); value && !isTranslation(value))
            return findProperty(prototype, name, successorOf(self), true);
        if (JSValue found = nameInPython && !base->isDefinedInJS ? definedBy(base, nameInPython) : JSValue())
            return typeOf(found)->tp_descr_get ? TRY(typeOf(found)->tp_descr_get(found, self, typeOf(self))) : found;
    }
    JSValue above = unproxied(self);
    while (JSObject* first = firstOfPython(above))
        above = first->getPrototypeDirect();
    return above.isObject() ? findProperty(asObject(above), name, self) : JSValue();
}
// What JavaScript has above the classes whose methods have led to the twin, or else to the base that stands for JavaScript.
static Maybe methodOfJS(JSObject* self, PropertyName name, JSString* special, JSValue twin = { })
{
    if (JSObject* target = unproxied(self); !target->structure()->typeInfo().involvesPython() || (isForeign(target) && !derivesFromPython(target)))
        return findProperty(self, name);
    Values mro = typeOf(self)->keptOrder();
    JSString* text = name.isSymbol() ? nullptr : intern(strOf(name));
    Values twins = twinsOf(text ?: identifierToJSValue(vm(), Identifier::fromUid(vm(), name.uid())));
    auto isOfEngine = [](PyType* base, JSString* name) { return (standsIn(base) || base->spec) && base->dict()->get(name); };
    bool isShared = text && (text == special || std::ranges::any_of(mro, [&](PyType* base) { return isOfEngine(base, text); }, asType));
    auto end = std::ranges::find_if(mro, [&](PyType* base) { return twin ? base->dict()->get(special) == twin : isOfEngine(base, special); }, asType), first = mro.begin();
    for (auto item = first; end != mro.end() && item != end; ++item) {
        if ((twin && keyOfTwin(asType(*item)->dict()->get(special))) || (isShared && !asType(*item)->isDefinedInJS && definedBy(asType(*item), text)) || std::ranges::any_of(twins, [&](JSString* other) { return other != text && definedBy(asType(*item), other); }, [](JSValue other) { return as<PyTwin>(other)->name.get(); }))
            first = item + 1;
    }
    JSObject* owner = first != mro.begin() ? nullptr : isForeign(self) ? self : overlayOf(self);
    if (JSValue own = owner && (owner->type() == ProxyObjectType || peek(owner, name)) ? TRY(findProperty(owner, name, self)) : JSValue(); own && !isTranslation(own))
        return own;
    if (first == mro.begin() && text && !isForeign(self) && hasInstanceAttr(self, text))
        return namesakeOf(twin) ? instanceDict(self)->find(text) : instanceAttr(self, text);
    return findIn({ first, mro.end() }, self, name, isShared || special == ID(__str__) || isKindOfTable(unproxied(self)) ? nullptr : text);
}
static JSValue callFound(JSValue method, JSObject* self, const Args& args) { return isForeign(method) ? callJS(method, successorOf(self), args) : apply(method, args); }
static JSObject* tableBehind(JSObject* proxy) { return proxy->type() == ProxyObjectType && (isKindOfTable(proxy = unproxied(proxy)) || proxy->type() == PySetType) ? proxy : nullptr; }
static JSValue callFound(JSValue method, JSObject* self, PropertyName name, const Args& args) { return callFound(method, tableBehind(self) && SUCCEEDS(method == TRY(getProperty(tableBehind(self), name))) ? tableBehind(self) : self, args); }
static JSValue invokeTwin(JSObject* self, PropertyName name, JSString* special, const Args& args = { }) { return callFound(orNone(TRY(methodOfJS(self, name, special))), self, name, args); }
JSValue invokeAbove(JSObject* self, PropertyName name, JSObject* prototype, const Args& args)
{
    Values mro = typeOf(self)->keptOrder();
    return callFound(orNone(TRY(findIn({ std::ranges::find(mro, prototype, [](JSValue base) { return asType(base)->jsPrototype.get(); }), mro.end() }, self, name, nullptr))), self, args);
}
static Truth hasKey(JSObject* self, JSValue key)
{
    SetForScope isAsked(rt().objectAskedForKey, JSValue(self));
    JSValue method = TRY(methodOfJS(self, names().has, ID(__contains__)));
    return method || isKindOfTable(unproxied(self)) ? TRY(callFound(orNone(method), self, names().has, { key })).toBoolean(global()) : contains(self, key);
}
static bool hasLedHere(PyTwin* twin, JSObject* generator) // One of next() and send() uses the other.
{
    JSValue step = generator->structure()->typeInfo().involvesPython() && twin->key == ID(next) ? orNone(contextVarValue(supportAttr(ID(steps)))) : None;
    for (JSValue base : isExactTuple(step) && asTuple(step)->size() == 3 && asTuple(step)->at(0) == generator && asTuple(step)->at(1).isString() ? typeOf(generator)->order() : Values { }) {
        if (bool isTwin = asType(base)->dict()->get(twin->name) == twin; isTwin || asType(base)->dict()->get(asStr(asTuple(step)->at(1))) == asTuple(step)->at(2))
            return isTwin;
    }
    return false;
}
static JSValue runTwin(PyTwin* twin, const Args& args, bool isMember = false)
{
    JSObject* self = TRY(args.size() && args[0].isObject() ? asObject(args[0]) : typeError("%U() needs an object", twin->name));
    JSValue found = (twin->key.get().isString() && !self->structure()->typeInfo().involvesPython() ? cachedProperty(self, asStr(twin->key)) : JSValue()) ?: TRY(methodOfJS(self, *toKey(twin->key), twin->name, isMember ? twin : nullptr));
    if (twin->namesake && twin->key == twin->name && found && (twin->holder || (modelOf(found) != found && !isKindOfTable(self))))
        return SetForScope(rt().receiverOfNamesake, JSValue(self)), SetForScope(rt().namesakeToCall, twin->namesake.get()), callFound(found, self, args.dropFirst());
    if (twin->namesake && (!twin->adapter || !isPlainFunction(found) || isTranslation(found) || isKindOfTable(self) || (twin->key != twin->name && typeOf(self)->hidesItems)))
        return applyTo(twin->namesake, self, args.dropFirst());
    if (twin->namesake)
        return applyWithSelf(newMethod(twin->adapter, twin->namesake), bindThis(found, self), args);
    bool isValue = twin->name == ID(__len__);
    if (!found || (!isValue && (isTranslation(found) || !isCallable(found) || hasLedHere(twin, self)))) {
        for (JSValue base : typeOf(self)->keptOrder() | std::views::drop_while([&](JSValue base) { return asType(base)->dict()->get(twin->name) != twin; }) | std::views::drop(1)) {
            if (JSValue next = asType(base)->dict()->get(twin->name))
                return applyTo(next, self, args.dropFirst());
        }
        TRY(found || attributeError("'%T' object has no attribute %R", self, twin->key));
    }
    return twin->adapter ? applyWithSelf(twin->adapter, bindThis(found, self), args) : isValue ? found : callFound(found, self, args.dropFirst());
}
PY_TYPE(js_twin, "js.twin", PyTwin, object, MethodDescriptor | ImmutableType | DisallowInstantiation)
MEMBER(js_twin, __name__, name)
MEMBER(js_twin, __qualname__, name)
SLOT(js_twin, tp_call)(PyTwin* self, const Args& args) { return runTwin(self, args, true); }
USE_SLOT(js_twin, tp_descr_get, js_method_tp_descr_get)
PY_TYPE(js_override, "js.override", PyTwin, js_twin, ImmutableType | DisallowInstantiation)
SLOT(js_override, tp_descr_set)(PyTwin* self, JSValue object, JSValue value) { return object.isObject() ? putProperty(asObject(object), keyOf(self->name), self->name, value) : typeError("%U needs an object", self->name); }
PY_TYPE(js_namesake, "js.namesake", PyTwin, js_twin, MethodDescriptor | ImmutableType | DisallowInstantiation)
CONSTANT(js_namesake, __imitates__, ty().function)
SLOT(js_namesake, tp_getattro)(PyTwin* self, JSValue name) { return genericGetAttrWithDict(self, name, nullptr, true) ?: hasError() ? JSValue() : getAttr(memberFor(orNone(peek(self->holder, keyOf(self->name)))), name); }
static PyTwin* newTwin(JSString* name, JSValue key, JSValue adapter, JSObject* holder = nullptr)
{
    auto* twin = make<PyTwin>(holder ? TYPE(js_namesake) : key == name ? TYPE(js_override) : TYPE(js_twin));
    twin->holder = holder;
    return twin->name = name, twin->key = key, twin->adapter = adapter, twin;
}

static JSValue twinOfNamesake(JSString* name, JSString* key, JSValue namesake, JSObject* holder = nullptr)
{
    PyTwin* twin = newTwin(intern(name), intern(key), unlessNone(asDict(asDict(supportAttr(ID(adapters)))->get(key))->get(name)), holder);
    return twin->namesake = namesake, twin;
}
JSValue twinOfNamesake(JSString* name, JSValue namesake) { return twinOfNamesake(name, name, namesake); }
JSValue bindOwnMethod(JSValue value, JSObject* object, JSValue name)
{
    JSValue namesake = TRY_OR(return bindThis(value, object), isPlainFunction(value) ? namesakeIn(typeOf(object), asStr(name)) : JSValue());
    return newMethod(twinOfNamesake(asStr(name), namesake), object);
}
JSValue implementationOfMock(VM& vm, JSValue function, JSValue thisValue)
{
    bool isBuiltIn = thisValue == vm.pythonRuntime->receiverOfNamesake && hasJSType(function, JSFunctionType) && as<JSFunction>(function)->isHostOrBuiltinFunction() && !function.inherits<JSBoundFunction>();
    return vm.pythonRuntime->receiverOfNamesake = { }, isBuiltIn ? (EntryFromOutside(), formOf(rt().namesakeToCall, nullptr)) : function;
}

static bool isUpToPython(PyType* type, JSString* name, JSValue key = { }) // It does not ask JavaScript, or not for the key.
{
    JSValue found = TRY(type->lookup(name));
    PyType* base = asType(*std::ranges::find_if(type->order(), [&](PyType* base) { return !!base->dict()->get(name); }, asType));
    return keyOfTwin(found) ? key && keyOfTwin(found) != key : !standsIn(base) && !(base->spec && name != ID(__repr__) && derivesFromTable(type));
}
bool isMethodOfJS(JSValue member) { return isForeignMember(member) && typeOf(member) != TYPE(js_forwarder); }
static bool wouldBeHidden(PyType* type, JSString* name)
{
    JSValue found = TRY(isUpToPython(type, name) ? unlessNone(type->lookup(name)) : JSValue());
    return found != ty().object->lookup(name) && !isLeftOpen(found) && (isDunder(view(name)) || !isMethodOfJS(found));
}
// For an object with all the keys, of which it has to own one unless the parent says nothing of its prototypes. What Python has stays, but for the methods that the object overrides.
static PyList* mixinsFor(JSObject* object, PyType* parent, bool mustOwn, bool needsSymbol = false, PyDict* members = nullptr, bool keepsPlace = false /* among several bases */)
{
    PyList* result = newList();
    auto own = [&](JSValue key) {
        JSValue value = !hasLayoutOfContainer(object) && !object->inherits<StringPrototype>() && !object->inherits<DatePrototype>() && (!needsSymbol || key.isSymbol()) ? peek(object, *toKey(key)) : JSValue();
        return value && (isTranslation(value) || (key.isString() && descriptorOfForm(value))) ? JSValue() : value;
    };
    auto has = [&](JSValue key) { return (mustOwn || !firstOfPython(object) ? canBeFound : isFoundBeforePython)(object, *toKey(key)); };
    auto add = [&](PyTwin* model) { model && members->setDefault(model->name, newTwin(model->name, model->key, model->adapter)); };
    for (auto [key, unused] : members && parent != TYPE(js_object) ? *asDict(supportAttr(ID(twins))) : *rt().noCells) {
        JSValue value = TRY_OR(continue, own(key));
        JSString* special = TRY_OR(continue, key != ID(keys) ? specialFor(parent, *toKey(key)) : isLeftOpen(orNone(parent->lookup(ID(__iter__)))) && parent->has(Mapping) ? ID(__iter__) : nullptr);
        bool isBuiltIn = hasJSType(value, JSFunctionType) && as<JSFunction>(value)->isHostOrBuiltinFunction();
        if (special == ID(__len__) ? !value.isGetterSetter() : isBuiltIn && (special == ID(__str__) || special == ID(__repr__)))
            continue;
        JSString* other = key != ID(next) || !canSend(parent, !parent->lookup(ID(__next__))) ? special : special == ID(send) ? ID(__next__) : special == ID(__next__) ? ID(send) : special == ID(asend) ? ID(__anext__) : ID(asend);
        for (JSString* name : { special, other }) {
            if ((isUpToPython(parent, special, key) || isUpToPython(parent, other, key) || (keepsPlace && keyOfTwin(parent->lookup(name)) == key)) && (key == name || !peek(object, keyOf(name))))
                add(twinOf(key, name));
        }
    }
    for (auto [mixin, keys] : *mixins()) {
        PyType* type = asType(mixin);
        if ((mustOwn && std::ranges::none_of(*asTuple(keys), [&](JSValue key) { return !!own(key); })) || !std::ranges::all_of(*asTuple(keys), has) || (needsSymbol && std::ranges::none_of(*asTuple(keys), &JSValue::isSymbol)) || (parent->isSubtypeOf(type) && !keepsPlace)
            || (derivesFromTable(parent) && (type->mp_subscript || type->sq_contains || type->sq_length || type->tp_iter)) || (parent->has(Mapping) && type->tp_iter)
            || (type->mp_subscript && (type->has(Sequence) ? isUpToPython(parent, ID(__getitem__)) : wouldBeHidden(parent, ID(__getitem__)))))
            continue;
        PyDict* rest = newDict();
        bool isWhole = true;
        for (JSValue base : parent == TYPE(js_object) ? Values { } : type->mro->span().first(type->mro->size() - 1)) {
            for (auto [name, value] : *asType(base)->dict())
                !isCallable(value) || isType(value) || (wouldBeHidden(parent, asStr(name)) ? isWhole = false : !!rest->setDefault(name, value));
        }
        if (isWhole && !parent->isSubtypeOf(type))
            result->append(mixin);
        for (JSValue key : isWhole && keepsPlace ? asTuple(keys)->span() : Values { }) {
            for (auto [name, unused] : own(key) ? *rest : *rt().noCells)
                peek(object, keyOf(name)) ? void() : add(twinOf(key, asStr(name)));
        }
        for (auto [name, value] : !isWhole && members && std::ranges::all_of(*asTuple(keys), [&](JSValue key) { return isFoundBeforePython(object, *toKey(key)); }) ? *rest : *rt().noCells) {
            if (keyOfTwin(value))
                add(as<PyTwin>(value));
            else if (!isFunction(value))
                std::ranges::for_each(*asTuple(keys), add, [&](JSValue key) { return twinOf(key, asStr(name)); });
            else if (name != ID(__del__) && !peek(object, keyOf(name)))
                members->setDefault(name, value);
        }
    }
    return result;
}

static std::string_view kindOfPrototype(JSObject* prototype)
{
    for (auto [info, name] : { std::pair { DatePrototype::info(), "Date" }, { RegExpPrototype::info(), "RegExp" }, { ErrorPrototype::info(), "Error" } }) {
        if (prototype->classInfo() == info)
            return name;
    }
    for (ErrorType kind : { ErrorType::TypeError, ErrorType::RangeError, ErrorType::SyntaxError, ErrorType::URIError }) {
        if (isErrorPrototype(prototype) && prototype->realm()->errorStructure(kind)->storedPrototype() == prototype)
            return errorTypeName(kind).characters();
    }
    std::string_view name = prototype->classInfo()->className.characters();
    return name.substr(0, name.find("Prototype"));
}
static PyType* restAbove(JSObject* prototype)
{
    PyType* owner = TRY(ownerOfPrototype(TRY(prototype->getPrototypeDirect().getObject())));
    return owner->follows ? owner : nullptr;
}
static PyList* withoutMixins(Values classes)
{
    PyList* result = newList();
    for (JSValue base : classes)
        standsIn(asType(base)) || result->append(base);
    return result;
}
static PyTuple* spelledOut(PyTuple* bases, PyTuple* inPlaceOfLast = nullptr)
{
    PyType* last = asType(TRY(bases)->span().back());
    TRY_OR(return bases, inPlaceOfLast || last->follows);
    PyList *result = newList(), *several = withoutMixins((inPlaceOfLast ?: last->follows->bases)->span());
    for (JSValue mixin : bases->span().first(bases->size() - 1))
        std::ranges::any_of(several->span(), [&](PyType* base) { return base->isSubtypeOf(asType(mixin)); }, asType) || result->append(mixin);
    return result->extend(several->span()) ? result->toTuple() : nullptr;
}
static PyTuple* basesFor(JSObject* prototype) // The last may stand for several.
{
    PyType* parent = restAbove(prototype) ?: TRY(typeForPrototype(prototype->getPrototypeDirect()));
    JSValue constructor = peek(prototype, names().constructor), model = modelOf(orNone(constructor));
    if (parent == TYPE(js_object) && model != constructor && isExceptionClass(model))
        parent = TRY(typeForPrototype(global()->errorPrototype()));
    PyList* bases = mixinsFor(prototype, parent, true);
    PyDict* builtins = asDict(supportAttr(ID(builtins)));
    JSValue first = builtins->get(newStr(kindOfPrototype(prototype)));
    if ((!first || parent->isSubtypeOf(asType(first))) && model == constructor && hasJSType(constructor, InternalFunctionType) && prototypeOfClass(asObject(constructor)) == prototype)
        first = builtins->get(newStr(as<InternalFunction>(constructor)->name()));
    if (first && !parent->isSubtypeOf(asType(first)) && !std::ranges::contains(bases->span(), first))
        bases->insert(0, first);
    return bases->append(parent), bases->toTuple();
}

static bool isRestricted(JSObject* holder, JSString* name) { return (equalStrings(name, "arguments") || equalStrings(name, "caller")) && holder->isCallable(); }
static bool isAutomatic(JSObject* constructor, PropertyName name)
{
    TRY_OR(return true, name != names().prototype && !hasWindow(constructor, name));
    TRY(name == names().name || name == names().length);
    PropertySlot slot(constructor, PropertySlot::InternalMethodType::VMInquiry, &vm());
    return constructor->methodTable()->getOwnPropertySlot(constructor, global(), name, slot) && (slot.attributes() & PropertyAttribute::ReadOnly);
}
static bool directsCreation(JSString* name, JSValue value) { return name == ID(__slots__) || name == ID(__classcell__) || name == ID(__classdictcell__) || (name == ID(__qualname__) && !(value && value.isString())); }
static bool answersForClass(JSValue value) { return value && value.isObject() && (isForeign(value) ? !value.isCallable() && canBeFound(asObject(value), keyOf(ID(__get__))) : typeOf(value)->tp_descr_get && !isMethod(value) && !isForeignMember(value)); }
static JSObject* notesIn(JSWeakMap* known, JSObject* holder)
{
    if (!known->has(holder))
        known->set(vm(), holder, constructEmptyObject(vm(), global()->nullPrototypeObjectStructure()));
    return asObject(known->get(holder));
}
static JSObject* deletedFrom(JSObject* holder) { return notesIn(WEAK_MAP, holder); } // Attributes by name.
static JSWeakMap* gifts() { return WEAK_MAP; }
bool isGivenByPython(JSObject* face, PropertyName name) { return face && gifts()->has(face) && peek(notesIn(gifts(), face), name); }
static bool hasMemberOfJS(JSObject* prototype, PropertyName name, SlotOfJS slot = { })
{
    JSValue found = TRY(prototype->getPropertySlot(global(), name, slot)) && slot.isAccessor() ? slot.getterSetter() : slot.isValue() ? slot.getPureResult() : JSValue();
    return !descriptorOfForm(found) && !holderOfWindow(found);
}
static JSWeakMap* owners() { return WEAK_MAP; }
JSValue ownerOfMethod(JSValue function) { return function.isObject() ? owners()->get(function.asCell()) : None; }
static PyTuple* keysAsDefined(JSObject* holder) // Functions list some first.
{
    PyTuple* keys = TRY(toTuple(ownKeys(holder, DontEnumPropertiesMode::Include)));
    TRY_OR(return keys, holder->isCallable() && !(isAutomatic(holder, names().name) && isAutomatic(holder, names().length)));
    PyDict* result = newDict();
    for (JSValue key : *keys)
        isValidOffset(holder->getDirectOffset(vm(), keyOf(key))) || result->set(key, None);
    holder->structure()->forEachProperty(vm(), [&](auto& entry) { return entry.key()->isSymbol() || result->set(strOf(entry.key()), None); });
    return result->keys()->toTuple();
}
static PyDict* membersOf(JSObject* prototype, JSObject* face, PyTuple* bases)
{
    PyDict* result = newDict();
    PyDict* twins = newDict();
    mixinsFor(prototype, asType(bases->span().back()), true, false, twins, derivesFromPython(prototype));
    PyType* parent = asType(bases->span().back());
    bool isStatement = face && derivesFromPython(prototype), isPure = isStatement && !parent->isSubtypeOf(TYPE(js_object));
    for (auto [key, adapters] : !hasPlainLayout(prototype) ? *rt().noCells : *asDict(supportAttr(ID(adapters)))) {
        for (auto [name, unused] : isPlainFunction(peek(prototype, keyOf(key))) && !descriptorOfForm(peek(prototype, keyOf(key))) ? *asDict(adapters) : *rt().noCells) {
            if (JSValue namesake = key == name ? namesakeIn(parent, asStr(name)) : !isPure && parent->has(ListSubclass) && parent->lookup(name) == ty().list->lookup(name) && !peek(prototype, keyOf(name)) ? parent->lookup(name) : JSValue())
                twins->setDefault(name, twinOfNamesake(asStr(name), asStr(key), namesake, isPure ? prototype : nullptr));
        }
    }
    auto isTaken = [&](JSString* name) {
        return keyOfTwin(twins->get(name) ?: asType(bases->span().back())->lookup(name)) == name || std::ranges::any_of(bases->span().first(bases->size() - 1), [&](JSValue base) { return hasLayoutOfContainer(prototype) || prototype->inherits<StringPrototype>() ? !!asType(base)->lookup(name) : isDataDescriptor(orNone(asType(base)->lookup(name))); })
            || (name == ID(keys) && std::ranges::any_of(*bases, hidesKeys, asType)) || ((name == ID(get) || name == ID(keys) || name == ID(values)) && !isStatement && asType(bases->span().back())->isSubtypeOf(asType(supportAttr(ID(_Map)))));
    };
    for (JSObject* holder : { prototype, face }) {
        for (JSValue key : tidily(holder ? TRY(keysAsDefined(holder))->span() : Values { })) {
            JSString* name = intern(asStr(key));
            JSValue value = peek(holder, keyOf(name));
            bool isStatic = holder == face, isAccessor = !value || value.isGetterSetter() || value == holder;
            if (isStatement)
                noteOverride(value, parent, name);
            if (face && hasPlainLayout(prototype) && value && isForeign(value) && value.isCallable() && !isClass(asObject(value)) && !owners()->has(value.asCell()) && getCalculatedDisplayName(vm(), asObject(value)) == view(name))
                owners()->set(vm(), value.asCell(), face);
            if (hasWindow(holder, keyOf(name)) || isTaken(name) || (name == ID(__init__) && face && hasConstructor(face)) || (value && isTranslation(value)) || isRestricted(holder, name) || (!isStatement && directsCreation(name, value)) || (isStatic && isGivenByPython(face, keyOf(name)) ? isAutomatic(face, keyOf(name)) : isStatic ? isAutomatic(face, keyOf(name)) || (isPure ? !!peek(prototype, keyOf(name)) || (isFoundBeforePython(prototype, keyOf(name)) && !descriptorOfForm(findBeforePython(prototype, keyOf(name))) && (isPlainFunction(value) || (!isDunder(view(name)) && !answersForClass(value) && parent->metatype == ty().type))) : isStatement ? peek(prototype, keyOf(name)) || hasMemberOfJS(prototype, keyOf(name)) : canBeFound(prototype, keyOf(name))) || (!isAccessor && !isForeign(value) && std::ranges::any_of(*bases, [&](PyType* base) { return !!originOf(base, name, value); }, asType)) || (!isAccessor && isForeign(value) && value.isCallable() && std::ranges::any_of(*bases, [&](PyType* base) { return !isForeign(base->lookup(name) ?: value) && isForInstances(base, name); }, asType) && !isClass(asObject(value)) && !descriptorOfForm(value)) : name == ID(constructor) || isErrorPrototype(holder)))
                continue;
            bool isForPython = !isAccessor && (isForeign(value) ? !value.isCallable() && (isDunder(view(name)) || (isStatic && isStatement && answersForClass(value))) : isDunder(view(name)) || (isStatic && (typeOf(value)->tp_descr_get || typeOf(value)->tp_descr_set)));
            JSValue member = TRY(result->setDefault(name, descriptorOfForm(value) ?: isForPython ? value : newMember(isAccessor && !isStatic ? TYPE(js_accessor) : TYPE(js_property), holder, name, isStatic)));
            if (isForeignMember(member) && as<PyJSMember>(member)->holder == holder)
                as<PyJSMember>(member)->role.isShared = isStatic ? isGivenByPython(face, keyOf(name)) || (isStatement && roleOf(parent->lookup(name)).isShared) : isAccessor;
        }
    }
    return result->merge(twins, PyDict::Merge::KeepExisting), result;
}

static void didChangePrototype(JSObject*);
static void watchMembers(JSObject*);
static void lookAgainAt(JSObject* object)
{
    if (isTypeCell(object) || !rt().changedClasses.containsIf([&](auto& changed) { return changed.get() == object; }))
        rt().changedClasses.constructAndAppend(vm(), object), rt().requestPendingWork();
}
static void markStale(PyType* type) { type && type->mirroredNames && !std::exchange(type->isStale, true) ? lookAgainAt(type->cell()) : void(); }
static JSString* asName(JSString* name)
{
    String text = view(name).toString();
    return text.containsOnlyASCII() && !text.contains('\0') ? name : newStr(makeStringByReplacingAll(replaceUnpairedSurrogatesWithReplacementCharacter(WTF::move(text)), '\0', 0xfffd));
}
static JSString* otherNameOf(PyType* type)
{
    JSValue given = TRY(type->face != type && isAutomatic(asObject(type->face), names().name) ? peek(asObject(type->face), names().name) : JSValue());
    return given.isString() && !equalStrings(asName(asStr(given)), asStr(type->nameObject())) ? asName(asStr(given)) : nullptr;
}
bool publishName(PyType* type) { return !otherNameOf(type) || define(asObject(type->face), names().name, asStr(type->nameObject()), PropertyAttribute::ReadOnly | PropertyAttribute::DontEnum); }
static unsigned attributesFor(JSObject* holder, PropertyName, unsigned usual);
static bool isNameOrLength(JSString* name) { return keyOf(name) == names().name || keyOf(name) == names().length; }
static bool setWindow(PyType* type, JSObject* holder, JSString* name, bool isWanted, unsigned attributes)
{
    TRY_OR(return true, isWanted != hasWindow(holder, keyOf(name)));
    SetForScope isChanging(rt().classChangedByPython, type);
    SetForScope staysAsItIs(type->isStale, true);
    if (!isWanted)
        return JSCell::deleteProperty(holder, global(), keyOf(name)), !hasError();
    PropertyDescriptor descriptor;
    descriptor.setDescriptor(newWindow(holder, name), attributes | PropertyAttribute::Accessor);
    return holder->methodTable()->defineOwnProperty(holder, global(), keyOf(name), descriptor, false), !hasError();
}
static bool uncoverIn(PyType* type, JSString* name) // What JavaScript would find before it asks Python.
{
    JSObject *face = asObject(type->face), *above = face;
    PropertyName key = keyOf(name);
    if (JSValue own = type->dict()->get(name); type->isSubtypeOf(TYPE(js_object)) && !peek(type->jsPrototype, key)) // The instances may not ask at all.
        TRY(setWindow(type, type->jsPrototype, name, roleOf(own).isShared && !keyOfTwin(own) && (peek(face, key) ? !isAutomatic(face, key) : !view(name).startsWith('_')), dontEnum));
    bool isSpecial = isNameOrLength(name), isOwn = !!peek(face, key);
    if (isOwn && !(isSpecial && isAutomatic(face, key)))
        return true;
    while ((above = above->getPrototypeDirect().getObject()) && !belongsToPython(above) && !peekAtAnything(above, key)) { }
    JSValue member = isSpecial ? type->findInMRO(name) : type->dict()->get(name);
    bool isCovered = !isSpecial ? member && !keyOfTwin(member) && (isGivenByPython(face, key) || (!isForeignMember(member) && !peek(type->jsPrototype, key) && (!view(name).startsWith('_') || (above && !belongsToPython(above)))))
        : (member && roleOf(member).isShared && !isSurelyForInstances(member)) || isDataDescriptor(orNone(type->metatype->lookup(name))) || (!isOwn && (hasWindow(face, key) || isGivenByPython(face, key) || peek(deletedFrom(face), key)));
    return setWindow(type, face, name, isCovered, isCovered ? attributesFor(face, key, isSpecial || !isListed(face, name, member) ? dontEnum : 0) : 0);
}
static bool hasFaceBelowPython(PyType* type) { return type->isDefinedInJS && type->face != type && derivesFromPython(type->face); }
bool uncover(PyType* type, JSString* name)
{
    TRY(!hasFaceBelowPython(type) || uncoverIn(type, name));
    for (PyType* subclass : (isNameOrLength(name) ? type : ty().NoneType)->liveSubclasses())
        TRY(checkStack("") && uncover(subclass, name));
    return true;
}
static bool uncoverAll(PyType* type)
{
    TRY_OR(return true, hasFaceBelowPython(type));
    for (JSValue name : type->dict()->keys()->span())
        TRY(!name.isString() || uncoverIn(type, asString(name)));
    return uncover(type, ID(name)) && uncover(type, ID(length));
}
static bool refresh(PyType* type)
{
    PoolScope scope;
    type->isStale = false, type->waitsToRunCode &= rt().isFindingType;
    JSObject* face = type->face == type ? nullptr : asObject(type->face);
    if (JSObject* prototype = face ? prototypeOfClass(face) : nullptr; prototype && prototype != type->jsPrototype) {
        didChangePrototype(type->jsPrototype), didChangePrototype(prototype);
        typesByPrototype()->remove(type->jsPrototype), typesByPrototype()->set(vm(), type->jsPrototype = prototype, type->cell());
        watchMembers(prototype);
        type->modified(), type->structureIfMade = type->structureWithDict = type->structureOfStandIns = nullptr;
    }
    if (JSString* name = otherNameOf(type))
        TRY(setName(type, type->qualname = name));
    PyTuple* bases = TRY(spelledOut(basesFor(type->jsPrototype)));
    bool hasOtherBases = !std::ranges::equal(*bases, *type->bases);
    TRY(!hasOtherBases || rt().isFindingType || (++rt().epochOfPrototypes && (ty().type->tp_setattro(type, ID(__bases__), bases) || swallow(ty().TypeError))));
    PyDict* members = TRY(membersOf(type->jsPrototype, face, restAbove(type->jsPrototype) ? TRY(basesFor(type->jsPrototype)) : type->bases));
    for (JSValue name : type->mirroredNames.exchange(members->keys())->span())
        TRY(members->get(asStr(name)) || (type == rt().classChangedByPython && name == rt().nameThatKeepsPlace) || (type->dict()->pop(name) && (updateSlot(type, name), uncover(type, asStr(name)))));
    for (auto [name, member] : *members) {
        JSValue old = type->dict()->get(asStr(name));
        bool isSame = old == member || (keyOfTwin(old) && keyOfTwin(old) == keyOfTwin(member)) || (old && isForeignMember(old) && typeOf(old) == typeOf(member) && as<PyJSMember>(old)->holder == as<PyJSMember>(member)->holder && roleOf(old).isShared == roleOf(member).isShared);
        TRY(isSame || (type->dict()->set(name, member) && (updateSlot(type, name), true)));
    }
    TRY(uncoverAll(type));
    ++rt().abcInvalidationCount;
    if (type->has(IsAbstract) && !rt().isOnlyLooking && !rt().classChangedByPython)
        TRY(!!call(importAttr(ID(abc), ID(update_abstractmethods)), type));
    for (PyType* subclass : type->liveSubclasses())
        TRY(!subclass->isDefinedInJS || (checkStack("") && refresh(subclass)));
    return rt().isFindingType && (hasOtherBases || type->has(IsAbstract)) && !std::exchange(type->waitsToRunCode, true) ? lookAgainAt(type->cell()) : void(), true;
}

struct Adoption {
    JSObject* prototype;
    JSObject* face;
    PyTuple* bases;
    PyDict* members;
    JSValue name;
    PyType* type { nullptr };
    PyDict* stated { nullptr };
};
template<typename T> static JSObject* allocateTable(PyType* type) { return didAllocate<JSObject>(type, T::create(vm(), InternalFunction::createSubclassStructure(global(), asObject(lent(JSValue(type))), std::same_as<T, JSMap> ? global()->mapStructure() : global()->setStructure()))); }
static JSObject* allocateObject(PyType* type) { return didAllocate<JSObject>(type, constructEmptyObject(global(), prototypeFor(type))); }
static void watchMembers(JSObject* holder)
{
    holder->didBecomePrototype(vm());
#if ENABLE(AOT)
    AOT::startReportingReplacements(vm(), holder);
#endif
    TRY_VOID(holder->type() == FinalObjectType || isCompiledCalleeType(holder->type()) || codeOf(holder));
    DeferredStructureTransitionWatchpointFire deferred(vm(), holder->structure());
    holder->setStructure(vm(), Structure::changeGlobalProxyTargetTransition(vm(), holder->structure(), holder->realm(), deferred)); // No cache for stores knows it.
}
static void adopt(PyType* type, JSObject* prototype, JSObject* face)
{
    type->isDefinedInJS = type->involvesJS = true;
    watchMembers(prototype);
    typesByPrototype()->set(vm(), type->jsPrototype = prototype, type->cell());
    TRY_VOID(face);
    watchMembers(face);
    typesByClass()->set(vm(), type->face = face, type->cell());
    vm().writeBarrier(type);
}
static bool areSeveral(PyTuple* bases) { return withoutMixins(bases->span())->size() > 1; }
static PyType* parentAmong(PyTuple* bases) { return areSeveral(bases) ? ty().object : asType(bases->span().back()); } // Until their order is known.
void findRestsOfOrder(PyType* type)
{
    type->rests = nullptr;
    TRY_VOID(type->involvesJS && !type->follows);
    PoolScope poolScope;
    ErrorSaver saver;
    auto hasSuper = [](PyType* home) { return home->isDefinedInJS && home->face != home && derivesFromPython(home->jsPrototype); };
    auto followsParent = [](PyType* home, Values after) { return !areSeveral(home->bases) && std::ranges::equal(withoutMixins(after)->span(), withoutMixins(parentAmong(home->bases)->order())->span()); };
    auto newRest = [](PyType* home, Values classes) -> PyType* {
        PyList* needed = newList();
        for (JSValue base : classes)
            base == home || (standsIn(asType(base)) && std::ranges::none_of(classes, [&](PyType* heir) { return !standsIn(heir) && heir != home && heir->isSubtypeOf(asType(base)); }, asType)) || needed->append(base);
        return needed->size() ? newRestOfOrder(home, needed->toTuple()) ?: (clearError(), nullptr) : nullptr;
    };
    Values order = type->order();
    bool addsToParent = order[0] == type && followsParent(type, order.subspan(1));
    if (PyDict* known = addsToParent ? parentAmong(type->bases)->rests : nullptr)
        type->rests = known->copy();
    for (size_t i = 0; i < (addsToParent ? 1 : order.size()); ++i) {
        PyType* home = asType(order[i]);
        TRY_OR(continue, hasSuper(home));
        PyType* rest = followsParent(home, order.subspan(i + 1)) ? nullptr : newRest(home, order.subspan(i + 1));
        if (rest)
            (type->rests = type->rests ?: newDict())->set(idOf(home), rest);
        if (followOrder(asObject(home->face), home); rest || parentAmong(home->bases)->isDefinedInJS)
            followOrder(home->jsPrototype, home);
    }
    PyType* own = !addsToParent && hasSuper(type) ? newRest(type, order) : nullptr;
    TRY_VOID(type->isDefinedInJS && type->face != type);
    PyType* parent = TRY_VOID(own ?: restAbove(type->jsPrototype) ? parentAmong(type->bases) : nullptr);
    for (auto [home, above] : { std::pair { type->jsPrototype.get(), prototypeFor(parent) }, { asObject(type->face), asObject(lent(JSValue(parent))) } })
        SetForScope(rt().objectAskedByPython, JSValue(home)), home->setPrototypeDirect(vm(), above);
}
PyType* restAfter(PyType* home, PyType* type, bool evenIfParentWillDo)
{
    for (PyType* known : { type, TRY(type->isSubtypeOf(home) ? home : nullptr) }) {
        if (JSValue rest = known->rests ? *known->rests->find(idOf(home)) : JSValue())
            return asType(rest);
    }
    PyType* parent = parentAmong(home->bases);
    PyType* rest = TRY(evenIfParentWillDo || parent->isDefinedInJS ? newRestOfOrder(home, tupleOf(parent)) ?: (clearError(), nullptr) : nullptr);
    return (home->rests = home->rests ?: newDict())->set(idOf(home), rest), rest;
}
PyType* metatypeFor(JSObject* holder, JSValue heir)
{
    PyType* type = !isTypeCell(holder) || !heir.isObject() ? nullptr : knownClass(heir.asCell());
    return type && type->isSubtypeOf(asType(holder)) ? type->metatype : typeOf(holder);
}
bool adoptClass(PyType* type)
{
    Adoption* adoption = rt().adoption && !rt().adoption->type ? rt().adoption : nullptr;
    bool keepsBases = adoption && std::ranges::equal(*adoption->bases, *type->bases);
    if (keepsBases || (adoption && adoption->face && (type->qualname == (adoption->members->get(ID(__qualname__)) ?: adoption->name) || equalStrings(asStr(type->nameObject()), asStr(adoption->name))))) {
        if (SetForScope isAsked(rt().objectAskedByPython, JSValue(adoption->prototype)); !keepsBases || (adoption->face && derivesFromPython(adoption->prototype) && areSeveral(type->bases))) // The metaclass knows better.
            TRY(adoption->prototype->setPrototype(vm(), global(), prototypeFor(parentAmong(type->bases)), true) && adoption->face->setPrototype(vm(), global(), lent(JSValue(parentAmong(type->bases))), true));
        stopCounting(adoption->type = type), adopt(type, adoption->prototype, adoption->face);
        type->mirroredNames = adoption->members->keys();
        if (const ClassInfo* info = adoption->prototype->classInfo(); info == MapPrototype::info() || info == SetPrototype::info())
            type->layout.allocate = info == MapPrototype::info() ? allocateTable<JSMap> : allocateTable<JSSet>;
        if (type->bases->at(0) == supportAttr(ID(_Buffer)) && type->isSubtypeOf(ty().bytearray))
            type->shownAs = ty().bytearray;
    }
    if (type->layout.allocate == allocateObject && (!isMixin(type) || (type->isDefinedInJS && derivesFromPython(type->jsPrototype))))
        type->layout.allocate = PyInstance::allocateDefault;
    return true;
}

static bool readsDicts(PyType* metatype) { return std::ranges::any_of(metatype->order(), [](PyType* base) { return !base->slotsFollowDict && base->has(TypeSubclass) && base != ty().type; }, asType); }
static bool isTakenOver(PyType* metatype, JSObject* face, JSValue name)
{
    JSValue value = TRY(!isAutomatic(face, keyOf(name)) && derivesFromPython(face) ? peek(face, keyOf(name)) : JSValue());
    return isDataDescriptor(orNone(metatype->lookup(name))) || name == ID(__classcell__) || name == ID(__classdictcell__) || name == ID(__annotate_func__) || (!value.isGetterSetter() && !isPlainFunction(value) && readsDicts(metatype));
}
bool publishMembers(PyType* type)
{
    Adoption* adoption = TRY_OR(return true, rt().adoption && rt().adoption->type == type && rt().adoption->stated ? rt().adoption : nullptr);
    PyDict* left = TRY(type->dict()->copy());
    type->mirroredNames = nullptr, type->isStale = type->waitsToRunCode = false;
    for (SetForScope isChanging(rt().classChangedByPython, type); JSValue name : adoption->stated->keys()->span()) {
        if (isTakenOver(type->metatype, adoption->face, name))
            TRY(adoption->stated->remove(name) && adoption->members->remove(name) && putProperty(adoption->face, keyOf(name), name, { }));
    }
    TRY(publishName(type) && (type->mirroredNames = adoption->members->keys()) && refresh(type));
    for (auto [name, stated] : *adoption->stated) {
        if (JSValue value = left->get(asStr(name)); (value != stated || (answersForClass(value) && value == peek(adoption->face, keyOf(name)))) && !directsCreation(asStr(name), { }))
            TRY(setMember(type, asStr(name), value));
    }
    for (auto [name, value] : *left) {
        if (name.isString() && !isDunder(view(asStr(name))) && !adoption->stated->get(asStr(name)) && (isFoundBeforePython(adoption->face, keyOf(name)) || isFoundBeforePython(adoption->prototype, keyOf(name))))
            TRY(setMember(type, asStr(name), value));
    }
    TRY(left->merge(type->dict(), PyDict::Merge::KeepExisting));
    return type->dict()->clear(), type->dict()->merge(left, PyDict::Merge::Override) && (type->modified(), true); // Until the metaclass is done.
}

static JSWeakMap* refusedClasses() { return WEAK_MAP; }
static bool needsSettingUp(JSValue name, JSValue member, JSObject* face)
{
    if (((answersForClass(member) || name == ID(__new__) || name == ID(__init_subclass__) || name == ID(__class_getitem__)) && derivesFromPython(face)) || isTakenOver(ty().type, face, name))
        return true;
    JSValue value = isStaticMember(member) && as<PyJSMember>(member)->name ? orNone(peek(as<PyJSMember>(member)->holder, keyOf(as<PyJSMember>(member)->name))) : member;
    return value.isObject() && (isForeign(value) ? !value.isCallable() && canBeFound(asObject(value), keyOf(ID(__set_name__))) : typeOf(value)->lookup(ID(__set_name__)) && !isExactly(value, ty().property));
}
static bool needSettingUp(PyDict* members, JSObject* face) { return std::ranges::any_of(members->keys()->span(), [&](JSValue name) { return needsSettingUp(name, members->get(asStr(name)), face); }); }
static bool hasHooks(PyTuple* bases, PyDict* members, JSObject* face)
{
    return std::ranges::any_of(*bases, [](PyType* base) { return base->metatype != ty().type || base->lookup(ID(__init_subclass__)) != ty().object->lookup(ID(__init_subclass__)); }, asType)
        || needSettingUp(members, face) || std::ranges::any_of(members->keys()->span(), [](JSValue name) { return directsCreation(asStr(name), { }); });
}
static PyType* makeType(JSObject* prototype, JSObject* face, PyType* known)
{
    TRY(checkStack(""));
    if (JSValue given = face ? face->getPrototypeDirect() : None; standsForBase(given) && prototype->getPrototypeDirect().isObject())
        TRY(define(face, keyOf(ID(__orig_bases__)), tupleOf(given), dontEnum) && face->setPrototype(vm(), global(), lent(JSValue(TRY(typeForPrototype(prototype->getPrototypeDirect())))), true));
    PyTuple* bases = TRY(basesFor(prototype));
    PyType* parent = asType(bases->span().back());
    if (rt().adoption && rt().adoption->prototype == prototype)
        return firstOf(parent);
    PyDict* members = TRY(membersOf(prototype, face, bases));
    JSValue given = face ? orNone(peek(face, keyOf(ID(__orig_bases__)))) : None;
    PyTuple* several = isExactTuple(given) && asTuple(given)->size() == 1 ? knownBasesBehind(asTuple(given)->at(0)) : nullptr;
    bases = TRY(spelledOut(bases, several && several->at(0) == parent ? several : nullptr));
    parent = firstOf(parent);
    if (PyType* made = face ? knownType(typesByClass(), face) : nullptr; made && made->jsPrototype == prototype)
        return made;
    if (face && !parent->has(BaseType) && isForeign(face->getPrototypeDirect()))
        return refusedClasses()->set(vm(), face, True), known ?: makeType(prototype, nullptr, nullptr);
    if (face && rt().isFindingType && (!parent->has(BaseType) || hasHooks(bases, members, face))) { // It is no class until they can run.
        if (!refusedClasses()->has(face))
            lookAgainAt(face);
        return known ?: makeType(prototype, nullptr, nullptr);
    }
    didChangePrototype(prototype), ++rt().epochOfPrototypes;
    for (PyType* subclass : (known ?: ty().NoneType)->liveSubclasses())
        markStale(subclass);
    JSValue constructor = face ?: peek(prototype, names().constructor), tag = peek(prototype, names().toStringTagSymbol);
    JSValue name = constructor && isForeign(constructor) && constructor.isCallable() ? newStr(getCalculatedDisplayName(vm(), asObject(constructor))) : tag && tag.isString() ? tag : parent->nameObject();
    if (JSValue given = face ? peek(face, names().name) : JSValue(); given && given.isString() && (!asStr(name)->length() || isAutomatic(face, names().name)))
        name = given;
    Adoption adoption { prototype, face, bases, members, name = asName(asStr(name)) };
    SetForScope current(rt().adoption, &adoption);
    if (!face)
        return newHiddenType(name, bases, members->copy());
    PyType* metatype = TRY(calculateMetaclass(ty().type, bases));
    JSValue dict = TRY(callMethod(metatype, ID(__prepare__), name, bases));
    // A metaclass expects what a class statement assigns.
    adoption.stated = metatype != ty().type || needSettingUp(members, face) ? newDict() : nullptr;
    for (auto [key, member] : *members) {
        bool isLive = adoption.stated && typeOf(member)->spec == &js_property_spec;
        JSValue value = !isLive ? member : TRY(isStaticMember(member) ? asStaticMember(getProperty(face, keyOf(key))) : js_property_tp_descr_get(as<PyJSMember>(member), { }, { }));
        TRY(setItem(dict, key, value) && (!adoption.stated || adoption.stated->set(key, value)));
    }
    TRY((members->get(ID(__module__)) || setItem(dict, ID(__module__), ID(js))) && (members->get(ID(__qualname__)) || setItem(dict, ID(__qualname__), name)));
    JSValue above = face->getPrototypeDirect();
    bool isInitializedByBase = (initializesNothing(face) && (above.inherits<FunctionPrototype>() || (above == parent && !makesPrimitives(asObject(above))))) || hasLayoutOfContainer(prototype) || face->inherits<ErrorConstructor>() || face->inherits<NativeErrorConstructorBase>();
    TRY(isInitializedByBase || setItem(dict, ID(__init__), newMember(TYPE(js_constructor), face)));
    if (call(metatype, name, bases, dict) && adoption.type)
        return (adoption.stated || restAbove(prototype) ? publishName(adoption.type) && refresh(adoption.type) : uncoverAll(adoption.type)) ? adoption.type : nullptr;
    if (!adoption.type || !adoption.type->has(Ready))
        refusedClasses()->set(vm(), face, True), typesByPrototype()->remove(prototype), typesByClass()->remove(face), std::ranges::fill(rt().foreign.classes, std::pair<JSCell*, PyType*> { });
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
    JSObject* face = constructor && mayBeForeignClass(constructor) && !wrappedBy(constructor) && isClass(asObject(constructor)) && prototypeOfClass(asObject(constructor)) == prototype ? asObject(constructor) : candidate;
    return known && !face ? known : makeType(prototype, face, known);
}
static bool canBeMirrored(JSValue prototype) { return isForeign(prototype) && !hasJSType(prototype, ProxyObjectType) && (!prototype.isCallable() || prototype.inherits<FunctionPrototype>()); }
static PyType* remembered(PyType* type, JSValue key, const auto& create)
{
    JSValue known = TRY((type->variants = type->variants ?: newDict())->find(key));
    return asType(known ?: TRY(type->variants->setDefault(key, TRY(create()))));
}
static PyType* typeOfProxies(PyType* type, PyType* common = TYPE(js_object), PyType* container = nullptr)
{
    PyDict* dict = newDict();
    for (JSValue base : type->order()) {
        for (auto [name, value] : *asType(base)->dict()) {
            bool isSpecial = base == ty().object ? name == ID(__class__) || (common == TYPE(js_Proxy) && (name == ID(__repr__) || name == ID(__dir__) || name == ID(__sizeof__))) : name.isString() && isDunder(view(asStr(name))) && (isNone(value) || (isForeign(value) ? value.isCallable() : isCallable(value) || (typeOf(value)->tp_descr_get && asType(base)->has(HeapType) && !isExactly(value, ty().getset_descriptor))));
            if (isSpecial && !(container && name != ID(__sizeof__) && type->lookup(name) == shown(container)->dict()->get(asStr(name))) && !std::ranges::contains(std::array { ID(__new__), ID(__init__), ID(__del__), ID(__getattribute__), ID(__getattr__), ID(__setattr__), ID(__delattr__), ID(__dict__), ID(__slots__), ID(__qualname__), ID(__classcell__), ID(__classdictcell__) }, asStr(name)))
                dict->setDefault(name, isNone(value) ? None : newMember(TYPE(js_forwarder), nullptr, asStr(name)));
        }
    }
    for (JSString* name : { ID(__doc__), ID(__module__), ID(__reduce_ex__) })
        dict->set(name, newMember(TYPE(js_forwarder), nullptr, name));
    if (common == TYPE(js_Proxy))
        dict->set(ID(__slots__), emptyTuple()), dict->set(ID(__getattribute__), common->lookup(ID(__getattribute__)));
    else if (type->has(TypeSubclass))
        dict->set(ID(__mro_entries__), supportAttr(ID(class_behind)));
    PyType* result = TRY(remembered(type, tupleOf(container ?: common, dict->keys()->toTuple()), [&] { return newHiddenType(newStr(type->name()), container ? tupleOf(container, common) : tupleOf(common), dict); }));
    for (auto [slot, name] : { std::pair { SlotID::sq_item, ID(__getitem__) }, { SlotID::mp_subscript, ID(__getitem__) }, { SlotID::sq_ass_item, ID(__setitem__) } })
        result->slot(slot) = common != TYPE(js_Proxy) ? result->slot(slot) : !type->slot(slot) ? nullptr : container && !dict->get(name) && !dict->get(ID(__delitem__)) ? container->slot(slot) : result->slot(slot);
    return result->flags |= type->flags & (Sequence | Mapping), result;
}
PyType* typeForPrototype(JSValue value)
{
    if (!canBeMirrored(value) || value.inherits<ObjectPrototype>())
        return value.isObject() && !isForeign(value) && !isExactAnyDict(value) ? typeOfProxies(typeOf(value)) : TYPE(js_object);
    return firstOf(TRY_OR(return typeForPrototype(asObject(value), nullptr), ownerOfPrototype(asObject(value))));
}

// In the middle of something.
struct Inquiry : GoingByResults {
    ~Inquiry() { postponeError(rt().asynchronousError); }
    DeferGC deferGC { vm() };
    SuspendExceptionScope suspendException { vm() };
    SetForScope<Runtime::Attempt> noAttempt { rt().attempt, Runtime::Attempt::None, rt().attempt == Runtime::Attempt::Running ? Runtime::Attempt::ChangedStructure : rt().attempt };
    SetForScope<bool> runsNoCode { rt().isOnlyLooking, true }, isBusy { rt().isFindingType, true };
    PoolScope poolScope;
};

static JSObject* prototypeToMirror(JSObject* function)
{
    JSObject* prototype = TRY(isClass(function) && !wrappedBy(function) ? prototypeOfClass(function) : nullptr);
    return canBeMirrored(prototype) && !ownerOfPrototype(prototype) ? prototype : nullptr;
}
PyType* typeBehind(JSCell* cell)
{
    auto& entry = rt().foreign.classes[(std::bit_cast<uintptr_t>(cell) >> 4) % std::size(rt().foreign.classes)];
    if (pool.cells && entry.first == cell)
        return entry.second;
    TRY_KEEPING(rt().seesJavaScript && !isCompilationThread());
    if (JSObject* target = cell->type() == ProxyObjectType ? unproxied(asObject(cell)) : nullptr)
        return isType(target) ? asType(target) : nullptr;
    TRY(!isSurelyNoClass(cell));
    PyType* type = knownType(typesByClass(), cell);
    JSObject* prototype = type || !isClass(asObject(cell)) ? nullptr : wrappedBy(cell) ? prototypeFor(asType(wrappedBy(cell))) : prototypeOfClass(asObject(cell));
    if (prototype && !(type = wrappedBy(cell) ? asType(wrappedBy(cell)) : ownerOfPrototype(prototype)) && canBeMirrored(prototype))
        type = (Inquiry(), typeForPrototype(prototype, asObject(cell)));
    if (type && type->face == cell)
        return (entry = { cell, type }).second;
    JSWeakMap* aliases = WEAK_MAP; // What has been a class stays one.
    if (DeferGC deferGC(vm()); type && type->jsPrototype == prototype && !(type->isDefinedInJS && type->face == type) && knownType(aliases, cell) != type)
        aliases->set(vm(), cell, type->cell());
    return knownType(aliases, cell);
}

bool watchPrototypesOf(JSObject* object)
{
    rt().guarantorOfBoundary = TYPE(js_forwarder);
    while (TRY(object->structure()->hasMonoProto() && object->type() != ProxyObjectType && object->type() != GlobalProxyType) && (object = object->getPrototypeDirect().getObject())) {
        unsigned& state = rt().watchedPrototypes.add(object, 0).iterator->value;
        TRY((state < 16 || (ASSERT_ENABLED && Options::stressPythonLifetimes())) && object->mayBePrototype() && isForeign(object) && !object->structure()->typeInfo().overridesGetPrototype());
        state |= 1;
    }
    return true;
}
static void didChangePrototype(JSObject* object)
{
    if (auto found = rt().watchedPrototypes.find(object); found != rt().watchedPrototypes.end() && (found->value & 1))
        ++found->value, invalidateAttributeCaches(rt().guarantorOfBoundary, { });
}
void didChangeClass(VM& vm, JSObject* object, std::span<UniquedStringImpl* const> names)
{
    TRY_VOID(vm.pythonRuntime->seesJavaScript && ++rt().epochOfPrototypes && isForeign(object));
    didChangePrototype(object);
    markStale(knownType(typesByPrototype(), object)), markStale(knownType(typesByClass(), object));
    if (!rt().changedClasses.isEmpty() && !rt().isFindingType && std::ranges::any_of(names, [](auto* name) { return isDunder(*name) || name == atomOf(ID(append)) || name == atomOf(ID(insert)); }))
        Inquiry(), noticeChangesOfClasses(); // Operators look at the slots.
}
bool watchesMembers(VM& vm, const JSObject* holder) { return vm.pythonRuntime && vm.pythonRuntime->seesJavaScript && (typesByClass()->has(const_cast<JSObject*>(holder)) || typesByPrototype()->has(const_cast<JSObject*>(holder))); }
bool didReplaceMember(VM& vm, JSObject* holder, PropertyName name, JSValue old, JSValue value)
{
    TRY_KEEPING(!name.isPrivateName() && watchesMembers(vm, holder));
    if (JSValue method = overriddenBy(old); method && isForeign(value) && value.isCallable())
        overridden()->set(vm, value.asCell(), method), orders()->remove(value.asCell());
    auto isReadAnew = [](JSValue member) { return !member.isObject() || (isForeign(member) && !(hasJSType(member, JSFunctionType) && as<JSFunction>(member)->isHostOrBuiltinFunction())); };
    if (old != value && (!isReadAnew(old) || !isReadAnew(value) || isDunder(*name.uid()) || name == names().constructor || name == names().name || old == holder || value == holder))
        didChangeClass(vm, holder, std::array { name.uid() });
    return true;
}
static void markWhatIsBelowPython()
{
    DeferGC deferGC(vm());
    Vector<IsoSubspace*, 3> spaces { &vm().heap.structureSpace, &vm().heap.brandedStructureSpace };
#if ENABLE(AOT)
    spaces.append(vm().heap.compiledStructureSpace<SubspaceAccess::OnMainThread>());
#endif
    {
        HeapIterationScope scope(vm().heap);
        bool hasMarked = false;
        for (IsoSubspace* space : spaces) {
            space->forEachLiveCell([&](HeapCell* cell, HeapCell::Kind) {
                if (auto* structure = static_cast<Structure*>(cell); !structure->typeInfo().involvesPython() && (structure->hasPolyProto() || derivesFromPython(structure->storedPrototype())))
                    structure->setIsBelowPython(true), hasMarked |= structure->typeInfo().isBelowPython();
            });
        }
        TRY_VOID(hasMarked);
        vm().heap.objectSpace().forEachLiveCell(scope, [](HeapCell* item, HeapCell::Kind kind) {
            if (auto* cell = static_cast<JSCell*>(item); isJSCellKind(kind) && cell->structure()->typeInfo().isBelowPython())
                cell->setStructure(vm(), cell->structure());
            return IterationStatus::Continue;
        });
    }
    vm().heap.forEachCodeBlock([](CodeBlock* codeBlock) { JITCode::isOptimizingJIT(codeBlock->jitType()) ? codeBlock->jettison(Profiler::JettisonDueToUnprofiledWatchpoint) : codeBlock->resetPropertyInlineCaches(); });
#if ENABLE(AOT)
    AOT::RuntimeHooks::didChangeFlagsOfStructures(vm());
#endif
}
static JSWeakMap* unfinishedClasses() { return WEAK_MAP; } // With the jobs that began to define them.
static JSValue currentJob() { return jsNumber(static_cast<int32_t>(vm().currentWeakRefVersion())); }
void didDerive(VM& vm, JSObject* object, JSValue oldPrototype)
{
    auto atLast = makeScopeExit([&] { object->mayBePrototype() && watchesMembers(vm, object) && !rt().isFindingType && rt().objectAskedByPython != object ? didChangeClass(vm, object), catchUpWithJS() : void(); });
    TRY_VOID(mayLeadToPython(object->getPrototypeDirect()) && !belongsToPython(object));
    if ((object->mayBePrototype() && !derivesFromPython(oldPrototype)) || (object->structure()->hasPolyProto() && !object->structure()->typeInfo().isBelowPython()))
        markWhatIsBelowPython();
    JSValue constructor = hasPlainLayout(object) ? peek(object, vm.propertyNames->constructor) : object;
    TRY_VOID(constructor && mayBeForeignClass(constructor) && derivesFromPython(object));
    if (isNewClass(object))
        unfinishedClasses()->set(vm, object, currentJob());
    lookAgainAt(asObject(constructor));
}
void willSetPrototypeOfInstances(VM& vm, JSObject* function, JSValue prototype)
{
    if (didChangeClass(vm, function); prototype && mayBeForeignClass(function) && derivesFromPython(prototype))
        lookAgainAt(function);
}
static JSValue inherited(JSObject*, PropertyName);
static bool isBeingDefined(JSObject* constructor)
{
    bool result = unfinishedClasses()->get(constructor) == currentJob();
    JSC::StackVisitor::visit(vm().topCallFrame, vm(), [&](auto& visitor) {
        result |= visitor->codeBlock() && !visitor->isInlinedDFGFrame() && visitor->codeBlock()->unlinkedCodeBlock()->parseMode() == SourceParseMode::ClassFieldInitializerMode && visitor->callFrame()->thisValue() == constructor;
        return IterationStatus::Continue;
    });
    return result;
}
void introduce(JSValue value)
{
    TRY_VOID(isForeign(value) && !rt().isFindingType && !hasError());
    JSValue constructor = mayBeForeignClass(value) ? value : inherited(asObject(value), names().constructor);
    if (JSObject* prototype = constructor && mayBeForeignClass(constructor) && !knownType(typesByClass(), constructor.asCell()) && !refusedClasses()->has(constructor.asCell()) ? prototypeToMirror(asObject(constructor)) : nullptr; prototype && prototype != value)
        SUCCEEDS(typeForPrototype(prototype, asObject(constructor))) ? void() : postponeError(rt().asynchronousError);
}
bool didDefineClass(JSObject* constructor)
{
    unfinishedClasses()->remove(constructor);
    rt().changedClasses.removeAllMatching([&](auto& changed) { return changed.get() == constructor; });
    if (refusedClasses()->has(constructor) && isException(orNone(rt().asynchronousError)))
        return restoreError(rt().asynchronousError.take());
    JSObject* prototype = mayBeForeignClass(constructor) && derivesFromPython(constructor) ? prototypeToMirror(constructor) : nullptr;
    return !prototype || (refusedClasses()->remove(constructor), SUCCEEDS(typeForPrototype(prototype, constructor)));
}
void noticeChangesOfClassesSlow(bool adopts, CallFrame* call)
{
    SuspendExceptionScope suspendException(vm());
    PoolScope poolScope;
    for (auto& changed : std::exchange(rt().changedClasses, { })) {
        JSObject* object = changed.get();
        if (PyType* type = isTypeCell(object) ? as<PyType>(object) : nullptr; type && (type->isStale || !type->waitsToRunCode || !rt().isFindingType))
            !(type->isStale || type->waitsToRunCode) || refresh(type) ? void() : postponeError(rt().asynchronousError);
        else if (!adopts || rt().isFindingType || (rt().depthBelowJS && isBeingDefined(object)))
            rt().changedClasses.append(changed);
        else if (!unfinishedClasses()->remove(object) || typesByPrototype()->has(prototypeOfClass(object) ?: object))
            refusedClasses()->remove(object), introduce(object);
    }
    for (unsigned i = 0; call && !rt().changedClasses.isEmpty() && i < call->argumentCountIncludingThis(); ++i)
        introduce(i ? call->uncheckedArgument(i - 1) : call->thisValue());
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

PyDict* dictOfForeign(JSObject* object)
{
    JSObject* owner = ownerOfAttributes(object);
    return isType(object) ? asType(object)->dict() : owner && !canBeSelf(object) && !isRevoked(object) ? instanceDict(owner) : viewOfProperties(object);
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

extern TypeSpec array_spec, datetime_spec;
static bool fits(JSObject* object, PyType* type)
{
    const ClassInfo* layout = type->layout.classInfo;
    if (JSType kind = object->type(); !type->native && (kind == JSDateType ? type->isSubtypeOf(TYPE(datetime)) && refreshDate(object) : isTypedArrayType(kind) && type->isSubtypeOf(TYPE(array))))
        return true;
    switch (type->native ? CellType : isKindOfTable(unproxied(object)) ? unproxied(object)->type() : object->type()) {
    case StringObjectType: case DerivedStringObjectType: return type->has(UnicodeSubclass);
    case ErrorInstanceType: return layout == PyException::info();
    case ArrayType: case DerivedArrayType: return layout == PyList::info();
    case Uint8ArrayType: return layout == PyByteArray::info();
    case JSMapType: return layout == PyDict::info();
    case JSSetType: return type->layout.allocate == allocateTable<JSSet>;
    case CellType: return false;
    default: return (layout == PyInstance::info() || (layout == PyDict::info() && hasPlainLayout(object))) && object->isCallable() == type->isSubtypeOf(TYPE(js_Callable));
    }
}

PyType* variantOf(PyType* type, Values moreBases, PyDict* members)
{
    TRY_OR(return type, !moreBases.empty() || (members && members->used));
    PyList* list = newList(moreBases);
    PyTuple* bases = (list->append(type), list->toTuple());
    for (auto [name, member] : *(members ?: rt().noCells))
        list->append(name), list->append(orNone(keyOfTwin(member)));
    PyType* variant = TRY(remembered(type, list->toTuple(), [&] { return newHiddenType(type->nameObject(), bases, members ?: newDict()); }));
    return variant->involvesJS |= variant->isVariant = members, variant->jsPrototype = prototypeFor(type), variant;
}
static PyType* variantFor(JSObject* object, PyType* type, PyType* shown, bool mustOwn, bool needsSymbol)
{
    PyDict* members = newDict();
    return variantOf(shown, mixinsFor(object, type, mustOwn, needsSymbol, members)->span(), members);
}

static PyType* typeOfExactInstances(PyType* type)
{
    PyType* first = TRY_OR(return type, type->isDefinedInJS && type->has(HeapType) ? asType(type->bases->at(0)) : nullptr);
    return isMixin(first) && std::ranges::contains(std::array { ty().list, ty().set, ty().bytearray, TYPE(array), TYPE(datetime) }, first->base.get()) ? first->base : type;
}
static PyType* shownAs(PyType* shown, PyType* type) { return TRY(type)->shownAs = shown, type; }
static PyType* containerFor(JSObject* target)
{
    auto isInherited = [&](JSString* name) { return typeOf(target)->lookup(name) == ty().set->lookup(name); };
    if (TRY(!typeOf(target)->native) && isSet(target))
        return std::ranges::all_of(std::array { ID(add), ID(discard), ID(clear), ID(__contains__), ID(__iter__), ID(__len__) }, isInherited) ? ty().set : nullptr;
    return isDict(target) ? ty().dict : isList(target) && showsItems(target) ? rt().arrayLike : nullptr;
}
static PyType* computeType(JSObject* object)
{
    noticeChangesOfClasses();
    JSObject* target = unproxied(asObject(properType(object)));
    if (standsForType(object) || (isForeign(target) && ownerOfAttributes(object)))
        return shownAs(shownTypeOf(target), typeOfProxies(typeOf(target), TYPE(js_Proxy), containerFor(target)));
    if ((target != object && target->inherits<JSArray>() && isForeign(target)) || hasJSType(target, DirectArgumentsType, ClonedArgumentsType))
        return rt().arrayLike;
    if (PyType* type = isForeign(target) ? nullptr : typeOf(target))
        return isExactAnyDict(target) ? ty().dict : type == ty().set ? type : (worksOnAnyObject(type) || (type->layout.classInfo == PyDict::info() && !type->native)) && type->tp_getattro == genericGetAttr && type->tp_setattro == genericSetAttr && !type->tp_call ? type : shownAs(type, typeOfProxies(type, TYPE(js_Proxy), containerFor(target)));
    if (PyList* bases = isPlain(target) ? mixinsFor(target, TYPE(js_object), true, true) : nullptr)
        return bases->size() && !isView(target) ? variantOf(TYPE(js_object), bases->span()) : ty().dict;
    if (JSValue above = target->getPrototypeDirect(); object->isCallable() && above.isCallable() && !isForeign(above) && !isTypeCell(above))
        return shownAs(typeOf(above), typeOfProxies(typeOf(above), TYPE(js_Proxy)));
    PyType* type = TRY(typeForPrototype(target->getPrototypeDirect()));
    if (fits(object, type) && (type != TYPE(js_object) || !hasJSType(target->getPrototypeDirect(), ProxyObjectType)))
        return variantFor(target, type, typeOfExactInstances(type), true, object->isCallable() || isJSArray(object) || isStr(object) || type == TYPE(js_object));
    for (JSObject* prototype : std::initializer_list<JSObject*> { global()->objectPrototype(), global()->functionPrototype(), global()->errorPrototype(), global()->arrayPrototype(), global()->mapPrototype(), global()->jsSetPrototype(), global()->stringPrototype(), global()->typedArrayPrototype(TypeUint8) }) {
        if (fits(object, type = TRY(typeForPrototype(prototype))))
            return variantFor(target, type, type, type != TYPE(js_object), object->isCallable());
    }
    return object->isCallable() ? variantOf(TYPE(js_object), tupleOf(TYPE(js_Callable))->span()) : nullptr;
}

static ALWAYS_INLINE uint64_t namesOf(JSObject* object) { return static_cast<uint64_t>(object->structureID().bits()) << 32 | object->structure()->propertyHash(); }
struct PlaceOfType {
    ALWAYS_INLINE bool isKnown() const { return entry.key == key && entry.prototype == prototype && entry.epoch == rt().epochOfPrototypes; }
    JSObject* target;
    bool isOdd;
    uintptr_t prototype { target->structure()->hasMonoProto() ? 0 : static_cast<uintptr_t>(JSValue::encode(target->getPrototypeDirect())) };
    uint32_t fields { 0 };
    uint64_t key { namesOf(target) ^ fields ^ isOdd * (1ULL << 32) };
    decltype(rt().foreign.types[0]) entry { rt().foreign.types[((key >> 36) ^ (prototype >> 4)) % std::size(rt().foreign.types)] };
};
static ALWAYS_INLINE PyType* cachedTypeOf(JSCell* cell)
{
    TRY_KEEPING(pool.cells && (cell->type() == FinalObjectType || cell->type() == JSMapType || cell->type() == JSSetType || isTypedArrayType(cell->type())) && cell->structure()->hasMonoProto());
    PlaceOfType place { static_cast<JSObject*>(cell), false, 0 };
    return place.isKnown() ? place.entry.type : nullptr;
}
static NEVER_INLINE __attribute__((preserve_all)) PyType* typeOfForeign(JSCell* cell) { return typeOfSlow(cell); }
__attribute__((preserve_all)) PyType* typeOfOther(JSCell* cell)
{
    Structure* structure = cell->structure();
    if (!structure->typeInfo().isPythonObject())
        return structure == rt().listStructure ? ty().list : cachedTypeOf(cell) ?: typeOfForeign(cell);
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

static PlaceOfType placeOfType(JSObject* target, bool isOdd)
{
#if ENABLE(AOT)
    if (auto* compiled = target->type() == CompiledObjectType ? static_cast<AOT::Object*>(target) : nullptr) {
        uint32_t fields = compiled->orderWord();
        if (compiled->hasOutOfLineKeyOrder())
            compiled->forEachKeyInOrder(compiled->state(), [&](uint16_t key) { fields = WTF::pairIntHash(fields, key); });
        return { target, isOdd, compiled->extraProperties() ? namesOf(compiled->extraProperties()) : 0, fields };
    }
#endif
    return { target, isOdd };
}
static PyType* typeByStructure(JSObject* object, bool mayCompute = true)
{
    PlaceOfType place = standsForType(object) || ownerOfAttributes(object) ? PlaceOfType { object, false, std::bit_cast<uintptr_t>(TRY(mayCompute ? typeOf(properType(unproxied(object))) : typeIfKnown(unproxied(object)))) } : placeOfType(unproxied(object), object->type() == ProxyObjectType || (object->type() == JSDateType && !refreshDate(object)));
    if (place.isKnown())
        return place.entry.type;
    TRY(mayCompute);
    Inquiry inquiry;
    PyType* type = TRY_OR(return object->type() == ErrorInstanceType ? ty().Exception : isJSArray(object) ? ty().list : TYPE(js_object), computeType(object));
    return (place.entry = { place.key, place.prototype, rt().epochOfPrototypes, type }).type;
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
        return rt().arrayLike;
    if (PyType* type = mayBeForeignClass(cell) ? typeBehind(cell) : nullptr; type && type->face == cell)
        return type->metatype;
    if (cell->type() != ErrorInstanceType)
        return typeByStructure(asObject(cell));
    if (auto* error = as<PyException>(cell); !error->args)
        error->args = tupleOf(newStr(error->tryGetMessageForDebugging()));
    return typeOfError(as<PyException>(cell), typeByStructure(asObject(cell)));
}

PyType* knownTypeOf(JSCell* cell) { return cell->structure() == rt().listStructure ? ty().list : cell->inherits<JSArray>() || mayBeForeignClass(unproxied(asObject(cell))) || cell->type() == ErrorInstanceType ? nullptr : typeByStructure(asObject(cell), false); }

Truth isInstanceForJS(JSValue instance, JSObject* constructor)
{
    JSValue method = rt().classAskedForInstance == constructor ? JSValue() : TRY(getProperty(constructor, names().hasInstanceSymbol));
    bool result = TRY(willHaveEffects()) && constructor->hasInstance(global(), lent(instance), method && !isTranslation(method) ? method : global()->functionProtoHasInstanceSymbolFunction());
    return hasError() ? Truth() : result;
}
bool isSubclassForJS(PyType* derived, PyType* base) { return JSObject::defaultHasInstance(global(), prototypeFor(derived), prototypeFor(base)) || (deferError(), false); }
bool setClassOfForeign(JSObject* object, PyType* type)
{
    TRY(fits(object, type) || typeError("__class__ assignment: '%s' object layout differs from '%s'", type, object));
    TRY(seeJavaScript() && object->setPrototype(vm(), global(), prototypeFor(type), true));
    return type->tp_finalize ? watch(object) : void(), true;
}

// Attributes

static JSValue inherited(JSObject* object, PropertyName name)
{
    JSObject* prototype = TRY(object->getPrototypeDirect().getObject());
    SlotOfJS slot;
    return prototype->getPropertySlot(global(), name, slot) && slot.isValue() ? slot.getPureResult() : JSValue();
}
static bool isNoAttribute(JSObject* object, JSValue name) { return isExactly(object, rt().arrayLike) ? parseIndex(keyOf(name)) || canBeFound(global()->arrayPrototype(), keyOf(name)) : isTypedArrayType(object->type()) && parseIndex(keyOf(name)); }
Maybe foreignAttr(JSObject* object, JSValue name, bool bindsThis)
{
    if (object->structure() == rt().listStructure || isView(object) || isNoAttribute(object, name))
        return JSValue();
    if (standsForType(object))
        return genericGetAttrWithDict(asType(object), name, nullptr, true) ?: hasError() ? Maybe() : JSValue();
    PyType* type = typeOf(object);
    if (type->has(TypeSubclass) && derivesFromPython(object))
        return findInForeignClass(asType(object), name);
    if (type == ty().list && !object->getDirect(vm(), keyOf(name)))
        return JSValue();
    JSValue descriptor = type->lookup(name);
    bool isPythons = descriptor && !isForeignMember(descriptor), isProxy = object->type() == ProxyObjectType;
    if (isPythons ? (type == ty().dict || isProxy) && isDunder(view(asStr(name))) : isProxy && keyOf(name) == names().keys && hidesKeys(type) && !ownerOfAttributes(object))
        return ownerOfAttributes(object) && shown(type)->hasDict() ? instanceAttr(unproxied(object), name) : JSValue();
    if (ownerOfAttributes(object))
        return TRY(getThroughProxy(object, name, Request::GenericAttribute));
    JSValue found = TRY(findProperty(object, keyOf(name), { }, !isProxy || (isPythons && type != ty().dict && !standsForPythonObject(object))));
    if (JSObject* target = isProxy && standsForPythonObject(object) ? unproxied(object) : nullptr; target && typeOf(target)->lookup(name) && (!found || (found.isCallable() && found == inherited(target, keyOf(name)))))
        return typeOf(target) == type ? JSValue() : getOptionalAttr(target, name);
    if (found && isPythons && !isProxy && isPlainFunction(found) && namesakeIn(type, asStr(name)))
        return bindOwnMethod(found, object, name);
    return found && isPythons && (type == ty().dict || (isProxy && type->has(DictSubclass))) && !isCallable(found) ? JSValue() : bindsThis && !(object->isCallable() && isDunder(view(asStr(name)))) ? bindThis(found, object) : found;
}

static bool isOnlyForJS(PyType* type, JSObject* holder, PropertyName key) // Like for the instances of the base.
{
    JSObject* first = TRY(firstOfPython(holder));
    if (isProperType(holder) || key == names().constructor)
        return !(isProperType(holder) ? asType(holder) : type)->isSubtypeOf(TYPE(js_object));
    return ownerOfPrototype(first) && !isFoundBeforePython(holder, key) && std::ranges::none_of(type->order(), [&](PyType* base) { return base->isDefinedInJS && peek(base->jsPrototype, key); }, asType);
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
    if (isType(object) && key == names().newKeyword && !isOnlyForJS(type, holder, key))
        return newMethod(TYPE(js_Callable)->lookup(ID(__construct__)), object);
    if ((key == names().keys && hidesKeys(type)) || isNoAttribute(holder, name) || (type == ty().list && !holder->getDirect(vm(), key)))
        return JSValue();
    if (JSValue found = isOnlyForJS(type, holder, key) ? JSValue() : TRY(findProperty(holder, key, object)))
        return bindThis(found, object);
    JSString* other = withoutUnderscore(asStr(name));
    return other ? getOptionalAttr(object, other) : JSValue();
}

bool setForeignAttr(JSObject* object, JSValue name, JSValue value)
{
    if (isView(object))
        return attributeError("'dict' object has no attribute '%U' and no __dict__ for setting new attributes", name);
    if (ownerOfAttributes(object))
        return setThroughProxy(object, name, value, Request::GenericAttribute);
    if (keyOf(name) == keyOf(ID(__dict__)))
        return typeError("the __dict__ of this object cannot be replaced");
    if (value && isDunder(view(asStr(name))) && !isExactDict(object) && !object->hasProperty(global(), keyOf(name)))
        return !hasError() && define(object, keyOf(name), value, dontEnum);
    if (JSValue found = value && object->type() != ProxyObjectType ? typeOf(object)->lookup(name) : JSValue(); found && !isForeignMember(found) && typeOf(found)->tp_descr_get && !peek(object, keyOf(name)))
        return define(object, keyOf(name), value, 0);
    JSString* other = withoutUnderscore(asStr(name));
    return other && !peek(object, keyOf(name)) ? setAttr(object, other, value) : putProperty(object, keyOf(name), name, value);
}

bool addForeignNames(JSValue object, PyDict* result)
{
    object = ownerOfAttributes(object) ?: object;
    for (bool isClass = isType(object), hasKeys = !hidesKeys(typeOf(object)); isForeign(object) && shownTypeOf(object) != ty().list && !isView(object.asCell()) && !(isClass && object.inherits<FunctionPrototype>()); object = TRY(checked(asObject(object)->getPrototype(global())))) {
        for (JSValue key : *TRY(toTuple(namesIn(asObject(object), DontEnumPropertiesMode::Include))))
            TRY(isRestricted(asObject(object), asStr(key)) || (!hasKeys && keyOf(key) == names().keys) || (isClass && isAutomatic(asObject(object), keyOf(key))) || (object.inherits<ObjectPrototype>() && isDunder(view(asStr(key)))) || result->set(key, None));
    }
    return true;
}

Maybe staticProperty(PyType* type, JSValue name, PyType* after)
{
    if (JSValue found = after || type->isDefinedInJS ? JSValue() : TRY(concealedAttr(type, name)); found || !type->involvesJS || !isStr(name))
        return found;
    JSValue member = type->lookup(name);
    bool isUpToPython = !isForeign(type) || (member && !isForeignMember(member)) || !type->isSubtypeOf(TYPE(js_object));
    for (JSValue base : type->keptOrder() | std::views::drop_while([&](JSValue base) { return after && base != after; }) | std::views::drop(!!after)) {
        JSValue given = isForeign(base) && derivesFromPython(base) ? descriptorOfForm(peek(asObject(base), keyOf(name))) : JSValue();
        bool isOfJS = isForeign(base) && !given;
        if (JSValue own = isOfJS && !after ? asType(base)->dict()->get(asStr(name)) : JSValue(); own && own != member && isStaticField(own) && !type->isSubtypeOf(TYPE(js_object)))
            break;
        JSValue found = isOfJS && (base != TYPE(js_object) || base == type) && !(isUpToPython ? isAutomatic : hasWindow)(asObject(base), keyOf(name)) ? TRY(findProperty(asObject(base), keyOf(name), type, true)) : JSValue();
        if (found && !(isMethod(found) && originOf(type, asStr(name), found)))
            return rt().askedByJS == std::pair { JSValue(type), name } ? found : isForeign(found) || !typeOf(found)->tp_descr_get ? bindThis(found, type) : TRY(typeOf(found)->tp_descr_get(found, { }, type));
        if (JSValue own = given ?: TRY(asType(base)->dict()->find(name)); own && !isOfJS && !after && isForeignMember(member) && functionOfForeignMethod(member) && ignoresInstance(own) && !TRY(isAbstract(own)))
            return typeOf(own)->tp_descr_get ? TRY(typeOf(own)->tp_descr_get(own, { }, type)) : own;
        else if (own && !(isForeign(base) && (isForeignMember(own) || keyOfTwin(own) || (peek(asType(base)->jsPrototype, keyOf(name)) && type->isSubtypeOf(TYPE(js_object)) && !isGivenByPython(asObject(base), keyOf(name))))))
            break;
    }
    return JSValue();
}

Truth setBasesOfForeignClass(PyType* type, PyTuple* bases)
{
    if (std::ranges::equal(*bases, *TRY(spelledOut(basesFor(type->jsPrototype)))))
        return false;
    PyType* base = parentAmong(bases);
    if (bases->size() != 1 && (type->face == type || !hasPlainLayout(type->jsPrototype)))
        return typeError("%N can only have one base", type);
    bool isRoot = base == TYPE(js_object) || (base == ty().object && bases->size() == 1 && !derivesFromPython(type->jsPrototype));
    JSValue old = type->jsPrototype->getPrototypeDirect();
    SetForScope isAsked(rt().objectAskedByPython, JSValue(type->jsPrototype));
    TRY(type->jsPrototype->setPrototype(vm(), global(), isRoot ? global()->objectPrototype() : prototypeFor(base), true));
    JSValue wanted = type->jsPrototype->getPrototypeDirect();
    TRY_OR(return (ErrorSaver(), wanted == type->jsPrototype->getPrototypeDirect() && type->jsPrototype->setPrototype(vm(), global(), old), Truth()), assignBases(type, TRY(spelledOut(basesFor(type->jsPrototype), bases->size() == 1 ? nullptr : bases))));
    return TRY((type->face == type || wanted != type->jsPrototype->getPrototypeDirect() || asObject(type->face)->setPrototype(vm(), global(), isRoot ? global()->functionPrototype() : JSValue(base), true)) && refresh(type));
}
static JSObject* copyOfAccessor(JSObject* holder, PropertyName name)
{
    PropertyDescriptor descriptor;
    TRY(holder->getOwnPropertyDescriptor(global(), name, descriptor) && descriptor.isAccessorDescriptor());
    JSObject* copy = constructEmptyObject(vm(), global()->nullPrototypeObjectStructure());
    return JSObject::defineOwnProperty(copy, global(), name, descriptor, false), copy;
}
static bool hasSetter(JSObject* copy, PropertyName name) { return !as<GetterSetter>(peek(copy, name))->isSetterNull(); }
static JSWeakMap* decoratedFunctions() { return WEAK_MAP; }
static JSValue decorated(JSObject* function)
{
    if (!decoratedFunctions()->has(function))
        decoratedFunctions()->set(vm(), function, lent(TRY(usesThis(function) ? newClassMethod(newMember(TYPE(js_method), function, nullptr, true)) : newStaticMethod(function))));
    return decoratedFunctions()->get(function);
}
JSValue asStaticMember(JSValue value) { return isPlainFunction(value) && !descriptorOfForm(value) ? decorated(asObject(value)) : value; }
bool standsForMember(JSObject* face, PropertyName name, JSValue value) { return GoingByResults(), hasWindow(face, name) || descriptorOfForm(peek(face, name)) || answersForClass(value) || (value && value.isObject() && originOf(asType(face), strOf(name), value)); }
bool isUpToMetaclass(JSObject* constructor, PropertyName name, JSValue value)
{
    PyType* type = TRY_KEEPING(name.isSymbol() || name == names().prototype || name == names().underscoreProto ? nullptr : knownType(typesByClass(), constructor));
    TRY_KEEPING(type != rt().classChangedByPython && type->has(Ready) && !rt().isFindingType);
    if (isDataDescriptor(orNone(type->metatype->lookup(strOf(name)))) || standsForMember(constructor, name, value) || (value && readsDicts(type->metatype)))
        return true;
    JSValue member = type->dict()->get(strOf(name));
    return type->metatype->tp_setattro != ty().type->tp_setattro && (value || (member && (peek(constructor, name) || !peek(type->jsPrototype, name))));
}
static JSValue undecorated(JSValue member)
{
    JSValue function = assignedValueOf(TRY(isLaidOutAs<PyMethodDecorator>(member) ? as<PyMethodDecorator>(member)->callable.get() : JSValue()), false);
    return function.isObject() && decoratedFunctions()->get(function.asCell()) == member ? function : JSValue();
}
static unsigned attributesFor(JSObject* holder, PropertyName name, unsigned usual)
{
    PropertyDescriptor descriptor;
    return !hasWindow(holder, name) && holder->getOwnPropertyDescriptor(global(), name, descriptor) ? descriptor.attributes() & (PropertyAttribute::DontEnum | PropertyAttribute::DontDelete) : (peek(deletedFrom(holder), name) ?: jsNumber(usual)).asUInt32();
}
static Truth setAsProperty(PyType* type, JSString* name, JSValue value)
{
    PropertyName key = keyOf(name);
    JSObject* prototype = type->jsPrototype;
    JSObject* face = type->face == type ? nullptr : asObject(type->face);
    if (face && (key == names().prototype || key == names().constructor) && !type->isSubtypeOf(TYPE(js_object)))
        return false;
    if (isGivenByPython(face, key) && peek(prototype, key) && (!peek(face, key) || isAutomatic(face, key)) && !(value && (isPlainFunction(value) || isForeignMember(value))) && TRY(putProperty(prototype, key, name, { }) && define(face, key, None, attributesFor(face, key, 0))) && !value)
        type->dict()->pop(name);
    JSValue form = face ? descriptorOfForm(peek(prototype, key)) : JSValue();
    bool wasInBoth = form && form == (descriptorOfForm(peek(face, key)) ?: peek(face, key)) && TRY(putProperty(face, key, name, { }));
    JSObject* holder = face && peek(face, key) && (key == names().prototype || !isAutomatic(face, key)) ? face : peek(prototype, key) ? prototype : nullptr;
    if (value && face && holder != prototype && derivesFromPython(face) && !isForeignMember(value) && !peek(deletedFrom(prototype), key) && ((answersForClass(value) && !undecorated(value)) || !(holder || value == rt().memberGivenByJS || peek(deletedFrom(face), key))))
        TRY(define(notesIn(gifts(), face), key, True, 0));
    if (name == ID(__new__) && holder && value && isFunction(value))
        TRY(putProperty(std::exchange(holder, nullptr), key, name, { }) && refresh(type));
    if (name == ID(__init__) ? !holder || hasConstructor(type) : name == ID(__new__) && !holder)
        return type->layout.allocate == allocateObject ? typeError("cannot replace the constructor of %N", type) : Truth(false);
    auto place = [&](JSObject* target, JSValue value, unsigned attributes) { return define(target, key, value, attributesFor(target, key, attributes)); };
    JSObject* accessor = holder ? copyOfAccessor(holder, key) : nullptr;
    if (JSValue old = orNone(type->dict()->get(name)); accessor && isForeignMember(old) && as<PyJSMember>(old)->holder == holder && holder == prototype)
        as<PyJSMember>(old)->holder = accessor, type->modified(name); // It goes on working.
    if (!value)
        return holder && TRY((wasInBoth || define(deletedFrom(holder), key, jsNumber(attributesFor(holder, key, 0)), 0)) && putProperty(holder, key, name, value) && refresh(type));
    if (value.isCell() && typeOf(value)->spec == &js_method_spec)
        return TRY(place(prototype, as<PyJSMember>(value)->holder, dontEnum));
    if (JSValue function = face ? undecorated(value) : JSValue())
        return TRY(place(face, function, dontEnum) && refresh(type));
    if (auto* member = isForeignMember(value) ? as<PyJSMember>(value) : nullptr; member && member->name && (typeOf(value)->spec == &js_accessor_spec || (member->isStatic && face))) {
        if (JSObject* given = copyOfAccessor(member->holder, keyOf(member->name)))
            return TRY(place(member->isStatic ? face : prototype, peek(given, keyOf(member->name)), dontEnum) && refresh(type));
    }
    if (isForeignMember(value) || (!holder && face && isDunder(view(name)) && !hasPlainLayout(prototype) && !value.isCallable()))
        return false;
    bool isForClass = face && (isInstanceOf(value, ty().classmethod) || isInstanceOf(value, ty().staticmethod));
    auto hasStatic = [&](JSValue base) { return isForeign(base) && base != TYPE(js_object) && peek(asObject(base), key) && peek(asObject(base), key) != descriptorOfForm(peek(asType(base)->jsPrototype, key)) && !isAutomatic(asObject(base), key); };
    if (bool isInBoth = face && !isGivenByPython(face, key) && hasMemberOfJS(prototype, key); isInBoth && std::ranges::any_of(type->order(), hasStatic))
        return TRY((holder == face && accessor && hasSetter(accessor, key) && !isForClass ? putProperty(face, key, name, value) : place(face, isForClass ? formOf(value, name) : value, 0)) && refresh(type)); // The instances have something else.
    bool answers = !isForClass && answersForClass(value) && derivesFromPython(prototype);
    if (answers && holder && holder == face)
        TRY(define(deletedFrom(face), key, jsNumber(attributesFor(face, key, 0)), 0) && putProperty(std::exchange(holder, nullptr), key, name, { }));
    bool isInherited = holder != face && (holder || !isGivenByPython(face, key)) && canBeFound(prototype, key);
    TRY(!isForClass || !isInherited || place(prototype, formOf(value, name), dontEnum));
    if ((isForeign(value) ? answers || takesSelf(value) || (holder == prototype && isGivenByPython(face, key)) : !isMethod(value) && typeOf(value)->tp_descr_get) && (isForClass || holder != face || !face))
        return TRY(place(isForClass ? face : prototype, formOf(value, name), dontEnum) && (!face || (holder && !wasInBoth) || !value.isCallable() || derivesFromPython(face) || canBeFound(face, key) || define(face, key, value, dontEnum))), false;
    if (!holder && !hasMemberOfJS(prototype, key) && (isDunder(view(name)) || name == ID(_abc_impl) || readsDicts(type->metatype)) && !isPlainFunction(value))
        return false;
    if (holder && !descriptorOfForm(peek(holder, key)) && (!accessor || (holder == face && hasSetter(accessor, key))))
        return TRY(putProperty(holder, key, name, value) && refresh(type));
    bool isMethod = !face || isInherited || needsThis(value) || peek(deletedFrom(prototype), key);
    return TRY(place(holder ?: isMethod ? prototype : face, value, isMethod * dontEnum) && refresh(type));
}
Truth setInForeignClass(PyType* type, JSString* name, JSValue value)
{
    SetForScope isChanging(rt().classChangedByPython, type);
    SetForScope keepsPlace(rt().nameThatKeepsPlace, value ? name : nullptr);
    bool wasMirrored = std::ranges::contains(type->mirroredNames->span(), name), isProperty = TRY(setAsProperty(type, name, value));
    if (isProperty && wasMirrored && !std::ranges::contains(type->mirroredNames->span(), name))
        type->dict()->pop(name), updateSlot(type, name);
    return isProperty;
}

Maybe findInForeignClass(PyType* type, JSValue name)
{
    JSValue member = TRY(type->dict()->find(name));
    if (!isStr(name) || (member && !isForeignMember(member)))
        return member;
    PropertyName key = keyOf(name);
    JSObject* face = type->face == type ? nullptr : asObject(type->face);
    if (!face || !peek(face, key) || isAutomatic(face, key) || (!member && (!canBeFound(type->jsPrototype, key) || isRestricted(face, asStr(name)))))
        return !member || typeOf(member)->spec != &js_property_spec || isStaticMember(member) ? member : TRY(js_property_tp_descr_get(as<PyJSMember>(member), { }, type));
    JSObject* accessor = TRY(willHaveEffects()) ? copyOfAccessor(face, key) : nullptr;
    JSValue value = descriptorOfForm(peek(face, key)) ?: accessor && !hasSetter(accessor, key) ? newMember(TYPE(js_property), accessor, intern(asStr(name)), true) : TRY(getProperty(face, key));
    return isPlainFunction(value) && !accessor ? TRY(decorated(asObject(value))) : value;
}
PyDict* dictOfForeignClass(PyType* type)
{
    PyDict* result = TRY(type->dict()->copy());
    for (JSValue key : type->face == type ? Values { } : TRY(toTuple(ownKeys(asObject(type->face), DontEnumPropertiesMode::Include)))->span())
        result->setDefault(intern(asStr(key)), None);
    for (JSValue name : tidily(result->keys()->span())) {
        JSValue value = TRY(findInForeignClass(type, name));
        TRY(value ? result->set(name, value) : result->remove(name));
    }
    return result;
}

// Containers

static JSObject* holderOf(const JSObject* object) { return isView(object) ? as<PyPropertyView>(object)->target.get() : const_cast<JSObject*>(object); }
JSValue dictBehindView(JSValue dict) { return isView(dict.asCell()) && standsForPythonObject(holderOf(asObject(dict))) && shownTypeOf(holderOf(asObject(dict)))->hasDict() ? instanceDict(unproxied(holderOf(asObject(dict)))) : dict; }
static Request requestForItem(const JSObject* self, PropertyName name)
{
    JSObject* owner = ownerOfAttributes(holderOf(self));
    return { holderOf(self), owner && (isView(self) ? !isForeign(owner) : isNativeDict(owner)) ? owner : nullptr, name, isView(self) ? Request::ItemOfInstanceDict : Request::Item };
}
static JSValue namesOfItems(const JSObject* self)
{
    Request request = requestForItem(self, { });
    JSObject* object = holderOf(self);
    if (object == self || !object->structure()->hasNonEnumerableProperties())
        return object == self ? ownKeys(object) : namesIn(object, DontEnumPropertiesMode::Exclude);
    PyList* result = TRY(toList(namesIn(object, DontEnumPropertiesMode::Exclude)));
    for (JSValue key : *TRY(toTuple(namesIn(object, DontEnumPropertiesMode::Include))))
        isDunder(view(asStr(key))) && contains(result, key) == false && result->append(key);
    return result;
}

static JSString* lastingNameOf(JSValue key) { return (key.isObject() ? typeOf(key)->tp_hash == (isStr(key) ? ty().str : ty().int_)->tp_hash : !key.isDouble() || !std::isnan(key.asDouble())) ? nameOfKey(key) : nullptr; }
static ALWAYS_INLINE bool hasOnlyNames(const JSObject* object) { return object->type() == FinalObjectType && !(rt().hasOtherKeys && object->structure()->hasBeenDictionary()); }
// The place of a key is the name of a property, or a dict if it has no name. The places are in the order of insertion.
struct OtherKeys {
    OtherKeys(const JSObject* object, bool creates = false)
    {
        TRY_VOID(creates || !hasOnlyNames(object));
#if ENABLE(AOT)
        if (creates && vm().aotState().hasObjectsBeingFilled) // They will forget that they have been dictionaries.
            AOT::RuntimeHooks::finishFillingObjects(vm());
#endif
        JSWeakMap* known = WEAK_MAP;
        JSObject* target = unproxied(const_cast<JSObject*>(object));
        if (JSValue dict = dictBehindView(target); dict != target)
            values = asDict(dict), owner = unproxied(holderOf(target));
        else if (!isForeign(target) && isAnyDict(target))
            values = asDict(target);
        else if (creates && !known->has(target))
            rt().hasOtherKeys = true, target->type() == FinalObjectType && !target->structure()->hasBeenDictionary() ? target->convertToDictionary(vm()) : void(), known->set(vm(), target, lent(tupleOf(newDict(), newDict())));
        if (auto* both = asOrNull<PyTuple>(known->get(target)))
            places = asDict(both->at(0)), values = asDict(both->at(1));
    }
    JSString* nameOf(JSValue key) { return !owner ? lastingNameOf(key) : key.isString() && meansAttribute(owner, asStr(key), true) ? asStr(key) : nullptr; }
    Maybe placeOf(JSValue key)
    {
        if (owner)
            return JSValue(nameOf(key)) ?: values;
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
    JSObject* owner { nullptr }; // Of the attributes.
};
static bool hidesTable(const JSObject* object) // Behind methods.
{
    TRY_OR(return tableBehind(const_cast<JSObject*>(object)), isKindOfTable(object));
    for (const JSObject* above = object->structure()->maxOffset() == invalidOffset ? object->getPrototypeDirect().getObject() : object; above && !hasLayoutOfContainer(above); above = above->getPrototypeDirect().getObject()) {
        for (PropertyName name : { names().get, names().has, names().set, names().add, names().deleteKeyword, names().clear, names().size, names().keys, names().iteratorSymbol }) {
            if (JSValue method = above->getDirect(vm(), name); method && !isTranslation(method) && (method.isGetterSetter() ? !descriptorOfForm(method) : isForeign(method)))
                return true;
        }
    }
    return false;
}
static bool isTable(const JSObject* object) { return isKindOfTable(object) && !hidesTable(object); }
static JSValue iteratorFor(JSValue);
static JSValue keysOf(const JSObject* self)
{
    if (auto* object = const_cast<JSObject*>(self); hidesTable(self))
        return toList(TRY(iteratorFor(invokeTwin(object, isMap(object) ? names().keys : names().iteratorSymbol, ID(__iter__)))));
    JSValue names = TRY(namesOfItems(self));
    OtherKeys others(self);
    if (!others.values || (!others.places && !others.owner && others.values->table->hasOnlyStringKeys))
        return names;
    PyDict* rest = newDict();
    PyList* result = newList();
    for (JSValue name : *TRY(toTuple(names)))
        rest->set(name, name);
    PyList* keys = (others.places ?: others.values)->keys();
    for (auto [key, known] : std::views::zip(keys->span(), (others.places ? others.places->values() : keys)->span())) {
        JSValue place = others.places ? known : orNone(others.owner ? others.nameOf(key) : nameOfKey(key));
        TRY(!place.isString() || *rest->pop(place) || (!others.places && !lastingNameOf(key)) ? result->append(key) : !others.places || others.places->pop(key));
    }
    return (!others.places || others.places->merge(rest)) && result->extend(rest) ? result : JSValue();
}
static auto withTable(const JSObject* object, const auto& function) { return object->type() == JSMapType ? function(as<JSMap>(object)) : function(as<JSSet>(object)); }
JSObject* newForeignLike(JSObject* object) { return isMap(object) ? asObject(JSMap::create(vm(), global()->mapStructure())) : JSSet::create(vm(), global()->setStructure()); }

// JavaScript finds what is the same, Python what is equal.
static bool isPlainKey(JSValue key) { return key.isString() || key.isUndefined() || (key.isNumber() ? std::abs(key.asNumber()) <= maxInt52 : (typeOf(key)->tp_hash == identityHash && identityOf(key) == key) || typeOf(key)->tp_hash == hashNotImplemented); }
template<typename T> static Maybe keyIn(T* table, JSValue key, bool adds)
{
    if (table->has(global(), key) || hasError() || !table->size())
        return hasError() ? Maybe() : table->size() ? key : JSValue();
    if (JSValue plain = isPlainKey(key) ? JSValue() : isStr(key) ? asStr(key) : identityOf(key) != key ? identityOf(key) : key.isNull() ? None : hasIndex(key) ? toIndex(key) : typeOf(key)->nb_float ? toFloat(key) : isComplex(key) ? getAttr(key, ID(real)) : JSValue(); plain && table->has(global(), plain) && TRY(equals(key, plain)))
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
static Maybe keyIn(JSObject* table, JSValue key, bool adds = false) { return TRY(willHaveEffects()) && !isKindOfTable(table) ? key : withTable(table, [&]<typename T>(T* table) { return keyIn<T>(table, key, adds); }); }

Maybe findInForeign(JSObject* object, JSValue key, bool needsValue)
{
    if (auto* name = hasOnlyNames(object) && key.isString() ? asString(key)->tryGetValueImpl() : nullptr; name && name->isAtom()) {
        unsigned attributes;
        PropertyOffset offset = object->structure()->get(vm(), static_cast<AtomStringImpl*>(name), attributes);
        if (offset == invalidOffset ? !hasIndexedProperties(object->indexingType()) : !(attributes & PropertyAttribute::AccessorOrCustomAccessorOrValue))
            return profileItem(object, key), offset == invalidOffset ? JSValue() : noted(object->getDirect(offset));
    }
    if (isTable(object))
        return (key = TRY(keyIn(object, key))) && object->type() == JSMapType ? noted(as<JSMap>(object)->get(global(), key)) : key;
    if (hidesTable(object)) {
        key = TRY(keyIn(unproxied(object), key)) ?: key;
        JSValue value = needsValue && isMap(object) ? TRY(noted(invokeTwin(object, names().get, ID(__getitem__), { key }))) : JSValue();
        return unlessNone(value) || TRY(hasKey(object, key)) ? value ?: key : JSValue();
    }
    JSValue place = TRY(OtherKeys(object).placeOf(key));
    if (!place || place.isObject())
        return place ? asDict(place)->find(key) : JSValue();
    Identifier name = *toKey(place);
    Request request = requestForItem(object, name);
    if (JSObject* view = std::exchange(object, holderOf(object)); view != object && object->type() == ProxyObjectType && !TRY(hasOwn(object, name)))
        return JSValue();
    if (!needsValue && object->type() != ProxyObjectType)
        return TRY(hasOwn(object, name)) ? key : JSValue();
    JSValue found = TRY(findProperty(object, name, { }, object->type() != ProxyObjectType));
    if (request.answer && isNone(orNone(found)))
        return noneIf(request.answer != rt().dictSymbol);
    return found && object->type() == ProxyObjectType && (peek(global()->objectPrototype(), name) || isDunder(name.string())) && !TRY(hasOwn(object, name)) ? JSValue() : found;
}

static bool checkExtensible(JSObject* object) { return (object->isExtensible(global()) || hasError() || typeError("the object is not extensible")) && !hasError(); }
bool putInForeign(JSObject* object, JSValue key, JSValue value)
{
    if (isTable(object))
        return key = TRY(keyIn(object, key, true)) ?: lent(key), withTable(object, [&](auto* table) { table->add(global(), key, lent(value)); }), !hasError();
    if (auto* name = hasOnlyNames(object) && key.isString() ? asString(key)->tryGetValueImpl() : nullptr; name && name->isAtom() && !object->structure()->mayBePrototype() && !object->structure()->mayHaveImmutableProperties()) {
        unsigned attributes;
        if (PropertyOffset offset = object->structure()->get(vm(), static_cast<AtomStringImpl*>(name), attributes); offset != invalidOffset && !(attributes & PropertyAttribute::ReadOnlyOrAccessorOrCustomAccessorOrValue))
            return willHaveEffects() && (profileItem(object, key), object->putDirectOffset(vm(), offset, lent(value)), object->structure()->didReplaceProperty(offset), true);
    }
    if (hidesTable(object))
        return key = TRY(keyIn(unproxied(object), key, true)) ?: key, SUCCEEDS(value ? invokeTwin(object, names().set, ID(__setitem__), { key, value }) : invokeTwin(object, names().add, ID(add), { key }));
    bool isName = key.isString() || key.isSymbol();
    OtherKeys others(object, (!isName || (!isView(object) && parseIndex(*toKey(key)))) && !(hasPlainLayout(object) && TRY(findInForeign(object, key, false))));
    TRY(!others.places || others.places->used || keysOf(object));
    JSValue place = TRY(others.placeOf(key));
    if (place.isObject())
        return checkExtensible(holderOf(object)) && asDict(place)->set(key, value) && (!others.places || others.places->setDefault(key, place));
    Identifier name = *toKey(place);
    TRY(key.isSymbol() || !others.places || TRY(hasOwn(holderOf(object), name)) || others.add(key, asStr(place)));
    if (!isName && !others.places && others.values && !TRY(existingKey(others.values, asStr(place)))) {
        Request request { object, others.values, name, Request::Item, key };
        return putProperty(object, name, key, value) && (!(value = TRY(others.values->pop(place))) || others.values->set(key, value));
    }
    bool definesNew = isView(object) || hasPlainLayout(object) || name == names().underscoreProto;
    unsigned attributes = isView(object) && isDunder(name.string()) ? dontEnum : 0;
    Request request = requestForItem(std::exchange(object, holderOf(object)), name);
    return definesNew && !(request.target && name != names().underscoreProto) && !TRY(hasOwn(object, name)) ? define(object, name, value, attributes) : putProperty(object, name, key, value);
}

static bool removeItem(JSObject* object, PropertyName name, JSValue key)
{
    Request request = requestForItem(object, name);
    return putProperty(request.proxy, name, key, { });
}
Maybe popFromForeign(JSObject* object, JSValue key, bool needsValue)
{
    JSValue value = TRY_OR(return hasError() ? Maybe() : JSValue(), findInForeign(object, key, needsValue).value_or(JSValue()));
    if (hidesTable(object))
        return TRY(invokeTwin(object, names().deleteKeyword, ID(pop), { TRY(keyIn(unproxied(object), key)) ?: key })), value;
    if (!isTable(object)) {
        OtherKeys others(object);
        JSValue place = TRY(others.placeOf(key));
        return TRY((place.isObject() ? (!others.places || checkExtensible(object)) && asDict(place)->remove(key) : removeItem(object, *toKey(place), key)) && (!others.places || others.places->pop(key))), value;
    }
    if ((key = TRY(keyIn(object, key))))
        withTable(object, [&](auto* table) { table->remove(global(), key); });
    return TRY(checked(value));
}

bool clearForeign(JSObject* object)
{
    if (isTable(object))
        return willHaveEffects() && (withTable(object, [](auto* table) { table->clear(global()); }), !hasError());
    if (hidesTable(object))
        return SUCCEEDS(invokeTwin(object, names().clear, ID(clear)));
    for (JSValue name : *TRY(toTuple(namesOfItems(object))))
        TRY(removeItem(object, keyOf(name), name) || swallow(ty().KeyError));
    OtherKeys others(object);
    if (others.places)
        return (!others.values->used || checkExtensible(object)) && (others.places->clear(), others.values->clear(), true);
    return !others.values || std::ranges::all_of(others.values->keys()->span(), [&](JSValue key) { return others.nameOf(key) || others.values->pop(key); });
}

static bool hasNamesInOrder(const JSObject* self) { return holderOf(self)->type() == FinalObjectType && !(isView(self) && holderOf(self)->structure()->hasNonEnumerableProperties()); }
ssize sizeOfForeign(const JSObject* self)
{
    if (isTable(self))
        return withTable(self, [](auto* table) { return table->size(); });
    JSObject* object = holderOf(self);
    if (Structure* structure = object->structure(); hasNamesInOrder(self) && !object->inSparseIndexingMode()) {
        auto* storage = hasAnyArrayStorage(object->indexingType()) ? object->butterfly()->arrayStorage() : nullptr;
        ssize elements = storage ? storage->m_numValuesInVector + (storage->m_sparseMap ? storage->m_sparseMap->size() : 0) : std::ranges::count_if(std::views::iota(0U, object->getArrayLength()), [&](unsigned i) { return object->canGetIndexQuickly(i); });
        return structure->propertyTableInOrderOfAddition(vm())->numberOfEnumerableStrings() + elements + (OtherKeys(self).values ?: rt().noCells)->used;
    }
    TRY(mayHaveEffects());
    ErrorSaver saver;
    if (Maybe size = hidesTable(self) ? methodOfJS(object, names().size, ID(__len__)).or_else([&] { return tableBehind(object) && swallow(ty().TypeError) ? findProperty(object, names().size, tableBehind(object)) : Maybe(); }) : None; !size || size->isUInt32())
        return size ? size->asUInt32() : (deferError(), 0);
    return asArray(TRY_OR(return (deferError(), 0), keysOf(self)))->length();
}

bool knowsItsSize(const JSObject* self) { return isTable(self) || (hasNamesInOrder(self) && !hasIndexedProperties(holderOf(self)->indexingType())); }
static JSCell* entriesOf(JSObject* self)
{
    if (isTable(self))
        return withTable(self, [](auto* table) { return table->tryGetStorage(global()); });
    JSObject* object = holderOf(self);
    bool isSparse = hasAnyArrayStorage(object->indexingType()) && object->butterfly()->arrayStorage()->m_sparseMap;
    return hasNamesInOrder(self) && !isSparse && !OtherKeys(self).values ? object->structure()->propertyTableInOrderOfAddition(vm()) : nullptr;
}
static ssize skipRemoved(JSCell* storage, unsigned rehashCount, ssize first, ssize step, ssize count, const auto& isAlive)
{
    auto& known = rt().foreign.removedEntries;
    ssize entry = first;
    while (entry >= 0 && entry < count && !isAlive(entry))
        entry = (known.storage != storage || known.rehashCount != rehashCount || entry < known.first || entry > known.last ? entry : step > 0 ? known.last : known.first) + step;
    if (std::abs(entry - first) > 16 && entry >= 0 && entry < count)
        known = { storage, rehashCount, std::min(first, entry - step), std::max(first, entry - step) };
    return entry;
}

bool ForeignCursor::start(JSObject* object, bool isReversed)
{
    source = object, position = isReversed ? std::numeric_limits<ssize>::min() : 0;
    if (Structure* structure = holderOf(object)->structure(); hasNamesInOrder(object) && structure->canCacheOwnPropertyNames() && !structure->cachedPropertyNames(CachedPropertyNamesKind::EnumerableStrings))
        TRY(ownKeys(holderOf(object)));
    if ((state = entriesOf(object)) || hasError())
        return state;
    PyList* keys = asList(TRY(keysOf(object)));
    if (isCounting(keys))
        std::ranges::for_each(keys->span(), lent<JSValue>), keys = asList(TRY(checked(constructArray(global(), static_cast<ArrayAllocationProfile*>(nullptr), keys->data(), keys->size()))));
    return state = keys, position = 0, !isReversed || keys->reverse();
}

Truth ForeignCursor::next(JSValue& key, JSValue& value, bool needsValue)
{
    TRY(willHaveEffects());
    bool isReversed = position < 0, isInPlace = !isJSArray(state) && state == entriesOf(source);
    if (!isInPlace && !isJSArray(state) && (isReversed || !isTable(source))) {
        DeferGC keepsTable(vm());
        TRY(start(source, isReversed));
        for (ssize i = 0; i < count; ++i)
            isJSArray(state) ? ++position : TRY(next(key, value, false));
        isInPlace = true;
    }
    if (isJSArray(state))
        return position < asArray(state)->length() && (value = TRY(findInForeign(source, key = asArray(state)->getIndexQuickly(position++), needsValue)), true);
    ssize step = isReversed ? -1 : 1, at = isReversed ? -2 - position : position;
    auto isAt = [&](ssize found) { return position = isReversed ? -1 - found : found + 1, true; };
    if (isTable(source)) {
        return withTable(source, [&]<typename T>(T*) {
            if (ssize used = isInPlace ? T::Helper::usedEntryCount(*state) : 0; isInPlace && (at = skipRemoved(state, 0, std::min(at, used - isReversed), step, used, [&](ssize i) { return T::Helper::isAlive(vm(), *state, i); })) < 0)
                return false;
            auto entry = T::Helper::transitAndNext(vm(), *state, at);
            return entry.storage && (state = entry.storage, key = entry.key, value = entry.value ?: key, isAt(entry.entry));
        });
    }
    constexpr ssize firstName = 1LL << 32;
    JSObject* object = holderOf(source);
    auto nextElement = [&] {
        for (at = std::min<ssize>(at, object->getArrayLength() - ssize { isReversed }); at >= 0 && at < object->getArrayLength(); at += step) {
            if (object->canGetIndexQuickly(static_cast<unsigned>(at)))
                return value = noted(object->getIndexQuickly(at)), key = jsString(vm(), vm().numericStrings.add(static_cast<unsigned>(at))), isAt(at);
        }
        return false;
    };
    if (at < firstName && (nextElement() || isReversed))
        return at >= 0;
    auto* names = static_cast<PropertyTable*>(state);
    ssize used = names->numberOfEntriesWithRemovedOnes(), index = std::min(std::max<ssize>(at - firstName, 0), used - isReversed) - step;
    do {
        if ((index = skipRemoved(names, names->rehashCount(), index + step, step, used, [&](ssize i) { return names->keyOfEntry(i + 1); })) < 0 || index >= used)
            return isReversed && nextElement();
    } while (names->isUnlisted(names->entryAt(index + 1)));
    auto entry = names->entryAt(index + 1);
    auto* strings = used == names->numberOfEnumerableStrings() ? object->structure()->cachedPropertyNames(CachedPropertyNamesKind::EnumerableStrings) : nullptr;
    key = strings ? strings->get(index) : strOf(entry.key()), isAt(firstName + index);
    return value = !needsValue ? key : entry.attributes() & PropertyAttribute::AccessorOrCustomAccessorOrValue ? TRY(findInForeign(source, key)) : noted(object->getDirect(entry.offset())), true;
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

static JSValue inspect(JSValue value) { return willHaveEffects() ? checked(embedder.inspect(global(), lent(value))) : JSValue(); }
SLOT(js_object, tp_repr)(JSObject* self)
{
    ReprGuard guard(self);
    if (rt().ownsVM || (guard.isRecursive && (!self->isCallable() || derivesFromPython(self))))
        return ty().object->tp_repr(self);
    if (JSObject* first = firstOfPython(unproxied(self)); isForeign(unproxied(self)) && !(first && ownerOfPrototype(first) && isInstanceOf(self, ownerOfPrototype(first))))
        return inspect(self);
    JSValue key = supportAttr(ID(custom));
    return isCallable(TRY(methodOfJS(self, *toKey(key), ID(__repr__)))) ? runTwin(twinOf(key, ID(__repr__)), { self }) : ty().object->tp_repr(self);
}
SLOT(js_object, tp_str)(JSObject* self)
{
    JSValue method = TRY(methodOfJS(self, names().toString, ID(__str__)));
    JSValue original = method && hidesTable(self) ? inherited(unproxied(self), names().toString) : method;
    return !method || original == global()->objectProtoToStringFunction() || original == global()->arrayProtoToStringFunction() ? reprObject(self) : str(TRY(callFound(method, self, { })));
}
SLOT(js_object, mp_subscript)(JSObject* self, JSValue key)
{
    Identifier name = TRY(toKey(key));
    JSValue found = TRY(findProperty(self, name));
    return !found ? isForeign(self) || key.isCell() ? keyError(key) : typeError("'%.200s' object is not subscriptable", self) : peek(self, name) && !key.isSymbol() ? found : bindThis(found, self);
}
SLOT(js_object, mp_ass_subscript)(JSObject* self, JSValue key, JSValue value) { return isForeign(self) || !lookUpPastJS(typeOf(self), ID(__getitem__)) ? putProperty(self, TRY(toKey(key)), key, value) : typeError(value ? "'%.200s' object does not support item assignment" : "'%.200s' object doesn't support item deletion", self); }
Maybe itemOfClass(JSValue type, JSValue key) { return key.isString() || key.isSymbol() ? bindThis(TRY(findProperty(asObject(type), *toKey(key))), type) : JSValue(); }
CLASSMETHOD(js_object, __class_getitem__, "($type, item, /)")(PyType* type, JSValue item) { return newGenericAlias(type, item); }
GETTER(js_object, __dict__)(JSValue self) { return shownTypeOf(self)->hasDict() ? genericGetDict(self) : attributeError("'%T' object has no attribute '__dict__'", self); }
SETTER(js_object, __dict__)(JSValue self, JSValue value) { return genericSetDict(self, value ?: newDict()); }
GETTER(js_object, __weakref__)(JSValue self) { return firstWeakRefTo(self); }
DEF(js_object, __reduce_ex__, "($self, protocol, /)")(JSObject* self, int protocol)
{
    bool isBare = !isForeign(self) || hasPlainLayout(unproxied(self)) || typeOf(self)->layout.classInfo != PyInstance::info() || typeOf(self)->lookup(ID(__reduce__)) != ty().object->lookup(ID(__reduce__));
    self->structure()->forEachProperty(vm(), [&](auto& entry) { return isBare &= !isForeign(self) || !(self->structure()->isBrandedStructure() || (PropertyName(entry.key()).isPrivateName() && entry.key()->startsWith('#'))); });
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
GETTER(js_Callable, __mro_entries__)(JSValue self)
{
    static constexpr MethodDef method { "__mro_entries__", [](JSValue self, const Args&) -> JSValue { return tupleOf(TRY(typeOfInstances(self))); } };
    return isConstructorOfJS(self) ? newBuiltin(method, self) : attributeError("%R is not a constructor", self);
}
DEF(js_Callable, __instancecheck__, "($self, instance, /)")(JSObject* self, JSValue instance) { return isConstructorOfJS(self) || hasPrototype(self) || peek(self, names().hasInstanceSymbol) ? pyBool(isInstanceForJS(instance, lent(self))) : pyBool(realIsInstance(instance, self)); }
DEF(js_Callable, __subclasscheck__, "($self, subclass, /)")(JSValue self, JSValue subclass) { return pyBool(isConstructorOfJS(self) ? isSubclass(subclass, TRY(typeOfInstances(self))) : realIsSubclass(subclass, self)); }

static bool hasOwnStatic(JSObject* function, JSValue name) { return peek(function, keyOf(name)) && !isAutomatic(function, keyOf(name)); }
static JSObject* originalOf(JSObject* function) { return function->type() == ProxyObjectType ? nullptr : standsForType(function) ? asObject(properType(function)) : wrappedBy(function); }
static JSValue getInPlaceOf(JSObject* original, JSObject* function, JSValue name)
{
    if (JSValue found = hasOwnStatic(function, name) ? JSValue() : getAttr(original, name); found || (hasError() && !(errorMatches(ty().AttributeError) && canBeFound(function, keyOf(name)) && swallow(ty().AttributeError))))
        return reboundTo(function, TRY(found));
    return reboundTo(function, bindThis(TRY(getProperty(function, keyOf(name))), function));
}
static bool setInPlaceOf(JSObject* original, JSObject* function, JSValue name, JSValue value)
{
    if (!hasOwnStatic(function, name))
        return setAttr(original, name, value);
    if (isType(original) && TRY(asType(original)->dict()->find(name)))
        TRY(setAttr(original, name, value) && (!value || (value = getAttr(original, name))));
    return putProperty(function, keyOf(name), name, value);
}

// Of a class, or of an object of Python that it cannot pass for.
SLOT(js_Proxy, tp_getattro)(JSObject* self, JSValue name)
{
    if (ownerOfAttributes(self) && isStr(name))
        return getThroughProxy(self, name, Request::Attribute);
    if (JSObject* original = isStr(name) ? originalOf(self) : nullptr; original && (isType(original) || keyOf(name) != keyOf(ID(__call__))))
        return getInPlaceOf(original, self, name);
    if (mayBeForeignClass(self) && isStr(name) && keyOf(name) == keyOf(ID(__dict__)))
        return instanceDict(self);
    TRY_OR(return genericGetAttr(self, name), standsForType(self) && isStr(name));
    JSObject* target = unproxied(self);
    bool isTrapped = keyOf(name) != keyOf(ID(__class__)) && mayTrap(self, { &names().get });
    JSValue found = isTrapped ? TRY(findProperty(self, keyOf(name))) : JSValue();
    if (isTrapped && !found && (target->hasProperty(global(), keyOf(name)) || hasError()))
        return hasError() ? JSValue() : attributeError("type object '%.50s' has no attribute '%U'", asType(target), name);
    auto isForAllFunctions = [&](SlotOfJS slot = { }) { return global()->functionPrototype()->getPropertySlot(global(), keyOf(name), slot) && slot.isValue() && found == slot.getPureResult(); };
    if (found && found != peek(target, keyOf(name)) && !isForAllFunctions())
        return reboundTo(self, bindThis(found, self));
    return reboundTo(self, TRY(getAttr(target, name)));
}
SLOT(js_Proxy, tp_setattro)(JSObject* self, JSValue name, JSValue value)
{
    if (ownerOfAttributes(self) && isStr(name))
        return setThroughProxy(self, name, value, Request::Attribute);
    if (self->type() != ProxyObjectType && isForeign(self) && isStr(name))
        return originalOf(self) ? setInPlaceOf(originalOf(self), self, name, value) : setForeignAttr(self, name, value) || (errorMatches(ty().KeyError) && attributeError("'%.100s' object has no attribute '%U'", self, name));
    TRY_OR(return genericSetAttr(self, name, value), standsForType(self) && isStr(name));
    JSObject* target = unproxied(self);
    if (isDataDescriptor(orNone(typeOf(target)->lookup(name))) || !mayTrap(self, { value ? &names().set : &names().deleteProperty, &names().defineProperty, &names().getOwnPropertyDescriptor }))
        return setAttr(target, name, value);
    return setForeignAttr(self, name, value) || (errorMatches(ty().KeyError) && attributeError("type object '%.50s' has no attribute '%U'", asType(target), name));
}
SLOT(js_Proxy, tp_richcompare)(JSValue self, JSValue other, CompareOp op) { return objectRichCompare(wrappedBy(self) ?: properType(self), wrappedBy(other) ?: properType(other), op); }
SLOT(js_Proxy, tp_hash)(JSValue self) { return ty().object->tp_hash(wrappedBy(self) ?: properType(self)); }

static Symbol* symbolOf(JSValue self) { return self.isSymbol() ? asSymbol(self) : self.inherits<SymbolObject>() ? as<SymbolObject>(self)->internalValue() : nullptr; }
SLOT(js_Symbol, tp_repr)(JSValue self) { return symbolOf(self) ? newStr(makeString("Symbol("_s, StringView(symbolOf(self)->uid()), ')')) : ty().object->tp_repr(self); }
DEF(js_Symbol, __reduce__, "($self, /)")(JSValue self) { return symbolOf(self) && symbolOf(self)->uid().symbolRegistry() ? tupleOf(supportAttr(ID(_symbol)), tupleOf(strOf(&symbolOf(self)->uid()))) : typeError("cannot pickle %R", self); }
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
    bool isDone = TRY(cachedProperty(result.asCell(), ID(done)) ?: getProperty(result, names().done)).toBoolean(global());
    JSValue value = TRY(noted(cachedProperty(result.asCell(), ID(value))) ?: getProperty(result, names().value));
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
static JSValue iteratorFor(JSValue iterator)
{
    if (!iterator || !isForeign(iterator))
        return iterator;
    auto* result = make<PyJSIterator>(TYPE(js_iterator));
    result->iterator = iterator;
    result->nextMethod = TRY(getProperty(iterator, names().next));
    return result;
}
SLOT(js_Iterable, tp_iter)(JSObject* self) { return iteratorFor(invokeTwin(self, names().iteratorSymbol, ID(__iter__))); }

PY_TYPE(js_Iterator, "js.Iterator", PyInstance, object, BaseType)
SLOT(js_Iterator, tp_iter)(JSObject* self)
{
    JSValue method = orNone(TRY(methodOfJS(self, names().iteratorSymbol, ID(__iter__))));
    if (JSValue iterator = method == global()->iteratorProtoSymbolIteratorFunction() ? self : callFound(method, self, { }); iterator != self)
        return iteratorFor(iterator);
    return isForeign(self) && typeOf(self)->tp_finalize ? watch(self) : void(), self;
}
SLOT(js_Iterator, tp_iternext)(JSObject* self)
{
    JSValue method = self->structure()->typeInfo().involvesPython() ? JSValue() : cachedProperty(self, ID(next));
    return valueOfResult(method ? callJS(method, self, { }) : invokeTwin(self, names().next, ID(__next__)));
}

PY_TYPE(js_Elements, "js.Elements", PyInstance, object, BaseType)
CONSTANT(js_Elements, __imitates__, ty().list)
USE_SLOT(js_Elements, tp_hash, hashNotImplemented)
SLOT(js_Elements, tp_repr)(JSValue self)
{
    ReprGuard guard(self);
    TRY_OR(return STR("[...]"), !guard.isRecursive);
    StrBuilder builder;
    const char* separator = "[";
    FOR_EACH(item, newSequenceIterator(self), true)
        TRY((builder.append(std::exchange(separator, ", ")), builder.appendRepr(item)));
    return builder.append(*separator == '[' ? "[]" : "]"), builder.finish();
}
USE_SLOT(js_Elements, tp_iter, newSequenceIterator)
DEF(js_Elements, __reversed__, "($self, /)")(JSValue self) { return PyIndexIterator::create(TYPE(reversed), self, TRY(length(self)) - 1); }
SLOT(js_Elements, sq_length)(JSValue self) { return std::max<ssize>(TRY(toSize(TRY(willHaveEffects() ? getProperty(self, names().length) : JSValue()), ty().OverflowError)), 0); }
USE_SLOT(js_Elements, mp_length, js_Elements_sq_length)
SLOT(js_Elements, sq_item)(JSValue self, ssize i) { return isValidIndex(i, TRY(js_Elements_sq_length(self))) ? noted(checked(self.get(global(), static_cast<uint64_t>(i)))) : indexError("list index out of range"); }
SLOT(js_Elements, mp_subscript)(JSValue self, JSValue key)
{
    if (ssize i = hasIndex(key) ? TRY(toSize(key, ty().IndexError)) : 0; hasIndex(key))
        return js_Elements_sq_item(self, i < 0 ? i + TRY(js_Elements_sq_length(self)) : i);
    if (!isSlice(key))
        return TRY(lastResort(identityOf(self), key)) ?: typeError("list indices must be integers or slices, not %.200s", key);
    auto range = TRY(as<PySlice>(key)->unpack());
    PyList* result = newList();
    for (ssize i = 0, count = range.adjust(TRY(js_Elements_sq_length(self))); i < count; ++i)
        TRY(result->append(TRY(checked(self.get(global(), static_cast<uint64_t>(range.start + i * range.step))))));
    return result;
}
PyList* elementsOf(JSValue self)
{
    PyList* result = newList();
    for (uint64_t i = 0; std::cmp_less(i, TRY(js_Elements_sq_length(self))); ++i)
        TRY(result->append(TRY(checked(self.get(global(), i)))));
    return result;
}
SLOT(js_Elements, tp_richcompare)(JSValue self, JSValue other, CompareOp op) { return ty().list->tp_richcompare(TRY(elementsOf(self)), other, op); }
SLOT(js_Elements, sq_concat)(JSValue self, JSValue other) { return ty().list->sq_concat(TRY(elementsOf(self)), other); }
SLOT(js_Elements, sq_repeat)(JSValue self, ssize count) { return ty().list->sq_repeat(TRY(elementsOf(self)), count); }
static bool putElement(JSValue self, uint64_t i, JSValue value) { return putProperty(asObject(self), Identifier::from(vm(), i), None, value); }
static bool putLength(JSValue self, ssize size) { return putProperty(asObject(self), names().length, None, pyInt(size)); }
static bool appendElement(JSValue self, JSValue value)
{
    ssize size = TRY(js_Elements_sq_length(self));
    return putElement(self, size, value) && putLength(self, size + 1);
}
static JSValue onCopy(JSValue self, JSString* name, const Args& args)
{
    PyList* old = TRY(elementsOf(self));
    PyList* copy = TRY(old->slice(0, old->size()));
    auto writeBack = [&] -> bool {
        for (ssize i = 0; i < copy->size(); ++i)
            TRY((i < old->size() && old->at(i) == copy->at(i)) || putElement(self, i, copy->at(i)));
        return old->size() == copy->size() || putLength(self, copy->size());
    };
    JSValue result = applyTo(ty().list->lookup(name), copy, args);
    return (result ? writeBack() : (ErrorSaver(), writeBack())) ? result : JSValue();
}
NEW(js_Elements)(PyType*, const Args& args) { return apply(ty().list, args); }
INIT(js_Elements, "(*args, **kwargs)")(JSValue self, const Args& args) { return SUCCEEDS(onCopy(self, ID(__init__), args)); }
SLOT(js_Elements, sq_contains)(JSValue self, JSValue value) { return contains(newSequenceIterator(self), value); }
SLOT(js_Elements, sq_ass_item)(JSValue self, ssize i, JSValue value)
{
    TRY(isValidIndex(i, TRY(js_Elements_sq_length(self))) || indexError("list assignment index out of range"));
    return value ? putElement(self, i, value) : SUCCEEDS(onCopy(self, ID(__delitem__), { pyInt(i) }));
}
SLOT(js_Elements, mp_ass_subscript)(JSValue self, JSValue key, JSValue value)
{
    if (ssize i = hasIndex(key) ? TRY(toSize(key, ty().IndexError)) : 0; hasIndex(key))
        return js_Elements_sq_ass_item(self, i < 0 ? i + TRY(js_Elements_sq_length(self)) : i, value);
    return SUCCEEDS(value ? onCopy(self, ID(__setitem__), { key, value }) : onCopy(self, ID(__delitem__), { key }));
}
SLOT(js_Elements, sq_inplace_concat)(JSValue self, JSValue other)
{
    JSValue iterator = TRY(iter(other.isObject() && unproxied(asObject(other)) == unproxied(asObject(self)) ? TRY(elementsOf(self)) : shownTypeOf(other) == ty().list ? TRY(toList(other)) : other));
    TRY(lengthHint(other, 0));
    FOR_EACH(item, iterator, true)
        TRY(appendElement(self, item));
    return self;
}
SLOT(js_Elements, sq_inplace_repeat)(JSValue self, ssize count) { return onCopy(self, ID(__imul__), { pyInt(count) }) ? self : JSValue(); }
DEF(js_Elements, __reduce__, "($self, /)")(JSValue self) { return tupleOf(ty().list, emptyTuple(), None, newSequenceIterator(self)); }
DEF(js_Elements, append, "($self, /, *args, **kwargs)")(JSValue self, const Args& args) { return args.size() == 1 && !args.keywords ? noneIf(appendElement(self, args[0])) : onCopy(self, ID(append), args); }
DEF(js_Elements, extend, "($self, /, *args, **kwargs)")(JSValue self, const Args& args) { return args.size() == 1 && !args.keywords ? noneIf(!!js_Elements_sq_inplace_concat(self, args[0])) : onCopy(self, ID(extend), args); }
DEF(js_Elements, pop, "($self, /, *args, **kwargs)")(JSValue self, const Args& args)
{
    ssize size = args.isEmpty() ? TRY(js_Elements_sq_length(self)) : 0;
    JSValue result = TRY(size ? js_Elements_sq_item(self, size - 1) : onCopy(self, ID(pop), args));
    return !size || putLength(self, size - 1) ? result : JSValue();
}
DEF(js_Elements, clear, "($self, /, *args, **kwargs)")(JSValue self, const Args& args) { return onCopy(self, ID(clear), args); }
DEF(js_Elements, copy, "($self, /, *args, **kwargs)")(JSValue self, const Args& args) { return onCopy(self, ID(copy), args); }
DEF(js_Elements, count, "($self, /, *args, **kwargs)")(JSValue self, const Args& args) { return onCopy(self, ID(count), args); }
DEF(js_Elements, index, "($self, /, *args, **kwargs)")(JSValue self, const Args& args) { return onCopy(self, ID(index), args); }
DEF(js_Elements, insert, "($self, /, *args, **kwargs)")(JSValue self, const Args& args) { return onCopy(self, ID(insert), args); }
DEF(js_Elements, remove, "($self, /, *args, **kwargs)")(JSValue self, const Args& args) { return onCopy(self, ID(remove), args); }
DEF(js_Elements, reverse, "($self, /, *args, **kwargs)")(JSValue self, const Args& args) { return onCopy(self, ID(reverse), args); }
DEF(js_Elements, sort, "($self, /, *args, **kwargs)")(JSValue self, const Args& args) { return onCopy(self, ID(sort), args); }

PY_TYPE(js_Thenable, "js.Thenable", PyInstance, object, BaseType)
SLOT(js_Thenable, am_await)(JSValue self) { return lookUpPastJS(typeOf(self), ID(__await__)) ? runTwin(twinOf(ID(then), ID(__await__)), { self }) : willHaveEffects() ? awaitPromise(as<JSPromise>(TRY(checked(JSPromise::resolvedPromise(global(), lent(self)))))) : JSValue(); }
JSValue goOnAwaiting(JSObject* object)
{
    JSWeakMap* known = WEAK_MAP;
    auto* promise = as<JSPromise>(known->has(object) ? known->get(object) : TRY(checked(JSPromise::resolvedPromise(global(), lent(object)))));
    promise->status() == JSPromise::Status::Pending && promise != object ? known->set(vm(), object, promise) : void(known->remove(object));
    return awaitPromise(promise);
}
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

// The environment

extern "C" char** environ;
static std::atomic<bool> arePublished;
static thread_local bool isSetByPython;
static bool forEachVariable(JSGlobalObject* realm, JSValue variables, const ScopedLambda<void(const String& name, const String& valueOrNull)>& visit)
{
    auto scope = DECLARE_THROW_SCOPE(realm->vm());
    PropertyNameArrayBuilder names(realm->vm(), PropertyNameMode::Strings, PrivateSymbolMode::Exclude);
    RETURN_IF_EXCEPTION(scope, false);
    asObject(variables)->methodTable()->getOwnPropertyNames(asObject(variables), realm, names, DontEnumPropertiesMode::Exclude);
    RETURN_IF_EXCEPTION(scope, false);
    for (auto& name : names) {
        JSValue value = variables.get(realm, name);
        RETURN_IF_EXCEPTION(scope, false);
        String text = value.isUndefined() ? String() : value.toWTFString(realm);
        RETURN_IF_EXCEPTION(scope, false);
        visit(name.string(), text);
    }
    return true;
}
bool publishVariables(JSGlobalObject* realm)
{
    GoingByResults goingByResults(realm->vm());
    UncheckedKeyHashMap<String, std::string_view> inherited;
    auto decoded = [](std::string_view text) { return String::fromUTF8ReplacingInvalidSequences(byteCast<Latin1Character>(std::span(text))); };
    for (char** variable = environ; variable && *variable; ++variable)
        inherited.add(decoded({ *variable, strcspn(*variable, "=") }), *variable);
    TRY_KEEPING(forEachVariable(realm, embedder.variables(realm, false), [&](const String& name, const String& value) {
        if (std::string_view old = inherited.take(name); !value.isNull() && !name.contains(u'\0') && (old.empty() || decoded(old.substr(old.find('=') + 1)) != value))
            setenv(name.utf8().legacyCStringPointer(), value.utf8().legacyCStringPointer(), 1);
    }));
    for (std::string_view removed : inherited.values())
        unsetenv(std::string(removed.substr(0, removed.find('='))).c_str());
    return arePublished = true;
}
bool collectVariables(JSGlobalObject* realm, std::optional<Vector<CString>>& own)
{
    JSValue shown = TRY_KEEPING(!WTF::isMainThread() || publishVariables(realm) ? embedder.variables(realm, true) : JSValue());
    return (WTF::isMainThread() && shown == embedder.variables(realm, false)) || forEachVariable(realm, shown, [&all = own.emplace()](const String& name, const String& value) {
        value.isNull() ? void() : all.append(makeString(name, '=', value).utf8().legacyCStringPointer());
    });
}
static bool adoptTimeZone() // Which a test runner sets without the variable.
{
    Vector<char16_t, 32> zone;
    return getTimeZoneOverride(zone), !zone.isEmpty() && !getenv("TZ") && !setenv("TZ", String(zone.span()).utf8().legacyCStringPointer(), 1);
}
void didSetVariable(const String& name, const String& value)
{
    if (!arePublished || name.contains(u'\0'))
        return;
    if (!isSetByPython)
        value.isNull() ? unsetenv(name.utf8().legacyCStringPointer()) : setenv(name.utf8().legacyCStringPointer(), value.utf8().legacyCStringPointer(), 1);
    if (name == "TZ"_s && (adoptTimeZone(), !isSetByPython))
        attachedThread() && rt().seesJavaScript ? EntryFromOutside(), didChangeTimeZone() : tzset();
}

PY_TYPE(js_Variables, "js.Variables", PyInstance, object, BaseType)
static JSObject* variables(bool asShown = true)
{
    JSValue result = TRY(willHaveEffects() ? noted(checked(embedder.variables(global(), asShown))) : JSValue());
    return isForeign(result) || isAnyDict(result) ? asObject(result) : variables(false);
}
static JSString* decoded(JSValue bytes) { return isBytes(bytes) ? decodeUTF8(asBytesObject(bytes)->span(), "surrogateescape") : typeError("bytes expected, not %T", bytes); }
static JSValue encoded(JSValue text) { return encodeUTF8(TRY(text), "surrogateescape") ?: swallow(ty().UnicodeEncodeError) ? encodeUTF8(text, "replace") : nullptr; }
static PyList* namesOfVariables()
{
    PyList* result = newList();
    return forEachVariable(global(), TRY(variables()), [&](const String& name, const String& value) { value.isNull() || result->append(encoded(jsString(vm(), name))); }), checked(None) ? result : nullptr;
}
SLOT(js_Variables, mp_subscript)(JSValue, JSValue key)
{
    JSValue value = unlessNone(TRY(ownProperty(TRY(variables()), keyOf(TRY(decoded(key))))));
    return value ? encoded(checked(value.toString(global()))) : keyError(key);
}
SLOT(js_Variables, mp_ass_subscript)(JSValue self, JSValue key, JSValue value)
{
    SetForScope scope(isSetByPython, true);
    return (value || js_Variables_mp_subscript(self, key)) && putProperty(TRY(variables()), keyOf(TRY(decoded(key))), key, value ? TRY(decoded(value)) : JSValue());
}
SLOT(js_Variables, mp_length)(JSValue) { return TRY(namesOfVariables())->size(); }
SLOT(js_Variables, tp_iter)(JSValue) { return iter(TRY(namesOfVariables())); }
JSValue sharedVariables() { return rt().seesJavaScript && !rt().ownsVM ? supportAttr(ID(environ)) : JSValue(); }
Maybe ownVariables() { return sharedVariables() && (rt().isInWorker || TRY(variables()) != TRY(variables(false))) ? sharedVariables() : JSValue(); }
bool shareVariables()
{
    TRY_OR(return true, sharedVariables());
    TRY(SUCCEEDS(call(supportAttr(ID(share_variables)))) || swallow(ty().Exception));
    if (!rt().isInWorker && (arePublished = true) && adoptTimeZone())
        didChangeTimeZone();
    return true;
}

bool addForeignTypes(PyModule* module)
{
    static constexpr MethodDef keywords { "new_keywords", [](JSValue, const Args&) -> JSValue { return markAsKeywords(constructEmptyObject(global()), pyInt(0)); } };
    static constexpr MethodDef item { "item", [](JSValue, const Args& args) -> JSValue { return args.size() == 2 && args[0].isObject() ? js_object_mp_subscript(asObject(args[0]), args[1]) : typeError("item() takes an object and a key"); } };
    static constexpr MethodDef put { "put", [](JSValue, const Args& args) -> JSValue { return args.size() == 3 && args[0].isObject() ? noneIf(js_object_mp_ass_subscript(asObject(args[0]), args[1], args[2])) : typeError("put() takes an object, a key and a value"); } };
    static constexpr MethodDef successor { "successor", [](JSValue, const Args& args) -> JSValue { return successorOf(orNone(args.get(0))); } };
    static constexpr MethodDef twin { "new_twin", [](JSValue, const Args& args) -> JSValue { return args.size() == 3 && args[0].isString() && (args[1].isString() || args[1].isSymbol()) ? newTwin(intern(asStr(args[0])), args[1].isString() ? intern(asStr(args[1])) : args[1], unlessNone(args[2])) : typeError("new_twin() takes a name, a key and a function"); } };
    static constexpr MethodDef has { "has_key", [](JSValue, const Args& args) -> JSValue { return args.size() == 2 && args[0].isObject() ? pyBool(hasKey(asObject(args[0]), args[1])) : typeError("has_key() takes an object and a key"); } };
    static constexpr MethodDef iterator { "iterator_for", [](JSValue, const Args& args) -> JSValue { return iteratorFor(orNone(args.get(0))); } };
    static constexpr MethodDef show { "inspect", [](JSValue, const Args& args) -> JSValue { return rt().ownsVM ? reprObject(orNone(args.get(0))) : inspect(orNone(args.get(0))); } };
    for (auto [type, constructor] : { std::pair<PyType*, JSObject*> { TYPE(js_object), global()->objectConstructor() }, { TYPE(js_Symbol), global()->m_symbolConstructor.get() } })
        adopt(type, prototypeOfClass(constructor), constructor), type->mro->set(0, type);
    TYPE(js_object)->flags |= ManagedDict | ManagedWeakRef;
    TYPE(js_method)->involvesJS = TYPE(js_constructor)->involvesJS = TYPE(js_accessor)->involvesJS = TYPE(js_namesake)->involvesJS = true;
    TYPE(js_object)->dictOffset = -1;
    TYPE(js_object)->weakListOffset = TYPE(js_Proxy)->weakListOffset = TYPE(js_method)->weakListOffset = TYPE(js_Symbol)->weakListOffset = -32;
    TYPE(js_object)->layout.allocate = allocateObject;
    for (PyType* type : { TYPE(js_object), TYPE(js_Symbol), TYPE(js_Callable), TYPE(js_Iterable), TYPE(js_Iterator), TYPE(js_Thenable), TYPE(js_Buffer), TYPE(js_Elements), TYPE(js_Variables) })
        TRY(module->add(type));
    return std::ranges::all_of(std::array { &keywords, &item, &put, &successor, &twin, &has, &iterator, &show }, [&](auto* method) { return module->add(method->name, newBuiltin(*method, None)); });
}

#include "PyForeign.inc"

} // namespace JSC::Py
