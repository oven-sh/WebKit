/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTWalk.h"

namespace JSC { namespace AOT { namespace Typed {

inline constexpr OpcodeSet opcodesOfRecordListsInWalk { Opcode::RequireObjectCoercible, Opcode::DecodeRecordField, Opcode::GetRecordListLength, Opcode::GetRecordWord, Opcode::PutRecord };

// Where a turn can begin again, it guards that keys are inside their lists and that fields of whole numbers hold int32s.
bool buildRecordListOperation(Walker&, const BodyValue&);
bool loopReadsRecords(Walker&, BlockID inputHead);

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
