/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTInstanceViews.h"

#if ENABLE(AOT)

#include "AOTVMState.h"
#include "JSCInlines.h"
#include "VMGroup.h"

namespace JSC {

AOT::Instance* JSGlobalObject::aotInstanceOfCurrentThreadSlow(AOT::Instance* instance)
{
    return instance;
}

} // namespace JSC

#endif // ENABLE(AOT)
