#include "config.h"
#include "PyInterop.h"

#include "AsyncFunctionPrototype.h"
#include "AsyncGeneratorFunctionPrototype.h"
#include "AsyncGeneratorPrototype.h"
#include "AsyncIteratorPrototype.h"
#include "FrameTracers.h"
#include "FunctionPrototype.h"
#include "GeneratorFunctionPrototype.h"
#include "GeneratorPrototype.h"
#include "HeapIterationScope.h"
#include "IteratorOperations.h"
#include "JSArrayBufferViewInlines.h"
#include "JSIteratorPrototype.h"
#include "JSPromisePrototype.h"
#include "PyTables.h"
#include "SubspaceInlines.h"

// How JavaScript sees the objects of Python.

namespace JSC::Py {

PY_STATIC(support)
PY_STATIC(exported)
JSValue supportAttr(JSString* name) { return asDict(support())->get(name); }
static JSValue stored(JSObject* object, PropertyName key)
{
    unsigned attributes;
    return object->structure()->isQuickPropertyAccessAllowedForEnumeration() ? JSValue() : storedProperty(object, key, attributes);
}
static PropertyName overlayKey() { return &HIDDEN_KEY->uid(); }
JSObject* overlayOf(JSObject* object) { return TRY(stored(object, overlayKey())).getObject(); }

// Exceptions

static void addTraceback(PyException* error, const String& function, CodeBlock* codeBlock, BytecodeIndex index)
{
    TRY_VOID(!codeBlock->unlinkedCodeBlock()->isBuiltinFunction());
    LineColumn position = codeBlock->lineColumnForBytecodeIndex(index);
    String file = codeBlock->ownerExecutable()->sourceURL();
    if (auto& remap = vm().computeLineColumnWithSourcemap())
        remap(vm(), codeBlock->source().provider(), position, file);
    addTraceback(error, newStr(function.isEmpty() ? "<anonymous>"_s : function), newStr(file.isEmpty() ? "<eval>"_s : file), position.line);
}

static void addTraceback(PyException* error, const Vector<StackFrame>& frames, bool onlyCompiled)
{
    PoolScope poolScope;
    for (auto& frame : frames | std::views::filter(&StackFrame::hasLineAndColumnInfo) | std::views::take_while([](auto& frame) { return !frame.codeBlock() || !frame.codeBlock()->isPython(); })) {
        String name = frame.codeType() == FunctionCode ? frame.functionName(vm()) : "<module>"_s;
        if (frame.isCompiledFrame() && !frame.isBuiltinFunction())
            addTraceback(error, newStr(name.isEmpty() ? "<anonymous>"_s : name), newStr(frame.sourceURL(vm())), frame.computeLineAndColumn().line);
        else if (frame.codeBlock() && !onlyCompiled)
            addTraceback(error, name, frame.codeBlock(), frame.bytecodeIndex());
    }
}

void unwindForeignFrame(CallFrame* callFrame)
{
    JSValue error = vm().exceptionForInspection()->value();
    TRY_VOID(hasJSType(error, ErrorInstanceType) && as<PyException>(error)->traceback);
    SuspendExceptionScope suspendException(vm());
    CodeOrigin origin = callFrame->codeOrigin();
    CodeBlock* codeBlock = baselineCodeBlockForOriginAndBaselineCodeBlock(origin, callFrame->codeBlock()->baselineAlternative());
    addTraceback(as<PyException>(error), codeBlock->codeType() == FunctionCode ? String::fromUTF8(codeBlock->inferredName().span()) : "<module>"_s, codeBlock, origin.bytecodeIndex());
}

static PyType* typeOfWrapper(JSValue thrown)
{
    SuspendExceptionScope suspendException(vm());
    PyType* type = isForeign(thrown) ? typeForPrototype(asObject(thrown)->getPrototypeDirect()) : nullptr;
    PyType* derived = type && type->isSubtypeOf(ty().BaseException) ? variantOf(type, Values { { supportAttr(ID(ThrownLikeError)) } }) : nullptr;
    return clearError(), derived ?: asType(supportAttr(ID(Thrown)));
}

static Symbol* counterpartKey() { return HIDDEN_KEY; } // Of what the engine throws for lack of resources.
static void link(JSObject* error, PyException* other) { error->putDirect(vm(), &counterpartKey()->uid(), lent(other), dontEnum), other->putDirect(vm(), &counterpartKey()->uid(), error, dontEnum); }
PyException* exceptionFromThrownValue(JSValue value)
{
    auto* error = static_cast<PyException*>(dynamicDowncast<ErrorInstance>(value));
    if (error && !isForeign(error)) [[likely]]
        return error;
    if (error && (error->isStackOverflowError() || error->isOutOfMemoryError())) {
        if (JSValue known = rt().seesJavaScript ? hidden(error, counterpartKey()) : JSValue())
            return as<PyException>(known);
        auto* result = as<PyException>(error->isOutOfMemoryError() ? exceptionNew(ty().MemoryError, { }) : exceptionNew(ty().RecursionError, { rt().seesJavaScript ? STR("Stack overflow") : format("Stack overflow (used %zu kB)", kilobytesOfStackInUse()) }));
        return rt().depthBelowJS ? link(error, result) : void(), result;
    }
    if (!isException(value))
        return as<PyException>(exceptionNew(rt().seesJavaScript ? typeOfWrapper(value) : ty().SystemError, { value }));
    if (SuspendExceptionScope suspendException(vm()); !error->traceback && error->stackTrace()) {
        DeferGC deferGC(vm());
        addTraceback(error, *error->stackTrace(), false);
    }
    return error;
}
JSValue thrownValueFromException(PyException* error) { return typeOf(error)->isSubtypeOf(asType(supportAttr(ID(Thrown)))) && error->args->size() == 1 ? error->args->at(0) : isForeign(error) ? error : hidden(error, counterpartKey()) ?: error; }

// Around whatever JavaScript makes Python do.
struct EarlierError { // Not all native code stops at once.
    ~EarlierError() { suspended ? clearError() : toThrow && !hasError() ? rt().setException(toThrow) : void(); }
    Exception* toThrow { nullptr }; // When Python has tidied up.
    std::optional<SuspendExceptionScope> suspended { hasError() && !hasStickyError() ? std::optional<SuspendExceptionScope>(std::in_place, vm()) : std::nullopt };
};
struct FromJS : InOrder, EarlierError, EntryFromOutside {
    ALWAYS_INLINE FromJS(bool isCall = false) { ++rt().entriesFromJS, ++rt().depthBelowJS, noticeChangesOfClasses(isCall); }
    ~FromJS()
    {
        --rt().depthBelowJS;
        if (hasResumedContext)
            suspendContext();
        vm().topCallFrame = topCallFrame;
        TRY_VOID(hasError() && !vm().hasPendingTerminationException());
        if (errorMatches(ty().SystemExit) && !frameInfoAt())
            exitProcess(*takeSystemExit());
        PyException* error = takeError();
        if (typeOf(error) == ty().RecursionError && !error->traceback && !overlayOf(error))
            link(createStackOverflowError(global()), error);
        if (DeferGC deferGC(vm()); vm().hasCompiledCode()) {
            // Compiled frames are unwound without telling.
            Vector<StackFrame> frames;
            vm().interpreter.getStackTrace(error, frames, 0, 16);
            addTraceback(error, frames, true);
        }
        toThrow = Exception::create(vm(), lent(thrownValueFromException(error)), Exception::StackCaptureAction::DoNotCaptureStack);
    }
    CallFrame* topCallFrame { vm().topCallFrame };
    bool hasResumedContext { rt().hasPublishedContexts && resumeContext() };
};

// Calling Python

String displayName(JSObject* callee)
{
    if (isTypeCell(callee))
        return String::fromUTF8(as<PyType>(callee)->shortName());
    if (JSValue function = isMethod(callee) ? as<PyMethod>(callee)->function.get() : None; function.isObject() && !isMethod(function))
        return getCalculatedDisplayName(vm(), isForeignMember(function) ? TRY(functionOfForeignMethod(function)) : asObject(function));
    if (auto* function = callee->inherits<PyCallee>() ? static_cast<PyCallee*>(callee)->linked.get() : nullptr; function && function->code->qualname->isString())
        return as<JSString>(function->code->qualname)->tryGetValueWithoutGC();
    return callee->inherits<PyBuiltin>() && static_cast<PyBuiltin*>(callee)->def ? String::fromLatin1(static_cast<PyBuiltin*>(callee)->def->name) : emptyString();
}

JSString* sourceText(JSObject* callee)
{
    FromJS scope;
    JSValue name = TRY(getOptionalAttr(callee, ID(__name__)));
    return format(isType(callee) ? "class %S { [native code] }" : "function %S() { [native code] }", name ?: emptyStr());
}

struct Arity {
    Arity(JSValue callee)
    {
        for (int depth = 0; callee && depth < 16; ++depth)
            callee = lookAt(callee);
        clearError();
    }
    JSValue lookAt(JSValue callee) // And returns what may tell more.
    {
        PyType* type = typeOf(callee);
        if (isFunction(callee)) {
            code = as<PyFunction>(callee)->code();
            required = std::max<ssize>(code->argCount - bound - (as<PyFunction>(callee)->defaults ? as<PyFunction>(callee)->defaults->size() : 0), 0);
            takesKeywords = code->keywordOnlyCount || (code->flags & CO_VARKEYWORDS);
            max = code->flags & CO_VARARGS ? ssizeMax : std::max<ssize>(code->argCount - bound, 0);
            return max == ssizeMax ? TRY(instanceAttr(asObject(callee), ID(__wrapped__))) : JSValue();
        }
        if (const MethodDef* def = isBuiltin(callee) ? as<PyBuiltin>(callee)->def : type == ty().method_descriptor ? --bound, as<PyMethodDescriptor>(callee)->def : nullptr; def && def->convention >= MethodDef::NoArguments)
            return required = max = std::max<ssize>(def->convention - MethodDef::NoArguments - bound, 0), JSValue();
        else if (def)
            return parse(callee);
        if (isMethod(callee) || type->tp_call == slotCall)
            return ++bound, isMethod(callee) ? as<PyMethod>(callee)->function.get() : type->lookup(ID(__call__));
        if (isType(callee) && (asType(callee)->tp_init == slotInit || asType(callee)->tp_new == slotNew))
            return ++bound, getAttr(callee, asType(callee)->tp_init == slotInit ? ID(__init__) : ID(__new__));
        if (callee == ty().dict)
            return max = takesKeywords = true, JSValue();
        if (isType(callee))
            return asType(callee)->slotsFollowDict ? asType(callee)->base : parse(callee);
        if (!strcmp(type->name(), "functools.partial"))
            return bound += TRY(length(TRY(getAttr(callee, ID(args))))), getAttr(callee, ID(func));
        return type->hasDict() && !isForeign(callee) ? TRY(instanceAttr(asObject(callee), ID(__wrapped__))) : JSValue();
    }
    JSValue parse(JSValue callee)
    {
        JSValue signature = TRY(getAttr(callee, ID(__text_signature__)));
        TRY(isStr(signature));
        ssize count = 0;
        for (StringView part : view(asStr(signature)).substring(1).split(',')) {
            if (part = part.trim(isASCIIWhitespace<char16_t>); part.startsWith('*') && !(takesKeywords = part.length() == 1 || part[1] == '*'))
                return { };
            if (takesKeywords)
                break;
            count += isASCIIAlpha(part[0]) || part[0] == '_';
        }
        return max = std::max<ssize>(count - bound, 0), JSValue();
    }
    bool accepts(PyDict* keywords, ssize given)
    {
        TRY_OR(return true, code);
        Values parameters = code->localNames->span().first(code->argCount + code->keywordOnlyCount).subspan(std::min<ssize>(std::max<ssize>(bound + given, code->positionalOnlyCount), code->argCount));
        ssize known = std::ranges::count_if(parameters, [&](JSValue name) { return !!keywords->get(asStr(name)); });
        return (known == keywords->size() || (code->flags & CO_VARKEYWORDS)) && std::ranges::all_of(parameters.first(std::clamp<ssize>(required - given, 0, parameters.size())), [&](JSValue name) { return !!keywords->get(asStr(name)); });
    }
    PyCode* code { nullptr };
    ssize bound { 0 }, required { 0 }, max { ssizeMax };
    bool takesKeywords { false };
};

static JSValue startIfCoroutine(JSValue result) { return result && isCoroutine(result) ? promiseFor(result) : lent(result); }
static JSValue withFittingArguments(JSValue callee, Values given, const auto& function, bool isBound = false)
{
    TRY(checkSignals());
    Arity arity(isBound ? newMethod(callee, None, true) : callee);
    ArgsBuffer buffer;
    ssize count = given.size();
    PyDict* keywords = count && hasKeywords(given.back()) ? TRY(keywordsIn(asObject(given.back()))) : nullptr;
    bool endsWithKeywords = count && (keywords ? arity.accepts(keywords, count - 1) : arity.takesKeywords && count - 1 == arity.max && isExactDict(given.back()));
    if (count < arity.required && !endsWithKeywords) {
        for (ssize i = 0; i < arity.required; ++i)
            buffer.values.appendWithCrashOnOverflow(i < count ? given[i] : None);
        return function(spanOf(buffer.values));
    }
    TRY_KEEPING(buffer.initialize(given.first(std::min(count - endsWithKeywords, arity.max)), endsWithKeywords ? keywords ?: asDict(given.back()) : nullptr));
    return function(buffer.args);
}
static Values argumentsOf(CallFrame* callFrame) { return { callFrame->addressOfArgumentsStart(), callFrame->argumentCount() }; }
static bool takesExactly(JSValue callee, Values given, bool isBound) { return isFunction(callee) && as<PyFunction>(callee)->code()->argCount == std::ssize(given) + isBound && (given.empty() || !hasKeywords(given.back())); }
static JSValue callWithSelf(JSValue callee, JSValue self, Values given)
{
    if (takesExactly(callee, given, !!self))
        return startIfCoroutine(callFunction(as<PyFunction>(callee), self, given));
    return startIfCoroutine(withFittingArguments(callee, given, [&](const Args& args) { return self ? applyWithSelf(callee, self, args) : apply(callee, args); }, !!self));
}

JSValue callFromJS()
{
    FromJS scope(true);
    JSValue callee = scope.topCallFrame->jsCallee();
    if (JSValue self = scope.topCallFrame->thisValue(); hasJSType(self, FinalObjectType) && isTypeCell(callee) && typeOf(self)->isDefinedInJS && isInstanceOf(self, asType(callee))) // Base.call(this)
        return withFittingArguments(callee, argumentsOf(scope.topCallFrame), [&](const Args& args) { return initializeAs(asType(callee), asObject(self), args) ? self : JSValue(); });
    return isMethod(callee) ? callWithSelf(as<PyMethod>(callee)->function, as<PyMethod>(callee)->self, argumentsOf(scope.topCallFrame)) : callWithSelf(callee, { }, argumentsOf(scope.topCallFrame));
}

bool initializeAs(PyType* type, JSObject* object, const Args& args) { return type->tp_init == slotInit ? checkInitResult(applyWithSelf(TRY(getAttr(type, ID(__init__))), object, args)) : type->tp_init == objectInit || type->tp_init(object, args); }
static JSValue constructFromJS(CallFrame* callFrame)
{
    PyType* callee = asType(callFrame->jsCallee());
    JSObject* existing = takeObjectToConstruct(vm(), asObject(callFrame->newTarget()));
    JSValue prototype = isType(callFrame->newTarget()) ? prototypeFor(asType(callFrame->newTarget())) : TRY(checkSignals() ? getProperty(callFrame->newTarget(), names().prototype) : JSValue());
    PyType* type = isType(callFrame->newTarget()) ? asType(callFrame->newTarget()) : TRY(typeForPrototype(prototype));
    JSValue result = TRY(withFittingArguments(!existing && type->isSubtypeOf(callee) && isConstructedByPython(type) ? type : callee, argumentsOf(callFrame), [&](const Args& args) -> JSValue {
        if (existing && isInstanceOf(existing, callee))
            return initializeAs(callee, existing, args) ? successorOf(existing) : JSValue();
        if (type == callee || !type->isSubtypeOf(callee))
            return apply(callee, args);
        bool hasAskedMetatype = rt().superCall == std::pair<PyType*, PyType*> { type, nullptr };
        SetForScope superCall(rt().superCall, std::pair { type, callee });
        return hasAskedMetatype ? typeCallThroughSlots(type, args) : type->metatype->tp_call(type, args);
    }));
    JSObject* object = TRY(lent(result).toObject(global()));
    return !type->isSubtypeOf(callee) && prototype.isObject() && isExactly(result, callee) && object->setPrototype(vm(), global(), prototype), checked(object);
}

template<JSValue function(CallFrame*)> static EncodedJSValue JSC_HOST_CALL_ATTRIBUTES host(JSGlobalObject*, CallFrame* callFrame)
{
    FromJS scope(true);
    return JSValue::encode(lent(function(callFrame)));
}
std::optional<EncodedJSValue> initializeInstead(VM& vm, CallFrame* callFrame)
{
    auto [object, target] = vm.pythonRuntime->objectToConstruct;
    TRY(object && target == callFrame->newTarget() && isInstanceOf(object, asType(callFrame->jsCallee())));
    return host<constructFromJS>(global(), callFrame);
}
JSValue itemsOfDict(JSValue value) { return isNativeDict(value) && !asObject(value)->hasProperty(global(), names().iteratorSymbol) && !hasError() ? FromJS(), lent(callMethod(value, ID(items))) : value; }
static JSC_DECLARE_HOST_FUNCTION(callFromJSHost);
JSC_DEFINE_HOST_FUNCTION(callFromJSHost, (JSGlobalObject*, CallFrame*))
{
    return JSValue::encode(callFromJS());
}

static CallData nativeCallData(NativeFunction function)
{
    CallData callData;
    callData.type = CallData::Type::Native;
    callData.native.function = toTagged(function);
    callData.native.isBoundFunction = callData.native.isWasm = false;
    return callData;
}
CallData JSView::getCallData(JSCell* cell) { return cell->type() == PyCallableType || typeOf(cell)->tp_call ? nativeCallData(callFromJSHost) : CallData(); }
CallData PyType::getConstructData(JSCell*) { return nativeCallData(host<constructFromJS>); }

// Descriptors

static Symbol* descriptorKey() { return HIDDEN_KEY; }
static JSValue thisOf(CallFrame* callFrame) { return callFrame->thisValue().toThis(global(), ECMAMode::strict()); }
static JSValue callDescriptor(CallFrame* callFrame) { return callWithSelf(hidden(callFrame->jsCallee(), descriptorKey()), thisOf(callFrame), argumentsOf(callFrame)); }
static JSValue getByDescriptor(CallFrame* callFrame)
{
    JSValue descriptor = hidden(callFrame->jsCallee(), descriptorKey()), self = thisOf(callFrame);
    PyType* owner = isType(self) ? asType(self) : self.isObject() ? ownerOfPrototype(asObject(self)) : nullptr;
    auto get = TRY_OR(return descriptor, typeOf(descriptor)->tp_descr_get);
    return get(descriptor, owner ? JSValue() : self, owner ?: typeOf(self)) ?: noneIf(swallow(ty().AttributeError));
}
static JSValue setByDescriptor(CallFrame* callFrame)
{
    JSValue descriptor = hidden(callFrame->jsCallee(), descriptorKey());
    return noneIf(!isDataDescriptor(descriptor) || typeOf(descriptor)->tp_descr_set(descriptor, thisOf(callFrame), callFrame->argument(0)));
}
JSValue formOf(JSValue descriptor)
{
    JSWeakMap* known = WEAK_MAP;
    if (JSValue form = known->get(descriptor.asCell()); form.isCell())
        return form;
    auto create = [&](NativeFunction function, unsigned length, const String& name = { }) {
        JSObject* result = JSFunction::create(vm(), global(), length, name, function, ImplementationVisibility::Private);
        return result->putDirect(vm(), &descriptorKey()->uid(), lent(descriptor), dontEnum), result;
    };
    bool isWritable = isInstanceOf(descriptor, ty().property) ? !!unlessNone(as<PyProperty>(descriptor)->setter) : isDataDescriptor(descriptor);
    JSValue name = typeOf(descriptor)->has(MethodDescriptor) || takesSelf(descriptor) ? getOptionalAttr(descriptor, ID(__name__)).value_or(JSValue()) ?: (clearError(), None) : JSValue();
    JSValue form = name ? create(host<callDescriptor>, std::max<ssize>(Arity(descriptor).required - 1, 0), isStr(name) ? view(asStr(name)).toString() : String())
        : JSValue(GetterSetter::create(vm(), global(), create(host<getByDescriptor>, 0), isWritable ? create(host<setByDescriptor>, 1) : nullptr));
    return known->set(vm(), descriptor.asCell(), form), form;
}
JSValue descriptorOfForm(JSValue form)
{
    if (form && form.isGetterSetter())
        form = as<GetterSetter>(form)->getter();
    return form && hasJSType(form, JSFunctionType) && as<JSFunction>(form)->isHostFunction() ? hidden(asObject(form), descriptorKey()) : JSValue();
}

// Prototypes

static bool refuse(ASCIILiteral message, bool shouldThrow)
{
    auto scope = DECLARE_THROW_SCOPE(vm());
    return JSC::typeError(global(), scope, shouldThrow, message);
}
static JSValue baseOf(PyType* type) { return type->base && type->base != ty().object ? type->base : type->getPrototypeDirect(); }
bool leadsTo(JSValue first, JSObject* object)
{
    for (unsigned depth = 0; first.isObject() && first != object && depth < JSObject::maximumPrototypeChainDepth; ++depth)
        first = isTypeCell(first) ? baseOf(asType(first)) : asObject(first)->getPrototypeDirect();
    return first == object;
}

struct PyPrototype : JSNonFinalObject {
    PY_CELL(PyPrototype, JSNonFinalObject)
    PY_FIELDS(Unowned<PyType*>, owner, JSObject*, above) // The first that JavaScript has defined.
    PyPrototype(VM& vm, Structure* structure) : Base(vm, structure) { }
    static bool getOwnPropertySlot(JSObject*, JSGlobalObject*, PropertyName, PropertySlot&);
    static bool put(JSCell*, JSGlobalObject*, PropertyName, JSValue, PutPropertySlot&);
    static bool deleteProperty(JSCell*, JSGlobalObject*, PropertyName, DeletePropertySlot&);
    static bool defineOwnProperty(JSObject*, JSGlobalObject*, PropertyName, const PropertyDescriptor&, bool shouldThrow);
    static void getOwnSpecialPropertyNames(JSObject*, JSGlobalObject*, PropertyNameArrayBuilder&, DontEnumPropertiesMode);
    static bool preventExtensions(JSObject*, JSGlobalObject*);
    static bool setPrototype(JSObject*, JSGlobalObject*, JSValue, bool shouldThrow);
};
PyType* ownerOfPrototype(JSObject* object) { return object->type() == ObjectType && object->classInfo() == PyPrototype::info() ? as<PyPrototype>(object)->owner.get() : nullptr; }

static bool isExactView(JSCell* object) { return isTypedArrayType(object->type()) && !isForeign(object) && typeOf(object)->spec; }
String classNameOf(JSObject* object)
{
    PyType* type = !isForeign(object) ? typeOf(object) : ownerOfPrototype(object) ?: object->getPrototypeDirect().isObject() ? ownerOfPrototype(asObject(object->getPrototypeDirect())) : nullptr;
    return !type ? String() : isNativeDict(object) && isExactAnyDict(object) ? "Object"_s : isExactTuple(object) ? "Array"_s : isExactView(object) ? object->classInfo()->parentClass->className : String::fromUTF8(type->shortName());
}

static bool hasItems(PyType* type) { return type->has(Mapping | DictSubclass); }
static bool isKindOfDict(PyType* type) { return type->has(DictSubclass) || type->isSubtypeOf(ty().frozendict); }
static bool hasElements(PyType* type) { return type->has(Sequence | ListSubclass | TupleSubclass); }
static JSObject* above(PyType* type)
{
    PyDict* prototypes = asDict(supportAttr(ID(prototypes)));
    for (bool byName : { false, true }) {
        for (JSValue base : tidily(type->mro ? type->mro->span() : Values { })) {
            JSString* name = byName ? asType(base)->fullyQualifiedName() ?: (clearError(), emptyStr()) : nullptr;
            if (JSValue found = name ? prototypes->get(name) : asType(base)->isDefinedInJS ? asType(base)->jsPrototype : JSValue())
                return asObject(found);
        }
    }
    JSObject* object = global()->objectPrototype();
    return hasItems(type) ? asObject(prototypes->get(ID(mappingproxy)) ?: object) : hasElements(type) ? global()->arrayPrototype() : type->tp_call ? global()->functionPrototype() : type->am_await ? global()->promisePrototype()
        : type->tp_iternext && type->tp_iternext != nextNotImplemented ? global()->iteratorPrototype() : type->am_anext ? global()->asyncIteratorPrototype() : object;
}
static JSObject* prototypeWithoutLoan(PyType*);
JSObject* prototypeFor(PyType* type) { return prototypeWithoutLoan(lent(type)); }
static JSObject* parentFor(PyType* type, JSObject* first) { return type->base && type->base != ty().object && !type->base->isDefinedInJS && vm().isSafeToRecurseSoft() && above(type->base) == first ? prototypeWithoutLoan(type->base) : first; }
static JSObject* prototypeWithoutLoan(PyType* type)
{
    if (type->jsPrototype)
        return type->jsPrototype;
    constexpr unsigned flags = OverridesGetOwnPropertySlot | OverridesPut | OverridesGetOwnSpecialPropertyNames | GetOwnPropertySlotIsImpureForPropertyAbsence | ProhibitsPropertyCaching;
    SuspendExceptionScope suspendException(vm());
    JSObject* first = above(type);
    auto* model = as<Structure>(LAZY(Structure::create(vm(), global(), jsNull(), TypeInfo(ObjectType, flags), PyPrototype::info())));
    auto* prototype = makeCell<PyPrototype>(global()->structureCache().emptyStructureForPrototypeFromBaseStructure(global(), parentFor(type, first), model), sizeof(PyPrototype));
    prototype->owner = type->spec ? lent(type) : type; // Not all its instances are counted.
    prototype->above = first;
    prototype->didBecomePrototype(vm());
    return type->jsPrototype = prototype;
}
void updatePrototype(PyType* type)
{
    auto* prototype = as<PyPrototype>(type->jsPrototype);
    if (!isPrivate(type))
        lendClasses(type);
    if (JSObject* parent = ownerOfPrototype(prototype) == type ? parentFor(type, prototype->above = above(type)) : nullptr; parent && parent != prototype->getPrototypeDirect())
        prototype->setPrototypeDirect(vm(), leadsTo(parent, prototype) ? prototype->above = global()->objectPrototype() : parent);
}
JSValue prototypeOfInstances(PyType* type, JSType kind, const ClassInfo* layout)
{
    if (layout == PyType::info() || layout == PyMethod::info() || layout == PyBuiltin::info() || type == ty().function)
        return global()->functionPrototype();
    if (kind == PyDictType || kind == PyTupleType || type == ty().frozendict)
        return kind == PyTupleType ? global()->arrayPrototype() : asObject(global()->objectPrototype());
    return !rt().hasPrototypes ? jsNull() : isTypedArrayType(kind) && type->spec ? global()->typedArrayPrototype(typedArrayType(kind)) : prototypeWithoutLoan(type);
}
static void addPrototypes()
{
    DeferGC deferGC(vm());
    Vector<Structure*> structures;
    HeapIterationScope(vm().heap), vm().heap.structureSpace.forEachLiveCell([&](HeapCell* cell, auto) {
        if (auto* structure = static_cast<Structure*>(cell); structure->typeInfo().isPythonObject() && structure->storedPrototype().isNull() && !isDead(PyType::of(structure)))
            structures.append(structure);
    });
    rt().hasPrototypes = true;
    rt().owners.forEach(3, [](JSCell* cell) { isPrivate(cell) ? void() : lendClasses(cell); });
    for (Structure* structure : structures)
        structure->setPrototypeWithoutTransition(vm(), prototypeOfInstances(PyType::of(structure), structure->typeInfo().type(), structure->classInfoForCells()));
}
static bool inherits(JSObject* object, PropertyName name)
{
    JSValue prototype = object->getPrototype(global());
    return prototype.isObject() && asObject(prototype)->hasProperty(global(), name);
}

// What a class of Python has under a name, unless JavaScript has the last word on a property: a class that comes first, or the prototype that stands for a native type.
static JSValue definition(PyType* type, JSString* name, PropertyName property, bool* isForeignProperty = nullptr)
{
    JSValue found = TRY(type->lookup(name));
    for (JSValue item : type->involvesJS ? type->mro->span() : Values { }) {
        PyType* base = asType(item);
        if (JSValue value = base->isDefinedInJS ? peek(base->jsPrototype, property) : JSValue())
            return isForeignProperty ? *isForeignProperty = true, base->jsPrototype : JSValue();
        if ((found = (base->isDefinedInJS && base->has(HeapType)) || !isMixin(base) ? base->dict()->get(name) : JSValue()))
            break;
    }
    TRY((found = assignedValueOf(found, false)) && !isForeignMember(found) && !(isLaidOutAs<PyMethodDescriptor>(found) && isKindOfDict(type) && !isDunder(view(name)) && ty().dict->lookup(name)));
    if (!isExactly(found, ty().method_descriptor) && !isExactly(found, ty().wrapper_descriptor) && !equalStrings(name, "errno"))
        return found;
    JSObject* prototype = prototypeFor(type);
    PropertySlot slot(prototype, PropertySlot::InternalMethodType::VMInquiry, &vm());
    return prototype->getPropertySlot(global(), property, slot) && !std::ranges::contains(std::initializer_list<JSObject*> { global()->objectPrototype(), global()->promisePrototype(), global()->generatorPrototype(), global()->asyncGeneratorPrototype() }, slot.slotBase()) ? JSValue() : found;
}

// Protocols

static JSValue resultOf(JSValue yielded) { return createIteratorResultObject(global(), lent(yielded ?: TRY(takeStopIterationValue())), !yielded); }
static JSValue next(JSValue self, JSValue sent)
{
    JSValue result;
    SendResult kind = iterSend(TRY(isIterator(self) ? self : typeError("'%T' object is not an iterator", self)), isGenerator(self) && as<PyGenerator>(self)->isSuspended() ? sent : None, result);
    return createIteratorResultObject(global(), lent(TRY(result)), kind == SendResult::Return);
}
static JSValue then(JSValue self, Values args)
{
    Symbol* key = HIDDEN_KEY;
    if (JSPromise* promise = self.isObject() && hidden(asObject(self), key) ? nullptr : TRY(promiseFor(self)))
        asObject(self)->putDirect(vm(), &key->uid(), promise);
    return invokeJS(hidden(asObject(self), key), names().then, args);
}
static JSValue callKwargs(JSValue self, Values args)
{
    PyDict* keywords = newDict();
    return checkPositional("callKwargs", args.size(), 1, ssizeMax) && keywords->update(args.back()) ? startIfCoroutine(apply(self, args.first(args.size() - 1), keywords)) : JSValue();
}
static bool setLength(JSValue self, double wanted, JSValue filler = None)
{
    ssize size = TRY(hasError() ? Size() : length(self));
    TRY((wanted >= 0 && wanted == std::trunc(wanted) && wanted <= size + MAX_STORAGE_VECTOR_LENGTH) || valueError("Invalid array length"));
    for (; size != wanted; size += size < wanted ? 1 : -1)
        TRY(size < wanted ? callMethod(self, ID(append), None) || (swallow(ty().TypeError) && callMethod(self, ID(append), filler)) : delItem(self, pyInt(-1)));
    return true;
}
static bool store(JSObject*, PropertyName, JSValue);
static JSValue shadow(JSValue self, PropertyName name, JSValue value) { return noneIf(!self.isObject() || (isForeign(self) ? asObject(self)->createDataProperty(global(), name, value, true) : store(asObject(self), name, value))); }
#define FUNCTION(name, ...) JSFunction::create(vm(), global(), 0, name ""_s, host<[](CallFrame* callFrame) -> JSValue { [[maybe_unused]] JSValue self = thisOf(callFrame), argument = callFrame->argument(0); return __VA_ARGS__; }>, ImplementationVisibility::Private)
#define METHOD(...) LAZY(FUNCTION(__VA_ARGS__))
#define SUPPORT(name) formOf(supportAttr(ID(name)))
#define SIZE(setter) LAZY(GetterSetter::create(vm(), global(), FUNCTION("", self.isObject() && ownerOfPrototype(asObject(self)) ? None : pyInt(length(self))), setter))

static JSValue protocolOf(PyType* type, PropertyName name)
{
    auto defines = [&](JSString* special) { return !!unlessNone(definition(type, special, name)); };
    auto overrides = [&](JSString* special) { return defines(special) && type->lookup(special) != ty().object->lookup(special); };
    if (name == names().next)
        return defines(ID(__next__)) ? METHOD("next", next(self, argument)) : defines(ID(__anext__)) ? SUPPORT(async_next) : JSValue();
    if (name == names().length)
        return (defines(ID(__len__)) && type->lookup(ID(__getitem__)) && !hasItems(type)) || (hasElements(type) && !type->involvesJS) ? SIZE(FUNCTION("", hasElements(typeOf(self)) ? noneIf(setLength(self, argument.toNumber(global()))) : shadow(self, names().length, argument))) : JSValue();
    if (name == names().iteratorSymbol)
        return !hasItems(type) && !(ownerOfPrototype(prototypeFor(type)) && descriptorOfForm(peek(as<PyPrototype>(type->jsPrototype)->above, name))) && (defines(ID(__iter__)) || (!type->tp_iter && type->sq_item && defines(ID(__getitem__))) || (type->has(Sequence) && !type->has(ListSubclass | TupleSubclass) && !type->involvesJS)) ? METHOD("[Symbol.iterator]", iter(self)) : JSValue();
    if (name == names().returnKeyword)
        return !defines(ID(__next__)) ? defines(ID(aclose)) ? SUPPORT(async_return) : JSValue() : defines(ID(close)) && defines(ID(send)) ? METHOD("return", createIteratorResultObject(global(), lent(unlessNone(TRY(callMethod(self, ID(close)))) ?: argument), true)) : JSValue();
    if (name == names().throwKeyword)
        return defines(ID(athrow)) ? SUPPORT(async_throw) : defines(ID(__next__)) && defines(ID(throw)) ? METHOD("throw", resultOf(callMethod(self, ID(throw), exceptionFromThrownValue(argument)))) : JSValue();
    if (name == names().then)
        return defines(ID(__await__)) ? METHOD("then", then(self, argumentsOf(callFrame))) : JSValue();
    if (name == names().asyncIteratorSymbol)
        return defines(ID(__aiter__)) ? METHOD("[Symbol.asyncIterator]", aiter(self)) : JSValue();
    if (name == names().toJSON)
        return hasElements(type) && !type->has(ListSubclass | TupleSubclass) && defines(ID(__len__)) ? METHOD("toJSON", toList(self)) : defines(ID(__index__)) || defines(ID(__float__)) || defines(ID(__fspath__)) ? SUPPORT(to_json) : JSValue();
    if (name == names().toString)
        return !type->has(BaseExceptionSubclass | TypeSubclass) && (overrides(ID(__str__)) || defines(ID(__repr__))) ? METHOD("toString", isUpToToString(typeOf(self)) ? repr(self) : str(self)) : JSValue();
    if (name == names().valueOf)
        return defines(ID(__index__)) ? METHOD("valueOf", toIndex(self)) : defines(ID(__float__)) ? METHOD("valueOf", toFloat(self)) : JSValue();
    if (name == names().disposeSymbol)
        return defines(ID(__exit__)) ? METHOD("[Symbol.dispose]", callMethod(self, ID(__exit__), None, None, None)) : JSValue();
    if (name == names().asyncDisposeSymbol)
        return defines(ID(__aexit__)) ? METHOD("[Symbol.asyncDispose]", startIfCoroutine(callMethod(self, ID(__aexit__), None, None, None))) : JSValue();
    if (name == names().isConcatSpreadableSymbol)
        return hasElements(type) && !type->has(ListSubclass | TupleSubclass) && !type->involvesJS ? True : JSValue();
    if (name.isSymbol())
        return WTF::equal(name.uid(), "nodejs.util.inspect.custom"_s) && static_cast<SymbolImpl*>(name.uid())->symbolRegistry() && !type->has(BaseExceptionSubclass) && (type->has(HeapType) || !type->tp_call) && overrides(ID(__repr__)) ? METHOD("inspect", repr(self)) : JSValue();
    if (name == names().name)
        return type->has(BaseExceptionSubclass) ? type->nameObject() : JSValue();
    if (name == names().size)
        return !hasElements(type) && !isKindOfDict(type) && !type->has(UnicodeSubclass) && !type->bf_getbuffer && defines(ID(__len__)) ? SIZE(FUNCTION("", shadow(self, names().size, argument))) : JSValue();
    if (name == names().has)
        return !hasElements(type) && !isKindOfDict(type) && defines(ID(__contains__)) ? METHOD("has", pyBool(contains(self, argument)) ?: typeOf(argument)->tp_hash == hashNotImplemented && swallow(ty().TypeError) ? False : JSValue()) : JSValue();
    return type->tp_call && WTF::equal(name.uid(), "callKwargs"_s) ? METHOD("callKwargs", callKwargs(self, argumentsOf(callFrame))) : JSValue();
}
static bool overridesAttribute(PyType* type, PropertyName name) { return name == names().throwKeyword || (name == names().name && type->has(BaseExceptionSubclass)); }

// What JavaScript has defined: attributes by name, the owner of accessors under True, and None if nothing can be added.

static PropertyName rulesKey() { return &HIDDEN_KEY->uid(); }
static PyDict* rulesOfItems(const PyDict* dict) { return dict && dict->isNative() && dict->isGuarded() ? asDict(*dict->absentCells->find(None)) : nullptr; }
static PyDict* rulesOf(JSObject* object) { return !rt().seesJavaScript || isForeign(object) ? nullptr : isAnyDict(object) ? rulesOfItems(asDict(object)) : stored(object, rulesKey()) ? asDict(object->getDirect(vm(), rulesKey())) : rulesOfItems(dictAtHand(object)); }
constexpr unsigned isDeleted = 1 << 24; // For what is there without being stored.
bool isGuarded(JSObject* object) { return rulesOf(object); }
static PyDict* guard(JSObject* object)
{
    if (PyDict* rules = rulesOf(object))
        return rules;
    PyDict* rules = newDict();
    for (PyDict* dict : { isAnyDict(object) ? asDict(object) : nullptr, typeOf(object)->hasDict() ? instanceDict(object) : nullptr }) {
        if (!dict || !dict->isNative())
            continue;
        if (!dict->absentCells || dict->absentCells == rt().noCells)
            dict->absentCells = newDict();
        dict->absentCells->set(None, rules), dict->reportChanges();
    }
    object->putDirect(vm(), rulesKey(), lent(rules), dontEnum), object->putDirectForPython(vm(), rulesKey(), True, dontEnum);
    return isType(object) ? asType(object)->modified() : void(), rules;
}
JSString* nameOfKey(JSValue key) { return isStr(key) ? asStr(key) : isNone(key) ? ID(null) : !key.isCell() ? key.toString(global()) : isInt(key) ? exactInt(key).toString(global()) : nullptr; }
static unsigned attributesIn(PyDict* rules, JSString* name) { return TRY(rules && name ? rules->get(name) : JSValue()).asInt32(); }
static bool permits(PyDict* rules, JSValue key, Change change)
{
    if (change == Change::Add)
        return !*rules->contains(None) || typeError("the object is not extensible");
    JSString* name = nameOfKey(key);
    if (attributesIn(rules, name) & (change == Change::Replace ? PropertyAttribute::ReadOnly : PropertyAttribute::DontDelete))
        return typeError(change == Change::Replace ? "property %R is read-only" : "property %R cannot be deleted", key);
    return change == Change::Replace || !name || rules->pop(name);
}
bool mayChange(JSObject* object, JSValue name, Change change) { return permits(TRY_OR(return true, rulesOf(object)), name, change); }
bool mayChangeItem(PyDict* dict, JSValue key, Change change) { return !dict->isGuarded() || isDead(dict) || permits(rulesOfItems(dict), key, change); }
JSValue PyDict::access(JSValue accessor, JSValue value) const
{
    auto* functions = as<GetterSetter>(accessor);
    if (value ? functions->isSetterNull() : functions->isGetterNull())
        return value ? typeError("the property has no setter") : None;
    return noted(callJS(value ? functions->setter() : functions->getter(), *rulesOfItems(this)->find(True), { &value, !!value, nullptr }));
}

static JSObject* overlayWith(JSObject* object, JSValue name)
{
    JSObject* overlay = isStr(name) && !isForeign(object) ? overlayOf(object) : nullptr;
    return overlay && peek(overlay, atomOf(asStr(name))) && isGuarded(object) ? overlay : nullptr;
}
Maybe concealedAttr(JSObject* object, JSValue name)
{
    JSObject* overlay = TRY_OR(return JSValue(), overlayWith(object, name));
    PropertySlot slot(lent(object), PropertySlot::InternalMethodType::Get);
    return TRY(willHaveEffects() ? noted(checked(JSValue(overlay).get(global(), atomOf(asStr(name)), slot))) : JSValue());
}
static bool putInOverlay(JSObject* object, JSObject* overlay, PropertyName name, JSValue value, bool shouldThrow)
{
    JSValue old = peek(overlay, name);
    PutPropertySlot slot(old && (old.isGetterSetter() || old == overlay) ? object : overlay, shouldThrow);
    return JSObject::put(overlay, global(), name, value, slot);
}
Truth setConcealedAttr(JSObject* object, JSValue name, JSValue value)
{
    JSObject* overlay = TRY_OR(return false, overlayWith(object, name));
    return TRY(value ? putInOverlay(lent(object), overlay, atomOf(asStr(name)), lent(value), true) : setForeignAttr(overlay, name, value));
}

// Properties

bool hasInstanceAttr(JSObject* object, JSString* name) { return typeOf(object)->hasDict() && (ErrorSaver(), isGuarded(object) ? overlayWith(object, name) || instanceDict(object)->contains(name) == true : !!instanceAttr(object, name).value_or(JSValue())); }
static Maybe messageOf(JSObject* error) // Unless it has an attribute for that.
{
    bool isForeignProperty = false;
    JSValue found = definition(typeOf(error), ID(message), names().message, &isForeignProperty);
    return (found && !(isForeignProperty && isErrorPrototype(asObject(found)))) || hasInstanceAttr(error, ID(message)) ? JSValue() : TRY(str(error));
}
static int flagsOfCode(JSValue callee)
{
    JSValue function = isMethod(callee) ? as<PyMethod>(callee)->function.get() : callee;
    return isFunction(function) ? as<PyFunction>(function)->code()->flags : 0;
}
static Maybe specialProperty(JSObject* object, PropertyName name, unsigned& attributes)
{
    if (PyDict* rules = rulesOf(object); rules && (attributesIn(rules, strOf(name)) & isDeleted))
        return JSValue();
    attributes = PropertyAttribute::DontEnum | PropertyAttribute::ReadOnly | PropertyAttribute::DontDelete;
    if (name == names().length && (isTuple(object) || isStr(object)))
        return pyInt(isTuple(object) ? asTuple(object)->size() : asStr(object)->length());
    if (name == names().prototype && isType(object))
        return prototypeFor(asType(object));
    if (int flags = name == names().prototype ? flagsOfCode(object) & (CO_GENERATOR | CO_ASYNC_GENERATOR) : 0)
        return prototypeFor(flags == CO_GENERATOR ? ty().generator : ty().async_generator);
    attributes = dontEnum;
    if (auto* error = as<PyException>(object); object->type() == ErrorInstanceType)
        return name == names().message ? TRY(messageOf(object)) : name == names().stack ? TRY(call(supportAttr(ID(stack)), object)) : name == names().cause && error->cause ? thrownValueFromException(error->cause) : JSValue();
    attributes |= PropertyAttribute::ReadOnly;
    if ((name != names().name && name != names().length) || !typeOf(object)->tp_call)
        return JSValue();
    if (JSValue found = isType(object) ? asType(object)->lookup(strOf(name)) : TRY(getOptionalAttr(object, strOf(name))); found && !(isType(object) && typeOf(found)->tp_descr_get))
        return JSValue();
    return name == names().name ? getOptionalAttr(object, ID(__name__)) : pyInt(Arity(object).required);
}

Maybe existingKey(JSObject* mapping, JSString* name)
{
    auto has = [&](JSValue key) -> Truth { return isAnyDict(mapping) ? asDict(mapping)->contains(key) : contains(mapping, key).or_else([] { return swallow(ty().TypeError) ? Truth(false) : Truth(); }); };
    if (TRY(has(name)))
        return name;
    if (isAnyDict(mapping) && asDict(mapping)->table->hasOnlyStringKeys)
        return JSValue();
    JSValue other = equalStrings(name, "null") ? None : equalStrings(name, "true") ? True : equalStrings(name, "false") ? False : jsNumber(purifyNaN(name->toNumber(global())));
    if (other.isDouble() && !equalStrings(other.toString(global()), name))
        other = JSBigInt::stringToBigInt(global(), view(name));
    return other && equalStrings(nameOfKey(other), name) && TRY(has(other)) ? other : JSValue();
}
static JSValue newKey(JSObject* mapping, JSString* name) // Of the kind that it has.
{
    auto index = parseIndex(PropertyName(atomOf(name)));
    JSValue first = index ? TRY(next(TRY(iter(mapping)))) : JSValue();
    return first && isInt(first) ? pyInt(*index) : name;
}
static JSValue accessorIn(PyDict* dict, JSValue key)
{
    ssize index = dict->isNative() && dict->isGuarded() ? dict->indexOf(key, TRY(hash(key))) : -1;
    return index >= 0 && dict->storedValueOf(dict->table->entries()[index]).isGetterSetter() ? dict->storedValueOf(dict->table->entries()[index]) : JSValue();
}
static Maybe item(JSObject* mapping, JSString* name, bool needsValue)
{
    if (isAnyDict(mapping) && asDict(mapping)->table->hasOnlyStringKeys && !asDict(mapping)->absentCells && typeOf(mapping)->mp_subscript == ty().dict->mp_subscript) [[likely]]
        return asDict(mapping)->get(name);
    JSValue key = TRY(existingKey(mapping, name));
    return !key || !needsValue ? key : TRY((isAnyDict(mapping) ? accessorIn(asDict(mapping), key) : JSValue()) ?: getItem(mapping, key));
}

static bool isSlot(JSValue descriptor) { return descriptor && isExactly(descriptor, ty().member_descriptor) && as<PyMemberDescriptor>(descriptor)->def.kind == MemberDef::Property; }
static bool isListed(JSObject* object, JSString* name, JSValue value) { return isType(object) ? !view(name).startsWith('_') && (!typeOf(value)->tp_descr_get || isStaticMember(value) || (isForeign(value) && !takesSelf(value))) : !isDunder(view(name)) && !hasItems(typeOf(object)); }
static Maybe ownAttribute(JSObject* object, JSString* name, unsigned& attributes)
{
    if (isSlot(typeOf(object)->lookup(name)))
        return getOptionalAttr(object, name);
    if (!typeOf(object)->hasDict())
        return JSValue();
    JSValue value = (isGuarded(object) ? accessorIn(instanceDict(object), name) : JSValue()) ?: isType(object) ? asType(object)->dict()->get(name) : TRY(instanceAttr(object, name));
    if (value && !value.isGetterSetter() && !isListed(object, name, value))
        attributes |= PropertyAttribute::DontEnum;
    return !value || value.isGetterSetter() || isStaticMember(value) ? assignedValueOf(value, true) : getOptionalAttr(object, name);
}

static Maybe property(JSObject* object, PropertyName name, JSValue receiver, unsigned& attributes, bool mustBeOwn, bool needsValue)
{
    PyType* type = typeOf(object);
    if (isExactView(object)) {
        if (mustBeOwn || inherits(object, name) || hasError())
            return hasError() ? Maybe() : JSValue();
        return !name.isSymbol() ? getOptionalAttr(object, strOf(name)) : name == names().isConcatSpreadableSymbol ? JSValue() : protocolOf(type, name);
    }
    bool isPlain = type == ty().dict || type == ty().frozendict || type == ty().tuple;
    auto protocol = [&] { return isPlain || mustBeOwn || type->involvesJS ? JSValue() : protocolOf(type, name); };
    if (name.isSymbol())
        return type->jsPrototype && type->jsPrototype->getDirect(vm(), name) ? JSValue() : protocol();
    if (JSValue found = (isPlain && hasItems(type)) || object->type() == PyInstanceType ? JSValue() : TRY(specialProperty(object, name, attributes)))
        return found;
    JSString* text = strOf(name);
    attributes = mustBeOwn ? attributesIn(rulesOf(object), text) & ~isDeleted : 0;
    if (JSValue found = hasItems(type) ? TRY(item(object, text, needsValue)) : JSValue(); found || (isPlain && !isDunder(view(text))))
        return attributes |= type->mp_ass_subscript ? 0 : PropertyAttribute::ReadOnly | (isFrozenDict(object) ? PropertyAttribute::DontDelete : PropertyAttribute::None), found;
    if (mustBeOwn || (isGuarded(object) && type->hasDict() && accessorIn(instanceDict(object), text)))
        return ownAttribute(object, text, attributes);
    if (JSValue found = overridesAttribute(type, name) ? protocolOf(type, name) : JSValue())
        return found;
    JSValue descriptor = type->lookup(text);
    if (descriptor && !isFunction(descriptor) && definition(type, text, name) != descriptor)
        return ownAttribute(object, text, attributes);
    auto isGeneric = [&] { return type->lookup(ID(__getattribute__)) == ty().object->lookup(ID(__getattribute__)); };
    if (descriptor && !needsValue && !isSlot(descriptor) && isGeneric())
        return None;
    if (descriptor && receiver != object && isForeign(receiver) && worksOnAnyObject(type) && isGeneric() && (isFunction(descriptor) ? !TRY(ownAttribute(object, text, attributes)) : isExactly(descriptor, ty().property)))
        return typeOf(descriptor)->tp_descr_get(descriptor, receiver, type) ?: swallow(ty().AttributeError) ? JSValue() : Maybe();
    // __getattr__ is for what is nowhere else.
    if ((type->tp_getattro == slotGetAttrHook || type->tp_getattro == moduleGetAttr) && !descriptor && !(isType(object) ? asType(object)->lookup(text) : TRY(ownAttribute(object, text, attributes)))) {
        if (name == names().then || name == names().toJSON || inherits(object, name) || hasError())
            return hasError() ? Maybe() : JSValue();
    }
    if (JSValue member = isType(object) ? asType(object)->lookup(text) : JSValue(); assignedValueOf(member, true) != member)
        return assignedValueOf(member, true);
    bool isInherited = receiver != object && isType(object) && isType(receiver) && asType(receiver)->isSubtypeOf(asType(object));
    if (JSValue own = isInherited ? asType(object)->lookup(text) : JSValue(); own && own != asType(receiver)->lookup(text))
        return typeOf(own)->tp_descr_get ? TRY(typeOf(own)->tp_descr_get(own, { }, receiver)) : own;
    SetForScope isAsking(rt().askedByJS, std::pair { isInherited ? receiver : object, JSValue(text) });
    JSValue found = TRY(getOptionalAttr(rt().askedByJS.first, text));
    return found ?: type->tp_call && object->type() == PyInstanceType ? TRY(specialProperty(object, name, attributes)) ?: protocol() : protocol();
}

static bool fill(PropertySlot& slot, JSObject* object, Maybe value, unsigned attributes = 0)
{
    slot.disableCaching();
    slot.setIsTaintedByOpaqueObject();
    TRY(value && *value);
    value->isGetterSetter() ? slot.setGetterSlot(object, (attributes & ~PropertyAttribute::ReadOnly) | PropertyAttribute::Accessor, as<GetterSetter>(*value)) : slot.setValue(object, attributes, lent(*value));
    return true;
}
static bool isOwn(PropertySlot& slot) { return slot.internalMethodType() == PropertySlot::InternalMethodType::GetOwnProperty; }
static bool needsValue(PropertySlot& slot) { return slot.internalMethodType() != PropertySlot::InternalMethodType::HasProperty; }
static bool isIndexed(JSCell* object) { return !hasItems(typeOf(object)) && (typeOf(object)->mp_subscript || typeOf(object)->sq_item) && (!typeOf(object)->involvesJS || definition(typeOf(object), ID(__getitem__), names().emptyIdentifier)); }
static const MethodTable* nativeMethods(JSCell* object, PropertyName name)
{
    if (object->type() == DerivedArrayType)
        return name == names().length || parseIndex(name) ? &JSArray::info()->methodTable : nullptr;
    return isTypedArrayType(object->type()) && isCanonicalNumericIndexString(name.uid()) ? &object->classInfo()->parentClass->methodTable : nullptr;
}
#define FORWARD_IF_ARRAY(method, ...) \
    if (object->type() == DerivedArrayType || isTypedArrayType(object->type())) \
        return (object->type() == DerivedArrayType ? JSArray::info() : object->classInfo()->parentClass)->methodTable.method(object, global, __VA_ARGS__);
#define FORWARD_IF_NATIVE(method, ...) \
    if (auto* methods = nativeMethods(object, name)) \
        return methods->method(object, global, name, __VA_ARGS__);

static bool getNamed(JSObject* object, JSGlobalObject* global, PropertyName name, PropertySlot& slot)
{
    if (JSObject* overlay = overlayOf(object); overlay && JSObject::getOwnPropertySlot(overlay, global, name, slot))
        return slot.disableCaching(), true;
    if (slot.isVMInquiry() || name.isPrivateName())
        return fill(slot, object, { });
    FromJS scope;
    unsigned attributes = 0;
    Maybe value = property(object, name, slot.thisValue(), attributes, isOwn(slot) || object->getPrototypeDirect() != prototypeOfInstances(typeOf(object), object->type(), object->classInfo()), needsValue(slot));
    return fill(slot, object, value, attributes);
}
bool JSView::getOwnPropertySlot(JSObject* object, JSGlobalObject* global, PropertyName name, PropertySlot& slot)
{
    FORWARD_IF_NATIVE(getOwnPropertySlot, slot)
    auto index = parseIndex(name);
    return index ? getOwnPropertySlotByIndex(object, global, *index, slot) : getNamed(object, global, name, slot);
}
bool JSView::getOwnPropertySlotByIndex(JSObject* object, JSGlobalObject* global, unsigned index, PropertySlot& slot)
{
    FORWARD_IF_ARRAY(getOwnPropertySlotByIndex, index, slot)
    constexpr unsigned fixed = PropertyAttribute::ReadOnly | PropertyAttribute::DontDelete;
    if (isTuple(object))
        return fill(slot, object, index < asTuple(object)->size() ? asTuple(object)->at(index) : JSValue(), fixed);
    if (isStr(object))
        return fill(slot, object, index < asStr(object)->length() ? asStr(object)->getIndex(global, index) : nullptr, fixed);
    if (slot.isVMInquiry() || !(EntryFromOutside(), isIndexed(object)))
        return getNamed(object, global, Identifier::from(vm(), index), slot);
    FromJS scope;
    if (!needsValue(slot) && hasElements(typeOf(object)))
        return fill(slot, object, index < TRY(length(object)) ? None : JSValue());
    return fill(slot, object, getItem(object, pyInt(index)), object->isStructureExtensible() ? 0 : fixed) || (swallow(ty().LookupError), false);
}

static bool unlessRefused(bool success, bool shouldThrow) { return success || (!shouldThrow && (swallow(ty().AttributeError) || (hasError() && !currentError()->traceback && swallow(ty().TypeError))), false); }
static bool isAttribute(JSObject* mapping, JSString* name) { return !isExactAnyDict(mapping) && (isDataDescriptor(orNone(typeOf(mapping)->lookup(name))) || hasInstanceAttr(mapping, name)); }
static bool isForInstances(PyType* type, JSString* name)
{
    JSValue old = type->lookup(name);
    return isDunder(view(name)) || (old && !isStaticMember(old) && (typeOf(old)->has(MethodDescriptor) || takesSelf(old)));
}
static bool store(JSObject* object, PropertyName name, JSValue value)
{
    JSString* text = strOf(name);
    if (auto index = parseIndex(name); index && isIndexed(object)) {
        bool isSequence = hasElements(typeOf(object));
        if (value)
            return isSequence && *index >= TRY(length(object)) ? setLength(object, *index, value) && callMethod(object, ID(append), value) : setItem(object, pyInt(*index), value);
        return (isSequence && setItem(object, pyInt(*index), None)) || ((!isSequence || swallow(ty().TypeError)) && delItem(object, pyInt(*index))) || swallow(ty().LookupError);
    }
    JSValue key = hasItems(typeOf(object)) ? TRY(existingKey(object, text)) : JSValue();
    if (!key && (!hasItems(typeOf(object)) || isAttribute(object, text)))
        return !hasError() && setAttr(object, intern(text), isType(object) && !isDataDescriptor(orNone(typeOf(object)->lookup(text))) && !isForInstances(asType(object), text) ? memberFor(value, true) : value);
    return value ? setItem(object, key ?: TRY(newKey(object, text)), value) : !key || delItem(object, key);
}
static bool belongsInOverlay(JSObject* object, PropertyName name)
{
    PyType* type = typeOf(object);
    if (name.isSymbol() || (object->type() == ErrorInstanceType && (name == names().name || name == names().stack)))
        return true;
    return type->spec && (isType(object) ? asType(object)->has(ImmutableType) : !type->hasDict()) && !hasItems(type) && type->tp_setattro == (isType(object) ? ty().type : ty().object)->tp_setattro && !isDataDescriptor(orNone(type->lookup(strOf(name)))) && !(parseIndex(name) && isIndexed(object));
}

static bool isIntercepted(JSObject* object, PropertyName name) // By what JavaScript has defined.
{
    for (JSValue above = object; above.isObject(); above = asObject(above)->getPrototype(global())) {
        JSObject* holder = asObject(above);
        if (JSObject* owner = ownerOfPrototype(holder) ?: holder; owner->structure()->typeInfo().isPythonObject()) {
            TRY_OR(return true, !isGuarded(owner) && (holder == object ? holder->isStructureExtensible() : isTypeCell(owner)));
            if (owner == holder)
                continue;
        }
        if (Structure* structure = holder->structure(); !structure->hasReadOnlyOrGetterSetterPropertiesExcludingProto() && (!structure->typeInfo().overridesPut() || ownerOfPrototype(holder)) && !structure->mayInterceptIndexedAccesses())
            continue;
        PropertySlot slot(holder, PropertySlot::InternalMethodType::VMInquiry, &vm());
        if (bool isFound = holder->methodTable()->getOwnPropertySlot(holder, global(), name, slot); isFound || slot.isTaintedByOpaqueObject() || isTypedArrayType(holder->type()))
            return !isFound || ((slot.attributes() & PropertyAttribute::ReadOnlyOrAccessorOrCustomAccessor) && holder != global()->functionPrototype() && !descriptorOfForm(slot.isAccessor() ? slot.getterSetter() : nullptr));
    }
    return false;
}

bool JSView::put(JSCell* cell, JSGlobalObject* global, PropertyName name, JSValue value, PutPropertySlot& slot)
{
    JSObject* object = asObject(cell);
    slot.disableCaching();
    FORWARD_IF_NATIVE(put, value, slot)
    slot.setIsTaintedByOpaqueObject();
    if (slot.thisValue() != object)
        return ordinarySetSlow(global, object, name, value, slot.thisValue(), slot.isStrictMode());
    if (JSObject* overlay = overlayOf(object); overlay && peek(overlay, name))
        return putInOverlay(object, overlay, name, value, slot.isStrictMode());
    {
        FromJS scope;
        bool isSpecial = name == names().underscoreProto || name == names().length || (object->type() == ErrorInstanceType ? name == names().message || name == names().cause : name == names().name || name == names().prototype);
        if (unsigned attributes; !belongsInOverlay(object, name) && !isIntercepted(object, name) && !(isSpecial && (name == names().underscoreProto || name == names().cause || TRY(specialProperty(object, name, attributes)) || (name == names().length && hasElements(typeOf(object))))))
            return unlessRefused(store(object, name, value), slot.isStrictMode());
    }
    return ordinarySetSlow(global, object, name, value, object, slot.isStrictMode());
}
bool JSView::putByIndex(JSCell* object, JSGlobalObject* global, unsigned index, JSValue value, bool shouldThrow)
{
    FORWARD_IF_ARRAY(putByIndex, index, value, shouldThrow)
    PutPropertySlot slot(object, shouldThrow);
    return put(object, global, Identifier::from(vm(), index), value, slot);
}

bool JSView::deleteProperty(JSCell* cell, JSGlobalObject* global, PropertyName name, DeletePropertySlot& slot)
{
    JSObject* object = asObject(cell);
    slot.disableCaching();
    FORWARD_IF_NATIVE(deleteProperty, slot)
    if (JSObject* overlay = overlayOf(object); overlay && peek(overlay, name))
        TRY(JSCell::deleteProperty(overlay, global, name));
    PropertySlot own(object, PropertySlot::InternalMethodType::GetOwnProperty);
    bool exists = getOwnPropertySlot(object, global, name, own);
    if (name.isSymbol() || hasError() || (exists && (own.attributes() & PropertyAttribute::DontDelete)))
        return name.isSymbol();
    FromJS scope;
    if (unsigned attributes; exists && TRY(specialProperty(object, name, attributes)))
        return name == names().cause ? setAttr(object, ID(__cause__), None) : guard(object)->set(strOf(name), pyInt(isDeleted));
    return unlessRefused(store(object, name, { }), false) || (!exists && !hasError());
}
bool JSView::deletePropertyByIndex(JSCell* object, JSGlobalObject* global, unsigned index)
{
    FORWARD_IF_ARRAY(deletePropertyByIndex, index)
    DeletePropertySlot slot;
    return deleteProperty(object, global, Identifier::from(vm(), index), slot);
}

static bool tellError(PyException* error, PropertyName name, JSValue value) // Whether that is all.
{
    if (name == names().cause)
        return error->setCause(isNone(value) ? nullptr : exceptionFromThrownValue(value)), !isNone(value);
    if (name == names().message && value.isString() && error->args->size() <= 1 && typeOf(error)->tp_str == ty().BaseException->tp_str)
        error->args = tupleOf(value);
    return false;
}
static bool define(JSObject* object, PropertyName name, JSValue value, unsigned attributes, bool exists, bool keepsValue)
{
    unsigned unused;
    JSObject* overlay = overlayOf(object);
    JSString* text = name.isSymbol() ? nullptr : strOf(name);
    bool isSpecial = text && TRY(specialProperty(object, name, unused)), isInOverlay = overlay && peek(overlay, name);
    if (object->type() == ErrorInstanceType && !value.isGetterSetter() && tellError(as<PyException>(object), name, value))
        return true;
    bool isUnlisted = text && !value.isGetterSetter() && !hasItems(typeOf(object)) && !isListed(object, text, isType(object) && isForeign(value) && !isForInstances(asType(object), text) ? None : value);
    PyDict* dict = !text || isSlot(typeOf(object)->lookup(text)) ? nullptr : isDict(object) && (isInOverlay || !isAttribute(object, text)) ? asDict(object) : typeOf(object)->hasDict() && !isType(object) && value.isGetterSetter() ? instanceDict(object) : nullptr;
    PyDict* rules = text ? rulesOf(object) : nullptr;
    auto closeAgain = makeScopeExit([&, wasClosed = rules && exists && *rules->pop(None)] { wasClosed && rules->set(None, None); });
    if (rules)
        rules->pop(text);
    if (isSpecial || belongsInOverlay(object, name) || ((attributes & PropertyAttribute::DontEnum) && !isUnlisted) || (value.isGetterSetter() && (!dict || !dict->isNative()))) {
        TRY(!exists || isSpecial || isInOverlay || store(object, name, { }));
        PropertyDescriptor descriptor;
        descriptor.setDescriptor(value, attributes);
        overlay = (text && !isSpecial && guard(object), object->holderOfPrivateNames(true));
        return JSObject::defineOwnProperty(overlay, global(), name, descriptor, true);
    }
    TRY(!isInOverlay || JSCell::deleteProperty(overlay, global(), name));
    PyDict* holder = dict ?: isGuarded(object) && typeOf(object)->hasDict() ? instanceDict(object) : nullptr;
    if (JSValue key = !holder ? JSValue() : holder == object ? TRY(existingKey(object, text)) ?: text : text; key && (value.isGetterSetter() || accessorIn(holder, key))) {
        guard(object)->setDefault(True, object);
        if (ssize index = holder->indexOf(key, TRY(hash(key))); index >= 0 && !hasJSType(holder->table->entries()[index].value, CellType))
            didReplace(holder, std::exchange(holder->table->entries()[index].value, None), { });
        else if (index >= 0)
            as<GlobalCell>(holder->table->entries()[index].value)->set(None);
        TRY(holder->set(key, value));
    } else if (!keepsValue || isInOverlay)
        TRY(!isType(object) && typeOf(object)->hasDict() && isForeignMember(orNone(typeOf(object)->lookup(text))) ? setInstanceAttr(object, intern(text), value) : store(object, name, value));
    attributes &= PropertyAttribute::ReadOnly | PropertyAttribute::DontDelete;
    return !attributes || guard(object)->set(text, pyInt(attributes));
}
static bool canBeGuarded(JSObject* object) { return isAnyDict(object) || isList(object) || isTuple(object) || isStr(object) || isTypedArrayType(object->type()) || !(hasItems(typeOf(object)) || hasElements(typeOf(object))); }
bool JSView::defineOwnProperty(JSObject* object, JSGlobalObject* global, PropertyName name, const PropertyDescriptor& descriptor, bool shouldThrow)
{
    if (object->type() == DerivedArrayType && descriptor.isAccessorDescriptor() && parseIndex(name))
        return refuse("The items of a list cannot be accessors"_s, shouldThrow);
    FORWARD_IF_NATIVE(defineOwnProperty, descriptor, shouldThrow)
    if (isTuple(object) && name == names().length)
        return JSArray::defineOwnProperty(objectConstructorFreeze(global, TRY(constructEmptyArray(global, nullptr, asTuple(object)->size()))), global, name, descriptor, shouldThrow);
    PropertyDescriptor current;
    bool exists = object->getOwnPropertyDescriptor(global, name, current);
    TRY(!hasError() && validateAndApplyPropertyDescriptor(global, nullptr, name, object->isStructureExtensible(), descriptor, exists, current, shouldThrow));
    if (exists && !current.configurable() && (current.isAccessorDescriptor() || !current.writable()))
        return true;
    FromJS scope;
    unsigned attributes = (exists ? descriptor.attributesOverridingCurrent(current) : descriptor.attributes()) & ~PropertyAttribute::CustomAccessorOrValue;
    JSValue value = descriptor.value() ?: exists && current.isDataDescriptor() ? current.value() : None;
    if (bool wasAccessor = exists && current.isAccessorDescriptor(); descriptor.isAccessorDescriptor() || (wasAccessor && !descriptor.isDataDescriptor())) {
        value = GetterSetter::create(vm(), global, descriptor.getterPresent() ? descriptor.getter() : wasAccessor ? current.getter() : None, descriptor.setterPresent() ? descriptor.setter() : wasAccessor ? current.setter() : None);
        attributes = (attributes | PropertyAttribute::Accessor) & ~PropertyAttribute::ReadOnly;
    } else
        attributes &= ~PropertyAttribute::Accessor;
    bool isForItem = !canBeGuarded(object) && !name.isSymbol() && (hasItems(typeOf(object)) ? !(attributes & PropertyAttribute::DontEnum) : !!parseIndex(name));
    return unlessRefused(isForItem && attributes ? typeError("the items of a '%T' object have no attributes", object) : define(object, name, value, attributes, exists, exists && !descriptor.value()), shouldThrow);
}

bool JSView::preventExtensions(JSObject* object, JSGlobalObject* global)
{
    FromJS scope;
    if (!object->isStructureExtensible() || !canBeGuarded(object) || object->classInfo()->isResizableOrGrowableSharedTypedArray)
        return !object->isStructureExtensible();
    return guard(object)->set(None, None) && JSObject::preventExtensions(object, global);
}

void resizeView(JSArrayBufferView* view, size_t size) { FromJS(), isByteArray(view) ? as<PyByteArray>(view)->resizeWithZeros(size) : resizeArray(view, size); }

JSObject* toCloneable(JSObject* object)
{
    FromJS scope;
    return isAnyDict(object) ? object : lent(unlessNone(call(supportAttr(ID(cloneable)), object)) ?: jsNull()).getObject();
}

TriState areEqual(JSValue& a, JSValue& b)
{
    auto isUpToPython = [](JSValue value) { return hasJSType(value, PyCallableType, PyLazyImportType) && !isExactAnyDict(value); };
    if (isUpToPython(a) && isUpToPython(b) && typeOf(a)->lookup(ID(__eq__)) != ty().object->lookup(ID(__eq__)))
        return FromJS(), triState(equals(a, b) == true);
    for (JSValue* value : { &a, &b }) {
        if (isUpToPython(*value) && !(*value = toCloneable(asObject(*value))))
            return TriState::False;
    }
    return TriState::Indeterminate;
}

static bool addNames(JSObject* object, PropertyNameArrayBuilder& result, bool includesAll)
{
    PyType* type = typeOf(object);
    auto add = [&](JSValue name, JSValue value) { isStr(name) && !isDunder(view(asStr(name))) && (includesAll || value.isGetterSetter() || isListed(object, asStr(name), value)) ? result.add(Identifier::fromUid(vm(), atomOf(asStr(name)))) : void(); };
    for (ssize i = 0, size = isStr(object) ? asStr(object)->length() : hasElements(type) && object->type() < FirstArrayType ? TRY(length(object)) : 0; i < size; ++i)
        result.add(Identifier::from(vm(), static_cast<uint64_t>(i)));
    for (unsigned unused; auto* name : { &names().length, &names().name, &names().prototype, &names().stack, &names().message, &names().cause }) {
        if (includesAll && ((isList(object) && name == &names().length) || TRY(specialProperty(object, *name, unused))))
            result.add(*name);
    }
    FOR_EACH(key, hasItems(type) ? JSValue(object) : emptyTuple()) {
        if (JSString* name = nameOfKey(key))
            result.add(Identifier::fromUid(vm(), atomOf(name)));
    }
    if (PyDict* dict = type->hasDict() && (isType(object) || isModule(object) || hasMaterializedDict(object)) ? instanceDict(object) : nullptr) {
        FOR_EACH(key, TRY(dict->keys()))
            add(key, isType(object) ? orNone(TRY(dict->find(key))) : None);
    }
    object->structure()->forEachProperty(vm(), [&](const PropertyTableEntry& entry) {
        if (object->getDirect(entry.offset()) && !entry.key()->isSymbol() && !isDunder(entry.key()) && (includesAll || !hasItems(type)))
            result.add(Identifier::fromUid(vm(), entry.key()));
        return true;
    });
    return true;
}
void JSView::getOwnPropertyNames(JSObject* object, JSGlobalObject* global, PropertyNameArrayBuilder& result, DontEnumPropertiesMode mode) { (isTypedArrayType(object->type()) ? object->classInfo()->parentClass : JSObject::info())->methodTable.getOwnPropertyNames(object, global, result, mode); }
void addNamesBesidesElements(JSObject* object, PropertyNameArrayBuilder& result, DontEnumPropertiesMode mode)
{
    FromJS scope;
    TRY_VOID(!result.includeStringProperties() || addNames(object, result, mode == DontEnumPropertiesMode::Include));
    if (JSObject* overlay = overlayOf(object))
        JSObject::getOwnPropertyNames(overlay, global(), result, mode);
}

bool JSView::customHasInstance(JSObject* object, JSGlobalObject* global, JSValue value)
{
    if (isFunction(object) || isMethod(object) || isBuiltin(object))
        return value.isObject() && JSObject::defaultHasInstance(global, value, object->get(global, names().prototype));
    if (isExactAnyDict(object) || isTuple(object) || isList(object) || isExactView(object))
        return refuse("The right side of instanceof is not callable"_s, true);
    FromJS scope;
    return TRY(isInstance(value, object)) || (isType(object) && isForeign(value) && JSObject::defaultHasInstance(global, value, prototypeFor(asType(object))));
}
static bool setBase(PyType* type, PyType* base, bool shouldThrow) { return unlessRefused(base && setAttr(type, ID(__bases__), tupleOf(base)), shouldThrow); }
bool PyPrototype::setPrototype(JSObject* object, JSGlobalObject* global, JSValue prototype, bool shouldThrow)
{
    bool affectsClass = prototype != object->getPrototypeDirect() && object->isStructureExtensible() && !leadsTo(prototype, object);
    return (!affectsClass || (FromJS(), setBase(as<Self>(object)->owner, typeForPrototype(prototype), shouldThrow))) && Base::setPrototype(object, global, prototype, shouldThrow);
}
bool JSView::setPrototype(JSObject* object, JSGlobalObject* global, JSValue prototype, bool shouldThrow)
{
    if (prototype == getPrototype(object, global))
        return true;
    if ((isType(object) && !isType(prototype)) || prototype == object->getPrototypeDirect() || !object->isStructureExtensible())
        return refuse(ReadonlyPropertyWriteError, shouldThrow);
    if (isType(object))
        return FromJS(), setBase(asType(object), asType(prototype), shouldThrow);
    if (FromJS scope; !leadsTo(prototype, object)) {
        PyType* type = TRY(typeForPrototype(prototype));
        TRY(unlessRefused(type == typeOf(object) || setAttr(object, ID(__class__), type) || swallow(ty().TypeError), shouldThrow));
    }
    return JSObject::setPrototype(object, global, prototype, shouldThrow);
}
// Callables share their structures.
JSValue JSView::getPrototype(JSObject* object, JSGlobalObject*)
{
    JSValue stored = object->getPrototypeDirect();
    if (isTypeCell(object))
        return leadsTo(baseOf(asType(object)), object) ? stored : lent(baseOf(asType(object)));
    int flags = stored == global()->functionPrototype() ? flagsOfCode(object) : 0;
    return flags & CO_COROUTINE ? global()->asyncFunctionPrototype() : flags & CO_ASYNC_GENERATOR ? global()->asyncGeneratorFunctionPrototype() : flags & CO_GENERATOR ? global()->generatorFunctionPrototype() : stored;
}

static Maybe inherited(PyPrototype* self, PropertyName name, JSValue receiver, bool mustBeOwn, bool needsValue)
{
    PyType* owner = self->owner;
    if (name == names().constructor)
        return owner;
    bool isForeignProperty = false, isInstance = receiver != self && !mustBeOwn && isInstanceOf(receiver, owner);
    auto find = [&](PyType* type) { return (name.isSymbol() || (overridesAttribute(type, name) && protocolOf(type, name)) ? JSValue() : definition(type, strOf(name), name, &isForeignProperty)) ?: protocolOf(type, name); };
    JSValue found = find(owner);
    if (isForeignProperty)
        return JSObject::defaultHasInstance(global(), self, found) ? JSValue() : peek(asObject(found), name);
    if (PyType* parent = mustBeOwn && found ? ownerOfPrototype(asObject(self->getPrototypeDirect())) : nullptr; parent && find(parent) == found)
        return JSValue();
    if (!found && isInstance && isForeign(receiver) && owner == typeOf(receiver) && owner->tp_getattro == slotGetAttrHook && !name.isSymbol() && name != names().then && name != names().toJSON && !self->above->hasProperty(global(), name))
        return hasError() ? Maybe() : getOptionalAttr(receiver, strOf(name));
    auto get = found && found.isObject() && (!isForeign(found) || (takesSelf(found) && !name.isSymbol() && owner->lookup(strOf(name)) == found)) ? typeOf(found)->tp_descr_get : nullptr;
    if (get && !needsValue && !isSlot(found))
        return None;
    if (!get || (!isInstance && (isDataDescriptor(found) || typeOf(found)->has(MethodDescriptor) || isForeign(found))))
        return get ? formOf(found) : found;
    JSValue result = get(found, isInstance ? receiver : JSValue(), isInstance ? typeOf(receiver) : owner);
    return result || swallow(ty().AttributeError) ? result : Maybe();
}
bool PyPrototype::getOwnPropertySlot(JSObject* object, JSGlobalObject* global, PropertyName name, PropertySlot& slot)
{
    if (bool isFound = Base::getOwnPropertySlot(object, global, name, slot); isFound || slot.isVMInquiry() || name.isPrivateName() || (rt().objectAskedByPython == slot.thisValue() && slot.thisValue() != object && name != names().constructor))
        return isFound;
    FromJS scope;
    PyDict* rules = rulesOf(as<Self>(object)->owner);
    return fill(slot, object, inherited(as<Self>(object), name, slot.thisValue(), isOwn(slot), needsValue(slot)), dontEnum | (rules && !name.isSymbol() ? attributesIn(rules, strOf(name)) & ~isDeleted : 0));
}

static bool isForClass(JSCell* prototype, PropertyName name) { return !name.isSymbol() && name != names().constructor && name != names().underscoreProto && !as<PyPrototype>(prototype)->owner->has(ImmutableType) && !parseIndex(name); }
bool PyPrototype::put(JSCell* cell, JSGlobalObject* global, PropertyName name, JSValue value, PutPropertySlot& slot)
{
    slot.disableCaching();
    if (JSValue self = slot.thisValue(); self != cell && self != rt().objectAskedByPython && isForeign(self) && !name.isSymbol() && as<Self>(cell)->owner->tp_setattro != genericSetAttr && isInstanceOf(self, as<Self>(cell)->owner))
        return FromJS(), unlessRefused(setAttr(self, intern(strOf(name)), value), slot.isStrictMode());
    if (slot.thisValue() != cell || !isForClass(cell, name) || isIntercepted(asObject(cell), name))
        return ordinarySetSlow(global, asObject(cell), name, value, slot.thisValue(), slot.isStrictMode());
    FromJS scope;
    return unlessRefused(setAttr(as<Self>(cell)->owner, intern(strOf(name)), memberFor(value, false)), slot.isStrictMode());
}
bool PyPrototype::deleteProperty(JSCell* cell, JSGlobalObject* global, PropertyName name, DeletePropertySlot& slot)
{
    if (slot.disableCaching(); !isForClass(cell, name))
        return Base::deleteProperty(cell, global, name, slot);
    FromJS scope;
    return unlessRefused(delAttr(as<Self>(cell)->owner, strOf(name)) || swallow(ty().AttributeError), false);
}
bool PyPrototype::defineOwnProperty(JSObject* object, JSGlobalObject* global, PropertyName name, const PropertyDescriptor& descriptor, bool shouldThrow)
{
    if (!isForClass(object, name))
        return Base::defineOwnProperty(object, global, name, descriptor, shouldThrow);
    PropertyDescriptor current;
    bool exists = object->getOwnPropertyDescriptor(global, name, current);
    TRY(!hasError() && validateAndApplyPropertyDescriptor(global, nullptr, name, object->isStructureExtensible(), descriptor, exists, current, shouldThrow));
    FromJS scope;
    PyType* owner = as<Self>(object)->owner;
    JSString* text = intern(strOf(name));
    bool wasAccessor = exists && current.isAccessorDescriptor();
    JSValue getter = descriptor.getterPresent() ? descriptor.getter() : wasAccessor ? current.getter() : None, setter = descriptor.setterPresent() ? descriptor.setter() : wasAccessor ? current.setter() : None;
    JSValue value = descriptor.isAccessorDescriptor() ? descriptorOfForm(getter) ?: TRY(call(supportAttr(ID(property_of)), getter, setter)) : memberFor(descriptor.value(), false) ?: exists ? JSValue() : None;
    unsigned attributes = (exists ? descriptor.attributesOverridingCurrent(current) : descriptor.attributes()) & (PropertyAttribute::ReadOnly | PropertyAttribute::DontDelete);
    if (PyDict* rules = rulesOf(owner))
        rules->pop(text);
    return unlessRefused(!value || setAttr(owner, text, value), shouldThrow) && (!attributes || guard(owner)->set(text, pyInt(attributes)));
}
bool PyPrototype::preventExtensions(JSObject* object, JSGlobalObject* global) { return JSView::preventExtensions(as<Self>(object)->owner, global) && Base::preventExtensions(object, global); }

void PyPrototype::getOwnSpecialPropertyNames(JSObject* object, JSGlobalObject*, PropertyNameArrayBuilder& result, DontEnumPropertiesMode mode)
{
    TRY_VOID(mode == DontEnumPropertiesMode::Include);
    FromJS scope;
    result.add(names().constructor);
    PyType* parent = ownerOfPrototype(asObject(object->getPrototypeDirect()));
    for (JSValue base : *as<Self>(object)->owner->mro) {
        for (auto [key, value] : *(parent && parent->isSubtypeOf(asType(base)) ? newDict() : asType(base)->dict())) {
            if (isStr(key) && !isDunder(view(asStr(key))) && definition(as<Self>(object)->owner, asStr(key), atomOf(asStr(key))) == assignedValueOf(value, false))
                result.add(Identifier::fromUid(Py::vm(), atomOf(asStr(key))));
        }
    }
}

// Imports

JSValue importFromJS(JSGlobalObject* global, JSString* pathOrName)
{
    TRY(ensureRuntime(global));
    FromJS scope;
    if (!rt().seesJavaScript && !SUCCEEDS(importModule(ID(_js))))
        printError(), fatalError("cannot import _js");
    return lent(call(supportAttr(ID(import_python)), pathOrName));
}

static std::atomic<bool> hasMountedPackages;
bool addMountedPackages() { return !hasMountedPackages || call(importAttr(ID(site), ID(addsitedir)), format("%s/lib/python3.15/site-packages", embeddedPrefix)); }
void didMountPackages(VM& vm)
{
    hasMountedPackages = true;
    TRY_VOID(vm.pythonRuntime);
    FromJS scope;
    addMountedPackages();
}

void forgetProgram(VM& vm)
{
    TRY_VOID(vm.pythonRuntime && vm.pythonRuntime->seesJavaScript);
    FromJS scope;
    call(supportAttr(ID(forget_program)));
}

JSValue exportedNames(JSValue module)
{
    FromJS scope;
    return lent(call(supportAttr(ID(exported_names)), module));
}

PY_TYPE(JavaScriptFinder, "js.JavaScriptFinder", PyInstance, object, DisallowInstantiation)
STATICMETHOD(JavaScriptFinder, find_spec, "(fullname, path=None, target=None)")(JSString* name, JSValue path, JSValue target)
{
    TRY_OR(return None, !rt().ownsVM || equalStrings(name, "js"));
    JSValue specifier = equalStrings(name, "js") || equalStrings(name, "node") || equalStrings(name, "bun") ? name : embedder.bundledOrigin(global(), atomOf(name));
    auto isInLibrary = [](JSValue path) { return !isStr(path) || view(asStr(path)).startsWith("<frozen "_s) || view(asStr(path)).startsWith(StringView::fromLatin1(embeddedPrefix)) || view(asStr(path)).startsWith(view(asStr(rt().initialSys->get(ID(_stdlib_dir))))) || view(asStr(path)).contains("/site-packages"_s); };
    auto importer = frameInfoAt();
    while (importer && view(asStr(importer->code->filename)).contains("importlib"_s))
        importer = importer->caller();
    // Libraries try to import what may not be there.
    if (!specifier && isNone(path) && (!importer || (target != True && isInLibrary(importer->code->filename)) || TRY(contains(rt().initialSys->get(ID(stdlib_module_names)), name))))
        return None;
    JSString* tail = Str(name).substring(Str(name).reverseFind('.') + 1);
    FOR_EACH(entry, isNone(path) ? TRY(sysAttr(ID(path))) : path) {
        if (!specifier && isIdentifier(tail) && !isInLibrary(entry))
            specifier = embedder.resolve(global(), asStr(entry), tail, isNone(path));
    }
    return specifier ? call(importAttr(ID(_js), ID(make_spec)), name, specifier) : None;
}
JSValue javaScriptFinder() { return TYPE(JavaScriptFinder); }
// A directory is found before the module that has its name.
JSValue executorOfNamespaces()
{
    static constexpr MethodDef execute { "exec_module", [](JSValue, const Args& args) -> JSValue {
        JSValue spec = TRY(checkPositional("exec_module", args.size(), 1, 1) ? getAttr(args[0], ID(__spec__)) : JSValue()), name = isNone(spec) ? None : TRY(getAttr(spec, ID(name)));
        TRY_OR(return None, name.isString());
        ssize dot = Str(asStr(name)).reverseFind('.');
        JSValue parent = dot > 0 ? TRY(getOptionalItem(rt().modules, Str(asStr(name)).substring(0, dot))) : JSValue();
        JSValue other = TRY(JavaScriptFinder_find_spec(asStr(name), parent ? TRY(getAttr(parent, ID(__path__))) : None, None));
        return isNone(other) ? None : call(supportAttr(ID(fill_namespace)), args[0], other);
    } };
    return newBuiltin(execute, None);
}

DEF(_js, resolve, "($module, specifier, directory, /)")(JSString* specifier, JSString* directory) { return rt().ownsVM ? None : orNone(embedder.resolveSpecifier(global(), specifier, directory)); }
static JSValue load(JSString* specifier, JSString* referrer, bool isAsync)
{
    return rt().ownsVM ? raise(ty().ImportError, "module %U does not support loading in subinterpreters", specifier) : checked((Departure(), embedder.require(global(), specifier, referrer, isAsync)));
}
DEF(_js, require, "($module, specifier, referrer, /)")(JSString* specifier, JSString* referrer) { return load(specifier, referrer, false); }
DEF(_js, import_, "($module, specifier, referrer, /)")(JSString* specifier, JSString* referrer) { return load(specifier, referrer, true); }
#if ENABLE(AOT)
DEF(_js, compile, "($module, program, /)")(PyList* program) { return compileProgram(program); }
#endif
DEF(_js, wait, "($module, awaitable, /)")(JSValue awaitable) { return runUntilComplete(awaitable); }
DEF(_js, futures_holding_up, "($module, promise, /)")(JSValue promise) { return futuresHoldingUp(promise); }
DEF(_js, run_as_guest, "($module, /)")() { return runEventLoopAsGuest(); }
DEF(_js, typeof, "($module, value, /)")(JSValue value) { return jsTypeStringForValue(global(), value); }
DEF(_js, unwrap, "($module, result, /)")(JSValue result) { return valueOfResult(result) ?: hasError() ? JSValue() : raiseStopIteration(None); }
DEF(_js, as_exception, "($module, value, /)")(JSValue value) { return exceptionFromThrownValue(value); }
DEF(_js, as_thrown, "($module, error, /)")(JSValue value) { return isExceptionClass(value) ? call(value) : isException(value) ? thrownValueFromException(as<PyException>(value)) : value; }
DEF(_js, origin_of, "($module, function, /)")(JSValue value)
{
    auto* function = dynamicDowncast<JSFunction>(value);
    return function && !function->isHostOrBuiltinFunction() && function->type() == JSFunctionType ? tupleOf(newStr(function->jsExecutable()->sourceURL()), pyInt(function->jsExecutable()->firstLine())) : tupleOf(emptyStr(), pyInt(1));
}
DEF(_js, define, "($module, object, key, descriptor, /)")(JSValue object, JSValue key, JSValue value)
{
    if (!hasJSType(object, FinalObjectType) || !(key.isSymbol() || (key.isString() && isIdentifier(asStr(key)))))
        return typeError("define() takes a plain object and a name");
    JSValue form = typeOf(value)->tp_descr_get && !isForeign(value) ? formOf(value) : lent(value);
    Identifier name = key.toPropertyKey(global());
    return form.isGetterSetter() ? asObject(object)->putDirectAccessor(global(), name, as<GetterSetter>(form), PropertyAttribute::DontEnum | PropertyAttribute::Accessor) : asObject(object)->putDirect(vm(), name, form, dontEnum), None;
}

PY_MODULE(_js, "_js")(PyModule* module)
{
    if (exported())
        return module->dict->merge(asDict(exported()), PyDict::Merge::KeepExisting);
    TRY(willUseEventLoop() && addForeignTypes(module) && module->add("mixins", newDict()) && module->add("builtins", newDict()) && module->add("prototypes", newDict()) && module->add("keywords", newSet()) && module->add("globalThis", global()->globalThis()) && module->add("null", jsNull()));
    PyDict* globals = module->dict->copy();
    globals->set(ID(__builtins__), rt().initialBuiltins->copy());
    support() = exported() = globals;
    vm().javaScriptSeesNoPythonValues.fireAll(vm(), "Python values are shared");
    rt().seesJavaScript = true;
    auto* code = as<PyCode>(TRY(libraryCode("_js_support", true)));
    replaceFilename(code, code->filename, STR("<frozen importlib._bootstrap>"));
    if (!SUCCEEDS(evalCode(code, globals, globals)))
        printError(), fatalError("cannot import _js");
    // Programs can get at the globals.
    PyDict* own = globals->copy();
    for (JSString* name : { ID(mixins), ID(builtins), ID(prototypes), ID(keywords) })
        own->set(name, callMethod(own->get(name), ID(copy)));
    for (PyList* classes : { own->values(), asDict(own->get(ID(builtins)))->values() }) {
        for (JSValue value : classes->span())
            isTypeCell(value) && isMixin(asType(value)) && (asType(value)->modified(), asType(value)->flags |= ImmutableType);
    }
    return support() = own, addPrototypes(), module->dict->merge(globals) && visitRunningLoop();
}

JSCell* lentUnlessDead(JSCell* cell) { return isDead(cell) ? nullptr : lent(cell); }

#include "PyInterop.inc"

} // namespace JSC::Py

namespace JSC {

void JSObject::putDirectForPython(VM& vm, PropertyName name, JSValue value, unsigned attributes)
{
    PutPropertySlot slot(this);
    putDirectInternal<PutModeDefineOwnPropertyWithoutHooks>(vm, name, value, attributes, slot);
}

JSObject* JSObject::overlayOfPythonObject(bool createsIt)
{
    JSObject* overlay = Py::overlayOf(this);
    if (!overlay && createsIt)
        putDirectForPython(vm(), Py::overlayKey(), overlay = constructEmptyObject(vm(), Py::global()->nullPrototypeObjectStructure()), static_cast<unsigned>(PropertyAttribute::DontEnum));
    return overlay ?: this;
}

// These run no code.
JSValue JSObject::getDirectFromPythonObject(PropertyName name, unsigned* attributesOrNull) const
{
    unsigned ignored, &attributes = attributesOrNull ? *attributesOrNull : ignored;
    auto* self = const_cast<JSObject*>(this);
    if (JSValue value = Py::overlayOf(self) ? Py::overlayOf(self)->getDirect(vm(), name, attributes) : JSValue(); value || name.isSymbol())
        return value;
    Py::PyDict* dict = Py::isAnyDict(self) ? Py::asDict(self) : Py::dictAtHand(self);
    if (!dict)
        return Py::lent(Py::storedProperty(self, name, attributes));
    JSString* key = Py::strOf(name);
    Py::ssize index = dict->isNative() ? Py::indexOfCollidingKey(dict, key, Py::hashStr(key)) : -1;
    JSValue value = index >= 0 ? dict->storedValueOf(dict->table->entries()[index]) : JSValue();
    return attributes = value && value.isGetterSetter() ? static_cast<unsigned>(PropertyAttribute::Accessor) : 0, Py::lent(value);
}

ASCIILiteral JSObject::putDirectToPythonObject(PropertyName name, JSValue value, unsigned attributes)
{
    JSObject* overlay = overlayOfPythonObject(true);
    bool success = value.isGetterSetter() ? overlay->putDirectNonIndexAccessor(vm(), name, Py::as<GetterSetter>(value), attributes) : value.isCustomGetterSetter() ? overlay->putDirectCustomAccessor(vm(), name, value, attributes) : overlay->putDirect(vm(), name, value, attributes);
    return success ? ASCIILiteral() : ReadonlyPropertyChangeError;
}

} // namespace JSC
