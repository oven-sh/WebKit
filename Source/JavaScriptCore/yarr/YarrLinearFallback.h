#pragma once

#include "MatchResult.h"
#include "YarrLinearRacer.h"
#include "YarrMatchingContext.h"
#include "YarrThreadSampler.h"
#include <wtf/SetForScope.h>
#include <wtf/TZoneMalloc.h>
#include <wtf/ThreadSafeRefCounted.h>

namespace JSC {

class VM;

namespace AOT {
class InterruptedRegExpCode;
}

namespace Yarr {

// A match that a thread has been found in.
struct SampledMatch {
    MatchRequest request;
    // Either can be null. The string is ignored if the subject is not in it.
    RegExp* regExp { nullptr };
    JSString* string { nullptr };
    // Whether it is the one that was found last. A loop of short matches can look like a long one.
    TriState isSameAsLast { TriState::Indeterminate };
};

// Notices that a match of one thread takes long, lets the non-backtracking engine race it, and stops it if that wins. See LinearEngine.md.
class LinearFallback final : public ThreadSafeRefCounted<LinearFallback>, public ThreadSampler {
    WTF_MAKE_TZONE_ALLOCATED(LinearFallback);
public:
    // They are always counted, and only on slow paths, so an embedder can report them from production.
    struct Counts {
        uint64_t raced { 0 };
        uint64_t answeredByLinearEngine { 0 };
        // A part of those.
        uint64_t answeredInHeadStart { 0 };
        // With "no match", right or not.
        uint64_t givenUp { 0 };
        uint64_t stepsOfLinearEngine { 0 };
        Seconds cpuTimeOfRacer;
        // These are not sums.
        size_t bytesOfMatchers { 0 };
        size_t subjectsKeptAlive { 0 };
    };

    // It lasts as long as the thread.
    JS_EXPORT_PRIVATE static LinearFallback& forCurrentThread();
    ~LinearFallback();

    JS_EXPORT_PRIVATE Counts counts() const;

    // For a match that has ended, and has been noticed or given up. Returns nothing if what backtracking has returned stands.
    // The offset vector is null for Goal::Bounds.
    std::optional<MatchResult> finish(RunningMatch&, RegExp&, int* offsetVector);
    void didGiveUp(RunningMatch&, RegExp&, GivenUp = GivenUp::Late);
    // For a match that has been found before, maybe by the racer. Its last turn has as many steps as that can have had.
    [[nodiscard]] SetForScope<bool> expectMatch() { return SetForScope { m_expectsMatch, true }; }
    // For a compiler thread, before it backtracks.
    std::optional<MatchResult> lookUpOutsideVM(RegExp&, StringView subject, unsigned start, int* offsetVector);

    // Compiled JavaScript makes matches without a RunningMatch. They are known by their operands, and nothing tells when they have ended.
    // If these return true, they have filled the output with as much of the answer as it takes.
    JS_EXPORT_PRIVATE bool pollUnannounced(const SampledMatch&, std::span<int> output);
    JS_EXPORT_PRIVATE bool didGiveUpUnannounced(const SampledMatch&, std::span<int> output);

private:
    friend class LinearFallbackClient;
    friend class RunningMatch;
    friend bool shouldStopAtTrap();
    friend void didGiveUpMatch(GivenUp);
    friend void didMatchBehindLimit();
    class BusyScope;
    class Owner;
    using Outcome = LinearRacer::Outcome;

    // Matches of one pattern in one subject from starts that increase. The texts may be gone.
    struct Search {
        MatchRequest last;
        Seconds age { };
        // By how much it has been slower than it would be with a list of its matches.
        Seconds evidence { };
        unsigned intervalsOfEvidenceNeeded { 2 };
        bool hasAdvanced { false };
        // Backtracking alone would have ended it too early, so the rest has nothing to keep up with.
        bool hasOutlivedBacktracking { false };
        unsigned endOfLastList { 0 };
        // Half of what its lists have saved is for making longer ones, and the other half for looking matches up in those.
        Seconds savings { };
        Seconds priceOfNextList { };

        Seconds creditForNextList() const { return std::clamp(savings, 0_s, priceOfNextList); }
    };

    // The match that was found last. If it is unannounced, its texts may be gone.
    struct Noticed {
        MatchRequest request;
        bool isAnnounced;
        MonotonicTime time;
        LinearFallbackClient* client { nullptr };
        StringImpl* ownerOfSubject { nullptr };
        Search* search { nullptr };
        Seconds delayOfRetry { };
        // Unless it is empty, the match is being stopped, and the race lasts until it has ended.
        std::span<const int> answer { };
        bool hasBegunRace { false };
        // It has then been given up, or answered with a table of failed searches.
        bool hasReachedLimit { false };
        GivenUp givenUp { GivenUp::No };
        bool paysForHeadStart { false };

        bool isOutsideVM() const { return isAnnounced && !client; }
    };

    struct Race {
        MonotonicTime beginning;
        // Unless it is null, the race is for a list of its matches, and goes on when the first has ended.
        Search* search { nullptr };
        size_t missesPaidFor { 0 };
        // The search has strayed from its last list, or that was too short to have its slow matches. Then they are better raced one by one for a while.
        bool followsUselessList { false };
    };

    // A match that backtracks although a list has it. A coin has picked it, so on average the others save as much time as these take, in any text.
    struct Trial {
        Search* search;
        MatchRequest request;
        Vector<int, 8> answer;
        MonotonicTime beginning;
        // By then it has paid for the next list.
        MonotonicTime end;
    };

    LinearFallback();

    SampleResult sample(PlatformRegisters&) final;
    void followUp() final { m_racer.wake(); }
    TriState isInMatch() final;
    unsigned glance() final;

    // These neither lock nor allocate.
    RunningMatch* runningMatch();
    bool hasOutlivedBacktracking() const { return m_noticed->search && m_noticed->search->hasOutlivedBacktracking; }
    double timeShare() const;
    size_t missesPaidForBy(Seconds) const;
    LinearFallbackClient* onlyClient();
    bool sampleRunningMatch(RunningMatch&, PlatformRegisters&);
    bool sampleUnannounced(PlatformRegisters&);
    bool sampleCodeCalledByStub(AOT::InterruptedRegExpCode&);
    void sampleAgainSoon();
    void notice(RunningMatch&, RegExp&);
    // At a safe point. If true, the match can be stopped with takeUnannouncedAnswer().
    bool noticeUnannounced(const SampledMatch&);
    void takeUnannouncedAnswer(const SampledMatch&, std::span<int> output);
    void notice(const SampledMatch&, LinearFallbackClient*, bool isAnnounced);
    Search* noticeSearch(const MatchRequest&, bool isNewMatch, Seconds weight);
    void forgetMatch();
    bool isInTrial() const;
    std::span<const int> answerOfRacer() LIFETIME_BOUND;
    std::optional<LinearRacer::Plan> planRace() const;
    bool needsSafePoint();
    bool shouldStopAtSafePoint();
    void endRace(Outcome);
    bool hasHeadStart();
    void didReachLimit(RunningMatch&, RegExp&);
    bool takesLastTurns() const;
    MatchResult takeAnswer(std::span<const int>, int* offsetVector);

    void wakeRacerIfNeeded();
    bool adoptList(LinearFallbackClient&, RegExp&, const MatchRequest&);
    bool tryBeginTrial(const MatchRequest&, std::span<const int> answer);
    // These return an empty span if there is no answer.
    std::span<const int> takeLastTurn() LIFETIME_BOUND;
    std::span<const int> takeHeadStart(const MatchRequest&) LIFETIME_BOUND;
    std::span<const int> matchHere(const MatchRequest&, int64_t maxSteps, NOESCAPE const Invocable<bool()> auto& mayGoOn) LIFETIME_BOUND;

    // The first in the list of the VMs whose locks the thread holds.
    std::atomic<LinearFallbackClient*> m_client { nullptr };
    RunningMatch m_matchOutsideVM;
    LinearRacer m_racer;
    std::atomic<bool> m_needsToWakeRacer { false };

    struct {
        uint64_t races { 0 };
        uint64_t attacks { 0 };
        // Of what stays the same during a match or a search.
        unsigned hash { 0 };
        unsigned start { 0 };
        bool isFollowedBySample { false };
        unsigned samplesWithHash { 0 };
        unsigned stuckTicks { 0 };
        unsigned stuckTicksWithoutSample { 0 };
        unsigned hashOfRace { 0 };
        // Of the last false alarms, without and with an announced match.
        std::array<unsigned, 2> hashesOfLoops { };
    } m_lastGlance;

    // The rest is for the thread, and for samples that do not find it busy with that.
    bool m_isBusy { false };
    std::optional<Noticed> m_noticed;
    std::optional<Race> m_race;
    MonotonicTime m_timeOfLastNotice;

    // The time in slow matches that have ended since the last race. It counts for less after races that were lost.
    Seconds m_evidence;
    double m_weightOfEvidence { 1 };

    std::array<Search, 4> m_searches;
    unsigned m_nextSearch { 0 };
    MonotonicTime m_timeOfLastSlowSearch;
    std::optional<Trial> m_trial;
    std::optional<WeakRandom> m_coin;
    MonotonicTime m_endOfHeadStart;
    bool m_hasTakenHeadStart { false };
    bool m_hasSampledMatchThatReachedLimit { false };
    // Of those that were too short to compile a pattern.
    Seconds m_timeOfUnusedHeadStarts;

    // For matchHere().
    std::unique_ptr<LinearRunner> m_runner;
    uint64_t m_serialOfSubject { 0 };
    bool m_hasUsedRunnerSinceCollection { false };
    bool m_expectsMatch { false };

    Counts m_counts;
};

// What a VM keeps for the LinearFallback of its thread. Strings can only be released under its lock.
class LinearFallbackClient {
    WTF_MAKE_TZONE_ALLOCATED(LinearFallbackClient);
    WTF_MAKE_NONCOPYABLE(LinearFallbackClient);
public:
    static std::unique_ptr<LinearFallbackClient, LinearFallbackClientDeleter> createIfNeeded(VM&);
    // Instead of willUnlock().
    ~LinearFallbackClient();

    // Before didLock().
    void didChangeThread();
    void didLock();
    void willUnlock();
    void didCollectGarbage();

    // For a RegExp that asks before it backtracks. The offset vector can be null.
    enum class Miss : bool { StopAsking, AskAgain };
    std::expected<MatchResult, Miss> lookUp(RegExp&, StringView subject, unsigned start, int* offsetVector);
    // After AskAgain.
    void didBacktrack();

private:
    friend class LinearFallback;

    explicit LinearFallbackClient(VM&);

    KeptString keep(StringImpl*);
    bool canLend(const StringImpl& subject) const { return m_lentSubject.get() == &subject || !m_lentSubject || !m_returnedSubject; }
    void didLend(StringImpl&);
    void takeSubjectBack(LinearRacer::MayWait);
    void willMatchHere(StringView subject, StringImpl* owner);
    std::span<const int> matchBeforeBacktracking(const MatchRequest&);

    VM& m_vm;
    RefPtr<LinearFallback> m_fallback;
    std::atomic<LinearFallbackClient*> m_previouslyLocked { nullptr };
    KeptString m_lentSubject;
    // A sample cannot release it.
    KeptString m_returnedSubject;
    KnownMatches m_knownMatches;
    // Of LinearFallback::matchHere(). Its matches share what they find out for as long as no other text can come to the address.
    struct {
        KeptString owner;
        StringView text;
        uint64_t serial { 0 };
    } m_lastSubject;
};

} } // namespace JSC::Yarr
