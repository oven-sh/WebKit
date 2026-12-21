#pragma once

#include "Yarr.h"
#include "YarrKnownMatches.h"
#include "YarrProcessorMeter.h"
#include <atomic>
#include <wtf/Lock.h>
#include <wtf/MonotonicTime.h>
#include <wtf/TZoneMalloc.h>
#include <wtf/Threading.h>
#include <wtf/WeakRandom.h>

namespace JSC { namespace Yarr {

class LinearFallback;
class LinearFallbackClient;
class LinearMatcher;

// Makes one match at a time with the non-backtracking engine. It keeps what it has compiled, within regExpLinearMemoryLimit.
class LinearRunner {
    WTF_MAKE_TZONE_ALLOCATED(LinearRunner);
    WTF_MAKE_NONCOPYABLE(LinearRunner);
public:
    enum class Progress : uint8_t { NeedsMore, Answered, Declined };

    LinearRunner();
    ~LinearRunner();

    // Matches share what is found out about their subject for as long as its serial stays the same. That is not 0.
    void begin(const MatchRequest&, uint64_t serialOfSubject);
    void beginNext(unsigned start);

    // Unless it is 0, the next advance() takes about so long, and does not read the subject.
    Seconds timeOfCompilation() const;
    // One slice. The match is declined when it has had so many steps.
    Progress advance(int64_t maxSteps);
    std::span<const int> answer() const LIFETIME_BOUND { return m_answer.span(); }

    unsigned start() const { return m_request.start; }
    uint64_t takeSteps() { return std::exchange(m_steps, 0); }
    size_t estimatedSizeInBytes() const;

private:
    void chooseMatcher();

    // The one in use is the last.
    Vector<std::unique_ptr<LinearMatcher>> m_matchers;
    MatchRequest m_request;
    uint64_t m_serialOfSubject { 0 };
    Vector<int> m_answer;
    uint64_t m_steps { 0 };
};

// Runs the non-backtracking engine on a thread of its own, while the thread that has asked, its owner, goes on backtracking.
// The owner never waits for it unless it has given up. The thread is made when it is needed, and takes its memory with it when it has been idle for a while.
class LinearRacer {
    WTF_MAKE_NONCOPYABLE(LinearRacer);
public:
    enum class Outcome : bool { Lost, Won };

    struct Plan {
        // Who keeps the subject alive until returnSubject(). Without one it is copied.
        const LinearFallbackClient* lender { nullptr };
        // For how long the match, or its search, has been slow.
        Seconds age;
        // After the first it finds those that a global search would ask for, until twice that age, or until it has two and would have to wait.
        size_t maxMatches { 1 };
        // CPU time that it need not earn first.
        Seconds credit;
        // What the owner has spent because of the last win. This one has to be worth that, too.
        Seconds debt;
    };

    // A shorter match cannot gain much more from a race than that costs.
    static constexpr Seconds leastPatience = 200_us;

    explicit LinearRacer(LinearFallback&);
    ~LinearRacer();

    // For the owner, and for its samples. These neither lock nor allocate.

    // It has to be woken afterwards, also if it was not ready.
    bool tryBegin(const MatchRequest&, const Plan&);
    // Until the race ends, it need not earn its time.
    void makeRaceFree() { m_isRaceFree.store(true); }
    // It pauses when it has not been told so for a while.
    void noteThatRaceIsWanted() { m_timeOfLastNote.store(MonotonicTime::now()); }
    bool isRaceWanted() const;
    // Without a thread it works only in wake().
    bool needsWaking() const { return m_state.load() == State::Running && (!m_hasThread.load() || m_isPaused.load()); }
    // Samples must not wake it meanwhile. That can cost it more than it earns from one to the next.
    bool isMakingRoom() const { return m_state.load() == State::NeedsRoom && m_hasThread.load(); }
    // With any start. It compares the texts, unless the subject is lent.
    bool isFor(const MatchRequest&) const;
    bool hasBorrowedSubject() const { return m_plan.lender; }
    bool hasBorrowedSubjectFrom(const LinearFallbackClient& lender) const { return m_plan.lender == &lender; }
    bool findsCaptures() const { return m_request.needsCaptures; }
    bool hasLostSubject() const { return m_plan.lender != m_lender.load(); }
    bool isRunning() const { return m_state.load() == State::Running; }
    bool hasDeclined() const { return m_state.load() == State::Declined; }
    MatchList* answers() LIFETIME_BOUND { return m_state.load() == State::Answered ? &m_answers : nullptr; }
    // Without what was free.
    Seconds costOfAnswers() const { return m_costOfAnswers; }
    // It takes samples to have its answers picked up, until it is told that they have been, or the race ends.
    void didPickUpAnswers() { m_areAnswersPickedUp.store(true); }
    // True if it has now won so many in a row that it has the least patience.
    bool end(Outcome);
    // While it wins, it takes samples of its own, so far apart.
    std::optional<Seconds> patience() const;

    // For the owner, or for whoever has resumed it.

    void wake();
    // Lets it run at full speed until the match has had so many steps. False if it has no thread.
    bool waitForAnswer(int64_t steps);
    void ownerWillExit();

    // For any thread. It has to end its slice first.
    enum class MayWait : bool { No, Yes };
    bool returnSubject(const LinearFallbackClient&, MayWait);

    uint64_t steps() const { return m_steps.load(); }
    // With those of the races before, in the same subject.
    uint64_t mostStepsOfAnswer() const { return m_mostStepsOfAnswer.load(); }
    Seconds cpuTime() const { return m_cpuTime.load(); }
    size_t bytesOfMatchers() const { return m_bytesOfMatchers.load(); }

private:
    enum class State : uint8_t { Idle, Filling, NeedsRoom, Running, Cancelled, Answered, Declined };
    using Progress = LinearRunner::Progress;

    bool changeState(State from, State to) { return m_state.compare_exchange_strong(from, to); }

    void run();
    Seconds work();
    bool findsSpareProcessor();
    Seconds cpuTimeOfOwner();
    Seconds timeUntilItCanAfford(Seconds);
    void pay();
    Seconds makeRoom();
    Seconds race();
    Seconds finishRace();
    Progress runSlice();
    void sampleOwner();
    Seconds remindOwner();
    Seconds watch();

    LinearFallback& m_fallback;
    const Ref<Thread> m_owner { Thread::currentSingleton() };
    std::atomic<State> m_state { State::Idle };
    std::atomic<bool> m_isPaused { false };
    std::atomic<bool> m_isRaceFree { false };
    std::atomic<bool> m_hasWon { false };
    // The match has gone on for much longer than the race has cost it.
    std::atomic<bool> m_isRaceWorthWinning { false };
    std::atomic<bool> m_areAnswersPickedUp { false };
    std::atomic<MonotonicTime> m_timeOfLastNote;
    std::atomic<Seconds> m_patience { Seconds::infinity() };
    std::atomic<int64_t> m_stepsAwaited { 0 };
    std::atomic<uint64_t> m_steps { 0 };
    std::atomic<uint64_t> m_stepsBeforeSubject { 0 };
    std::atomic<uint64_t> m_mostStepsOfAnswer { 0 };
    std::atomic<Seconds> m_cpuTime;
    std::atomic<size_t> m_bytesOfMatchers { 0 };

    // The owner writes these in Filling. The racer writes the buffer in NeedsRoom, and the answers in Running and Cancelled.
    Vector<uint8_t> m_buffer;
    size_t m_sizeNeeded { 0 };
    MatchRequest m_request;
    Plan m_plan;
    uint64_t m_serialOfSubject { 0 };
    MonotonicTime m_beginningOfRace;
    MatchList m_answers;
    Seconds m_costOfAnswers;

    // It is held while the subject is read.
    Lock m_lockOfSubject;
    std::atomic<const LinearFallbackClient*> m_lender { nullptr };

    // Guards the two flags.
    Mutex m_lock;
    ThreadCondition m_condition;
    bool m_isWoken { false };
    bool m_ownerHasExited { false };
    std::atomic<bool> m_hasThread { false };

    // The rest is for whoever has set this.
    std::atomic<bool> m_isWorking { false };
    std::unique_ptr<LinearRunner> m_runner;
    bool m_hasBegunRace { false };
    bool m_isForSearch { false };
    bool m_hasListedMatches { false };
    bool m_runsForFree { false };
    // The CPU time that it has earned.
    Seconds m_credit;
    Seconds m_cpuTimeOfOwnerAtCredit;
    Seconds m_lastWaitForCredit;
    ProcessorMeter m_meter;
    Seconds m_cpuTimeOfOwnerBeforeRace;
    Seconds m_costOfRaceToOwner;
    Seconds m_cpuTimeOfOwnerToWin;
    MonotonicTime m_timeOfAnswer;
    MonotonicTime m_timeOfNextSample;
    WeakRandom m_random { 1 };
};

} } // namespace JSC::Yarr
