/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTStraightEmitter.h"

#if ENABLE(AOT)

#include "AOTCodeSites.h"
#include "AOTHintEmitter.h"
#include "AOTInstanceLayout.h"
#include "AllowMacroScratchRegisterUsage.h"
#include "LinkBuffer.h"

namespace JSC { namespace AOT { namespace Typed {

OpcodeSet StraightEmitter::opcodesOfHints()
{
    return { Opcode::LoopHint };
}

static void generateLoopHint(StraightEmitter& emitter, const BodyValue& value)
{
    CCallHelpers& jit = emitter.jit();
    AllowMacroScratchRegisterUsage allowScratch(jit);
    if (!targetHasFaultingLoopPolls()) {
        CCallHelpers::Jump goesOn = branchIfStopRequest(jit, StopRequest::IsAbsent);
        emitter.callOperation(value, RuntimeOperation::PollSlow, { });
        goesOn.link(&jit);
        return;
    }
    uint32_t site = emitter.addSite(value.origin(), { }, value.opcode());
    emitter.noteSiteMayThrow(site);
    CCallHelpers::Label label = jit.labelIgnoringWatchpoints();
    ptrdiff_t offset = instancePagesOfTarget().offsetOfLoopPollPage();
    if (isARM64())
        jit.arm64Assembler().ldr<64>(ARM64Registers::zr, instanceGPR, static_cast<unsigned>(offset));
    else
        jit.load32(CCallHelpers::Address(instanceGPR, offset), jit.scratchRegister());
    jit.addLinkTask([records = &emitter.records(), label, site](LinkBuffer& linkBuffer) {
        records->traps.pollSites.append(PollSite { linkBuffer.offsetOf(label), false, OptionalIndex { site } });
    });
}

void StraightEmitter::generateHint(const BodyValue& value)
{
    switch (value.opcode()) {
    case Opcode::LoopHint:
        generateLoopHint(*this, value);
        return;
    default:
        fail(value);
        return;
    }
}

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
