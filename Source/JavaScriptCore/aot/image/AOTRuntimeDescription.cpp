/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTRuntimeDescription.h"

#if ENABLE(AOT)

#include "AOTBuiltinIDTypes.h"
#include "AOTBuiltinTable.h"
#include "AOTCodeSites.h"
#include "AOTCompileOptions.h"
#include "AOTGrowingText.h"
#include "AOTIdentifierTable.h"
#include "AOTImage.h"
#include "AOTInstance.h"
#include "AOTOperationData.h"
#include "AOTRegExpRecord.h"
#include "AOTPropertyCachesStringKeys.h"
#include "AOTRuntimeTable.h"
#include "AOTSlotRepresentation.h"
#include "AOTStubBlob.h"
#include "AOTStubLeafConvention.h"
#include "AOTStubRegisters.h"
#include "FFIStubs.h"
#include "RuntimeLayoutInlines.h"
#include "StructureRareDataInlines.h"
#include "VMEntryRecord.h"
#include "WasmFormat.h"
#include "WasmTypeDefinition.h"
#include "YarrInterpreter.h"
#include <bit>
#include <cstring>
#include <iterator>
#include <ranges>

#include "AOTRuntimeFactsOfLayoutsIncludes.h"

namespace JSC { namespace AOT {

static constexpr uint32_t hashOfNames(std::initializer_list<const char*> names)
{
    uint32_t hash = 0x811c9dc5;
    for (const char* name : names) {
        do
            hash = (hash ^ static_cast<uint8_t>(*name)) * 0x01000193;
        while (*name++);
    }
    return hash;
}
static_assert(hashOfNames({ "a", "b" }) != hashOfNames({ "b", "a" }) && hashOfNames({ "a", "b" }) != hashOfNames({ "ab" }) && hashOfNames({ "b", "a" }) != hashOfNames({ "ab" }));

static constexpr uint32_t hashOfNamesOfEntries = hashOfNames({
#define AOT_NAME_OF_ENTRY(name) #name,
    FOR_EACH_AOT_RUNTIME_OPERATION(AOT_NAME_OF_ENTRY)
    FOR_EACH_AOT_OPERATION_OUTSIDE_SCHEMA(AOT_NAME_OF_ENTRY, AOT_NAME_OF_ENTRY)
    FOR_EACH_AOT_THUNK(AOT_NAME_OF_ENTRY)
    FOR_EACH_AOT_POINTER(AOT_NAME_OF_ENTRY)
#define AOT_STUB_FRONT_END(Operation, Family) #Operation,
#include "AOTStubFamilies.def"
#undef AOT_STUB_FRONT_END
#undef AOT_NAME_OF_ENTRY
});

#define FOR_EACH_TOLD_FACT(macro) FOR_EACH_FACT_OF_RUNTIME_LAYOUT(macro) FOR_EACH_AOT_FACT_OF_TARGET_RUNTIME(macro)

static constexpr ASCIILiteral namesOfFacts[] = {
#define AOT_RUNTIME_FACT(name, value) ASCIILiteral(name),
#include "AOTRuntimeFacts.def"
#undef AOT_RUNTIME_FACT
#define AOT_NAME_OF_TOLD_FACT(Type, name, valueInThisRuntime) ASCIILiteral(#name),
    FOR_EACH_TOLD_FACT(AOT_NAME_OF_TOLD_FACT)
#undef AOT_NAME_OF_TOLD_FACT
};

#define AOT_COUNT_TOLD_FACT(Type, name, valueInThisRuntime) + 1
static constexpr unsigned numberOfToldFacts = 0 FOR_EACH_TOLD_FACT(AOT_COUNT_TOLD_FACT);
#undef AOT_COUNT_TOLD_FACT
static constexpr unsigned numberOfRuntimeFacts = std::size(namesOfFacts) - numberOfToldFacts;

struct DescribedRuntime {
    RuntimeDescription header;
    std::array<uint32_t, numberOfRuntimeFacts> facts;
    std::array<uint32_t, numberOfToldFacts> toldFacts;
};
static_assert(offsetof(DescribedRuntime, facts) == sizeof(RuntimeDescription) && offsetof(DescribedRuntime, toldFacts) == sizeof(RuntimeDescription) + sizeof(DescribedRuntime::facts));
static constexpr uint32_t sizeOfDescription = offsetof(DescribedRuntime, toldFacts) + sizeof(DescribedRuntime::toldFacts);

static constexpr uint32_t checkedRuntimeFact(uint64_t value)
{
    RELEASE_ASSERT_UNDER_CONSTEXPR_CONTEXT(value <= UINT32_MAX);
    return static_cast<uint32_t>(value);
}

template<typename T> static constexpr uint32_t asWord(T value) { return static_cast<uint32_t>(value); }
template<typename T> static constexpr PerCPU<uint32_t> asWord(PerCPU<T> value) { return PerCPU<uint32_t> { value }; }

template<Architecture cpu>
static constexpr std::array<uint32_t, numberOfRuntimeFacts> factsOn { {
#define AOT_RUNTIME_FACT(name, value) checkedRuntimeFact(valueOn(cpu, value)),
#include "AOTRuntimeFacts.def"
#undef AOT_RUNTIME_FACT
} };

template<typename T> static constexpr T toldFactIn(uint32_t word) { return static_cast<T>(static_cast<int32_t>(word)); }

template<typename T>
static constexpr uint32_t wordOfToldFact(T value)
{
    RELEASE_ASSERT_UNDER_CONSTEXPR_CONTEXT(toldFactIn<T>(static_cast<uint32_t>(value)) == value);
    return static_cast<uint32_t>(value);
}

static_assert(sizeof(BuiltinPlatform) == sizeof(RuntimeDescription::platform));

static constexpr DescribedRuntime thisRuntime = {
    {
        RuntimeDescription::expectedMagic,
        sizeOfDescription,
        numberOfRuntimeFacts + numberOfToldFacts,
        CPUFeatureSet::buildTarget().bits(),
        static_cast<uint8_t>(hostArchitecture()),
        static_cast<uint8_t>(targetOfThisBuild().platform),
        static_cast<uint8_t>(imageFormOfThisRuntime()),
        (ASSERT_ENABLED ? RuntimeDescription::Assertions : 0) | (ASAN_ENABLED ? RuntimeDescription::AddressSanitizer : 0),
        imageFormatVersion,
    },
    factsOn<hostArchitecture()>,
    { {
#define AOT_TELL_FACT(Type, name, valueInThisRuntime) wordOfToldFact<Type>(valueInThisRuntime),
        FOR_EACH_TOLD_FACT(AOT_TELL_FACT)
#undef AOT_TELL_FACT
    } },
};

extern "C" AOT_IN_RUNTIME_DESCRIPTION_SECTION AOT_KEPT_BY_EVERY_LINKER constinit const DescribedRuntime describedRuntime = thisRuntime;

std::span<const uint8_t> descriptionOfThisRuntime()
{
    return { reinterpret_cast<const uint8_t*>(&describedRuntime), describedRuntime.header.size };
}

std::span<const ASCIILiteral> namesOfRuntimeFacts()
{
    return namesOfFacts;
}

static constexpr void mixIntoStamp(uint64_t& stamp, uint64_t value)
{
    stamp = (stamp ^ value) * 0x100000001b3ULL;
    stamp ^= stamp >> 29;
}

static constexpr TargetRuntime asTarget(const DescribedRuntime& described)
{
    TargetRuntime target { };
    target.architecture = static_cast<Architecture>(described.header.architecture);
    target.platform = static_cast<BuiltinPlatform>(described.header.platform);
    target.imageForm = static_cast<Wire::ImageForm>(described.header.imageForm);
    target.cpuFeatures = CPUFeatureSet::fromBits(static_cast<uint32_t>(described.header.cpuFeatures));
    target.stampOfFacts = imageFormatVersion;
    for (uint32_t fact : described.facts)
        mixIntoStamp(target.stampOfFacts, fact);
    for (uint32_t fact : described.toldFacts)
        mixIntoStamp(target.stampOfFacts, fact);
    unsigned next = 0;
#define AOT_READ_FACT_OF_LAYOUT(Type, name, valueInThisRuntime) target.layout.name = toldFactIn<Type>(described.toldFacts[next++]);
    FOR_EACH_FACT_OF_RUNTIME_LAYOUT(AOT_READ_FACT_OF_LAYOUT)
#undef AOT_READ_FACT_OF_LAYOUT
#define AOT_READ_FACT(Type, name, valueInThisRuntime) target.name = toldFactIn<Type>(described.toldFacts[next++]);
    FOR_EACH_AOT_FACT_OF_TARGET_RUNTIME(AOT_READ_FACT)
#undef AOT_READ_FACT
    return target;
}

constinit const TargetRuntime thisRuntimeAsTarget = asTarget(thisRuntime);

TargetRuntime targetRuntimeDescribedBy(std::span<const uint8_t> description)
{
    RELEASE_ASSERT(description.size() >= sizeOfDescription && !findRuntimeDifference(description));
    DescribedRuntime described;
    memcpy(&described, description.data(), sizeOfDescription);
    RELEASE_ASSERT(described.header.magic == RuntimeDescription::expectedMagic);
    return asTarget(described);
}

uint64_t imageStamp(const TargetRuntime& runtime, CPUFeatureSet features, const std::array<uint8_t, 16>& identity, Wire::ImageForm form)
{
    uint64_t stamp = runtime.stampOfFacts;
    for (uint64_t word : std::bit_cast<std::array<uint64_t, 2>>(identity))
        mixIntoStamp(stamp, word);
    mixIntoStamp(stamp, static_cast<uint64_t>(runtime.architecture) | static_cast<uint64_t>(features.bits()) << 8);
    if (form == Wire::ImageForm::PositionIndependent)
        mixIntoStamp(stamp, sizeof(ImageStringRecord));
    return stamp;
}

static std::optional<RuntimeDifference> findDifferenceFromThisTable(const BuiltinTableDescription& there)
{
    struct Fact {
        ASCIILiteral name;
        uint32_t BuiltinTableDescription::* value;
    };
    static constexpr Fact facts[] = {
        { "the names of the built-ins in the order of their numbers"_s, &BuiltinTableDescription::hashOfBuiltinTokens },
        { "the table of built-ins"_s, &BuiltinTableDescription::hashOfTable },
        { "the table of native functions"_s, &BuiltinTableDescription::hashOfHostBindings },
    };
    if (there.size != sizeof(there))
        return RuntimeDifference { "the size of the description of the table of built-ins"_s, sizeof(there), there.size };
    for (const Fact& fact : facts) {
        if (there.*fact.value != describedBuiltinTable.*fact.value)
            return RuntimeDifference { fact.name, describedBuiltinTable.*fact.value, there.*fact.value };
    }
    return std::nullopt;
}

struct FactOnOtherCPU {
    uint32_t index;
    uint32_t value;
};

static constexpr auto factsOnOtherCPU = [] {
    constexpr auto& onX86_64 = factsOn<Architecture::X86_64>;
    constexpr auto& onARM64 = factsOn<Architecture::ARM64>;
    constexpr size_t count = std::ranges::count_if(std::views::iota(0u, numberOfRuntimeFacts), [](unsigned index) { return onX86_64[index] != onARM64[index]; });
    std::array<FactOnOtherCPU, count> facts { };
    size_t next = 0;
    for (uint32_t index = 0; index < numberOfRuntimeFacts; ++index) {
        if (onX86_64[index] != onARM64[index])
            facts[next++] = { index, (ThisCPU::isARM64() ? onX86_64 : onARM64)[index] };
    }
    return facts;
}();

Vector<uint8_t> describeForTesting(const TargetRuntime& target)
{
    DescribedRuntime described;
    memcpy(&described, &describedRuntime, sizeOfDescription);
    described.header.cpuFeatures = target.cpuFeatures.bits();
    described.header.architecture = static_cast<uint8_t>(target.architecture);
    described.header.platform = static_cast<uint8_t>(target.platform);
    described.header.imageForm = static_cast<uint8_t>(target.imageForm);
    if (target.architecture != hostArchitecture()) {
        for (const FactOnOtherCPU& fact : factsOnOtherCPU)
            described.facts[fact.index] = fact.value;
    }
    unsigned next = 0;
#define AOT_WRITE_FACT_OF_LAYOUT(Type, name, valueInThisRuntime) described.toldFacts[next++] = wordOfToldFact<Type>(target.layout.name);
    FOR_EACH_FACT_OF_RUNTIME_LAYOUT(AOT_WRITE_FACT_OF_LAYOUT)
#undef AOT_WRITE_FACT_OF_LAYOUT
#define AOT_WRITE_FACT(Type, name, valueInThisRuntime) described.toldFacts[next++] = wordOfToldFact<Type>(target.name);
    FOR_EACH_AOT_FACT_OF_TARGET_RUNTIME(AOT_WRITE_FACT)
#undef AOT_WRITE_FACT
    return Vector<uint8_t>(asByteSpan(described).first(sizeOfDescription));
}

static constexpr std::optional<RuntimeDifference> findFactThatNoRuntimeTells(const DescribedRuntime& described)
{
    unsigned next = 0;
#define AOT_CHECK_TYPE_OF_TOLD_FACT(Type, name, valueInThisRuntime) \
    if (uint32_t word = described.toldFacts[next++]; static_cast<uint32_t>(toldFactIn<Type>(word)) != word) \
        return RuntimeDifference { #name ""_s, describedRuntime.toldFacts[next - 1], word };
    FOR_EACH_TOLD_FACT(AOT_CHECK_TYPE_OF_TOLD_FACT)
#undef AOT_CHECK_TYPE_OF_TOLD_FACT

    constexpr TargetRuntime here = asTarget(thisRuntime);
    TargetRuntime target = asTarget(described);
    auto isSizeOfPage = [](size_t size) {
        return size == 16 * KB || size == 64 * KB;
    };
    auto isOffsetInObject = [](ptrdiff_t offset) {
        return offset > -static_cast<ptrdiff_t>(4 * KB) && offset < static_cast<ptrdiff_t>(MB);
    };
    const RuntimeLayout& layout = target.layout;
    size_t blockSize = ~layout.blockMask + 1;

#define AOT_CHECK_TOLD_FACT(name, condition) \
    if (!(condition)) \
        return RuntimeDifference { #name ""_s, static_cast<uint32_t>(here.name), static_cast<uint32_t>(target.name) };
    AOT_CHECK_TOLD_FACT(layout.blockMask, isSizeOfPage(blockSize))
    AOT_CHECK_TOLD_FACT(layout.payloadOfMarkedBlock, layout.payloadOfMarkedBlock > blockSize / 2 && layout.payloadOfMarkedBlock < blockSize)
    AOT_CHECK_TOLD_FACT(layout.largeCutoff, layout.largeCutoff == (layout.payloadOfMarkedBlock / 2 & ~(MarkedSpace::sizeStep - 1)))
    AOT_CHECK_TOLD_FACT(layout.numberOfSizeClasses, layout.numberOfSizeClasses == layout.largeCutoff / MarkedSpace::sizeStep + 1)
#define AOT_CHECK_TOLD_OFFSET(Type, name, valueInThisRuntime) AOT_CHECK_TOLD_FACT(layout.name, (!std::is_same_v<Type, ptrdiff_t> || isOffsetInObject(layout.name)))
    FOR_EACH_FACT_OF_RUNTIME_LAYOUT(AOT_CHECK_TOLD_OFFSET)
#undef AOT_CHECK_TOLD_OFFSET
    AOT_CHECK_TOLD_FACT(imagePageSize, isSizeOfPage(target.imagePageSize))
    AOT_CHECK_TOLD_FACT(largestPageSizeOfInstance, isSizeOfPage(target.largestPageSizeOfInstance))
    AOT_CHECK_TOLD_FACT(distanceFromInstanceToPageEdge, target.distanceFromInstanceToPageEdge < target.largestPageSizeOfInstance && !(target.distanceFromInstanceToPageEdge % InstanceLayout::granuleAboveInstance))
    AOT_CHECK_TOLD_FACT(loopPollPageLiesAboveInstance, target.loopPollPageLiesAboveInstance == (target.architecture == Architecture::ARM64 && !isHardenedBuild))
    AOT_CHECK_TOLD_FACT(sizeOfLoopPoll, !target.sizeOfLoopPoll || target.sizeOfLoopPoll == sizeOfFaultingLoopPoll.on(target.architecture))
    AOT_CHECK_TOLD_FACT(minLengthOfGrowingText, target.minLengthOfGrowingText == blockSize / sizeof(JSRopeString))
#undef AOT_CHECK_TOLD_FACT
    return std::nullopt;
}
static_assert(!findFactThatNoRuntimeTells(thisRuntime));

std::optional<RuntimeDifference> findRuntimeDifference(std::span<const uint8_t> other)
{
    if (BuiltinTableDescription table; other.size() >= sizeof(table)) {
        memcpy(&table, other.data(), sizeof(table));
        if (table.magic == BuiltinTableDescription::expectedMagic)
            return findDifferenceFromThisTable(table);
    }

    const RuntimeDescription& here = describedRuntime.header;
    RuntimeDescription there;
    if (other.size() < sizeof(there))
        return RuntimeDifference { };
    memcpy(&there, other.data(), sizeof(there));
    if (there.magic != RuntimeDescription::expectedMagic || there.size > other.size())
        return RuntimeDifference { };

    if (there.architecture != here.architecture && (!ENABLE_AOT_CROSS_COMPILATION || there.architecture >= numberOfEnumerators<Architecture>))
        return RuntimeDifference { "the architecture"_s, here.architecture, there.architecture };
    if (there.platform != here.platform && (!ENABLE_AOT_CROSS_COMPILATION || !hasOneBitSet(there.platform) || !everyBuiltinPlatform.contains(static_cast<BuiltinPlatform>(there.platform))))
        return RuntimeDifference { "the operating system"_s, here.platform, there.platform };
    if (there.imageForm > static_cast<uint8_t>(Wire::ImageForm::PositionIndependent))
        return RuntimeDifference { "the form of the image"_s, static_cast<uint64_t>(here.imageForm), static_cast<uint64_t>(there.imageForm) };
    if (there.imageFormatVersion != here.imageFormatVersion)
        return RuntimeDifference { "the version of the image format"_s, here.imageFormatVersion, there.imageFormatVersion };
    if (ENABLE_AOT_CROSS_COMPILATION ? !!(there.cpuFeatures >> numberOfCPUFeatures.on(static_cast<Architecture>(there.architecture))) : there.cpuFeatures != here.cpuFeatures)
        return RuntimeDifference { "the set of CPU features that the build requires"_s, here.cpuFeatures, there.cpuFeatures };
    if (there.checks != here.checks)
        return RuntimeDifference { "assertions and sanitizers"_s, here.checks, there.checks };
    if (there.numberOfFacts != here.numberOfFacts)
        return RuntimeDifference { "the number of facts in the description"_s, here.numberOfFacts, there.numberOfFacts };
    if (there.size != here.size)
        return RuntimeDifference { "the size of the description"_s, here.size, there.size };
    auto nextOnOtherCPU = there.architecture == here.architecture ? factsOnOtherCPU.end() : factsOnOtherCPU.begin();
    for (unsigned index = 0; index < numberOfRuntimeFacts + (ENABLE_AOT_CROSS_COMPILATION ? 0 : numberOfToldFacts); ++index) {
        uint32_t expected;
        uint32_t fact;
        memcpy(&expected, descriptionOfThisRuntime().data() + sizeof(here) + index * sizeof(fact), sizeof(fact));
        memcpy(&fact, other.data() + sizeof(there) + index * sizeof(fact), sizeof(fact));
        if (nextOnOtherCPU != factsOnOtherCPU.end() && nextOnOtherCPU->index == index)
            expected = (nextOnOtherCPU++)->value;
        if (fact != expected)
            return RuntimeDifference { namesOfFacts[index], expected, fact };
    }
    DescribedRuntime described;
    memcpy(&described, other.data(), sizeOfDescription);
    return findFactThatNoRuntimeTells(described);
}

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
