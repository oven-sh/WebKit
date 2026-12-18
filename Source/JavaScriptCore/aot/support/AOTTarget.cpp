/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTTarget.h"

#if ENABLE(AOT_CROSS_COMPILATION)

#include "AOTBuiltinTableEnums.h"
#include "ARM64Assembler.h"

namespace JSC {

namespace AOT {

constinit thread_local TargetOfThread t_targetOfThread { hostArchitecture(), thisRuntimeAsTarget };
#if ASSERT_ENABLED
constinit thread_local unsigned t_numberOfTargetScopes { 0 };
#endif

void TargetScope::enter(const TargetRuntime& target)
{
    t_targetOfThread = TargetOfThread { target.architecture, target };
}

} // namespace AOT

ASCIILiteral nameOfRegisterOfTarget(GPRReg reg)
{
    return AOT::t_targetOfThread.isARM64 ? GPRInfoARM64::debugName(reg) : GPRInfoX86_64::debugName(reg);
}

ASCIILiteral nameOfRegisterOfTarget(FPRReg reg)
{
    return AOT::t_targetOfThread.isARM64 ? FPRInfoARM64::debugName(reg) : FPRInfoX86_64::debugName(reg);
}

#if ASSERT_ENABLED
bool threadGeneratesCodeForDarwin()
{
    return AOT::targetRuntimeOrThisRuntime().platform == AOT::BuiltinPlatform::Darwin;
}
#endif

} // namespace JSC

#endif // ENABLE(AOT_CROSS_COMPILATION)
