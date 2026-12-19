/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTOperationEmitter.h"
#include <span>

namespace JSC { namespace AOT { namespace Typed {

enum class OwnerBarrier : bool { Omitted, Emitted };

class BarrierEmitter final : public OperationEmitter {
public:
    explicit BarrierEmitter(CodeGenerator& generator) : OperationEmitter(generator) { }

    void barrierAfterStore(const ValueContext& store, CellPointer owner, const Type& storedType);
    void elementBarrierAfterStore(const ValueContext& store, CellPointer array, std::span<const Boxed> stored);
    void barrier(const OperationContext&, CellPointer owner);
    OwnerBarrier barrierOfExtension(const ValueContext& store) const;
    void stopIfCellIsOldAndNotRemembered(const ValueContext& store, CellPointer owner);
    void markCard(uint32_t cardMention);
    Condition isBeyondBarrierThreshold(CellPointer);
    void fenceAfterInitialization();
    void fenceAfterInitialization(const OperationContext& allocation);
    void deferFenceToLastFirstStore();
    void fenceAfterFirstStores(ValueID allocation);
    void fenceAfterLateStores();
    void fenceBeforePublication(const ValueContext&);
    // Whether the operation can be how this thread first learns of an object that another has made.
    bool maySubscribe(const ValueContext&) const;
    void fenceAfterSubscription();
    // As Ordering::fenceLoads() and fenceStores(). On x86-64 they add no operation, so the back end has to keep the order for another reason.
    void fenceLoads();
    void fenceStores();
    // As Ordering::makeDependent(). The answer does not keep a cell alive.
    LValue dependentOn(LValue loaded, LValue pointer);
    // The load is made only where that is needed.
    CellPointer dependentOn(NOESCAPE const ScopedLambda<Word32()>& loadAgain, CellPointer);
    // Of four or eight bytes.
    void storeRelease(LValue, TypedPointer);
    bool someWayStopsInFrontOfLaterBarrier() const;

private:
    enum class BarrierDecision : uint8_t { Emit, OwnerIsInFrame, OwnerCannotBeMarked, LaterBarrierCovers, StoresNoCell };

    bool ordersAccesses() const;
    BarrierDecision decide(const ValueContext& store, bool mayStoreCell) const;
    bool shouldEmitBarrier(const ValueContext& store, bool mayStoreCell);
    ValueID ownerOperandOf(const Operation& store) const;
    bool ownerIsInFrame(const Operation& store) const;
    bool ownerIsYoung(const ValueContext& store) const;
    template<typename Functor> void forEachStoredOperand(const Operation& store, const Functor&) const;
    bool storesOnlyStringsOfVM(const Operation& store) const;
    void callBarrierStub(const OperationContext&, StubKey, std::initializer_list<LValue> operands, CallOptions = { });
};

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
