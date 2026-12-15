#pragma once

#include "OperationResult.h"
#include "Yarr.h"
#include <wtf/BitSet.h>
#include <wtf/Function.h>

namespace JSC {

class CCallHelpers;
class RegExp;

namespace Yarr {

#if ENABLE(YARR_JIT)

struct PatternTerm;

// An upper bound on how often backtracking gets to some point of a pattern, from all starts together.
// Where that is a few times at each place of the subject, there is no need to count steps.
class Arrivals {
public:
    static constexpr double unbounded = std::numeric_limits<double>::infinity();

    // As if nothing were repeated more than maxCount times.
    explicit Arrivals(double atOnePlace = 1, unsigned maxCount = quantifyInfinite);

    double atOnePlace() const { return m_atOnePlace; }
    bool isBounded() const { return m_atOnePlace < unbounded; }

    // Any term but a group.
    void pass(const PatternTerm&, CharSize, bool isForward);
    // A run that a search does not read again once it has failed.
    void passOnce(const PatternTerm&, CharSize);
    // Something unknown, up to so many times.
    void passAnything(unsigned count);
    // To the iterations of a loop that is never backtracked into.
    void enterLoop();
    void turnAround();
    void add(const Arrivals&);

private:
    // The last one also stands for all that are higher.
    using Characters = WTF::BitSet<256, uint64_t>;
    static Characters charactersOf(const PatternTerm&, CharSize);
    double numberOfEnds(unsigned count) const;

    double m_atOnePlace;
    // At all places, but without those that have cut a run short. One of m_unread is next for them.
    double m_inAll { unbounded };
    Characters m_unread;
    // What the last term can have read, and the character in front of a fixed number of those or of a text.
    Characters m_last;
    Characters m_beforeLast;
    bool m_isInText { false };
    unsigned m_maxCount;
};

// Code that polls the non-backtracking engine (see LinearEngine.md) counts in all 64 bits of remainingMatchCount, and polls when that is negative.
// The steps that are left are in the high bits. The turns since the last poll, which matchLimit is about, count up in the low ones.
namespace StepCounter {
// The first slice fits into 32 bits.
constexpr int32_t step = 1 << 19;
constexpr int32_t hasPolledBit = step / 2;
constexpr int32_t stepsPerTurn = 4;
constexpr int32_t turn = stepsPerTurn * step - 1;
int64_t slice();
}

// Sets the counter among the registers, which are in the order of their numbers. Or leaves it negative and sets the return registers, if the match is over.
JSC_DECLARE_NOEXCEPT_JIT_OPERATION(operationPollLinearFallback, void, (uintptr_t*, CharSize, bool handsLongSearchesOver, bool isOfImage));

// What an inlined test() pushes for a poll, since it has no context and uses any registers.
struct InlinedTest {
    // Negative afterwards if the match is over. Its start is then in the low half, and the complement of its end in the high one.
    uint64_t counter;
    RegExp* regExp;
    const Latin1Character* input;
    uint64_t length;
};
JSC_DECLARE_NOEXCEPT_JIT_OPERATION(operationPollLinearFallbackFromInlinedTest, void, (InlinedTest*));

// A function that changes no registers but the assembler's own, and those that its operation sets. Their address is in argumentGPR0.
void emitPoll(CCallHelpers&, NOESCAPE const Function<void()>& callOperation);

#endif

} } // namespace JSC::Yarr
