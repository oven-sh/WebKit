/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "ThreadAPI.h"

#include "ErrorInstanceInlines.h"
#include "ErrorPrototype.h"
#include "GetterSetter.h"
#include "InternalFieldTuple.h"
#include "JSCInlines.h"
#include "JSPromise.h"
#include "JSThread.h"
#include "JSWeakMapInlines.h"
#include "ObjectConstructor.h"
#include "RegExpGlobalDataInlines.h"
#include "ThreadSynchronization.h"
#include "WeakMapImplInlines.h"
#include <wtf/RunLoop.h>
#include <wtf/TZoneMallocInlines.h>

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
    return throwException(globalObject, scope, ErrorInstance::create(globalObject->vm(), globalObject->threadClassStructure(ThreadClass::ConcurrentAccessError), message, JSValue()));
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
    return throwVMTypeError(globalObject, scope, makeString("Cannot call "_s, uncheckedDowncast<JSFunction>(callFrame->jsCallee())->name(vm), " without new"_s));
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
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    if (!callFrame->argument(0).isCallable())
        return throwVMTypeError(globalObject, scope, "Thread constructor requires a function"_s);
    Structure* structure = structureForNewTarget(globalObject, callFrame, ThreadClass::Thread);
    RETURN_IF_EXCEPTION(scope, { });
    JSThread* thread = JSThread::create(vm, structure, ArgList(callFrame));
    bool didStart = vm.group()->scheduler().tryStart(vm, thread);
    RETURN_IF_EXCEPTION(scope, { });
    if (!didStart)
        return throwVMRangeError(globalObject, scope, "Cannot start another thread"_s);
    return JSValue::encode(thread);
}

DEFINE_THREAD_FUNCTION(threadConstructorGetterCurrent)
{
    return JSValue::encode(JSThread::current(globalObject));
}

DEFINE_THREAD_FUNCTION(threadConstructorFuncRestrict)
{
    auto scope = DECLARE_THROW_SCOPE(globalObject->vm());
    JSObject* object = callFrame->argument(0).getObject();
    if (!object)
        return throwVMTypeError(globalObject, scope, "Thread.restrict requires an object"_s);
    scope.release();
    object->restrictToCurrentThread(globalObject);
    return JSValue::encode(object);
}

DEFINE_THREAD_FUNCTION(threadProtoFuncJoin)
{
    BEGIN_THREAD_METHOD(JSThread, thread, "Thread.prototype.join");
    RELEASE_AND_RETURN(scope, JSValue::encode(thread->join(globalObject)));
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

DEFINE_THREAD_FUNCTION(threadConditionProtoFuncWait)
{
    BEGIN_THREAD_METHOD(JSThreadCondition, condition, "Condition.prototype.wait");
    auto* lock = dynamicDowncast<JSThreadLock>(callFrame->argument(0));
    if (!lock)
        return throwVMTypeError(globalObject, scope, "Condition.prototype.wait requires a Lock"_s);
    scope.release();
    condition->wait(globalObject, lock);
    return encodedJSUndefined();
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
    return JSValue::encode(jsNumber(condition->notify(1)));
}

DEFINE_THREAD_FUNCTION(threadConditionProtoFuncNotifyAll)
{
    BEGIN_THREAD_METHOD(JSThreadCondition, condition, "Condition.prototype.notifyAll");
    return JSValue::encode(jsNumber(condition->notify(UINT_MAX)));
}

DEFINE_THREAD_FUNCTION(constructThreadLocal)
{
    return constructWithoutArguments<JSThreadLocal, ThreadClass::ThreadLocal>(globalObject, callFrame);
}

DEFINE_THREAD_FUNCTION(threadLocalProtoGetterValue)
{
    BEGIN_THREAD_METHOD(JSThreadLocal, local, "ThreadLocal.prototype.value");
    return JSValue::encode(JSThread::current(globalObject)->locals(globalObject)->get(local));
}

DEFINE_THREAD_FUNCTION(threadLocalProtoSetterValue)
{
    BEGIN_THREAD_METHOD(JSThreadLocal, local, "ThreadLocal.prototype.value");
    JSThread::current(globalObject)->locals(globalObject)->set(vm, local, callFrame->argument(0));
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

void installThreadAPI(VM& vm, JSGlobalObject* globalObject)
{
    constexpr unsigned dontEnum = static_cast<unsigned>(PropertyAttribute::DontEnum);
    JSObject* prototype;
    JSFunction* constructor;

    auto install = [&](ThreadClass which, Structure* structure, ASCIILiteral name, unsigned length, NativeFunction call, NativeFunction construct) {
        globalObject->m_threadClassStructures[static_cast<unsigned>(which)].set(vm, globalObject, structure);
        constructor = JSFunction::create(vm, globalObject, length, name, call, ImplementationVisibility::Public, NoIntrinsic, construct);
        constructor->putDirect(vm, vm.propertyNames->prototype, prototype, dontEnum | PropertyAttribute::DontDelete | PropertyAttribute::ReadOnly);
        prototype->putDirect(vm, vm.propertyNames->constructor, constructor, dontEnum);
        globalObject->putDirect(vm, Identifier::fromString(vm, name), constructor, dontEnum);
    };
    auto beginClass = [&](ThreadClass which, const ClassInfo* info, unsigned length, NativeFunction construct) {
        prototype = constructEmptyObject(globalObject);
        prototype->putDirect(vm, vm.propertyNames->toStringTagSymbol, jsNontrivialString(vm, info->className), dontEnum | PropertyAttribute::ReadOnly);
        install(which, Structure::create(vm, globalObject, prototype, TypeInfo(ObjectType, JSNonFinalObject::StructureFlags), info), info->className, length, callThreadClassWithoutNew, construct);
    };
    auto method = [&](JSObject* holder, ASCIILiteral name, unsigned length, NativeFunction function) {
        holder->putDirectNativeFunction(vm, globalObject, Identifier::fromString(vm, name), length, function, ImplementationVisibility::Public, NoIntrinsic, dontEnum);
    };
    auto accessor = [&](JSObject* holder, ASCIILiteral name, NativeFunction getter, NativeFunction setter) {
        JSObject* getterFunction = JSFunction::create(vm, globalObject, 0, makeString("get "_s, name), getter, ImplementationVisibility::Public);
        JSObject* setterFunction = setter ? JSFunction::create(vm, globalObject, 1, makeString("set "_s, name), setter, ImplementationVisibility::Public) : nullptr;
        holder->putDirectNonIndexAccessor(vm, Identifier::fromString(vm, name), GetterSetter::create(vm, globalObject, getterFunction, setterFunction), dontEnum | PropertyAttribute::Accessor);
    };

    beginClass(ThreadClass::Thread, JSThread::info(), 1, constructThread);
    accessor(constructor, "current"_s, threadConstructorGetterCurrent, nullptr);
    method(constructor, "restrict"_s, 1, threadConstructorFuncRestrict);
    method(prototype, "join"_s, 0, threadProtoFuncJoin);
    method(prototype, "asyncJoin"_s, 0, threadProtoFuncAsyncJoin);
    accessor(prototype, "id"_s, threadProtoGetterID, nullptr);

    beginClass(ThreadClass::Lock, JSThreadLock::info(), 0, constructThreadLock);
    method(prototype, "hold"_s, 1, threadLockProtoFuncHold);
    method(prototype, "asyncHold"_s, 0, threadLockProtoFuncAsyncHold);

    beginClass(ThreadClass::Condition, JSThreadCondition::info(), 0, constructThreadCondition);
    method(prototype, "wait"_s, 1, threadConditionProtoFuncWait);
    method(prototype, "asyncWait"_s, 1, threadConditionProtoFuncAsyncWait);
    method(prototype, "notify"_s, 0, threadConditionProtoFuncNotify);
    method(prototype, "notifyAll"_s, 0, threadConditionProtoFuncNotifyAll);

    beginClass(ThreadClass::ThreadLocal, JSThreadLocal::info(), 0, constructThreadLocal);
    accessor(prototype, "value"_s, threadLocalProtoGetterValue, threadLocalProtoSetterValue);

    prototype = constructEmptyObject(globalObject, globalObject->errorPrototype());
    prototype->putDirect(vm, vm.propertyNames->name, jsNontrivialString(vm, "ConcurrentAccessError"_s), dontEnum);
    prototype->putDirect(vm, vm.propertyNames->message, jsEmptyString(vm), dontEnum);
    install(ThreadClass::ConcurrentAccessError, ErrorInstance::createStructure(vm, globalObject, prototype), "ConcurrentAccessError"_s, 1, callConcurrentAccessError, constructConcurrentAccessError);
    constructor->setPrototypeDirect(vm, globalObject->m_errorStructure.constructor(globalObject));
}

namespace {

// Takes no reference to the name, whose count every thread that uses it would be writing to. The string or symbol has one.
class AtomicProperty {
public:
    AtomicProperty(JSGlobalObject* globalObject, JSObject* object)
        : m_globalObject(globalObject)
        , m_object(object)
    {
    }

    ~AtomicProperty()
    {
        ensureStillAliveHere(m_object);
        ensureStillAliveHere(m_key);
    }

    void setKey(JSValue key)
    {
        auto scope = DECLARE_THROW_SCOPE(m_globalObject->vm());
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
    Vector<JSCell*> cells() const { return { m_object, m_key ? m_key : m_object }; }
    ThreadScheduler::PropertyKey keyForWaiters() const { return { m_object, m_index ? 2 * static_cast<uint64_t>(*m_index) + 1 : std::bit_cast<uintptr_t>(m_name) }; }

    // The object is locked for these.
    enum class Intent : bool { Read, Write };
    JSValue load(Intent intent) const
    {
        auto scope = DECLARE_THROW_SCOPE(m_globalObject->vm());
        PropertySlot slot(m_object, PropertySlot::InternalMethodType::GetOwnProperty);
        bool exists = m_index ? m_object->methodTable()->getOwnPropertySlotByIndex(m_object, m_globalObject, *m_index, slot) : m_object->methodTable()->getOwnPropertySlot(m_object, m_globalObject, m_name, slot);
        RETURN_IF_EXCEPTION(scope, { });
        if (!exists || !slot.isValue()) {
            throwTypeError(m_globalObject, scope, "Atomics operations on an object require an own data property"_s);
            return { };
        }
        if (intent == Intent::Write && (slot.attributes() & PropertyAttribute::ReadOnly)) {
            throwTypeError(m_globalObject, scope, ReadonlyPropertyWriteError);
            return { };
        }
        RELEASE_AND_RETURN(scope, m_index ? slot.getValue(m_globalObject, *m_index) : slot.getValue(m_globalObject, m_name));
    }

    void store(JSValue value) const
    {
        constexpr bool shouldThrow = true;
        if (m_index) {
            m_object->methodTable()->putByIndex(m_object, m_globalObject, *m_index, value, shouldThrow);
            return;
        }
        PutPropertySlot slot(m_object, shouldThrow);
        m_object->methodTable()->put(m_object, m_globalObject, m_name, value, slot);
    }

private:
    JSGlobalObject* m_globalObject;
    JSObject* m_object;
    JSCell* m_key { nullptr };
    UniquedStringImpl* m_name { nullptr };
    std::optional<uint32_t> m_index;
};

} // anonymous namespace

static bool isSameValueZeroForAtomics(JSGlobalObject* globalObject, JSValue a, JSValue b)
{
    if (a.isNumber() && b.isNumber() && std::isnan(a.asNumber()) && std::isnan(b.asNumber()))
        return true;
    return JSValue::strictEqual(globalObject, a, b);
}

static JSValue waitOnProperty(JSGlobalObject* globalObject, const AtomicProperty& property, JSValue expected, JSValue timeoutValue, bool isAsync)
{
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
        result->putDirect(vm, vm.propertyNames->async, jsBoolean(value->isObject()));
        result->putDirect(vm, vm.propertyNames->value, value);
        return result;
    };

    ThreadScheduler& scheduler = vm.group()->scheduler();
    auto key = property.keyForWaiters();
    CellLocker locker { property.object() };
    JSValue current = property.load(AtomicProperty::Intent::Read);
    RETURN_IF_EXCEPTION(scope, { });
    bool isExpected = isSameValueZeroForAtomics(globalObject, current, expected);
    RETURN_IF_EXCEPTION(scope, { });
    if (!isExpected)
        return resultFor(vm.smallStrings.notEqualString());
    if (!timeout)
        return resultFor(vm.smallStrings.timedOutString());

    if (!isAsync) {
        Ref waiter = ThreadWaiter::createSync(vm);
        scheduler.addPropertyWaiter(key, waiter.copyRef());
        locker.unlockEarly();
        bool wasNotified = waiter->sleep(MonotonicTime::now() + timeout) == ThreadWaiter::Result::Woken || !scheduler.removePropertyWaiter(key, waiter);
        RETURN_IF_EXCEPTION(scope, { });
        return wasNotified ? vm.smallStrings.okString() : vm.smallStrings.timedOutString();
    }

    struct Timeout {
        RefPtr<RunLoop::DispatchTimer> timer;
        bool didFire { false };
    };
    auto state = Box<Timeout>::create();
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
    if (!timeout.isInfinity()) {
        state->timer = RunLoop::currentSingleton().scheduleTimer(timeout, [group = Ref { *vm.group() }, key, waiter, state] {
            // The run loop can outlive the VM, whose waiters are then gone.
            if (!group->scheduler().removePropertyWaiter(key, waiter))
                return;
            state->didFire = true;
            waiter->wake();
        });
    }
    scheduler.addPropertyWaiter(key, WTF::move(waiter));
    return resultFor(promise);
}

EncodedJSValue performPropertyAtomic(JSGlobalObject* globalObject, CallFrame* callFrame, PropertyAtomic operation)
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    JSObject* object = asObject(callFrame->uncheckedArgument(0));
    if (object->type() == ProxyObjectType)
        return throwVMTypeError(globalObject, scope, "Atomics operations cannot be performed on a Proxy"_s);
    if (auto* proxy = dynamicDowncast<JSGlobalProxy>(object))
        object = proxy->target();
    AtomicProperty property(globalObject, object);
    property.setKey(callFrame->argument(1));
    RETURN_IF_EXCEPTION(scope, { });
    JSValue operand = callFrame->argument(2);

    bool isArithmetic = false;
    switch (operation) {
    case PropertyAtomic::Load: {
        SharedCellLocker locker { object };
        RELEASE_AND_RETURN(scope, JSValue::encode(property.load(AtomicProperty::Intent::Read)));
    }
    case PropertyAtomic::Wait:
    case PropertyAtomic::WaitAsync:
        RELEASE_AND_RETURN(scope, JSValue::encode(waitOnProperty(globalObject, property, operand, callFrame->argument(3), operation == PropertyAtomic::WaitAsync)));
    case PropertyAtomic::Notify: {
        double count = operand.isUndefined() ? UINT_MAX : operand.toIntegerOrInfinity(globalObject);
        RETURN_IF_EXCEPTION(scope, { });
        {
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
        isArithmetic = true;
        operand = operand.toNumeric(globalObject);
        RETURN_IF_EXCEPTION(scope, { });
        break;
    case PropertyAtomic::CompareExchange:
    case PropertyAtomic::Exchange:
    case PropertyAtomic::Store:
        break;
    }

    CellLocker locker { object };
    JSValue current = property.load(AtomicProperty::Intent::Write);
    RETURN_IF_EXCEPTION(scope, { });
    if (isArithmetic && !current.isNumber() && !current.isBigInt())
        return throwVMTypeError(globalObject, scope, "Atomics arithmetic requires the property to be a number or a BigInt"_s);

    JSValue next = operand;
    if (operation == PropertyAtomic::Add)
        next = jsAdd(globalObject, current, operand);
    else if (operation == PropertyAtomic::Sub)
        next = jsSub(globalObject, current, operand);
    else if (operation == PropertyAtomic::And)
        next = jsBitwiseAnd(globalObject, current, operand);
    else if (operation == PropertyAtomic::Or)
        next = jsBitwiseOr(globalObject, current, operand);
    else if (operation == PropertyAtomic::Xor)
        next = jsBitwiseXor(globalObject, current, operand);
    else if (operation == PropertyAtomic::CompareExchange)
        next = isSameValueZeroForAtomics(globalObject, current, operand) ? callFrame->argument(3) : JSValue();
    RETURN_IF_EXCEPTION(scope, { });

    if (next) {
        property.store(next);
        RETURN_IF_EXCEPTION(scope, { });
    }
    return JSValue::encode(operation == PropertyAtomic::Store ? operand : current);
}

} // namespace JSC
