#include "config.h"
#include "YarrLinearRacer.h"

#include "Options.h"
#include "YarrLinearFallback.h"
#include "YarrLinearMatcher.h"
#include <wtf/StackPointer.h>
#include <wtf/TZoneMallocInlines.h>

namespace JSC { namespace Yarr {

WTF_MAKE_TZONE_ALLOCATED_IMPL(LinearRunner);

LinearRunner::LinearRunner() = default;
LinearRunner::~LinearRunner() = default;

void LinearRunner::begin(const MatchRequest& request, uint64_t serialOfSubject)
{
    if (std::exchange(m_serialOfSubject, serialOfSubject) != serialOfSubject) {
        for (auto& matcher : m_matchers)
            matcher->forgetSubject();
    }
    m_request = request;
    chooseMatcher();
    beginNext(request.start);
}

void LinearRunner::chooseMatcher()
{
    size_t index = m_matchers.reverseFindIf([&](auto& matcher) { return matcher->isFor(m_request.source, m_request.flags); });
    if (index == notFound)
        m_matchers.append(makeUnique<LinearMatcher>(m_request.source, m_request.flags));
    else if (auto rest = m_matchers.mutableSpan().subspan(index); rest.size() > 1)
        std::ranges::rotate(rest, rest.begin() + 1);
    else
        return;

    constexpr size_t maxMatchers = 128;
    size_t size = 0;
    for (size_t i = m_matchers.size() - 1; i--;) {
        size += m_matchers[i]->estimatedSizeInBytes();
        if (size > Options::regExpLinearMemoryLimit() || m_matchers.size() - i > maxMatchers)
            return m_matchers.removeAt(0, i + 1);
    }
}

void LinearRunner::beginNext(unsigned start)
{
    m_request.start = start;
    m_matchers.last()->beginMatch(m_request.subject.length(), start, m_request.needsCaptures);
}

Seconds LinearRunner::timeOfCompilation() const
{
    constexpr Seconds timeOfStep = 4_ns;
    return timeOfStep * m_matchers.last()->stepsOfCompilation();
}

size_t LinearRunner::estimatedSizeInBytes() const
{
    size_t size = 0;
    for (auto& matcher : m_matchers)
        size += matcher->estimatedSizeInBytes();
    return size;
}

auto LinearRunner::advance(int64_t maxSteps) -> Progress
{
    auto& matcher = *m_matchers.last();
    if (matcher.stepsOfCompilation())
        return matcher.compile() ? Progress::NeedsMore : Progress::Declined;

    // Once it is known that there is a match, "no match" is known to be wrong. That is worth more steps.
    int64_t stepsBefore = matcher.stepsOfMatch();
    if (stepsBefore / (matcher.knowsThereIsMatch() ? 16 : 1) >= maxSteps)
        return Progress::Declined;
    constexpr unsigned stepsPerSlice = 1 << 13;
    auto result = matcher.advance(m_request.subject, Options::regExpStepsPerSliceForTesting() ? Options::regExpStepsPerSliceForTesting() : stepsPerSlice, m_answer);
    m_steps += matcher.stepsOfMatch() - stepsBefore;
    if (result == JSRegExpResult::ErrorHitLimit)
        return Progress::NeedsMore;
    return result == JSRegExpResult::ErrorNoMemory ? Progress::Declined : Progress::Answered;
}

static constexpr Seconds timeOfTurn = 100_us;

LinearRacer::LinearRacer(LinearFallback& fallback)
    : m_fallback(fallback)
{
}

LinearRacer::~LinearRacer() = default;

bool LinearRacer::tryBegin(const MatchRequest& request, const Plan& plan)
{
    if (!changeState(State::Idle, State::Filling))
        return false;
    m_plan = plan;
    m_beginningOfRace = MonotonicTime::now();
    m_stepsAwaited.store(0);
    m_isRaceFree.store(false);
    size_t offsetOfSubject = roundUpToMultipleOf<sizeof(char16_t)>(static_cast<size_t>(request.source.sizeInBytes()));
    m_sizeNeeded = offsetOfSubject + (plan.lender ? 0 : request.subject.sizeInBytes());
    if (m_buffer.size() < m_sizeNeeded) {
        m_state.store(State::NeedsRoom);
        return false;
    }

    auto copy = [&](size_t offset, StringView text) -> StringView {
        auto place = m_buffer.mutableSpan().subspan(offset);
        memcpySpan(place, unsafeMakeSpan(static_cast<const uint8_t*>(text.rawCharacters()), text.sizeInBytes()));
        return { place.data(), text.length(), text.is8Bit() };
    };
    if (m_lender.exchange(plan.lender) != plan.lender || !plan.lender || !MatchRequest::isSame(m_request.subject, request.subject)) {
        ++m_serialOfSubject;
        m_stepsBeforeSubject.store(steps());
    }
    m_request = request;
    m_request.source = copy(0, request.source);
    if (!plan.lender)
        m_request.subject = copy(offsetOfSubject, request.subject);
    m_areAnswersPickedUp.store(false);
    m_isRaceWorthWinning.store(false);
    m_timeOfLastNote.store(m_beginningOfRace);
    m_state.store(State::Running);
    return true;
}

bool LinearRacer::isRaceWanted() const
{
    // A timer waits for the next tick of the system.
    return MonotonicTime::now() - m_timeOfLastNote.load() <= std::max(ThreadSampler::interval(), 10_ms) * 4;
}

bool LinearRacer::isFor(const MatchRequest& request) const
{
    if (request.flags != m_request.flags || (request.needsCaptures && !m_request.needsCaptures) || hasLostSubject())
        return false;
    return (hasBorrowedSubject() ? MatchRequest::isSame(request.subject, m_request.subject) : request.subject == m_request.subject) && request.source == m_request.source;
}

bool LinearRacer::end(Outcome outcome)
{
    Seconds patience = std::min(m_patience.load(), ThreadSampler::interval());
    bool hasWon = outcome == Outcome::Won && m_isRaceWorthWinning.load();
    if (hasWon || outcome == Outcome::Lost)
        m_patience.store(hasWon ? std::max(patience / 4, leastPatience) : patience * 4);
    m_hasWon.store(hasWon);
    if (!changeState(State::Running, State::Cancelled))
        m_state.store(State::Idle);
    return hasWon && this->patience() == leastPatience;
}

std::optional<Seconds> LinearRacer::patience() const
{
    Seconds patience = m_patience.load();
    return patience < ThreadSampler::interval() ? std::optional { patience } : std::nullopt;
}

void LinearRacer::wake()
{
    {
        Locker locker { m_lock };
        if (m_hasThread.load()) {
            m_isWoken = true;
            m_condition.broadcast();
            return;
        }
        if (m_isWorking.exchange(true))
            return;

        // Compiling takes over three times the stack that parsing the pattern took on the owner.
        if (Options::useRegExpRacerThread() && tryStartDetachedThread("RegExp Racer"_s, 32 * MB, [this, protectedFallback = Ref { m_fallback }] { run(); })) {
            m_hasThread.store(true);
            return;
        }
    }

    // The system has refused. The checks for recursion do not know the stack for signals.
    if (Thread::currentSingleton().stack().contains(currentStackPointer())) {
        m_meter.takeCPUTime();
        while (!work()) { }
        pay();
    }
    m_isWorking.store(false);
}

bool LinearRacer::waitForAnswer(int64_t steps)
{
    Locker locker { m_lock };
    if (!m_hasThread.load())
        return false;
    m_stepsAwaited.store(steps);
    m_isWoken = true;
    m_condition.broadcast();
    while (m_state.load() == State::Running)
        m_condition.wait(m_lock);
    return true;
}

void LinearRacer::ownerWillExit()
{
    changeState(State::Running, State::Cancelled);
    Locker locker { m_lock };
    m_ownerHasExited = true;
    m_isWoken = true;
    m_condition.broadcast();
}

bool LinearRacer::returnSubject(const LinearFallbackClient& lender, MayWait mayWait) WTF_IGNORES_THREAD_SAFETY_ANALYSIS
{
    auto* expected = &lender;
    m_lender.compare_exchange_strong(expected, nullptr);
    if (mayWait == MayWait::Yes)
        m_lockOfSubject.lock();
    else if (!m_lockOfSubject.tryLock())
        return false;
    m_lockOfSubject.unlock();
    return true;
}

void LinearRacer::run()
{
    // These are freed without the lock.
    std::unique_ptr<LinearRunner> runner;
    Vector<uint8_t> buffer;
    MatchList answers;

    Locker locker { m_lock };
    m_meter.takeCPUTime();
    while (!m_ownerHasExited) {
        Seconds delay;
        {
            DropLockForScope unlocker { locker };
            while (!(delay = work())) { }
        }
        // What is known about a subject is only worth much memory while its search may go on.
        bool wastesMemory = !m_hasBegunRace && !m_isForSearch && bytesOfMatchers() > 4 * MB;
        Seconds timeUntilExit = wastesMemory ? 200_ms : 5_s;
        if (!m_isWoken)
            m_meter.wait(m_condition, m_lock, std::min(delay, timeUntilExit));
        if (!std::exchange(m_isWoken, false) && delay.isInfinity())
            break;
    }

    if (changeState(State::Idle, State::NeedsRoom) || changeState(State::Cancelled, State::NeedsRoom)) {
        std::swap(buffer, m_buffer);
        std::swap(answers, m_answers);
        m_state.store(State::Idle);
    }
    std::swap(runner, m_runner);
    m_bytesOfMatchers.store(0);
    m_hasBegunRace = false;
    m_patience.store(Seconds::infinity());
    m_hasThread.store(false);
    m_isWorking.store(false);
}

// Returns the time until there is more to do.
Seconds LinearRacer::work()
{
    switch (m_state.load()) {
    case State::NeedsRoom:
        return makeRoom();
    case State::Running:
        return race();
    case State::Cancelled:
        if (std::exchange(m_hasBegunRace, false))
            m_bytesOfMatchers.store(m_runner->estimatedSizeInBytes());
        m_state.store(State::Idle);
        return 0_s;
    case State::Answered:
        return remindOwner();
    case State::Idle:
        return watch();
    case State::Filling:
    case State::Declined:
        break;
    }
    return Seconds::infinity();
}

bool LinearRacer::findsSpareProcessor()
{
    if (!m_hasThread.load())
        return false;
    if (State state = m_state.load(); state != State::Running)
        return state == State::NeedsRoom && m_meter.tryUseSpareProcessor();

    // It is not worth the energy for a match that may only be long.
    constexpr Seconds timePerCharacter = 32_ns;
    if (m_plan.age + (MonotonicTime::now() - m_beginningOfRace) < timePerCharacter * (m_request.subject.length() - m_request.start))
        return false;
    return m_meter.tryUseSpareProcessor();
}

void LinearRacer::pay()
{
    Seconds cost = m_meter.takeCPUTime();
    m_cpuTime.store(m_cpuTime.load() + cost);
    if (std::exchange(m_runsForFree, false))
        return;
    m_credit -= cost;
    m_costOfRaceToOwner += cost;
}

Seconds LinearRacer::cpuTimeOfOwner()
{
    Locker locker { m_lock };
    return m_ownerHasExited ? m_cpuTimeOfOwnerAtCredit : m_owner->cpuTime();
}

// It earns a share of the owner's CPU time. The time of a processor that nobody needs is free, and so is that of an owner who waits.
Seconds LinearRacer::timeUntilItCanAfford(Seconds cost)
{
    pay();
    double share = std::clamp(Options::regExpLinearEngineTimeShare(), 1e-6, 1.0);
    MonotonicTime now = MonotonicTime::now();
    // What it has not used of one race is not kept for the next. One that is won has paid for itself.
    Seconds limit = (now - m_beginningOfRace + ThreadSampler::interval()) * share + m_plan.credit;
    Seconds timeOfOwner = cpuTimeOfOwner();
    Seconds earnings = (timeOfOwner - std::exchange(m_cpuTimeOfOwnerAtCredit, timeOfOwner)) * share;
    m_credit = m_hasWon.exchange(false) ? limit : std::min(limit, m_credit + earnings);
    Seconds lastWait = std::exchange(m_lastWaitForCredit, 0_s);
    if (m_credit >= cost)
        return 0_s;
    m_runsForFree = m_stepsAwaited.load() || m_isRaceFree.load() || findsSpareProcessor();
    if (m_runsForFree)
        return 0_s;
    // To wake up costs something, too. That must not use up what an owner earns it who seldom gets a processor.
    m_lastWaitForCredit = std::min(std::max((cost - m_credit + timeOfTurn) / share, lastWait * 2), std::max(ThreadSampler::interval(), (now - m_beginningOfRace) / 2));
    return m_lastWaitForCredit;
}

// The pages are touched here, so that the owner only copies.
Seconds LinearRacer::makeRoom()
{
    constexpr size_t bytesPerTurn = 64 * KB;
    if (m_buffer.capacity() < m_sizeNeeded) {
        m_buffer.clear();
        if (!m_buffer.tryReserveCapacity(roundUpToMultipleOf<4 * KB>(m_sizeNeeded + m_sizeNeeded / 8))) {
            m_state.store(State::Idle);
            return Seconds::infinity();
        }
    }
    if (Seconds delay = m_buffer.isEmpty() ? 0_s : timeUntilItCanAfford(0_s))
        return delay;
    m_buffer.insertFill(m_buffer.size(), 0, std::min(bytesPerTurn, m_buffer.capacity() - m_buffer.size()));
    if (m_buffer.size() >= m_sizeNeeded) {
        m_state.store(State::Idle);
        sampleOwner();
    }
    return 0_s;
}

Seconds LinearRacer::race()
{
    m_isPaused.store(!m_stepsAwaited.load() && !isRaceWanted());
    if (m_isPaused.load())
        return Seconds::infinity();

    if (!std::exchange(m_hasBegunRace, true)) {
        if (!m_runner)
            m_runner = makeUnique<LinearRunner>();
        m_runner->begin(m_request, m_serialOfSubject);
        m_answers.clear();
        m_isForSearch = m_plan.maxMatches > 1;
        m_cpuTimeOfOwnerBeforeRace = cpuTimeOfOwner();
        constexpr Seconds timeOfInterruptions = 40_us;
        m_costOfRaceToOwner = timeOfInterruptions + m_plan.debt;
        m_lastWaitForCredit = 0_s;
        m_credit += m_plan.credit;
    }

    Seconds timeOfCompilation = m_runner->timeOfCompilation();
    Seconds delay = timeUntilItCanAfford(timeOfCompilation);
    // The owner would get past what there is. But it is in the first match already, so that alone would save nothing that pays for a longer list.
    if ((m_answers.size() > 1 && delay) || (m_answers.size() && MonotonicTime::now() - m_beginningOfRace >= m_plan.age))
        return finishRace();
    if (delay)
        return delay;

    Progress progress;
    if (timeOfCompilation)
        progress = m_runner->advance(0);
    else {
        Locker locker { m_lockOfSubject };
        MonotonicTime endOfTurn = MonotonicTime::now() + timeOfTurn;
        do
            progress = hasLostSubject() ? Progress::Declined : runSlice();
        while (progress == Progress::NeedsMore && m_state.load() == State::Running && MonotonicTime::now() < endOfTurn);
    }
    m_steps.fetch_add(m_runner->takeSteps());
    return progress == Progress::NeedsMore ? 0_s : finishRace();
}

Seconds LinearRacer::finishRace()
{
    pay();
    m_costOfAnswers = m_costOfRaceToOwner;
    if (m_answers.size())
        m_mostStepsOfAnswer.store(std::max(mostStepsOfAnswer(), steps() - m_stepsBeforeSubject.load()));
    m_bytesOfMatchers.store(m_runner->estimatedSizeInBytes());
    m_hasBegunRace = false;
    // It beats any match whose processor it has taken. A win only pays for more races if much of the match was left, which nothing tells. But
    // matches that often outlast a random multiple of the cost do so by more than the cost, on average.
    m_cpuTimeOfOwnerToWin = m_cpuTimeOfOwnerBeforeRace + m_costOfRaceToOwner * (2 + 8 * m_random.get());
    m_isRaceWorthWinning.store(!m_hasThread.load() || m_cpuTimeOfOwnerAtCredit >= m_cpuTimeOfOwnerToWin);
    m_hasListedMatches = m_answers.size() > 1;
    m_timeOfAnswer = MonotonicTime::now();
    m_timeOfNextSample = { };
    if (changeState(State::Running, m_answers.size() ? State::Answered : State::Declined) && m_stepsAwaited.load()) {
        Locker locker { m_lock };
        m_condition.broadcast();
    }
    return 0_s;
}

auto LinearRacer::runSlice() -> Progress
{
    int64_t stepsAwaited = m_stepsAwaited.load();
    Progress progress = m_runner->advance(stepsAwaited ? stepsAwaited : std::numeric_limits<int64_t>::max());
    if (progress != Progress::Answered)
        return progress;

    // Every start up to the match has the same answer.
    StringView subject = m_request.subject;
    auto answer = m_runner->answer();
    unsigned lastStart = m_runner->start();
    if (!m_request.flags.contains(Flags::Sticky))
        lastStart = answer[0] < 0 ? subject.length() : std::max<unsigned>(lastStart, answer[0]);
    m_answers.append(m_runner->start(), lastStart, answer);
    if (lastStart == subject.length() || m_answers.size() >= m_plan.maxMatches || m_answers.sizeInBytes() > std::max<size_t>(Options::regExpLinearMemoryLimit(), 64 * KB))
        return Progress::Answered;

    unsigned next = std::max<int>(lastStart + 1, answer[0] < 0 ? 0 : answer[1]);
    if (m_request.flags.containsAny({ Flags::Unicode, Flags::UnicodeSets }) && next < subject.length() && U16_IS_LEAD(subject[next - 1]) && U16_IS_TRAIL(subject[next]))
        ++next;
    m_runner->beginNext(next);
    return Progress::NeedsMore;
}

void LinearRacer::sampleOwner()
{
    if (m_hasThread.load())
        m_fallback.sampleIfInMatch();
}

// A sample does not always find the match where it can be stopped.
Seconds LinearRacer::remindOwner()
{
    Seconds age = MonotonicTime::now() - m_timeOfAnswer;
    Seconds timeUntilWin = m_isRaceWorthWinning.load() ? 0_s : m_cpuTimeOfOwnerToWin - cpuTimeOfOwner();
    if (timeUntilWin <= 0_s)
        m_isRaceWorthWinning.store(true);
    if (age >= ThreadSampler::interval() || m_areAnswersPickedUp.load())
        return Seconds::infinity();
    // The search would get past a list that waits.
    if (timeUntilWin > 0_s && !m_hasListedMatches)
        return std::max({ timeUntilWin, age / 2, leastPatience / 4 });
    sampleOwner();
    return std::max(age / 2, leastPatience / 2);
}

// An attack is often many matches, and each would get a whole interval.
Seconds LinearRacer::watch()
{
    auto patience = this->patience();
    if (!patience)
        return Seconds::infinity();
    MonotonicTime now = MonotonicTime::now();
    if (now < m_timeOfNextSample)
        return m_timeOfNextSample - now;
    if (m_timeOfNextSample) {
        Seconds expected = *patience;
        m_patience.compare_exchange_strong(expected, expected * 1.5);
        sampleOwner();
    }
    // No length of a match is to be just above it every time.
    Seconds delay = *patience * (0.5 + m_random.get());
    m_timeOfNextSample = now + delay;
    return delay;
}

} } // namespace JSC::Yarr
