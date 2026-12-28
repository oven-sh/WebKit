/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "RepatchWithThreads.h"

#if ENABLE(JIT)

#include "CacheableIdentifierInlines.h"
#include "CodeBlock.h"
#include "CommonSlowPathsInlines.h"
#include "FrameTracers.h"
#include "JITOperations.h"
#include "JSCInlines.h"
#include "LLIntThreads.h"
#include "PropertyNameInlines.h"

IGNORE_WARNINGS_BEGIN("frame-address")

namespace JSC {

namespace {

// One miss of a cache.
class AccessWithThreads {
    WTF_FORBID_HEAP_ALLOCATION;
public:
    ALWAYS_INLINE AccessWithThreads(VM& vm, CallFrame* callFrame, PropertyInlineCache& cache)
        : m_vm(vm)
        , m_globalObject(cache.m_globalObject)
        , m_codeBlock(callFrame->codeBlock())
        , m_cache(cache)
    {
        callFrame->setCallSiteIndex(cache.callSiteIndex);
        cache.tookSlowPath = true;
    }

    JSValue get(JSValue base, JSValue receiver, PropertyName);
    JSValue getOwn(JSValue base, PropertyName);
    JSValue getByVal(JSValue base, JSValue receiver, JSValue key, ArrayProfile*);
    bool has(JSValue base, PropertyName);
    bool hasByVal(JSValue base, JSValue key, ArrayProfile*);
    bool hasPrivate(JSValue base, JSValue key);
    void put(JSValue base, PropertyName, JSValue);
    void putByVal(JSValue base, JSValue key, JSValue, ArrayProfile*);
    bool remove(JSValue base, PropertyName);
    bool removeByVal(JSValue base, JSValue key);
    void accessBrand(JSValue base, JSValue brand);
    bool instanceOf(JSValue, JSValue prototype);

private:
    using enum AccessType;

    bool is(auto... types) const { return ((m_cache.accessType == types) || ...); }
    bool isStrict() const { return !is(PutByIdSloppy, PutByIdDirectSloppy, PutByValSloppy, PutByValDirectSloppy, DeleteByIdSloppy, DeleteByValSloppy); }
    bool isDirectPut() const { return is(PutByIdDirectStrict, PutByIdDirectSloppy, PutByValDirectStrict, PutByValDirectSloppy); }
    LLInt::PropertyCacheOfThread& table() { return LLInt::PropertyCacheOfThread::of(m_vm); }

    JSObject* operandOfIn(JSValue);

    VM& m_vm;
    JSGlobalObject* m_globalObject;
    CodeBlock* m_codeBlock;
    PropertyInlineCache& m_cache;
};

JSValue AccessWithThreads::get(JSValue base, JSValue receiver, PropertyName name)
{
    if (!m_cache.throwsIfAbsent)
        return table().get(m_globalObject, base, receiver, name);

    auto scope = DECLARE_THROW_SCOPE(m_vm);
    PropertySlot slot(receiver, PropertySlot::InternalMethodType::Get);
    bool found = base.getPropertySlot(m_globalObject, name, slot);
    RETURN_IF_EXCEPTION(scope, { });
    if (!found)
        return throwException(m_globalObject, scope, createUndefinedVariableError(m_globalObject, Identifier::fromUid(m_vm, name.uid())));
    RELEASE_AND_RETURN(scope, slot.getValue(m_globalObject, name));
}

JSValue AccessWithThreads::getOwn(JSValue base, PropertyName name)
{
    auto scope = DECLARE_THROW_SCOPE(m_vm);
    SharedCellLocker locker { objectToLock(base) };
    PropertySlot slot(base, PropertySlot::InternalMethodType::GetOwnProperty);
    bool found;
    if (is(GetByIdDirect))
        found = base.getOwnPropertySlot(m_globalObject, name, slot);
    else {
        JSObject* object = base.toObject(m_globalObject);
        RETURN_IF_EXCEPTION(scope, { });
        found = object->getPrivateField(m_globalObject, name, slot);
    }
    RETURN_IF_EXCEPTION(scope, { });
    RELEASE_AND_RETURN(scope, found ? slot.getValue(m_globalObject, name) : jsUndefined());
}

JSValue AccessWithThreads::getByVal(JSValue base, JSValue receiver, JSValue key, ArrayProfile* profile)
{
    EnsureStillAliveScope ownerOfName(key);
    if (key.isSymbol() && base.isCell())
        return get(base, receiver, &asSymbol(key)->uid());
    return getByValWithThreads(m_globalObject, base, receiver, key, profile);
}

JSObject* AccessWithThreads::operandOfIn(JSValue base)
{
    auto scope = DECLARE_THROW_SCOPE(m_vm);
    if (base.isObject())
        return asObject(base);
    throwException(m_globalObject, scope, createInvalidInParameterError(m_globalObject, base));
    return nullptr;
}

bool AccessWithThreads::has(JSValue base, PropertyName name)
{
    auto scope = DECLARE_THROW_SCOPE(m_vm);
    JSObject* object = operandOfIn(base);
    RETURN_IF_EXCEPTION(scope, false);
    RELEASE_AND_RETURN(scope, table().has(m_globalObject, object, name));
}

bool AccessWithThreads::hasByVal(JSValue base, JSValue key, ArrayProfile* profile)
{
    return CommonSlowPaths::opInByVal(m_globalObject, base, key, profile);
}

bool AccessWithThreads::hasPrivate(JSValue base, JSValue key)
{
    auto scope = DECLARE_THROW_SCOPE(m_vm);
    JSObject* object = operandOfIn(base);
    RETURN_IF_EXCEPTION(scope, false);
    SharedCellLocker locker { object };
    return is(HasPrivateBrand) ? object->hasPrivateBrand(m_globalObject, key) : object->hasPrivateField(m_globalObject, &asSymbol(key)->uid());
}

void AccessWithThreads::put(JSValue base, PropertyName name, JSValue value)
{
    auto scope = DECLARE_THROW_SCOPE(m_vm);
    bool defines = is(DefinePrivateNameById, DefinePrivateNameByVal);
    bool isPrivate = defines || is(SetPrivateNameById, SetPrivateNameByVal);
    if (isPrivate) {
        base = base.toObject(m_globalObject);
        RETURN_IF_EXCEPTION(scope, void());
    }

    scope.release();
    CellLocker locker { objectToLock(base) };
    PutPropertySlot slot(base, isStrict(), m_codeBlock->putByIdContext());
    if (defines)
        asObject(base)->definePrivateField(m_globalObject, name, value, slot);
    else if (isPrivate)
        asObject(base)->setPrivateField(m_globalObject, name, value, slot);
    else if (isDirectPut())
        CommonSlowPaths::putDirectWithReify(m_vm, m_globalObject, asObject(base), name, value, slot);
    else
        base.putInline(m_globalObject, name, value, slot);
}

void AccessWithThreads::putByVal(JSValue base, JSValue key, JSValue value, ArrayProfile* profile)
{
    EnsureStillAliveScope ownerOfName(key);
    // The register of the profile is not set for these.
    if (is(DefinePrivateNameByVal, SetPrivateNameByVal))
        return put(base, &asSymbol(key)->uid(), value);
    putByValWithThreads(m_globalObject, base, key, value, profile, ECMAMode::fromBool(isStrict()), isDirectPut());
}

bool AccessWithThreads::remove(JSValue base, PropertyName name)
{
    auto scope = DECLARE_THROW_SCOPE(m_vm);
    JSObject* object = base.toObject(m_globalObject);
    RETURN_IF_EXCEPTION(scope, false);
    DeletePropertySlot slot;
    bool result = object->methodTable()->deleteProperty(object, m_globalObject, name, slot);
    RETURN_IF_EXCEPTION(scope, false);
    if (!result && isStrict())
        throwTypeError(m_globalObject, scope, UnableToDeletePropertyError);
    return result;
}

bool AccessWithThreads::removeByVal(JSValue base, JSValue key)
{
    return deleteByValWithThreads(m_globalObject, base, key, ECMAMode::fromBool(isStrict()));
}

void AccessWithThreads::accessBrand(JSValue base, JSValue brand)
{
    auto scope = DECLARE_THROW_SCOPE(m_vm);
    JSObject* object = base.toObject(m_globalObject);
    RETURN_IF_EXCEPTION(scope, void());
    scope.release();
    if (is(SetPrivateBrand))
        return object->setPrivateBrand(m_globalObject, brand);
    SharedCellLocker locker { object };
    object->checkPrivateBrand(m_globalObject, brand);
}

bool AccessWithThreads::instanceOf(JSValue value, JSValue prototype)
{
    return JSObject::defaultHasInstance(m_globalObject, value, prototype);
}

} // namespace

#define DEFINE_OPERATION_WITH_THREADS(name, Result, parameters, ...) \
    JSC_DECLARE_JIT_OPERATION(name, Result, parameters); \
    JSC_DEFINE_JIT_OPERATION(name, Result, parameters) \
    { \
        assumeThreadsEnabledIs<true>(); \
        VM& vm = cache->m_globalObject->vm(); \
        CallFrame* callFrame = DECLARE_CALL_FRAME(vm); \
        JITOperationPrologueCallFrameTracer tracer(vm, callFrame); \
        auto scope = DECLARE_THROW_SCOPE(vm); \
        AccessWithThreads access(vm, callFrame, *cache); \
        constexpr auto decode = JSValue::decode; \
        __VA_ARGS__; \
    }

DEFINE_OPERATION_WITH_THREADS(operationGetByIdWithThreads, EncodedJSValue, (EncodedJSValue base, PropertyInlineCache* cache),
    OPERATION_RETURN(scope, JSValue::encode(access.get(decode(base), decode(base), cache->identifier()))))

DEFINE_OPERATION_WITH_THREADS(operationGetByIdWithThisWithThreads, EncodedJSValue, (EncodedJSValue base, EncodedJSValue receiver, PropertyInlineCache* cache),
    OPERATION_RETURN(scope, JSValue::encode(access.get(decode(base), decode(receiver), cache->identifier()))))

DEFINE_OPERATION_WITH_THREADS(operationGetOwnByIdWithThreads, EncodedJSValue, (EncodedJSValue base, PropertyInlineCache* cache),
    OPERATION_RETURN(scope, JSValue::encode(access.getOwn(decode(base), cache->identifier()))))

DEFINE_OPERATION_WITH_THREADS(operationGetPrivateNameWithThreads, EncodedJSValue, (EncodedJSValue base, EncodedJSValue key, PropertyInlineCache* cache),
    EnsureStillAliveScope ownerOfName(decode(key));
    OPERATION_RETURN(scope, JSValue::encode(access.getOwn(decode(base), CacheableIdentifier::createFromCell(decode(key).asCell())))))

DEFINE_OPERATION_WITH_THREADS(operationGetByValWithThreads, EncodedJSValue, (EncodedJSValue base, EncodedJSValue key, PropertyInlineCache* cache, ArrayProfile* profile),
    OPERATION_RETURN(scope, JSValue::encode(access.getByVal(decode(base), decode(base), decode(key), profile))))

DEFINE_OPERATION_WITH_THREADS(operationGetByValWithThisWithThreads, EncodedJSValue, (EncodedJSValue base, EncodedJSValue key, EncodedJSValue receiver, PropertyInlineCache* cache, ArrayProfile* profile),
    OPERATION_RETURN(scope, JSValue::encode(access.getByVal(decode(base), decode(receiver), decode(key), profile))))

DEFINE_OPERATION_WITH_THREADS(operationInByIdWithThreads, EncodedJSValue, (EncodedJSValue base, PropertyInlineCache* cache),
    OPERATION_RETURN(scope, JSValue::encode(jsBoolean(access.has(decode(base), cache->identifier())))))

DEFINE_OPERATION_WITH_THREADS(operationInByValWithThreads, EncodedJSValue, (EncodedJSValue base, EncodedJSValue key, PropertyInlineCache* cache, ArrayProfile* profile),
    OPERATION_RETURN(scope, JSValue::encode(jsBoolean(access.hasByVal(decode(base), decode(key), profile)))))

DEFINE_OPERATION_WITH_THREADS(operationHasPrivateWithThreads, EncodedJSValue, (EncodedJSValue base, EncodedJSValue key, PropertyInlineCache* cache),
    OPERATION_RETURN(scope, JSValue::encode(jsBoolean(access.hasPrivate(decode(base), decode(key))))))

DEFINE_OPERATION_WITH_THREADS(operationPutByIdWithThreads, void, (EncodedJSValue value, EncodedJSValue base, PropertyInlineCache* cache),
    access.put(decode(base), cache->identifier(), decode(value));
    OPERATION_RETURN(scope))

DEFINE_OPERATION_WITH_THREADS(operationPutByValWithThreads, void, (EncodedJSValue base, EncodedJSValue key, EncodedJSValue value, PropertyInlineCache* cache, ArrayProfile* profile),
    access.putByVal(decode(base), decode(key), decode(value), profile);
    OPERATION_RETURN(scope))

DEFINE_OPERATION_WITH_THREADS(operationDeleteByIdWithThreads, size_t, (EncodedJSValue base, PropertyInlineCache* cache),
    OPERATION_RETURN(scope, access.remove(decode(base), cache->identifier())))

DEFINE_OPERATION_WITH_THREADS(operationDeleteByValWithThreads, size_t, (EncodedJSValue base, EncodedJSValue key, PropertyInlineCache* cache),
    OPERATION_RETURN(scope, access.removeByVal(decode(base), decode(key))))

DEFINE_OPERATION_WITH_THREADS(operationPrivateBrandWithThreads, void, (EncodedJSValue base, EncodedJSValue brand, PropertyInlineCache* cache),
    access.accessBrand(decode(base), decode(brand));
    OPERATION_RETURN(scope))

DEFINE_OPERATION_WITH_THREADS(operationInstanceOfWithThreads, EncodedJSValue, (EncodedJSValue value, EncodedJSValue prototype, PropertyInlineCache* cache),
    OPERATION_RETURN(scope, JSValue::encode(jsBoolean(access.instanceOf(decode(value), decode(prototype))))))

#undef DEFINE_OPERATION_WITH_THREADS

// The ordinary operation and the one for threads, which has the same signature.
static std::array<CodePtr<CFunctionPtrTag>, 2> slowOperationsOf(AccessType type)
{
    auto both = []<typename Operation>(Operation* ordinary, Operation* withThreads) {
        return std::array<CodePtr<CFunctionPtrTag>, 2> { ordinary, withThreads };
    };
    switch (type) {
    case AccessType::GetById:
        return both(operationGetByIdOptimize, operationGetByIdWithThreads);
    case AccessType::GetByIdWithThis:
        return both(operationGetByIdWithThisOptimize, operationGetByIdWithThisWithThreads);
    case AccessType::GetByIdDirect:
        return both(operationGetByIdDirectOptimize, operationGetOwnByIdWithThreads);
    case AccessType::GetPrivateNameById:
        return both(operationGetPrivateNameByIdOptimize, operationGetOwnByIdWithThreads);
    case AccessType::GetPrivateName:
        return both(operationGetPrivateNameOptimize, operationGetPrivateNameWithThreads);
    case AccessType::GetByVal:
        return both(operationGetByValOptimize, operationGetByValWithThreads);
    case AccessType::GetByValWithThis:
        return both(operationGetByValWithThisOptimize, operationGetByValWithThisWithThreads);
    case AccessType::InById:
        return both(operationInByIdOptimize, operationInByIdWithThreads);
    case AccessType::InByVal:
        return both(operationInByValOptimize, operationInByValWithThreads);
    case AccessType::HasPrivateName:
        return both(operationHasPrivateNameOptimize, operationHasPrivateWithThreads);
    case AccessType::HasPrivateBrand:
        return both(operationHasPrivateBrandOptimize, operationHasPrivateWithThreads);
    case AccessType::PutByIdStrict:
        return both(operationPutByIdStrictOptimize, operationPutByIdWithThreads);
    case AccessType::PutByIdSloppy:
        return both(operationPutByIdSloppyOptimize, operationPutByIdWithThreads);
    case AccessType::PutByIdDirectStrict:
        return both(operationPutByIdDirectStrictOptimize, operationPutByIdWithThreads);
    case AccessType::PutByIdDirectSloppy:
        return both(operationPutByIdDirectSloppyOptimize, operationPutByIdWithThreads);
    case AccessType::DefinePrivateNameById:
        return both(operationPutByIdDefinePrivateFieldStrictOptimize, operationPutByIdWithThreads);
    case AccessType::SetPrivateNameById:
        return both(operationPutByIdSetPrivateFieldStrictOptimize, operationPutByIdWithThreads);
    case AccessType::PutByValStrict:
        return both(operationPutByValStrictOptimize, operationPutByValWithThreads);
    case AccessType::PutByValSloppy:
        return both(operationPutByValSloppyOptimize, operationPutByValWithThreads);
    case AccessType::PutByValDirectStrict:
        return both(operationDirectPutByValStrictOptimize, operationPutByValWithThreads);
    case AccessType::PutByValDirectSloppy:
        return both(operationDirectPutByValSloppyOptimize, operationPutByValWithThreads);
    case AccessType::DefinePrivateNameByVal:
        return both(operationPutByValDefinePrivateFieldOptimize, operationPutByValWithThreads);
    case AccessType::SetPrivateNameByVal:
        return both(operationPutByValSetPrivateFieldOptimize, operationPutByValWithThreads);
    case AccessType::DeleteByIdStrict:
        return both(operationDeleteByIdStrictOptimize, operationDeleteByIdWithThreads);
    case AccessType::DeleteByIdSloppy:
        return both(operationDeleteByIdSloppyOptimize, operationDeleteByIdWithThreads);
    case AccessType::DeleteByValStrict:
        return both(operationDeleteByValStrictOptimize, operationDeleteByValWithThreads);
    case AccessType::DeleteByValSloppy:
        return both(operationDeleteByValSloppyOptimize, operationDeleteByValWithThreads);
    case AccessType::CheckPrivateBrand:
        return both(operationCheckPrivateBrandOptimize, operationPrivateBrandWithThreads);
    case AccessType::SetPrivateBrand:
        return both(operationSetPrivateBrandOptimize, operationPrivateBrandWithThreads);
    case AccessType::InstanceOf:
        return both(operationInstanceOfOptimize, operationInstanceOfWithThreads);
    }
    RELEASE_ASSERT_NOT_REACHED();
}

CodePtr<CFunctionPtrTag> slowOperationWithThreads(AccessType type)
{
    return slowOperationsOf(type)[1];
}

CodePtr<CFunctionPtrTag> replaceSlowOperationWithThreads(CodePtr<CFunctionPtrTag> function)
{
    for (unsigned type = 0; type < numberOfAccessTypes; ++type) {
        if (auto [ordinary, withThreads] = slowOperationsOf(static_cast<AccessType>(type)); function == ordinary)
            return withThreads;
    }
    return function;
}

} // namespace JSC

IGNORE_WARNINGS_END

#endif
