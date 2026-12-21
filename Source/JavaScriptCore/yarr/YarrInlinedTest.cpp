#include "config.h"
#include "YarrInlinedTest.h"

#include "JSCInlines.h"
#include "LinkBuffer.h"
#include "MachineContext.h"
#include <wtf/NeverDestroyed.h>
#include <wtf/StdMap.h>
#include <wtf/TZoneMallocInlines.h>

namespace JSC { namespace Yarr {

WTF_MAKE_TZONE_ALLOCATED_IMPL(InlinedTest);

#if ENABLE(YARR_JIT_REGEXP_TEST_INLINE)

static Lock lockOfTests;
static StdMap<void*, const InlinedTest*>* testsByEnd WTF_GUARDED_BY_LOCK(lockOfTests);
static std::atomic<unsigned> numberOfTests;

InlinedTest::InlinedTest(MacroAssembler& jit, MacroAssembler::Label beginning, RegExp& regExp, Registers registers)
    : m_regExp(regExp)
    , m_registers(registers)
{
    jit.addLinkTask([this, beginning, end = jit.labelIgnoringWatchpoints()](LinkBuffer& linkBuffer) {
        m_beginning = linkBuffer.locationOf<NoPtrTag>(beginning).untaggedPtr();
        m_end = linkBuffer.locationOf<NoPtrTag>(end).untaggedPtr();
        m_memory = linkBuffer.executableMemory();
        Locker locker { lockOfTests };
        if (!testsByEnd)
            testsByEnd = new StdMap<void*, const InlinedTest*>;
        testsByEnd->emplace(m_end, this);
        ++numberOfTests;
    });
}

InlinedTest::~InlinedTest()
{
    if (!m_end)
        return;
    Locker locker { lockOfTests };
    testsByEnd->erase(m_end);
    --numberOfTests;
}

#endif

#if ENABLE(YARR_JIT_REGEXP_TEST_INLINE) && (CPU(X86_64) || (CPU(ARM64) && !CPU(ARM64E))) && (OS(DARWIN) || OS(WINDOWS) || OS(FREEBSD) || OS(LINUX))

bool InlinedTest::exists()
{
    return numberOfTests.load(std::memory_order_relaxed);
}

const InlinedTest* InlinedTest::find(PlatformRegisters& registers)
{
    // In generated code the thread holds nothing that it takes to unlock.
    void* pc = MachineContext::instructionPointer(registers)->untaggedPtr();
    if (!exists() || !isJITPC(pc) || !lockOfTests.tryLock())
        return nullptr;
    Locker locker { AdoptLock, lockOfTests };
    auto found = testsByEnd->upper_bound(pc);
    return found != testsByEnd->end() && found->second->m_beginning <= pc ? found->second : nullptr;
}

SampledMatch InlinedTest::match(PlatformRegisters& registers) const
{
    auto* string = std::bit_cast<JSString*>(MachineContext::gpr(registers, m_registers.string));
    return { MatchRequest::create(m_regExp, string->tryGetValueImpl()->span8(), 0, false), nullptr, string };
}

void InlinedTest::end(PlatformRegisters& registers, std::span<const int, 2> bounds) const
{
    MachineContext::gpr(registers, m_registers.startOfMatch) = static_cast<intptr_t>(bounds[0]);
    MachineContext::gpr(registers, m_registers.endOfMatch) = std::max(bounds[1], 0);
    MachineContext::setInstructionPointer(registers, m_end);
}

#else

bool InlinedTest::exists() { return false; }
const InlinedTest* InlinedTest::find(PlatformRegisters&) { return nullptr; }
SampledMatch InlinedTest::match(PlatformRegisters&) const { return { }; }
void InlinedTest::end(PlatformRegisters&, std::span<const int, 2>) const { }

#endif

} } // namespace JSC::Yarr
