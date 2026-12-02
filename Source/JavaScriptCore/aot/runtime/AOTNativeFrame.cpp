/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTNativeFrame.h"

#if ENABLE(AOT)

#include <algorithm>
#include <wtf/UnalignedAccess.h>

#if OS(WINDOWS) && CPU(X86_64)
#include <mutex>
#include <windows.h>

extern "C" IMAGE_DOS_HEADER __ImageBase;
#endif

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC { namespace AOT {

#if OS(WINDOWS) && CPU(X86_64)
static UnwindTable unwindTableOfModule(const void* handle)
{
    static_assert(sizeof(UnwindTable::Function) == sizeof(RUNTIME_FUNCTION));
    static_assert(sizeof(UnwindTable::Section) == sizeof(IMAGE_SECTION_HEADER) && UnwindTable::Section::isReadable == IMAGE_SCN_MEM_READ);
    if (!handle)
        return { };
    auto* module = static_cast<const uint8_t*>(handle);
    auto* headers = reinterpret_cast<const IMAGE_NT_HEADERS64*>(module + static_cast<const IMAGE_DOS_HEADER*>(handle)->e_lfanew);
    auto& directory = headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
    return {
        { module, headers->OptionalHeader.SizeOfImage },
        { reinterpret_cast<const UnwindTable::Section*>(IMAGE_FIRST_SECTION(headers)), headers->FileHeader.NumberOfSections },
        { reinterpret_cast<const UnwindTable::Function*>(module + directory.VirtualAddress), directory.Size / sizeof(RUNTIME_FUNCTION) },
    };
}

std::span<const UnwindTable> unwindTablesOfProcess()
{
    static std::array<UnwindTable, 4> tables;
    static std::once_flag onceFlag;
    std::call_once(onceFlag, [] {
        tables = {
            unwindTableOfModule(&__ImageBase),
            unwindTableOfModule(GetModuleHandleW(L"ntdll.dll")),
            unwindTableOfModule(GetModuleHandleW(L"kernelbase.dll")),
            unwindTableOfModule(GetModuleHandleW(L"kernel32.dll")),
        };
    });
    return tables;
}
#else
std::span<const UnwindTable> unwindTablesOfProcess()
{
    return { };
}
#endif

bool UnwindTable::canRead(uint32_t offset, size_t size) const
{
    auto next = std::ranges::upper_bound(sections, offset, { }, &Section::begin);
    if (next == sections.begin())
        return false;
    const Section& section = *std::prev(next);
    return (section.characteristics & Section::isReadable) && offset - section.begin + size <= section.size;
}

auto UnwindTable::findFunction(const void* pc) const -> const Function*
{
    uintptr_t offset = std::bit_cast<uintptr_t>(pc) - std::bit_cast<uintptr_t>(module.data());
    auto next = std::ranges::upper_bound(functions, offset, { }, &Function::begin);
    if (next == functions.begin())
        return nullptr;
    const Function& function = *std::prev(next);
    return offset < function.end && canRead(function.begin, function.end - function.begin) ? &function : nullptr;
}

namespace {

struct UnwindInfo {
    static constexpr uint8_t rbp = 5;

    enum class Operation : uint8_t {
        Push,
        AllocateMany,
        AllocateFew,
        SetFrameRegister,
        Save,
        SaveFar,
        Epilogue,
        Spare,
        SaveVector,
        SaveVectorFar,
        Interrupt,
    };
    struct Code {
        Operation operation() const { return static_cast<Operation>(operationAndOperand & 15); }
        unsigned operand() const { return operationAndOperand >> 4; }

        uint8_t endOfInstruction;
        uint8_t operationAndOperand;
    };

    unsigned version() const { return versionAndFlags & 7; }
    bool hasHandler() const { return versionAndFlags & 3 << 3; }
    bool continuesOtherFunction() const { return versionAndFlags & 4 << 3; }
    unsigned frameRegister() const { return frameRegisterAndOffset & 15; }
    unsigned frameOffset() const { return (frameRegisterAndOffset >> 4) * 16; }
    std::span<const Code> codes() const { return { reinterpret_cast<const Code*>(this + 1), numberOfCodes }; }
    size_t offsetOfOtherFunction() const { return sizeof(UnwindInfo) + (numberOfCodes + numberOfCodes % 2) * sizeof(Code); }

    uint8_t versionAndFlags;
    uint8_t sizeOfPrologue;
    uint8_t numberOfCodes;
    uint8_t frameRegisterAndOffset;
};

} // namespace

static constexpr unsigned maxPartsOfNativeFunction = 32;

struct PartOfNativeFunction {
    const UnwindTable::Function* function;
    const UnwindInfo* info;
};

static std::optional<PartOfNativeFunction> findPartNamedBy(const UnwindTable& table, const UnwindTable::Function* function)
{
    constexpr uint32_t isIndirect = 1;
    if (function->unwindInfo & isIndirect) {
        if (!table.canRead(function->unwindInfo - isIndirect, sizeof(*function)))
            return std::nullopt;
        function = reinterpret_cast<const UnwindTable::Function*>(table.module.data() + function->unwindInfo - isIndirect);
    }
    auto* info = reinterpret_cast<const UnwindInfo*>(table.module.data() + function->unwindInfo);
    if (!table.canRead(function->unwindInfo, sizeof(*info)) || !table.canRead(function->unwindInfo, info->continuesOtherFunction() ? info->offsetOfOtherFunction() + sizeof(*function) : sizeof(*info) + info->codes().size_bytes()))
        return std::nullopt;
    return PartOfNativeFunction { function, info };
}

static std::optional<PartOfNativeFunction> findPartContinuedBy(const UnwindTable& table, const PartOfNativeFunction& part)
{
    return findPartNamedBy(table, reinterpret_cast<const UnwindTable::Function*>(reinterpret_cast<const uint8_t*>(part.info) + part.info->offsetOfOtherFunction()));
}

static std::optional<uint32_t> findBeginOfFirstPart(const UnwindTable& table, const UnwindTable::Function* function)
{
    std::optional<PartOfNativeFunction> part = function ? findPartNamedBy(table, function) : std::nullopt;
    for (unsigned count = 0; count < maxPartsOfNativeFunction && part && part->info->continuesOtherFunction(); ++count)
        part = findPartContinuedBy(table, *part);
    return part ? std::optional { part->function->begin } : std::nullopt;
}

static unsigned sizeOfPopAt(const uint8_t* code)
{
    bool hasPrefix = *code >> 4 == 0x4;
    return code[hasPrefix] >> 3 == 0x58 >> 3 ? 1 + hasPrefix : 0;
}

static bool isAtPopOfFramePointer(const uint8_t* code)
{
    bool hasPrefix = sizeOfPopAt(code) == 2;
    return code[hasPrefix] == 0x58 + UnwindInfo::rbp && !(hasPrefix && (*code & 1));
}

static bool isAtOpcode(const uint8_t* code, uint8_t first, uint8_t second, uint8_t third)
{
    return code[0] == first && code[1] == second && code[2] == third;
}

static bool leavesNativeFunction(const UnwindTable& table, const UnwindTable::Function* function, const uint8_t* code, uintptr_t distanceFromCopy)
{
    if (isAtOpcode(code, 0xc5, 0xf8, 0x77)) // vzeroupper
        code += 3;
    code += *code == 0xf2 || *code == 0xf3;
    if (*code == 0xc3 || *code == 0xc2)
        return true;
    if (*code == 0xe9 || *code == 0xeb) {
        uintptr_t target = std::bit_cast<uintptr_t>(code) + distanceFromCopy + (*code == 0xe9 ? 5 + static_cast<intptr_t>(WTF::unalignedLoad<int32_t>(code + 1)) : 2 + static_cast<int8_t>(code[1]));
        std::optional<uint32_t> begin = findBeginOfFirstPart(table, function);
        return target - std::bit_cast<uintptr_t>(table.module.data()) == begin || findBeginOfFirstPart(table, table.findFunction(std::bit_cast<const void*>(target))) != begin;
    }
    // A jump through a table has no such prefix.
    bool isWide = *code >> 3 == 0x48 >> 3;
    code += isWide;
    return *code == 0xff && (isWide ? (code[1] >> 3 & 7) == 4 : code[1] == 0x25);
}

SUPPRESS_ASAN std::optional<NativeFrame> findCallerOfNativeFrame(const UnwindTable& table, const NativeFrame& frame, const SuspendedThreadStack& stack)
{
    auto* pc = static_cast<const uint8_t*>(frame.pc);
    uintptr_t stackPointer = std::bit_cast<uintptr_t>(frame.stackPointer);
    uintptr_t framePointer = std::bit_cast<uintptr_t>(frame.framePointer);
    bool hasLeftStack = false;
    auto load = [&](uintptr_t address) SUPPRESS_ASAN -> uintptr_t {
        hasLeftStack |= address < std::bit_cast<uintptr_t>(frame.stackPointer) || !stack.contains(std::bit_cast<const void*>(address));
        return hasLeftStack ? 0 : *std::bit_cast<const uintptr_t*>(address);
    };
    auto pop = [&](bool popsFramePointer) {
        if (popsFramePointer)
            framePointer = load(stackPointer);
        stackPointer += sizeof(void*);
    };
    std::optional<uintptr_t> machineFrame;
    auto caller = [&]() -> std::optional<NativeFrame> {
        constexpr size_t offsetOfStackPointer = 24;
        uintptr_t returnAddress = load(machineFrame.value_or(stackPointer));
        uintptr_t stackPointerOfCaller = machineFrame ? load(*machineFrame + offsetOfStackPointer) : stackPointer + sizeof(void*);
        if (hasLeftStack || stackPointerOfCaller <= std::bit_cast<uintptr_t>(frame.stackPointer))
            return std::nullopt;
        return NativeFrame { std::bit_cast<const void*>(returnAddress), std::bit_cast<const void*>(stackPointerOfCaller), std::bit_cast<const void*>(framePointer), !!machineFrame };
    };

    const UnwindTable::Function* entry = table.findFunction(pc);
    // Only a leaf has none.
    if (!entry)
        return frame.wasInterrupted ? caller() : std::nullopt;

    std::array<uint8_t, 64> epilogue { };
    std::copy_n(pc, std::min<size_t>(48, table.module.data() + entry->end - pc), epilogue.begin());
    bool addsByteToStackPointer = isAtOpcode(epilogue.data(), 0x48, 0x83, 0xc4);
    bool addsToStackPointer = addsByteToStackPointer || isAtOpcode(epilogue.data(), 0x48, 0x81, 0xc4);
    const uint8_t* pops = epilogue.data() + (addsByteToStackPointer ? 4 : addsToStackPointer ? 7 : 0);
    const uint8_t* behindPops = pops;
    while (unsigned size = sizeOfPopAt(behindPops))
        behindPops += size;
    if (leavesNativeFunction(table, entry, behindPops, std::bit_cast<uintptr_t>(pc) - std::bit_cast<uintptr_t>(epilogue.data()))) {
        if (addsToStackPointer)
            stackPointer += addsByteToStackPointer ? static_cast<int8_t>(epilogue[3]) : WTF::unalignedLoad<int32_t>(&epilogue[3]);
        for (const uint8_t* code = pops; code < behindPops; code += sizeOfPopAt(code))
            pop(isAtPopOfFramePointer(code));
        return caller();
    }

    std::optional<PartOfNativeFunction> part = findPartNamedBy(table, entry);
    uintptr_t startOfFrame = stackPointer;
    for (unsigned count = 0; count < maxPartsOfNativeFunction && part; ++count, part = findPartContinuedBy(table, *part)) {
        const UnwindInfo& info = *part->info;
        // Assembly code may leave it all to its handler.
        if (!info.version() || info.version() > 2 || (info.frameRegister() && info.frameRegister() != UnwindInfo::rbp) || (info.hasHandler() && !info.numberOfCodes))
            return std::nullopt;
        uint32_t offset = pc - table.module.data() - part->function->begin;
        for (std::span codes = info.codes(); !codes.empty();) {
            UnwindInfo::Code code = codes.front();
            bool hasRun = offset >= code.endOfInstruction;
            size_t size = 1;
            auto wideOperand = [&]<typename Type>(Type scale) -> uintptr_t {
                size += sizeof(Type) / sizeof(UnwindInfo::Code);
                return size > codes.size() ? 0 : WTF::unalignedLoad<Type>(codes.data() + 1) * static_cast<uintptr_t>(scale);
            };
            switch (code.operation()) {
            case UnwindInfo::Operation::Push:
                if (hasRun)
                    pop(code.operand() == UnwindInfo::rbp);
                break;
            case UnwindInfo::Operation::AllocateMany:
                stackPointer += hasRun * (code.operand() ? wideOperand(uint32_t { 1 }) : wideOperand(uint16_t { 8 }));
                break;
            case UnwindInfo::Operation::AllocateFew:
                stackPointer += hasRun * (code.operand() + 1) * 8;
                break;
            case UnwindInfo::Operation::SetFrameRegister:
                if (hasRun)
                    startOfFrame = stackPointer = framePointer - info.frameOffset();
                break;
            case UnwindInfo::Operation::Save:
            case UnwindInfo::Operation::SaveFar:
                if (uintptr_t slot = code.operation() == UnwindInfo::Operation::Save ? wideOperand(uint16_t { 8 }) : wideOperand(uint32_t { 1 }); hasRun && code.operand() == UnwindInfo::rbp)
                    framePointer = load(startOfFrame + slot);
                break;
            case UnwindInfo::Operation::Epilogue:
            case UnwindInfo::Operation::SaveVector:
                size = 2;
                break;
            case UnwindInfo::Operation::Spare:
            case UnwindInfo::Operation::SaveVectorFar:
                size = 3;
                break;
            case UnwindInfo::Operation::Interrupt:
                if (hasRun)
                    machineFrame = stackPointer + code.operand() * sizeof(void*);
                break;
            default:
                return std::nullopt;
            }
            if (size > codes.size())
                return std::nullopt;
            codes = codes.subspan(size);
        }
        if (!info.continuesOtherFunction())
            return caller();
    }
    return std::nullopt;
}

} } // namespace JSC::AOT

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END

#endif // ENABLE(AOT)
