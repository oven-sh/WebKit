/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTStubHelpers.h"

#if ENABLE(AOT)

#include "AOTInstance.h"
#include "AOTStubRegisters.h"

namespace JSC { namespace AOT {

void allocateCell(StubAssembler& jit, GPRReg result, GPRReg allocator, GPRReg scratch, JumpList& slowPath)
{
    ASSERT(noOverlap(result, allocator, scratch));
    AssemblyHelpers::FreeListRefill refill = jit.emitAllocateFromFreeList(result, allocator, scratch, slowPath);
    Jump done = jit.jump();
    jit.emitFreeListRefill(refill, slowPath);
    done.link(&jit);
}

AssemblyHelpers::FreeListRefill allocateCellWithLateRefill(StubAssembler& jit, GPRReg result, GPRReg allocator, GPRReg scratch, JumpList& slowPath, std::optional<unsigned> cellSize)
{
    ASSERT(noOverlap(result, allocator, scratch));
    return jit.emitAllocateFromFreeList(result, allocator, scratch, slowPath, cellSize);
}

void emitLateRefill(StubAssembler& jit, const AssemblyHelpers::FreeListRefill& refill, JumpList& slowPath)
{
    jit.emitFreeListRefill(refill, slowPath);
}

void storeHeaderAndButterfly(StubAssembler& jit, GPRReg header, GPRReg butterfly, GPRReg array)
{
    jit.store64(header, Address(array));
    jit.store64(butterfly, Address(array, JSObject::butterflyOffset()));
}

// Any other stub may store what it has made where another thread finds it.
static bool onlyReturnsWhatItAllocates(StubFamily family)
{
    switch (family) {
    case StubFamily::ArrayLiteral:
    case StubFamily::ArrayLiteralOfNumbers:
    case StubFamily::ArrayLiteralToGrow:
    case StubFamily::ArrayLiteralWithDouble:
    case StubFamily::ArrayLiteralWithInt32:
    case StubFamily::ArrayLiteralWithRoom:
    case StubFamily::ArraySlice:
    case StubFamily::Concatenate:
    case StubFamily::ConcatenateWithConstants:
    case StubFamily::ConvertAndConcatenate:
    case StubFamily::CopyObjectAndDefineFrontEnd:
    case StubFamily::CopyObjectFrontEnd:
    case StubFamily::CreateArguments:
    case StubFamily::NewArrayFromBuffer:
    case StubFamily::NewArrayFrontEnd:
    case StubFamily::NewArrayOfList:
    case StubFamily::NewArrayWithLength:
    case StubFamily::NewArrayWithLengthAtSite:
    case StubFamily::NewClosure:
    case StubFamily::NewCopyOnWriteArray:
    case StubFamily::NewDictionary:
    case StubFamily::NewEmptyArray:
    case StubFamily::NewEmptyArrayAtSite:
    case StubFamily::NewEmptyArrayWithCapacity:
    case StubFamily::NewIterator:
    case StubFamily::NewMap:
    case StubFamily::NewSet:
    case StubFamily::NewSlimClosure:
    case StubFamily::NewTypedArray:
    case StubFamily::Substring:
        return true;
    default:
        return false;
    }
}

void fenceAfterAllocation(StubAssembler& jit)
{
    if (isX86_64())
        return;
    if (jit.options().usesThreads && !onlyReturnsWhatItAllocates(jit.key().family())) {
        jit.storeFence();
        return;
    }
    Jump isNotFenced = jit.branchTest8(CCallHelpers::Zero, Address(instanceGPR, AOT_INSTANCE_OFFSET(mutatorShouldBeFenced)));
    jit.storeFence();
    isNotFenced.link(&jit);
}

void fenceBeforeLeavingCompiledCode(StubAssembler& jit)
{
    if (!isX86_64() && jit.options().usesThreads)
        jit.storeFence();
}

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
