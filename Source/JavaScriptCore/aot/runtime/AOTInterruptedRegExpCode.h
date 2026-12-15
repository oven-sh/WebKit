/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTRegExpRecord.h"
#include "YarrLinearFallback.h"
#include <optional>
#include <span>
#include <wtf/PlatformRegisters.h>

namespace JSC::AOT {

class Image;

// A thread that has been interrupted in the regular expression code of an image, where it holds no lock. That code polls
// nothing, so this is how a match that takes too long is found and ended. Nothing here allocates, waits or writes what the code needs.
class InterruptedRegExpCode {
public:
    JS_EXPORT_PRIVATE static std::optional<InterruptedRegExpCode> find(PlatformRegisters&);

    // Not while the code builds its frame or takes it down. Nothing is known of the match then.
    bool canReturn() const { return m_canReturn; }

    // Nothing if the runtime has called the code, which says itself what it matches. The next sample knows the match by
    // its mark. That of a matcher is in a register, and some have no place for one.
    JS_EXPORT_PRIVATE std::optional<Yarr::SampledMatch> markMatchOfStub();

    // A matcher returns to compiled code, so it has to be given its answer. The callers of other code ask for it.
    bool isMatcher() const { return m_isMatcher; }
    JS_EXPORT_PRIVATE void returnFromMatcher(std::span<const int, 2> bounds);
    JS_EXPORT_PRIVATE void returnWithoutAnswer();

    // For Options::useRegExpImageMode(), whose code is in no image and is never freed.
    JS_EXPORT_PRIVATE static void addSection(std::span<const uint8_t> code, std::span<const ImageRegExpCodePart>);

private:
    InterruptedRegExpCode(PlatformRegisters&, const Image*, const uint8_t* code, std::span<const ImageRegExpCodePart>, const uint8_t* pc);

    RegExpCodeState findBody(std::span<const ImageRegExpCodePart>, const uint8_t* pc);
    void readFrameOfStub(const Image&, const void* returnAddress, uintptr_t stackPointer);
    void readRegistersOfMatcher(const Image&, RegExpCodeState);
    void jumpTo(RegExpCodeState);

    PlatformRegisters& m_registers;
    const uint8_t* m_code;
    std::span<const ImageRegExpCodePart> m_partsFromEntry;
    std::optional<Yarr::SampledMatch> m_matchOfStub;
    uintptr_t* m_wordWithMark { nullptr };
    bool m_canReturn { false };
    bool m_isMatcher { false };
};

// For a thread that has been interrupted anywhere: see Yarr::RunningMatch::framePointerOfStub().
void announceMatchOnFlatProgram(VM&);

// For a thread that has been interrupted elsewhere. Returns whether it is in compiled code, and so can be in such a match.
bool askMatchInPlaceToPoll(VM&, PlatformRegisters&);

} // namespace JSC::AOT

#endif // ENABLE(AOT)
