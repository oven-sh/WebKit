/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "OperationResult.h"

namespace JSC {

class JSCell;
class VM;

// A cell is local until it is stored where another thread can load it. See docs/Exposure.md.
namespace Exposure {

// Exposes all that the cell leads to, and is true if any object was local. It allocates no cell and does not poll.
bool publish(VM&, JSCell*);

// Baseline code sets this once the object of the instruction has been an exposed one.
uint8_t& profileOf(const void* instruction);

#define FOR_EACH_OPCODE_WITH_EXPOSURE(read, store) \
    read(OpGetById, m_base) \
    read(OpGetByIdDirect, m_base) \
    read(OpGetByVal, m_base) \
    read(OpGetFromScope, m_scope) \
    read(OpGetInternalField, m_base) \
    read(OpGetLength, m_base) \
    read(OpGetPrivateName, m_base) \
    read(OpInByVal, m_base) \
    read(OpIteratorNext, m_iterable) \
    store(OpEnumeratorPutByVal, m_base) \
    store(OpPutById, m_base) \
    store(OpPutByVal, m_base) \
    store(OpPutByValDirect, m_base) \
    store(OpPutInternalField, m_base) \
    store(OpPutPrivateName, m_base) \
    store(OpPutToArguments, m_arguments) \
    store(OpPutToScope, m_scope)

// For verifyExposure.
void didPublishLate(const JSCell* owner, void* caller);
void verifyFrom(VM&, JSCell* root);

} // namespace Exposure

JSC_DECLARE_NOEXCEPT_JIT_OPERATION(operationPublish, void, (JSCell*));
JSC_DECLARE_NOEXCEPT_JIT_OPERATION(operationVerifyLocal, void, (JSCell*));

} // namespace JSC
