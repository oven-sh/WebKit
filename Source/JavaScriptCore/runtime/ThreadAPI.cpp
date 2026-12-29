/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "ThreadAPI.h"

#include "AOTCompiledCallee.h"
#include "AOTImage.h"
#include "AOTObject.h"
#include "AOTObjectModel.h"
#include "AOTProgramTables.h"
#include "AOTPropertyWalk.h"
#include "AOTRemovableFeature.h"
#include "AOTSharingCheck.h"
#include "AOTSlotAccess.h"
#include "AOTOwnership.h"
#include "AtomicSlots.h"
#include "ErrorInstanceInlines.h"
#include "ErrorPrototype.h"
#include "ErrorSettings.h"
#include "GetterSetter.h"
#include "InternalFieldTuple.h"
#include "InternalFunctionInlines.h"
#include "JSBoundFunction.h"
#include "JSCBuiltins.h"
#include "JSCInlines.h"
#include "JSPromise.h"
#include "JSThread.h"
#include "ObjectConstructor.h"
#include "ProxyObject.h"
#include "RegExpGlobalDataInlines.h"
#include "ThreadCarrierInlines.h"
#include "ThreadRestriction.h"
#include "ThreadSynchronization.h"
#include "ThreadWait.h"
#include <wtf/Bag.h>
#include <wtf/RunLoop.h>
#include <wtf/Scope.h>
#include <wtf/TZoneMallocInlines.h>
#include <wtf/text/MakeString.h>

namespace JSC {

WTF_MAKE_STRUCT_TZONE_ALLOCATED_IMPL(ThreadRealmState);

ThreadRealmState::ThreadRealmState(JSGlobalObject* globalObject)
{
#if USE(BUN_JSC_ADDITIONS)
    asyncContextData = InternalFieldTuple::create(globalObject->vm(), globalObject->internalFieldTupleStructure(), jsUndefined(), jsUndefined());
#endif
    reset(globalObject);
}

void ThreadRealmState::findRegExpGlobalData(JSGlobalObject* realm)
{
    if (realmOfLastRegExpGlobalData)
        ThreadCarrier::of(realm->vm()).didLeaveRealm(realmOfLastRegExpGlobalData);
    lastRegExpGlobalData = &realm->m_regExpGlobalDataOfThreads.ensure(realm->vm(), realm);
    realmOfLastRegExpGlobalData = realm;
}

void ThreadRealmState::reset(JSGlobalObject* globalObject)
{
    VM& vm = globalObject->vm();
    regExpGlobalDataIn(globalObject).reset(vm, globalObject);
#if USE(BUN_JSC_ADDITIONS)
    asyncContextData->putInternalField(vm, 0, jsUndefined());
    asyncContextData->putInternalField(vm, 1, jsUndefined());
#endif
}

template<typename Visitor>
void ThreadRealmState::visitAggregateImpl(Visitor& visitor)
{
    visitor.appendUnbarriered(realmOfLastRegExpGlobalData);
#if USE(BUN_JSC_ADDITIONS)
    visitor.appendUnbarriered(asyncContextData);
#endif
}

DEFINE_VISIT_AGGREGATE(ThreadRealmState);

Exception* throwConcurrentAccessError(JSGlobalObject* globalObject, ThrowScope& scope, const String& message)
{
    return throwException(globalObject, scope, ErrorInstance::create(globalObject->vm(), globalObject->threadClassStructure(ThreadClass::ConcurrentAccessError), message.impl(), JSValue()));
}

static Structure* structureForNewTarget(JSGlobalObject* globalObject, CallFrame* callFrame, ThreadClass which)
{
    auto scope = DECLARE_THROW_SCOPE(globalObject->vm());
    JSObject* newTarget = asObject(callFrame->newTarget());
    if (newTarget == callFrame->jsCallee())
        return globalObject->threadClassStructure(which);
    JSGlobalObject* realm = getFunctionRealm(globalObject, newTarget);
    RETURN_IF_EXCEPTION(scope, nullptr);
    RELEASE_AND_RETURN(scope, InternalFunction::createSubclassStructure(globalObject, newTarget, realm->threadClassStructure(which)));
}

#define DEFINE_THREAD_FUNCTION(name) \
    static JSC_DECLARE_HOST_FUNCTION(name); \
    JSC_DEFINE_HOST_FUNCTION(name, (JSGlobalObject* globalObject, [[maybe_unused]] CallFrame* callFrame))

#define BEGIN_THREAD_METHOD(Type, receiver, description) \
    VM& vm = globalObject->vm(); \
    auto scope = DECLARE_THROW_SCOPE(vm); \
    auto* receiver = dynamicDowncast<Type>(callFrame->thisValue()); \
    if (!receiver) [[unlikely]] \
        return throwVMTypeError(globalObject, scope, description " called on an incompatible receiver"_s)

DEFINE_THREAD_FUNCTION(callThreadClassWithoutNew)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    return throwVMTypeError(globalObject, scope, makeString("Cannot call "_s, uncheckedDowncast<JSFunction>(callFrame->jsCallee())->name(vm), " without new"_s).impl());
}

template<typename Type, ThreadClass which>
static EncodedJSValue constructWithoutArguments(JSGlobalObject* globalObject, CallFrame* callFrame)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    Structure* structure = structureForNewTarget(globalObject, callFrame, which);
    RETURN_IF_EXCEPTION(scope, { });
    return JSValue::encode(Type::create(vm, structure));
}

DEFINE_THREAD_FUNCTION(constructThread)
{
    assumeThreadsEnabledIs<true>();
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    if (!callFrame->argument(0).isCallable())
        return throwVMTypeError(globalObject, scope, "Thread constructor requires a function"_s);
#if ENABLE(AOT)
    const AOT::Image* image = AOT::Image::current();
    // Only a test run has those. They are released and linked again with no regard for the loads of other threads.
    if (image && image->hasReloadableModules()) [[unlikely]]
        return throwVMTypeError(globalObject, scope, "Cannot start a thread, because this test run can mock modules. Run \"bun test --aot --useJSThreads --isolate\""_s);
    auto function = image ? AOT::functionOf(callFrame->uncheckedArgument(0).asCell()) : std::nullopt;
    if (image && (!function || function->index() != ThreadCarrier::of(vm).checkedFunction)) [[unlikely]] {
        for (JSCell* target = callFrame->uncheckedArgument(0).asCell(); auto* bound = dynamicDowncast<JSBoundFunction>(target);) {
            target = bound->targetFunction();
            function = AOT::functionOf(target);
        }
        auto entries = image->programTables().onlyEntriesOfThreads();
        if (!entries.empty() && !(function && std::ranges::binary_search(entries, function->index())))
            return throwVMTypeError(globalObject, scope, "Cannot start a thread here, because the build did not see this use of Thread. Pass Thread to this code from code that is compiled"_s);
        if (function)
            ThreadCarrier::of(vm).checkedFunction = function->index();
    }
#endif
    Structure* structure = callFrame->newTarget() == callFrame->jsCallee() ? globalObject->threadClassStructure(ThreadClass::Thread) : structureForNewTarget(globalObject, callFrame, ThreadClass::Thread);
    RETURN_IF_EXCEPTION(scope, { });
    JSThread* thread = JSThread::create(vm, structure, ArgList(callFrame));
#if ENABLE(AOT)
    if (auto* check = AOT::SharingCheck::ifRunning()) [[unlikely]]
        check->willStartThread(vm, ArgList(callFrame));
#endif
    if (JSThread::errorSettingsOfTurn(vm)) [[unlikely]]
        callRemovable<RemovableFeature::Threads, RemovedFeatureStub::Abort, ErrorSettings::endTurn>(vm);
    vm.didReachSynchronizationPoint();
    bool didStart = ThreadCarrier::of(vm).tryStart(thread);
    RETURN_IF_EXCEPTION(scope, { });
    if (!didStart)
        return throwVMRangeError(globalObject, scope, "Cannot start another thread"_s);
    return JSValue::encode(thread);
}

// Of Thread.prototype: a ThreadLocal of the realm's stand-ins. So that no realm gets hold of another through Thread.current.
static PropertyName threadStandInsName()
{
    static constinit SymbolImpl::StaticSymbolImpl symbol { "threadStandIns", SymbolImpl::s_flagIsPrivate };
    return PropertyName(&static_cast<SymbolImpl&>(symbol));
}

static JSObject* threadPrototypeOf(JSGlobalObject* globalObject)
{
    return globalObject->threadClassStructure(ThreadClass::Thread)->storedPrototypeObject();
}

bool JSThread::isCurrentHidden()
{
#if ENABLE(AOT)
    if (const AOT::Image* image = AOT::Image::current()) {
        auto entries = image->programTables().onlyEntriesOfThreads();
        return !entries.empty() && entries.back() == static_cast<uint32_t>(AOT::EndOfThreadEntries::HidesCurrentThread);
    }
#endif
    return false;
}

DEFINE_THREAD_FUNCTION(threadConstructorGetterCurrent)
{
    VM& vm = globalObject->vm();
    bool isHidden = JSThread::isCurrentHidden();
    JSThread* thread = vm.groupMember()->thread;
    bool isOfThisRealm = thread && thread->realm() == globalObject;
    if (isOfThisRealm && !isHidden)
        return JSValue::encode(thread);
    auto* standIn = uncheckedDowncast<JSThreadLocal>(threadPrototypeOf(globalObject)->getDirect(vm, threadStandInsName()));
    if (JSValue existing = standIn->value(vm); !existing.isUndefined())
        return JSValue::encode(existing);
    JSThread* made = JSThread::createStandIn(globalObject);
    if (isHidden) {
        made->setStructure(vm, Structure::preventExtensionsTransition(vm, made->structure()));
        made->setThreadBehind(vm, isOfThisRealm ? thread : JSThread::createStandIn(globalObject));
    }
    standIn->setValue(vm, made);
    return JSValue::encode(made);
}

DEFINE_THREAD_FUNCTION(threadConstructorFuncRestrict)
{
    auto scope = DECLARE_THROW_SCOPE(globalObject->vm());
    JSObject* object = callFrame->argument(0).getObject();
    if (!object)
        return throwVMTypeError(globalObject, scope, "Thread.restrict requires an object"_s);
    // Ordinary code takes the type of a cell for constant.
    globalObject->vm().group()->fireNoThreadsWatchpoint();
    scope.release();
    object->restrictToCurrentThread(globalObject);
    return JSValue::encode(object);
}

static EncodedJSValue SYSV_ABI beginJoin(JSGlobalObject* globalObject, CallFrame* callFrame, void*, ThreadWait& wait)
{
    assumeThreadsEnabledIs<true>();
    BEGIN_THREAD_METHOD(JSThread, thread, "Thread.prototype.join");
    if (JSThread::errorSettingsOfTurn(vm)) [[unlikely]]
        callRemovable<RemovableFeature::Threads, RemovedFeatureStub::Abort, ErrorSettings::willWait>(vm, !thread->isFinished());
    RELEASE_AND_RETURN(scope, JSValue::encode(thread->join(globalObject, vm, wait)));
}

static JSC_WAITING_FUNCTION EncodedJSValue JSC_HOST_CALL_ATTRIBUTES threadProtoFuncJoin(JSGlobalObject* globalObject, CallFrame* callFrame)
{
    JSC_WAIT(beginJoin, globalObject, callFrame, nullptr);
}

DEFINE_THREAD_FUNCTION(threadProtoFuncAsyncJoin)
{
    BEGIN_THREAD_METHOD(JSThread, thread, "Thread.prototype.asyncJoin");
    RELEASE_AND_RETURN(scope, JSValue::encode(thread->asyncJoin(globalObject)));
}

DEFINE_THREAD_FUNCTION(threadProtoGetterID)
{
    BEGIN_THREAD_METHOD(JSThread, thread, "Thread.prototype.id");
    return JSValue::encode(jsNumber(thread->id()));
}

DEFINE_THREAD_FUNCTION(constructThreadLock)
{
    return constructWithoutArguments<JSThreadLock, ThreadClass::Lock>(globalObject, callFrame);
}

DEFINE_THREAD_FUNCTION(threadLockProtoFuncHold)
{
    BEGIN_THREAD_METHOD(JSThreadLock, lock, "Lock.prototype.hold");
    JSValue function = callFrame->argument(0);
    auto callData = JSC::getCallDataInline(function);
    if (callData.type == CallData::Type::None)
        return throwVMTypeError(globalObject, scope, "Lock.prototype.hold requires a function"_s);
    RELEASE_AND_RETURN(scope, JSValue::encode(lock->hold(globalObject, function, callData)));
}

JSC_DEFINE_HOST_FUNCTION(threadLockPrivateFuncBeginHold, (JSGlobalObject* globalObject, CallFrame* callFrame))
{
    auto scope = DECLARE_THROW_SCOPE(globalObject->vm());
    auto* lock = dynamicDowncast<JSThreadLock>(callFrame->uncheckedArgument(0));
    if (!lock) [[unlikely]]
        return throwVMTypeError(globalObject, scope, "Lock.prototype.hold called on an incompatible receiver"_s);
    if (!callFrame->uncheckedArgument(1).isCallable()) [[unlikely]]
        return throwVMTypeError(globalObject, scope, "Lock.prototype.hold requires a function"_s);
    scope.release();
    lock->beginBuiltinHold(globalObject);
    return encodedJSUndefined();
}

// Its argument only keeps the lock alive.
JSC_DEFINE_HOST_FUNCTION(threadLockPrivateFuncEndHold, (JSGlobalObject* globalObject, CallFrame*))
{
    JSThreadLock::endBuiltinHold(globalObject->vm());
    return encodedJSUndefined();
}

DEFINE_THREAD_FUNCTION(threadLockProtoFuncAsyncHold)
{
    BEGIN_THREAD_METHOD(JSThreadLock, lock, "Lock.prototype.asyncHold");
    JSValue function = callFrame->argument(0);
    if (!function.isUndefined() && !function.isCallable())
        return throwVMTypeError(globalObject, scope, "Lock.prototype.asyncHold requires a function or no argument"_s);
    return JSValue::encode(lock->asyncHold(globalObject, function));
}

DEFINE_THREAD_FUNCTION(constructThreadCondition)
{
    return constructWithoutArguments<JSThreadCondition, ThreadClass::Condition>(globalObject, callFrame);
}

static EncodedJSValue SYSV_ABI beginWaitOnCondition(JSGlobalObject* globalObject, CallFrame* callFrame, void*, ThreadWait& wait)
{
    BEGIN_THREAD_METHOD(JSThreadCondition, condition, "Condition.prototype.wait");
    auto* lock = dynamicDowncast<JSThreadLock>(callFrame->argument(0));
    if (!lock)
        return throwVMTypeError(globalObject, scope, "Condition.prototype.wait requires a Lock"_s);
    scope.release();
    condition->beginWait(globalObject, vm, lock, wait, [](VM& vm, ThreadWait& wait) -> uintptr_t {
        JSThreadCondition::endWait(vm, wait);
        return encodedJSUndefined();
    });
    return encodedJSUndefined();
}

static JSC_WAITING_FUNCTION EncodedJSValue JSC_HOST_CALL_ATTRIBUTES threadConditionProtoFuncWait(JSGlobalObject* globalObject, CallFrame* callFrame)
{
    JSC_WAIT(beginWaitOnCondition, globalObject, callFrame, nullptr);
}

DEFINE_THREAD_FUNCTION(threadConditionProtoFuncAsyncWait)
{
    BEGIN_THREAD_METHOD(JSThreadCondition, condition, "Condition.prototype.asyncWait");
    auto* lock = dynamicDowncast<JSThreadLock>(callFrame->argument(0));
    if (!lock)
        return throwVMTypeError(globalObject, scope, "Condition.prototype.asyncWait requires a Lock"_s);
    RELEASE_AND_RETURN(scope, JSValue::encode(condition->asyncWait(globalObject, lock)));
}

DEFINE_THREAD_FUNCTION(threadConditionProtoFuncNotify)
{
    BEGIN_THREAD_METHOD(JSThreadCondition, condition, "Condition.prototype.notify");
    return JSValue::encode(jsNumber(condition->notify(vm, 1)));
}

DEFINE_THREAD_FUNCTION(threadConditionProtoFuncNotifyAll)
{
    BEGIN_THREAD_METHOD(JSThreadCondition, condition, "Condition.prototype.notifyAll");
    return JSValue::encode(jsNumber(condition->notify(vm, UINT_MAX)));
}

DEFINE_THREAD_FUNCTION(constructThreadLocal)
{
    return constructWithoutArguments<JSThreadLocal, ThreadClass::ThreadLocal>(globalObject, callFrame);
}

JSC_DEFINE_HOST_FUNCTION(threadLocalProtoGetterValue, (JSGlobalObject* globalObject, CallFrame* callFrame))
{
    BEGIN_THREAD_METHOD(JSThreadLocal, local, "ThreadLocal.prototype.value");
    return JSValue::encode(local->value(vm));
}

JSC_DEFINE_HOST_FUNCTION(threadLocalProtoSetterValue, (JSGlobalObject* globalObject, CallFrame* callFrame))
{
    BEGIN_THREAD_METHOD(JSThreadLocal, local, "ThreadLocal.prototype.value");
    local->setValue(vm, callFrame->argument(0));
    return encodedJSUndefined();
}

static EncodedJSValue createConcurrentAccessError(JSGlobalObject* globalObject, CallFrame* callFrame, Structure* structure)
{
    return JSValue::encode(ErrorInstance::create(globalObject, structure, callFrame->argument(0), callFrame->argument(1), nullptr, TypeNothing, ErrorType::Error, false));
}

DEFINE_THREAD_FUNCTION(callConcurrentAccessError)
{
    return createConcurrentAccessError(globalObject, callFrame, globalObject->threadClassStructure(ThreadClass::ConcurrentAccessError));
}

DEFINE_THREAD_FUNCTION(constructConcurrentAccessError)
{
    auto scope = DECLARE_THROW_SCOPE(globalObject->vm());
    Structure* structure = structureForNewTarget(globalObject, callFrame, ThreadClass::ConcurrentAccessError);
    RETURN_IF_EXCEPTION(scope, { });
    RELEASE_AND_RETURN(scope, createConcurrentAccessError(globalObject, callFrame, structure));
}

#undef BEGIN_THREAD_METHOD
#undef DEFINE_THREAD_FUNCTION

namespace {

// Not a JSFunction like the others, because with compiled code the prototype of a host function is locked.
class ConcurrentAccessErrorConstructor final : public InternalFunction {
public:
    static InternalFunction* create(VM& vm, JSGlobalObject* globalObject, ASCIILiteral name)
    {
        Structure* structure = createStructure(vm, globalObject, globalObject->m_errorStructure.constructor(globalObject));
        auto* constructor = new (NotNull, allocateCell<InternalFunction>(vm)) ConcurrentAccessErrorConstructor(vm, structure);
        constructor->finishCreation(vm, 1, name);
        return constructor;
    }

private:
    ConcurrentAccessErrorConstructor(VM& vm, Structure* structure)
        : InternalFunction(vm, structure, callConcurrentAccessError, constructConcurrentAccessError)
    {
    }
};

} // anonymous namespace

void installThreadAPI(VM& vm, JSGlobalObject* globalObject)
{
    constexpr unsigned dontEnum = static_cast<unsigned>(PropertyAttribute::DontEnum);
    JSObject* prototype;
    JSObject* constructor;

    auto install = [&](ThreadClass which, Structure* structure, ASCIILiteral name) {
        globalObject->m_threadClassStructures[static_cast<unsigned>(which)].set(vm, globalObject, structure);
        constructor->putDirect(vm, Identifiers::prototypeAtom(), prototype, dontEnum | PropertyAttribute::DontDelete | PropertyAttribute::ReadOnly);
        prototype->putDirect(vm, Identifiers::constructorAtom(), constructor, dontEnum);
        globalObject->putDirect(vm, Identifier::fromString(vm, name), constructor, dontEnum);
    };
    auto beginClass = [&](ThreadClass which, const ClassInfo* info, unsigned length, NativeFunction construct) {
        prototype = constructEmptyObject(globalObject);
        prototype->putDirect(vm, Identifiers::toStringTagSymbol(), jsNontrivialString(vm, info->className), dontEnum | PropertyAttribute::ReadOnly);
        constructor = JSFunction::create(vm, globalObject, length, info->className, callThreadClassWithoutNew, ImplementationVisibility::Public, NoIntrinsic, construct);
        install(which, Structure::create(vm, globalObject, prototype, TypeInfo(ObjectType, JSNonFinalObject::StructureFlags), info), info->className);
    };
    auto method = [&](JSObject* holder, ASCIILiteral name, unsigned length, NativeFunction function) {
        holder->putDirectNativeFunction(vm, globalObject, Identifier::fromString(vm, name), length, function, ImplementationVisibility::Public, NoIntrinsic, dontEnum);
    };
    auto accessor = [&](JSObject* holder, ASCIILiteral name, NativeFunction getter, NativeFunction setter, unsigned attributes = 0) {
        JSObject* getterFunction = JSFunction::create(vm, globalObject, 0, makeString("get "_s, name), getter, ImplementationVisibility::Public);
        JSObject* setterFunction = setter ? JSFunction::create(vm, globalObject, 1, makeString("set "_s, name), setter, ImplementationVisibility::Public) : nullptr;
        holder->putDirectNonIndexAccessor(vm, Identifier::fromString(vm, name), GetterSetter::create(vm, globalObject, getterFunction, setterFunction), dontEnum | PropertyAttribute::Accessor | attributes);
    };

    beginClass(ThreadClass::Thread, JSThread::info(), 1, constructThread);
    accessor(constructor, "current"_s, threadConstructorGetterCurrent, nullptr);
    method(constructor, "restrict"_s, 1, threadConstructorFuncRestrict);
    method(prototype, "join"_s, 0, threadProtoFuncJoin);
    method(prototype, "asyncJoin"_s, 0, threadProtoFuncAsyncJoin);
    accessor(prototype, "id"_s, threadProtoGetterID, nullptr);

    beginClass(ThreadClass::Lock, JSThreadLock::info(), 0, constructThreadLock);
    if (Options::useDFGJIT() && !vm.hasCompiledCode())
        prototype->putDirectBuiltinFunction(vm, globalObject, Identifiers::holdAtom(), threadOperationsHoldCodeGenerator(vm), dontEnum);
    else
        method(prototype, "hold"_s, 1, threadLockProtoFuncHold);
    method(prototype, "asyncHold"_s, 0, threadLockProtoFuncAsyncHold);
    globalObject->m_threadClassStructures[static_cast<unsigned>(ThreadClass::LockWaiters)].set(vm, globalObject, JSThreadLock::createStructureOfWaiters(vm, globalObject));

    beginClass(ThreadClass::Condition, JSThreadCondition::info(), 0, constructThreadCondition);
    method(prototype, "wait"_s, 1, threadConditionProtoFuncWait);
    method(prototype, "asyncWait"_s, 1, threadConditionProtoFuncAsyncWait);
    method(prototype, "notify"_s, 0, threadConditionProtoFuncNotify);
    method(prototype, "notifyAll"_s, 0, threadConditionProtoFuncNotifyAll);

    beginClass(ThreadClass::ThreadLocal, JSThreadLocal::info(), 0, constructThreadLocal);
    accessor(prototype, "value"_s, threadLocalProtoGetterValue, threadLocalProtoSetterValue, static_cast<unsigned>(PropertyAttribute::DontDelete));
    threadPrototypeOf(globalObject)->putDirect(vm, threadStandInsName(), JSThreadLocal::create(vm, globalObject->threadClassStructure(ThreadClass::ThreadLocal)), dontEnum);

    constexpr auto errorName = "ConcurrentAccessError"_s;
    prototype = constructEmptyObject(globalObject, globalObject->errorPrototype());
    prototype->putDirect(vm, Identifiers::nameAtom(), jsNontrivialString(vm, errorName), dontEnum);
    prototype->putDirect(vm, Identifiers::messageAtom(), jsEmptyString(vm), dontEnum);
    constructor = ConcurrentAccessErrorConstructor::create(vm, globalObject, errorName);
    install(ThreadClass::ConcurrentAccessError, ErrorInstance::createStructure(vm, globalObject, prototype), errorName);
}

static ALWAYS_INLINE JSObject* withoutGlobalProxy(JSObject* object)
{
    auto* proxy = dynamicDowncast<JSGlobalProxy>(object);
    return proxy ? proxy->target() : object;
}

static ALWAYS_INLINE JSObject* contextifiedObjectOf([[maybe_unused]] JSObject* object)
{
#if ENABLE(AOT)
    if (object->isGlobalObject()) [[unlikely]]
        return uncheckedDowncast<JSGlobalObject>(object)->contextifiedObject();
#endif
    return nullptr;
}

// Where the global object of a context keeps its properties. That may be the global object of another context.
static JSObject* objectBehindContext(JSObject* context)
{
    JSObject* object = contextifiedObjectOf(context);
    while (auto* proxy = dynamicDowncast<ProxyObject>(object))
        object = proxy->target();
    return withoutGlobalProxy(object);
}

namespace {

static bool isArithmetic(PropertyAtomic operation)
{
    using enum PropertyAtomic;
    return operation == Add || operation == Sub || operation == And || operation == Or || operation == Xor;
}

static ALWAYS_INLINE bool isLockedForAtomics(JSObject* object)
{
    return ThreadLocks::wordOf(object).load() & ThreadLocks::heldBit;
}

// Empty if the object has another structure, or if it is locked and that could move the slot. It neither locks nor collects.
static JSValue tryLoadKnownSlot(JSObject* object, StructureID structureID, PropertyOffset offset)
{
    // The test of the structure must not pass this thread's earlier stores.
    WTF::storeLoadFence();
    if (object->structureID() != structureID)
        return { };
    WTF::loadLoadFence();
    auto* slot = isInlineOffset(offset) ? std::next(object->inlineStorageUnsafe(), offset) : std::next(object->butterflyWithoutLock()->propertyStorage(), offsetInOutOfLineStorage(offset));
    const JSValue value = JSValue::decode(std::bit_cast<std::atomic<EncodedJSValue>*>(slot)->load());
    // This rests on StableSlots.h, and on there being no poll since that test.
    if (isInlineOffset(offset) && threadsUseJIT())
        return value;
    return isLockedForAtomics(object) || object->structureID() != structureID ? JSValue() : value;
}

// Takes no reference to the name, whose count every thread that uses it would be writing to. The string or symbol has one.
class AtomicProperty {
public:
    AtomicProperty(JSGlobalObject* globalObject, VM& vm, JSObject* object)
        : m_globalObject(globalObject)
        , m_vm(vm)
        , m_receiver(withoutGlobalProxy(object))
        , m_object(m_receiver)
    {
        while (contextifiedObjectOf(m_object))
            m_object = objectBehindContext(m_object);
    }

    ~AtomicProperty()
    {
        ensureStillAliveHere(m_receiver);
        ensureStillAliveHere(m_key);
    }

    void setKey(JSValue key)
    {
        auto scope = DECLARE_THROW_SCOPE(m_vm);
        m_index = key.tryGetAsUint32Index();
        if (m_index)
            return;
        key = key.toPropertyKeyValue(m_globalObject);
        RETURN_IF_EXCEPTION(scope, void());
        m_key = key.asCell();
        if (key.isSymbol()) {
            m_name = &asSymbol(key)->uid();
            return;
        }
        m_name = asString(key)->toAtomString(m_globalObject).data;
        RETURN_IF_EXCEPTION(scope, void());
        m_index = parseIndex(PropertyName(m_name));
    }

    JSObject* object() const { return m_object; }
    JSCell* key() const { return m_key; }
    Vector<JSCell*> cells() const { return { m_object, m_key ? m_key : m_object }; }
    ThreadScheduler::PropertyKey keyForWaiters() const { return { m_object, m_index ? 2 * static_cast<uint64_t>(*m_index) + 1 : std::bit_cast<uintptr_t>(m_name) }; }

    // Before the object's lock, which is the order of an assignment.
    template<typename Locker>
    ALWAYS_INLINE Bag<Locker> lockContexts() const
    {
        Bag<Locker> lockers;
        for (JSObject* context = m_receiver; context != m_object; context = objectBehindContext(context))
            lockers.add(context);
        return lockers;
    }

    // Does what the store would do on first use. The test of a field's type can load the module of a built-in.
    void prepareToStore([[maybe_unused]] JSValue value)
    {
#if ENABLE(AOT)
        if (AOT::Object* compiled = m_index || !value.isCell() ? nullptr : AOT::compiledObjectOrNull(m_object)) {
            if (const AOT::FieldData* field = compiled->fieldNamed(compiled->state(), m_name))
                std::ignore = compiled->state().objects->layouts.accept(*field, value);
        }
        // The methods of a class's prototype.
        if (m_object->type() == ObjectType)
            AOT::PropertyWalk::materializeLazyProperties(m_vm, m_object);
#endif
    }

    bool isOfPlainObjectOrArray() const { return m_receiver == m_object && (m_object->classInfo() == JSFinalObject::info() || m_object->classInfo() == JSArray::info()); }

    // Empty unless it is a writable property or a dense element of a plain object or an array.
    JSValue tryLoadWithoutLock()
    {
        // This outlasts the wake of a thread that has been handed the lock. Spinning threads that queued there would keep each other asleep.
        for (unsigned attempt = 0, waits = 0; attempt < 4 && m_receiver == m_object; ++attempt) {
            Structure* structure = WTF::opaque(m_object->structure());
            EnsureStillAliveScope keepStructure(structure);
            if ((structure->classInfoForCells() != JSFinalObject::info() && structure->classInfoForCells() != JSArray::info()) || structure->mayHaveImmutableProperties())
                return { };
            if (m_index ? !structure->isStructureExtensible() || hasAnyArrayStorage(structure->indexingType()) : structure->isDictionary())
                return { };
            unsigned attributes = 0;
            const PropertyOffset offset = m_index ? 0 : structure->get(m_vm, m_name, attributes);
            if (!isValidOffset(offset) || attributes & (PropertyAttribute::ReadOnly | PropertyAttribute::AccessorOrCustomAccessorOrValue))
                return { };
            for (; waits < 400 && isLockedForAtomics(m_object); ++waits)
                waits < 100 ? spinLoopPause(4) : Thread::yield();
            if (m_index)
                WTF::storeLoadFence();
            const JSValue value = m_index ? m_object->tryGetElementWithoutLock(*m_index).value_or(JSValue()) : tryLoadKnownSlot(m_object, structure->id(), offset);
            if (value && !isLockedForAtomics(m_object) && m_object->structure() == structure)
                return value;
        }
        return { };
    }

    // The contexts and the object are locked for these. No code of the program runs from the read to the last store: it would let go of the locks.
    enum class Intent : bool { Read, Write };
    JSValue load(Intent intent)
    {
        auto scope = DECLARE_THROW_SCOPE(m_vm);
        // The property may be a lastIndex.
        m_vm.didReachSynchronizationPoint();
        if (m_receiver != m_object) [[unlikely]] {
            checkProxiesOfContexts(intent);
            RETURN_IF_EXCEPTION(scope, { });
        }
        // The read must not pass this thread's earlier stores. An owner's lock is no fence, and not every store takes the lock.
        WTF::storeLoadFence();
        RELEASE_AND_RETURN(scope, read(intent));
    }

    JSValue read(Intent intent)
    {
        auto scope = DECLARE_THROW_SCOPE(m_vm);
        m_contextWithProperty = nullptr;
#if ENABLE(AOT)
        // Compiled code stores to a static field without the lock for as long as it lies in a variable.
        if (intent == Intent::Write && m_object->type() == CompiledClosureType)
            AOT::PropertyWalk::materializeLazyProperties(m_vm, m_object);
        if (AOT::Object* compiled = m_index ? nullptr : AOT::compiledObjectOrNull(m_object)) {
            m_field = compiled->writableFieldInSlot(m_name);
            if (m_field)
                return compiled->read(*m_field);
        }
#endif
        m_offset = offsetInPlainObject();
        if (isValidOffset(m_offset))
            return m_object->getDirect(m_offset);

        PropertySlot slot(m_object, PropertySlot::InternalMethodType::GetOwnProperty);
        bool exists = m_index ? m_object->methodTable()->getOwnPropertySlotByIndex(m_object, m_globalObject, *m_index, slot) : m_object->methodTable()->getOwnPropertySlot(m_object, m_globalObject, m_name, slot);
        RETURN_IF_EXCEPTION(scope, { });
        if (!exists && m_receiver != m_object) [[unlikely]] {
            exists = findInContexts(slot);
            RETURN_IF_EXCEPTION(scope, { });
        }
        if (!exists || !slot.isValue()) {
            throwTypeError(m_globalObject, scope, "Atomics operations on an object require an own data property"_s);
            return { };
        }
        if (intent == Intent::Write && (slot.attributes() & PropertyAttribute::ReadOnly)) {
            throwTypeError(m_globalObject, scope, ReadonlyPropertyWriteError);
            return { };
        }
        m_isOfAnotherObject = slot.isTaintedByOpaqueObject();
        RELEASE_AND_RETURN(scope, m_index ? slot.getValue(m_globalObject, *m_index) : slot.getValue(m_globalObject, m_name));
    }

    // After load(). False if a store that takes no lock has come in between.
    bool tryReplace(JSValue loaded, JSValue value)
    {
        if (m_receiver != m_object) [[unlikely]]
            return tryReplaceThroughContexts(loaded, value);
        return tryReplaceInObject(loaded, value);
    }

    bool tryReplaceInObject(JSValue loaded, JSValue value)
    {
#if ENABLE(AOT)
        if (m_field)
            return uncheckedDowncast<AOT::Object>(m_object)->tryReplaceAtomically(m_vm, *m_field, loaded, value);
#endif
        if (isValidOffset(m_offset)) {
            m_object->structure()->didReplaceProperty(m_offset);
            if (threadsUseJIT() && isInlineOffset(m_offset))
                return tryExchange(*m_object->locationForOffset(m_offset), loaded, value);
            m_object->putDirectOffset(m_vm, m_offset, value);
            return true;
        }

        constexpr bool shouldThrow = true;
        if (m_index) {
            m_object->methodTable()->putByIndex(m_object, m_globalObject, *m_index, value, shouldThrow);
            return true;
        }
        if (WriteBarrierBase<Unknown>* variable = globalVariableToWrite())
            return tryExchange(*variable, loaded, value);
        PutPropertySlot slot(m_object, shouldThrow);
        m_object->methodTable()->put(m_object, m_globalObject, m_name, value, slot);
        return true;
    }

    // After load(). Whether a store of an object would call its valueOf() or toString().
    bool convertsObjects(JSValue loaded) const
    {
        if (m_contextWithProperty)
            return false;
        if (loaded.isString())
            return hasPutOfHost();
        return m_index ? isTypedArrayType(m_object->type()) : m_name == Identifiers::lengthAtom().impl() && m_object->inherits<JSArray>();
    }

    // After load(). The object is only a view, such as the namespace of a mocked module, so its lock does not guard the value.
    bool isOfAnotherObject() const { return m_isOfAnotherObject; }

    // After load(). Whether a stop would come between the read and a store, or between two stores.
    bool storeStopsOtherThreads(JSValue loaded, JSValue value) const
    {
#if ENABLE(AOT)
        if (m_field && m_receiver != m_object) {
            AOT::State& state = uncheckedDowncast<AOT::Object>(m_object)->state();
            uint64_t bits = 0;
            return !state.objects->layouts.accept(*m_field, value) || !AOT::tryWriteSlot(state.instance, m_field->slot.representation(), &bits, value);
        }
#endif
        // process.env.TZ, whose case Windows ignores.
        return loaded.isString() && value.isString() && !m_index && !m_isOfAnotherObject && hasPutOfHost() && equalLettersIgnoringASCIICase(StringView(m_name), "tz"_s);
    }

    // The other properties that are stored to without the lock. Too rare for a compare-and-swap of their own.
    bool needsOtherThreadsStopped() const
    {
        if (m_index)
            return m_object->type() == DirectArgumentsType || m_object->type() == ScopedArgumentsType;
        return m_object->type() == RegExpObjectType && m_name == Identifiers::lastIndexAtom().impl();
    }

private:
    bool tryExchange(WriteBarrierBase<Unknown>& place, JSValue loaded, JSValue value)
    {
        if (WTF::atomicCompareExchangeStrong(std::bit_cast<EncodedJSValue*>(place.slot()), JSValue::encode(loaded), JSValue::encode(value)) != JSValue::encode(loaded))
            return false;
        m_vm.writeBarrier(m_object, value);
        return true;
    }

    // Such as process.env. Even a definition on it may convert the value or call an inherited setter.
    bool hasPutOfHost() const
    {
        return m_object->type() == ObjectType && m_object->structure()->typeInfo().overridesPut() && !isRestrictedToThread(m_object);
    }

    // A built-in, an element, or a var that has not been assigned. The context nearest to the object hides the others.
    NEVER_INLINE bool findInContexts(PropertySlot& slot)
    {
        auto scope = DECLARE_THROW_SCOPE(m_vm);
        Vector<JSObject*, 2> contexts;
        for (JSObject* context = m_receiver; context != m_object; context = objectBehindContext(context))
            contexts.append(context);
        while (!contexts.isEmpty()) {
            JSObject* context = contexts.takeLast();
            // Its method table would ask the handlers of the proxies.
            bool exists = m_index ? JSObject::getOwnPropertySlotByIndex(context, m_globalObject, *m_index, slot) : JSGlobalObject::getOwnPropertySlot(context, m_globalObject, m_name, slot);
            RETURN_IF_EXCEPTION(scope, false);
            if (exists) {
                m_contextWithProperty = context;
                return true;
            }
        }
        return false;
    }

    // Calling a trap would let go of the locks.
    NEVER_INLINE void checkProxiesOfContexts(Intent intent) const
    {
        auto scope = DECLARE_THROW_SCOPE(m_vm);
        // A read calls the first, and an assignment in a context all of them.
        const std::array traps { "getOwnPropertyDescriptor"_s, "get"_s, "set"_s, "defineProperty"_s };
        for (JSObject* context = m_receiver; context != m_object; context = objectBehindContext(context)) {
            for (auto* proxy = dynamicDowncast<ProxyObject>(contextifiedObjectOf(context)); proxy; proxy = dynamicDowncast<ProxyObject>(proxy->target())) {
                // The handler may have getters, which cannot run while the other threads are stopped.
                JSObject* handler = needsOtherThreadsStopped() ? nullptr : proxy->handler().getObject();
                for (ASCIILiteral name : std::span(traps).first(intent == Intent::Read ? 1 : traps.size())) {
                    bool isAbsent = handler && handler->get(m_globalObject, Identifier::fromString(m_vm, name)).isUndefinedOrNull();
                    RETURN_IF_EXCEPTION(scope, void());
                    if (!isAbsent) {
                        throwTypeError(m_globalObject, scope, "Atomics operations cannot be performed on a Proxy"_s);
                        return;
                    }
                }
            }
        }
    }

    NEVER_INLINE bool tryReplaceThroughContexts(JSValue loaded, JSValue value)
    {
        auto scope = DECLARE_THROW_SCOPE(m_vm);
        constexpr bool shouldThrow = false;
        bool didReplace = true;
        if (!m_contextWithProperty)
            didReplace = tryReplaceInObject(loaded, value);
        else if (m_index)
            JSObject::putByIndex(m_contextWithProperty, m_globalObject, *m_index, value, shouldThrow);
        else if (!hasPutOfHost() && m_object->isExtensible(m_globalObject)) {
            RETURN_IF_EXCEPTION(scope, false);
            // A definition can stop the others, which lets go of the locks unless they are stopped already.
            m_vm.group()->runWithOtherThreadsStopped(m_vm, [&] {
                didReplace = tryAddToObject(loaded, value);
            });
            RETURN_IF_EXCEPTION(scope, false);
            return didReplace;
        }
        RETURN_IF_EXCEPTION(scope, false);
        if (!didReplace || m_index)
            return didReplace;
        storeInContexts(value);
        RETURN_IF_EXCEPTION(scope, false);
        return true;
    }

    // All in one stop: after it the other threads go on before this one has its locks again.
    bool tryAddToObject(JSValue loaded, JSValue value)
    {
        auto scope = DECLARE_THROW_SCOPE(m_vm);
        JSValue current = read(Intent::Write);
        RETURN_IF_EXCEPTION(scope, false);
        if (current != loaded || !m_contextWithProperty)
            return false;
        constexpr bool shouldThrow = false;
        m_object->createDataProperty(m_globalObject, m_name, value, shouldThrow);
        RETURN_IF_EXCEPTION(scope, false);
        scope.release();
        storeInContexts(value);
        return true;
    }

    // Each context has a copy, which an assignment changes under the same locks. Its code reads a var from there.
    NEVER_INLINE void storeInContexts(JSValue value)
    {
        auto scope = DECLARE_THROW_SCOPE(m_vm);
        constexpr bool shouldThrow = false;
        publicationFence();
        for (JSObject* context = m_receiver; context != m_object; context = objectBehindContext(context)) {
            constexpr bool ignoreReadOnlyErrors = false;
            bool didPut = false;
            bool isVariable = symbolTablePutTouchWatchpointSet(uncheckedDowncast<JSGlobalObject>(context), m_globalObject, m_name, value, shouldThrow, ignoreReadOnlyErrors, didPut);
            RETURN_IF_EXCEPTION(scope, void());
            unsigned attributes = 0;
            if (!isVariable && (context->getDirect(m_vm, m_name, attributes) ? !(attributes & PropertyAttribute::ReadOnlyOrAccessorOrCustomAccessorOrValue) : context->isStructureExtensible()))
                context->putDirect(m_vm, m_name, value, attributes);
        }
    }

    PropertyOffset offsetInPlainObject() const
    {
        Structure* structure = m_object->structure();
        if (m_index || structure->classInfoForCells() != JSFinalObject::info() || structure->mayBePrototype() || structure->mayHaveImmutableProperties())
            return invalidOffset;
        unsigned attributes = 0;
        PropertyOffset offset = structure->getForLockedObject(m_vm, m_name, attributes);
        return attributes & (PropertyAttribute::ReadOnly | PropertyAttribute::AccessorOrCustomAccessorOrValue) ? invalidOffset : offset;
    }

    WriteBarrierBase<Unknown>* globalVariableToWrite() const
    {
        auto* global = dynamicDowncast<JSGlobalObject>(m_object);
        if (!global)
            return nullptr;
        WriteBarrierBase<Unknown>* variable;
        InlineWatchpointSet* set;
        {
            SymbolTable& table = *global->symbolTable();
            ConcurrentJSLocker locker(table.m_lock);
            auto entry = table.find(locker, m_name);
            if (entry == table.end(locker))
                return nullptr;
            variable = &global->variableAt(entry->value.scopeOffset());
            set = entry->value.watchpointSet();
        }
        if (set)
            set->invalidate(m_vm, StringFireDetail("Atomics wrote to the variable"));
        return variable;
    }

    JSGlobalObject* m_globalObject;
    VM& m_vm;
    JSObject* m_receiver;
    JSObject* m_object; // Behind all contexts, so that every way to name the property has the same lock and waiters.
    JSCell* m_key { nullptr };
    UniquedStringImpl* m_name { nullptr };
    std::optional<uint32_t> m_index;
    PropertyOffset m_offset { invalidOffset };
    JSObject* m_contextWithProperty { nullptr }; // If the object lacks it.
    bool m_isOfAnotherObject { false };
#if ENABLE(AOT)
    const AOT::FieldData* m_field { nullptr };
#endif
};

} // anonymous namespace

static bool isSameValueZeroForAtomics(JSGlobalObject* globalObject, JSValue a, JSValue b)
{
    if (a.isNumber() && b.isNumber() && std::isnan(a.asNumber()) && std::isnan(b.asNumber()))
        return true;
    return JSValue::strictEqual(globalObject, a, b);
}

static uintptr_t endWaitOnProperty(VM& vm, ThreadWait& wait)
{
    Ref waiter = adoptRef(*std::bit_cast<ThreadWaiter*>(wait.words[1]));
    vm.didSynchronizeWithOtherThreads();
    vm.didReachSynchronizationPoint();
    if (wait.wasWoken) [[likely]]
        return JSValue::encode(vm.smallStrings.okString());
    waiter->tryStopSleeping(vm);
    vm.group()->scheduler().removePropertyWaiter({ wait.cells[0], wait.words[0] }, waiter);
    return encodedJSValue();
}

// It is asynchronous without a ThreadWait.
static JSValue waitOnProperty(JSGlobalObject* globalObject, AtomicProperty& property, JSValue expected, JSValue timeoutValue, ThreadWait* wait)
{
    bool isAsync = !wait;
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    double milliseconds = timeoutValue.toNumber(globalObject);
    RETURN_IF_EXCEPTION(scope, { });
    Seconds timeout = std::isnan(milliseconds) ? Seconds::infinity() : Seconds::fromMilliseconds(std::max(milliseconds, 0.0));
    if (!isAsync) {
        checkThreadMayBlock(globalObject, "Atomics.wait"_s);
        RETURN_IF_EXCEPTION(scope, { });
    }

    auto resultFor = [&](JSCell* value) -> JSValue {
        if (!isAsync)
            return value;
        JSObject* result = constructEmptyObject(globalObject);
        result->putDirect(vm, Identifiers::asyncAtom(), jsBoolean(value->isObject()));
        result->putDirect(vm, Identifiers::valueAtom(), value);
        return result;
    };

    ThreadScheduler& scheduler = vm.group()->scheduler();
    auto key = property.keyForWaiters();
    auto hasExpectedValue = [&] {
        JSValue current = property.load(AtomicProperty::Intent::Read);
        RETURN_IF_EXCEPTION(scope, false);
        return isSameValueZeroForAtomics(globalObject, current, expected);
    };
    auto contextLockers = property.lockContexts<CellLocker>();
    CellLocker locker { property.object() };
    bool isExpected = hasExpectedValue();
    RETURN_IF_EXCEPTION(scope, { });
    if (!isAsync && JSThread::errorSettingsOfTurn(vm)) [[unlikely]]
        callRemovable<RemovableFeature::Threads, RemovedFeatureStub::Abort, ErrorSettings::willWait>(vm, isExpected && timeout);
    if (!isExpected)
        return resultFor(vm.smallStrings.notEqualString());
    if (!timeout)
        return resultFor(vm.smallStrings.timedOutString());

    if (!isAsync) {
        Ref waiter = ThreadWaiter::createSync(vm);
        scheduler.addPropertyWaiter(key, waiter.copyRef());
        locker.unlockEarly();
        contextLockers.clear();
        if (timeout.isInfinity()) {
            if (waiter->tryFallAsleep()) {
                wait->cells[0] = key.first;
                wait->cells[1] = property.key();
                wait->words[0] = key.second;
                wait->words[1] = std::bit_cast<uintptr_t>(&waiter.leakRef());
                wait->parkAndThen(ThreadParker::current(vm), endWaitOnProperty);
            }
            return vm.smallStrings.okString();
        }
        bool wasNotified = waiter->sleep(MonotonicTime::now() + timeout) == ThreadWaiter::Result::Woken || !scheduler.removePropertyWaiter(key, waiter);
        RETURN_IF_EXCEPTION(scope, { });
        return wasNotified ? vm.smallStrings.okString() : vm.smallStrings.timedOutString();
    }

    struct Timeout {
        RefPtr<RunLoop::DispatchTimer> timer;
        bool didFire { false };
    };
    auto state = Box<Timeout>::create();
    if (!timeout.isInfinity())
        ThreadScheduler::willUseEventLoop(vm);
    JSPromise* promise = JSPromise::create(vm, globalObject->promiseStructure());
    Ref waiter = ThreadWaiter::createAsync(vm, promise, property.cells(), [state](JSGlobalObject* globalObject, JSPromise* promise) {
        VM& vm = globalObject->vm();
        if (RefPtr timer = std::exchange(state->timer, nullptr); timer && !state->didFire) {
            timer->stop();
            // The function has a reference to the timer.
            timer->setFunction([] { });
        }
        promise->resolve(globalObject, vm, state->didFire ? vm.smallStrings.timedOutString() : vm.smallStrings.okString());
    });
    // The first ticket takes the lock of the realm, for which this thread may have let go of the object.
    isExpected = hasExpectedValue();
    if (scope.exception() || !isExpected) [[unlikely]] {
        waiter->wake();
        RETURN_IF_EXCEPTION(scope, { });
        return resultFor(vm.smallStrings.notEqualString());
    }
    if (!timeout.isInfinity()) {
        state->timer = RunLoop::currentSingleton().scheduleTimer(timeout, [weakGroup = ThreadSafeWeakPtr { *vm.group() }, key, waiter, state] {
            // The run loop can outlive the VM, whose waiters are then gone.
            RefPtr group = weakGroup.get();
            if (!group) {
                // The continuation will not do it. The timer has this function, and with it the state.
                state->timer = nullptr;
                return;
            }
            if (!group->scheduler().removePropertyWaiter(key, waiter))
                return;
            state->didFire = true;
            waiter->wake();
        });
    }
    scheduler.addPropertyWaiter(key, WTF::move(waiter));
    return resultFor(promise);
}

// Returns the value that the property had.
static JSValue modifyPropertyAtomically(JSGlobalObject* globalObject, VM& vm, AtomicProperty& property, PropertyAtomic operation, JSValue operand, JSValue replacement)
{
    auto scope = DECLARE_THROW_SCOPE(vm);
    property.prepareToStore(operation == PropertyAtomic::CompareExchange ? replacement : operand);
    RETURN_IF_EXCEPTION(scope, { });
    auto contextLockers = property.lockContexts<CellLocker>();
    ThreadLocks::setSpinsLong(!isArithmetic(operation));
    CellLocker locker { property.object() };
    ThreadLocks::setSpinsLong(false);
    std::optional<StopOtherThreadsScope> stopOtherThreads;
    std::optional<DeferGCForAWhile> deferGC;
    for (;;) {
        // load() can call the getters of a proxy's handler.
        JSValue current = stopOtherThreads ? property.read(AtomicProperty::Intent::Write) : property.load(AtomicProperty::Intent::Write);
        RETURN_IF_EXCEPTION(scope, { });

        JSValue next;
        if (operation == PropertyAtomic::Store || operation == PropertyAtomic::Exchange)
            next = operand;
        else if (operation == PropertyAtomic::CompareExchange)
            next = isSameValueZeroForAtomics(globalObject, current, operand) ? replacement : JSValue();
        else if (!current.isNumber() && !current.isBigInt())
            throwTypeError(globalObject, scope, "Atomics arithmetic requires the property to be a number or a BigInt"_s);
        else if (operation == PropertyAtomic::Add)
            next = current.isNumber() && operand.isNumber() ? jsNumber(current.asNumber() + operand.asNumber()) : jsAddSlowCase(globalObject, current, operand);
        else if (operation == PropertyAtomic::Sub)
            next = jsSub(globalObject, current, operand);
        else if (operation == PropertyAtomic::And)
            next = jsBitwiseAnd(globalObject, current, operand);
        else if (operation == PropertyAtomic::Or)
            next = jsBitwiseOr(globalObject, current, operand);
        else
            next = jsBitwiseXor(globalObject, current, operand);
        RETURN_IF_EXCEPTION(scope, { });
        if (!next)
            return current;

        // A plain store makes no use of what was read.
        if (operation != PropertyAtomic::Store && property.isOfAnotherObject()) [[unlikely]] {
            throwTypeError(globalObject, scope, "Atomics cannot exchange a property that belongs to another object"_s);
            return { };
        }
        if (operation != PropertyAtomic::Store && (next.isObject() || current.isString()) && property.convertsObjects(current)) [[unlikely]] {
            if (next.isObject()) {
                throwTypeError(globalObject, scope, "Atomics cannot exchange this property for an object"_s);
                return { };
            }
            // process.env would convert it too, after a warning that runs JavaScript.
            next = next.toString(globalObject);
            RETURN_IF_EXCEPTION(scope, { });
        }
        if (!stopOtherThreads && property.storeStopsOtherThreads(current, next)) [[unlikely]] {
            stopOtherThreads.emplace(vm);
            deferGC.emplace(vm);
            continue;
        }
        bool isDone = property.tryReplace(current, next);
        RETURN_IF_EXCEPTION(scope, { });
        if (isDone)
            return current;
    }
}

// Empty if it takes a conversion, an allocation or a look into a cell.
static ALWAYS_INLINE JSValue valueAfterSimpleAtomic(PropertyAtomic operation, JSValue current, JSValue operand, JSValue replacement)
{
    bool areInt32s = current.isInt32() && operand.isInt32();
    bool areNumbers = current.isNumber() && operand.isNumber();
    switch (operation) {
    case PropertyAtomic::Add:
        if (areInt32s)
            return jsNumber(static_cast<int64_t>(current.asInt32()) + operand.asInt32());
        return areNumbers ? jsNumber(purifyNaN(current.asNumber() + operand.asNumber())) : JSValue();
    case PropertyAtomic::Sub:
        return areNumbers ? jsNumber(purifyNaN(current.asNumber() - operand.asNumber())) : JSValue();
    case PropertyAtomic::And:
        return areInt32s ? jsNumber(current.asInt32() & operand.asInt32()) : JSValue();
    case PropertyAtomic::Or:
        return areInt32s ? jsNumber(current.asInt32() | operand.asInt32()) : JSValue();
    case PropertyAtomic::Xor:
        return areInt32s ? jsNumber(current.asInt32() ^ operand.asInt32()) : JSValue();
    case PropertyAtomic::Store:
    case PropertyAtomic::Exchange:
        return operand;
    case PropertyAtomic::CompareExchange:
        if (current == operand)
            return replacement;
        if (areNumbers)
            return current.asNumber() == operand.asNumber() || (std::isnan(current.asNumber()) && std::isnan(operand.asNumber())) ? replacement : current;
        return current.isString() || current.isBigInt() ? JSValue() : current;
    case PropertyAtomic::Load:
    case PropertyAtomic::Notify:
    case PropertyAtomic::Wait:
    case PropertyAtomic::WaitAsync:
        break;
    }
    return { };
}

static NEVER_INLINE AtomicSlots::Entry* rememberAtomicSlot(VM& vm, Structure* structure, UniquedStringImpl* name, bool stores)
{
    if (structure->isDictionary() || structure->classInfoForCells() != JSFinalObject::info() || structure->mayBePrototype() || structure->mayHaveImmutableProperties())
        return nullptr;
    unsigned attributes = 0;
    const PropertyOffset offset = structure->get(vm, name, attributes);
    if (!std::in_range<uint16_t>(offset) || attributes & (PropertyAttribute::ReadOnly | PropertyAttribute::AccessorOrCustomAccessorOrValue))
        return nullptr;
    if (stores)
        structure->didCachePropertyReplacement(vm, offset);

    auto& slots = vm.groupMember()->atomicSlots;
    if (!slots || ++slots->count > AtomicSlots::size * 3 / 4)
        slots = makeUnique<AtomicSlots>();
    return &(slots->find(structure->id(), name) = { name, structure->id(), static_cast<uint16_t>(offset), stores });
}

// Longer than ThreadSynchronizationState::backOff(): the header is in the same cache line, so a lost race here moves that several times.
static NEVER_INLINE void leaveCounterToWinner()
{
    static constinit thread_local MonotonicTime end;
    static constinit thread_local Seconds length;
    constexpr Seconds usefulRun = 8_us;
    const MonotonicTime start = MonotonicTime::now();
    length = std::clamp(start - end < usefulRun ? length * 2 : length * (usefulRun / (start - end)), 250_ns, 32_us);
    while ((end = MonotonicTime::now()) < start + length)
        spinLoopPause(4);
}

// It does nothing if it returns the empty value. Optimized code has the same for a slot in the cell.
static JSValue tryAtomicOnKnownSlot(VM& vm, const ArgList& arguments, PropertyAtomic operation)
{
    JSObject* object = asObject(arguments.at(0));
    JSValue key = arguments.at(1);
    const StringImpl* name = key.isString() ? asString(key)->tryGetValueImpl() : key.isSymbol() ? &asSymbol(key)->uid() : nullptr;
    if (object->type() != FinalObjectType || !name || (key.isString() && !name->isAtom()) || operation == PropertyAtomic::Notify || operation == PropertyAtomic::WaitAsync)
        return { };

    const bool stores = operation != PropertyAtomic::Load;
    // Looking the name up can collect, and the ID of a dead structure is given to another.
    Structure* structure = WTF::opaque(object->structure());
    EnsureStillAliveScope keepStructure(structure);
    const StructureID structureID = structure->id();
    AtomicSlots* slots = vm.groupMember()->atomicSlots.get();
    if (slots && std::exchange(slots->hasLostRace, false) && isArithmetic(operation))
        leaveCounterToWinner();
    AtomicSlots::Entry* entry = slots ? &slots->find(structureID, name) : nullptr;
    if (!entry || !entry->name || (stores && !entry->hasAskedToStore)) [[unlikely]] {
        entry = rememberAtomicSlot(vm, structure, static_cast<UniquedStringImpl*>(const_cast<StringImpl*>(name)), stores);
        if (!entry)
            return { };
    }

    const PropertyOffset offset = entry->offset;
    if (!stores)
        return tryLoadKnownSlot(object, structureID, offset);
    // One that fails is a load. Threads that retry it would keep the lock from the one that can succeed.
    if (operation == PropertyAtomic::CompareExchange) {
        for (unsigned attemptsLeft = 64;; --attemptsLeft) {
            const JSValue current = tryLoadKnownSlot(object, structureID, offset);
            const JSValue next = current ? valueAfterSimpleAtomic(operation, current, arguments.at(2), arguments.at(3)) : current;
            if (!next)
                return next;
            if (next != current)
                break;
            if (!isInlineOffset(offset))
                return next;
            // This can be the last value of a property that becomes read-only. The structure comes last: a change that is over has left its own.
            WTF::loadLoadFence();
            const bool mayBecomeReadOnly = isLockedForAtomics(object) && vm.group()->numberOfPropertiesBecomingReadOnly.load(std::memory_order_acquire);
            if (object->structureID() != structureID)
                return { };
            if (!mayBecomeReadOnly)
                return next;
            if (!attemptsLeft)
                return { };
            spinLoopPause(1);
        }
    }

    // Nothing if another thread has changed the slot meanwhile.
    JSValue next;
    auto tryChange = [&] -> std::optional<JSValue> {
        if (object->structureID() != structureID)
            return JSValue();
        auto& slot = *std::bit_cast<std::atomic<EncodedJSValue>*>(isInlineOffset(offset) ? std::next(object->inlineStorageUnsafe(), offset) : object->locationForOffset(offset));
        EncodedJSValue word = slot.load();
        const JSValue current = JSValue::decode(word);
        next = current ? valueAfterSimpleAtomic(operation, current, arguments.at(2), arguments.at(3)) : current;
        if (!next || (operation == PropertyAtomic::CompareExchange && next == current))
            return next;
        if (!slot.compare_exchange_strong(word, JSValue::encode(next)))
            return std::nullopt;
        return operation == PropertyAtomic::Store ? next : current;
    };

    std::optional<JSValue> result;
#if ENABLE(AOT)
    for (unsigned waits = 0; isInlineOffset(offset) && !result;) {
        if (AOT::Ownership::tryBeginSectionOfAtomics(vm.ownership(), object)) {
            result = tryChange();
            AOT::Ownership::endSection(vm.ownership());
            if (!result && isArithmetic(operation))
                leaveCounterToWinner();
        } else if (!isArithmetic(operation) || !isLockedForAtomics(object) || ++waits > 16)
            break;
        else if (!AOT::Ownership::tryOpenForAtomics(vm, object))
            leaveCounterToWinner();
    }
#endif
    if (!result) {
        CellLocker locker { object };
        result = tryChange();
    }
    vm.writeBarrier(object, next);
    return result.value_or(JSValue());
}

#if ENABLE(AOT)
// For generateTryAtomicOnField().
static ALWAYS_INLINE void rememberAtomicField(AOT::State& state, const AOT::Object& object, JSCell* key, const AOT::FieldData& field)
{
    std::span table = unsafeMakeSpan(state.instance.ownership.atomicFields, AOT::AtomicField::numberInTable);
    const bool isNarrow = field.slot.representation() == AOT::SlotRepresentation::OptionalInt32;
    uint32_t structureID = object.structureID().decontaminate().bits();
    const size_t first = (structureID ^ std::bit_cast<uintptr_t>(key)) / sizeof(table[0]) % table.size();
    size_t index = first;
    for (; table[index].key; index = (index + 1) % table.size()) {
        if (table[index].key == key && table[index].structureID == structureID)
            return;
    }
    auto accepts = [&](int32_t bound) { return !!state.objects->layouts.accept(field, jsNumber(bound)); };
    if (!object.layout().hasSharedStoresInCode || field.attributes() & PropertyAttribute::ReadOnly || !accepts(isNarrow ? AOT::minInlineInt32 : INT32_MIN) || !accepts(INT32_MAX))
        return;
    // A search ends at an empty entry.
    if (static_cast<size_t>(std::ranges::count(table, nullptr, &AOT::AtomicField::key)) <= table.size() / 4) {
        zeroSpan(table);
        index = first;
    }
    table[index] = { key, structureID, field.slot.offset | (isNarrow ? AOT::AtomicField::isNarrow : 0) };
}

// Like a store by compiled code, this counts on a filled slot being moved or frozen only while this thread is stopped.
// It does nothing if it returns the empty value.
static ALWAYS_INLINE JSValue tryAtomicOnSlotWithoutLock(CallFrame* callFrame, PropertyAtomic operation)
{
    AOT::Object* object = AOT::compiledObjectOrNull(callFrame->uncheckedArgument(0));
    JSValue key = callFrame->argument(1);
    const StringImpl* name = key.isString() ? asString(key)->tryGetValueImpl() : key.isSymbol() ? &asSymbol(key)->uid() : nullptr;
    if (!object || !name || (key.isString() && !name->isAtom()))
        return { };
    AOT::State& state = object->state();
    const AOT::FieldData* field = object->fieldNamed(state, static_cast<UniquedStringImpl*>(const_cast<StringImpl*>(name)));
    if (!field || field->isAccessor() || field->isOutOfLine() || field->holdsRawValueFromBirth || !object->mayBeShared() || object->movesUnderLock(*field))
        return { };
    if (operation != PropertyAtomic::Load && (!object->layout().hasSharedStoresInCode || object->attributesOf(*field) & PropertyAttribute::ReadOnly))
        return { };

    VM& vm = *state.instance.vm;
    JSValue operand = callFrame->argument(2);
    JSValue replacement = callFrame->argument(3);
    // An operation that only loads must not pass this thread's earlier stores.
    bool hasFenced = operation == PropertyAtomic::Load;
    if (hasFenced)
        WTF::storeLoadFence();
    auto perform = [&]<typename Word>(Word, AOT::SlotRepresentation representation) ALWAYS_INLINE_LAMBDA -> JSValue {
        auto& slot = *std::bit_cast<std::atomic<Word>*>(std::bit_cast<uintptr_t>(object) + field->slot.offset);
        for (Word word = slot.load();;) {
            uint64_t bits = word;
            if (AOT::slotHoldsAbsent(representation, &bits) || (AOT::isListedOnlyByKeyOrder(representation) && bits == AOT::bitsBeforeCreation(representation)))
                return { };
            JSValue current = AOT::readSlot(representation, &bits, state.instance);
            if (operation == PropertyAtomic::Load || !current)
                return current;
            JSValue next = valueAfterSimpleAtomic(operation, current, operand, replacement);
            if (!next)
                return next;
            if (operation == PropertyAtomic::CompareExchange && next == current) {
                if (std::exchange(hasFenced, true))
                    return next;
                WTF::storeLoadFence();
                word = slot.load();
                continue;
            }
            if (!state.objects->layouts.accept(*field, next) || !AOT::tryWriteSlot(state.instance, representation, &bits, next))
                return { };
            if (slot.compare_exchange_strong(word, static_cast<Word>(bits))) {
                vm.writeBarrier(object, next);
                return operation == PropertyAtomic::Store ? operand : current;
            }
        }
    };
    const AOT::SlotRepresentation representation = field->slot.representation();
    JSValue result;
    if (representation == AOT::SlotRepresentation::JSValue)
        result = perform(uint64_t(), AOT::SlotRepresentation::JSValue);
    else if (unsigned width = AOT::widthOf(representation); width != sizeof(uint16_t))
        result = width == sizeof(uint64_t) ? perform(uint64_t(), representation) : width == sizeof(uint32_t) ? perform(uint32_t(), representation) : perform(uint8_t(), representation);
    if (representation == AOT::SlotRepresentation::JSValue || representation == AOT::SlotRepresentation::OptionalInt32)
        rememberAtomicField(state, *object, key.asCell(), *field);
    vm.didSynchronizeWithOtherThreads();
    vm.didReachSynchronizationPoint();
    return result;
}
#endif

static NEVER_INLINE EncodedJSValue performPropertyAtomicUnderLock(JSGlobalObject* globalObject, ArgList arguments, PropertyAtomic operation, ThreadWait* wait = nullptr)
{
    auto didSynchronize = makeScopeExit([&] {
        globalObject->vm().didSynchronizeWithOtherThreads();
        globalObject->vm().didReachSynchronizationPoint();
    });
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    AtomicProperty property(globalObject, vm, asObject(arguments.at(0)));
    JSObject* object = property.object();
    if (object->type() == ProxyObjectType)
        return throwVMTypeError(globalObject, scope, "Atomics operations cannot be performed on a Proxy"_s);
    property.setKey(arguments.at(1));
    RETURN_IF_EXCEPTION(scope, { });
    JSValue operand = arguments.at(2);

    auto loadUnderSharedLock = [&](AtomicProperty::Intent intent) {
        auto contextLockers = property.lockContexts<SharedCellLocker>();
        ThreadLocks::setSpinsLong(true);
        SharedCellLocker locker { object };
        ThreadLocks::setSpinsLong(false);
        return property.load(intent);
    };
    switch (operation) {
    case PropertyAtomic::Load: {
        if (JSValue current = property.tryLoadWithoutLock())
            return JSValue::encode(current);
        RELEASE_AND_RETURN(scope, JSValue::encode(loadUnderSharedLock(AtomicProperty::Intent::Read)));
    }
    case PropertyAtomic::Wait:
    case PropertyAtomic::WaitAsync:
        RELEASE_AND_RETURN(scope, JSValue::encode(waitOnProperty(globalObject, property, operand, arguments.at(3), wait)));
    case PropertyAtomic::Notify: {
        double count = operand.isUndefined() ? UINT_MAX : operand.toIntegerOrInfinity(globalObject);
        RETURN_IF_EXCEPTION(scope, { });
        {
            auto contextLockers = property.lockContexts<SharedCellLocker>();
            // A waiter is in the queue before it lets go of this lock.
            SharedCellLocker locker { object };
            property.load(AtomicProperty::Intent::Read);
            RETURN_IF_EXCEPTION(scope, { });
        }
        return JSValue::encode(jsNumber(vm.group()->scheduler().wakePropertyWaiters(property.keyForWaiters(), clampTo<unsigned>(count))));
    }
    case PropertyAtomic::Add:
    case PropertyAtomic::Sub:
    case PropertyAtomic::And:
    case PropertyAtomic::Or:
    case PropertyAtomic::Xor:
        operand = operand.toNumeric(globalObject);
        RETURN_IF_EXCEPTION(scope, { });
        break;
    case PropertyAtomic::CompareExchange:
        // One that fails only loads. The second look of one that succeeds cannot be observed.
        if (property.isOfPlainObjectOrArray()) {
            JSValue current = property.tryLoadWithoutLock();
            if (!current)
                current = loadUnderSharedLock(AtomicProperty::Intent::Write);
            RETURN_IF_EXCEPTION(scope, { });
            bool matches = isSameValueZeroForAtomics(globalObject, current, operand);
            RETURN_IF_EXCEPTION(scope, { });
            if (!matches)
                return JSValue::encode(current);
        }
        break;
    case PropertyAtomic::Exchange:
    case PropertyAtomic::Store:
        break;
    }

    JSValue previous;
    auto modify = [&] {
        previous = modifyPropertyAtomically(globalObject, vm, property, operation, operand, arguments.at(3));
    };
    if (property.needsOtherThreadsStopped()) [[unlikely]]
        vm.group()->runWithOtherThreadsStopped(vm, modify);
    else
        modify();
    RETURN_IF_EXCEPTION(scope, { });
    return JSValue::encode(operation == PropertyAtomic::Store ? operand : previous);
}

static EncodedJSValue SYSV_ABI beginWaitOnProperty(JSGlobalObject* globalObject, CallFrame* callFrame, void*, ThreadWait& wait)
{
    return performPropertyAtomicUnderLock(globalObject, ArgList(callFrame), PropertyAtomic::Wait, &wait);
}

JSC_WAITING_FUNCTION EncodedJSValue JSC_HOST_CALL_ATTRIBUTES atomicsWaitOnProperty(JSGlobalObject* globalObject, CallFrame* callFrame)
{
    JSC_WAIT(beginWaitOnProperty, globalObject, callFrame, nullptr);
}

EncodedJSValue performPropertyAtomic(JSGlobalObject* globalObject, const ArgList& arguments, PropertyAtomic operation)
{
    if (!threadsUseJIT())
        return performPropertyAtomicUnderLock(globalObject, arguments, operation);
    VM& vm = globalObject->vm();
    if (JSValue result = tryAtomicOnKnownSlot(vm, arguments, operation)) {
        vm.didReachSynchronizationPoint();
        return JSValue::encode(result);
    }
    EncodedJSValue result = performPropertyAtomicUnderLock(globalObject, arguments, operation);
    // The next load may take no lock.
    if (operation != PropertyAtomic::Load)
        WTF::storeLoadFence();
    return result;
}

EncodedJSValue performPropertyAtomic(JSGlobalObject* globalObject, CallFrame* callFrame, PropertyAtomic operation)
{
#if ENABLE(AOT)
    if (JSValue result = tryAtomicOnSlotWithoutLock(callFrame, operation))
        return JSValue::encode(result);
#endif
    return performPropertyAtomic(globalObject, ArgList(callFrame), operation);
}

} // namespace JSC
