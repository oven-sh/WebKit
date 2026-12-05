/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTCFunction.h"

#if ENABLE(AOT)

#include "AOTCLowering.h"
#include "AOTImageAssembler.h"
#include "AOTMachineFrame.h"
#include "AOTRelocation.h"
#include "LinkBuffer.h"
#include <string_view>
#include <wtf/DataLog.h>
#include <wtf/NeverDestroyed.h>
#include <wtf/UnalignedAccess.h>

namespace JSC { namespace AOT { namespace C {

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
        for (char character : std::string_view(AOT_C_TEXT_OF(AOT_C_TYPES) "," AOT_C_TEXT_OF(AOT_C_OPS) "," AOT_C_TEXT_OF(AOT_C_CONDITIONS) "," AOT_C_TEXT_OF(AOT_C_STATEMENTS) "," AOT_C_TEXT_OF(AOT_C_PLACES_OF_OPERANDS) "," AOT_C_TEXT_OF(AOT_C_KINDS_OF_REFERENCES) "," AOT_C_TEXT_OF(AOT_C_TARGETS_OF_REFERENCES) "," AOT_C_TEXT_OF(AOT_C_FEATURES) ",")) {
            if (character != ' ')
                add(character | asciiCaseBit);
        }
        for (size_t size : { sizeof(Node), sizeof(Statement), sizeof(Variable), sizeof(Scope), sizeof(Function), sizeof(Bound), sizeof(Manner), sizeof(Reference), sizeof(Save), sizeof(Output), sizeof(Input) })
            add(size);
        for (uint32_t value : std::initializer_list<uint32_t> {
            Node::isVolatile, Node::yieldsOldValue, Node::negatesCondition,
            Node::callIsVariadic, Node::callReturnsTwice, Node::callNeverReturns, Node::callReturnsAggregate, Node::callIsDirect, Node::callSetsTwoVariables, Node::goesThroughWord,
            Variable::hasAddress, Variable::isVolatile, Variable::liesInFrameThatIsLeft,
            Node::isOrdered, Node::isAligned,
            Pattern::numberOfWords, Pattern::reads, Pattern::writes, Pattern::stays, Pattern::commutes, Pattern::takesScratch, Pattern::keepsBits,
            Pattern::anyRegister, Pattern::isNumber, Pattern::orRegister, Pattern::isAddress, Pattern::orMemory, Pattern::staysApart, Pattern::continues, Pattern::unlessVEX,
            Parts::floats, Parts::x87Register,
            Place::fpr, Place::stack, Place::copyOnStack, Place::byte,
            Function::isVariadic, Function::movesStackPointer, Function::namesItsFrame, Function::isEntryPoint, Function::hasVEX, Function::holds256Bits, Function::holds512Bits })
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

static CPUFeatureSet featuresOfCFunction(const Input& input)
{
    CPUFeatureSet result;
    auto add = [&](Feature feature, CPUFeature same) {
        if (input.features >> static_cast<unsigned>(feature) & 1)
            result = result.with(same);
    };
#if CPU(ARM64)
    add(Feature::Lse, CPUFeature::LSE);
    add(Feature::Fp16, CPUFeature::Float16);
    add(Feature::Frintts, CPUFeature::FRINT);
    add(Feature::Sha3, CPUFeature::SHA3);
    add(Feature::DotProd, CPUFeature::DotProd);
#else
    for (auto feature : { CPUFeature::SSE3, CPUFeature::SupplementalSSE3, CPUFeature::SSE4_1, CPUFeature::SSE4_2, CPUFeature::Popcnt })
        result = result.with(feature);
    add(Feature::Avx, CPUFeature::AVX);
    add(Feature::Avx2, CPUFeature::AVX2);
    add(Feature::Lzcnt, CPUFeature::LZCNT);
    add(Feature::Bmi, CPUFeature::BMI1);
    add(Feature::F16c, CPUFeature::F16C);
#endif
    return result;
}

static void addReferencesOfCRelocation(Vector<Reference>& references, std::span<uint8_t> code, const Relocation& relocation, Lowering::Target target)
{
    uint32_t offset = relocation.offset;
    uint32_t size = MacroAssembler::relocationSize(relocation.kind);
    auto kind = target.isWord ? TargetOfReference::WordWithAddress : TargetOfReference::Symbol;
#if CPU(ARM64)
    if (relocation.kind == RelocationKind::AddressFar) {
        RELEASE_ASSERT(ARM64Assembler::setAdrpThenAddTarget(code.subspan(offset, size), 0, 0));
        references.append({ offset, KindOfReference::Page21, kind, target.symbol, target.addend });
        references.append({ offset + 4, KindOfReference::OffsetInPage, kind, target.symbol, target.addend });
        return;
    }
    RELEASE_ASSERT(relocation.kind == RelocationKind::Call || relocation.kind == RelocationKind::Jump);
    RELEASE_ASSERT(MacroAssembler::setRelocationDistance(relocation.kind, code.subspan(offset, size), 0));
    references.append({ offset, KindOfReference::Branch26, kind, target.symbol, target.addend });
#else
    RELEASE_ASSERT(relocation.kind != RelocationKind::Distance32 && size > sizeof(int32_t));
    UNUSED_PARAM(code);
    references.append({ offset + size - 4, KindOfReference::Near32, kind, target.symbol, target.addend - 4 });
#endif
}

void compile(const Input& input)
{
    Graph graph(input);
    if (!graph.isSupported())
        return;
#if ENABLE(RETURN_ADDRESS_SIGNING)
    if (input.followsWindows)
        return;
#endif
    // Such a function puts the registers ahead of its frame record.
    if (isARM64() && input.followsWindows && input.function.flags & Function::isVariadic)
        return;

    Machine::ProcedureTraits traits;
    traits.isNativeFunction = true;
    traits.movesStackPointer = input.function.flags & Function::movesStackPointer;
    traits.usesNarrowReferences = false;
    traits.chargesForCalleeSaves = true;
    traits.mayOmitFrameRecord = !(input.function.flags & Function::namesItsFrame);
    traits.mayJumpOverUnlikelySides = true;
    traits.checksAllocation = input.validates;
    traits.followsWindows = input.followsWindows;
    traits.needsFrameAtEntry = input.followsWindows && input.function.flags & Function::isEntryPoint;
    traits.calleesSaveTooLittleOfFPRs = graph.calls() && (isARM64() ? graph.holdsVectors() : input.function.flags & (Function::holds256Bits | Function::holds512Bits));
    traits.features = featuresOfCFunction(input);

    static NeverDestroyed<HeapsOfCFunctions> heaps;
    Machine::Arena arena;
    Machine::Procedure proc(arena, heaps->tree, traits);
    Lowering lowering(input, graph, proc, heaps->memory);
    if (!lowering.run())
        return;
    Machine::prepareForGeneration(proc);
    if (backEndRefusesCFunction(input, proc))
        return;

    ImageAssembler jit;
    RelocationRecorder recorder(jit, AssemblerPolicy::forImage(traits.features));
    lowering.setRecorder(recorder);
    Machine::generate(proc, jit, recorder);
    if (backEndRefusesCFunction(input, proc) || !lowering.isSupported())
        return;
    ImageLinkBuffer buffer(jit, LinkBuffer::Profile::Uncategorized);
    buffer.finalize(false, "C function"_s);
    auto relocations = recorder.link(buffer, nullptr);
    if (!relocations)
        return;
    LinkBuffer& link = buffer.linkBuffer();

    size_t size = buffer.bytes().size();
    size_t alignment = 32;
    Vector<size_t, 8> startOfConstant;
    for (auto& constant : proc.constantData()) {
        alignment = std::max<size_t>(alignment, constant.alignment);
        startOfConstant.append(WTF::roundUpToMultipleOf(constant.alignment, size));
        size = startOfConstant.last() + constant.bytes.size();
    }
    Vector<size_t, 8> startOfTable;
    for (auto& table : proc.jumpTables()) {
        startOfTable.append(WTF::roundUpToMultipleOf<sizeof(int32_t)>(size));
        size = startOfTable.last() + table.targets.size() * sizeof(int32_t);
    }

    Vector<uint8_t> room(FillWith { }, size, 0);
    auto code = room.mutableSpan();
    memcpySpan(code, buffer.bytes());
    for (size_t index = 0; index < startOfConstant.size(); ++index)
        memcpySpan(code.subspan(startOfConstant[index]), proc.constantData()[index].bytes);
    for (size_t index = 0; index < startOfTable.size(); ++index) {
        auto targets = proc.jumpTables()[index].targets;
        for (size_t entry = 0; entry < targets.size(); ++entry)
            WTF::unalignedStore<uint32_t>(code.subspan(startOfTable[index] + entry * sizeof(int32_t), sizeof(int32_t)).data(), link.offsetOf(targets[entry]) - startOfTable[index]);
    }

    Vector<Reference> references;
    for (auto& transfer : lowering.transfersThroughWords()) {
        uint32_t offset = link.offsetOf(transfer.instruction);
#if CPU(ARM64)
        references.append({ offset, KindOfReference::Page21, TargetOfReference::WordWithCode, transfer.symbol, 0 });
        references.append({ offset + 4, KindOfReference::OffsetInPage, TargetOfReference::WordWithCode, transfer.symbol, 0 });
#else
        references.append({ offset + 2, KindOfReference::Near32, TargetOfReference::WordWithCode, transfer.symbol, -4 });
#endif
    }
    for (auto& reference : lowering.referencesToWhatIsNear()) {
        uint32_t offset = link.offsetOf(reference.code) + reference.placeOfDistance;
        int32_t bytesToEnd = reference.size - reference.placeOfDistance;
        references.append({ offset, KindOfReference::Near32, TargetOfReference::Symbol, 0, reference.target - bytesToEnd + WTF::unalignedLoad<int32_t>(code.subspan(offset, sizeof(int32_t)).data()) });
    }
    for (const Relocation& relocation : *relocations) {
        int64_t target = 0;
        if (relocation.space == SymbolSpace::Constant)
            target = startOfConstant[relocation.symbol];
        else if (relocation.space == SymbolSpace::JumpTable)
            target = startOfTable[relocation.symbol];
        else if (relocation.symbol) {
            addReferencesOfCRelocation(references, code, relocation, lowering.targetOfSymbol(relocation.symbol));
            continue;
        }
        if (!MacroAssembler::setRelocationDistance(relocation.kind, code.subspan(relocation.offset, MacroAssembler::relocationSize(relocation.kind)), target - relocation.offset))
            return;
    }

    Vector<uint32_t> offsetsOfLabels(FillWith { }, input.numberOfLabels, 0);
    if (!lowering.targetsOfDispatch().isEmpty()) {
        const auto& successors = graph.blocks()[graph.dispatch()].successors;
        for (uint32_t index = 0; index < input.numberOfLabels; ++index)
            offsetsOfLabels[index] = link.offsetOf(*lowering.targetsOfDispatch()[successors.find(graph.blockAt(input.labels[index]))]);
    }
    Vector<Save, 20> saves;
    for (auto& save : proc.frame().calleeSaveRegisterAtOffsetList())
        saves.append({ save.reg().index(), static_cast<int32_t>(save.offset()) });
    uint32_t endOfFrameSetup = input.followsWindows && proc.frame().hasFrame() ? link.offsetOf(proc.frameRanges().front().begin) : 0;

    Output output {
        code.data(), references.span().data(), offsetsOfLabels.span().data(), saves.span().data(),
        static_cast<uint32_t>(size), static_cast<uint32_t>(alignment), static_cast<uint32_t>(references.size()), static_cast<uint32_t>(saves.size()), endOfFrameSetup
    };
    input.take(input.context, &output);
}

} } } // namespace JSC::AOT::C

#endif // ENABLE(AOT)
