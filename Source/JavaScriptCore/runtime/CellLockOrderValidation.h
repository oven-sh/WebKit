/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

namespace JSC {

class JSCell;

// The part of validateCellLocks that checks lock rule 7 of docs/Threads.md. Unlike the rest it also runs with compiled code.
namespace CellLockValidation {

#if ASSERT_ENABLED
void willTakeOutermostLock();
void willLockInsideEngineLock(const JSCell*);
#endif

} } // namespace JSC::CellLockValidation
