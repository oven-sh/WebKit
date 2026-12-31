/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTCodeGenerator.h"

#if ENABLE(AOT)

#include "AOTAccessEmitter.h"
#include "AOTAllocationEmitter.h"
#include "AOTArgumentsEmitter.h"
#include "AOTArrayIntrinsicEmitter.h"
#include "AOTBindingEmitter.h"
#include "AOTBuiltinCallEmitter.h"
#include "AOTBurstEmitter.h"
#include "AOTCallEmitter.h"
#include "AOTCastEmitter.h"
#include "AOTClassEmitter.h"
#include "AOTCollectionIntrinsicEmitter.h"
#include "AOTConstantEmitter.h"
#include "AOTControlEmitter.h"
#include "AOTElementAccessEmitter.h"
#include "AOTEngineIntrinsicEmitter.h"
#include "AOTEnvironmentEmitter.h"
#include "AOTEvalEmitter.h"
#include "AOTExceptionEmitter.h"
#include "AOTExpandedIterationEmitter.h"
#include "AOTForInEmitter.h"
#include "AOTGuardEmitter.h"
#include "AOTHintEmitter.h"
#include "AOTInlineBuiltinEmitter.h"
#include "AOTModuleEmitter.h"
#include "AOTObjectCreationEmitter.h"
#include "AOTOperatorEmitter.h"
#include "AOTOwnAccessEmitter.h"
#include "AOTPrivateAccessEmitter.h"
#include "AOTPromiseIntrinsicEmitter.h"
#include "AOTRepresentationEmitter.h"
#include "AOTResolvedCallEmitter.h"
#include "AOTRuntimeIntrinsicEmitter.h"
#include "AOTSavedFrameEmitter.h"
#include "AOTSharedElementEmitter.h"
#include "AOTSlotAccessEmitter.h"
#include "AOTStringBuilderEmitter.h"
#include "AOTStringBuilderPartEmitter.h"
#include "AOTStringEmitter.h"
#include <array>
#include <utility>

namespace JSC { namespace AOT { namespace Typed {

template<Opcode opcode>
void CodeGenerator::dispatchOperation(const ValueContext& value)
{
    switch (opcode) {
#include "AOTSchemaOperationDispatch.inc"
    }
}

const CodeGenerator::OperationDispatchers& CodeGenerator::operationDispatchers()
{
    static constexpr OperationDispatchers dispatchers = []<size_t... opcodes>(std::index_sequence<opcodes...>) {
        return OperationDispatchers {
            [](CodeGenerator& generator, const ValueContext& operation) {
                generator.dispatchOperation<static_cast<Opcode>(opcodes)>(operation);
            }...
        };
    }(std::make_index_sequence<numberOfEnumerators<Opcode>>());
    return dispatchers;
}

template<TerminatorKind kind>
void CodeGenerator::dispatchTerminator(const TerminatorContext& terminator)
{
    switch (kind) {
#include "AOTSchemaTerminatorDispatch.inc"
    }
}

const CodeGenerator::TerminatorDispatchers& CodeGenerator::terminatorDispatchers()
{
    static constexpr TerminatorDispatchers dispatchers = []<size_t... kinds>(std::index_sequence<kinds...>) {
        return TerminatorDispatchers {
            [](CodeGenerator& generator, const TerminatorContext& terminator) {
                generator.dispatchTerminator<static_cast<TerminatorKind>(kinds)>(terminator);
            }...
        };
    }(std::make_index_sequence<numberOfEnumerators<TerminatorKind>>());
    return dispatchers;
}

const CodeGenerator::OperationDispatchers& CodeGenerator::operationDispatchersWithThreads()
{
    static constexpr OperationDispatchers dispatchers = [] {
        OperationDispatchers result { };
        result.fill([](CodeGenerator& generator, const ValueContext& value) {
            unsigned first = generator.m_proc.numberOfOperations();
            if (value->hasSharedMark())
                generator.dispatchShared(value);
            else if (BurstEmitter::remembersResult(generator.code(), value.id()))
                BurstEmitter(generator).generateRemembered(value);
            else
                operationDispatchers()[static_cast<size_t>(value.opcode())](generator, value);
            SharedElementEmitter(generator).checkSlotIsLoadedOnce(value, first);
            SharedElementEmitter(generator).checkSlotStaysFilled(value);
            SharedElementEmitter(generator).checkHeaderIsNotTrustedAlone(value, first);
        });
        return result;
    }();
    return dispatchers;
}

const CodeGenerator::TerminatorDispatchers& CodeGenerator::terminatorDispatchersWithThreads()
{
    static constexpr TerminatorDispatchers dispatchers = [] {
        TerminatorDispatchers result { };
        result.fill([](CodeGenerator& generator, const TerminatorContext& terminator) {
            if (terminator->isShared())
                return generator.dispatchShared(terminator);
            terminatorDispatchers()[static_cast<size_t>(terminator.kind())](generator, terminator);
        });
        return result;
    }();
    return dispatchers;
}

void CodeGenerator::dispatchShared(const ValueContext& value)
{
    if (const Bursts::Part* part = BurstEmitter::partOf(code(), value.id()))
        return BurstEmitter(*this).generateAccess(value, *part);
    if (!SharedElementEmitter(*this).testInFrontOfSlotRead(value.id()))
        forgetLoadsAtSharedOperation();
    unsigned first = m_proc.numberOfOperations();
    if (SharedElementEmitter::opcodes.contains(value.opcode()))
        SharedElementEmitter(*this).generate(value);
    else
        operationDispatchers()[static_cast<size_t>(value.opcode())](*this, value);
    SharedElementEmitter(*this).checkLoads(value, first);
}

void CodeGenerator::dispatchShared(const TerminatorContext& terminator)
{
    forgetLoadsAtSharedOperation();
    unsigned first = m_proc.numberOfOperations();
    terminatorDispatchers()[static_cast<size_t>(terminator.kind())](*this, terminator);
    SharedElementEmitter(*this).checkLoads(terminator, first);
}

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
