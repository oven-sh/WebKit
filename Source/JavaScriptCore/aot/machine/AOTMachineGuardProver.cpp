/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTMachineGuardProver.h"

#if ENABLE(AOT)

#include <algorithm>
#include <numeric>
#include <ranges>
#include <wtf/HashSet.h>
#include <wtf/Hasher.h>
#include <wtf/Int128.h>
#include <wtf/SegmentedVector.h>
#include <wtf/SetForScope.h>
#include <wtf/StdMap.h>

// After any change to this file, run Tools/Scripts/aot/check-guard-prover.py.

namespace JSC { namespace AOT { namespace Machine { namespace GuardProof {

// No limit bears on soundness: a guard that runs into one keeps its check.
static constexpr unsigned maxSizeOfTerm = 96;
static constexpr unsigned maxSummands = 6;
static constexpr int64_t maxCoefficient = 1 << 20;
static constexpr unsigned maxValuesEnumerated = 1024;
static constexpr unsigned maxFactsLookedAt = 256;
static constexpr unsigned maxInductionsOverBlock = 2;
static constexpr unsigned maxRecursion = 64;
static constexpr unsigned fuelOfAttempt = 1500;
static constexpr std::array depthsOfAttempts { 2u, 4u, 6u, 8u, 12u };

struct BlockInfo;
struct Inequality;
struct Term;

// A stretch of code. What is known in a scope is known in the scopes below it, which it dominates.
struct Scope {
    const Scope* parent;
    const Scope* farAncestor;
    unsigned depth;
    BlockInfo* block;

    bool isWithin(const Scope* other) const
    {
        const Scope* scope = this;
        while (scope->depth > other->depth)
            scope = scope->farAncestor->depth >= other->depth ? scope->farAncestor : scope->parent;
        return scope == other;
    }
};

struct Fact {
    const Scope* scope;
    Term* condition { nullptr };
    bool truth { false };
    Inequality* inequality { nullptr };
};
using Facts = Vector<Fact>;

// A word, read as a signed integer. Terms that are built alike are the same object.
// Opaque is any value, Load a function of its base and of a state of memory, Const64 a constant of either width.
struct Term {
    Opcode opcode { Opaque };
    unsigned bits { 64 };
    std::array<Term*, 3> children { };
    int64_t payload { 0 };
    int64_t min { 0 };
    int64_t max { 0 };
    unsigned id { 0 };
    unsigned size { 1 };
    // The Opaque or Phi in it that is defined last.
    Term* lastLeaf { nullptr };
    // Set if it is a function of one Opaque, Phi or Load alone.
    Term* variable { nullptr };
    BlockInfo* blockOfPhi { nullptr };
    // this | unstableBits == stable
    Term* stable { nullptr };
    int32_t unstableBits { 0 };
    Vector<Inequality*> definitions;
    Facts truths;
    Facts truthsOfFunctions;
    Facts inequalities;

    bool isConstant() const { return opcode == Const64; }
    bool isZero() const { return isConstant() && !payload; }
    bool isBoolean() const { return min >= 0 && max <= 1; }
    unsigned rank() const { return lastLeaf ? lastLeaf->id : 0; }
};

// A sum of multiples of terms, in the integers: it does not wrap.
struct Sum {
    struct Summand {
        Term* term;
        int64_t coefficient;
    };

    Sum(Int128 value = 0)
        : constant(value)
    {
    }

    static Sum of(Term* term)
    {
        if (term->isConstant())
            return Sum(term->payload);
        if (term->opcode == SExt32 || (term->opcode == ZExt32 && term->children[0]->min >= 0))
            return of(term->children[0]);
        Sum sum;
        sum.summands.append({ term, 1 });
        return sum;
    }

    Sum plus(const Sum& other, int64_t factor = 1) const
    {
        Sum sum = *this;
        sum.isValid &= other.isValid && factor >= -maxCoefficient && factor <= maxCoefficient;
        if (!sum.isValid)
            return sum;
        sum.constant += other.constant * factor;
        for (auto [term, coefficient] : other.summands) {
            int64_t total = sum.coefficientOf(term) + coefficient * factor;
            sum.summands.removeFirstMatching([&](const Summand& summand) { return summand.term == term; });
            if (total)
                sum.summands.append({ term, total });
            sum.isValid &= std::abs(total) <= maxCoefficient;
        }
        constexpr Int128 maxConstant = Int128(1) << 100;
        sum.isValid &= sum.summands.size() <= maxSummands && sum.constant > -maxConstant && sum.constant < maxConstant;
        return sum;
    }
    Sum minus(const Sum& other) const { return plus(other, -1); }
    Sum times(int64_t factor) const { return Sum().plus(*this, factor); }

    int64_t coefficientOf(const Term* wanted) const
    {
        for (auto [term, coefficient] : summands) {
            if (term == wanted)
                return coefficient;
        }
        return 0;
    }

    Sum replacing(Term* term, const Sum& by) const { return plus(of(term), -coefficientOf(term)).plus(by, coefficientOf(term)); }

    Int128 extreme(bool isMax) const
    {
        Int128 value = constant;
        for (auto [term, coefficient] : summands)
            value += Int128(coefficient) * ((coefficient > 0) == isMax ? term->max : term->min);
        return value;
    }
    Int128 min() const { return extreme(false); }
    Int128 max() const { return extreme(true); }

    Vector<Summand, 3> summands;
    Int128 constant;
    bool isValid { true };
};

// If premise >= 0, then sum >= 0.
struct Inequality {
    Sum sum;
    Sum premise;
    // What the sum would be if nothing wrapped. It only steers the search.
    Sum hint;
    // There are many of these in an unrolled loop, so they are only tried as a last step.
    bool comesFromCheck { false };
    Facts scopesOfPremise { };
};

struct BlockInfo {
    struct Incoming {
        BlockInfo* from;
        unsigned successorIndex;
    };

    const Block* block { nullptr };
    unsigned order { 0 };
    BlockInfo* dominator { nullptr };
    Vector<Incoming, 2> incoming;
    Vector<Guard*> guards;
    std::array<uint32_t, TrackedField::numberOfGroups> memoryAtEnd { };
    const Scope* atHead { nullptr };
    const Scope* atEnd { nullptr };
    Vector<const Scope*, 2> onEdge;
    unsigned rankBehindPhis { 0 };
    unsigned inductions { 0 };
    bool hasInvariants { false };
};

static int64_t wrap(uint64_t value, unsigned bits) { return bits == 32 ? static_cast<int32_t>(value) : static_cast<int64_t>(value); }
static uint64_t asUnsigned(int64_t value, unsigned bits) { return bits == 32 ? static_cast<uint32_t>(value) : static_cast<uint64_t>(value); }
static int64_t maxOf(unsigned bits) { return bits == 32 ? INT32_MAX : INT64_MAX; }
static int64_t minOf(unsigned bits) { return -maxOf(bits) - 1; }

static std::optional<int64_t> compute(Opcode opcode, unsigned bits, int64_t a, int64_t b, int64_t c)
{
    uint64_t x = a;
    uint64_t y = b;
    unsigned shift = y & (bits - 1);
    switch (opcode) {
    case Add:
        return wrap(x + y, bits);
    case Sub:
        return wrap(x - y, bits);
    case Mul:
        return wrap(x * y, bits);
    case BitAnd:
        return a & b;
    case BitOr:
        return a | b;
    case BitXor:
        return a ^ b;
    case Shl:
        return wrap(x << shift, bits);
    case SShr:
        return a >> shift;
    case ZShr:
        return wrap(asUnsigned(a, bits) >> shift, bits);
    case SExt32:
        return a;
    case ZExt32:
        return asUnsigned(a, 32);
    case Trunc:
        return wrap(x, 32);
    case Equal:
        return a == b;
    case LessThan:
        return a < b;
    case Below:
        return x < y;
    case Select:
        return a ? b : c;
    default:
        return std::nullopt;
    }
}

static int64_t evaluate(const Term* term, int64_t valueOfVariable)
{
    if (!term)
        return 0;
    if (term->isConstant())
        return term->payload;
    if (term->variable == term)
        return valueOfVariable;
    auto [a, b, c] = term->children;
    return *compute(term->opcode, term->bits, evaluate(a, valueOfVariable), evaluate(b, valueOfVariable), evaluate(c, valueOfVariable));
}

// The sum that the term is the wrapped form of.
static std::optional<Sum> unwrapped(const Term* term)
{
    auto [a, b, c] = term->children;
    std::optional<Sum> sum;
    if (term->opcode == Add || term->opcode == Sub)
        sum = Sum::of(a).plus(Sum::of(b), term->opcode == Add ? 1 : -1);
    else if (term->opcode == Mul && b->isConstant())
        sum = Sum::of(a).times(b->payload);
    else if (term->opcode == Shl && b->isConstant() && b->payload >= 0 && b->payload < 31)
        sum = Sum::of(a).times(1ll << b->payload);
    else if (term->opcode == Trunc || term->opcode == ZExt32)
        sum = Sum::of(a);
    return sum && sum->isValid ? sum : std::nullopt;
}

static Sum hintOf(const Sum& sum)
{
    Sum hint;
    for (auto [term, coefficient] : sum.summands) {
        std::optional<Sum> inner = unwrapped(term);
        hint = hint.plus(inner ? hintOf(*inner) : Sum::of(term), coefficient);
    }
    return hint;
}

class Prover {
public:
    Prover(const Procedure& procedure, std::span<const TrackedField> fields)
        : m_procedure(procedure)
        , m_fields(fields)
        , m_blocks(procedure.numberOfBlocks())
    {
    }

    void run(std::span<Guard> guards)
    {
        for (Guard& guard : guards)
            m_blocks[guard.block->index()].guards.append(&guard);
        orderBlocks();
        findDominators();
        findRedundantPhis();
        m_root.atEnd = newScope(nullptr, &m_root);
        for (BlockInfo* info : m_order)
            readBlock(*info);
        if (m_isMalformed)
            return;

        for (const Goal& goal : m_goals) {
            auto attempt = [&](unsigned depth) {
                return std::ranges::any_of(std::array { goal.sufficientCondition, goal.condition }, [&](Term* condition) {
                    beginAttempt();
                    return condition && prove(condition, true, goal.scope, depth);
                });
            };
            goal.guard->isProven = attempt(0) || attempt(1);
            if (goal.guard->isProven)
                continue;
            if (!goal.condition->variable || goal.condition->variable->opcode == Phi)
                findInvariantsAbove(*goal.scope->block);
            goal.guard->isProven = std::ranges::any_of(depthsOfAttempts, attempt);
        }
    }

private:
    // The search

    void beginAttempt()
    {
        m_fuel = fuelOfAttempt;
        m_failures.clear();
    }

    // What is proven by induction stays known, so small guesses about counters shorten the proofs of guards.
    void findInvariantsAbove(BlockInfo& block)
    {
        Vector<BlockInfo*> heads;
        for (BlockInfo* info = &block; info->block && !std::exchange(info->hasInvariants, true); info = info->dominator)
            heads.append(info);
        for (BlockInfo* head : heads | std::views::reverse) {
            auto isBackEdge = [&](const BlockInfo::Incoming& edge) { return edge.from->atEnd->isWithin(head->atHead); };
            if (!head->incoming.containsIf(isBackEdge))
                continue;
            for (const Operation* operation : head->block->phis()) {
                Term* phi = m_termOfNode[operation->index()];
                if (!phi || !operation->type().isInt())
                    continue;
                Vector<Sum> guesses;
                for (const BlockInfo::Incoming& edge : head->incoming) {
                    Term* next = isBackEdge(edge) ? onEdge(phi, *edge.from, *head) : nullptr;
                    if (!next || next == phi || next->isConstant())
                        continue;
                    for (const Fact& fact : knownIn(edge.from->onEdge[edge.successorIndex], next->inequalities)) {
                        if (fact.inequality->sum.coefficientOf(next) && !fact.inequality->comesFromCheck)
                            guesses.append(fact.inequality->sum.replacing(next, Sum::of(phi)));
                    }
                }
                if (!guesses.isEmpty() || !phi->inequalities.isEmpty())
                    guesses.append(Sum::of(phi));
                for (const Sum& guess : guesses) {
                    if (guess.summands.containsIf([&](const Sum::Summand& summand) { return summand.term->rank() > head->rankBehindPhis; }))
                        continue;
                    for (unsigned depth : depthsOfAttempts) {
                        beginAttempt();
                        if (proveNotNegative(guess, head->atHead, depth))
                            break;
                    }
                }
            }
        }
    }

    struct Used {
        const Inequality* inequality;
        const Used* previous;
    };

    bool proveNotNegative(const Sum& goal, const Scope* scope, unsigned depth, const Used* used = nullptr)
    {
        SetForScope recursion(m_recursion, m_recursion + 1);
        if (!goal.isValid || goal.max() < 0)
            return false;
        if (goal.min() >= 0)
            return true;
        unsigned hash = computeHash(static_cast<uint64_t>(goal.constant), scope->depth, scope->block->order, m_hypothesis, depth);
        for (auto [term, coefficient] : goal.summands)
            hash += computeHash(term->id, coefficient);
        uint64_t key = uint64_t { hash } + 1;
        if (m_failures.contains(key) || !spendFuel())
            return false;
        if (eliminateLastTerm(goal, scope, depth, used))
            return true;
        m_failures.add(key);
        return false;
    }

    // Terms

    Term* newTerm(Opcode opcode, unsigned bits)
    {
        Term* term = &m_terms.alloc();
        term->opcode = opcode;
        term->bits = bits;
        term->id = m_terms.size();
        term->min = minOf(bits);
        term->max = maxOf(bits);
        return term;
    }

    Term* newLeaf(Opcode opcode, unsigned bits)
    {
        Term* term = newTerm(opcode, bits);
        term->lastLeaf = term;
        term->variable = term;
        return term;
    }

    Term* constant(int64_t value, unsigned bits) { return make(Const64, bits, { }, value); }
    Term* negation(Term* term) { return make(Equal, 32, { term, constant(0, term->bits) }); }

    Term* make(Opcode opcode, unsigned bits, std::array<Term*, 3> children, int64_t payload = 0)
    {
        auto& [a, b, c] = children;
        if (isCommutative(opcode) && std::pair(a->isConstant(), a->id) > std::pair(b->isConstant(), b->id))
            std::swap(a, b);
        if (Term* simpler = a && opcode != Load ? simplify(opcode, bits, a, b, c) : nullptr)
            return simpler;

        Term*& term = m_termsByForm[{ a ? a->id : 0, b ? b->id : 0, c ? c->id : 0, payload, opcode, bits }];
        if (term)
            return term;
        term = newTerm(opcode, bits);
        term->children = children;
        term->payload = payload;
        bool hasOneVariable = true;
        for (Term* child : children) {
            if (!child || child->isConstant())
                continue;
            term->size += child->size;
            if (child->rank() > term->rank())
                term->lastLeaf = child->lastLeaf;
            hasOneVariable &= child->variable && (!term->variable || term->variable == child->variable);
            term->variable = child->variable;
        }
        term->variable = opcode == Load ? term : hasOneVariable ? term->variable : nullptr;
        narrowRange(term);
        return term;
    }

    Term* simplify(Opcode opcode, unsigned bits, Term* a, Term* b, Term* c)
    {
        if (a->isConstant() && (!b || b->isConstant()) && !c)
            return constant(*compute(opcode, bits, a->payload, b ? b->payload : 0, 0), bits);
        if (opcode == Select && a->isConstant())
            return a->payload ? b : c;
        if (opcode == Trunc && (a->opcode == ZExt32 || a->opcode == SExt32))
            return a->children[0];
        if (opcode == Equal && a == b)
            return constant(1, 32);
        if (opcode == BitXor && bits == 32 && a->isBoolean() && b->isConstant() && b->payload == 1)
            return negation(a);
        if (opcode == BitOr && a->stable && b->isConstant() && b->payload == a->unstableBits)
            return a->stable;
        return nullptr;
    }

    static void narrowToLoad(Term* term, Opcode load)
    {
        if (load != Load8Z && load != Load16Z)
            return;
        term->min = 0;
        term->max = load == Load8Z ? UINT8_MAX : UINT16_MAX;
    }

    void narrowRange(Term* term)
    {
        auto [a, b, c] = term->children;
        Opcode opcode = term->opcode;
        auto set = [&](Int128 min, Int128 max) {
            term->min = static_cast<int64_t>(min);
            term->max = static_cast<int64_t>(max);
        };
        auto shifted = [&](int64_t value) { return *compute(opcode, term->bits, value, b->payload, 0); };
        if (opcode == Const64)
            set(term->payload, term->payload);
        else if (opcode == Load)
            narrowToLoad(term, m_fields[term->payload].load);
        else if (isComparison(opcode))
            set(0, 1);
        else if (opcode == SExt32)
            set(a->min, a->max);
        else if (opcode == ZExt32)
            set(0, UINT32_MAX);
        else if (opcode == Select)
            set(std::min(b->min, c->min), std::max(b->max, c->max));
        else if (opcode == BitAnd && (a->min >= 0 || b->min >= 0))
            set(0, std::min(a->min >= 0 ? a->max : INT64_MAX, b->min >= 0 ? b->max : INT64_MAX));
        else if ((opcode == BitOr || opcode == BitXor) && a->min >= 0 && b->min >= 0)
            set(0, (Int128(1) << std::bit_width(static_cast<uint64_t>(a->max | b->max))) - 1);
        else if ((opcode == SShr || (opcode == ZShr && a->min >= 0)) && b->isConstant())
            set(shifted(a->min), shifted(a->max));
        else if (opcode == ZShr && b->isConstant() && shifted(-1) >= 0)
            set(0, shifted(-1));
        if (std::optional<Sum> sum = unwrapped(term); sum && sum->min() >= term->min && sum->max() <= term->max)
            set(sum->min(), sum->max());
    }

    // What holds of a term by the meaning of its opcode.
    const Vector<Inequality*>& definitionsOf(Term* term)
    {
        if (!term->definitions.isEmpty())
            return term->definitions;
        auto [a, b, c] = term->children;
        Sum self = Sum::of(term);
        auto define = [&](const Sum& sum, const Sum& premise = { }) {
            term->definitions.append(&m_inequalities.alloc(Inequality { sum, premise, { } }));
        };
        // Wrapping raises a sum only if it lies below the range, and lowers it only if it lies above.
        auto defineAsWrapped = [&](const Sum& sum) {
            bool isUnsigned = term->opcode == ZExt32;
            define(sum.minus(self), sum.minus(Sum(isUnsigned ? 0 : minOf(term->bits))));
            define(self.minus(sum), Sum(isUnsigned ? UINT32_MAX : maxOf(term->bits)).minus(sum));
        };
        if (term->opcode == ZExt32 && a->opcode == Trunc)
            defineAsWrapped(Sum::of(a->children[0]));
        if (std::optional<Sum> sum = unwrapped(term))
            defineAsWrapped(*sum);
        else if (term->opcode == BitAnd && b->isConstant() && b->payload < 0) {
            define(Sum::of(a).minus(self));
            define(self.minus(Sum::of(a)).plus(Sum(~b->payload)));
            define(self, Sum::of(a));
        } else if (term->opcode == BitAnd) {
            for (Term* operand : { a, b }) {
                define(Sum::of(operand).minus(self), Sum::of(operand));
                define(self, Sum::of(operand));
            }
        } else if ((term->opcode == SShr || term->opcode == ZShr) && b->isConstant() && b->payload >= 0 && b->payload < 16) {
            Sum premise = term->opcode == ZShr ? Sum::of(a) : Sum();
            Sum remainder = Sum::of(a).minus(self.times(1 << b->payload));
            define(remainder, premise);
            define(Sum((1 << b->payload) - 1).minus(remainder), premise);
        }
        return term->definitions;
    }

    // Facts

    const Scope* newScope(const Scope* parent, BlockInfo* block)
    {
        Scope* scope = &m_scopes.alloc(Scope { parent, parent, parent ? parent->depth + 1 : 0, block });
        if (!parent)
            scope->farAncestor = scope;
        else if (const Scope* above = parent->farAncestor; parent->depth - above->depth == above->depth - above->farAncestor->depth)
            scope->farAncestor = above->farAncestor;
        return scope;
    }

    void record(Facts& facts, const Fact& fact)
    {
        facts.append(fact);
        m_trail.append(&facts);
    }

    void forgetSince(size_t mark)
    {
        while (m_trail.size() > mark)
            m_trail.takeLast()->removeLast();
    }

    static Vector<Fact, 4> knownIn(const Scope* scope, const Facts& facts)
    {
        Vector<Fact, 4> known;
        for (size_t count = 1; count <= std::min<size_t>(facts.size(), maxFactsLookedAt); ++count) {
            if (const Fact& fact = facts[facts.size() - count]; scope->isWithin(fact.scope))
                known.append(fact);
        }
        return known;
    }

    static bool isKnown(const Term* condition, bool truth, const Scope* scope)
    {
        return knownIn(scope, condition->truths).containsIf([&](const Fact& fact) { return fact.truth == truth; });
    }

    void assumeNotNegative(const Sum& sum, const Scope* scope, const Sum& premise = { })
    {
        if (!sum.isValid || sum.min() >= 0)
            return;
        Fact fact { .scope = scope, .inequality = &m_inequalities.alloc(Inequality { sum, premise, hintOf(sum), m_isReadingCheck }) };
        for (const Sum::Summand& summand : sum.summands)
            record(summand.term->inequalities, fact);
        for (const Sum::Summand& summand : fact.inequality->hint.summands) {
            if (!sum.coefficientOf(summand.term))
                record(summand.term->inequalities, fact);
        }
    }

    // `a < b` with its truth, as lesser + gap <= greater.
    struct Ordering {
        Ordering(const Term* comparison, bool truth)
            : lesser(comparison->children[!truth])
            , greater(comparison->children[truth])
            , gap(truth)
        {
        }
        Sum slack() const { return Sum::of(greater).minus(Sum::of(lesser)).minus(Sum(gap)); }

        Term* lesser;
        Term* greater;
        int gap;
    };

    Sum slackOfUnsignedWords(Ordering ordering)
    {
        ordering.lesser = make(ZExt32, 64, { ordering.lesser });
        ordering.greater = make(ZExt32, 64, { ordering.greater });
        return ordering.slack();
    }

    void assume(Term* condition, bool truth, const Scope* scope)
    {
        if (condition->isConstant() || isKnown(condition, truth, scope))
            return;
        Fact fact { scope, condition, truth };
        record(condition->truths, fact);
        if (Term* variable = condition->variable)
            record((variable->stable ? variable->stable : variable)->truthsOfFunctions, fact);

        auto [a, b, c] = condition->children;
        Opcode opcode = condition->opcode;
        if (opcode == Equal && b->isZero())
            assume(a, !truth, scope);
        else if (opcode == (truth ? BitAnd : BitOr)) {
            assume(a, truth, scope);
            assume(b, truth, scope);
        } else if (opcode == Equal && truth) {
            assumeNotNegative(Sum::of(a).minus(Sum::of(b)), scope);
            assumeNotNegative(Sum::of(b).minus(Sum::of(a)), scope);
        } else if (opcode == LessThan)
            assumeNotNegative(Ordering(condition, truth).slack(), scope);
        else if (opcode == Below) {
            Ordering ordering(condition, truth);
            assumeNotNegative(Sum::of(ordering.lesser), scope, Sum::of(ordering.greater));
            assumeNotNegative(ordering.slack(), scope, Sum::of(ordering.greater));
            if (a->bits == 32)
                assumeNotNegative(slackOfUnsignedWords(ordering), scope);
        } else if (truth && !condition->isBoolean())
            assumeNotNegative(Sum::of(condition).minus(Sum(1)), scope, Sum::of(condition));
        else if (!condition->isBoolean())
            assumeNotNegative(Sum::of(condition).times(-1), scope);
    }

    const Scope* scopeAssuming(Term* condition, bool truth, const Scope* parent)
    {
        const Scope* scope = newScope(parent, parent->block);
        assume(condition, truth, scope);
        return scope;
    }

    // Rules of proof

    bool spendFuel()
    {
        if (!m_fuel || m_recursion > maxRecursion)
            return false;
        --m_fuel;
        return true;
    }

    bool prove(Term* condition, bool truth, const Scope* scope, unsigned depth)
    {
        SetForScope recursion(m_recursion, m_recursion + 1);
        if (condition->isConstant())
            return !!condition->payload == truth;
        if (!spendFuel())
            return false;
        if (isKnown(condition, truth, scope))
            return true;

        auto [a, b, c] = condition->children;
        Opcode opcode = condition->opcode;
        if (opcode == Equal && b->isZero())
            return prove(a, !truth, scope, depth);
        if (proveByEnumeration(condition, truth, scope))
            return true;
        if (opcode == BitOr || (opcode == BitAnd && a->isBoolean() && b->isBoolean())) {
            if ((opcode == BitAnd) == truth)
                return prove(a, truth, scope, depth) && prove(b, truth, scope, depth);
            if (prove(a, truth, scope, depth) || prove(b, truth, scope, depth))
                return true;
        }
        if (opcode == LessThan)
            return proveNotNegative(Ordering(condition, truth).slack(), scope, depth);
        if (opcode == Below) {
            Ordering ordering(condition, truth);
            if (a->bits == 32 && proveNotNegative(slackOfUnsignedWords(ordering), scope, depth))
                return true;
            if (a->bits == 64)
                return (ordering.greater->max < 0 || proveNotNegative(Sum::of(ordering.lesser), scope, depth)) && proveNotNegative(ordering.slack(), scope, depth);
        }

        auto proveAtHeadOf = [&](BlockInfo* join) {
            return join && depth && proveByInduction(*join, condition->rank(), [&] {
                assume(condition, truth, join->atHead);
            }, [&](BlockInfo& from, const Scope* edge) {
                Term* incoming = onEdge(condition, from, *join);
                return incoming && prove(incoming, truth, edge, depth - 1);
            });
        };
        BlockInfo* home = condition->lastLeaf ? condition->lastLeaf->blockOfPhi : nullptr;
        BlockInfo* nearest = scope->block;
        while (nearest->incoming.size() == 1 && nearest->rankBehindPhis >= condition->rank() && spendFuel())
            nearest = nearest->dominator;
        return proveAtHeadOf(home) || (nearest != home && proveAtHeadOf(nearest));
    }

    // Tries every value that the facts leave to the one variable of the condition.
    bool proveByEnumeration(Term* condition, bool truth, const Scope* scope)
    {
        Term* variable = condition->variable;
        if (!variable)
            return false;
        Vector<Fact, 4> facts = knownIn(scope, variable->truthsOfFunctions);
        auto holdsForEach = [&](Term* enumerated, uint64_t first, uint64_t last) {
            uint64_t distance = asUnsigned(last - first, enumerated->bits);
            if (distance >= maxValuesEnumerated)
                return false;
            for (uint64_t step = 0; step <= distance; ++step) {
                int64_t value = wrap(first + step, enumerated->bits);
                bool isExcluded = facts.containsIf([&](const Fact& fact) {
                    return fact.condition->variable == enumerated && !!evaluate(fact.condition, value) != fact.truth;
                });
                if (!isExcluded && !!evaluate(condition, enumerated == variable ? value : value | enumerated->unstableBits) != truth)
                    return false;
            }
            return true;
        };
        return holdsForEach(variable, variable->min, variable->max) || facts.containsIf([&](const Fact& fact) {
            auto [a, b, c] = fact.condition->children;
            Term* enumerated = fact.condition->variable;
            if (!isComparison(fact.condition->opcode) || !b->isConstant())
                return false;
            bool isBiased = a->opcode == Add && a->children[0] == enumerated && a->children[1]->isConstant();
            if (a != enumerated && !isBiased)
                return false;
            uint64_t zero = isBiased ? 0 - static_cast<uint64_t>(a->children[1]->payload) : 0;
            uint64_t limit = zero + b->payload;
            if (fact.condition->opcode == Below)
                return fact.truth ? holdsForEach(enumerated, zero, limit - 1) : holdsForEach(enumerated, limit, zero - 1);
            return fact.condition->opcode == Equal && fact.truth && holdsForEach(enumerated, limit, limit);
        });
    }

    // A claim holds at the head of a block if it holds on each edge into it. An edge that the block dominates may count on the turn before.
    bool proveByInduction(BlockInfo& join, unsigned rankOfClaim, NOESCAPE const auto& assumeClaim, NOESCAPE const auto& proveOnEdge)
    {
        if (join.incoming.isEmpty() || rankOfClaim > join.rankBehindPhis || join.inductions >= maxInductionsOverBlock)
            return false;
        SetForScope inductions(join.inductions, join.inductions + 1);
        SetForScope hypothesis(m_hypothesis, m_fuel + 1);
        size_t mark = m_trail.size();
        assumeClaim();
        for (auto [from, successorIndex] : join.incoming) {
            if (!proveOnEdge(*from, from->onEdge[successorIndex])) {
                forgetSince(mark);
                return false;
            }
        }
        return true;
    }

    // The term with the phis of `join` replaced by what `from` hands to them.
    Term* onEdge(Term* term, BlockInfo& from, BlockInfo& join)
    {
        if (!term->lastLeaf || term->lastLeaf->blockOfPhi != &join)
            return term;
        if (term->opcode == Phi) {
            std::optional<uint32_t> node = incomingNode(term->payload, from);
            return node ? termOfNode(*node) : nullptr;
        }
        std::array<Term*, 3> children = term->children;
        for (Term*& child : children) {
            if (child && !(child = onEdge(child, from, join)))
                return nullptr;
        }
        Term* result = make(term->opcode, term->bits, children, term->payload);
        return result->size <= maxSizeOfTerm ? result : nullptr;
    }

    // Takes the last defined term out of the goal, in each way there is, until the ranges of what is left decide it.
    bool eliminateLastTerm(const Sum& goal, const Scope* scope, unsigned depth, const Used* used)
    {
        auto [term, coefficient] = std::ranges::max(goal.summands, { }, [](const Sum::Summand& summand) {
            return std::pair(summand.term->rank(), summand.term->id);
        });

        // For positive m and n: m * goal + (m - 1) >= n * fact >= 0 leaves no negative integer to the goal.
        auto proveWith = [&](Inequality* fact, int64_t coefficientInFact, unsigned depthLeft) {
            if (!coefficientInFact || (coefficientInFact > 0) != (coefficient > 0))
                return false;
            int64_t divisor = std::gcd(coefficient, coefficientInFact);
            int64_t m = std::abs(coefficientInFact) / divisor;
            int64_t n = std::abs(coefficient) / divisor;
            Used next { fact, used };
            if (!proveNotNegative(goal.times(m).plus(Sum(m - 1)).plus(fact->sum, -n), scope, depthLeft, &next))
                return false;
            if (!knownIn(scope, fact->scopesOfPremise).isEmpty())
                return true;
            if (!proveNotNegative(fact->premise, scope, depthLeft))
                return false;
            record(fact->scopesOfPremise, { scope });
            return true;
        };
        Vector<Fact, 4> facts = depth ? knownIn(scope, term->inequalities) : Vector<Fact, 4>();
        for (const Used* step = used; step; step = step->previous)
            facts.removeFirstMatching([&](const Fact& fact) { return fact.inequality == step->inequality; });
        auto proveWithFacts = [&](Sum Inequality::* form, unsigned depthLeft) {
            return facts.containsIf([&](const Fact& fact) {
                Inequality* inequality = fact.inequality;
                if ((inequality->comesFromCheck && (depthLeft || m_hypothesis)) || (form == &Inequality::hint && inequality->sum.coefficientOf(term)))
                    return false;
                return proveWith(inequality, (inequality->*form).coefficientOf(term), depthLeft);
            });
        };

        if (proveWithFacts(&Inequality::sum, 0) || (depth > 1 && proveWithFacts(&Inequality::sum, depth - 1)))
            return true;
        for (Inequality* definition : definitionsOf(term)) {
            if (proveWith(definition, definition->sum.coefficientOf(term), depth))
                return true;
        }

        if (term->opcode == Select && depth) {
            auto proveInArm = [&](bool truth) {
                SetForScope hypothesis(m_hypothesis, m_fuel + 1);
                size_t mark = m_trail.size();
                bool isProven = proveNotNegative(goal.replacing(term, Sum::of(term->children[truth ? 1 : 2])), scopeAssuming(term->children[0], truth, scope), depth - 1);
                forgetSince(mark);
                return isProven;
            };
            if (proveInArm(true) && proveInArm(false))
                return true;
        }

        bool isVariable = term->variable == term || (term->opcode == ZExt32 && term->children[0]->opcode == Load);
        if (BlockInfo* join = depth && isVariable && term->lastLeaf ? term->lastLeaf->blockOfPhi : nullptr) {
            bool isProven = proveByInduction(*join, term->rank(), [&] {
                assumeNotNegative(goal, join->atHead);
            }, [&](BlockInfo& from, const Scope* edge) {
                Sum incoming(goal.constant);
                for (const Sum::Summand& summand : goal.summands) {
                    Term* replaced = onEdge(summand.term, from, *join);
                    if (!replaced)
                        return false;
                    incoming = incoming.plus(Sum::of(replaced), summand.coefficient);
                }
                return proveNotNegative(incoming, edge, depth - 1);
            });
            if (isProven)
                return true;
        }

        if (proveWithFacts(&Inequality::hint, 0) || (depth > 1 && proveWithFacts(&Inequality::hint, depth / 2)))
            return true;
        int64_t worst = coefficient > 0 ? term->min : term->max;
        return proveNotNegative(goal.replacing(term, Sum(worst)), scope, std::min(depth, 1u), used);
    }

    // Reading the procedure. A node is an operation, or the state of a group of fields at the head of a block.
    // The state behind an operation that may write the group is that operation's node.

    uint32_t memoryAtHead(const BlockInfo& info, unsigned group) const { return m_procedure.numberOfOperations() + info.block->index() * TrackedField::numberOfGroups + group; }

    void orderBlocks()
    {
        Vector<std::pair<BlockInfo*, unsigned>> stack;
        auto visit = [&](const Block* block) {
            BlockInfo& info = m_blocks[block->index()];
            if (!std::exchange(info.block, block))
                stack.append({ &info, 0 });
        };
        for (const Entrypoint& entrypoint : m_procedure.entrypoints()) {
            visit(entrypoint.block);
            while (!stack.isEmpty()) {
                if (auto& [info, next] = stack.last(); next < info->block->numSuccessors())
                    visit(info->block->successor(next++).block());
                else
                    m_order.append(stack.takeLast().first);
            }
        }
        m_order.reverse();
        unsigned order = 0;
        for (BlockInfo* info : m_order) {
            info->order = ++order;
            for (unsigned index = 0; index < info->block->numSuccessors(); ++index)
                m_blocks[info->block->successor(index).block()->index()].incoming.append({ info, index });
        }
    }

    void findDominators()
    {
        for (bool hasChanged = true; std::exchange(hasChanged, false);) {
            for (BlockInfo* info : m_order) {
                BlockInfo* dominator = info->block->isEntry() ? &m_root : nullptr;
                for (const BlockInfo::Incoming& incoming : info->incoming) {
                    BlockInfo* other = incoming.from;
                    if (!other->dominator)
                        continue;
                    while (dominator && dominator != other) {
                        BlockInfo*& later = dominator->order > other->order ? dominator : other;
                        later = later->dominator;
                    }
                    dominator = other;
                }
                hasChanged |= std::exchange(info->dominator, dominator) != dominator;
            }
        }
    }

    bool mayWrite(const Operation* operation, unsigned group) const
    {
        auto overlapsGroup = [&](HeapIndex heap) {
            return std::ranges::any_of(m_fields, [&](const TrackedField& field) { return field.group == group && m_procedure.heapTree().overlap(field.heap, heap); });
        };
        if (const PatchOperation* patch = operation->as<PatchOperation>())
            return patch->writesAreInferred || patch->entersCompiledCode() || patch->isSuspension() || patch->effects.writes.isTop() || std::ranges::any_of(patch->effects.writes.heaps(), overlapsGroup);
        return isStore(operation->opcode()) && overlapsGroup(operation->heap());
    }

    uint32_t representativeOf(uint32_t node)
    {
        while (m_sameAs[node] != node)
            node = m_sameAs[node] = m_sameAs[m_sameAs[node]];
        return node;
    }

    std::optional<uint32_t> incomingNode(uint32_t phi, const BlockInfo& from)
    {
        if (phi >= m_procedure.numberOfOperations())
            return representativeOf(from.memoryAtEnd[(phi - m_procedure.numberOfOperations()) % TrackedField::numberOfGroups]);
        std::optional<uint32_t> node;
        for (const Operation* upsilon : from.block->upsilons()) {
            if (upsilon->phi() && upsilon->phi()->index() == phi)
                node = representativeOf(upsilon->child(0)->index());
        }
        return node;
    }

    void forEachPhi(const BlockInfo& info, NOESCAPE const auto& functor)
    {
        for (unsigned group = 0; group < TrackedField::numberOfGroups; ++group)
            functor(memoryAtHead(info, group), 64);
        for (const Operation* phi : info.block->phis())
            functor(phi->index(), bitsOf(phi));
    }

    void findRedundantPhis()
    {
        m_sameAs.grow(m_procedure.numberOfOperations() + m_blocks.size() * TrackedField::numberOfGroups);
        std::iota(m_sameAs.begin(), m_sameAs.end(), 0);
        m_termOfNode.fill(nullptr, m_sameAs.size());
        m_groupsWritten.fill(0, m_procedure.numberOfOperations());
        for (BlockInfo* info : m_order) {
            for (unsigned group = 0; group < TrackedField::numberOfGroups; ++group) {
                info->memoryAtEnd[group] = memoryAtHead(*info, group);
                for (const Operation* operation : info->block->operations()) {
                    if (!mayWrite(operation, group))
                        continue;
                    info->memoryAtEnd[group] = operation->index();
                    m_groupsWritten[operation->index()] |= 1 << group;
                }
            }
        }
        for (bool hasChanged = true; std::exchange(hasChanged, false);) {
            for (BlockInfo* info : m_order) {
                forEachPhi(*info, [&](uint32_t phi, unsigned) {
                    if (m_sameAs[phi] != phi)
                        return;
                    uint32_t only = phi;
                    for (const BlockInfo::Incoming& incoming : info->incoming) {
                        std::optional<uint32_t> node = incomingNode(phi, *incoming.from);
                        if (node == phi)
                            continue;
                        if (!node || (only != phi && only != node))
                            return;
                        only = *node;
                    }
                    m_sameAs[phi] = only;
                    hasChanged |= only != phi;
                });
            }
        }
    }

    static unsigned bitsOf(const Operation* operation) { return operation->type() == Int32 ? 32 : 64; }

    Term* termOfNode(uint32_t node)
    {
        node = representativeOf(node);
        Term*& term = m_termOfNode[node];
        const Operation* operation = term || node >= m_procedure.numberOfOperations() ? nullptr : m_procedure.operationAt(node);
        if (operation && operation->hasInt())
            term = constant(operation->asInt(), bitsOf(operation));
        else if (operation && operation->hasNoPosition()) {
            term = newLeaf(Opaque, bitsOf(operation));
            term->lastLeaf = nullptr;
        }
        return term;
    }

    Term* definedTerm(uint32_t node)
    {
        if (Term* term = termOfNode(node))
            return term;
        m_isMalformed = true;
        return newLeaf(Opaque, 64);
    }
    Term* termOf(const Operation* operation) { return definedTerm(operation->index()); }

    using Memory = std::array<Term*, TrackedField::numberOfGroups + 1>;

    Term* readLoad(const Operation* load, const Memory& memory)
    {
        auto field = std::ranges::find_if(m_fields, [&](const TrackedField& field) {
            return field.load == load->opcode() && field.offset == load->offset() && m_procedure.heapTree().isSameOrAbove(field.heap, load->heap());
        });
        Term* tracked = field == m_fields.end() ? nullptr : make(Load, bitsOf(load), { termOf(load->child(0)), memory[field->group] }, field - m_fields.begin());
        if (tracked && !field->unstableBits)
            return tracked;
        Term* term = newLeaf(Opaque, bitsOf(load));
        narrowToLoad(term, load->opcode());
        term->stable = tracked;
        term->unstableBits = tracked ? field->unstableBits : 0;
        return term;
    }

    Term* readComputation(const Operation* operation)
    {
        if (operation->as<PatchOperation>())
            return nullptr;
        std::array<Term*, 3> children { };
        for (unsigned index = 0; index < operation->numChildren(); ++index) {
            if (!operation->child(index)->type().isInt())
                return nullptr;
            children[index] = termOf(operation->child(index));
        }
        auto [a, b, c] = children;
        switch (Opcode opcode = operation->opcode()) {
        case Opaque:
            return a;
        case NotEqual:
            return negation(make(Equal, 32, { a, b }));
        case GreaterThan:
            return make(LessThan, 32, { b, a });
        case GreaterEqual:
            return negation(make(LessThan, 32, { a, b }));
        case LessEqual:
            return negation(make(LessThan, 32, { b, a }));
        case Above:
            return make(Below, 32, { b, a });
        case AboveEqual:
            return negation(make(Below, 32, { a, b }));
        case BelowEqual:
            return negation(make(Below, 32, { b, a }));
        default:
            return compute(opcode, 64, 0, 0, 0) ? make(opcode, bitsOf(operation), children) : nullptr;
        }
    }

    void readBlock(BlockInfo& info)
    {
        const Block* block = info.block;
        const Scope* scope = newScope(info.incoming.size() == 1 ? info.incoming[0].from->onEdge[info.incoming[0].successorIndex] : info.dominator->atEnd, &info);
        info.atHead = scope;
        forEachPhi(info, [&](uint32_t phi, unsigned bits) {
            if (m_sameAs[phi] != phi)
                return;
            Term* term = m_termOfNode[phi] = newLeaf(Phi, bits);
            term->payload = phi;
            term->blockOfPhi = &info;
        });
        info.rankBehindPhis = m_terms.size();
        Memory memory { };
        for (unsigned group = 0; group < TrackedField::numberOfGroups; ++group)
            memory[group] = definedTerm(memoryAtHead(info, group));

        size_t nextGuard = 0;
        for (const Operation* operation : block->operations()) {
            for (; nextGuard < info.guards.size() && info.guards[nextGuard]->position == operation->indexInBlock(); ++nextGuard) {
                Guard* guard = info.guards[nextGuard];
                if (guard->check)
                    m_goals.append({ guard, scope, termOf(guard->condition), guard->sufficientCondition ? termOf(guard->sufficientCondition) : nullptr });
                SetForScope isReadingCheck(m_isReadingCheck, !!guard->check);
                scope = scopeAssuming(termOf(guard->condition), true, scope);
            }
            uint8_t groupsWritten = m_groupsWritten[operation->index()];
            if (operation->opcode() == Phi || (!operation->type().isInt() && !groupsWritten))
                continue;
            Term* term = groupsWritten ? nullptr : isLoad(operation->opcode()) ? readLoad(operation, memory) : readComputation(operation);
            if (!term || term->size > maxSizeOfTerm) {
                term = newLeaf(Opaque, bitsOf(operation));
                if (isComparison(operation->opcode()))
                    std::tie(term->min, term->max) = std::pair(0, 1);
            }
            m_termOfNode[operation->index()] = term;
            for (unsigned group = 0; group < TrackedField::numberOfGroups; ++group) {
                if (groupsWritten >> group & 1)
                    memory[group] = term;
            }
        }

        info.atEnd = scope;
        for (unsigned index = 0; index < block->numSuccessors(); ++index) {
            const Operation* terminal = block->last();
            if (terminal->opcode() == Branch && block->numSuccessors() == 2)
                info.onEdge.append(scopeAssuming(termOf(terminal->child(0)), !index, scope));
            else if (terminal->opcode() == Switch && index < terminal->switchData().caseValues.size()) {
                Term* value = termOf(terminal->child(0));
                info.onEdge.append(scopeAssuming(make(Equal, 32, { value, constant(wrap(terminal->switchData().caseValues[index], value->bits), value->bits) }), true, scope));
            } else
                info.onEdge.append(scope);
        }
    }

    struct Goal {
        Guard* guard;
        const Scope* scope;
        Term* condition;
        Term* sufficientCondition;
    };

    const Procedure& m_procedure;
    std::span<const TrackedField> m_fields;
    BlockInfo m_root;
    Vector<BlockInfo> m_blocks;
    Vector<BlockInfo*> m_order;
    Vector<uint32_t> m_sameAs;
    Vector<uint8_t> m_groupsWritten;
    Vector<Term*> m_termOfNode;
    Vector<Goal> m_goals;
    Vector<Facts*> m_trail;
    SegmentedVector<Term, 64> m_terms;
    SegmentedVector<Scope, 64> m_scopes;
    SegmentedVector<Inequality, 32> m_inequalities;
    StdMap<std::tuple<unsigned, unsigned, unsigned, int64_t, Opcode, unsigned>, Term*> m_termsByForm;
    HashSet<uint64_t> m_failures;
    // Tells apart what failed under different assumptions.
    unsigned m_hypothesis { 0 };
    unsigned m_fuel { 0 };
    unsigned m_recursion { 0 };
    bool m_isReadingCheck { false };
    bool m_isMalformed { false };
};

} // namespace GuardProof

void proveGuards(const Procedure& procedure, std::span<const TrackedField> fields, std::span<Guard> guards)
{
    if (!guards.empty())
        GuardProof::Prover(procedure, fields).run(guards);
}

} } } // namespace JSC::AOT::Machine

#endif // ENABLE(AOT)
