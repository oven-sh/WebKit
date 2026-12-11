/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTOpcodeSets.h"
#include "AOTTypeArena.h"

namespace JSC { namespace AOT {

class BuildContext;

namespace Typed {

class BodyIndexTable;
class Program;

inline constexpr OpcodeSet recordListOpcodes = opcodesOfFamily(OperationFamily::RecordList);

// Stores small object literals in the arrays that hold them, where nothing can tell. True if it has rewritten a body, which then has no index.
bool inlineRecordsIntoLists(Program&, BodyIndexTable&, BuildContext&);

// The word of such a field is a boxed double even where an int32 would do, so that it is read without a test.
inline bool isStoredAsDoubleInRecord(const Type& field) { return field.isNumber() && field.primitives & Primitive::FractionalNumber; }

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
