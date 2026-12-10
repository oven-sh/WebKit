/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTSharing.h"

#if ENABLE(AOT)

namespace JSC { namespace AOT { namespace Typed {

struct SharingTables {
    WTF_DEPRECATED_MAKE_STRUCT_FAST_ALLOCATED(SharingTables);
};

SharingFacts::SharingFacts() = default;
SharingFacts::SharingFacts(SharingFacts&&) = default;
SharingFacts& SharingFacts::operator=(SharingFacts&&) = default;
SharingFacts::~SharingFacts() = default;

SharingFacts::SharingFacts(std::unique_ptr<SharingTables>&& tables)
    : m_tables(WTF::move(tables))
{
}

Sharing SharingFacts::lookUpValue(FunctionID, const BodyIndex&, ValueID) const { return Sharing::Shared; }
Sharing SharingFacts::lookUpOperation(FunctionID, const BodyIndex&, ValueID) const { return Sharing::Shared; }
Sharing SharingFacts::lookUpFunction(FunctionID) const { return Sharing::Shared; }
Sharing SharingFacts::lookUpVariable(VariableID) const { return Sharing::Shared; }
Sharing SharingFacts::lookUpField(FieldReference) const { return Sharing::Shared; }
Sharing SharingFacts::lookUpLayout(LayoutID) const { return Sharing::Shared; }
Sharing SharingFacts::lookUpKind(SharedKind) const { return Sharing::Shared; }
Sharing SharingFacts::lookUpCall(FunctionID) const { return Sharing::Shared; }
Sharing SharingFacts::lookUpClosures(FunctionID) const { return Sharing::Shared; }
bool SharingFacts::lookUpStandsForBuiltin(FunctionID) const { return false; }
bool SharingFacts::lookUpMayChangeStorageOfSharedViews() const { return true; }
bool SharingFacts::lookUpMayRunOffMainThread(FunctionID) const { return true; }

std::span<const Wire::SharingRemarkRecord> SharingFacts::remarks() const { return { }; }

SharingFacts analyzeSharing(const Facts&, BuildContext&)
{
    return SharingFacts(makeUnique<SharingTables>());
}

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
