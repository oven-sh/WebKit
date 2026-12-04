/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTCFunction.h"

#if ENABLE(AOT)

#include "AOTCLowering.h"
#include "AOTImageAssembler.h"
#include "AOTRelocation.h"
#include "LinkBuffer.h"
#include <string_view>
#include <wtf/DataLog.h>
#include <wtf/NeverDestroyed.h>
#include <wtf/UnalignedAccess.h>

namespace JSC { namespace AOT { namespace C {

#if !OS(WINDOWS)

#define AOT_C_TEXT_OF_EXPANDED(...) #__VA_ARGS__
#define AOT_C_TEXT_OF(list) AOT_C_TEXT_OF_EXPANDED(list)

uint32_t hashOfDeclarations()
{
    constexpr uint32_t result = [] {
        constexpr char asciiCaseBit = 0x20;
        uint32_t hash = 2166136261u;
        auto add = [&](uint32_t value) {
            hash = (hash ^ value) * 16777619u;
        };
        for (char character : std::string_view(AOT_C_TEXT_OF(AOT_C_TYPES) "," AOT_C_TEXT_OF(AOT_C_OPS) "," AOT_C_TEXT_OF(AOT_C_CONDITIONS) "," AOT_C_TEXT_OF(AOT_C_STATEMENTS) "," AOT_C_TEXT_OF(AOT_C_PLACES_OF_OPERANDS) ",")) {
            if (character != ' ')
                add(character | asciiCaseBit);
        }
        for (size_t size : { sizeof(Node), sizeof(Statement), sizeof(Variable), sizeof(Scope), sizeof(Function), sizeof(Bound), sizeof(Manner), sizeof(Input) })
            add(size);
        for (uint32_t value : std::initializer_list<uint32_t> {
            Node::isVolatile, Node::yieldsOldValue, Node::negatesCondition,
            Node::callIsVariadic, Node::callReturnsTwice, Node::callNeverReturns, Node::callReturnsAggregate, Node::callIsDirect, Node::callSetsTwoVariables,
            Variable::hasAddress, Variable::isVolatile, Variable::liesInFrameThatIsLeft,
            Node::isOrdered, Node::isAligned,
            Pattern::numberOfWords, Pattern::reads, Pattern::writes, Pattern::stays, Pattern::commutes, Pattern::takesScratch, Pattern::keepsBits,
            Pattern::anyRegister, Pattern::isNumber, Pattern::orRegister, Pattern::isAddress, Pattern::orMemory, Pattern::staysApart, Pattern::continues, Pattern::unlessVEX,
            Parts::floats, Parts::x87Register,
            Place::fpr, Place::stack, Place::copyOnStack, Place::byte,
            Function::isVariadic, Function::movesStackPointer, Function::namesItsFrame, Function::hasVEX, Function::holds256Bits, Function::holds512Bits })
            add(value);
        return hash;
    }();
    return result;
}

#undef AOT_C_TEXT_OF
#undef AOT_C_TEXT_OF_EXPANDED

struct HeapsOfCFunctions {
    HeapsOfCFunctions()
        : memory(tree.add(Machine::rootHeapIndex, "memory"_s))
    {
    }

    Machine::HeapTree tree;
    Machine::AbstractHeap memory;
};

static bool backEndRefusesCFunction(const Input& input, Machine::Procedure& proc)
{
    const auto& failure = proc.failure();
    if (!failure)
        return false;
    if (!input.validates || failure->kind == Machine::FailureKind::OutOfRegisters)
        return true;
    dataLogLn("C function: failure ", static_cast<unsigned>(failure->kind), " at ", failure->check.file, ":", failure->check.line, ", operation ", failure->operation, "\n", proc);
    RELEASE_ASSERT_NOT_REACHED();
}

static void aimTransferThroughWord(std::span<uint8_t> code, size_t offset, uint64_t word)
{
    uint64_t site = std::bit_cast<uint64_t>(code.data()) + offset;
    auto addTo = [&](size_t distance, uint64_t bits) {
        uint8_t* place = code.subspan(offset + distance, sizeof(uint32_t)).data();
        WTF::unalignedStore<uint32_t>(place, WTF::unalignedLoad<uint32_t>(place) | static_cast<uint32_t>(bits));
    };
#if CPU(ARM64)
    uint64_t pages = (word >> 12) - (site >> 12);
    addTo(0, (pages & 3) << 29 | (pages >> 2 & 0x7ffff) << 5);
    addTo(4, (word & 0xfff) >> 3 << 10);
#else
    addTo(2, word - (site + 6));
#endif
}

// applyRelocation() is for code that starts a page and holds all that it names.
static void aimRelocationOfCFunction(std::span<uint8_t> code, const Relocation& relocation, uint64_t target)
{
    uint64_t site = std::bit_cast<uint64_t>(code.data()) + relocation.offset;
    auto instructions = code.subspan(relocation.offset, MacroAssembler::relocationSize(relocation.kind));
#if CPU(ARM64)
    if (relocation.kind == RelocationKind::AddressFar) {
        RELEASE_ASSERT(ARM64Assembler::setAdrpThenAddTarget(instructions, site, target));
        return;
    }
#endif
    RELEASE_ASSERT(MacroAssembler::setRelocationDistance(relocation.kind, instructions, target - site));
}

void* compile(const Input& input)
{
    Graph graph(input);
    if (!graph.isSupported())
        return nullptr;

    Machine::ProcedureTraits traits;
    traits.isNativeFunction = true;
    traits.movesStackPointer = input.function.flags & Function::movesStackPointer;
    traits.usesNarrowReferences = false;
    traits.chargesForCalleeSaves = true;
    traits.mayOmitFrameRecord = !(input.function.flags & Function::namesItsFrame);
    traits.mayJumpOverUnlikelySides = true;
    traits.checksAllocation = input.validates;
    traits.leavesCalleeSavedFPRsAlone = graph.holdsVectors() && graph.calls();
    traits.features = CPUFeatureSet::host();

    static NeverDestroyed<HeapsOfCFunctions> heaps;
    Machine::Arena arena;
    Machine::Procedure proc(arena, heaps->tree, traits);
    Lowering lowering(input, graph, proc, heaps->memory);
    if (!lowering.run())
        return nullptr;
    Machine::prepareForGeneration(proc);
    if (backEndRefusesCFunction(input, proc))
        return nullptr;

    ImageAssembler jit;
    RelocationRecorder recorder(jit, AssemblerPolicy::forImage(traits.features));
    lowering.setRecorder(recorder);
    Machine::generate(proc, jit, recorder);
    if (backEndRefusesCFunction(input, proc) || !lowering.isSupported())
        return nullptr;
    ImageLinkBuffer buffer(jit, LinkBuffer::Profile::Uncategorized);
    buffer.finalize(false, "C function"_s);
    auto relocations = recorder.link(buffer, nullptr);
    if (!relocations)
        return nullptr;
    LinkBuffer& link = buffer.linkBuffer();

    size_t size = buffer.bytes().size();
    Vector<size_t, 8> startOfConstant;
    for (auto& constant : proc.constantData()) {
        startOfConstant.append(WTF::roundUpToMultipleOf(constant.alignment, size));
        size = startOfConstant.last() + constant.bytes.size();
    }
    Vector<size_t, 8> startOfTable;
    for (auto& table : proc.jumpTables()) {
        startOfTable.append(WTF::roundUpToMultipleOf<sizeof(int32_t)>(size));
        size = startOfTable.last() + table.targets.size() * sizeof(int32_t);
    }

    uint8_t* room = input.allocateCode(size);
    if (!room)
        return nullptr;
    std::span<uint8_t> code(room, size);
    uint64_t start = std::bit_cast<uint64_t>(code.data());
    auto putWord = [&](size_t offset, uint64_t value) {
        WTF::unalignedStore<uint32_t>(code.subspan(offset, sizeof(uint32_t)).data(), static_cast<uint32_t>(value));
    };

    memcpySpan(code, buffer.bytes());
    for (size_t index = 0; index < startOfConstant.size(); ++index)
        memcpySpan(code.subspan(startOfConstant[index]), proc.constantData()[index].bytes);
    for (size_t index = 0; index < startOfTable.size(); ++index) {
        auto targets = proc.jumpTables()[index].targets;
        for (size_t entry = 0; entry < targets.size(); ++entry)
            putWord(startOfTable[index] + entry * sizeof(int32_t), link.offsetOf(targets[entry]) - startOfTable[index]);
    }
    for (auto& transfer : lowering.transfersThroughWords())
        aimTransferThroughWord(code, link.offsetOf(transfer.instruction), transfer.word);
    for (auto& reference : lowering.referencesToWhatIsNear()) {
        size_t offset = link.offsetOf(reference.code);
        uint8_t* place = code.subspan(offset + reference.placeOfDistance, sizeof(uint32_t)).data();
        WTF::unalignedStore<uint32_t>(place, WTF::unalignedLoad<uint32_t>(place) + static_cast<uint32_t>(reference.target - (start + offset + reference.size)));
    }
    for (const Relocation& relocation : *relocations) {
        uint64_t target = start;
        if (relocation.space == SymbolSpace::Constant)
            target += startOfConstant[relocation.symbol];
        else if (relocation.space == SymbolSpace::JumpTable)
            target += startOfTable[relocation.symbol];
        else if (uint64_t address = lowering.addressOfSymbol(relocation.symbol))
            target = address;
        aimRelocationOfCFunction(code, relocation, target);
    }
    MacroAssembler::cacheFlush(code.data(), code.size());

    if (!lowering.targetsOfDispatch().isEmpty()) {
        const auto& successors = graph.blocks()[graph.dispatch()].successors;
        for (uint32_t index = 0; index < input.numberOfLabels; ++index)
            input.addressesOfLabels[index] = start + link.offsetOf(*lowering.targetsOfDispatch()[successors.find(graph.blockAt(input.labels[index]))]);
    }
    return code.data();
}

#else

uint32_t hashOfDeclarations()
{
    return 0;
}

void* compile(const Input&)
{
    return nullptr;
}

#endif // !OS(WINDOWS)

} } } // namespace JSC::AOT::C

#endif // ENABLE(AOT)
