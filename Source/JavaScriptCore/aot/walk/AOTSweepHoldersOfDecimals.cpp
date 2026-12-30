/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTSweep.h"

#if ENABLE(AOT)

#include "AOTFacts.h"
#include "AOTIRProgram.h"
#include "AOTOpcodeSets.h"
#include "AOTPlan.h"
#include "AOTSweepLiveness.h"
#include "AOTTypeArena.h"
#include <algorithm>
#include <ranges>
#include <wtf/SetForScope.h>

namespace JSC { namespace AOT { namespace Typed {

// total = total.add(price) of a class of the program. Where a loop only hands a new object on, and hands on what is in it as well, the object
// can be made on the ways out. The parameter keeps the last object that came from elsewhere, and another says whether a new one is owed.
class Sweep::HolderThatGoesRound {
public:
    HolderThatGoesRound(Sweep& sweep, ValueID parameter)
        : m_sweep(sweep)
        , m_code(*sweep.m_code)
        , m_types(sweep.m_inputs->types)
        , m_parameter(parameter)
        , m_head(m_code.blockOf(parameter))
    {
    }

    bool putOffBirth()
    {
        findLoop();
        if (!findHolders() || !findWaysOut())
            return false;
        for (size_t place = 0; place < m_code.at(m_birth).valuesOperands().size(); ++place) {
            if (!findField(place))
                return false;
        }
        SetForScope isOpen(m_code.m_isSwept, false);
        for (Holder& holder : m_holders)
            holder.isOwed = appendFlagTo(m_code.blockOf(holder.parameter));
        for (const WayOut& way : m_waysOut)
            makeOn(way);
        handOnFlags();
        return true;
    }

private:
    static constexpr uint32_t none = UINT32_MAX;
    // Each gets a copy of the birth.
    static constexpr size_t mostWaysOut = 8;
    using BlockMap = HashMap<uint32_t, uint32_t, IntHash<uint32_t>, WTF::UnsignedWithZeroKeyHashTraits<uint32_t>>;

    struct Holder {
        ValueID parameter;
        Vector<ValueID> fields { };
        ValueID isOwed { };
        bool isBeingAsked { false };
    };

    struct WayIn {
        EdgeID edge;
        uint32_t holder;
        ValueID birth { };
        uint32_t source { none };
    };

    // The edges lead to one block.
    struct WayOut {
        Vector<EdgeID> edges;
        uint32_t holder;
        Vector<BlockID> blocksBehind { };
    };

    struct CopyOfRecord : Draft {
        using Draft::Draft;
        using Draft::copyWordsOf;
    };

    bool isInLoop(BlockID block) const { return m_loop.get(block.index()); }
    bool isMadeInLoop(ValueID value) const { return !m_code.isConstant(value) && isInLoop(m_code.blockOf(value)); }
    bool fillsParameters(const Edge& edge) const { return edge.arguments().size() == m_code.at(edge.to).parameters().size(); }
    ValueID rootOf(ValueID value) const { return m_code.valueBehindNames<valuePreservingOpcodes>(value); }
    ValueID argumentFor(ValueID parameter, EdgeID edge) const { return m_code.at(edge).arguments()[m_code.at(m_code.blockOf(parameter)).placeOfParameter(parameter)]; }

    uint32_t holderOf(ValueID parameter) const
    {
        size_t place = m_holders.findIf([&](const Holder& holder) { return holder.parameter == parameter; });
        return place == notFound ? none : static_cast<uint32_t>(place);
    }

    void forEachEdgeInto(BlockID block, NOESCAPE const ScopedLambda<void(EdgeID, const Edge&)>& functor) const
    {
        for (EdgeID edge = m_code.at(block).firstEdgeIn(); edge; edge = m_code.at(edge).nextInto()) {
            if (isSweptEdgeTaken(m_code, m_sweep.m_states, edge, m_code.at(edge)))
                functor(edge, m_code.at(edge));
        }
    }

    void forEachEdgeOutOf(BlockID id, NOESCAPE const ScopedLambda<void(EdgeID, const Edge&)>& functor) const
    {
        const Block& block = m_code.at(id);
        for (uint32_t index = 0; index < block.terminator.numberOfEdges; ++index)
            functor(block.terminator.edge(index), m_code.at(block.terminator.edge(index)));
        if (EdgeID handler = handlerOfSweptBlock(block, m_sweep.m_states[id.index()]))
            functor(handler, m_code.at(handler));
    }

    void findLoop()
    {
        BitVector isInFront;
        Vector<BlockID> worklist;
        auto reach = [&](BitVector& reached, BlockID block) {
            if (block != m_head && !reached.set(block.index()))
                worklist.append(block);
        };
        for (const EntryOfCode& entry : m_code.entries())
            reach(isInFront, entry.block);
        while (!worklist.isEmpty())
            forEachEdgeOutOf(worklist.takeLast(), [&](EdgeID, const Edge& edge) { reach(isInFront, edge.to); });

        for (worklist.append(m_head); !worklist.isEmpty();) {
            forEachEdgeInto(worklist.takeLast(), [&](EdgeID, const Edge& edge) {
                if (!isInFront.get(edge.from.index()))
                    reach(m_loop, edge.from);
            });
        }
        m_loop.set(m_head.index());
    }

    ValueID birthOnlyHandedOnAs(ValueID argument) const
    {
        for (; isMadeInLoop(argument) && m_code.useCountOf(argument) == 1; argument = m_code.at(argument).operand(0)) {
            const Operation& made = m_code.at(argument);
            if (conversionsOfForm.contains(made.opcode))
                continue;
            const Program& program = m_sweep.m_inputs->program;
            if (made.opcode != Opcode::NewObject || made.prototypeOperand() || program.at(made.layout()).isEnvironment() || m_code.at(made.block()).handler || !birthMayMoveInSweep(program, m_sweep.m_inputs->facts, m_code, made))
                return { };
            const Operation& first = m_birth ? m_code.at(m_birth) : made;
            bool isAlike = made.layout() == first.layout() && made.type == first.type && made.flags == first.flags && std::ranges::equal(made.fields(), first.fields());
            return isAlike && made.fields().size() == made.valuesOperands().size() && !std::ranges::contains(made.valuesOperands(), ValueID()) ? argument : ValueID();
        }
        return { };
    }

    uint32_t findOrAddHolder(ValueID value)
    {
        static constexpr size_t mostHolders = 8;
        const Operation& atHead = m_code.at(m_parameter);
        const Operation& added = m_code.at(value);
        if (holderOf(value) == none && added.opcode == Opcode::Parameter && m_holders.size() < mostHolders && !m_code.at(added.block()).isHandlerBlock()
            && added.representation == atHead.representation && m_types.isSubset(atHead.type, added.type))
            m_holders.append({ value });
        return holderOf(value);
    }

    bool findHolders()
    {
        // They are searched one by one.
        static constexpr size_t mostParameters = 32;
        size_t waysLeft = 32;
        bool isUsual = true;
        m_holders.append({ m_parameter });
        for (uint32_t holder = 0; holder < m_holders.size() && isUsual; ++holder) {
            ValueID parameter = m_holders[holder].parameter;
            forEachEdgeInto(m_code.blockOf(parameter), [&](EdgeID id, const Edge& edge) {
                isUsual = isUsual && fillsParameters(edge) && edge.arguments().size() <= mostParameters && --waysLeft;
                ValueID argument = isUsual && isInLoop(edge.from) ? argumentFor(parameter, id) : ValueID();
                if (!argument || !isMadeInLoop(argument))
                    return;
                WayIn way { id, holder, birthOnlyHandedOnAs(argument), findOrAddHolder(argument) };
                if (way.birth && !m_birth) {
                    m_birth = way.birth;
                    m_birthAsArgument = argument;
                }
                if (way.birth || way.source != none)
                    m_waysIn.append(way);
            });
            for (size_t block : m_loop) {
                forEachEdgeOutOf(BlockID(block), [&](EdgeID, const Edge& edge) {
                    for (size_t place = 0; place < edge.arguments().size() && isInLoop(edge.to); ++place) {
                        if (ValueID target = m_code.at(edge.to).parameters()[place]; edge.arguments()[place] == parameter && m_code.isNeeded(target))
                            findOrAddHolder(target);
                    }
                });
            }
        }
        return isUsual && m_birth;
    }

    // They have to stand behind their branch, and take along what stands in front of them.
    ValueID lastNarrowedValueIn(BlockID block) const
    {
        ValueID value = m_code.lastOperationOf(block);
        while (value && m_code.at(value).opcode != Opcode::Narrowed)
            value = m_code.at(value).previous;
        return value;
    }

    bool narrowedValuesMayMoveOutOf(BlockID block) const
    {
        for (ValueID value = lastNarrowedValueIn(block); value; value = m_code.at(value).previous) {
            const Operation& operation = m_code.at(value);
            if (!m_code.at(block).parameters().empty() || (operation.opcode != Opcode::Narrowed && !operationsThatStandAmongNarrowedValues.contains(operation.opcode)))
                return false;
            if (std::ranges::any_of(operation.operands(), [&](ValueID operand) { return operand && holderOf(operand) != none; }))
                return false;
        }
        return true;
    }

    bool handsOnHolder(EdgeID edge) const
    {
        return std::ranges::any_of(m_code.at(edge).arguments(), [&](ValueID argument) { return argument && holderOf(argument) != none; });
    }

    bool leaveBy(EdgeID id, uint32_t holder)
    {
        if (size_t place = m_waysOut.findIf([&](const WayOut& way) { return way.edges.contains(id); }); place != notFound)
            return m_waysOut[place].holder == holder;
        m_waysOut.append({ { id }, holder });
        return m_waysOut.size() <= mostWaysOut;
    }

    bool hasRoomForBirth(const WayOut& way) const
    {
        BlockID target = m_code.at(way.edges[0]).to;
        bool edgesAreUsual = std::ranges::all_of(way.edges, [&](EdgeID edge) { return fillsParameters(m_code.at(edge)) && (way.edges.size() == 1 || !handsOnHolder(edge)); });
        return edgesAreUsual && !m_code.at(target).isHandlerBlock() && narrowedValuesMayMoveOutOf(target) && m_types.isSubset(m_code.at(m_birth).type, m_code.at(m_holders[way.holder].parameter).type);
    }

    bool findWaysOut()
    {
        Vector<std::pair<BlockID, uint32_t>> uses;
        bool isUnseenInLoop = true;
        bool computesWithDecimals = false;
        for (BlockID id : m_sweep.m_reachedInPostorder) {
            auto noteUse = [&](ValueID used, bool mayStandInLoop) {
                if (!used || !isMadeInLoop(used) || holderOf(m_code.valueBehindNames<conversionsOfForm>(used)) == none)
                    return;
                if (isInLoop(id))
                    isUnseenInLoop &= mayStandInLoop;
                else if (holderOf(used) == none)
                    isUnseenInLoop = false;
                else
                    uses.append({ id, holderOf(used) });
            };
            for (ValueID value : m_code.valuesOf(id)) {
                const Operation& operation = m_code.at(value);
                computesWithDecimals |= operation.opcode == Opcode::Call && (operation.meetsDecimalsAlone() || operation.mayMeetDecimals()) && isInLoop(id);
                bool holdsForOlderObject = operation.opcode == Opcode::CheckProof && m_types.isSubset(m_code.at(m_parameter).type, operation.checkedType());
                forEachOperandNeededBySweep(operation, [&](ValueID operand) { noteUse(operand, conversionsOfForm.contains(operation.opcode) || holdsForOlderObject); });
            }
            forEachValueReadAtEndOfSweptBlock(m_code.at(id), [&](ValueID read) { noteUse(read, false); });
            forEachEdgeOutOf(id, [&](EdgeID edgeID, const Edge& edge) {
                std::span<const ValueID> parameters = m_code.at(edge.to).parameters();
                for (size_t place = 0; place < std::min(parameters.size(), edge.arguments().size()); ++place) {
                    ValueID argument = edge.arguments()[place];
                    if (!m_code.isNeeded(parameters[place]))
                        continue;
                    uint32_t holder = isInLoop(id) ? holderOf(argument) : none;
                    if (holder == none)
                        noteUse(argument, false);
                    else
                        isUnseenInLoop &= isInLoop(edge.to) ? holderOf(parameters[place]) != none : leaveBy(edgeID, holder);
                }
            });
            if (!isUnseenInLoop)
                return false;
        }
        if (!computesWithDecimals)
            return false;

        return findWaysInFrontOf(WTF::move(uses)) && m_waysOut.size() <= mostWaysOut && std::ranges::all_of(m_waysOut, [&](const WayOut& way) { return hasRoomForBirth(way); });
    }

    // The object is made in front of each block at which ways out of the loop meet, unless it has been seen on one of them.
    bool findWaysInFrontOf(Vector<std::pair<BlockID, uint32_t>>&& uses)
    {
        Vector<BlockID> blocksThatSee = WTF::map(uses, [](auto& use) { return use.first; });
        BlockMap holdersAlive;
        while (!uses.isEmpty()) {
            auto [block, holder] = uses.takeLast();
            if (auto result = holdersAlive.add(block.index(), holder); !result.isNewEntry) {
                if (result.iterator->value != holder)
                    return false;
                continue;
            }
            forEachEdgeInto(block, [&](EdgeID, const Edge& edge) {
                if (!isInLoop(edge.from))
                    uses.append({ edge.from, holder });
            });
        }

        for (const WayOut& way : m_waysOut)
            blocksThatSee.append(m_code.at(way.edges[0]).to);
        BitVector hasBeenSeen;
        BitVector namesObject;
        for (BlockID block : blocksThatSee)
            namesObject.set(block.index());
        while (!blocksThatSee.isEmpty()) {
            forEachEdgeOutOf(blocksThatSee.takeLast(), [&](EdgeID, const Edge& edge) {
                if (holdersAlive.contains(edge.to.index()) && !hasBeenSeen.set(edge.to.index()))
                    blocksThatSee.append(edge.to);
            });
        }

        Vector<WayOut> ways;
        BitVector waysNeeded;
        BlockMap waysInFront;
        Vector<EdgeID> edgesBack;
        for (BlockID block : m_sweep.m_reachedInPostorder | std::views::reverse) {
            auto alive = holdersAlive.find(block.index());
            if (alive == holdersAlive.end())
                continue;
            WayOut meeting { { }, alive->value };
            uint32_t inFront = none;
            bool waysMeet = false;
            forEachEdgeInto(block, [&](EdgeID id, const Edge& edge) {
                auto found = waysInFront.find(edge.from.index());
                if (found == waysInFront.end() && !isInLoop(edge.from))
                    return edgesBack.append(id);
                meeting.edges.append(id);
                waysMeet |= found == waysInFront.end() || (inFront != none && inFront != found->value);
                inFront = waysMeet ? none : found->value;
            });
            if (waysMeet) {
                if (std::ranges::any_of(meeting.edges, [&](EdgeID edge) { return namesObject.get(m_code.at(edge).from.index()) || hasBeenSeen.get(m_code.at(edge).from.index()); }))
                    return false;
                inFront = ways.size();
                ways.append(WTF::move(meeting));
            }
            // Handlers come ahead of what they guard.
            if (inFront == none)
                return false;
            waysInFront.add(block.index(), inFront);
            ways[inFront].blocksBehind.append(block);
            if (namesObject.get(block.index()))
                waysNeeded.set(inFront);
        }
        if (std::ranges::any_of(edgesBack, [&](EdgeID edge) { return waysInFront.get(m_code.at(edge).from.index()) != waysInFront.get(m_code.at(edge).to.index()); }))
            return false;

        for (size_t needed : waysNeeded) {
            WayOut& way = ways[needed];
            if (m_waysOut.containsIf([&](const WayOut& other) { return way.edges.contains(other.edges[0]) && other.holder != way.holder; }))
                return false;
            m_waysOut.removeAllMatching([&](const WayOut& other) { return way.edges == other.edges; });
            m_waysOut.append(WTF::move(way));
        }
        return true;
    }

    bool isSameValue(ValueID first, ValueID second) const
    {
        if (first == second)
            return true;
        const Operation& one = m_code.at(first);
        const Operation& other = m_code.at(second);
        return m_code.isConstant(first) && m_code.isConstant(second) && primitiveConstants.contains(one.opcode) && one.opcode == other.opcode && one.flags == other.flags && std::ranges::equal(one.payload(), other.payload());
    }

    // Whether that is what the field holds wherever a new object is owed.
    bool holds(uint32_t holder, size_t place, ValueID value)
    {
        bool isParameter = !m_code.isConstant(value) && m_code.at(value).opcode == Opcode::Parameter && m_code.blockOf(value) == m_code.blockOf(m_holders[holder].parameter);
        return std::ranges::all_of(m_waysIn, [&](const WayIn& way) {
            if (way.holder != holder)
                return true;
            ValueID brought = valueBroughtBy(way, place);
            ValueID handedOn = isParameter ? argumentFor(value, way.edge) : value;
            return brought && handedOn && isSameValue(rootOf(handedOn), brought);
        });
    }

    ValueID valueBroughtBy(const WayIn& way, size_t place)
    {
        return way.birth ? rootOf(m_code.at(way.birth).valuesOperands()[place]) : fieldOf(way.source, place);
    }

    ValueID fieldOf(uint32_t holder, size_t place)
    {
        if (!m_holders[holder].fields[place])
            m_holders[holder].fields[place] = findFieldOfJoin(holder, place);
        return m_holders[holder].fields[place];
    }

    ValueID findFieldOfJoin(uint32_t holder, size_t place)
    {
        if (!m_searchesLeft || m_holders[holder].isBeingAsked)
            return { };
        --m_searchesLeft;
        ValueID brought;
        {
            SetForScope isBeingAsked(m_holders[holder].isBeingAsked, true);
            for (size_t way = 0; way < m_waysIn.size() && !brought; ++way)
                brought = m_waysIn[way].holder == holder ? valueBroughtBy(m_waysIn[way], place) : ValueID();
        }
        // What comes round to the head of an inner loop counts on the answer.
        auto isField = [&](ValueID value) {
            auto known = WTF::map(m_holders, [&](const Holder& each) { return each.fields[place]; });
            m_holders[holder].fields[place] = value;
            if (holds(holder, place, value))
                return true;
            for (size_t each = 0; each < known.size(); ++each)
                m_holders[each].fields[place] = known[each];
            return false;
        };
        if (!brought || (!isMadeInLoop(brought) && isField(brought)))
            return brought;
        for (ValueID parameter : m_code.at(m_code.blockOf(m_holders[holder].parameter)).parameters()) {
            if (m_code.isNeeded(parameter) && isField(parameter))
                return parameter;
        }
        bool standsInFront = m_code.blockOf(brought) == m_head && m_code.at(brought).opcode == Opcode::Parameter;
        return standsInFront && isField(brought) ? brought : ValueID();
    }

    bool findField(size_t place)
    {
        const Operation& birth = m_code.at(m_birth);
        ValueID operand = birth.valuesOperands()[place];
        const PlacedSlot& slot = m_sweep.m_inputs->plan.slot(birth.layout(), birth.fields()[place]);
        auto isField = [&](ValueID value) {
            for (Holder& holder : m_holders) {
                holder.fields.resize(place + 1);
                holder.fields[place] = { };
            }
            m_holders[0].fields[place] = value;
            return holds(0, place, value) && std::ranges::all_of(m_waysOut, [&](const WayOut& way) {
                ValueID field = fieldOf(way.holder, place);
                if (!field)
                    return false;
                TypeID type = m_code.at(field).type;
                return isSameValue(field, operand)
                    || (nameInFormOf(operand, field) && (!slot.type || m_types.isSubset(type, slot.type)) && (!slot.provenType || m_types.isSubset(type, slot.provenType)));
            });
        };
        if (!isMadeInLoop(rootOf(operand)) && isField(rootOf(operand)))
            return true;
        return std::ranges::any_of(m_code.at(m_head).parameters(), [&](ValueID parameter) {
            return m_code.isNeeded(parameter) && isField(parameter);
        });
    }

    ValueID nameInFormOf(ValueID name, ValueID value) const
    {
        for (; m_code.at(name).representation != m_code.at(value).representation; name = m_code.at(name).operand(0)) {
            if (!conversionsOfForm.contains(m_code.at(name).opcode))
                return { };
        }
        return name;
    }

    ValueID appendCopy(BlockID block, ValueID original, TypeID type, NOESCAPE const ScopedLambda<ValueID(ValueID)>& operandFor)
    {
        Operation record = m_code.at(original);
        CopyOfRecord copy(record.opcode);
        copy.copyWordsOf(record, [&](ValueID operand) {
            ValueID value = operandFor(operand);
            return m_code.isConstant(value) ? Reference::constant(value) : Reference::value(value);
        });
        copy.representation = record.representation;
        ValueID appended = m_code.append(block, copy, type, record.traits());
        if (const Effects* believed = m_code.effectsBelievedOf(original))
            m_code.noteEffectsBelieved(appended, Effects(*believed));
        return appended;
    }

    ValueID inFormOf(ValueID name, ValueID value, BlockID block)
    {
        if (m_code.at(name).representation == m_code.at(value).representation)
            return value;
        ValueID operand = inFormOf(m_code.at(name).operand(0), value, block);
        return appendCopy(block, name, m_code.at(value).type, [&](ValueID) { return operand; });
    }

    ValueID appendFlagTo(BlockID id)
    {
        Block& block = m_code.m_blocks[id.index()];
        Vector<ValueID> parameters(block.parameters());
        SetForScope isEmpty(block.m_last, ValueID());
        SetForScope hasNotEnded(block.terminator.isSet, false);
        block.m_numberOfParameters = 0;
        parameters.append(m_code.appendParameter(id, TypeTable::boolean, Representation::Boolean, m_code.at(m_parameter).origin()));
        m_code.setParameters(id, parameters.span());
        return parameters.last();
    }

    void lead(EdgeID edge, BlockID to, std::span<const ValueID> arguments)
    {
        SetForScope isSwept(m_code.m_isSwept, true);
        m_code.retargetSweptEdge(edge, to, arguments);
    }

    void makeOn(const WayOut& way)
    {
        const Holder& holder = m_holders[way.holder];
        BlockID target = m_code.at(way.edges[0]).to;
        Origin origin = m_code.at(m_birth).origin();
        BlockFrequency frequency = std::max(m_code.at(target).frequency, std::ranges::min(way.edges | std::views::transform([&](EdgeID edge) { return m_code.at(m_code.at(edge).from).frequency; })));
        auto addBlock = [&] {
            BlockID block = m_code.addBlock(BlockRole::Ordinary, frequency);
            m_code.setLoopMarks(block, m_code.at(target).isInLoop, false);
            return block;
        };
        BlockID test = addBlock();
        Vector<ValueID> passedOn(m_code.at(way.edges[0]).arguments());
        Vector<size_t> placesThatMeet;
        for (size_t place = 0; place < passedOn.size() && way.edges.size() > 1; ++place) {
            ValueID parameter = m_code.at(target).parameters()[place];
            if (!m_code.isNeeded(parameter))
                continue;
            placesThatMeet.append(place);
            passedOn[place] = m_code.appendParameter(test, m_code.at(parameter).type, m_code.at(parameter).representation, origin);
        }
        auto thoseThatMeet = [&](std::span<const ValueID> values) {
            return WTF::map(placesThatMeet, [&](size_t place) { return values[place]; });
        };
        m_code.setParameters(test, thoseThatMeet(passedOn.span()).span());
        BlockID maker = addBlock();
        BlockID join = addBlock();
        ValueID object = m_code.appendParameter(join, m_code.at(holder.parameter).type, m_code.at(holder.parameter).representation, origin);
        m_code.setParameters(join, singleElementSpan(object));

        ValueID* link = &m_code.m_blocks[target.index()].m_last;
        for (ValueID last = lastNarrowedValueIn(target); *link != last;)
            link = &m_code.m_operations[link->index()].previous;
        m_code.m_blocks[test.index()].m_last = std::exchange(*link, ValueID());
        for (ValueID moved = m_code.lastOperationOf(test); moved; moved = m_code.at(moved).previous)
            m_code.m_operations[moved.index()].blockIndex = test.index();
        m_code.endWithBranch(test, holder.isOwed, origin);

        Vector<ValueID> values;
        for (ValueID operand : m_code.at(m_birth).valuesOperands()) {
            ValueID field = holder.fields[values.size()];
            values.append(isSameValue(field, operand) ? operand : inFormOf(operand, field, maker));
        }
        size_t next = 0;
        ValueID made = inFormOf(m_birthAsArgument, appendCopy(maker, m_birth, m_code.at(m_birth).type, [&](ValueID) { return values[next++]; }), maker);

        auto renamed = [&](std::span<const ValueID> names) {
            return WTF::map(names, [&](ValueID name) { return name == holder.parameter ? object : name; });
        };
        lead(m_code.at(test).terminator.taken(), maker, { });
        lead(m_code.at(test).terminator.notTaken(), join, singleElementSpan(holder.parameter));
        lead(m_code.endWithJump(maker, origin), join, singleElementSpan(made));
        lead(m_code.endWithJump(join, origin), target, renamed(passedOn.span()).span());
        for (EdgeID edge : way.edges)
            lead(edge, test, thoseThatMeet(m_code.at(edge).arguments()).span());

        auto renameOperandsOf = [&](const Instruction& instruction) {
            std::ranges::replace(spanConstCast<ValueID>(instruction.operands()), holder.parameter, object);
        };
        for (BlockID id : way.blocksBehind) {
            Block& block = m_code.m_blocks[id.index()];
            for (ValueID value = block.m_last; value; value = m_code.at(value).previous)
                renameOperandsOf(m_code.at(value));
            renameOperandsOf(block.terminator);
            if (block.subject == holder.parameter)
                block.subject = object;
            forEachEdgeOutOf(id, [&](EdgeID out, const Edge& edge) {
                if (std::ranges::contains(edge.arguments(), holder.parameter))
                    lead(out, edge.to, renamed(edge.arguments()).span());
            });
        }
    }

    void handOnFlags()
    {
        auto constant = [&](bool value) {
            Draft draft(Opcode::Boolean);
            draft.setBoolean(value);
            draft.representation = Representation::Boolean;
            return m_code.addConstant(draft, TypeArena::fromPrimitives(value ? Primitive::True : Primitive::False));
        };
        ValueID yes = constant(true);
        ValueID no = constant(false);
        for (uint32_t holder = 0; holder < m_holders.size(); ++holder) {
            BlockID block = m_code.blockOf(m_holders[holder].parameter);
            Vector<EdgeID> edges;
            for (EdgeID edge = m_code.at(block).firstEdgeIn(); edge; edge = m_code.at(edge).nextInto()) {
                if (m_code.at(edge).to == block)
                    edges.append(edge);
            }
            for (EdgeID edge : edges) {
                size_t found = m_waysIn.findIf([&](const WayIn& way) { return way.edge == edge && way.holder == holder; });
                Vector<ValueID> arguments(m_code.at(edge).arguments());
                if (found != notFound && m_waysIn[found].birth)
                    arguments[m_code.at(block).placeOfParameter(m_holders[holder].parameter)] = m_parameter;
                arguments.append(found == notFound ? no : m_waysIn[found].birth ? yes : m_holders[m_waysIn[found].source].isOwed);
                lead(edge, block, arguments.span());
            }
        }
    }

    Sweep& m_sweep;
    Code& m_code;
    TypeArena& m_types;
    ValueID m_parameter;
    BlockID m_head;
    BitVector m_loop;
    ValueID m_birth;
    ValueID m_birthAsArgument;
    Vector<Holder> m_holders;
    Vector<WayIn> m_waysIn;
    Vector<WayOut> m_waysOut;
    unsigned m_searchesLeft { 1024 };
};

bool Sweep::putOffBirthOfHolderThatGoesRound()
{
    static constexpr uint32_t mostSweeps = 8;
    const Code& code = *m_code;
    if (m_totals.holdersOfDecimalsMadeBehindLoops == mostSweeps || !code.hasLoops() || code.hasSuspensions() || code.role() != CodeRole::Body || !code.has(Mechanism::EscapeAnalysis, m_inputs->facts)
        || !code.opcodesOfValues().contains(Opcode::NewObject) || !code.opcodesOfValues().contains(Opcode::Call))
        return false;
    // Each looks at all of the code.
    unsigned triesLeft = 16;
    for (BlockID head : m_reachedInPostorder) {
        if (!code.at(head).isLoopHead || code.at(head).isEntry || code.at(head).isHandlerBlock())
            continue;
        for (ValueID parameter : code.at(head).parameters()) {
            if (!code.isNeeded(parameter) || !m_inputs->types.at(code.at(parameter).type).hasOnlyLayouts())
                continue;
            if (!triesLeft--)
                return false;
            if (!HolderThatGoesRound(*this, parameter).putOffBirth())
                continue;
            ++m_totals.holdersOfDecimalsMadeBehindLoops;
            m_hasMovedBirths = true;
            return true;
        }
    }
    return false;
}

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
