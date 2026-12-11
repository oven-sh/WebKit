/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTBodyIndex.h"
#include "AOTIRProgram.h"
#include <wtf/BitVector.h>
#include <wtf/HashMap.h>
#include <wtf/OptionSet.h>

namespace JSC { namespace AOT { namespace Typed {

// Finds the arrays and the object literals of which every use is in sight. Primitives flow along edges, and objects that meet
// in a node become one Group. Whatever an operation without a rule here takes has escaped, and so has what meets an unknown value.
class RecordListFlow {
    WTF_MAKE_NONCOPYABLE(RecordListFlow);
public:
    using NodeID = uint32_t;
    using GroupID = uint32_t; // Zero is none.

    enum class Kind : uint8_t { Literal, Instance, Array, View, Map, Closure };
    enum class Trait : uint16_t {
        HasEscaped = 1 << 0,
        StaysAsWritten = 1 << 1,
        IsAppendedTo = 1 << 2,
        IsStoredIntoByKey = 1 << 3,
        IsShortened = 1 << 4,
        MayBeShared = 1 << 5,
        IsRecord = 1 << 6,
        IsList = 1 << 7,
        OutlivesCalls = 1 << 8,
        HasSecondName = 1 << 9,
        IsOneOfMany = 1 << 10,
        LiesInManyLists = 1 << 11,
        IsIterated = 1 << 12,
        IsCheaperAsObject = 1 << 13, // It holds doubles, which a slot keeps raw, or it is copied between lists.
    };

    struct Member {
        PropertyKeyID key; // None for the elements.
        NodeID node;
    };

    struct Group {
        bool has(Trait trait) const { return traits.contains(trait); }

        Kind kind { Kind::Literal };
        OptionSet<Trait> traits;
        GroupID parent { 0 };
        NodeID self { 0 };
        FunctionID function; // Of a closure, or the constructor of an instance.
        LayoutID layout;
        uint32_t numberOfKeysAtBirth { 0 };
        Vector<Member> members;
    };

    // An array that is made in a loop and is dead when the turn ends.
    struct ArrayOfTurn {
        FunctionID function;
        ValueID made;
        BlockID preheader;
    };

    RecordListFlow(const Program&, const BodyIndexTable&);

    // False if there is no list.
    bool run();

    bool isFollowed(FunctionID id) const { return m_functions[id.index()].isFollowed; }
    NodeID nodeOf(FunctionID id, ValueID value) const { return m_nodesOfValues[m_functions[id.index()].firstValue + value.index()]; }
    NodeID parameterOf(FunctionID id, unsigned entryParameter) const { return m_functions[id.index()].result + 1 + entryParameter; }
    NodeID resultOf(FunctionID id) const { return m_functions[id.index()].result; }
    bool mayBeNullish(NodeID node) const { return m_nodes[node].primitives & nullish; }

    GroupID find(GroupID);
    GroupID groupAt(NodeID node) { return find(m_nodes[node].group); }
    GroupID recordAt(NodeID node) { return at(groupAt(node)).has(Trait::IsRecord) ? groupAt(node) : 0; }
    GroupID listAt(NodeID node) { return at(groupAt(node)).has(Trait::IsList) ? groupAt(node) : 0; }
    GroupID recordsOf(GroupID list) { return groupAt(memberOf(list, { })); }
    Group& at(GroupID id) { return m_groups[find(id)]; }

    // Ordered by function. One of these may be a list of numbers, which has no records and one word for each element.
    std::span<const ArrayOfTurn> listsOfTurns() const { return m_arraysOfTurns.span(); }

    // The aggregates of a Data have consecutive groups, in preorder.
    GroupID firstGroupOfData(FunctionID id, ValueID data) const { return m_nodes[nodeOf(id, data)].group; }

    // The read of `a.f` in `a.f()`.
    static ValueID methodReadOf(const BodyIndex&, const BodyValue& call);
    // The literal in `[a, b] = [b, a]`.
    static ValueID literalTakenApartBy(const BodyIndex&, ValueID iterator);

private:
    enum : uint8_t {
        undefined = 1 << 0,
        null = 1 << 1,
        absent = 1 << 2,
        boolean = 1 << 3,
        number = 1 << 4,
        bigInt = 1 << 5,
        name = 1 << 6,
        unknown = 1 << 7,
        nullish = undefined | null,
    };
    static constexpr NodeID numberOfConstants = 256;
    static constexpr NodeID unknownNode = 0;
    static constexpr NodeID constant(uint8_t primitives) { return static_cast<uint8_t>(~primitives); }

    struct Node {
        uint8_t primitives { 0 };
        bool escapes : 1 { false };
        bool needsWholeObject : 1 { false };
        bool isOutsideFrames : 1 { false };
        bool isPending : 1 { false };
        GroupID group { 0 };
        uint32_t firstUse { 0 };
    };

    struct Use {
        enum class Kind : uint8_t { Copy, Sum, Arithmetic, Site };
        Kind kind;
        uint32_t target;
        uint32_t next;
    };

    struct Site {
        FunctionID function;
        ValueID value;
        bool isOpaque { false };
        bool hasHolder { false };
        bool hasCallee { false };
    };

    struct FollowedFunction {
        bool isFollowed { false };
        bool isNamed { false };
        uint32_t firstValue { 0 };
        NodeID result { 0 };
        GroupID closure { 0 };
        GroupID instance { 0 };
    };

    NodeID newNode();
    GroupID newGroup(Kind, OptionSet<Trait> = { });
    NodeID memberOf(GroupID, PropertyKeyID);
    NodeID variableNode(VariableID);
    NodeID environmentNode(LayoutID, uint32_t field);
    NodeID closureOf(FunctionID);
    GroupID instanceOf(LayoutID);

    void add(NodeID, uint8_t primitives, GroupID = 0);
    void pass(NodeID from, Use);
    void flow(NodeID from, NodeID to, Use::Kind = Use::Kind::Copy);
    void escape(NodeID);
    void keepWhole(NodeID node) { m_nodes[node].needsWholeObject = true; }
    void unite(GroupID, GroupID);
    void didEscape(GroupID);
    void solve();

    BitVector chooseModules() const;
    void exposeFunction(FunctionID);
    void exposeWhatIsNamedBy(FunctionID);
    void exposeBindings();
    void follow(FunctionID);
    NodeID followOperation(FunctionID, const BodyValue&);
    NodeID followOpaque(FunctionID, const BodyValue&);
    NodeID followAllocation(FunctionID, const BodyValue&);
    NodeID followData(const DataNode&);
    NodeID followCallOfBuiltin(FunctionID, const BodyValue&, BuiltinID);
    NodeID addSite(FunctionID, const BodyValue&, std::initializer_list<ValueID> watched);

    void evaluate(Site&);
    bool evaluateNamedAccess(FunctionID, const BodyValue&, GroupID holder);
    bool evaluateMethod(FunctionID, const BodyValue& call, GroupID receiver, PropertyKeyID);
    void enter(FunctionID callee, NodeID thisValue, std::span<const NodeID> arguments, NodeID result);
    bool callBack(FunctionID, ValueID callback, std::initializer_list<NodeID> arguments, NodeID result);
    BuiltinID lockedMemberOf(Kind, PropertyKeyID) const;
    bool isCountedLoop(const BodyIndex&, const BodyValue& step) const;

    void findWhatMayBeShared();
    bool choose();
    bool growsInInnerLoop(const ArrayOfTurn&) const;
    void chooseListsOfTurns();

    const Program& m_program;
    const BodyIndexTable& m_bodies;
    BuiltinID m_arrayFromLength;
    Vector<FollowedFunction> m_functions;
    Vector<NodeID> m_nodesOfValues;
    Vector<NodeID> m_nodesOfVariables;
    Vector<NodeID> m_firstNodesOfEnvironments;
    Vector<Node> m_nodes;
    Vector<Use> m_uses;
    Vector<Site> m_sites;
    Vector<ArrayOfTurn> m_arraysOfTurns;
    Vector<Group> m_groups;
    HashMap<uint64_t, NodeID> m_members;
    Vector<NodeID> m_pendingNodes;
    Vector<std::pair<GroupID, GroupID>> m_pendingUnions;
};

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
