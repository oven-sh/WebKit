/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTSchemaRuntimeOperations.h"

#if ENABLE(AOT)

#include "AOTInstance.h"
#include "AOTOperationArguments.h"
#include "AOTOperationScope.h"
#include "JSArrayBufferViewInlines.h"
#include "JSArrayIterator.h"
#include "JSCInlines.h"
#include "JSMapIterator.h"
#include "JSSetIterator.h"

namespace JSC { namespace AOT {

static UGPRPair doneAndValueOfStraightStep(bool hasValue, JSValue value)
{
    return makeUGPRPair(JSValue::encode(jsBoolean(!hasValue)), JSValue::encode(hasValue ? value : jsUndefined()));
}

JSC_DEFINE_JIT_OPERATION(operationAOTStraightStepArrayIterator, UGPRPair, (Instance* instance, JSCell* iterator))
{
    constexpr Entry entry = Entry::operationAOTStraightStepArrayIterator;
    AOT_OPERATION_BEGIN(instance, entry);
    JSValue value;
    bool hasValue = cellArgument<JSArrayIterator>(iterator, entry)->nextOfArrayLike(globalObject, value);
    OPERATION_RETURN(scope, doneAndValueOfStraightStep(hasValue, value));
}

JSC_DEFINE_JIT_OPERATION(operationAOTStraightStepMapIterator, UGPRPair, (Instance* instance, JSCell* iterator))
{
    constexpr Entry entry = Entry::operationAOTStraightStepMapIterator;
    AOT_OPERATION_BEGIN(instance, entry);
    JSValue value;
    bool hasValue = cellArgument<JSMapIterator>(iterator, entry)->next(globalObject, value);
    OPERATION_RETURN(scope, doneAndValueOfStraightStep(hasValue, value));
}

JSC_DEFINE_JIT_OPERATION(operationAOTStraightStepSetIterator, UGPRPair, (Instance* instance, JSCell* iterator))
{
    constexpr Entry entry = Entry::operationAOTStraightStepSetIterator;
    AOT_OPERATION_BEGIN(instance, entry);
    JSValue value;
    bool hasValue = cellArgument<JSSetIterator>(iterator, entry)->next(globalObject, value);
    OPERATION_RETURN(scope, doneAndValueOfStraightStep(hasValue, value));
}

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
