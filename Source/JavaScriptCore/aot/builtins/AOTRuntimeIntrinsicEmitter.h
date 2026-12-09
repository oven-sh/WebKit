/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTBuiltinFamilyEmitter.h"

namespace JSC { namespace AOT { namespace Typed {

class RuntimeIntrinsicEmitter final : public BuiltinFamilyEmitter {
public:
    explicit RuntimeIntrinsicEmitter(CodeGenerator&);

    void generateRequireBuiltinModule(const ValueContext&);
    void generateNativeBinding(const ValueContext&);
    void generateLinkTimeConstant(const ValueContext&);
    void generateHasJSType(const ValueContext&);
    void generateFindsDeclaredMember(const ValueContext&);
    void generateIsPlainInstanceOf(const ValueContext&);
    void generateIsPlainHeirOf(const ValueContext&);
    void generateIsAsBorn(const ValueContext&);
    void generateIsAsBornExceptForAddedNames(const ValueContext&);
    void generateIsPrototypeChainPlain(const ValueContext&);
    void generateFindsNoMember(const ValueContext&);
    void generateGetInternalField(const ValueContext&);
    void generatePutInternalField(const ValueContext&);
    void generateDeclareExactLayout(const ValueContext&) { }
    void generateFindEmbeddedValue(const ValueContext& value) { locateEmbeddedValue(value, false); }
    void generateClaimEmbeddedValue(const ValueContext& value) { locateEmbeddedValue(value, true); }
    void generateGetEmbeddedInt32(const ValueContext&);
    void generateGetEmbeddedNumber(const ValueContext&);
    void generatePutEmbeddedInt32(const ValueContext&);
    void generatePutEmbeddedNumber(const ValueContext&);
    void generateHasOnlyNames(const ValueContext&);
    void generateForgetOrigin(const ValueContext&);

private:
    Condition hasJSType(const Operation&, CellPointer);
    TypedPointer internalField(const Operation&);
    void locateEmbeddedValue(const ValueContext&, bool claims);
    TypedPointer addressInEmbeddedValue(PropertyKeyID, CellPointer, LValue distance, uint32_t offset);
    TypedPointer addressOfEmbeddedLeaf(const ValueContext&);
};

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
