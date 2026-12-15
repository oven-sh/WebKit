#pragma once

#include <atomic>
#include <wtf/DoublyLinkedList.h>
#include <wtf/MonotonicTime.h>
#include <wtf/Noncopyable.h>
#include <wtf/PlatformRegisters.h>
#include <wtf/Threading.h>
#include <wtf/TriState.h>

#if (OS(LINUX) || OS(FREEBSD)) && CPU(ADDRESS64) && HAVE(MACHINE_CONTEXT)
#define HAVE_SIGNAL_FOR_SAMPLES 1
#include <signal.h>
#if OS(LINUX)
#define HAVE_THREAD_CPU_TIMER 1
#endif
#endif

namespace JSC { namespace Yarr {

// It never waits for the thread. The stack is only reserved.
bool tryStartDetachedThread(ASCIILiteral name, size_t stackSize, Function<void()>&&);

// Looks at a thread whenever that has used the CPU for regExpSampleInterval, without the help of the code that it runs.
//
// On Linux a timer for its CPU time sends it a signal. That needs no other thread, and nothing happens while the thread is idle. Without such a timer
// one thread of the process, the ticker, sends the signal. Without a signal to spare, as on macOS and Windows, the ticker suspends the thread.
class ThreadSampler : public DoublyLinkedListNode<ThreadSampler> {
    WTF_MAKE_NONCOPYABLE(ThreadSampler);
public:
    static Seconds interval();

    // From another thread.
    void sampleIfInMatch();

protected:
    struct SampleResult {
        // The thread is to go on with them as they are now. A policy of the system may refuse that.
        bool changesRegisters { false };
        bool needsFollowUp { false };
    };

    ThreadSampler() = default;
    virtual ~ThreadSampler();

    // On the thread. There are no samples if the system refuses both a timer and a thread.
    void startSampling();
    void stopSampling();

    // In sample(): the next one comes after so much time, or at the tick of the scheduler behind that.
    void sampleAgainAfter(Seconds);
    // The ticker leaves out most samples for which isInMatch() does not know.
    void expectMatchAtNextSample() { m_expectsMatch.store(true, std::memory_order_relaxed); }
    bool expectsMatch() const { return m_expectsMatch.load(std::memory_order_relaxed); }
    // In glance(): they have been worth it.
    void forgiveSuspensions() { m_ticksOwed = 0; }

    // The thread has stopped at any instruction, and may hold any lock. There may be only a few KB of stack.
    virtual SampleResult sample(PlatformRegisters&) = 0;
    // For a sample that has found it without locks. Either it is still there and calls this itself, or it runs again.
    virtual void followUp() = 0;
    // From another thread, while it runs.
    virtual TriState isInMatch() = 0;
    // The same, at each tick that finds it busy, if samples have to suspend it. Never during sample().
    // Returns for how many ticks it has seemed to be stuck in one match or search, or 0 if a sample would not help.
    virtual unsigned glance() = 0;

private:
    friend class WTF::DoublyLinkedListNode<ThreadSampler>;
    class Ticker;
    enum class Method : uint8_t { None, Timer, Signal, Suspension };

#if HAVE(SIGNAL_FOR_SAMPLES)
    static void handleSignal(int, siginfo_t*, void*);
    static void handleSignalForFollowUp(int, siginfo_t*, void*);
    bool startTakingSignals();

    std::atomic<bool> m_isSignalPending { false };
    std::atomic<bool> m_isFollowUpPending { false };
#endif
#if HAVE(THREAD_CPU_TIMER)
    bool startTimer();
    bool setTimer(Seconds, int flags = 0);

    int m_timer { -1 };
#endif
    void interrupt(TriState isInMatch) WTF_REQUIRES_LOCK(m_lock);

    // Keeps the thread from ending.
    Lock m_lock;
    RefPtr<Thread> m_thread WTF_GUARDED_BY_LOCK(m_lock);
    Method m_method { Method::None };

    // For the ticker.
    ThreadSampler* m_prev { nullptr };
    ThreadSampler* m_next { nullptr };
    Seconds m_cpuTimeAtLastTick;
    Seconds m_cpuTimeAtLastPause;
    MonotonicTime m_timeOfLastPause;
    MonotonicTime m_timeOfNextSuspension WTF_GUARDED_BY_LOCK(m_lock);
    unsigned m_ticksOwed { 0 };
    unsigned m_ticksSinceSample { 0 };
    std::atomic<bool> m_expectsMatch { true };
    std::atomic<Seconds> m_delay { Seconds::infinity() };
};

} } // namespace JSC::Yarr
