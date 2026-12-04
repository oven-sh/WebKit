/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT) && ENABLE(B3_JIT)

#include "AOTRelocation.h"
#include "B3InsertionSetInlines.h"
#include "B3PatchpointValue.h"
#include "B3Procedure.h"
#include "B3RelocationLowering.h"
#include "B3StackmapGenerationParams.h"
#include "B3ValueInlines.h"

namespace JSC { namespace AOT {

// Puts the constants and the jump tables of a procedure behind its code.
class DataBehindCode : public B3::RelocationLowering {
public:
    bool isOutOfReach() const { return m_isOutOfReach; }

    void fillJumpTables(B3::Procedure& procedure, ImageLinkBuffer& buffer)
    {
        std::span<uint8_t> bytes = buffer.bytes();
        for (auto& [table, start] : m_tables) {
            uint32_t place = buffer.linkBuffer().offsetOf(*start);
            const Vector<uint32_t>& targets = procedure.jumpTable(table).targetOffsets;
            RELEASE_ASSERT(place + targets.size() * sizeof(int32_t) <= bytes.size());
            for (size_t entry = 0; entry < targets.size(); ++entry) {
                int32_t distance = static_cast<int32_t>(targets[entry]) - static_cast<int32_t>(place);
                memcpySpan(bytes.subspan(place + entry * sizeof(int32_t), sizeof(int32_t)), asByteSpan(distance));
            }
        }
    }

protected:
    B3::Value* insertJumpTableAddress(B3::Procedure& procedure, B3::InsertionSet& insertionSet, size_t index, B3::Origin origin, unsigned table)
    {
        size_t numberOfEntries = procedure.jumpTable(table).targetOffsets.size();
        B3::PatchpointValue* patchpoint = insertionSet.insert<B3::PatchpointValue>(index, B3::pointerType(), origin);
        patchpoint->effects = B3::Effects::none();
        patchpoint->resultConstraints = { B3::ValueRep::SomeRegister };
        patchpoint->setRunsWithoutFrame(true);
        patchpoint->setGenerator([this, table, numberOfEntries](CCallHelpers& jit, const B3::StackmapGenerationParams& params) {
            Box<CCallHelpers::Label> start;
            for (auto& [known, label] : m_tables) {
                if (known == table)
                    start = label;
            }
            if (!start) {
                start = Box<CCallHelpers::Label>::create();
                m_tables.append({ table, start });
                params.addLatePath([start, numberOfEntries](CCallHelpers& jit) {
                    *start = jit.label();
                    for (size_t entry = 0; entry < numberOfEntries; ++entry)
                        jit.m_assembler.buffer().putInt(0);
                });
            }
            linkAddress(jit, params[0].gpr(), start);
        });
        return patchpoint;
    }

    B3::Value* insertConstantsAddress(B3::Procedure& procedure, B3::InsertionSet& insertionSet, size_t index, B3::Origin origin, unsigned section)
    {
        B3::Procedure::DataSectionRecord record = procedure.dataSections()[section];
        B3::PatchpointValue* patchpoint = insertionSet.insert<B3::PatchpointValue>(index, B3::pointerType(), origin);
        patchpoint->effects = B3::Effects::none();
        patchpoint->resultConstraints = { B3::ValueRep::SomeRegister };
        patchpoint->setRunsWithoutFrame(true);
        patchpoint->setGenerator([this, section, record](CCallHelpers& jit, const B3::StackmapGenerationParams& params) {
            Box<CCallHelpers::Label> start;
            for (auto& [known, label] : m_constants) {
                if (known == section)
                    start = label;
            }
            if (!start) {
                start = Box<CCallHelpers::Label>::create();
                m_constants.append({ section, start });
                params.addLatePath([start, record](CCallHelpers& jit) {
                    while (jit.m_assembler.buffer().codeSize() % sizeof(v128_t))
                        jit.nop();
                    *start = jit.label();
                    RELEASE_ASSERT(!(record.size % sizeof(int32_t)));
                    for (int32_t word : unsafeMakeSpan(static_cast<const int32_t*>(record.data), record.size / sizeof(int32_t)))
                        jit.m_assembler.buffer().putInt(word);
                });
            }
            linkAddress(jit, params[0].gpr(), start);
        });
        return patchpoint;
    }

    void linkAddress(CCallHelpers& jit, GPRReg destination, Box<CCallHelpers::Label> target)
    {
        CCallHelpers::Label site = jit.movePCRelativeAddress(destination, PCRelativeReach::Far);
        jit.addLinkTask([this, site, target](LinkBuffer& linkBuffer) {
            if (!linkBuffer.link(site, RelocationKind::AddressFar, *target))
                m_isOutOfReach = true;
        });
    }

private:
    Vector<std::pair<unsigned, Box<CCallHelpers::Label>>> m_tables;
    Vector<std::pair<unsigned, Box<CCallHelpers::Label>>> m_constants;
    bool m_isOutOfReach { false };
};

} } // namespace JSC::AOT

#endif // ENABLE(AOT) && ENABLE(B3_JIT)
