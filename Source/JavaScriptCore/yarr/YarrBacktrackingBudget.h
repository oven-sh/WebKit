#pragma once

#include <optional>

namespace JSC { namespace Yarr {

struct PatternTerm;
struct YarrPattern;

// Where an engine searches in another way than the JIT.
struct SearchStrategy {
    // A run that is not read again from a later start once it has failed at all its ends.
    const PatternTerm* runReadOnce { nullptr };
};

// Whether the backtracking engines count their steps for this pattern, so that they can hand a match to the
// non-backtracking one. Not where its shape alone bounds the steps. See LinearEngine.md.
bool needsBacktrackingBudget(const YarrPattern&, const SearchStrategy& = { });

// A fixed count of one character or class up to this takes no steps.
constexpr unsigned maxFixedCountWithoutCharge = 64;

// A match earns steps by its distance from where the search began, on either side: a lookbehind reads in front of that.
constexpr unsigned positionForBudget(unsigned position, unsigned start)
{
    return position >= start ? position : 2 * start - position;
}

// The next match of a search would earn the steps behind this one's end again, so only the first may keep them.
// If it has spent any of those it is over budget after all, and this is how far it had to get for what it spent.
std::optional<unsigned> overdraftOfMatch(unsigned start, unsigned end, unsigned furthestPosition, int64_t remainingSteps);

} } // namespace JSC::Yarr
