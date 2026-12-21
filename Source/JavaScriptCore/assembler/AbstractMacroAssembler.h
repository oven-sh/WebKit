/*
 * Copyright (C) 2008-2023 Apple Inc. All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. ``AS IS'' AND ANY
 * EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL APPLE INC. OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
 * OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE. 
 */

#pragma once

#include "AbortReason.h"
#include "AssemblerBuffer.h"
#include "AssemblerCommon.h"
#include "AssemblerPolicy.h"
#include "AssemblyComments.h"
#include "CPU.h"
#include "CodeLocation.h"
#include "JSCJSValue.h"
#include "JSCPtrTag.h"
#include "MachineRegisters.h"
#include "MacroAssemblerCodeRef.h"
#include "MacroAssemblerHelpers.h"
#include "Options.h"
#include "RelocationKind.h"
#include "TargetCPU.h"
#include <span>
#include <wtf/MathExtras.h>
#include <wtf/Noncopyable.h>
#include <wtf/Platform.h>
#include <wtf/SetForScope.h>
#include <wtf/SharedTask.h>
#include <wtf/StringPrintStream.h>
#include <wtf/TZoneMalloc.h>
#include <wtf/UnalignedAccess.h>
#include <wtf/Vector.h>
#include <wtf/WeakRandom.h>

#if CPU(ARM64)
#include "ARM64Assembler.h"
#elif CPU(RISCV64)
#include "RISCV64Assembler.h"
#endif

namespace JSC {

#if ENABLE(ASSEMBLER)

class AllowMacroScratchRegisterUsage;
class AllowMacroScratchRegisterUsageIf;
class LinkBuffer;
class Watchpoint;

template<typename T> class DisallowMacroScratchRegisterUsage;

namespace DFG {
struct OSRExit;
}

#define JIT_COMMENT(jit, ...) do { if (Options::needDisassemblySupport()) [[unlikely]] { (jit).comment(__VA_ARGS__); } else { (void) jit; } } while (0)

enum class ImmediateProvenance : uint8_t { Integer, Pointer };

struct WideImmediate {
    uint32_t offset;
    ImmediateProvenance provenance;
    uint64_t value;

    friend bool operator==(const WideImmediate&, const WideImmediate&) = default;
};

// offset is the final offset of the linked label, which is not the first byte of the instruction on every CPU.
struct ExternalLink {
    uint32_t offset;
    uintptr_t target;
};

template<class AssemblerType> class AbstractMacroAssembler;

// What stands in for a macro assembler and hands each request on to one.
template<typename T> concept MacroAssemblerFront = requires { typename T::IsMacroAssemblerFront; };

// What code that is compiled once hands to a generator of code. The generator names the class that it works with.
class CCallHelpersOfEitherCPU {
public:
    CCallHelpersOfEitherCPU(CCallHelpersOfThisCPU& jit)
        : m_jit(&jit)
    {
    }

    CCallHelpersOfEitherCPU(CCallHelpersOfOtherCPU& jit)
        : m_jit(&jit)
#if ASSERT_ENABLED
        , m_isOfOtherCPU(true)
#endif
    {
    }

    operator CCallHelpersOfThisCPU&() const
    {
        ASSERT(!m_isOfOtherCPU);
        return *static_cast<CCallHelpersOfThisCPU*>(m_jit);
    }

    operator CCallHelpersOfOtherCPU&() const
    {
        ASSERT(m_isOfOtherCPU);
        return *static_cast<CCallHelpersOfOtherCPU*>(m_jit);
    }

    template<MacroAssemblerFront Front> operator Front&() const { return Front::inFrontOf(m_jit); }

    // MacroAssemblerX86_64 or MacroAssemblerARM64, with which a CCallHelpers begins.
    template<typename T> T& asMacroAssembler() const
    {
        ASSERT(m_isOfOtherCPU != T::Assembler::isOfThisCPU);
        return *static_cast<T*>(m_jit);
    }

private:
    void* m_jit;
#if ASSERT_ENABLED
    bool m_isOfOtherCPU { false };
#endif
};

// These types are the same whichever processor the code is for.
class MacroAssemblerOperands {
public:
    template<PtrTag tag> using CodeRef = MacroAssemblerCodeRef<tag>;

    class Jump;

#if CPU(RISCV64)
    using RegisterID = RISCV64Registers::RegisterID;
    using FPRegisterID = RISCV64Registers::FPRegisterID;
#else
    using RegisterID = MachineRegisters::RegisterID;
    using FPRegisterID = MachineRegisters::FPRegisterID;
#endif

    enum StatusCondition {
        Success,
        Failure
    };
    
    static StatusCondition invert(StatusCondition condition)
    {
        switch (condition) {
        case Success:
            return Failure;
        case Failure:
            return Success;
        }
        RELEASE_ASSERT_NOT_REACHED();
        return Success;
    }

#if CPU(X86_64) || CPU(ARM64)
    // The numbers are those that the processor we run on has in its instructions. The macro assembler of the other one translates them.
#if CPU(X86_64)
#define JSC_CONDITION(onX86_64, onARM64) onX86_64
#else
#define JSC_CONDITION(onX86_64, onARM64) onARM64
#endif
    enum RelationalCondition {
        Equal = JSC_CONDITION(4, 0),
        NotEqual = JSC_CONDITION(5, 1),
        Above = JSC_CONDITION(7, 8),
        AboveOrEqual = JSC_CONDITION(3, 2),
        Below = JSC_CONDITION(2, 3),
        BelowOrEqual = JSC_CONDITION(6, 9),
        GreaterThan = JSC_CONDITION(15, 12),
        GreaterThanOrEqual = JSC_CONDITION(13, 10),
        LessThan = JSC_CONDITION(12, 11),
        LessThanOrEqual = JSC_CONDITION(14, 13),
    };

    enum ResultCondition {
        Carry = JSC_CONDITION(2, 2),
        Overflow = JSC_CONDITION(0, 6),
        Signed = JSC_CONDITION(8, 4),
        PositiveOrZero = JSC_CONDITION(9, 5),
        Zero = JSC_CONDITION(4, 0),
        NonZero = JSC_CONDITION(5, 1),
    };

    // FIXME: it would be neat to rename this to FloatingPointCondition in every assembler.
    enum DoubleCondition {
        // These conditions will only evaluate to true if the comparison is ordered - i.e. neither operand is NaN.
        DoubleEqualAndOrdered = JSC_CONDITION(0x24, 0),
        DoubleNotEqualAndOrdered = JSC_CONDITION(0x05, 7),
        DoubleGreaterThanAndOrdered = JSC_CONDITION(0x07, 12),
        DoubleGreaterThanOrEqualAndOrdered = JSC_CONDITION(0x03, 10),
        DoubleLessThanAndOrdered = JSC_CONDITION(0x17, 3),
        DoubleLessThanOrEqualAndOrdered = JSC_CONDITION(0x13, 9),
        // If either operand is NaN, these conditions always evaluate to true.
        DoubleEqualOrUnordered = JSC_CONDITION(0x04, 6),
        DoubleNotEqualOrUnordered = JSC_CONDITION(0x25, 1),
        DoubleGreaterThanOrUnordered = JSC_CONDITION(0x12, 8),
        DoubleGreaterThanOrEqualOrUnordered = JSC_CONDITION(0x16, 2),
        DoubleLessThanOrUnordered = JSC_CONDITION(0x02, 11),
        DoubleLessThanOrEqualOrUnordered = JSC_CONDITION(0x06, 13),
    };

#undef JSC_CONDITION

    // Invert a relational condition, e.g. == becomes !=, < becomes >=, etc.
    static RelationalCondition invert(RelationalCondition cond)
    {
        return static_cast<RelationalCondition>(cond ^ 1);
    }
#elif CPU(RISCV64)
    enum RelationalCondition {
        Equal = RISCV64Assembler::ConditionEQ,
        NotEqual = RISCV64Assembler::ConditionNE,
        Above = RISCV64Assembler::ConditionGTU,
        AboveOrEqual = RISCV64Assembler::ConditionGEU,
        Below = RISCV64Assembler::ConditionLTU,
        BelowOrEqual = RISCV64Assembler::ConditionLEU,
        GreaterThan = RISCV64Assembler::ConditionGT,
        GreaterThanOrEqual = RISCV64Assembler::ConditionGE,
        LessThan = RISCV64Assembler::ConditionLT,
        LessThanOrEqual = RISCV64Assembler::ConditionLE,
    };

    static constexpr RelationalCondition invert(RelationalCondition cond)
    {
        return static_cast<RelationalCondition>(RISCV64Assembler::invert(static_cast<RISCV64Assembler::Condition>(cond)));
    }

    enum ResultCondition {
        Carry, // <- not implemented
        Overflow,
        Signed,
        PositiveOrZero,
        Zero,
        NonZero,
    };

    enum DoubleCondition {
        DoubleEqualAndOrdered,
        DoubleNotEqualAndOrdered,
        DoubleGreaterThanAndOrdered,
        DoubleGreaterThanOrEqualAndOrdered,
        DoubleLessThanAndOrdered,
        DoubleLessThanOrEqualAndOrdered,
        DoubleEqualOrUnordered,
        DoubleNotEqualOrUnordered,
        DoubleGreaterThanOrUnordered,
        DoubleGreaterThanOrEqualOrUnordered,
        DoubleLessThanOrUnordered,
        DoubleLessThanOrEqualOrUnordered,
    };
#endif

    enum BranchTruncateType { BranchIfTruncateFailed, BranchIfTruncateSuccessful };

    static DoubleCondition invert(DoubleCondition cond)
    {
        switch (cond) {
        case DoubleEqualAndOrdered:
            return DoubleNotEqualOrUnordered;
        case DoubleNotEqualAndOrdered:
            return DoubleEqualOrUnordered;
        case DoubleGreaterThanAndOrdered:
            return DoubleLessThanOrEqualOrUnordered;
        case DoubleGreaterThanOrEqualAndOrdered:
            return DoubleLessThanOrUnordered;
        case DoubleLessThanAndOrdered:
            return DoubleGreaterThanOrEqualOrUnordered;
        case DoubleLessThanOrEqualAndOrdered:
            return DoubleGreaterThanOrUnordered;
        case DoubleEqualOrUnordered:
            return DoubleNotEqualAndOrdered;
        case DoubleNotEqualOrUnordered:
            return DoubleEqualAndOrdered;
        case DoubleGreaterThanOrUnordered:
            return DoubleLessThanOrEqualAndOrdered;
        case DoubleGreaterThanOrEqualOrUnordered:
            return DoubleLessThanAndOrdered;
        case DoubleLessThanOrUnordered:
            return DoubleGreaterThanOrEqualAndOrdered;
        case DoubleLessThanOrEqualOrUnordered:
            return DoubleGreaterThanAndOrdered;
        }
        RELEASE_ASSERT_NOT_REACHED();
        return DoubleEqualAndOrdered; // make compiler happy
    }

    static bool isInvertible(ResultCondition cond)
    {
        switch (cond) {
        case Zero:
        case NonZero:
        case Signed:
        case PositiveOrZero:
            return true;
        default:
            return false;
        }
    }

    static ResultCondition invert(ResultCondition cond)
    {
        switch (cond) {
        case Zero:
            return NonZero;
        case NonZero:
            return Zero;
        case Signed:
            return PositiveOrZero;
        case PositiveOrZero:
            return Signed;
        default:
            RELEASE_ASSERT_NOT_REACHED();
            return Zero; // Make compiler happy for release builds.
        }
    }

    static RelationalCondition flip(RelationalCondition cond)
    {
        switch (cond) {
        case Equal:
        case NotEqual:
            return cond;
        case Above:
            return Below;
        case AboveOrEqual:
            return BelowOrEqual;
        case Below:
            return Above;
        case BelowOrEqual:
            return AboveOrEqual;
        case GreaterThan:
            return LessThan;
        case GreaterThanOrEqual:
            return LessThanOrEqual;
        case LessThan:
            return GreaterThan;
        case LessThanOrEqual:
            return GreaterThanOrEqual;
        }

        RELEASE_ASSERT_NOT_REACHED();
        return Equal;
    }

    static bool isSigned(RelationalCondition cond)
    {
        return MacroAssemblerHelpers::isSigned<MacroAssemblerOperands>(cond);
    }

    static bool isUnsigned(RelationalCondition cond)
    {
        return MacroAssemblerHelpers::isUnsigned<MacroAssemblerOperands>(cond);
    }

    static bool isSigned(ResultCondition cond)
    {
        return MacroAssemblerHelpers::isSigned<MacroAssemblerOperands>(cond);
    }

    static bool isUnsigned(ResultCondition cond)
    {
        return MacroAssemblerHelpers::isUnsigned<MacroAssemblerOperands>(cond);
    }

    // Commute a relational condition, returns a new condition that will produce
    // the same results given the same inputs but with their positions exchanged.
    static RelationalCondition commute(RelationalCondition condition)
    {
        switch (condition) {
        case Above:
            return Below;
        case AboveOrEqual:
            return BelowOrEqual;
        case Below:
            return Above;
        case BelowOrEqual:
            return AboveOrEqual;
        case GreaterThan:
            return LessThan;
        case GreaterThanOrEqual:
            return LessThanOrEqual;
        case LessThan:
            return GreaterThan;
        case LessThanOrEqual:
            return GreaterThanOrEqual;
        default:
            break;
        }

        ASSERT(condition == Equal || condition == NotEqual);
        return condition;
    }

    // Section 1: MacroAssembler operand types
    //
    // The following types are used as operands to MacroAssembler operations,
    // describing immediate  and memory operands to the instructions to be planted.

    enum Scale {
        TimesOne,
        TimesTwo,
        TimesFour,
        TimesEight,
        ScalePtr = isAddress64Bit() ? TimesEight : TimesFour,
        ScaleRegWord = TimesEight,
    };

    enum class Extend : uint8_t {
        ZExt32,
        SExt32,
        None
    };

    struct BaseIndex;
    
    static RegisterID withSwappedRegister(RegisterID original, RegisterID left, RegisterID right)
    {
        if (original == left)
            return right;
        if (original == right)
            return left;
        return original;
    }
    
    // Address:
    //
    // Describes a simple base-offset address.
    struct Address {
        explicit constexpr Address(RegisterID base, int32_t offset = 0)
            : base(base)
            , offset(offset)
        {
        }
        
        Address withOffset(int32_t additionalOffset)
        {
            return Address(base, offset + additionalOffset);
        }
        
        Address withSwappedRegister(RegisterID left, RegisterID right)
        {
            return Address(MacroAssemblerOperands::withSwappedRegister(base, left, right), offset);
        }
        
        BaseIndex indexedBy(RegisterID index, Scale) const;
        
        friend bool operator==(const Address&, const Address&) = default;

        RegisterID base;
        int32_t offset;
    };

    struct ExtendedAddress {
        explicit ExtendedAddress(RegisterID base, intptr_t offset = 0)
            : base(base)
            , offset(offset)
        {
        }
        
        friend bool operator==(const ExtendedAddress&, const ExtendedAddress&) = default;

        RegisterID base;
        intptr_t offset;
    };

    // BaseIndex:
    //
    // Describes a complex addressing mode.
    struct BaseIndex {
        BaseIndex(RegisterID base, RegisterID index, Scale scale, int32_t offset = 0, Extend extend = Extend::None)
            : base(base)
            , index(index)
            , scale(scale)
            , offset(offset)
            , extend(extend)
        {
#if !JSC_KNOWS_ARM64
            ASSERT(extend == Extend::None);
#endif
        }
        
        BaseIndex withOffset(int32_t additionalOffset)
        {
            return BaseIndex(base, index, scale, offset + additionalOffset, extend);
        }

        BaseIndex withSwappedRegister(RegisterID left, RegisterID right)
        {
            return BaseIndex(MacroAssemblerOperands::withSwappedRegister(base, left, right), MacroAssemblerOperands::withSwappedRegister(index, left, right), scale, offset, extend);
        }

        friend bool operator==(const BaseIndex&, const BaseIndex&) = default;

        RegisterID base;
        RegisterID index;
        Scale scale;
        int32_t offset;
        Extend extend;
    };

    // PreIndexAddress:
    //
    // Describes an address with base address and pre-increment/decrement index.
    struct PreIndexAddress {
        PreIndexAddress(RegisterID base, int index)
            : base(base)
            , index(index)
        {
        }

        RegisterID base;
        int index;
    };

    // PostIndexAddress:
    //
    // Describes an address with base address and post-increment/decrement index.
    struct PostIndexAddress {
        PostIndexAddress(RegisterID base, int index)
            : base(base)
            , index(index)
        {
        }

        RegisterID base;
        int index;
    };

    // AbsoluteAddress:
    //
    // Describes an memory operand given by a pointer.  For regular load & store
    // operations an unwrapped void* will be used, rather than using this.
    struct AbsoluteAddress {
        explicit AbsoluteAddress(const void* ptr)
            : m_ptr(ptr)
        {
        }

        const void* m_ptr;
    };

    // TrustedImm:
    //
    // An empty super class of each of the TrustedImm types. This class is used for template overloads
    // on a TrustedImm type via std::is_base_of.
    struct TrustedImm { };

    // TrustedImmPtr:
    //
    // A pointer sized immediate operand to an instruction - this is wrapped
    // in a class requiring explicit construction in order to differentiate
    // from pointers used as absolute addresses to memory operations
    struct TrustedImmPtr : public TrustedImm {
        constexpr TrustedImmPtr() { }
        
        explicit constexpr TrustedImmPtr(const void* value)
            : m_value(value)
            , m_provenance(ImmediateProvenance::Pointer)
        {
        }

        template<typename ReturnType, typename... Arguments>
        explicit TrustedImmPtr(ReturnType(*value)(Arguments...))
            : m_value(reinterpret_cast<void*>(value))
            , m_provenance(ImmediateProvenance::Pointer)
        {
        }

#if OS(WINDOWS) && CPU(X86_64)
        template<typename ReturnType, typename... Arguments>
        explicit TrustedImmPtr(ReturnType(SYSV_ABI *value)(Arguments...))
            : m_value(reinterpret_cast<void*>(value))
            , m_provenance(ImmediateProvenance::Pointer)
        {
        }
#endif

        explicit constexpr TrustedImmPtr(std::nullptr_t)
        {
        }

        explicit constexpr TrustedImmPtr(size_t value)
            : m_value(reinterpret_cast<void*>(value))
        {
        }

        constexpr intptr_t asIntptr()
        {
            return reinterpret_cast<intptr_t>(m_value);
        }

        constexpr void* asPtr()
        {
            return const_cast<void*>(m_value);
        }

        const void* m_value { nullptr };
        ImmediateProvenance m_provenance { ImmediateProvenance::Integer };
    };

    struct ImmPtr : private TrustedImmPtr
    {
        explicit constexpr ImmPtr(const void* value)
            : TrustedImmPtr(value)
        {
        }

        constexpr TrustedImmPtr asTrustedImmPtr() { return *this; }
    };

    // TrustedImm32:
    //
    // A 32bit immediate operand to an instruction - this is wrapped in a
    // class requiring explicit construction in order to prevent RegisterIDs
    // (which are implemented as an enum) from accidentally being passed as
    // immediate values.
    struct TrustedImm32 : public TrustedImm {
        constexpr TrustedImm32() = default;
        
        explicit constexpr TrustedImm32(int32_t value)
            : m_value(value)
        {
        }

#if !CPU(X86_64) || JSC_KNOWS_ARM64
        explicit constexpr TrustedImm32(TrustedImmPtr ptr)
            : m_value(ptr.asIntptr())
        {
        }
#endif

        int32_t m_value { 0 };
    };


    struct Imm32 : private TrustedImm32 {
        explicit constexpr Imm32(int32_t value)
            : TrustedImm32(value)
        {
        }
#if !CPU(X86_64) || JSC_KNOWS_ARM64
        explicit constexpr Imm32(TrustedImmPtr ptr)
            : TrustedImm32(ptr)
        {
        }
#endif
        constexpr const TrustedImm32& asTrustedImm32() const { return *this; }

    };
    
    // TrustedImm64:
    //
    // A 64bit immediate operand to an instruction - this is wrapped in a
    // class requiring explicit construction in order to prevent RegisterIDs
    // (which are implemented as an enum) from accidentally being passed as
    // immediate values.
    struct TrustedImm64 : TrustedImm {
        constexpr TrustedImm64() { }
        
        explicit constexpr TrustedImm64(int64_t value)
            : m_value(value)
        {
        }

#if CPU(X86_64) || CPU(ARM64) || CPU(RISCV64)
        explicit constexpr TrustedImm64(TrustedImmPtr ptr)
            : m_value(ptr.asIntptr())
            , m_provenance(ptr.m_provenance)
        {
        }
#endif

        int64_t m_value;
        ImmediateProvenance m_provenance { ImmediateProvenance::Integer };
    };

    struct Imm64 : private TrustedImm64 {
        explicit constexpr Imm64(int64_t value)
            : TrustedImm64(value)
        {
        }
#if CPU(X86_64) || CPU(ARM64) || CPU(RISCV64)
        explicit constexpr Imm64(TrustedImmPtr ptr)
            : TrustedImm64(ptr)
        {
        }
#endif
        constexpr const TrustedImm64& asTrustedImm64() const { return *this; }
    };
    
    // Section 2: MacroAssembler code buffer handles
    //
    // The following types are used to reference items in the code buffer
    // during JIT code generation.  For example, the type Jump is used to
    // track the location of a jump instruction so that it may later be
    // linked to a label marking its destination.


    // Label:
    //
    // A Label records a point in the generated instruction stream, typically such that
    // it may be used as a destination for a jump.
    class Label {
        template<class> friend class AbstractMacroAssembler;
        friend class MacroAssemblerOperands;
        friend struct DFG::OSRExit;
        friend class Jump;
        template<PtrTag> friend class MacroAssemblerCodeRef;
        JSC_FRIEND_CLASS_OF_EITHER_CPU(LinkBuffer);
        friend class Watchpoint;

    public:
        Label() = default;

        template<class AssemblerType>
        Label(AbstractMacroAssembler<AssemblerType>& masm)
            : Label(&masm)
        { }

        template<class AssemblerType>
        Label(AbstractMacroAssembler<AssemblerType>* masm)
            : m_label(masm->m_assembler.label())
        {
            masm->invalidateAllTempRegisters();
            ++masm->m_boundLabelCount;
        }

        template<MacroAssemblerFront Front> Label(Front& front) : Label(front.label()) { }
        template<MacroAssemblerFront Front> Label(Front* front) : Label(front->label()) { }

        friend bool operator==(const Label&, const Label&) = default;

        bool isSet() const { return m_label.isSet(); }
    private:
        AssemblerLabel m_label;
    };
    
    // ConvertibleLoadLabel:
    //
    // A ConvertibleLoadLabel records a loadPtr instruction that can be patched to an addPtr
    // so that:
    //
    // loadPtr(Address(a, i), b)
    //
    // becomes:
    //
    // addPtr(TrustedImmPtr(i), a, b)
    class ConvertibleLoadLabel {
        template<class> friend class AbstractMacroAssembler;
        friend class MacroAssemblerOperands;
        JSC_FRIEND_CLASS_OF_EITHER_CPU(LinkBuffer);
        
    public:
        ConvertibleLoadLabel()
        {
        }
        
        template<class AssemblerType>
        ConvertibleLoadLabel(AbstractMacroAssembler<AssemblerType>* masm)
            : m_label(masm->m_assembler.labelIgnoringWatchpoints())
        {
        }
        
        bool isSet() const { return m_label.isSet(); }
    private:
        AssemblerLabel m_label;
    };

    // DataLabelPtr:
    //
    // A DataLabelPtr is used to refer to a location in the code containing a pointer to be
    // patched after the code has been generated.
    class DataLabelPtr {
        template<class> friend class AbstractMacroAssembler;
        friend class MacroAssemblerOperands;
        JSC_FRIEND_CLASS_OF_EITHER_CPU(LinkBuffer);
    public:
        DataLabelPtr()
        {
        }

        template<class AssemblerType>
        DataLabelPtr(AbstractMacroAssembler<AssemblerType>* masm)
            : m_label(masm->m_assembler.label())
        {
        }

        bool isSet() const { return m_label.isSet(); }
        
    private:
        AssemblerLabel m_label;
    };

    // DataLabel32:
    //
    // A DataLabel32 is used to refer to a location in the code containing a 32-bit constant to be
    // patched after the code has been generated.
    class DataLabel32 {
        template<class> friend class AbstractMacroAssembler;
        friend class MacroAssemblerOperands;
        JSC_FRIEND_CLASS_OF_EITHER_CPU(LinkBuffer);
    public:
        DataLabel32()
        {
        }

        template<class AssemblerType>
        DataLabel32(AbstractMacroAssembler<AssemblerType>* masm)
            : m_label(masm->m_assembler.label())
        {
        }

        AssemblerLabel label() const { return m_label; }

    private:
        AssemblerLabel m_label;
    };

    // DataLabelCompact:
    //
    // A DataLabelCompact is used to refer to a location in the code containing a
    // compact immediate to be patched after the code has been generated.
    class DataLabelCompact {
        template<class> friend class AbstractMacroAssembler;
        friend class MacroAssemblerOperands;
        JSC_FRIEND_CLASS_OF_EITHER_CPU(LinkBuffer);
    public:
        DataLabelCompact()
        {
        }
        
        template<class AssemblerType>
        DataLabelCompact(AbstractMacroAssembler<AssemblerType>* masm)
            : m_label(masm->m_assembler.label())
        {
        }

        DataLabelCompact(const AssemblerLabel& label)
            : m_label(label)
        {
        }

        AssemblerLabel label() const { return m_label; }

    private:
        AssemblerLabel m_label;
    };

    // Call:
    //
    // A Call object is a reference to a call instruction that has been planted
    // into the code buffer - it is typically used to link the call, setting the
    // relative offset such that when executed it will call to the desired
    // destination.
    class Call {
        template<class> friend class AbstractMacroAssembler;
        friend class MacroAssemblerOperands;

    public:
        enum Flags {
            None = 0x0,
            Linkable = 0x1,
            Near = 0x2,
            Tail = 0x4,
            LinkableNear = Linkable | Near,
            LinkableNearTail = Linkable | Near | Tail,
        };

        Call()
            : m_flags(None)
        {
        }
        
        Call(const AssemblerLabel& jmp, Flags flags)
            : m_label(jmp)
            , m_flags(flags)
        {
        }

        bool isFlagSet(Flags flag) const
        {
            return m_flags & flag;
        }

        static Call fromTailJump(Jump jump)
        {
            return Call(jump.m_label, Linkable);
        }

        template<PtrTag tag, class AssemblerType>
        void linkThunk(CodeLocationLabel<tag> label, AbstractMacroAssembler<AssemblerType>* masm) const
        {
            ASSERT(isFlagSet(Near));
            ASSERT(isFlagSet(Linkable));
            if constexpr (AssemblerType::linksJumpsByType) {
                if (isFlagSet(Tail))
                    masm->m_assembler.linkJumpThunk(m_label, label.dataLocation(), AssemblerType::JumpNoCondition, AssemblerType::ConditionInvalid);
                else
                    masm->m_assembler.linkNearCallThunk(m_label, label.dataLocation());
            } else {
                Call target = *this;
                masm->addLinkTask([=](auto& linkBuffer) {
                    linkBuffer.link(target, label);
                });
            }
        }

        AssemblerLabel m_label;
    private:
        Flags m_flags;
    };

    // Jump:
    //
    // A jump object is a reference to a jump instruction that has been planted
    // into the code buffer - it is typically used to link the jump, setting the
    // relative offset such that when executed it will jump to the desired
    // destination.
    class Jump {
        template<class> friend class AbstractMacroAssembler;
        friend class MacroAssemblerOperands;
        friend class Call;
        friend struct DFG::OSRExit;
        JSC_FRIEND_CLASS_OF_EITHER_CPU(LinkBuffer);
    public:
        Jump() = default;

#if CPU(ARM64)
        Jump(const AssemblerLabel& jmp, ARM64Assembler::JumpType type = ARM64Assembler::JumpNoCondition, ARM64Assembler::Condition condition = ARM64Assembler::ConditionInvalid)
            : m_label(jmp)
            , m_type(type)
            , m_condition(condition)
        {
        }

        Jump(const AssemblerLabel& jmp, ARM64Assembler::JumpType type, ARM64Assembler::Condition condition, bool is64Bit, ARM64Assembler::RegisterID compareRegister)
            : m_label(jmp)
            , m_type(type)
            , m_condition(condition)
            , m_is64Bit(is64Bit)
            , m_compareRegister(compareRegister)
        {
            ASSERT((type == ARM64Assembler::JumpCompareAndBranch) || (type == ARM64Assembler::JumpCompareAndBranchFixedSize));
        }

        Jump(const AssemblerLabel& jmp, ARM64Assembler::JumpType type, ARM64Assembler::Condition condition, unsigned bitNumber, ARM64Assembler::RegisterID compareRegister)
            : m_label(jmp)
            , m_bitNumber(bitNumber)
            , m_type(type)
            , m_condition(condition)
            , m_compareRegister(compareRegister)
        {
            ASSERT((type == ARM64Assembler::JumpTestBit) || (type == ARM64Assembler::JumpTestBitFixedSize));
        }

        template<typename AssemblerType> typename AssemblerType::EmittedJump asEmittedBy(const void*) const { return { m_bitNumber, m_type, m_condition, m_is64Bit, m_compareRegister }; }
#else
        Jump(const AssemblerLabel& jmp)
            : m_label(jmp)
        {
        }
#if JSC_KNOWS_ARM64
        // A jump is no larger than those of the processor we run on. The rest stands in the instruction.
        template<typename JumpType, typename... Rest> requires std::is_enum_v<JumpType>
        Jump(const AssemblerLabel& jmp, JumpType type, Rest...)
            : m_label(jmp)
        {
            RELEASE_ASSERT(canBeReadFromInstruction(type));
        }

        template<typename AssemblerType> typename AssemblerType::EmittedJump asEmittedBy(const void* code) const { return AssemblerType::jumpEmittedAt(code, m_label); }
#endif
#endif
        
        Label label() const
        {
            Label result;
            result.m_label = m_label;
            return result;
        }

        template<class AssemblerType>
        void link(AbstractMacroAssembler<AssemblerType>& masm) const { link(&masm); }
        template<class AssemblerType>
        void link(AbstractMacroAssembler<AssemblerType>* masm) const
        {
            masm->invalidateAllTempRegisters();
            ++masm->m_boundLabelCount;

#if ENABLE(DFG_REGISTER_ALLOCATION_VALIDATION)
            masm->checkRegisterAllocationAgainstBranchRange(m_label.offset(), masm->debugOffset());
#endif

            if constexpr (AssemblerType::linksJumpsByType) {
                typename AssemblerType::EmittedJump jump = asEmittedBy<AssemblerType>(masm->m_assembler.buffer().readOnlyData());
                if ((jump.type == AssemblerType::JumpCompareAndBranch) || (jump.type == AssemblerType::JumpCompareAndBranchFixedSize))
                    masm->m_assembler.linkJump(m_label, masm->m_assembler.label(), jump.type, jump.condition, jump.is64Bit, jump.compareRegister);
                else if ((jump.type == AssemblerType::JumpTestBit) || (jump.type == AssemblerType::JumpTestBitFixedSize))
                    masm->m_assembler.linkJump(m_label, masm->m_assembler.label(), jump.type, jump.condition, jump.bitNumber, jump.compareRegister);
                else
                    masm->m_assembler.linkJump(m_label, masm->m_assembler.label(), jump.type, jump.condition);
            } else
                masm->m_assembler.linkJump(m_label, masm->m_assembler.label());
        }

        template<class AssemblerType>
        void linkTo(const Label& label, AbstractMacroAssembler<AssemblerType>& masm) const { linkTo(label, &masm); }
        template<class AssemblerType>
        void linkTo(const Label& label, AbstractMacroAssembler<AssemblerType>* masm) const
        {
#if ENABLE(DFG_REGISTER_ALLOCATION_VALIDATION)
            masm->checkRegisterAllocationAgainstBranchRange(label.m_label.offset(), m_label.offset());
#endif

            if constexpr (AssemblerType::linksJumpsByType) {
                typename AssemblerType::EmittedJump jump = asEmittedBy<AssemblerType>(masm->m_assembler.buffer().readOnlyData());
                if ((jump.type == AssemblerType::JumpCompareAndBranch) || (jump.type == AssemblerType::JumpCompareAndBranchFixedSize))
                    masm->m_assembler.linkJump(m_label, label.m_label, jump.type, jump.condition, jump.is64Bit, jump.compareRegister);
                else if ((jump.type == AssemblerType::JumpTestBit) || (jump.type == AssemblerType::JumpTestBitFixedSize))
                    masm->m_assembler.linkJump(m_label, label.m_label, jump.type, jump.condition, jump.bitNumber, jump.compareRegister);
                else
                    masm->m_assembler.linkJump(m_label, label.m_label, jump.type, jump.condition);
            } else
                masm->m_assembler.linkJump(m_label, label.m_label);
        }

        template<PtrTag tag, class AssemblerType>
        void linkThunk(CodeLocationLabel<tag> label, AbstractMacroAssembler<AssemblerType>* masm) const
        {
            if constexpr (AssemblerType::linksJumpsByType) {
                typename AssemblerType::EmittedJump jump = asEmittedBy<AssemblerType>(masm->m_assembler.buffer().readOnlyData());
                if ((jump.type == AssemblerType::JumpCompareAndBranch) || (jump.type == AssemblerType::JumpCompareAndBranchFixedSize))
                    masm->m_assembler.linkJumpThunk(m_label, label.dataLocation(), jump.type, jump.condition, jump.is64Bit, jump.compareRegister);
                else if ((jump.type == AssemblerType::JumpTestBit) || (jump.type == AssemblerType::JumpTestBitFixedSize))
                    masm->m_assembler.linkJumpThunk(m_label, label.dataLocation(), jump.type, jump.condition, jump.bitNumber, jump.compareRegister);
                else
                    masm->m_assembler.linkJumpThunk(m_label, label.dataLocation(), jump.type, jump.condition);
            } else {
                Jump target = *this;
                masm->addLinkTask([=](auto& linkBuffer) {
                    linkBuffer.link(target, label);
                });
            }
        }

        template<MacroAssemblerFront Front> void link(Front& front) const { front.linkToHere(*this); }
        template<MacroAssemblerFront Front> void link(Front* front) const { front->linkToHere(*this); }
        template<MacroAssemblerFront Front> void linkTo(const Label& label, Front& front) const { front.linkToLabel(*this, label); }
        template<MacroAssemblerFront Front> void linkTo(const Label& label, Front* front) const { front->linkToLabel(*this, label); }

        bool isSet() const { return m_label.isSet(); }

    private:
        AssemblerLabel m_label;
#if CPU(ARM64)
        unsigned m_bitNumber { 0 };
        ARM64Assembler::JumpType m_type { ARM64Assembler::JumpNoCondition };
        ARM64Assembler::Condition m_condition { ARM64Assembler::ConditionInvalid };
        bool m_is64Bit { false };
        ARM64Assembler::RegisterID m_compareRegister { ARM64Registers::InvalidGPRReg };
#endif
    };

    struct PatchableJump {
        PatchableJump()
        {
        }

        explicit PatchableJump(const Jump& jump)
            : m_jump(jump)
        {
        }

        operator Jump&() { return m_jump; }

        template<PtrTag tag, class AssemblerType>
        void linkThunk(CodeLocationLabel<tag> label, AbstractMacroAssembler<AssemblerType>* masm) const
        {
            m_jump.linkThunk(label, masm);
        }

        Jump m_jump;
    };

    // JumpList:
    //
    // A JumpList is a set of Jump objects.
    // All jumps in the set will be linked to the same destination.
    class JumpList {
    public:
        using JumpVector = Vector<Jump, 2>;

        JumpList() = default;

        JumpList(const Jump& jump)
        {
            append(jump);
        }

        template<class AssemblerType>
        void link(AbstractMacroAssembler<AssemblerType>& masm) const { link(&masm); }
        template<class AssemblerType>
        void link(AbstractMacroAssembler<AssemblerType>* masm) const
        {
            size_t size = m_jumps.size();
            for (size_t i = 0; i < size; ++i)
                m_jumps[i].link(masm);
        }
        
        template<class AssemblerType>
        void linkTo(const Label& label, AbstractMacroAssembler<AssemblerType>* masm) const
        {
            for (auto& jump : m_jumps)
                jump.linkTo(label, masm);
        }

        template<PtrTag tag, class AssemblerType>
        void linkThunk(CodeLocationLabel<tag> label, AbstractMacroAssembler<AssemblerType>* masm) const
        {
            for (auto& jump : m_jumps)
                jump.linkThunk(label, masm);
        }
        
        template<MacroAssemblerFront Front> void link(Front& front) const { front.linkToHere(*this); }
        template<MacroAssemblerFront Front> void link(Front* front) const { front->linkToHere(*this); }
        template<MacroAssemblerFront Front> void linkTo(const Label& label, Front* front) const { front->linkToLabel(*this, label); }

        void append(const Jump& jump)
        {
            if (jump.isSet())
                m_jumps.append(jump);
        }
        
        void append(const JumpList& other)
        {
            m_jumps.appendVector(other.m_jumps);
        }

        bool empty() const
        {
            return !m_jumps.size();
        }
        
        void clear()
        {
            m_jumps.clear();
        }

        void shrink(size_t size)
        {
            m_jumps.shrink(size);
        }

        const JumpVector& jumps() const LIFETIME_BOUND { return m_jumps; }

    private:
        JumpVector m_jumps;
    };

    struct FreeListRefill {
        Jump isExhausted;
        Label hasRoom;
        RegisterID result { RegisterID::InvalidGPRReg };
        RegisterID allocator { RegisterID::InvalidGPRReg };
        RegisterID scratch { RegisterID::InvalidGPRReg };
    };

    template<typename T, typename U>
    static ptrdiff_t differenceBetween(const T& from, const U& to)
    {
        return static_cast<int>(to.m_label.offset() - from.m_label.offset());
    }

    template<PtrTag aTag, PtrTag bTag>
    static ptrdiff_t differenceBetweenCodePtr(const CodePtr<aTag>& a, const CodePtr<bTag>& b)
    {
        return b.template dataLocation<ptrdiff_t>() - a.template dataLocation<ptrdiff_t>();
    }
};

class AbstractMacroAssemblerBase : public MacroAssemblerOperands {
    WTF_MAKE_TZONE_NON_HEAP_ALLOCATABLE(AbstractMacroAssemblerBase);
public:
    const AssemblerPolicy& policy() const { return m_policy; }
    const RuntimeLayout& runtimeLayout() const { return *m_policy.runtimeLayout; }

    // Incremented whenever a label is bound or a jump is linked at the current location. If neither this
    // nor the code size changed since an earlier point, the current location is reached from that point
    // only by falling through.
    unsigned boundLabelCount() const { return m_boundLabelCount; }

    [[nodiscard]] static bool addToDistance32(std::span<uint8_t> word, int64_t distance)
    {
        RELEASE_ASSERT(word.size() == sizeof(int32_t));
        int64_t sum = static_cast<int64_t>(WTF::unalignedLoad<int32_t>(word.data())) + distance;
        if (!isRepresentableAs<int32_t>(sum))
            return false;
        WTF::unalignedStore<int32_t>(word.data(), static_cast<int32_t>(sum));
        return true;
    }

protected:
    uint32_t random()
    {
        if (!m_randomSource)
            initializeRandom();
        return m_randomSource->getUint32();
    }
    bool blindsConstants() const { return m_policy.blindsConstants; }

    void appendWideImmediate(uint32_t offset, ImmediateProvenance provenance, uint64_t value)
    {
        bool isPointer = provenance == ImmediateProvenance::Pointer && value;
        bool fitsInt32 = static_cast<int64_t>(value) == static_cast<int32_t>(value);
        bool fitsUInt32 = value == static_cast<uint32_t>(value);
        if (!isPointer && (fitsInt32 || fitsUInt32))
            return;

        WideImmediate immediate { offset, provenance, value };
        if (!m_wideImmediates.isEmpty() && m_wideImmediates.last() == immediate)
            return;
        m_wideImmediates.append(immediate);
    }

    void didEmitPatchablePointer()
    {
        if (m_policy.recordsProcessAddresses) [[unlikely]]
            ++m_patchablePointerCount;
    }

    ALWAYS_INLINE void invalidateAllTempRegisters()
    {
        m_tempRegistersValidBits = 0;
    }

    ALWAYS_INLINE bool isTempRegisterValid(unsigned registerMask)
    {
        return (m_tempRegistersValidBits & registerMask);
    }

    ALWAYS_INLINE void clearTempRegisterValid(unsigned registerMask)
    {
        m_tempRegistersValidBits &=  ~registerMask;
    }

    ALWAYS_INLINE void setTempRegisterValid(unsigned registerMask)
    {
        m_tempRegistersValidBits |= registerMask;
    }

    friend class AllowMacroScratchRegisterUsage;
    friend class AllowMacroScratchRegisterUsageIf;
    template<typename T> friend class DisallowMacroScratchRegisterUsage;
    friend class MacroAssemblerOperands::Jump;
    friend class MacroAssemblerOperands::Label;

    AssemblerPolicy m_policy { AssemblerPolicy::forJIT() };
    unsigned m_tempRegistersValidBits { 0 };
    unsigned m_boundLabelCount { 0 };
    bool m_allowScratchRegister { true };

private:
    JSC_FRIEND_CLASS_OF_EITHER_CPU(LinkBuffer);

    JS_EXPORT_PRIVATE void initializeRandom();

    std::optional<WeakRandom> m_randomSource;
    unsigned m_patchablePointerCount { 0 };
    Vector<WideImmediate> m_wideImmediates;
};

template <class AssemblerType>
class AbstractMacroAssembler : public AbstractMacroAssemblerBase {
public:
    typedef AbstractMacroAssembler<AssemblerType> AbstractMacroAssemblerType;
    typedef AssemblerType AssemblerType_T;
    using LinkBufferType = std::conditional_t<AssemblerType::isOfThisCPU, LinkBuffer, LinkBufferOfOtherCPU>;
    JSC_FRIEND_CLASS_OF_EITHER_CPU(SuppressRegisterAllocationValidation);

    typedef typename AssemblerType::SPRegisterID SPRegisterID;

    static constexpr RegisterID firstRegister() { return AssemblerType::firstRegister(); }
    static constexpr RegisterID lastRegister() { return AssemblerType::lastRegister(); }
    static constexpr unsigned numberOfRegisters() { return AssemblerType::numberOfRegisters(); }
    static ASCIILiteral gprName(RegisterID id) { return AssemblerType::gprName(id); }

    static constexpr SPRegisterID firstSPRegister() { return AssemblerType::firstSPRegister(); }
    static constexpr SPRegisterID lastSPRegister() { return AssemblerType::lastSPRegister(); }
    static constexpr unsigned numberOfSPRegisters() { return AssemblerType::numberOfSPRegisters(); }
    static ASCIILiteral sprName(SPRegisterID id) { return AssemblerType::sprName(id); }

    static constexpr FPRegisterID firstFPRegister() { return AssemblerType::firstFPRegister(); }
    static constexpr FPRegisterID lastFPRegister() { return AssemblerType::lastFPRegister(); }
    static constexpr unsigned numberOfFPRegisters() { return AssemblerType::numberOfFPRegisters(); }
    static ASCIILiteral fprName(FPRegisterID id) { return AssemblerType::fprName(id); }

    // Section 3: Misc admin methods
#if ENABLE(DFG_JIT)
    Label labelIgnoringWatchpoints()
    {
        ++m_boundLabelCount;
        Label result;
        result.m_label = m_assembler.labelIgnoringWatchpoints();
        return result;
    }
#else
    Label labelIgnoringWatchpoints()
    {
        return label();
    }
#endif

    Label labelAt(AssemblerBuffer::PlaceToDescribe place)
    {
        Label result;
        result.m_label = m_assembler.buffer().labelAt(place);
        return result;
    }

    Label label()
    {
        return Label(this);
    }

    void setPolicy(const AssemblerPolicy& policy)
    {
        RELEASE_ASSERT(!m_assembler.codeSize());
        m_policy = policy;
        if constexpr (requires { m_assembler.setRecordsJumps(true); })
            m_assembler.setRecordsJumps(policy.recordsLinkedSites || policy.shortensJumps);
    }

    // Marks the current code offset for bookkeeping such as comments and size statistics. Unlike the
    // other label functions it does not count toward boundLabelCount(), so it must never be a jump target.
    Label offsetMarkerLabel()
    {
        Label result;
        result.m_label = m_assembler.labelIgnoringWatchpoints();
        return result;
    }

    void padBeforePatch()
    {
        // Rely on the fact that asking for a label already does the padding.
        (void)label();
    }

    Label watchpointLabel()
    {
        ++m_boundLabelCount;
        Label result;
        result.m_label = m_assembler.labelForWatchpoint();
        return result;
    }
    
    Label align()
    {
        m_assembler.align(16);
        return Label(this);
    }

    // DFG register allocation validation is broken in various cases. We need suppression mechanism otherwise, it introduces a new bug rather to bypass the issue.
    class SuppressRegisterAllocationValidation {
    public:
#if ENABLE(DFG_REGISTER_ALLOCATION_VALIDATION)
        SuppressRegisterAllocationValidation(AbstractMacroAssemblerType& assembler)
            : m_suppressRegisterValidation(assembler.m_suppressRegisterValidation, true)
        {
        }

    private:
        SetForScope<bool> m_suppressRegisterValidation;
#else
        SuppressRegisterAllocationValidation(AbstractMacroAssemblerType&) { }
#endif
    };

#if ENABLE(DFG_REGISTER_ALLOCATION_VALIDATION)
    class RegisterAllocationOffset {
    public:
        RegisterAllocationOffset(unsigned offset)
            : m_offset(offset)
        {
        }

        void checkOffsets(unsigned low, unsigned high)
        {
            // The low side can be == since if we encounter this allocation, then we know that
            // the register allocation must have been emitted before the branch. If the allocation
            // was after the branch, we wouldn't see it now.
            RELEASE_ASSERT_WITH_MESSAGE(!(low < m_offset && m_offset <= high), "Unsafe branch over register allocation at instruction offset %u in jump offset range %u..%u", m_offset, low, high);
        }

    private:
        unsigned m_offset;
    };

    void addRegisterAllocationAtOffset(unsigned offset)
    {
        m_registerAllocationForOffsets.append(RegisterAllocationOffset(offset));
    }

    void clearRegisterAllocationOffsets()
    {
        m_registerAllocationForOffsets.clear();
    }

    void checkRegisterAllocationAgainstBranchRange(unsigned offset1, unsigned offset2)
    {
        if (m_suppressRegisterValidation)
            return;

        if (offset1 > offset2)
            std::swap(offset1, offset2);

        for (auto& offset : m_registerAllocationForOffsets)
            offset.checkOffsets(offset1, offset2);
    }

    void checkRegisterAllocationAgainstSlowPathCall(const JumpList &from)
    {
        if (m_suppressRegisterValidation)
            return;

        for (auto& jump : from.jumps())
            checkRegisterAllocationAgainstBranchRange(jump.label().m_label.offset(), debugOffset());
    }
#endif

    unsigned debugOffset() { return m_assembler.debugOffset(); }

    ALWAYS_INLINE static void cacheFlush(void* code, size_t size)
    {
        AssemblerType::cacheFlush(code, size);
    }

    template<PtrTag tag>
    static decltype(auto) linkJump(void* code, const Jump& jump, CodeLocationLabel<tag> target)
    {
        return AssemblerType::linkJump(code, jump.m_label, target.dataLocation());
    }

    static void linkPointer(void* code, const AssemblerLabel& label, void* value)
    {
        AssemblerType::linkPointer(code, label, value);
    }

    template<PtrTag tag>
    static void linkPointer(void* code, const AssemblerLabel& label, CodePtr<tag> value)
    {
        AssemblerType::linkPointer(code, label, value.taggedPtr());
    }

    template<PtrTag tag>
    static void* getLinkerAddress(void* code, const AssemblerLabel& label)
    {
        return tagCodePtr<tag>(AssemblerType::getRelocatedAddress(code, label));
    }

    static unsigned getLinkerCallReturnOffset(const Call& call)
    {
        return AssemblerType::getCallReturnOffset(call.m_label);
    }

    template<PtrTag jumpTag, PtrTag destTag>
    static void repatchJump(CodeLocationJump<jumpTag> jump, CodeLocationLabel<destTag> destination)
    {
        AssemblerType::relinkJump(jump.dataLocation(), destination.dataLocation());
    }
    
    template<RepatchingInfo repatch = jitMemcpyRepatchFlush, PtrTag callTag, PtrTag destTag>
    static void repatchNearCall(CodeLocationNearCall<callTag> nearCall, CodeLocationLabel<destTag> destination)
    {
        switch (nearCall.callMode()) {
        case NearCallMode::Tail:
            AssemblerType::template relinkTailCall<repatch>(nearCall.dataLocation(), destination.dataLocation());
            return;
        case NearCallMode::Regular:
            AssemblerType::template relinkCall<repatch>(nearCall.dataLocation(), destination.untaggedPtr());
            return;
        }
        RELEASE_ASSERT_NOT_REACHED();
    }

    template<PtrTag callTag>
    static void flushNearCall(CodeLocationNearCall<callTag> nearCall)
    {
        switch (nearCall.callMode()) {
        case NearCallMode::Tail:
            AssemblerType::flushTailCall(nearCall.dataLocation());
            return;
        case NearCallMode::Regular:
            AssemblerType::flushCall(nearCall.dataLocation());
            return;
        }
        RELEASE_ASSERT_NOT_REACHED();
    }

    template<PtrTag callTag, PtrTag destTag>
    static CodeLocationLabel<destTag> prepareForAtomicRepatchNearCallConcurrently(CodeLocationNearCall<callTag> nearCall, CodeLocationLabel<destTag> destination)
    {
#if ENABLE(JUMP_ISLANDS)
        switch (nearCall.callMode()) {
        case NearCallMode::Tail:
            return CodeLocationLabel<destTag>(tagCodePtr<destTag>(AssemblerType::prepareForAtomicRelinkJumpConcurrently(nearCall.dataLocation(), destination.dataLocation())));
        case NearCallMode::Regular:
            return CodeLocationLabel<destTag>(tagCodePtr<destTag>(AssemblerType::prepareForAtomicRelinkCallConcurrently(nearCall.dataLocation(), destination.untaggedPtr())));
        }
        RELEASE_ASSERT_NOT_REACHED();
#else
        UNUSED_PARAM(nearCall);
        return destination;
#endif
    }

    template<PtrTag tag>
    static void repatchPointer(CodeLocationDataLabelPtr<tag> dataLabelPtr, void* value)
    {
        AssemblerType::repatchPointer(dataLabelPtr.dataLocation(), value);
    }

    template<PtrTag tag>
    static void* readPointer(CodeLocationDataLabelPtr<tag> dataLabelPtr)
    {
        return AssemblerType::readPointer(dataLabelPtr.dataLocation());
    }

    template<typename Functor>
    void addLinkTask(const Functor& functor)
    {
        m_linkTasks.append(createSharedTask<void(LinkBufferType&)>(functor));
    }

    template<typename Functor>
    void addLateLinkTask(const Functor& functor) // Run after all link tasks
    {
        m_lateLinkTasks.append(createSharedTask<void(LinkBufferType&)>(functor));
    }

#if COMPILER(GCC)
    // Workaround for GCC demanding that memcpy "must be the name of a function with external linkage".
    static void* memcpy(void* dst, const void* src, size_t size)
    {
        return std::memcpy(dst, src, size);
    }
#endif

    void emitNops(size_t memoryToFillWithNopsInBytes)
    {
        if constexpr (AssemblerType::linksJumpsByType) {
            constexpr size_t nopSize = 4;
            RELEASE_ASSERT(memoryToFillWithNopsInBytes % nopSize == 0);
            for (unsigned i = 0; i < memoryToFillWithNopsInBytes / nopSize; ++i)
                m_assembler.nop();
        } else {
            AssemblerBuffer& buffer = m_assembler.buffer();
            size_t startCodeSize = buffer.codeSize();
            size_t targetCodeSize = startCodeSize + memoryToFillWithNopsInBytes;
            buffer.ensureSpace(memoryToFillWithNopsInBytes);
            AssemblerType::fillNops(static_cast<char*>(buffer.data()) + startCodeSize, memoryToFillWithNopsInBytes);
            buffer.setCodeSize(targetCodeSize);
        }
    }

    ALWAYS_INLINE void emitIndirectCallTarget() { }
    ALWAYS_INLINE void emitIndirectJumpTarget() { }
    ALWAYS_INLINE void emitIndirectCallOrJumpTarget() { }

    ALWAYS_INLINE void tagReturnAddress() { }
    ALWAYS_INLINE void untagReturnAddress(RegisterID = RegisterID::InvalidGPRReg) { }

    ALWAYS_INLINE void tagPtr(PtrTag, RegisterID) { }
    ALWAYS_INLINE void tagPtr(RegisterID, RegisterID) { }
    ALWAYS_INLINE void untagPtr(PtrTag, RegisterID) { }
    ALWAYS_INLINE void untagPtr(RegisterID, RegisterID) { }
    ALWAYS_INLINE void removePtrTag(RegisterID) { }
    ALWAYS_INLINE void validateUntaggedPtr(RegisterID, RegisterID = RegisterID::InvalidGPRReg) { }

    template<typename... Types>
    void comment(const Types&... values)
    {
        if (!Options::needDisassemblySupport()) [[likely]]
            return;
        StringPrintStream s;
        s.print(values...);
        commentImpl(s.toString());
    }

protected:
    AbstractMacroAssembler()
        : m_assembler()
    {
        invalidateAllTempRegisters();
    }

public:
    AssemblerType m_assembler;
protected:

    void recordImmediate(TrustedImm64 imm)
    {
        if (m_policy.recordsProcessAddresses) [[unlikely]]
            recordImmediateSlow(imm);
    }

    NEVER_INLINE void recordImmediateSlow(TrustedImm64 imm)
    {
        appendWideImmediate(m_assembler.labelIgnoringWatchpoints().offset(), imm.m_provenance, static_cast<uint64_t>(imm.m_value));
    }

    void recordImmediate(TrustedImmPtr imm) { recordImmediate(TrustedImm64(imm)); }
    void recordPointer(const void* pointer) { recordImmediate(TrustedImmPtr(pointer)); }

#if ENABLE(DFG_REGISTER_ALLOCATION_VALIDATION)
    bool m_suppressRegisterValidation { false };
    Vector<RegisterAllocationOffset, 10> m_registerAllocationForOffsets;
#endif

    static bool haveScratchRegisterForBlinding()
    {
        return false;
    }
    static RegisterID scratchRegisterForBlinding()
    {
        UNREACHABLE_FOR_PLATFORM();
        return firstRegister();
    }
    static constexpr bool canBlind() { return false; }
    static constexpr bool shouldBlindForSpecificArch(uint32_t) { return false; }
    static constexpr bool shouldBlindForSpecificArch(uint64_t) { return false; }

    class CachedTempRegister {
        friend class DataLabelPtr;
        friend class DataLabel32;
        friend class DataLabelCompact;
        friend class Jump;
        friend class Label;

    public:
        CachedTempRegister(AbstractMacroAssemblerType* masm, RegisterID registerID)
            : m_masm(masm)
            , m_registerID(registerID)
            , m_value(0)
            , m_validBit(1 << static_cast<unsigned>(registerID))
        {
            ASSERT(static_cast<unsigned>(registerID) < (sizeof(unsigned) * 8));
        }

        ALWAYS_INLINE RegisterID registerIDInvalidate() { invalidate(); return m_registerID; }

        ALWAYS_INLINE RegisterID registerIDNoInvalidate() { return m_registerID; }

        [[nodiscard]] bool value(intptr_t& value)
        {
            value = m_value;
            return m_masm->isTempRegisterValid(m_validBit);
        }

        void setValue(intptr_t value)
        {
            m_value = value;
            m_masm->setTempRegisterValid(m_validBit);
        }

        ALWAYS_INLINE void invalidate() { m_masm->clearTempRegisterValid(m_validBit); }

    private:
        AbstractMacroAssemblerType* m_masm;
        RegisterID m_registerID;
        intptr_t m_value;
        unsigned m_validBit;
    };

    void commentImpl(String&& str) { m_comments.append({ offsetMarkerLabel(), WTF::move(str) }); }

    Vector<std::pair<Label, String>> m_comments;

    Vector<Ref<SharedTask<void(LinkBufferType&)>>> m_linkTasks;
    Vector<Ref<SharedTask<void(LinkBufferType&)>>> m_lateLinkTasks;

    JSC_FRIEND_CLASS_OF_EITHER_CPU(LinkBuffer);
    friend class MacroAssemblerOperands::Jump;
    friend class MacroAssemblerOperands::Label;
}; // class AbstractMacroAssembler

inline MacroAssemblerOperands::BaseIndex MacroAssemblerOperands::Address::indexedBy(RegisterID index, Scale scale) const
{
    return BaseIndex(base, index, scale, offset);
}

#endif // ENABLE(ASSEMBLER)

} // namespace JSC

#if ENABLE(ASSEMBLER)

namespace WTF {

class PrintStream;

void printInternal(PrintStream& out, JSC::AbstractMacroAssemblerBase::StatusCondition);

} // namespace WTF

#endif // ENABLE(ASSEMBLER)
