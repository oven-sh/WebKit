/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"

#if ENABLE(AOT)

#include "AOTNativeTest.h"
#include "Options.h"
#include "YarrProcessorMeter.h"
#include "YarrThreadSampler.h"
#include <wtf/CPUTime.h>
#include <wtf/SetForScope.h>
#include <wtf/StackPointer.h>
#include <wtf/Vector.h>

#if HAVE(THREAD_CPU_TIMER)
#include <poll.h>
#include <sys/resource.h>
#endif

namespace JSC::AOT {

namespace {

// Nothing is checked in a sample, which has little stack.
class SampledThread final : public Yarr::ThreadSampler {
public:
    SampledThread(TriState isInMatch, Function<void(SampledThread&)>&& function)
        : m_isInMatch(isInMatch)
        , m_sampledThread(Thread::create("Sampled"_s, [this, function = WTF::move(function)] {
            startSampling();
            function(*this);
            stopSampling();
            hasStopped.store(true);
        }))
    {
    }

    ~SampledThread() { m_sampledThread->waitForCompletion(); }

    Thread& thread() { return m_sampledThread; }

    void runUntilFollowUp()
    {
        for (stackOfFollowUp.store(nullptr); !stackOfFollowUp.load();) { }
    }

    std::atomic<unsigned> numberOfTicks { 0 };
    std::atomic<unsigned> numberOfSamples { 0 };
    std::atomic<unsigned> stuckTicks { 0 };
    std::atomic<void*> stackOfSample { nullptr };
    std::atomic<void*> stackOfFollowUp { nullptr };
    std::atomic<bool> isReady { false };
    std::atomic<bool> mayEnd { false };
    std::atomic<bool> hasStopped { false };

private:
    SampleResult sample(PlatformRegisters&) final
    {
        errno = EDOM;
        ++numberOfSamples;
        stackOfSample.store(currentStackPointer());
        return { .needsFollowUp = true };
    }

    void followUp() final
    {
        errno = EDOM;
        stackOfFollowUp.store(currentStackPointer());
    }

    TriState isInMatch() final { return m_isInMatch; }

    unsigned glance() final
    {
        ++numberOfTicks;
        return stuckTicks.load();
    }

    TriState m_isInMatch;
    const Ref<Thread> m_sampledThread;
};

void runUntil(const std::atomic<bool>& flag)
{
    while (!flag.load()) { }
}

void testSamplingEndsWhileSuspensionIsLocked()
{
    SampledThread sampled { TriState::True, [](auto& sampled) {
        sampled.runUntilFollowUp();
        sampled.isReady.store(true);
        runUntil(sampled.mayEnd);
    } };
    runUntil(sampled.isReady);
    ThreadSuspendLocker locker;
    sampled.sampleIfInMatch();
    sleep(Yarr::ThreadSampler::interval() * 4);
    sampled.mayEnd.store(true);
    runUntil(sampled.hasStopped);
}

// It could lose its time slice.
void testThreadThatSharesProcessorIsSeldomSuspended()
{
    SetForScope usesTimer { Options::useRegExpSampleTimer(), false };
    SetForScope usesSpareProcessor { Options::useRegExpSpareProcessor(), false };
    SampledThread sampled { TriState::True, [](auto& sampled) {
        Seconds interval = Yarr::ThreadSampler::interval();
        while (!sampled.mayEnd.load()) {
            for (Seconds end = CPUTime::forCurrentThread() + interval * 3; CPUTime::forCurrentThread() < end;) { }
            sleep(interval * 2);
        }
    } };
    auto ticksUntilSample = [&](unsigned number) {
        while (sampled.numberOfSamples.load() < number)
            sleep(1_ms);
        return sampled.numberOfTicks.load();
    };
    AOT_TEST_CHECK(ticksUntilSample(1) >= 64);

    // That is worth seven more.
    sampled.stuckTicks.store(1000);
    unsigned ticks = ticksUntilSample(sampled.numberOfSamples.load() + 6);
    AOT_TEST_CHECK(ticks < (sampled.numberOfSamples.load() - 2) * 64);
    AOT_TEST_CHECK(ticksUntilSample(9) >= 128);
    sampled.mayEnd.store(true);
}

#if HAVE(THREAD_CPU_TIMER)

void testSystemRefusesSignals()
{
    rlimit limit;
    AOT_TEST_CHECK(!getrlimit(RLIMIT_SIGPENDING, &limit));
    rlimit none { 0, limit.rlim_max };
    // gVisor has no such limit.
    AOT_TEST_CHECK(!setrlimit(RLIMIT_SIGPENDING, &none) || Yarr::cpuTimeIsCountedInTicks());
    testSamplingEndsWhileSuspensionIsLocked();
    setrlimit(RLIMIT_SIGPENDING, &limit);
}

void testOnlyFollowUpUsesStackOfThread()
{
    SampledThread sampled { TriState::True, [](auto& sampled) {
        Vector<uint8_t> memory(256 * KB);
        stack_t stack { .ss_sp = memory.mutableSpan().data(), .ss_flags = 0, .ss_size = memory.size() };
        stack_t oldStack;
        AOT_TEST_CHECK(!sigaltstack(&stack, &oldStack));
        for (unsigned round = 0; round < 2; ++round) {
            errno = 0;
            sampled.runUntilFollowUp();
            AOT_TEST_CHECK(!errno);
            AOT_TEST_CHECK(!Thread::currentSingleton().stack().contains(sampled.stackOfSample.load()));
            AOT_TEST_CHECK(Thread::currentSingleton().stack().contains(sampled.stackOfFollowUp.load()));

            // What the runtime of Go does when it is loaded.
            for (int signal = SIGRTMIN; signal <= SIGRTMAX; ++signal) {
                if (struct sigaction action; !sigaction(signal, nullptr, &action) && action.sa_handler != SIG_DFL) {
                    action.sa_flags |= SA_ONSTACK;
                    sigaction(signal, &action, nullptr);
                }
            }
        }
        AOT_TEST_CHECK(!sigaltstack(&oldStack, nullptr));
    } };
}

// Each would count against a limit of the user. And one that is not a timer's would outlive execve().
void testSignalsDoNotPileUp()
{
    SampledThread sampled { TriState::True, [](auto& sampled) {
        sampled.runUntilFollowUp();
        sigset_t signals;
        sigemptyset(&signals);
        for (int signal = SIGRTMIN; signal <= SIGRTMAX; ++signal)
            sigaddset(&signals, signal);
        AOT_TEST_CHECK(!pthread_sigmask(SIG_BLOCK, &signals, nullptr));
        sampled.isReady.store(true);
        runUntil(sampled.mayEnd);

        unsigned count = 0;
        siginfo_t info;
        for (timespec noTime { }; sigtimedwait(&signals, &info, &noTime) > 0; ++count)
            AOT_TEST_CHECK(info.si_code == SI_TIMER || Yarr::cpuTimeIsCountedInTicks());
        // The timer can expire again meanwhile.
        AOT_TEST_CHECK(count <= 2);
    } };
    runUntil(sampled.isReady);
    for (unsigned i = 0; i < 100; ++i)
        sampled.sampleIfInMatch();
    sampled.mayEnd.store(true);
}

void testSystemCallIsNotInterrupted()
{
    SampledThread sampled { TriState::Indeterminate, [](auto& sampled) {
        sampled.runUntilFollowUp();
        sampled.isReady.store(true);
        AOT_TEST_CHECK(!poll(nullptr, 0, 200));
    } };
    runUntil(sampled.isReady);
    while (!sampled.hasStopped.load()) {
        if (Yarr::isWaitingInSystemCall(sampled.thread()))
            sampled.sampleIfInMatch();
    }
}

#endif // HAVE(THREAD_CPU_TIMER)

} // anonymous namespace

std::span<const NativeTest> threadSamplerTests()
{
    static constexpr NativeTest tests[] = {
        { "thread-sampler/sampling-ends-while-suspension-is-locked"_s, testSamplingEndsWhileSuspensionIsLocked },
        { "thread-sampler/thread-that-shares-processor-is-seldom-suspended"_s, testThreadThatSharesProcessorIsSeldomSuspended },
#if HAVE(THREAD_CPU_TIMER)
        { "thread-sampler/system-refuses-signals"_s, testSystemRefusesSignals },
        { "thread-sampler/only-follow-up-uses-stack-of-thread"_s, testOnlyFollowUpUsesStackOfThread },
        { "thread-sampler/signals-do-not-pile-up"_s, testSignalsDoNotPileUp },
        { "thread-sampler/system-call-is-not-interrupted"_s, testSystemCallIsNotInterrupted },
#endif
    };
    return tests;
}

} // namespace JSC::AOT

#endif // ENABLE(AOT)
