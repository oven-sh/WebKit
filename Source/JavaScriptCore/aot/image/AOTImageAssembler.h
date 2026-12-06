/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <wtf/Platform.h>

#if ENABLE(AOT)

#include "AOTTargetAssembler.h"
#include <wtf/ForbidHeapAllocation.h>

namespace JSC { namespace AOT {

class ImageAssembler : public TargetAssembler {
    WTF_FORBID_HEAP_ALLOCATION;
public:
    ImageAssembler()
    {
#if ENABLE(RETURN_ADDRESS_SIGNING)
        arm64Assembler().signLinkRegisterFromHereOn();
#endif
    }
};

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
