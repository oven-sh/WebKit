/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "BuiltinNames.h"
#include "CommonIdentifiers.h"
#include "IdentifierInlines.h"
#include <array>
#include <span>
#include <wtf/StdLibExtras.h>
#include <wtf/text/ASCIILiteral.h>
#include <wtf/text/AtomStringImpl.h>

namespace JSC { namespace AOT {

#define DECLARE_AOT_BUILTIN_FUNCTION_NAME(name) BuiltinFunction_##name,
#define DECLARE_AOT_PRIVATE_IDENTIFIER_NAME(name) PrivateIdentifier_##name,
#define DECLARE_AOT_WELL_KNOWN_SYMBOL_NAME(name) WellKnownSymbol_##name,
#define DECLARE_AOT_KEYWORD_NAME(name) Keyword_##name,
#define DECLARE_AOT_PROPERTY_NAME(name) Property_##name,
#define DECLARE_AOT_TEXT_OF_ENGINE_NAME(name) #name ""_s,

enum class EngineName : uint16_t {
    JSC_FOREACH_BUILTIN_FUNCTION_NAME(DECLARE_AOT_BUILTIN_FUNCTION_NAME)
    JSC_COMMON_PRIVATE_IDENTIFIERS_EACH_PROPERTY_NAME(DECLARE_AOT_PRIVATE_IDENTIFIER_NAME)
    JSC_COMMON_PRIVATE_IDENTIFIERS_EACH_WELL_KNOWN_SYMBOL(DECLARE_AOT_WELL_KNOWN_SYMBOL_NAME)
    JSC_COMMON_IDENTIFIERS_EACH_KEYWORD(DECLARE_AOT_KEYWORD_NAME)
    JSC_COMMON_IDENTIFIERS_EACH_PROPERTY_NAME(DECLARE_AOT_PROPERTY_NAME)
};

inline constexpr auto textsOfEngineNames = std::to_array<ASCIILiteral>({
    JSC_FOREACH_BUILTIN_FUNCTION_NAME(DECLARE_AOT_TEXT_OF_ENGINE_NAME)
    JSC_COMMON_PRIVATE_IDENTIFIERS_EACH_PROPERTY_NAME(DECLARE_AOT_TEXT_OF_ENGINE_NAME)
    JSC_COMMON_PRIVATE_IDENTIFIERS_EACH_WELL_KNOWN_SYMBOL(DECLARE_AOT_TEXT_OF_ENGINE_NAME)
    JSC_COMMON_IDENTIFIERS_EACH_KEYWORD(DECLARE_AOT_TEXT_OF_ENGINE_NAME)
    JSC_COMMON_IDENTIFIERS_EACH_PROPERTY_NAME(DECLARE_AOT_TEXT_OF_ENGINE_NAME)
});

#undef DECLARE_AOT_BUILTIN_FUNCTION_NAME
#undef DECLARE_AOT_PRIVATE_IDENTIFIER_NAME
#undef DECLARE_AOT_WELL_KNOWN_SYMBOL_NAME
#undef DECLARE_AOT_KEYWORD_NAME
#undef DECLARE_AOT_PROPERTY_NAME
#undef DECLARE_AOT_TEXT_OF_ENGINE_NAME

inline constexpr unsigned numberOfCharactersAmongEngineNames = 128;

void forEachTextOfEngineNames(const Invocable<void(std::span<const uint8_t>)> auto& functor)
{
    for (ASCIILiteral text : textsOfEngineNames)
        functor(byteCast<uint8_t>(text.span8()));
    for (unsigned character = 0; character < numberOfCharactersAmongEngineNames; ++character) {
        uint8_t text = static_cast<uint8_t>(character);
        functor(singleElementSpan(text));
    }
}

consteval uint32_t fingerprintOfEngineNames()
{
    uint32_t result = 2166136261u;
    for (ASCIILiteral text : textsOfEngineNames) {
        for (size_t index = 0; index <= text.length(); ++index)
            result = (result ^ static_cast<uint8_t>(index < text.length() ? text.codeUnitAt(index) : 0)) * 16777619u;
    }
    return result;
}

#if ENABLE(AOT)
Identifier identifierOfEngineName(VM&, EngineName, ASCIILiteral);
Ref<AtomStringImpl> atomOfCharacter(VM&, Latin1Character);
#else
ALWAYS_INLINE Ref<AtomStringImpl> atomOfCharacter(VM&, Latin1Character character) { return AtomStringImpl::add(singleElementSpan(character)).releaseNonNull(); }
ALWAYS_INLINE Identifier identifierOfEngineName(VM& vm, EngineName, ASCIILiteral text) { return Identifier::fromString(vm, text); }
#endif

} } // namespace JSC::AOT
