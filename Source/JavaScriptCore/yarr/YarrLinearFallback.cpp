#include "config.h"
#include "YarrLinearFallback.h"

#include "AOTInterruptedRegExpCode.h"
#include "AOTRemovableFeature.h"
#include "AOTRuntimeHooks.h"
#include "JSCInlines.h"
#include "MachineContext.h"
#include "RegExp.h"
#include "SweepingScope.h"
#include "YarrInlinedTest.h"
#include "YarrInterpreter.h"
#include <wtf/Hasher.h>
#include <wtf/TZoneMallocInlines.h>
#include <wtf/ThreadSpecific.h>

namespace JSC { namespace Yarr {

WTF_MAKE_TZONE_ALLOCATED_IMPL(LinearFallback);
WTF_MAKE_TZONE_ALLOCATED_IMPL(LinearFallbackClient);

// Held by a thread that looks at the VM of another that is running.
static Lock lockOfClients;
static thread_local LinearFallback* fallbackOfCurrentThread;

class LinearFallback::Owner {
public:
    Owner()
    {
        fallbackOfCurrentThread = m_fallback.ptr();
        if (Options::useRegExpLinearFallback())
            m_fallback->startSampling();
    }

    ~Owner()
    {
        m_fallback->stopSampling();
        m_fallback->m_racer.ownerWillExit();
        fallbackOfCurrentThread = nullptr;
    }

    LinearFallback& fallback() { return m_fallback; }

private:
    const Ref<LinearFallback> m_fallback { adoptRef(*new LinearFallback) };
};

class LinearFallback::BusyScope {
public:
    explicit BusyScope(LinearFallback& fallback)
        : m_isBusy(fallback.m_isBusy)
        , m_wasBusy(std::exchange(m_isBusy, true))
    {
        WTF::compilerFence();
    }

    ~BusyScope()
    {
        WTF::compilerFence();
        m_isBusy = m_wasBusy;
    }

private:
    bool& m_isBusy;
    bool m_wasBusy;
};

LinearFallback& LinearFallback::forCurrentThread()
{
    if (fallbackOfCurrentThread) [[likely]]
        return *fallbackOfCurrentThread;
    static LazyNeverDestroyed<ThreadSpecific<Owner>> owners;
    static std::once_flag onceFlag;
    std::call_once(onceFlag, [] {
        owners.construct();
    });
    return owners.get()->fallback();
}

NEVER_INLINE RunningMatch& RunningMatch::outsideVM()
{
    JSC_REMOVABLE_DEFINITION(RegExp, &RunningMatch::outsideVM);
    return LinearFallback::forCurrentThread().m_matchOutsideVM;
}

LinearFallback::LinearFallback()
    : m_racer(*this)
{
    m_matchOutsideVM.setStackLimit(Thread::currentSingleton().stack().recursionLimit(Options::reservedZoneSize()));
}

LinearFallback::~LinearFallback() = default;

auto LinearFallback::counts() const -> Counts
{
    Counts counts = m_counts;
    counts.stepsOfLinearEngine += m_racer.steps();
    counts.cpuTimeOfRacer = m_racer.cpuTime();
    counts.bytesOfMatchers = m_racer.bytesOfMatchers() + (m_runner ? m_runner->estimatedSizeInBytes() : 0);
    if (auto* client = m_client.load(std::memory_order_relaxed))
        counts.subjectsKeptAlive = client->m_knownMatches.numberOfSearches() + !!client->m_lentSubject + !!client->m_returnedSubject + !!client->m_lastSubject.owner;
    return counts;
}

// MARK: Samples

TriState LinearFallback::isInMatch()
{
    Locker locker { lockOfClients };
    auto* client = m_client.load(std::memory_order_acquire);
    if (m_matchOutsideVM.regExp() || (client && client->m_vm.m_runningMatch.regExp()))
        return TriState::True;
    if (client && (client->m_vm.hasCompiledCode() || InlinedTest::exists() || client->m_previouslyLocked.load(std::memory_order_relaxed)))
        return TriState::Indeterminate;
    return TriState::False;
}

RunningMatch* LinearFallback::runningMatch()
{
    for (auto* client = m_client.load(std::memory_order_relaxed); client; client = client->m_previouslyLocked.load(std::memory_order_relaxed)) {
        if (client->m_vm.m_runningMatch.regExp())
            return &client->m_vm.m_runningMatch;
    }
    return m_matchOutsideVM.regExp() ? &m_matchOutsideVM : nullptr;
}

static constexpr Seconds timePerCharacterOfSlowSearch = 200_ns;

// The thread changes what this reads, so that is only compared.
unsigned LinearFallback::glance()
{
    uint64_t races = m_counts.raced;
    uint64_t attacks = m_counts.answeredByLinearEngine + m_counts.givenUp;
    unsigned hash = 0;
    unsigned start = 0;
    bool isAnnounced = false;
    bool isNoticed = expectsMatch();
    {
        Locker locker { lockOfClients };
        auto* client = m_client.load(std::memory_order_acquire);
        RunningMatch& match = client && !m_matchOutsideVM.regExp() ? client->m_vm.m_runningMatch : m_matchOutsideVM;
        if (RegExp* regExp = match.regExp()) {
            StringView subject = match.subject();
            hash = computeHash(races, attacks, std::bit_cast<uintptr_t>(regExp), std::bit_cast<uintptr_t>(subject.rawCharacters()), subject.length());
            start = match.start();
            isAnnounced = true;
            isNoticed = match.isNoticed();
        } else if (client) {
            // Any other match shows only in that nothing is allocated.
            hash = computeHash(races, client->m_vm.heap.totalBytesAllocated());
        }
    }

    auto& last = m_lastGlance;
    if (attacks != std::exchange(last.attacks, attacks))
        forgiveSuspensions();
    if (races != std::exchange(last.races, races))
        last.hashOfRace = hash;
    unsigned lastStart = std::exchange(last.start, start);
    bool wasSampled = std::exchange(last.isFollowedBySample, false);
    unsigned stuckTicks = std::exchange(last.stuckTicks, 0);
    unsigned stuckTicksWithoutSample = std::exchange(last.stuckTicksWithoutSample, 0);
    if (hash != std::exchange(last.hash, hash)) {
        last.samplesWithHash = 0;
        return 0;
    }

    // A loop can look the same. If its matches are unannounced, it does so to samples, too.
    last.samplesWithHash += wasSampled;
    if (start < lastStart || (start == lastStart && wasSampled && !isNoticed) || (!isAnnounced && last.samplesWithHash > 3))
        last.hashesOfLoops[isAnnounced] = hash;
    if (!(isAnnounced && isNoticed) && (hash == last.hashesOfLoops[isAnnounced] || timePerCharacterOfSlowSearch * (start - lastStart) > interval()))
        return 0;
    last.stuckTicks = stuckTicks + 1;
    last.stuckTicksWithoutSample = wasSampled ? 0 : stuckTicksWithoutSample + 1;

    // The racer asks for a sample when it is ready.
    if (m_racer.isMakingRoom() || (hash == last.hashOfRace && (m_racer.isRunning() || m_racer.hasDeclined()))) {
        m_racer.noteThatRaceIsWanted();
        if (m_racer.needsWaking())
            m_racer.wake();
        return 0;
    }
    return last.stuckTicks;
}

auto LinearFallback::sample(PlatformRegisters& registers) -> SampleResult
{
    if (m_isBusy)
        return { };
    m_lastGlance.isFollowedBySample = true;
#if ENABLE(AOT)
    for (auto* client = m_client.load(std::memory_order_relaxed); client; client = client->m_previouslyLocked.load(std::memory_order_relaxed))
        AOT::announceMatchOnFlatProgram(client->m_vm);
#endif
    bool changesRegisters = false;
    if (RunningMatch* match = runningMatch())
        changesRegisters = sampleRunningMatch(*match, registers);
    else if (!m_noticed || !m_noticed->isAnnounced)
        changesRegisters = sampleUnannounced(registers);
    return { changesRegisters, m_needsToWakeRacer.exchange(false) };
}

bool LinearFallback::sampleRunningMatch(RunningMatch& match, PlatformRegisters& registers)
{
    RegExp& regExp = *match.regExp();
    notice(match, regExp);
    if (!needsSafePoint())
        return false;
    if (!match.isInMachineCode()) {
        setInterpreterTraps(*regExp.m_regExpBytecode);
        return false;
    }
    if (!shouldStopAtSafePoint())
        return false;

#if ENABLE(YARR_JIT) && (OS(WINDOWS) || HAVE(MACHINE_CONTEXT))
    auto pc = MachineContext::instructionPointer(registers);
    if (void* exit = pc ? regExp.m_regExpJITCode->exitFrom(pc->untaggedPtr()) : nullptr) {
        m_noticed->answer = answerOfRacer();
        MachineContext::setInstructionPointer(registers, CodePtr<CFunctionPtrTag>::fromUntaggedPtr(exit));
        return true;
    }
#else
    UNUSED_PARAM(registers);
#endif
#if ENABLE(AOT)
    if (auto code = AOT::InterruptedRegExpCode::find(registers); code && code->canReturn()) {
        m_noticed->answer = answerOfRacer();
        code->returnWithoutAnswer();
        return true;
    }
#endif
    sampleAgainSoon();
    return false;
}

bool LinearFallback::sampleUnannounced(PlatformRegisters& registers)
{
    if (auto* test = InlinedTest::find(registers)) {
        SampledMatch match = test->match(registers);
        if (!noticeUnannounced(match))
            return false;
        std::array<int, 2> bounds;
        takeUnannouncedAnswer(match, bounds);
        test->end(registers, bounds);
        return true;
    }
#if ENABLE(AOT)
    if (auto code = AOT::InterruptedRegExpCode::find(registers))
        return sampleCodeCalledByStub(*code);
    for (auto* client = m_client.load(std::memory_order_relaxed); client; client = client->m_previouslyLocked.load(std::memory_order_relaxed)) {
        if (AOT::askMatchInPlaceToPoll(client->m_vm, registers))
            return false;
    }
#endif
    forgetMatch();
    return false;
}

#if ENABLE(AOT)
bool LinearFallback::sampleCodeCalledByStub(AOT::InterruptedRegExpCode& code)
{
    auto match = code.markMatchOfStub();
    if (!match) {
        if (m_race)
            sampleAgainSoon();
        return false;
    }
    if (!noticeUnannounced(*match))
        return code.isMatcher();
    if (code.isMatcher()) {
        std::array<int, 2> bounds { };
        takeUnannouncedAnswer(*match, bounds);
        code.returnFromMatcher(bounds);
    } else
        code.returnWithoutAnswer();
    return true;
}
#endif

void LinearFallback::sampleAgainSoon()
{
    if (!m_noticed)
        return;
    m_noticed->delayOfRetry += interval() / 16;
    if (m_noticed->delayOfRetry < interval())
        sampleAgainAfter(m_noticed->delayOfRetry);
}

bool shouldStopAtTrap()
{
    LinearFallback* fallback = fallbackOfCurrentThread;
    RunningMatch* match = fallback ? fallback->runningMatch() : nullptr;
    if (!match || !match->isNoticed())
        return false;
    LinearFallback::BusyScope busyScope { *fallback };
    if (fallback->needsSafePoint() && fallback->shouldStopAtSafePoint())
        fallback->m_noticed->answer = fallback->answerOfRacer();
    fallback->wakeRacerIfNeeded();
    return !fallback->m_noticed->answer.empty();
}

// MARK: What they have found

MatchRequest MatchRequest::create(const RegExp& regExp, StringView subject, unsigned start, bool needsCaptures)
{
    const String& source = regExp.pattern();
    return { source.is8Bit() ? StringView(source.span8()) : StringView(source.span16()), regExp.flags(), { subject.rawCharacters(), subject.length(), subject.is8Bit() }, start, needsCaptures };
}

static StringImpl* ownerOf(StringView subject, JSString* string)
{
    if (string && string->isSubstring())
        string = static_cast<JSRopeString*>(string)->substringBase();
    StringImpl* owner = string ? string->tryGetValueImpl() : nullptr;
    if (!owner)
        return nullptr;
    auto bytes = owner->is8Bit() ? asBytes(owner->span8()) : asBytes(owner->span16());
    size_t offset = std::bit_cast<uintptr_t>(subject.rawCharacters()) - std::bit_cast<uintptr_t>(bytes.data());
    return offset <= bytes.size() && subject.sizeInBytes() <= bytes.size() - offset ? owner : nullptr;
}

void LinearFallback::notice(RunningMatch& match, RegExp& regExp)
{
    auto request = MatchRequest::create(regExp, match.subject(), match.start(), match.goal() == RunningMatch::Goal::Captures);
    notice({ request, &regExp, match.string(), triState(match.isNoticed()) }, &match == &m_matchOutsideVM ? nullptr : regExp.vm().linearFallbackClient(), true);
    match.setIsNoticed(true);
}

LinearFallbackClient* LinearFallback::onlyClient()
{
    auto* client = m_client.load(std::memory_order_relaxed);
    return client && !client->m_previouslyLocked.load(std::memory_order_relaxed) ? client : nullptr;
}

bool LinearFallback::noticeUnannounced(const SampledMatch& match)
{
    notice(match, onlyClient(), false);
    expectMatchAtNextSample();
    bool shouldStop = needsSafePoint() && shouldStopAtSafePoint();
    // The next match adopts the list, or finds that the search is past it.
    if (match.regExp && match.regExp->hasCode() && m_race && m_race->search && m_racer.answers() && m_racer.isFor(match.request))
        match.regExp->setAsksFallback(true);
    return shouldStop;
}

void LinearFallback::notice(const SampledMatch& match, LinearFallbackClient* client, bool isAnnounced)
{
    const MatchRequest& request = match.request;
    MonotonicTime now = MonotonicTime::now();
    bool isNew = !m_noticed || match.isSameAsLast == TriState::False || !m_noticed->request.hasOperandsOf(request) || m_noticed->request.start != request.start;
    if (isNew) {
        forgetMatch();
        m_noticed = Noticed { request, isAnnounced, now };
    }
    m_noticed->request = request;
    m_noticed->client = client;
    m_noticed->ownerOfSubject = client ? ownerOf(request.subject, match.string) : nullptr;
    // A sample stands for the time since the last.
    Seconds timeBetweenSamples = !isNew && match.isSameAsLast == TriState::True ? interval() : m_racer.patience().value_or(interval());
    Seconds weight = std::min(now - std::exchange(m_timeOfLastNotice, now), timeBetweenSamples * 1.25 + interval() * m_lastGlance.stuckTicksWithoutSample);
    m_noticed->search = (m_noticed->ownerOfSubject && match.regExp) || m_noticed->isOutsideVM() ? noticeSearch(request, isNew, weight) : nullptr;
    if (m_noticed->search && m_noticed->search->hasAdvanced && m_noticed->search->evidence)
        m_timeOfLastSlowSearch = now;
    if (!m_race || !m_noticed->answer.empty())
        return;

    bool isOver = m_racer.hasLostSubject();
    if (m_noticed->hasBegunRace || (m_race->search && m_racer.isFor(request)))
        m_racer.noteThatRaceIsWanted();
    else
        isOver |= !m_racer.isRaceWanted();
    // This match can need the racer more than an earlier one of its search, or another search.
    if (!m_noticed->hasBegunRace && (m_racer.hasDeclined() || now - m_noticed->time >= std::max(interval() * 0.75, (now - m_race->beginning) / 2)))
        isOver |= answerOfRacer().empty();
    if (isOver)
        endRace(Outcome::Lost);
}

auto LinearFallback::noticeSearch(const MatchRequest& request, bool isNewMatch, Seconds weight) -> Search*
{
    // So few matches are raced one by one, if they are worth it.
    constexpr unsigned leastLength = 256;
    if (request.subject.length() < leastLength)
        return nullptr;

    auto found = std::ranges::find_if(m_searches, [&](auto& search) { return search.last.hasOperandsOf(request); });
    if (found == m_searches.end()) {
        Search* search;
        do
            search = &m_searches[m_nextSearch++ % m_searches.size()];
        while (m_race && m_race->search == search);
        return &(*search = { request });
    }

    // Samples of a loop of short searches have increasing starts by chance, but not many in a row.
    Search& search = *found;
    if (request.start < search.last.start || (isNewMatch && request.start == search.last.start && !search.hasAdvanced))
        return &(search = { .last = request, .intervalsOfEvidenceNeeded = std::min(search.intervalsOfEvidenceNeeded * 2, 8u) });
    // A stub has left it to the runtime, or a lexer has looked before it reads. It can also be a loop.
    if (isNewMatch && request.start == search.last.start)
        return &search;

    unsigned previousStart = std::max(search.last.start, search.endOfLastList);
    Seconds excess = weight - timePerCharacterOfSlowSearch * (request.start - std::min(request.start, previousStart));
    search.last.start = request.start;
    search.hasAdvanced |= isNewMatch;
    search.age += weight;
    search.evidence = std::max(0_s, search.evidence + excess);
    return &search;
}

void LinearFallback::forgetMatch()
{
    if (m_race && !m_race->search)
        endRace(Outcome::Lost);
    m_noticed = std::nullopt;
}

// MARK: Races

bool LinearFallback::isInTrial() const
{
    return m_trial && m_noticed->isAnnounced && m_trial->request.hasOperandsOf(m_noticed->request) && m_trial->request.start == m_noticed->request.start;
}

std::span<const int> LinearFallback::answerOfRacer()
{
    if (isInTrial())
        return m_noticed->givenUp != GivenUp::No || MonotonicTime::now() >= m_trial->end ? m_trial->answer.span() : m_noticed->answer;
    MatchList* answers = m_race ? m_racer.answers() : nullptr;
    if (!answers || !m_noticed->answer.empty())
        return m_noticed->answer;
    if ((m_noticed->isAnnounced && m_noticed->hasBegunRace) || m_racer.isFor(m_noticed->request))
        return answers->find(m_noticed->request.start);
    // Another text has come to the same address.
    if (m_noticed->hasBegunRace)
        endRace(Outcome::Lost);
    return { };
}

static Seconds timeOfHeadStart()
{
    return Seconds::fromMilliseconds(Options::regExpHeadStart());
}

double LinearFallback::timeShare() const
{
    return hasOutlivedBacktracking() ? 1 : Options::regExpLinearEngineTimeShare();
}

// With a trial for every other one.
static constexpr Seconds timeOfLookUp = 60_ns;

size_t LinearFallback::missesPaidForBy(Seconds time) const
{
    return 2 + static_cast<size_t>(time * timeShare() / timeOfLookUp);
}

// A race costs this thread two interruptions, and what has to be copied. It begins when that is a small part of the time that slow matches have taken.
std::optional<LinearRacer::Plan> LinearFallback::planRace() const
{
    const MatchRequest& request = m_noticed->request;
    if (request.start > request.subject.length() || isInTrial())
        return std::nullopt;

    LinearRacer::Plan plan;
    plan.age = MonotonicTime::now() - m_noticed->time;
    plan.debt = m_hasTakenHeadStart ? timeOfHeadStart() : 0_s;
    if (m_noticed->ownerOfSubject && m_noticed->client->canLend(*m_noticed->ownerOfSubject))
        plan.lender = m_noticed->client;

    // Samples do not come exactly an interval apart.
    Seconds slack = interval() / 4;
    constexpr Seconds timeToCopyByte = 0.16_ns;
    size_t bytesToCopy = static_cast<size_t>(request.source.sizeInBytes()) + (plan.lender ? 0 : request.subject.sizeInBytes());
    Seconds timeThatPaysForCopy = timeToCopyByte * bytesToCopy / timeShare();
    Search* search = plan.lender || m_noticed->isOutsideVM() ? m_noticed->search : nullptr;
    if (search && search->hasAdvanced && search->evidence + slack >= interval() * search->intervalsOfEvidenceNeeded + timeThatPaysForCopy) {
        plan.age = search->age;
        plan.maxMatches = missesPaidForBy(search->evidence) + static_cast<size_t>(search->creditForNextList() / timeOfLookUp);
        plan.credit = std::max(search->evidence - interval(), 0_s) * timeShare() + search->creditForNextList();
        return plan;
    }

    auto patience = m_racer.patience();
    if (!patience && plan.age + m_evidence + slack < interval())
        return std::nullopt;
    if (plan.age + patience.value_or(LinearRacer::leastPatience) < timeThatPaysForCopy)
        return std::nullopt;
    return plan;
}

bool LinearFallback::needsSafePoint()
{
    return !answerOfRacer().empty() || (m_race ? m_racer.needsWaking() : !m_racer.isMakingRoom() && planRace());
}

// The thread is in the machine code of a pattern or at a trap of an interpreter, so it holds no lock that waking the racer needs.
bool LinearFallback::shouldStopAtSafePoint()
{
    if (!answerOfRacer().empty())
        return true;
    m_needsToWakeRacer.store(true);
    auto plan = m_race ? std::nullopt : planRace();
    if (!plan || !m_racer.tryBegin(m_noticed->request, *plan))
        return false;

    if (plan->lender)
        m_noticed->client->didLend(*m_noticed->ownerOfSubject);
    m_race = Race { MonotonicTime::now() };
    if (Search* search = plan->maxMatches > 1 ? m_noticed->search : nullptr) {
        Seconds evidence = std::exchange(search->evidence, 0_s);
        bool hasSavedLittle = search->endOfLastList && !search->hasOutlivedBacktracking && search->savings < evidence * timeShare();
        m_race->search = search;
        m_race->missesPaidFor = missesPaidForBy(evidence);
        m_race->followsUselessList = hasSavedLittle || m_noticed->request.start < search->endOfLastList;
        search->savings = std::max(search->savings - search->priceOfNextList, 0_s);
    }
    if (hasOutlivedBacktracking())
        m_racer.makeRaceFree();
    m_noticed->hasBegunRace = true;
    m_hasTakenHeadStart = false;
    m_evidence = 0_s;
    ++m_counts.raced;
    return false;
}

void LinearFallback::wakeRacerIfNeeded()
{
    if (m_needsToWakeRacer.exchange(false))
        m_racer.wake();
}

void LinearFallback::endRace(Outcome outcome)
{
    if (Search* search = std::exchange(m_race, std::nullopt)->search) {
        search->intervalsOfEvidenceNeeded = std::min(search->intervalsOfEvidenceNeeded * 2, 64u);
        search->evidence = 0_s;
    }
    if (m_noticed)
        m_noticed->hasBegunRace = false;
    if (m_racer.end(outcome))
        m_endOfHeadStart = MonotonicTime::now() + timeOfHeadStart();
    m_weightOfEvidence = outcome == Outcome::Won ? 1 : std::max(m_weightOfEvidence / 2, 1.0 / 16);
}

bool LinearFallback::hasHeadStart()
{
    if (m_endOfHeadStart && m_endOfHeadStart <= MonotonicTime::now())
        m_endOfHeadStart = { };
    return !!m_endOfHeadStart;
}

// MARK: Answers

MatchResult LinearFallback::takeAnswer(std::span<const int> answer, int* offsetVector)
{
    ++m_counts.answeredByLinearEngine;
    if (offsetVector)
        memcpySpan(unsafeMakeSpan(offsetVector, answer.size()), answer);
    return answer[0] < 0 ? MatchResult::failed() : MatchResult(answer[0], answer[1]);
}

std::optional<MatchResult> LinearFallback::finish(RunningMatch& match, RegExp& regExp, int* offsetVector)
{
    ASSERT(!match.regExp() && match.isNoticed() && m_noticed->isAnnounced);
    BusyScope busyScope { *this };
    match.setIsNoticed(false);
    bool wasSlow = MonotonicTime::now() - m_noticed->time >= LinearRacer::leastPatience;

    auto answer = m_noticed->givenUp != GivenUp::No ? takeLastTurn() : m_noticed->answer;
    auto result = answer.empty() ? std::nullopt : std::optional { takeAnswer(answer, offsetVector) };

    bool isAnswered = result || (m_noticed->hasReachedLimit && m_noticed->givenUp == GivenUp::No);
    if (isAnswered && m_noticed->paysForHeadStart)
        m_endOfHeadStart = MonotonicTime::now() + timeOfHeadStart();

    auto* client = m_noticed->client;
    if (!m_race) {
        if (wasSlow && !m_racer.patience())
            m_evidence += interval() * m_weightOfEvidence;
    } else if (!m_race->search || (client && !m_racer.hasBorrowedSubject()))
        endRace(m_noticed->answer.empty() ? Outcome::Lost : Outcome::Won);
    else if (client && regExp.hasCode() && adoptList(*client, regExp, m_noticed->request))
        regExp.setAsksFallback(true);
    // Of the rules of a lexer that reach a limit, only one gets the sample. The head start is for all.
    if (client && isAnswered && regExp.hasCode() && (hasHeadStart() || (m_noticed->hasReachedLimit && m_hasSampledMatchThatReachedLimit)))
        regExp.setAsksFallback(true);
    m_noticed = std::nullopt;
    if (client)
        client->m_returnedSubject = nullptr;
    return result;
}

bool LinearFallback::adoptList(LinearFallbackClient& client, RegExp& regExp, const MatchRequest& request)
{
    MatchList* list = m_race && m_race->search ? m_racer.answers() : nullptr;
    if (!list || !m_racer.isFor(request) || !m_racer.hasBorrowedSubjectFrom(client))
        return false;

    Search& search = *m_race->search;
    bool isAhead = list->lastStart() >= request.start;
    bool followsUselessList = m_race->followsUselessList;
    if (isAhead) {
        bool needsTrials = request.start >= search.endOfLastList && !search.hasOutlivedBacktracking;
        search.endOfLastList = std::max(list->end(), list->lastStart());
        double growth = std::min(8.0, 1.25 * (request.subject.length() - search.endOfLastList) / (search.endOfLastList - request.start + 1));
        search.priceOfNextList = needsTrials ? std::max(m_racer.costOfAnswers(), timeOfLookUp * list->size()) * growth : 0_s;
        MatchRequest operands = request;
        operands.needsCaptures = m_racer.findsCaptures();
        client.m_knownMatches.add({ operands, client.keep(regExp.pattern().impl()), client.keep(client.m_lentSubject.get()), WTF::move(*list), m_race->missesPaidFor });
    }
    endRace(m_noticed && m_noticed->hasBegunRace && !m_noticed->answer.empty() ? Outcome::Won : Outcome::Lost);
    if (isAhead && !followsUselessList)
        search.intervalsOfEvidenceNeeded = 1;
    return isAhead;
}

ALWAYS_INLINE bool LinearFallback::tryBeginTrial(const MatchRequest& request, std::span<const int> answer)
{
    auto search = std::ranges::find_if(m_searches, [&](auto& search) { return search.savings < search.priceOfNextList && search.last.hasOperandsOf(request); });
    if (search == m_searches.end()) [[likely]]
        return false;
    if (!m_coin)
        m_coin.emplace();
    if (m_coin->get() < 0.5)
        return false;
    MonotonicTime now = MonotonicTime::now();
    m_trial = Trial { &*search, request, Vector<int, 8>(answer), now, now + (search->priceOfNextList - search->savings) * 2 };
    return true;
}

// Nothing keeps its subjects alive, so a list stays with the racer, which has a copy. They are short enough to compare for each match.
std::optional<MatchResult> LinearFallback::lookUpOutsideVM(RegExp& regExp, StringView subject, unsigned start, int* offsetVector)
{
    BusyScope busyScope { *this };
    MatchList* list = m_race && m_race->search ? m_racer.answers() : nullptr;
    if (!list) [[likely]]
        return std::nullopt;

    auto answer = m_racer.isFor(MatchRequest::create(regExp, subject, start, !!offsetVector)) ? list->find(start) : std::span<const int> { };
    if (answer.empty()) {
        endRace(Outcome::Lost);
        return std::nullopt;
    }
    m_racer.didPickUpAnswers();
    return takeAnswer(answer, offsetVector);
}

void LinearFallback::takeUnannouncedAnswer(const SampledMatch& match, std::span<int> output)
{
    auto answer = answerOfRacer();
    takeAnswer(answer.first(std::min(output.size(), answer.size())), output.data());
    m_racer.didPickUpAnswers();
    if (!m_race->search) {
        if (match.isSameAsLast == TriState::True) {
            endRace(Outcome::Won);
            if (m_noticed->client && match.regExp && match.regExp->hasCode() && hasHeadStart())
                match.regExp->setAsksFallback(true);
        } else if (m_racer.hasBorrowedSubject()) {
            // If it is a loop, this is the only race for it.
            return;
        }
    }
    forgetMatch();
}

bool LinearFallback::pollUnannounced(const SampledMatch& match, std::span<int> output)
{
    BusyScope busyScope { *this };
    bool isAnswered = noticeUnannounced(match);
    if (isAnswered)
        takeUnannouncedAnswer(match, output);
    wakeRacerIfNeeded();
    return isAnswered;
}

// MARK: The engine on this thread

std::span<const int> LinearFallback::matchHere(const MatchRequest& request, int64_t maxSteps, NOESCAPE const Invocable<bool()> auto& mayGoOn)
{
    if (!m_runner)
        m_runner = makeUnique<LinearRunner>();
    m_hasUsedRunnerSinceCollection = true;
    m_runner->begin(request, m_serialOfSubject);
    auto progress = LinearRunner::Progress::NeedsMore;
    while (progress == LinearRunner::Progress::NeedsMore && mayGoOn())
        progress = m_runner->advance(maxSteps);
    m_counts.stepsOfLinearEngine += m_runner->takeSteps();
    return progress == LinearRunner::Progress::Answered ? m_runner->answer() : std::span<const int> { };
}

std::span<const int> LinearFallback::takeHeadStart(const MatchRequest& request)
{
    m_hasTakenHeadStart = true;
    bool isFirstSlice = true;
    auto answer = matchHere(request, std::numeric_limits<int64_t>::max(), [&] {
        if (!std::exchange(isFirstSlice, false) && !hasHeadStart())
            return false;
        Seconds time = m_runner->timeOfCompilation();
        if (time > m_timeOfUnusedHeadStarts) {
            m_timeOfUnusedHeadStarts += std::max(std::exchange(m_endOfHeadStart, { }) - MonotonicTime::now(), 0_s);
            return false;
        }
        m_timeOfUnusedHeadStarts -= time;
        return true;
    });
    m_counts.answeredInHeadStart += !answer.empty();
    return answer;
}

// MARK: Giving up

void didGiveUpMatch(GivenUp when)
{
    LinearFallback* fallback = fallbackOfCurrentThread;
    if (RunningMatch* match = fallback ? fallback->runningMatch() : nullptr)
        fallback->didGiveUp(*match, *match->regExp(), when);
}

void didMatchBehindLimit()
{
    LinearFallback* fallback = Options::useRegExpLinearFallback() ? fallbackOfCurrentThread : nullptr;
    if (RunningMatch* match = fallback ? fallback->runningMatch() : nullptr) {
        LinearFallback::BusyScope busyScope { *fallback };
        fallback->didReachLimit(*match, *match->regExp());
    }
}

void LinearFallback::didReachLimit(RunningMatch& match, RegExp& regExp)
{
    if (match.isNoticed()) {
        // Each sample but the first stands for an interval of such matches, and a head start is about the share of that.
        m_noticed->paysForHeadStart = std::exchange(m_hasSampledMatchThatReachedLimit, true);
    } else
        notice(match, regExp);
    m_noticed->hasReachedLimit = true;
}

bool LinearFallback::takesLastTurns() const
{
    return Options::useRegExpLinearFallback() && (Options::useRegExpLastTurn() || m_expectsMatch);
}

void LinearFallback::didGiveUp(RunningMatch& match, RegExp& regExp, GivenUp when)
{
    BusyScope busyScope { *this };
    if (!match.isNoticed() && !takesLastTurns() && !m_trial) {
        ++m_counts.givenUp;
        return;
    }
    didReachLimit(match, regExp);
    m_noticed->givenUp = when;
}

bool LinearFallback::didGiveUpUnannounced(const SampledMatch& match, std::span<int> output)
{
    BusyScope busyScope { *this };
    notice(match, onlyClient(), false);
    if (m_noticed->hasBegunRace && !m_racer.isFor(match.request))
        endRace(Outcome::Lost);
    auto answer = takeLastTurn();
    if (!answer.empty())
        takeAnswer(answer.first(std::min(output.size(), answer.size())), output.data());
    forgetMatch();
    return !answer.empty();
}

std::span<const int> LinearFallback::takeLastTurn()
{
    const MatchRequest& request = m_noticed->request;
    auto answer = answerOfRacer();
    if (answer.empty() && takesLastTurns() && request.start <= request.subject.length()) {
        constexpr int64_t stepsPerCharacter = 64;
        int64_t maxSteps = stepsPerCharacter * (request.subject.length() + 1);
        if (m_expectsMatch)
            maxSteps += Options::regExpStepsOfLastTurn() + m_racer.mostStepsOfAnswer();
        else
            maxSteps += m_noticed->givenUp == GivenUp::Early ? Options::regExpStepsOfEarlyLastTurn() : Options::regExpStepsOfLastTurn();
        if (m_noticed->hasBegunRace && !m_race->search && m_racer.waitForAnswer(maxSteps))
            answer = answerOfRacer();
        else {
            if (m_noticed->ownerOfSubject)
                m_noticed->client->willMatchHere(request.subject, m_noticed->ownerOfSubject);
            else
                ++m_serialOfSubject;
            answer = matchHere(request, maxSteps, [] { return true; });
            // The same match is to get the same answer again, not to go on from here.
            m_serialOfSubject += answer.empty();
        }
    }
    bool wasBacktrackingWrong = m_noticed->answer.empty() && !answer.empty() && answer[0] >= 0;
    if (wasBacktrackingWrong)
        m_endOfHeadStart = MonotonicTime::now() + timeOfHeadStart();
    if (Search* search = m_noticed->search; search && wasBacktrackingWrong) {
        search->hasOutlivedBacktracking = true;
        search->priceOfNextList = 0_s;
        if (m_race && m_race->search == search)
            m_racer.makeRaceFree();
    }
    m_counts.givenUp += answer.empty();
    return answer;
}

// MARK: LinearFallbackClient

std::unique_ptr<LinearFallbackClient, LinearFallbackClientDeleter> LinearFallbackClient::createIfNeeded(VM& vm)
{
#if ENABLE(AOT)
    // What the compiler works out with a VM must not depend on who wins a race.
    if (isFeatureRemoved(RemovableFeature::RegExp) || AOT::RuntimeHooks::isInNoHelperThreadsScope())
        return nullptr;
#endif
    return { new LinearFallbackClient(vm), { } };
}

NEVER_INLINE void LinearFallbackClientDeleter::operator()(LinearFallbackClient* client) const
{
    JSC_REMOVABLE_DEFINITION(RegExp, &LinearFallbackClientDeleter::operator());
    delete client;
}

LinearFallbackClient::LinearFallbackClient(VM& vm)
    : m_vm(vm)
{
}

LinearFallbackClient::~LinearFallbackClient()
{
    {
        Locker locker { lockOfClients };
        willUnlock();
    }
    takeSubjectBack(LinearRacer::MayWait::Yes);
}

NEVER_INLINE void LinearFallbackClient::didChangeThread()
{
    JSC_REMOVABLE_DEFINITION(RegExp, &LinearFallbackClient::didChangeThread);
    takeSubjectBack(LinearRacer::MayWait::Yes);
    m_fallback = &LinearFallback::forCurrentThread();
    m_lastSubject = { };
}

void LinearFallbackClient::didLock()
{
    m_previouslyLocked.store(m_fallback->m_client.load(std::memory_order_relaxed), std::memory_order_relaxed);
    m_fallback->m_client.store(this, std::memory_order_release);
}

void LinearFallbackClient::willUnlock()
{
    for (auto* link = &m_fallback->m_client; auto* client = link->load(std::memory_order_relaxed); link = &client->m_previouslyLocked) {
        if (client == this)
            return link->store(m_previouslyLocked.load(std::memory_order_relaxed), std::memory_order_relaxed);
    }
}

KeptString LinearFallbackClient::keep(StringImpl* string)
{
    return { RefPtr { string }.leakRef(), { &m_vm.heap } };
}

void KeptStringDeleter::operator()(StringImpl* string) const
{
    SweepingScope sweepingScope { *heap };
    string->deref();
}

void LinearFallbackClient::didLend(StringImpl& subject)
{
    if (m_lentSubject.get() == &subject)
        return;
    if (m_lentSubject)
        std::swap(m_lentSubject, m_returnedSubject);
    ASSERT(!m_lentSubject);
    m_lentSubject = keep(&subject);
}

void LinearFallbackClient::takeSubjectBack(LinearRacer::MayWait mayWait)
{
    if (m_lentSubject && m_fallback->m_racer.returnSubject(*this, mayWait))
        m_lentSubject = nullptr;
}

NEVER_INLINE void LinearFallbackClient::didCollectGarbage()
{
    JSC_REMOVABLE_DEFINITION(RegExp, &LinearFallbackClient::didCollectGarbage);
    m_knownMatches.didCollectGarbage();
    m_returnedSubject = nullptr;
    if (m_fallback != fallbackOfCurrentThread) {
        m_lastSubject = { };
        return takeSubjectBack(LinearRacer::MayWait::No);
    }

    LinearFallback& fallback = *m_fallback;
    LinearFallback::BusyScope busyScope { fallback };
    // The next race of a search goes on with what is known about its subject.
    if (!m_knownMatches.numberOfSearches() && MonotonicTime::now() - fallback.m_timeOfLastSlowSearch > std::max(LinearFallback::interval() * 16, 100_ms))
        takeSubjectBack(LinearRacer::MayWait::No);
    if (!std::exchange(fallback.m_hasUsedRunnerSinceCollection, false))
        fallback.m_runner = nullptr;
    if (!fallback.m_runner || m_lastSubject.serial != fallback.m_serialOfSubject)
        m_lastSubject = { };
}

void LinearFallbackClient::willMatchHere(StringView subject, StringImpl* owner)
{
    if (!m_lastSubject.owner || m_lastSubject.serial != m_fallback->m_serialOfSubject || !MatchRequest::isSame(m_lastSubject.text, subject))
        m_lastSubject = { keep(owner), subject, ++m_fallback->m_serialOfSubject };
}

std::span<const int> LinearFallbackClient::matchBeforeBacktracking(const MatchRequest& request)
{
    LinearFallback& fallback = *m_fallback;
    bool isForced = Options::forceRegExpLinearEngine();
    if (request.start > request.subject.length() || !(isForced || fallback.hasHeadStart()))
        return { };
    willMatchHere(request.subject, ownerOf(request.subject, m_vm.m_runningMatch.string()));
    return isForced ? fallback.matchHere(request, std::numeric_limits<int64_t>::max(), [] { return true; }) : fallback.takeHeadStart(request);
}

auto LinearFallbackClient::lookUp(RegExp& regExp, StringView subject, unsigned start, int* offsetVector) -> std::expected<MatchResult, Miss>
{
    LinearFallback& fallback = *m_fallback;
    auto request = MatchRequest::create(regExp, subject, start, !!offsetVector);
    auto answer = m_knownMatches.find(request);
    LinearFallback::BusyScope busyScope { fallback };
    if (!answer || answer->empty()) [[unlikely]] {
        if (fallback.adoptList(*this, regExp, request))
            answer = m_knownMatches.find(request);
        Miss miss = answer || Options::forceRegExpLinearEngine() ? Miss::AskAgain : Miss::StopAsking;
        if (!answer || answer->empty())
            answer = matchBeforeBacktracking(request);
        if (answer->empty())
            return makeUnexpected(miss);
    } else if (fallback.tryBeginTrial(request, *answer))
        return makeUnexpected(Miss::AskAgain);
    return fallback.takeAnswer(*answer, offsetVector);
}

void LinearFallbackClient::didBacktrack()
{
    auto& trial = m_fallback->m_trial;
    if (!trial) [[likely]]
        return;
    LinearFallback::BusyScope busyScope { *m_fallback };
    trial->search->savings += (MonotonicTime::now() - trial->beginning) / 2 - timeOfLookUp;
    trial = std::nullopt;
}

} } // namespace JSC::Yarr
