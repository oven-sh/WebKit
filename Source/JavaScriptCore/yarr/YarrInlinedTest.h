#pragma once

#include "GPRInfo.h"
#include "YarrLinearFallback.h"
#include <wtf/PlatformRegisters.h>
#include <wtf/TZoneMalloc.h>

#if ENABLE(YARR_JIT_REGEXP_TEST_INLINE)
#include "ExecutableMemoryHandle.h"
#include "MacroAssembler.h"
#endif

namespace JSC { namespace Yarr {

// The code of a pattern inside that of the DFG or the FTL. It announces nothing, so a sample finds it by its address.
class InlinedTest {
    WTF_MAKE_TZONE_ALLOCATED(InlinedTest);
    WTF_MAKE_NONCOPYABLE(InlinedTest);
public:
    static bool exists();
    // For a sample. It can miss one while another thread is compiling.
    static const InlinedTest* find(PlatformRegisters&);

    SampledMatch match(PlatformRegisters&) const;
    // Makes the thread go on as if the code had found these bounds.
    void end(PlatformRegisters&, std::span<const int, 2> bounds) const;

#if ENABLE(YARR_JIT_REGEXP_TEST_INLINE)
    struct Registers {
        GPRReg string;
        GPRReg startOfMatch;
        GPRReg endOfMatch;
    };

    // Right behind the code. It has to be there when that is linked.
    InlinedTest(MacroAssembler&, MacroAssembler::Label beginning, RegExp&, Registers);
    ~InlinedTest();

private:
    RegExp& m_regExp;
    Registers m_registers;
    void* m_beginning { nullptr };
    void* m_end { nullptr };
    // No other code may come to its address.
    RefPtr<ExecutableMemoryHandle> m_memory;
#endif
};

} } // namespace JSC::Yarr
