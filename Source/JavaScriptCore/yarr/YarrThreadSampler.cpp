#include "config.h"
#include "YarrThreadSampler.h"

#include "Options.h"
#include "YarrProcessorMeter.h"
#include <bit>
#include <thread>
#include <wtf/NeverDestroyed.h>
#include <wtf/Scope.h>
#include <wtf/WTFConfig.h>

#if HAVE(THREAD_CPU_TIMER)
#include <sys/syscall.h>
#include <unistd.h>
#ifndef sigev_notify_thread_id
#define sigev_notify_thread_id _sigev_un._tid
#endif
#elif OS(WINDOWS)
#include <windows.h>
#endif

namespace JSC { namespace Yarr {

bool tryStartDetachedThread(ASCIILiteral name, size_t stackSize, Function<void()>&& function)
{
#if OS(WINDOWS)
    // Thread::tryCreate() would wait, and a thread cannot start while another is ending. That one may be waiting for the caller in stopSampling().
    UNUSED_PARAM(name);
    auto* argument = new Function<void()>(WTF::move(function));
    HANDLE thread = CreateThread(nullptr, stackSize, [](void* argument) -> DWORD {
        (*std::unique_ptr<Function<void()>>(static_cast<Function<void()>*>(argument)))();
        return 0;
    }, argument, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (thread)
        CloseHandle(thread);
    else
        delete argument;
#else
    RefPtr thread = Thread::tryCreate(name, WTF::move(function), ThreadType::Unknown, Thread::defaultQOS, Thread::defaultSchedulingPolicy, StackAllocationSpecification::RequestSize(stackSize));
    if (thread)
        thread->detach();
#endif
    return !!thread;
}

Seconds ThreadSampler::interval()
{
    return std::max(Seconds::fromMilliseconds(Options::regExpSampleInterval()), 10_us);
}

class ThreadSampler::Ticker {
public:
    static Ticker& singleton()
    {
        static LazyNeverDestroyed<Ticker> ticker;
        static std::once_flag onceFlag;
        std::call_once(onceFlag, [] {
            ticker.construct();
        });
        return ticker;
    }

    bool add(ThreadSampler& sampler)
    {
        Locker locker { m_lock };
        m_isRunning = m_isRunning || tryStartDetachedThread("RegExp Ticker"_s, 4 * MB, [this] { run(); });
        if (m_isRunning)
            m_samplers.append(&sampler);
        m_lastBusyTime = MonotonicTime::now();
        return m_isRunning;
    }

    void remove(ThreadSampler& sampler)
    {
        Locker locker { m_lock };
        m_samplers.remove(&sampler);
    }

private:
    void run()
    {
#if OS(WINDOWS)
        // Or a thread would stay suspended while others take their turns.
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
#endif
        // WTF::sleep() and Condition spin through the last millisecond on Windows.
        for (std::optional delay = interval(); delay; delay = tick())
            std::this_thread::sleep_for(std::chrono::microseconds(delay->microsecondsAs<int64_t>()));
    }

    std::optional<Seconds> tick()
    {
        Locker locker { m_lock };
        m_isRunning = !m_samplers.isEmpty();
        if (!m_isRunning)
            return std::nullopt;

        MonotonicTime now = MonotonicTime::now();
        Seconds delay = 1_s;
        for (auto* sampler = m_samplers.head(); sampler; sampler = sampler->next()) {
            Locker locker { sampler->m_lock };
            Seconds cpuTime = sampler->m_thread->cpuTime();
            Seconds delayAskedFor = sampler->m_delay.exchange(Seconds::infinity());
            bool isAskedFor = !delayAskedFor.isInfinity();
            if (!isAskedFor && cpuTime - sampler->m_cpuTimeAtLastTick < interval() / 2)
                continue;
            sampler->m_cpuTimeAtLastTick = cpuTime;
            m_lastBusyTime = now;
            sampler->m_ticksOwed -= !!sampler->m_ticksOwed;
            unsigned stuckTicks = sampler->m_method == Method::Suspension ? sampler->glance() : 0;
            TriState isInMatch = sampler->isInMatch();
            if (isInMatch == TriState::False || !(isAskedFor || isSampleDue(*sampler, isInMatch, now) || tryBorrowSuspension(*sampler, stuckTicks)))
                continue;
            sampler->m_ticksSinceSample = 0;
            sampler->m_expectsMatch.store(false);
            sampler->interrupt(isInMatch);
            // A signal has not been handled yet.
            delay = std::min({ delay, sampler->m_delay.load(), delayAskedFor });
        }
        // Nothing wakes the ticker when a thread gets work. So a match goes unnoticed for an eighth of the time for which all were idle.
        return std::min(delay, std::max(interval(), (now - m_lastBusyTime) / 8));
    }

    bool isSampleDue(ThreadSampler& sampler, TriState isInMatch, MonotonicTime now) WTF_REQUIRES_LOCK(sampler.m_lock)
    {
        constexpr Seconds errorOfCPUTime = 24_ms;
        if (now - sampler.m_timeOfLastPause > sampler.m_cpuTimeAtLastTick - sampler.m_cpuTimeAtLastPause + errorOfCPUTime) {
            sampler.m_timeOfLastPause = now;
            sampler.m_cpuTimeAtLastPause = sampler.m_cpuTimeAtLastTick;
        }
        unsigned ticks = ++sampler.m_ticksSinceSample;
        if (now < sampler.m_timeOfNextSuspension || (ticks < 3 && isInMatch == TriState::Indeterminate && !sampler.m_expectsMatch.load()))
            return false;

        // A thread that is resumed queues behind all that wait for a processor. There are none if it has run for longer than a time slice, which
        // Windows Server makes 190 ms.
        if (sampler.m_method != Method::Suspension || ticks >= ticksPerCostlySuspension || now - sampler.m_timeOfLastPause >= interval() * 10)
            return true;
        m_meter.takeCPUTime();
        return m_meter.hasSpareProcessor();
    }

    // For each that it owes, the thread has to be stuck twice as long. So false alarms do not use them up.
    static bool tryBorrowSuspension(ThreadSampler& sampler, unsigned stuckTicks)
    {
        if (sampler.m_ticksOwed + ticksPerCostlySuspension > std::bit_width(std::min(stuckTicks, ticksPerCostlySuspension)) * ticksPerCostlySuspension)
            return false;
        sampler.m_ticksOwed += ticksPerCostlySuspension;
        return true;
    }

    static constexpr unsigned ticksPerCostlySuspension = 64;

    ProcessorMeter m_meter;
    Lock m_lock;
    DoublyLinkedList<ThreadSampler> m_samplers WTF_GUARDED_BY_LOCK(m_lock);
    MonotonicTime m_lastBusyTime WTF_GUARDED_BY_LOCK(m_lock);
    bool m_isRunning WTF_GUARDED_BY_LOCK(m_lock) { false };
};

#if HAVE(SIGNAL_FOR_SAMPLES)

#if CPU(X86_64)
// Some versions of QEMU, such as 8.2, misalign the stack of a handler.
#define SIGNAL_HANDLER_ATTRIBUTES __attribute__((force_align_arg_pointer))
#else
#define SIGNAL_HANDLER_ATTRIBUTES
#endif

static int signalForSamples;
static thread_local ThreadSampler* samplerOfCurrentThread;

// Of two signals that are pending, the lower is handled first.
static int signalForFollowUps()
{
    return signalForSamples - 1;
}

static bool tryTakeSignal(int signal, void (*handler)(int, siginfo_t*, void*), int flags, const sigset_t& blockedSignals)
{
    struct sigaction action { };
    if (sigaction(signal, nullptr, &action) || (action.sa_handler != SIG_DFL && action.sa_handler != SIG_IGN && action.sa_sigaction != handler))
        return false;
    action.sa_sigaction = handler;
    action.sa_flags = SA_SIGINFO | SA_RESTART | flags;
    action.sa_mask = blockedSignals;
    return !sigaction(signal, &action, nullptr);
}

SIGNAL_HANDLER_ATTRIBUTES void ThreadSampler::handleSignal(int, siginfo_t*, void* opaqueContext)
{
    ThreadSampler* sampler = samplerOfCurrentThread;
    if (!sampler)
        return;
    sampler->m_isSignalPending.store(false, std::memory_order_relaxed);
    auto restoreErrno = makeScopeExit([savedErrno = errno] {
        errno = savedErrno;
    });

    // Inside the handler of that signal it counts as suspended.
    auto* context = static_cast<ucontext_t*>(opaqueContext);
    if (sigismember(&context->uc_sigmask, g_wtfConfig.sigThreadSuspendResume) == 1 || !sampler->sample(WTF::registersFromUContext(context)).needsFollowUp)
        return;

    // That needs the thread's own stack: for its size, and because whoever holds a lock can only suspend it there. The second signal comes when this
    // handler has returned. Its action is set each time, since Go adds SA_ONSTACK to all that it finds.
    sampler->m_isFollowUpPending.store(true, std::memory_order_relaxed);
    sigset_t blockedSignals = context->uc_sigmask;
    sigset_t samples;
    sigemptyset(&samples);
    sigaddset(&samples, signalForSamples);
    if (!sigismember(&blockedSignals, signalForFollowUps()) && tryTakeSignal(signalForFollowUps(), handleSignalForFollowUp, 0, samples) && !raise(signalForFollowUps()))
        return;
    sigaddset(&blockedSignals, signalForSamples);
    pthread_sigmask(SIG_SETMASK, &blockedSignals, nullptr);
    handleSignalForFollowUp(0, nullptr, nullptr);
}

SIGNAL_HANDLER_ATTRIBUTES void ThreadSampler::handleSignalForFollowUp(int, siginfo_t*, void*)
{
    int savedErrno = errno;
    if (ThreadSampler* sampler = samplerOfCurrentThread; sampler && sampler->m_isFollowUpPending.exchange(false, std::memory_order_relaxed))
        sampler->followUp();
    errno = savedErrno;
}

bool ThreadSampler::startTakingSignals()
{
    // A real-time signal, since programs listen to all that have a name. It cannot be the one that suspends a thread: that would be lost while
    // the timer's is pending.
    static std::once_flag onceFlag;
    std::call_once(onceFlag, [] {
        // The thread may be in a library whose stacks have no room for a signal. The one that it has for signals may have no room for two.
        sigset_t blockedSignals;
        sigfillset(&blockedSignals);
        for (int fault : { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP, SIGSYS })
            sigdelset(&blockedSignals, fault);
        // Libraries take theirs from either end.
        for (int signal = SIGRTMAX - 11; signal > SIGRTMIN + 8 && !signalForSamples; --signal) {
            if (tryTakeSignal(signal, handleSignal, SA_ONSTACK, blockedSignals))
                signalForSamples = signal;
        }
    });
    if (!signalForSamples)
        return false;

    samplerOfCurrentThread = this;
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, signalForSamples);
    sigaddset(&signals, signalForFollowUps());
    pthread_sigmask(SIG_UNBLOCK, &signals, nullptr);
    return true;
}

#endif // HAVE(SIGNAL_FOR_SAMPLES)

#if HAVE(THREAD_CPU_TIMER)

// These make the system calls themselves, since the functions are in librt before glibc 2.34.
bool ThreadSampler::startTimer()
{
    // That is gVisor. Its timers interrupt system calls, and its execve() keeps their signals, which kill the next program.
    if (cpuTimeIsCountedInTicks())
        return false;

    // MAKE_THREAD_CPUCLOCK(0, CPUCLOCK_VIRT). It advances at the ticks that find the thread in user mode, so the signal interrupts no system call.
    constexpr clockid_t userTimeOfCurrentThread = -3;
    struct sigevent event { };
    event.sigev_notify = SIGEV_THREAD_ID;
    event.sigev_signo = signalForSamples;
    event.sigev_notify_thread_id = Thread::currentID();
    if (syscall(SYS_timer_create, userTimeOfCurrentThread, &event, &m_timer))
        return false;
    if (setTimer(interval()))
        return true;
    syscall(SYS_timer_delete, m_timer);
    return false;
}

bool ThreadSampler::setTimer(Seconds time, int flags)
{
    auto toTimespec = [](Seconds time) -> timespec {
        constexpr int64_t nanosecondsPerSecond = 1'000'000'000;
        int64_t nanoseconds = std::max(time, 1_us).nanosecondsAs<int64_t>();
        return { nanoseconds / nanosecondsPerSecond, nanoseconds % nanosecondsPerSecond };
    };
    itimerspec times { toTimespec(interval()), toTimespec(time) };
    return !syscall(SYS_timer_settime, m_timer, flags, &times, nullptr);
}

#endif // HAVE(THREAD_CPU_TIMER)

ThreadSampler::~ThreadSampler() = default;

void ThreadSampler::startSampling()
{
    {
        Locker locker { m_lock };
        ASSERT(!m_thread);
        m_thread = &Thread::currentSingleton();
    }
    m_method = Method::Suspension;
#if HAVE(SIGNAL_FOR_SAMPLES)
    if (Options::useRegExpSampleTimer() && startTakingSignals())
        m_method = Method::Signal;
#endif
#if HAVE(THREAD_CPU_TIMER)
    if (m_method == Method::Signal && !Options::refuseRegExpSampleTimerForTesting() && startTimer())
        m_method = Method::Timer;
#endif
    if (m_method != Method::Timer && !Ticker::singleton().add(*this))
        m_method = Method::None;
}

void ThreadSampler::stopSampling()
{
    if (m_method == Method::Signal || m_method == Method::Suspension)
        Ticker::singleton().remove(*this);
    Locker locker { m_lock };
    m_thread = nullptr;
#if HAVE(SIGNAL_FOR_SAMPLES)
    samplerOfCurrentThread = nullptr;
#endif
#if HAVE(THREAD_CPU_TIMER)
    if (m_method == Method::Timer)
        syscall(SYS_timer_delete, m_timer);
#endif
}

void ThreadSampler::sampleAgainAfter(Seconds delay)
{
#if HAVE(THREAD_CPU_TIMER)
    if (m_method == Method::Timer)
        setTimer(delay);
#endif
    m_delay.store(delay);
}

void ThreadSampler::sampleIfInMatch()
{
    Locker locker { m_lock };
    // The racer has found an answer.
    forgiveSuspensions();
    if (TriState isInMatch = m_thread ? this->isInMatch() : TriState::False; isInMatch != TriState::False)
        interrupt(isInMatch);
}

void ThreadSampler::interrupt(TriState isInMatch)
{
#if HAVE(THREAD_CPU_TIMER)
    if (m_method == Method::Timer) {
        // At once if the time is in the past, and else at the next tick. Only the signal of a timer is discarded by execve().
        setTimer(0_s, isInMatch == TriState::True ? TIMER_ABSTIME : 0);
        return;
    }
#endif
    // That could fail with EINTR.
    if (isInMatch == TriState::Indeterminate && isWaitingInSystemCall(*m_thread))
        return;

    SampleResult result;
    {
        // An embedder holds this in execve() and in ExitProcess(), which waits for the threads that are ending.
        ThreadSuspendLocker locker { std::try_to_lock };
        if (!locker.ownsLock())
            return;
#if HAVE(SIGNAL_FOR_SAMPLES)
        if (m_method == Method::Signal) {
            if (m_isSignalPending.exchange(true) || m_thread->signal(signalForSamples))
                return;
            m_isSignalPending.store(false);
        }
#endif
        MonotonicTime beginning = MonotonicTime::now();
        if (!m_thread->suspend(locker))
            return;
        PlatformRegisters registers;
        if (m_thread->tryGetRegistersToChange(locker, registers))
            result = sample(registers);
        if (result.changesRegisters)
            m_thread->trySetRegisters(locker, registers);
        // Under an emulator, or on a machine that is overloaded, this takes much longer than elsewhere.
        m_timeOfNextSuspension = beginning + std::min(interval() * 16, (MonotonicTime::now() - beginning) / Options::regExpLinearEngineTimeShare());
        m_thread->resume(locker);
    }
    if (result.needsFollowUp)
        followUp();
}

} } // namespace JSC::Yarr
