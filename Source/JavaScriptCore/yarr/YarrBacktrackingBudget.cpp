#include "config.h"
#include "YarrBacktrackingBudget.h"

#include "Options.h"
#include "YarrPattern.h"

namespace JSC { namespace Yarr {

namespace {

// At most coefficient * n^degree, for a subject of length n.
struct Bound {
    friend Bound operator+(Bound a, Bound b) { return { a.coefficient + b.coefficient, std::max(a.degree, b.degree) }; }
    friend Bound operator*(Bound a, Bound b) { return { a.coefficient * b.coefficient, std::min(a.degree + b.degree, 2U) }; }

    double coefficient { 1 };
    unsigned degree { 0 };
};

constexpr Bound linear { 1, 1 };
constexpr Bound superlinear { 1, 2 };

struct Cost {
    Cost followedBy(Cost next) const { return { ways * next.ways, steps + ways * next.steps }; }

    // How often what follows is tried, and the steps that it takes to find all those ways.
    Bound ways;
    Bound steps;
};

class CostEstimator {
public:
    explicit CostEstimator(const PatternTerm* runReadOnce)
        : m_runReadOnce(runReadOnce)
    {
    }

    bool isLinear(const PatternAlternative& alternative, bool isTriedOnce)
    {
        constexpr unsigned maxStepsPerTerm = 16;
        Bound steps = costOf(alternative, true, 0).steps;
        return steps.degree <= (isTriedOnce ? 1 : 0) && steps.coefficient <= maxStepsPerTerm * m_termCount;
    }

private:
    static bool isRun(const PatternTerm& term)
    {
        return (term.type == PatternTerm::Type::PatternCharacter || term.type == PatternTerm::Type::CharacterClass) && term.quantityType != QuantifierType::FixedCount;
    }

    Cost costOf(const PatternAlternative& alternative, bool endsMatch, unsigned depth)
    {
        auto terms = alternative.m_terms.span();
        m_termCount += terms.size() + 1;
        // A run has no minimum, so those at the end cannot fail and are made once.
        while (endsMatch && !terms.empty() && isRun(terms.back()))
            terms = terms.first(terms.size() - 1);

        Cost cost;
        for (size_t i = 0; i < terms.size(); ++i)
            cost = cost.followedBy(costOf(terms[alternative.matchDirection() == Forward ? i : terms.size() - 1 - i], endsMatch && i + 1 == terms.size(), depth));
        return cost;
    }

    Cost costOf(const PatternTerm& term, bool endsMatch, unsigned depth)
    {
        constexpr unsigned maxDepth = 16;
        constexpr unsigned maxIterations = 8;

        if (&term == m_runReadOnce)
            return { };
        unsigned max = term.quantityMaxCount;
        if (isRun(term)) {
            Bound lengths = max == quantifyInfinite ? linear : Bound { max + 1.0 };
            return { term.possessive() ? Bound { } : lengths, lengths };
        }
        if (term.type == PatternTerm::Type::DotStarEnclosure)
            return { { }, term.anchors.eolAnchor && !term.multiline() ? linear : Bound { } };
        if (term.type == PatternTerm::Type::NumberedBackReference || term.type == PatternTerm::Type::NamedBackReference)
            return { term.quantityType == QuantifierType::FixedCount ? Bound { } : linear, linear };
        if (term.type != PatternTerm::Type::ParenthesesSubpattern && term.type != PatternTerm::Type::ParentheticalAssertion)
            return { { }, max > maxFixedCountWithoutCharge ? linear : Bound { } };
        if (depth > maxDepth || max > maxIterations)
            return { superlinear, superlinear };

        bool isAssertion = term.type == PatternTerm::Type::ParentheticalAssertion;
        Cost iteration { { term.quantityType == QuantifierType::FixedCount ? 0.0 : 1.0 }, { } };
        for (auto& alternative : term.parentheses.disjunction->m_alternatives) {
            Cost cost = costOf(*alternative, endsMatch && !isAssertion && max == 1, depth + 1);
            iteration = { iteration.ways + cost.ways, iteration.steps + cost.steps };
        }
        if (isAssertion)
            return { { }, iteration.steps };
        Cost cost = iteration;
        for (unsigned i = 1; i < max; ++i)
            cost = cost.followedBy(iteration);
        return cost;
    }

    const PatternTerm* m_runReadOnce;
    size_t m_termCount { 0 };
};

} // anonymous namespace

bool needsBacktrackingBudget(const YarrPattern& pattern, const SearchStrategy& strategy)
{
    auto& alternatives = pattern.m_body->m_alternatives;
    auto isTriedOnce = [&](const PatternAlternative& alternative) {
        if (pattern.sticky() || alternatives.last()->onceThrough())
            return true;
        // Any other once-through alternative is tried again by every match of a search, and by a flat program from every start.
        auto& terms = alternative.m_terms;
        return !terms.isEmpty() && terms[0].type == PatternTerm::Type::AssertionBOL && !terms[0].multiline();
    };
    return !std::ranges::all_of(alternatives, [&](auto& alternative) {
        // The ends of a run that is read once stand for the starts that it skips. With one start there are none to skip.
        bool hasOneStart = isTriedOnce(*alternative);
        return CostEstimator(hasOneStart ? nullptr : strategy.runReadOnce).isLinear(*alternative, hasOneStart);
    });
}

std::optional<unsigned> overdraftOfMatch(unsigned start, unsigned end, unsigned furthestPosition, int64_t remainingSteps)
{
    int64_t position = furthestPosition - (std::max<int64_t>(remainingSteps, 0) >> Options::regExpBacktrackingStepsPerCharacterLog2());
    if (!start || position <= end)
        return std::nullopt;
    return position;
}

} } // namespace JSC::Yarr
