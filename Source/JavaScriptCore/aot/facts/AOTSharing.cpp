/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTSharing.h"

#if ENABLE(AOT)

#include "AOTBuildContext.h"
#include "AOTEnforcedFields.h"
#include "AOTSharingFlow.h"
#include "AOTSharingGraph.h"

// The second half of the sharing analysis: where and when the steps of a Flow run, and which of their accesses can race.

namespace JSC { namespace AOT { namespace Typed {

// Whatever has no row is Shared.
struct SharingTables {
    WTF_DEPRECATED_MAKE_STRUCT_FAST_ALLOCATED(SharingTables);

    struct OfValue {
        Sharing operation { Sharing::Confined };
        Sharing value { Sharing::Confined };
    };

    struct OfFunction {
        const BodyIndex* body { nullptr };
        Vector<OfValue> values; // Empty if the body was not followed.
        Vector<uint32_t> positionsOfSharedRegExps; // Sorted.
        Sharing operations { Sharing::Confined };
        Sharing call { Sharing::Confined };
        Sharing closures { Sharing::Confined };
        bool mayRunOffMainThread { false };
        bool checksThatItStartsAlone { false };
        bool checksThreadAtStart { false };
        bool checksThreadWhenResumed { false };
        bool standsForBuiltin { false };
        bool isNeverCalled { false };
    };

    struct OfLayout {
        Sharing objects { Sharing::Confined };
        Sharing singleNames { Sharing::Confined };
        Vector<Sharing> fields; // Only of an environment.
    };

    const OfFunction* find(FunctionID id) const { return id && id.index() < functions.size() ? &functions[id.index()] : nullptr; }

    Vector<OfFunction> functions;
    Vector<OfLayout> layouts;
    Vector<Sharing> variables;
    Vector<Sharing> kinds;
    SharingAnalysis::Graph graph;
    std::optional<Vector<FunctionID>> onlyEntriesOfThreads;
    bool mustHideCurrentThread { false };
    BitVector membersToLock;
    bool mayChangeStorageOfSharedViews { true };
    Vector<Wire::SharingRemarkRecord> remarks;
    bool namesRestrict { false };
    Wire::FaultInjection injectedFaults { };
    bool tellsLibraryApart { false };
    bool expectsNoAddon { false };
    BitVector layoutsFrozen;
    BitVector layoutsLosingAnyKey;
    HashSet<uint64_t> deletedKeysOfLayouts;
    BitVector layoutsOfLibrary;
    // From unknown objects.
    BitVector keysDeletedByProgram;
    BitVector keysDeletedByLibrary;
    // By layout and key, of which one may be none and then stands for any.
    struct Redefinition {
        OptionSet<FieldForm> given;
        OptionSet<FieldForm> taken;
    };
    HashMap<uint64_t, Redefinition> redefinitions;
    // Access by name would cost too much for the records of arithmetic loops, and for those of Atomics, which would take the lock too.
    BitVector keysOfAtomics;
    HashSet<uint64_t> fieldsUsedInProducts;
    bool isHot(LayoutID, PropertyKeyID) const;
};

namespace SharingAnalysis {

static void raise(Sharing& sharing, Sharing other) { sharing = std::max(sharing, other); }

// A set of the steps that publish objects. Steps share bits once there are too many.
using Events = uint64_t;
static constexpr Events allEvents = std::numeric_limits<Events>::max();
static constexpr Events eventOfUnknownCode = 1;
static constexpr Events endOfThread = 2; // Or of its function. No step has it, so it is only in the age of a reference that may be of any age.

// There is one main thread, and any number of others.
enum class Use : uint8_t { MainReads = 1 << 0, MainWrites = 1 << 1, ThreadReads = 1 << 2, ThreadWrites = 1 << 3 };
using Uses = OptionSet<Use>;
static constexpr Uses readingUses { Use::MainReads, Use::ThreadReads };

static Sharing sharingOf(Uses uses)
{
    if (uses.contains(Use::ThreadWrites) || uses.containsAll({ Use::MainWrites, Use::ThreadReads }))
        return Sharing::Shared;
    return uses.contains(Use::ThreadReads) ? Sharing::ReadOnly : Sharing::Confined;
}

// The items of a list, by a number that each has.
class ItemsByNumber {
public:
    template<typename Item, typename NumberOf>
    ItemsByNumber(size_t count, const Vector<Item>& items, const NumberOf& numberOf)
        : m_items(items.size())
    {
        m_starts.fill(0, count + 1);
        for (const Item& item : items)
            ++m_starts[numberOf(item)];
        std::partial_sum(m_starts.begin(), m_starts.end(), m_starts.begin());
        for (size_t index = items.size(); index--;)
            m_items[--m_starts[numberOf(items[index])]] = index;
    }

    std::span<const uint32_t> operator[](size_t number) const { return m_items.subspan(m_starts[number], m_starts[number + 1] - m_starts[number]); }

private:
    Vector<uint32_t> m_starts;
    Vector<uint32_t> m_items;
};

class Classifier {
public:
    explicit Classifier(Flow& flow)
        : m_flow(flow)
        , m_program(flow.program)
        , m_edgesFrom(flow.steps.size(), flow.edges, [](auto& edge) { return edge.from.index(); })
        , m_edgesTo(flow.activations.size(), flow.edges, [](auto& edge) { return edge.to.index(); })
        , m_copiesFrom(flow.nodes.size(), flow.copies, [](auto& copy) { return copy.first.index(); })
        , m_objects(flow.objects.size())
        , m_steps(flow.steps.size())
    {
        m_ages.fill(0, flow.nodes.size());
        m_eventsOfActivations.fill(0, flow.activations.size());
    }

    // False if that takes too much work.
    bool findWhatIsPublished();
    // Whether the flow has more to follow.
    bool revealEscapesToThreads(unsigned round);
    void findRaces();
    void fill(SharingTables&);
    Graph makeGraph();
    void explain(SharingTables&);
    bool threadsRunUnknownCode() const { return m_offMainThread.contains(m_flow.unknownStep); }
    bool sharesUnknown() const { return m_unknown == Sharing::Shared; }

private:
    struct OfObject {
        bool isSharedAsWhole() const { return isAlwaysShared || sharingOf(ofStorage | (all & readingUses)) == Sharing::Shared; }

        Events publishedBy { 0 };
        Step firstPublisher;
        Step writer;
        Step settlerOffMainThread;
        Uses all;
        Uses ofStorage; // The writes that may move or add properties.
        Uses ofAnyName;
        bool isUsedByThreads { false };
        bool isLockedByThreads { false }; // By the engine, to read it. Only a store can disturb that, and not a property that is made on demand.
        bool mayLoseFields { false };
        bool isAlwaysShared { false };
        std::optional<Vector<Object>> prototypes;
    };

    struct OfStep {
        Events ownEvent { 0 };
        Events events { 0 }; // With those of what it calls.
        Sharing sharing { Sharing::Confined };
        Object cause;
    };

    // Steps, closed under what they run.
    struct Region {
        bool contains(Step step) const { return steps.get(step.index()); }

        BitVector steps;
        BitVector activations;
        BitVector activationsWithAnyStep;
        SetOfWords blocks;
        Vector<Step> worklist;
    };

    struct Effect {
        bool writes;
        bool isOfOneName;
        bool precedesHeirs { false }; // No lookup through an heir can race with it.
    };

    OfObject& at(Object object) { return m_objects[object.index()]; }
    OfStep& at(Step step) { return m_steps[step.index()]; }
    bool threadsRunLocalCode() const { return m_offMainThread.contains(m_flow.localStep); }
    // Threads run code of the main side too, and a ThreadLocal takes objects from one side to the other without publishing them.
    bool mayRunOnThread(Step step) { return m_flow.sideOf(step) == Side::Thread || m_offMainThread.contains(step); }
    bool mayBeMadeOnThread(const ObjectData& data) const { return data.side == Side::Thread || (data.maker && m_offMainThread.activationsWithAnyStep.get(data.maker.index())); }
    bool isSettledByLocalCode(Object promise) { return promise == localObject || m_flow.at(promise).localReach != Reach::Followed || m_flow.at(promise).isSettledByLocalCode; }

    std::span<const Step> stepsOf(Activation, BlockID);
    void include(Region&, Step);
    void include(Region&, Activation);
    void includeWhatFollows(Region&, Step);
    void close(Region&);
    BitVector findWhatMaySpawn(Activation leftOut);
    bool mayEnterItself(Activation);
    BitVector modulesEvaluatedBefore(ModuleID) const;
    void findModulesThatStartAlone(const BitVector& maySpawn);
    void findWhatRunsBesideThreads();
    void threadRunsUnknownCode(Step);
    void findWhatThreadsThrow();
    void findWhatRunsOffMainThread();
    void letThreadsRunStartUp(Activation except = { });
    void findMigrations();
    void findWhetherLocalCodeIsShared();
    void publishResultsLeftWithLibrary();
    void reachInResult(std::span<const Object>, BitVector& reached, Vector<Object>& pending);

    std::span<const Object> prototypesOf(Object);
    BitVector findHeirsWithElements();
    bool isPublished(Object, Events age = allEvents);
    bool passesOnContents(Object);
    bool mayEscapeOnlyAsResult(Object);
    void publish(Object, Events, Step);
    void publish(Step, Node);
    void publishWhatWakesJoinedThreads();
    void publishRejectionsOfJoins();
    void publishContents();
    void findEventsOfCalls();
    Vector<Events> eventsOnWaysFromDominators(Activation, const Vector<Events>& ofBlocks);
    void age(Node, Events);
    void ageUses();
    void spreadAges();

    Effect effectOf(const AccessData&, Object);
    template<typename Direct, typename Inherited> void forEachRacingAccess(const Direct&, const Inherited&);
    void findChangesOfStorage();
    Sharing sharingOfObject(Object);
    BitVector shareModulesForThreads(SharingTables&);
    void fillLibrary(SharingTables&, Sharing most);
    void fillChecksOfThread(SharingTables&);
    void fillLayouts(SharingTables&, Sharing SharingTables::OfLayout::*, Sharing ofLibrary, Sharing ofUnknown, Sharing ofLocal, const ScopedLambda<Sharing(Object)>&);
    void appendForGraph(Graph::Few<Object>&, std::span<const Object>);
    void describeObject(Graph&, Object);
    void describeFunctions(Graph&);
    Wire::SourceLocation locationOf(Step);

    Flow& m_flow;
    const Program& m_program;
    ItemsByNumber m_edgesFrom;
    ItemsByNumber m_edgesTo;
    ItemsByNumber m_copiesFrom;
    Vector<OfObject> m_objects;
    Vector<OfStep> m_steps;

    Region m_besideThreads; // The rest runs before the first thread is started.
    Region m_offMainThread;
    BitVector m_startsAlone; // By activation, for the bodies of modules.
    Vector<Step> m_migrations;
    BitVector m_migratingReactions;
    Vector<Step> m_callersOfUnknownCode;

    // By node: what may have happened on this thread since the object that it refers to was made.
    Vector<Events> m_ages;
    Vector<Events> m_eventsOfActivations;
    Vector<Node> m_agedNodes;
    Vector<Object> m_publishedObjects;
    unsigned m_numberOfEvents { 0 };
    bool m_hasChanged { false };

    MapOfWords<Uses> m_usesOfNames;
    Sharing m_unknown { Sharing::Confined };
    Sharing m_local { Sharing::Confined };
    Sharing m_library { Sharing::Confined }; // Its own code and objects.
    Step m_sharerOfUnknown;
    bool m_mayChangeStorage { false };
};

// Where and when steps run.

std::span<const Step> Classifier::stepsOf(Activation activation, BlockID block)
{
    auto found = std::ranges::equal_range(m_flow.at(activation).steps, block.bits(), { }, [&](Step step) { return m_flow.at(step).block.bits(); });
    return { found.begin(), found.end() };
}

void Classifier::include(Region& region, Step step)
{
    if (region.steps.set(step.index()))
        return;
    region.activationsWithAnyStep.set(m_flow.at(step).activation.index());
    region.worklist.append(step);
    m_hasChanged = true;
}

void Classifier::include(Region& region, Activation activation)
{
    if (region.activations.set(activation.index()))
        return;
    for (Step step : m_flow.at(activation).steps)
        include(region, step);
}

void Classifier::includeWhatFollows(Region& region, Step first)
{
    const StepData& data = m_flow.at(first);
    if (!data.block || region.activations.get(data.activation.index()))
        return include(region, first);
    for (Step step : stepsOf(data.activation, { }))
        include(region, step);
    for (Step step : stepsOf(data.activation, data.block)) {
        if (step.index() > first.index())
            include(region, step);
    }
    const BodyIndex& body = m_flow.facts.bodies().at(m_flow.at(data.activation).function);
    Vector<BlockID, 16> blocks { data.block };
    while (!blocks.isEmpty()) {
        body.block(blocks.takeLast()).forEachOutgoingEdge([&](BodyTarget target, bool) {
            if (!region.blocks.add(wordOf(data.activation.index(), target.block().index())).isNewEntry)
                return;
            blocks.append(target.block());
            for (Step step : stepsOf(data.activation, target.block()))
                include(region, step);
        });
    }
}

void Classifier::close(Region& region)
{
    while (!region.worklist.isEmpty()) {
        for (uint32_t index : m_edgesFrom[region.worklist.takeLast().index()]) {
            const Edge& edge = m_flow.edges[index];
            if (edge.to != m_flow.unknownCode && !m_startsAlone.get(edge.to.index()))
                include(region, edge.to);
        }
    }
}

// By activation. Leaving a job that will start a thread counts as starting one.
BitVector Classifier::findWhatMaySpawn(Activation leftOut)
{
    BitVector result;
    Vector<Activation> worklist;
    auto add = [&](Activation activation) {
        if (activation != leftOut && !result.set(activation.index()))
            worklist.append(activation);
    };
    if (m_flow.unknownCodeStartsThreads)
        add(m_flow.unknownCode);
    for (const Edge& edge : m_flow.edges) {
        if (edge.kind == EdgeKind::Spawn)
            add(m_flow.at(edge.from).activation);
    }
    while (!worklist.isEmpty()) {
        for (uint32_t index : m_edgesTo[worklist.takeLast().index()])
            add(m_flow.at(m_flow.edges[index].from).activation);
    }
    return result;
}

bool Classifier::mayEnterItself(Activation activation)
{
    BitVector callers;
    Vector<Activation> worklist { activation };
    while (!worklist.isEmpty()) {
        for (uint32_t index : m_edgesTo[worklist.takeLast().index()]) {
            Activation caller = m_flow.at(m_flow.edges[index].from).activation;
            if (!callers.set(caller.index()))
                worklist.append(caller);
        }
    }
    return callers.get(activation.index());
}

// It has the module itself only if that is part of a cycle.
BitVector Classifier::modulesEvaluatedBefore(ModuleID id) const
{
    BitVector result;
    Vector<ModuleID> worklist { id };
    while (!worklist.isEmpty()) {
        for (const ModuleRequest& request : m_program.at(worklist.takeLast()).requests) {
            if (isEvaluatedBefore(request) && !result.set(request.target.index()))
                worklist.append(request.target);
        }
    }
    return result;
}

// Those for which every other module waits that may start a thread, or that lets the event loop start one.
void Classifier::findModulesThatStartAlone(const BitVector& maySpawn)
{
    if (maySpawn.get(m_flow.unknownCode.index()) && m_flow.mayRunUnknownCodeAtStartUp)
        return;
    BitVector alone = m_flow.modulesOfStartUp;
    for (size_t index : m_flow.modulesOfStartUp) {
        Activation body = m_flow.bodiesOfModules[index];
        if (!body || alone.isEmpty())
            continue;
        if (!maySpawn.get(body.index()) && !(maySpawn.get(m_flow.unknownCode.index()) && m_program.at(m_flow.at(body).function).isCoroutine()))
            continue;
        BitVector earlier = modulesEvaluatedBefore(ModuleID(index));
        if (earlier.get(index))
            earlier.clearAll();
        earlier.set(index);
        alone.filter(earlier);
    }
    for (size_t index : alone) {
        // What prints the error of an earlier module can load it. Of a CommonJS file that is found by name, the facade is not marked.
        bool mayRunOutOfTurn = m_flow.mayBeEvaluatedAtAnyTime(ModuleID(index)) || m_flow.mayBeEvaluatedAtAnyTime(commonJsModuleCapturedBy(m_program, m_program.modules[index]));
        if (mayRunOutOfTurn && maySpawn.get(m_flow.unknownCode.index()))
            continue;
        if (Activation body = m_flow.bodiesOfModules[index]; body && !mayRunAgain(m_program.modules[index]))
            m_startsAlone.set(body.index());
    }
}

void Classifier::findWhatRunsBesideThreads()
{
    BitVector maySpawn = findWhatMaySpawn({ });
    findModulesThatStartAlone(maySpawn);
    Vector<Activation> roots { m_flow.unknownCode, m_flow.localCode };
    for (uint32_t index = 0; index < m_program.modules.size(); ++index) {
        Activation body = m_flow.bodiesOfModules[index];
        if (body && m_flow.modulesOfStartUp.get(index))
            roots.append(body);
    }
    for (Activation root : roots) {
        if (!m_startsAlone.get(root.index()))
            include(m_besideThreads, root);
    }
    for (const Edge& edge : m_flow.edges) {
        if (edge.kind != EdgeKind::Call)
            include(m_besideThreads, edge.to);
    }
    close(m_besideThreads);
    for (const Edge& edge : m_flow.edges) {
        if ((edge.kind != EdgeKind::Spawn && !maySpawn.get(edge.to.index())) || m_besideThreads.contains(edge.from))
            continue;
        includeWhatFollows(m_besideThreads, edge.from);
        if (!m_flow.at(edge.from).isPlainCall)
            include(m_besideThreads, edge.from);
    }
    close(m_besideThreads);

    // Anything can run while a function waits, but that does not matter to the one that all threads are started under.
    unsigned searchesLeft = 8;
    auto waitsAlone = [&](Activation activation) {
        if (m_startsAlone.get(activation.index()))
            return !maySpawn.get(m_flow.unknownCode.index());
        if (!maySpawn.get(activation.index()) || m_program.at(m_flow.at(activation).function).has(FunctionFlags::IsGenerator) || !searchesLeft)
            return false;
        --searchesLeft;
        BitVector others = findWhatMaySpawn(activation);
        return !mayEnterItself(activation) && std::ranges::none_of(roots, [&](Activation root) { return others.get(root.index()); });
    };
    for (uint32_t index = 0; index < m_flow.activations.size(); ++index) {
        const ActivationData& data = m_flow.activations[index];
        if (m_besideThreads.activations.get(index) || !data.function || !m_program.at(data.function).has(FunctionFlags::IsAsync) || waitsAlone(Activation(index)))
            continue;
        for (Step step : data.steps) {
            if (m_flow.at(step).suspends && !m_besideThreads.contains(step)) {
                include(m_besideThreads, step);
                includeWhatFollows(m_besideThreads, step);
            }
        }
        close(m_besideThreads);
    }
}

void Classifier::threadRunsUnknownCode(Step step)
{
    constexpr size_t mostExplained = 3;
    if (m_callersOfUnknownCode.size() < mostExplained)
        m_callersOfUnknownCode.append(step);
}

// The loader has many ways to leave the rest of start-up to a thread that enters it, so none of them is followed.
void Classifier::letThreadsRunStartUp(Activation except)
{
    for (size_t module : m_flow.modulesOfStartUp) {
        Activation body = m_flow.bodiesOfModules[module];
        if (body && body != except && !m_startsAlone.get(body.index()))
            include(m_offMainThread, body);
    }
}

// An Exception locks its value to look for a stack. That is over for a failure by the time that join() hands it on.
void Classifier::findWhatThreadsThrow()
{
    BitVector seen;
    for (size_t index : m_offMainThread.steps) {
        Node thrown = m_flow.steps[index].thrown;
        if (seen.set(thrown.index()))
            continue;
        for (Object object : m_flow.objectsOf(thrown)) {
            at(object).isLockedByThreads |= isPublished(object, ~endOfThread);
            if (object == unknownObject && !threadsRunUnknownCode()) {
                threadRunsUnknownCode(Step(index));
                m_hasChanged = true;
            }
        }
    }
}

void Classifier::findWhatRunsOffMainThread()
{
    close(m_offMainThread);
    if (!threadsRunUnknownCode()) {
        for (Step step : m_flow.callersOfUnknownCode) {
            if (m_offMainThread.contains(step))
                threadRunsUnknownCode(step);
        }
        for (Step step : m_flow.uncaught) {
            if (m_offMainThread.contains(step) && ((m_flow.hasListeners() && !(m_flow.tellsLibraryApart() && m_flow.sideOf(step) == Side::Thread)) || m_flow.hooksStackTraces()))
                threadRunsUnknownCode(step);
        }
        // Whatever waits for an escaped promise by way of the Unknown object runs where that is settled.
        for (uint32_t index = 0; index < m_objects.size(); ++index) {
            const ObjectData& data = m_flow.objects[index];
            if (data.is(BuiltinClasses::Promise) && data.reach != Reach::Followed && m_objects[index].publishedBy && m_objects[index].settlerOffMainThread)
                threadRunsUnknownCode(m_objects[index].settlerOffMainThread);
        }
        // What the host keeps for such an object may be run or settled by whichever thread uses it.
        auto keepsOnlyLocalCode = [](const ObjectData& data) { return data.side == Side::Thread && data.localReach == Reach::Escaped && data.reach == Reach::Followed; };
        for (auto [step, node] : m_flow.changesOfHostState) {
            if (std::ranges::any_of(m_flow.objectsOf(node), [&](Object object) { return m_flow.at(object).isOfHost && at(object).publishedBy && at(object).isUsedByThreads && !keepsOnlyLocalCode(m_flow.at(object)); }))
                threadRunsUnknownCode(step);
        }
        if (!m_callersOfUnknownCode.isEmpty() || m_flow.unknownCodeStartsThreads) {
            include(m_offMainThread, m_flow.unknownCode);
            letThreadsRunStartUp();
            close(m_offMainThread);
            publish(unknownObject, eventOfUnknownCode, { });
        }
    }
    for (const AccessData& access : m_flow.accesses) {
        if (!m_offMainThread.contains(access.step))
            continue;
        m_flow.spend(m_flow.objectsOf(access.base).size());
        for (Object object : m_flow.objectsOf(access.base)) {
            at(object).isUsedByThreads = true;
            if (access.kind == AccessKind::Write && (access.key == Slot::Value || access.key == Slot::Reason))
                m_hasChanged |= !std::exchange(at(object).settlerOffMainThread, access.step);
        }
    }
    for (uint32_t index = 0; index < m_objects.size(); ++index) {
        if (m_objects[index].isUsedByThreads) {
            for (Object prototype : prototypesOf(Object(index)))
                at(prototype).isUsedByThreads = true;
        }
    }
}

// A full set hides objects behind the Unknown object. Nothing else publishes those unless a thread runs unknown code.
void Classifier::reachInResult(std::span<const Object> objects, BitVector& reached, Vector<Object>& pending)
{
    for (Object object : objects) {
        if (reached.set(object.index()))
            continue;
        if (m_flow.at(object).isMadeByProgram())
            pending.append(object);
        for (uint32_t index = 0; object == unknownObject && index < m_objects.size(); ++index) {
            const ObjectData& data = m_flow.objects[index];
            if (mayBeMadeOnThread(data) && data.reach != Reach::Followed && !reached.set(index))
                pending.append(Object(index));
        }
    }
}

// What a thread has left with the library can still run after a join: when a handle wakes its VM, or when the next thread gets that VM.
void Classifier::publishResultsLeftWithLibrary()
{
    // The result of an async function that only new Thread calls is not there before that function has ended.
    auto isOnlyEntry = [&](Activation activation) {
        FunctionID function = m_flow.at(activation).function;
        return function && !m_program.at(function).has(FunctionFlags::IsGenerator) && std::ranges::all_of(m_edgesTo[activation.index()], [&](uint32_t call) {
            Step caller = m_flow.edges[call].from;
            bool isByBuiltin = std::ranges::any_of(m_flow.callsOfBuiltins, [&](auto each) { return each.first == caller; });
            return !isByBuiltin && std::ranges::any_of(m_edgesTo[m_flow.at(caller).activation.index()], [&](uint32_t start) { return m_flow.edges[start].kind == EdgeKind::Spawn; });
        });
    };
    Region late;
    include(late, m_flow.localCode);
    BitVector isSettledLate;
    BitVector isUsedLate;
    BitVector reactsLate;
    do {
        m_hasChanged = false;
        while (!late.worklist.isEmpty()) {
            for (uint32_t index : m_edgesFrom[late.worklist.takeLast().index()])
                include(late, m_flow.edges[index].to);
        }
        m_flow.spend(m_flow.accesses.size() / 8);
        for (const AccessData& access : m_flow.accesses) {
            if (!late.contains(access.step))
                continue;
            for (Object object : m_flow.objectsOf(access.base)) {
                isUsedLate.set(object.index());
                if (access.kind == AccessKind::Write)
                    isSettledLate.set(object.index());
                for (Object prototype : prototypesOf(object))
                    isUsedLate.set(prototype.index());
            }
        }
        for (size_t index = 0; index < m_flow.reactions.size(); ++index) {
            auto [step, promises, continuation] = m_flow.reactions[index];
            auto maySettleLate = [&](Object promise) { return isSettledByLocalCode(promise) || isSettledLate.get(promise.index()); };
            if (m_flow.sideOf(step) != Side::Thread || !std::ranges::any_of(m_flow.objectsOf(promises), maySettleLate) || reactsLate.set(index) || isOnlyEntry(continuation))
                continue;
            include(late, continuation);
        }
    } while (m_hasChanged);

    // It may be a promise that is still pending.
    for (const Reaction& reaction : m_flow.reactions) {
        if (m_flow.sideOf(reaction.step) == Side::Main && std::ranges::contains(m_flow.objectsOf(reaction.promise), localObject))
            publish(localObject, eventOfUnknownCode, reaction.step);
    }

    Vector<Object> results;
    BitVector isResult;
    auto addAll = [&](std::span<const Object> objects) { reachInResult(objects, isResult, results); };
    for (uint32_t index = 0; index < m_objects.size(); ++index) {
        if (m_flow.objects[index].kind == ObjectKind::Outcome)
            addAll(m_flow.contentsOf(Object(index), Slot::Value));
    }
    BitVector isReturned = isResult;
    while (!results.isEmpty()) {
        Object object = results.takeLast();
        const ObjectData& data = m_flow.at(object);
        bool isLate = isUsedLate.get(object.index()) || data.isSettledByLocalCode;
        // asyncJoin() waits for this one on the joiner's own thread.
        if (isReturned.get(object.index()) && data.is(BuiltinClasses::Promise)) {
            isLate = (isLate || !reactsLate.isEmpty()) && std::ranges::any_of(m_flow.reactions, [&](const Reaction& reaction) {
                return m_flow.sideOf(reaction.step) == Side::Main && std::ranges::contains(m_flow.objectsOf(reaction.promise), object);
            });
        }
        if (isLate || data.localReach != Reach::Followed)
            publish(object, eventOfUnknownCode, { });
        // What a thread fails with is published already.
        for (uint32_t place : data.places) {
            if (m_flow.places[place].key != Slot::Reason || !isReturned.get(object.index()))
                addAll(m_flow.objectsOf(m_flow.places[place].stored));
        }
        if (data.kind == ObjectKind::Frame) {
            for (Node value : m_flow.at(data.coroutine).values)
                addAll(m_flow.objectsOf(value));
        }
    }
}

// Otherwise the Local object stands for other objects on each thread.
void Classifier::findWhetherLocalCodeIsShared()
{
    if (threadsRunLocalCode()) {
        for (Object object : m_flow.keptByLibrary)
            publish(object, allEvents, { });
    }
    bool callsBack = std::ranges::any_of(m_flow.reactions, [&](const Reaction& reaction) {
        return m_flow.sideOf(reaction.step) == Side::Thread && std::ranges::any_of(m_flow.objectsOf(reaction.promise), [&](Object promise) { return isSettledByLocalCode(promise); });
    });
    bool hasTraps = std::ranges::any_of(m_flow.callsOfBuiltins, [&](auto call) { return m_flow.sideOf(call.first) == Side::Thread && (call.second == Builtins::Proxy || m_flow.builtins.at(call.second).holder == Builtins::Proxy); });
    for (uint32_t index = 0; index < m_objects.size(); ++index) {
        const ObjectData& data = m_flow.objects[index];
        if (data.localReach == Reach::Followed)
            continue;
        hasTraps |= m_flow.runsCodeWhenRead(Object(index));
        callsBack |= data.isFunction() || data.coroutine;
        if (threadsRunLocalCode())
            m_hasChanged |= !std::exchange(m_objects[index].isUsedByThreads, true);
        if (data.localReach == Reach::Escaped && m_objects[index].publishedBy && m_objects[index].isUsedByThreads)
            publish(localObject, eventOfUnknownCode, m_objects[index].firstPublisher);
    }
    // The library wakes a thread that has been joined for a callback that it has left behind.
    bool mainMayWake = m_flow.mainCallsLocalCode || m_flow.localCodeEscapes || m_flow.threadsSeeEveryEscape;
    for (const AccessData& access : m_flow.accesses) {
        if (access.kind == AccessKind::Write && access.key.kind() == Key::Kind::Slot && m_flow.sideOf(access.step) == Side::Main)
            mainMayWake |= std::ranges::any_of(m_flow.objectsOf(access.base), [&](Object promise) { return isSettledByLocalCode(promise); });
    }
    for (uint32_t index = 0; hasTraps && index < m_steps.size(); ++index)
        mainMayWake |= m_flow.steps[index].runsLocalCode && m_flow.sideOf(Step(index)) == Side::Main;
    if (threadsRunLocalCode() && (m_flow.threadsMayMeetInLocalCode || (callsBack && mainMayWake)))
        publish(localObject, eventOfUnknownCode, { });
    if (!at(localObject).publishedBy)
        return;
    include(m_offMainThread, m_flow.localCode);
    if (m_flow.localCodeEscapes && m_callersOfUnknownCode.isEmpty()) {
        threadRunsUnknownCode(m_flow.localStep);
        m_hasChanged = true;
    }
    for (uint32_t index = 0; index < m_objects.size(); ++index) {
        if (m_flow.objects[index].localReach != Reach::Followed || m_flow.objects[index].isSettledByLocalCode)
            publish(Object(index), eventOfUnknownCode, at(localObject).firstPublisher);
    }
}

// A reaction runs on the thread that settles its promise.
void Classifier::findMigrations()
{
    for (size_t index = 0; index < m_flow.reactions.size(); ++index) {
        auto [step, promises, continuation] = m_flow.reactions[index];
        bool migrates = !m_migratingReactions.get(index) && m_besideThreads.contains(continuation == m_flow.at(step).activation ? step : m_flow.at(continuation).steps[0]) && std::ranges::any_of(m_flow.objectsOf(promises), [&](Object promise) {
            const ObjectData& data = m_flow.at(promise);
            if (threadsRunUnknownCode() && (promise == unknownObject || data.reach != Reach::Followed || data.isSettledByHost))
                return true;
            if (at(localObject).publishedBy && isSettledByLocalCode(promise))
                return true;
            return promise != unknownObject && at(promise).publishedBy && (at(promise).settlerOffMainThread || m_offMainThread.contains(step));
        });
        if (!migrates)
            continue;
        m_migratingReactions.set(index);
        m_migrations.append(step);
        publish(step, m_flow.at(continuation).frame);
        FunctionID function = m_flow.at(continuation).function;
        if (!function) {
            include(m_offMainThread, continuation);
            continue;
        }
        include(m_offMainThread, step);
        includeWhatFollows(m_offMainThread, step);
        if (m_program.at(function).has(FunctionFlags::IsGenerator))
            include(m_offMainThread, continuation);
        if (!m_program.at(function).isModuleBody())
            continue;
        // The modules that wait for it go on where it ends, and so does an import() of any of them.
        if (m_flow.importsModulesLater || m_flow.facts.unseenCodeCanRun())
            threadRunsUnknownCode(step);
        if (m_program.entries.size() == 1 && m_flow.bodiesOfModules[m_program.entries[0].module.index()] == continuation)
            continue;
        letThreadsRunStartUp(continuation);
    }
}

// What is published.

std::span<const Object> Classifier::prototypesOf(Object object)
{
    auto& prototypes = at(object).prototypes;
    if (!prototypes) {
        prototypes.emplace();
        SetOfWords seen;
        for (size_t next = 0; next <= prototypes->size(); ++next) {
            for (Object prototype : m_flow.contentsOf(next ? prototypes->at(next - 1) : object, Slot::Prototype)) {
                m_flow.spend(1);
                if (!m_flow.at(prototype).isPrimitive() && m_flow.at(prototype).builtin != Builtins::ObjectPrototype && seen.add(prototype.index()).isNewEntry)
                    prototypes->append(prototype);
            }
        }
    }
    return prototypes->span();
}

// Whether another thread may have the object by the time that a reference to it has that age.
bool Classifier::isPublished(Object object, Events age)
{
    const ObjectData& data = m_flow.at(object);
    return data.isMadeByProgram() ? !!(at(object).publishedBy & age) : !data.isPrimitive();
}

// What only the main thread uses brings nothing from one thread to another.
bool Classifier::passesOnContents(Object object)
{
    const ObjectData& data = m_flow.at(object);
    if (m_flow.isUnknown(object))
        return object == localObject ? !!at(object).publishedBy : threadsRunUnknownCode();
    return at(object).isUsedByThreads || data.kind == ObjectKind::Frame || (threadsRunUnknownCode() && (data.reach != Reach::Followed || data.kind == ObjectKind::Builtin));
}

// If it escapes earlier, then inside of another object, whose events it gets.
bool Classifier::mayEscapeOnlyAsResult(Object object)
{
    const ObjectData& data = m_flow.at(object);
    return data.side == Side::Thread && !data.escapesDirectly && !data.isSettledByHost && threadsRunUnknownCode() && !m_flow.threadsSeeEveryEscape;
}

void Classifier::publish(Object object, Events events, Step publisher)
{
    OfObject& state = at(object);
    if (!(events & ~state.publishedBy) || !(m_flow.at(object).isMadeByProgram() || object == unknownObject || object == localObject))
        return;
    state.publishedBy |= events;
    if (!state.firstPublisher)
        state.firstPublisher = publisher;
    m_publishedObjects.append(object);
    m_hasChanged = true;
}

void Classifier::publish(Step step, Node node)
{
    if (!node || !(m_flow.holdsObjectsOfProgram(node) || std::ranges::any_of(m_flow.objectsOf(node), [](Object object) { return object == unknownObject || object == localObject; })))
        return;
    Events& event = at(step).ownEvent;
    if (!event) {
        event = m_flow.at(step).runsUnknownCode ? eventOfUnknownCode : Events(4) << m_numberOfEvents++ % 62;
        m_hasChanged = true;
    }
    for (Object object : m_flow.objectsOf(node))
        publish(object, event, step);
}

void Classifier::publishContents()
{
    BitVector pending;
    for (uint32_t index = 0; index < m_objects.size(); ++index)
        pending.set(index, m_objects[index].publishedBy);
    while (!pending.isEmpty() && m_flow.spend(1)) {
        m_publishedObjects.shrink(0);
        for (size_t index : pending) {
            Object object(index);
            const ObjectData& data = m_flow.at(object);
            auto publishAll = [&](Node node) {
                m_flow.spend(m_flow.objectsOf(node).size());
                for (Object content : m_flow.objectsOf(node))
                    publish(content, at(object).publishedBy, at(object).firstPublisher);
            };
            for (uint32_t other = 0; object == unknownObject && other < m_objects.size(); ++other) {
                bool mayBeIt = m_flow.objects[other].reach != Reach::Followed;
                // Throwing an object is no use of it. The engine's error is left out, since every thread may throw that one.
                bool threadsHaveIt = m_objects[other].isUsedByThreads || (mayBeMadeOnThread(m_flow.objects[other]) && !m_flow.objects[other].isError);
                if (threadsRunUnknownCode() ? mayBeIt || m_flow.objects[other].isSettledByHost : mayBeIt && threadsHaveIt)
                    publish(Object(other), mayEscapeOnlyAsResult(Object(other)) ? endOfThread : at(object).publishedBy, { });
            }
            if (!passesOnContents(object))
                continue;
            for (uint32_t place : data.places) {
                // Unless a thread joins it, it passes on the result only to unknown code.
                if (data.kind == ObjectKind::Outcome && m_flow.places[place].key == Slot::Value && !at(object).isUsedByThreads)
                    continue;
                if (m_flow.places[place].key != Slot::PerThreadValue)
                    publishAll(m_flow.places[place].stored);
            }
            if (data.kind == ObjectKind::Frame) {
                for (Node value : m_flow.at(data.coroutine).values)
                    publishAll(value);
            }
        }
        pending.clearAll();
        for (Object object : m_publishedObjects)
            pending.set(object.index());
    }
}

// refresh() wakes the thread of a timer, so joining that thread does not take over what the timer has.
// So does the rejection of a promise that it has made, which is reported there.
void Classifier::publishWhatWakesJoinedThreads()
{
    BitVector reached;
    Vector<Object> pending;
    auto reach = [&](Node node) { reachInResult(m_flow.objectsOf(node), reached, pending); };
    for (uint32_t index = 0; index < m_objects.size(); ++index) {
        if (m_flow.objects[index].kind == ObjectKind::Outcome)
            pending.append(Object(index));
    }
    while (!pending.isEmpty()) {
        const ObjectData& data = m_flow.at(pending.takeLast());
        for (uint32_t place : data.places)
            reach(m_flow.places[place].stored);
        if (data.kind == ObjectKind::Frame)
            std::ranges::for_each(m_flow.at(data.coroutine).values, reach);
    }
    for (auto [step, node] : m_flow.timers) {
        for (Object timer : m_flow.objectsOf(node)) {
            if (mayRunOnThread(step) && reached.get(timer.index()))
                publish(timer, allEvents, step);
        }
    }
    for (size_t index : reached) {
        const ObjectData& data = m_flow.objects[index];
        if (!mayBeMadeOnThread(data) || (data.kind != ObjectKind::ResolveFunction && data.kind != ObjectKind::RejectFunction))
            continue;
        for (Object promise : m_flow.contentsOf(Object(index), Slot::Target))
            publish(promise, allEvents, { });
    }
}

// If join() returns a rejected promise, another thread may be reporting it by the time that the joiner handles it.
// That thread neither settles the promise nor reads a value, so the promise itself is not published.
void Classifier::publishRejectionsOfJoins()
{
    BitVector isJoined;
    for (Node node : m_flow.joinedOutcomes) {
        for (Object outcome : m_flow.objectsOf(node))
            isJoined.set(outcome.index());
    }
    for (uint32_t index = 0; index < m_objects.size(); ++index) {
        const ObjectData& data = m_flow.objects[index];
        if (data.kind != ObjectKind::Outcome || !(isJoined.get(index) || data.reach != Reach::Followed || data.localReach != Reach::Followed))
            continue;
        for (Object promise : m_flow.contentsOf(Object(index), Slot::Value)) {
            if (!m_flow.at(promise).is(BuiltinClasses::Promise))
                continue;
            at(promise).isAlwaysShared = true;
            for (Object reason : m_flow.contentsOf(promise, Slot::Reason))
                publish(reason, allEvents, { });
        }
    }
}

void Classifier::findEventsOfCalls()
{
    Vector<Activation> worklist;
    auto add = [&](Step step, Events events) {
        at(step).events |= events;
        Activation activation = m_flow.at(step).activation;
        Events& known = m_eventsOfActivations[activation.index()];
        if (events & ~std::exchange(known, known | events))
            worklist.append(activation);
    };
    add(m_flow.unknownStep, threadsRunUnknownCode() ? eventOfUnknownCode : 0);
    add(m_flow.localStep, at(localObject).publishedBy || !m_flow.keptByLibrary.isEmpty() ? eventOfUnknownCode : 0);
    for (uint32_t index = 0; index < m_steps.size(); ++index)
        add(Step(index), m_steps[index].ownEvent);
    while (!worklist.isEmpty()) {
        Activation activation = worklist.takeLast();
        Events events = m_eventsOfActivations[activation.index()];
        m_flow.spend(m_edgesTo[activation.index()].size());
        for (uint32_t index : m_edgesTo[activation.index()]) {
            if (m_flow.edges[index].kind == EdgeKind::Call)
                add(m_flow.edges[index].from, events);
        }
        // Unknown code may run the jobs that are waiting.
        FunctionID function = m_flow.at(activation).function;
        if (function ? m_program.at(function).has(FunctionFlags::IsAsync) : std::ranges::any_of(m_edgesTo[activation.index()], [&](uint32_t index) { return m_flow.edges[index].kind == EdgeKind::Later; })) {
            add(m_flow.unknownStep, events);
            add(m_flow.localStep, events);
        }
    }
}

// By block: what may happen between the last time that its immediate dominator is left and its start.
Vector<Events> Classifier::eventsOnWaysFromDominators(Activation activation, const Vector<Events>& ofBlocks)
{
    const BodyIndex& body = m_flow.facts.bodies().at(m_flow.at(activation).function);
    Vector<std::pair<BlockID, BlockID>> ways;
    for (BlockID block : body.blocksInDominatorOrder())
        body.block(block).forEachOutgoingEdge([&](BodyTarget target, bool) { ways.append({ block, target.block() }); });
    ItemsByNumber waysTo(body.numberOfBlocks(), ways, [](auto& way) { return way.second.index(); });

    Vector<Events> result;
    result.fill(0, body.numberOfBlocks());
    Vector<BlockID> seenFor(body.numberOfBlocks());
    for (BlockID block : body.blocksInDominatorOrder()) {
        Vector<BlockID, 16> worklist { block };
        while (!worklist.isEmpty() && m_flow.spend(1)) {
            for (uint32_t way : waysTo[worklist.takeLast().index()]) {
                BlockID from = ways[way].first;
                if (from == body.immediateDominator(block) || std::exchange(seenFor[from.index()], block) == block)
                    continue;
                result[block.index()] |= ofBlocks[from.index()];
                worklist.append(from);
            }
        }
    }
    return result;
}

void Classifier::age(Node node, Events events)
{
    Events& age = m_ages[node.index()];
    if (!(events & ~age) || !m_flow.holdsObjectsOfProgram(node))
        return;
    age |= events;
    m_agedNodes.append(node);
    m_hasChanged = true;
}

void Classifier::ageUses()
{
    auto eventsOf = [&](Step step) { return m_flow.at(step).suspends ? allEvents : at(step).events; };
    Activation current;
    Vector<Step> eventful;
    Vector<Events> ofBlocks;
    Vector<Events> fromDominators;
    Events ofBody = 0;
    for (uint32_t index = 0; index < m_flow.nodes.size(); ++index) {
        Node node(index);
        const NodeData& data = m_flow.at(node);
        if (data.isStale || data.isPrinted)
            age(node, data.isStale ? allEvents : ~endOfThread);
        if (!data.step || m_ages[index] == allEvents || !m_flow.holdsObjectsOfProgram(node))
            continue;
        const StepData& step = m_flow.at(data.step);
        // What a plain call hands over and gets back ages in the callee.
        if (!step.isPlainCall || data.outlastsStep)
            age(node, eventsOf(data.step));
        if (!data.usedValue)
            continue;

        const BodyIndex& body = m_flow.facts.bodies().at(m_flow.at(step.activation).function);
        if (std::exchange(current, step.activation) != step.activation) {
            eventful.shrink(0);
            ofBlocks.fill(0, body.numberOfBlocks());
            ofBody = 0;
            for (Step other : m_flow.at(current).steps) {
                if (!eventsOf(other) || !m_flow.at(other).block)
                    continue;
                eventful.append(other);
                ofBlocks[m_flow.at(other).block.index()] |= eventsOf(other);
                ofBody |= eventsOf(other);
            }
            if (ofBody)
                fromDominators = eventsOnWaysFromDominators(current, ofBlocks);
        }
        if (!ofBody)
            continue;

        // A long search gives way to the answer for the whole body.
        unsigned movesLeft = 256;
        Events events = 0;
        auto addSteps = [&](BlockID block, uint32_t firstPosition, uint32_t endOfSteps) {
            auto placeOf = [&](Step other) { return wordOf(m_flow.at(other).block.index(), m_flow.at(other).position); };
            for (size_t i = std::ranges::lower_bound(eventful, wordOf(block.index(), firstPosition), { }, placeOf) - eventful.begin(); movesLeft && i < eventful.size(); ++i, --movesLeft) {
                if (m_flow.at(eventful[i]).block != block || eventful[i].index() >= endOfSteps)
                    break;
                events |= eventsOf(eventful[i]);
            }
        };
        BlockID home = body.blockOf(data.usedValue);
        uint32_t behindDefinition = body.isParameter(data.usedValue) ? 0 : data.usedValue.index() + 1;
        if (home == step.block)
            addSteps(home, behindDefinition, data.step.index());
        else {
            addSteps(home, behindDefinition, UINT32_MAX);
            addSteps(step.block, 0, data.step.index());
            BlockID block = step.block;
            for (; block != home && block.index() && movesLeft; block = body.immediateDominator(block), --movesLeft)
                events |= fromDominators[block.index()] | (block == step.block ? 0 : ofBlocks[block.index()]);
            if (block != home)
                movesLeft = 0;
        }
        age(node, movesLeft ? events : ofBody);
    }
}

void Classifier::spreadAges()
{
    // In waves, so that a node passes on many events at once.
    while (!m_agedNodes.isEmpty() && m_flow.spend(m_agedNodes.size())) {
        Vector<Node> wave = std::exchange(m_agedNodes, { });
        std::ranges::sort(wave);
        removeRepeatedElements(wave);
        for (Node node : wave) {
            for (uint32_t index : m_copiesFrom[node.index()])
                age(m_flow.copies[index].second, m_ages[node.index()]);
        }
    }
}

bool Classifier::findWhatIsPublished()
{
    findWhatRunsBesideThreads();
    for (const Edge& edge : m_flow.edges) {
        if (edge.kind == EdgeKind::Spawn) {
            include(m_offMainThread, edge.to);
            publish(edge.from, m_flow.at(edge.to).frame);
        }
    }
    for (auto [step, node] : m_flow.failuresOfThreads) {
        for (Object object : m_flow.objectsOf(node))
            publish(object, endOfThread, step);
    }
    if (m_flow.tellsLibraryApart())
        publishResultsLeftWithLibrary();
    publishWhatWakesJoinedThreads();
    publishRejectionsOfJoins();
    do {
        m_hasChanged = false;
        findWhatRunsOffMainThread();
        if (m_flow.tellsLibraryApart()) {
            if (threadsRunUnknownCode())
                return false;
            findWhetherLocalCodeIsShared();
        }
        for (auto [step, error] : m_flow.changesOfErrorsOfEngine) {
            if (mayRunOnThread(step) && !m_flow.failuresOfThreads.isEmpty())
                publish(m_flow.objectsOf(error)[0], endOfThread, m_flow.failuresOfThreads[0].step);
        }
        if (m_flow.listOfHost && (at(m_flow.listOfHost).isUsedByThreads || threadsRunLocalCode()))
            publish(m_flow.listOfHost, allEvents, { });
        for (Object variable : m_flow.variables) {
            // A hoisted function is there without a store.
            for (Object content : variable && passesOnContents(variable) ? m_flow.contentsOf(variable, Slot::Value) : std::span<const Object>()) {
                if (m_flow.at(content).isHoisted)
                    publish(content, allEvents, { });
            }
        }
        for (Object strings : m_flow.templateObjects.values()) {
            if (at(strings).isUsedByThreads)
                publish(strings, allEvents, { });
        }
        for (const AccessData& access : m_flow.accesses) {
            bool isOfPublished = false;
            bool passesOn = false;
            for (Object object : access.loaded || access.stored ? m_flow.objectsOf(access.base) : std::span<const Object>()) {
                if (!isPublished(object, m_ages[access.base.index()]))
                    continue;
                isOfPublished = true;
                if (!access.stored || (passesOn = passesOnContents(object) && !(m_flow.at(object).kind == ObjectKind::Builtin && m_flow.isConstantMember(object, access.key))))
                    break;
            }
            if (access.loaded && isOfPublished) {
                age(access.loaded, allEvents);
                spreadAges();
            }
            if (passesOn && access.key != Slot::PerThreadValue)
                publish(access.step, access.stored);
        }
        publishContents();
        findMigrations();
        findEventsOfCalls();
        ageUses();
        spreadAges();
        // More steps may have turned out to run on threads.
        if (!m_hasChanged)
            publishWhatWakesJoinedThreads();
        if (!m_hasChanged)
            findWhatThreadsThrow();
        if (!m_flow.spend(m_flow.accesses.size()))
            return false;
    } while (m_hasChanged);
    return true;
}

bool Classifier::revealEscapesToThreads(unsigned round)
{
    // The main thread can take over a generator or a pending promise of a thread that it has joined.
    BitVector settledOnMainSide;
    for (const AccessData& access : m_flow.accesses) {
        if (access.kind == AccessKind::Write && access.key.kind() == Key::Kind::Slot && m_flow.sideOf(access.step) == Side::Main) {
            for (Object object : m_flow.objectsOf(access.base))
                settledOnMainSide.set(object.index());
        }
    }
    bool mainRunsThreadSide = std::ranges::any_of(m_flow.edges, [&](const Edge& edge) {
        return edge.kind == EdgeKind::Call && m_flow.sideOf(edge.from) == Side::Main && m_flow.at(edge.to).side == Side::Thread && edge.to != m_flow.localCode;
    }) || std::ranges::any_of(m_flow.reactions, [&](const Reaction& reaction) {
        return m_flow.sideOf(reaction.step) == Side::Thread && std::ranges::any_of(m_flow.objectsOf(reaction.promise), [&](Object promise) { return settledOnMainSide.get(promise.index()) || m_flow.at(promise).reach != Reach::Followed; });
    });
    bool mainSideReadsValueOfThread = std::ranges::any_of(m_flow.accesses, [&](const AccessData& access) {
        return access.key == Slot::PerThreadValue && m_flow.sideOf(access.step) == Side::Main && m_offMainThread.contains(access.step);
    });
    bool hasRevealed = (threadsRunUnknownCode() || mainRunsThreadSide) && m_flow.letThreadsRunAnywhere();
    if (mainRunsThreadSide || (threadsRunUnknownCode() && mainSideReadsValueOfThread))
        return m_flow.letThreadsSeeEveryEscape() || hasRevealed;

    for (uint32_t index = 0; index < m_objects.size(); ++index) {
        // A getter can let the failure of a thread escape when that is printed, and the thread may have jobs left.
        Events unseen = m_flow.objects[index].escapesDirectly && m_flow.followsPrinting() ? 0 : endOfThread;
        if (m_flow.objects[index].reach == Reach::Escaped && m_objects[index].publishedBy & ~unseen)
            hasRevealed |= m_flow.letThreadsSeeEscapeOf(Object(index));
    }
    constexpr unsigned mostRounds = 2;
    if (hasRevealed && round >= mostRounds && threadsRunUnknownCode())
        m_flow.letThreadsSeeEveryEscape();
    return hasRevealed;
}

// Races.

static bool holdsBytes(const ObjectData& data)
{
    return data.isView || data.is(BuiltinClasses::DataView) || data.is(BuiltinClasses::ArrayBuffer) || data.is(BuiltinClasses::SharedArrayBuffer);
}

Classifier::Effect Classifier::effectOf(const AccessData& access, Object object)
{
    const ObjectData& data = m_flow.at(object);
    Key key = access.key;
    // Code for one thread keeps what it has seen of a structure. The exceptions keep `extends Map` and each call of a generator from being a write.
    if (access.makesPrototype && data.isMadeByProgram() && !data.isFirstPrototypeOfFunction)
        return { .writes = true, .isOfOneName = false, .precedesHeirs = true };
    if (access.kind == AccessKind::Read) {
        // These get some of their properties when they are first asked for them.
        bool isLazy = data.isError || (data.isOfHost && data.isMadeByProgram());
        if (data.isFunction()) {
            bool isClass = data.function && isClassConstructorOf(m_program.at(data.function).kind);
            isLazy = !key || key.isTextWildcard() || key == m_flow.keyOf(BuiltinNames::name) || key == m_flow.keyOf(BuiltinNames::length) || (!isClass && key == m_flow.keyOf(BuiltinNames::prototype));
        }
        return { isLazy, !isLazy };
    }
    if (access.kind == AccessKind::Reshape)
        return { true, false };
    // Code for one thread is right for bytes that race, as it is for those of a SharedArrayBuffer.
    if (holdsBytes(data) && (!key || (data.isView && key == Key::element())))
        return { false, true };
    if (data.kind == ObjectKind::Variable || data.kind == ObjectKind::Environment)
        return { true, true };
    Place* place = data.layout && key && !key.isWildcard() && key != Key::element() ? m_flow.findPlace(object, key) : nullptr;
    return { true, place && place->isThereFromBirth && !at(object).mayLoseFields };
}

BitVector Classifier::findHeirsWithElements()
{
    BitVector heirs;
    for (uint32_t index = 0; index < m_objects.size(); ++index) {
        const ObjectData& data = m_flow.objects[index];
        if (!data.isMadeByProgram() || data.isView || m_flow.contentsOf(Object(index), Slot::Prototype).empty())
            continue;
        auto isStoredTo = [&](Key key) {
            Place* place = m_flow.findPlace(Object(index), key);
            return place && place->isStoredTo;
        };
        bool hasEscaped = data.reach == Reach::Escaped || data.localReach == Reach::Escaped;
        if (hasEscaped || data.is(BuiltinClasses::Array) || isStoredTo(Key::element()) || isStoredTo(Key::anyText()) || isStoredTo(Key::anyOrdinaryText()))
            heirs.set(index);
    }
    return heirs;
}

template<typename Direct, typename Inherited>
void Classifier::forEachRacingAccess(const Direct& direct, const Inherited& inherited)
{
    Vector<const AccessData*> lastAsker;
    lastAsker.fill(nullptr, m_objects.size());
    Vector<const AccessData*> lastUserOfHeir = lastAsker;
    BitVector heirsWithElements = findHeirsWithElements();
    for (const AccessData& access : m_flow.accesses) {
        if (access.kind == AccessKind::Hold || access.key == Slot::PerThreadValue || !m_besideThreads.contains(access.step))
            continue;
        bool mayUseButterfly = !access.key || access.key.isProperty() || access.key.kind() == Key::Kind::Private;
        auto canChange = [&](Object object) {
            if (m_flow.at(object).kind != ObjectKind::Builtin || access.makesPrototype)
                return true;
            return access.key ? !m_flow.isConstantMember(object, access.key) : access.kind != AccessKind::Write && m_flow.at(object).builtin != Builtins::ObjectPrototype;
        };
        for (Object object : m_flow.objectsOf(access.base)) {
            if ((isPublished(object, m_ages[access.base.index()]) || at(object).isAlwaysShared) && canChange(object))
                direct(access, object);
            for (Object prototype : access.asksPrototypes && !m_flow.isOwnLength(object, access.key) ? prototypesOf(object) : std::span<const Object>()) {
                if (std::exchange(lastAsker[prototype.index()], &access) != &access && isPublished(prototype) && canChange(prototype))
                    inherited(access, prototype);
            }
            // A prototype that begins to intercept indexes has the butterflies of these heirs replaced, with their named properties.
            if (!heirsWithElements.get(object.index()) || !mayUseButterfly)
                continue;
            for (Object prototype : prototypesOf(object)) {
                if (std::exchange(lastUserOfHeir[prototype.index()], &access) == &access || !isPublished(prototype))
                    continue;
                if (m_flow.at(prototype).kind != ObjectKind::Builtin || !m_flow.isConstantMember(prototype, Key::element()))
                    inherited(AccessData { access.step, access.base, Key::element(), AccessKind::Read, true, { }, { } }, prototype);
            }
        }
    }
}

void Classifier::findChangesOfStorage()
{
    m_mayChangeStorage = threadsRunUnknownCode() || at(localObject).publishedBy;
    auto hasBufferOfOthers = [&](Object view) {
        return at(view).publishedBy || std::ranges::any_of(m_flow.contentsOf(view, Slot::Buffer), [&](Object buffer) { return buffer == localObject ? !!at(buffer).publishedBy : isPublished(buffer); });
    };
    for (auto [step, node] : m_flow.changesOfStorage)
        m_mayChangeStorage |= m_besideThreads.contains(step) && std::ranges::any_of(m_flow.objectsOf(node), hasBufferOfOthers);
    for (uint32_t index = 0; index < m_objects.size(); ++index) {
        Object object(index);
        if (!holdsBytes(m_flow.at(object)) || !at(object).isUsedByThreads)
            continue;
        m_mayChangeStorage |= std::ranges::any_of(m_flow.contentsOf(object, Slot::Buffer), [&](Object buffer) { return buffer == unknownObject || (at(buffer).publishedBy && m_flow.at(buffer).reach != Reach::Followed); });
    }
    forEachRacingAccess([&](const AccessData& access, Object object) {
        // Only a definition can hide the built-in `length`.
        if (m_flow.at(object).isView && (access.kind == AccessKind::Reshape || access.isToOtherReceiver))
            m_mayChangeStorage |= !access.key || access.key == Slot::Prototype || m_flow.mayOverlap(access.key, m_flow.keyOf(BuiltinNames::length));
    }, [](const AccessData&, Object) { });
    for (uint32_t index = 0; m_mayChangeStorage && index < m_objects.size(); ++index)
        m_objects[index].isAlwaysShared |= holdsBytes(m_flow.objects[index]) && hasBufferOfOthers(Object(index));
}

Sharing Classifier::sharingOfObject(Object object)
{
    if (m_flow.isUnknown(object))
        return object == unknownObject ? m_unknown : object == localObject ? m_local : m_library;
    const OfObject& state = at(object);
    if (state.isAlwaysShared)
        return Sharing::Shared;
    return std::max(sharingOf(state.all), state.publishedBy ? Sharing::ReadOnly : Sharing::Confined);
}

static bool writesProperties(const AccessData& access)
{
    return access.kind == AccessKind::Reshape || (access.kind == AccessKind::Write && access.key && access.key.kind() != Key::Kind::Slot);
}

void Classifier::findRaces()
{
    findChangesOfStorage();
    for (Node node : m_flow.restricted) {
        for (Object object : m_flow.objectsOf(node))
            at(object).isAlwaysShared |= m_flow.at(object).isMadeByProgram();
    }

    for (Node node : m_flow.operandsOfDelete) {
        for (Object object : m_flow.objectsOf(node))
            at(object).mayLoseFields = true;
    }

    // The guards of a class read its whole chain when it gets an heir.
    for (const AccessData& access : m_flow.accesses) {
        if (access.key != Slot::Prototype || !access.stored || !m_offMainThread.contains(access.step))
            continue;
        for (Object heir : m_flow.objectsOf(access.base)) {
            for (Object prototype : prototypesOf(heir))
                at(prototype).isLockedByThreads |= m_flow.at(prototype).isMadeByProgram();
        }
    }

    auto isOfAnyName = [](Key key) { return !key || key.isWildcard(); };
    auto note = [&](Object object, Key key, bool isOnThread, Effect effect) {
        Uses uses = isOnThread ? Use::ThreadReads : Use::MainReads;
        if (effect.writes)
            uses.add(isOnThread ? Use::ThreadWrites : Use::MainWrites);
        OfObject& state = at(object);
        state.all.add(uses);
        if (effect.writes && !effect.isOfOneName)
            state.ofStorage.add(uses);
        if (isOfAnyName(key) || (effect.writes && key == Slot::Prototype && !effect.precedesHeirs))
            state.ofAnyName.add(uses);
        else
            m_usesOfNames.add(wordOf(object.index(), key.bits()), Uses()).iterator->value.add(uses);
    };
    bool writesToLibrary = false;
    Vector<Key> writtenAsLocal;
    Vector<Key> writtenAsUnknown;
    SetOfWords written;
    forEachRacingAccess([&](const AccessData& access, Object object) {
        if (m_flow.tellsLibraryApart() && m_flow.isUnknown(object) && writesProperties(access)) {
            BuiltinID entry = m_flow.at(object).entry;
            writesToLibrary |= entry && !m_flow.builtins.has(BuiltinMark::ConvertsWhatIsStored, entry);
            if (!entry && threadsRunLocalCode() && written.add(wordOf(object.index(), access.key.bits())).isNewEntry)
                (object == localObject ? writtenAsLocal : writtenAsUnknown).append(access.key);
        }
        Effect effect = effectOf(access, object);
        note(object, access.key, m_offMainThread.contains(access.step), effect);
        if (access.kind != AccessKind::Read && at(object).isLockedByThreads)
            at(object).all.add(Use::ThreadReads);
        // Unknown code on the main thread may be adding to that built-in.
        if (access.makesPrototype && m_offMainThread.contains(access.step) && m_flow.at(object).kind == ObjectKind::Builtin && !m_flow.assumesNothingAdded()) {
            note(object, { }, false, { true, false });
            at(object).writer = access.step;
        }
        if (effect.writes && !at(object).writer)
            at(object).writer = access.step;
    }, [&](const AccessData& access, Object prototype) {
        note(prototype, access.key, m_offMainThread.contains(access.step), { false, true });
    });

    // The flow has no value for what the library leaves in a callback.
    for (const AccessData& access : m_flow.accesses) {
        if (threadsRunLocalCode() && access.loaded && access.key && access.key.isProperty() && m_flow.libraryMayAddToFunction(access.key))
            writesToLibrary |= std::ranges::any_of(m_flow.objectsOf(access.base), [&](Object object) { return m_flow.at(object).localReach == Reach::Exposed && std::ranges::contains(m_flow.objectsOf(m_flow.at(object).passesForUnknown), localObject); });
    }

    bool writesToLocal = !writtenAsLocal.isEmpty();
    bool writesToUnknown = !writtenAsUnknown.isEmpty();
    // Both worlds have the prototypes and the other common objects of the library.
    m_unknown = threadsRunUnknownCode() || writesToLibrary || (writesToLocal && m_flow.holdsObjectOfLibrary()) ? Sharing::Shared : Sharing::Confined;
    m_local = at(localObject).publishedBy || (writesToUnknown && m_flow.holdsObjectOfLibrary()) ? Sharing::Shared : Sharing::Confined;
    for (uint32_t index = 0; threadsRunLocalCode() && index < m_objects.size(); ++index) {
        Object object(index);
        const ObjectData& data = m_flow.at(object);
        if ((data.localReach == Reach::Followed && data.kind != ObjectKind::Builtin && object != m_flow.listOfHost) || !isPublished(object))
            continue;
        bool mayPassForUnknown = data.localReach == Reach::Exposed && m_flow.mayBeWrittenAsUnknown(object);
        bool threadsWrite = data.localReach == Reach::Escaped || (mayPassForUnknown && writesToLocal);
        bool isWritten = threadsWrite || at(object).writer || (mayPassForUnknown && writesToUnknown && data.reach != Reach::Followed);
        if (isWritten)
            note(object, { }, true, { threadsWrite, false });
        if (isWritten && (data.localReach != Reach::Followed || data.kind == ObjectKind::Builtin))
            m_local = Sharing::Shared;
    }
    for (uint32_t index = 0; index < m_objects.size(); ++index) {
        Object object(index);
        const ObjectData& data = m_flow.at(object);
        bool isBuiltin = data.kind == ObjectKind::Builtin;
        if (data.reach == Reach::Followed && !isBuiltin)
            continue;
        if (isPublished(object)) {
            bool writes = data.reach == Reach::Escaped || (isBuiltin ? threadsRunUnknownCode() : data.kind != ObjectKind::Variable && m_flow.mayBeWrittenAsUnknown(object));
            note(object, { }, threadsRunUnknownCode(), { writes, false });
            if (writes && at(object).isLockedByThreads)
                at(object).all.add(Use::ThreadReads);
        }
        // Then every store to the Unknown object is shared, and the main thread's reads race with nothing.
        if (isBuiltin && threadsRunLocalCode() && !at(object).all.contains(Use::ThreadWrites))
            continue;
        if (m_unknown != Sharing::Shared && sharingOfObject(object) == Sharing::Shared) {
            m_unknown = Sharing::Shared;
            m_sharerOfUnknown = at(object).writer ? at(object).writer : at(object).firstPublisher;
        }
    }

    if (m_flow.localCodeEscapes)
        raise(m_unknown, m_local);
    m_library = m_flow.tellsLibraryApart() ? Sharing::Shared : m_unknown;
    if (!m_flow.usesOfModulesForThreads.isEmpty())
        raise(m_library, Sharing::ReadOnly);

    auto judge = [&](Step step, Object object, Sharing sharing) {
        if (sharing > at(step).sharing || (sharing == Sharing::Shared && m_flow.at(at(step).cause).entry))
            at(step).cause = object;
        raise(at(step).sharing, sharing);
    };
    auto sharingOfName = [&](Object object, Key key) {
        return sharingOf(isOfAnyName(key) ? at(object).all : at(object).ofAnyName | m_usesOfNames.get(wordOf(object.index(), key.bits())));
    };
    // Any value of either world may be a method or a constant of the library, and the program may store primitives in those.
    auto judgeAsCommonObject = [&](const AccessData& access, Object object) {
        if (!m_flow.isUnknown(object) && m_flow.at(object).kind != ObjectKind::Builtin)
            return;
        auto overlaps = [&](Key key) { return m_flow.mayOverlap(key, access.key); };
        bool mayMakePrototype = threadsRunLocalCode() && m_flow.isUnknown(object) && access.key == m_flow.keyOf(BuiltinNames::prototype);
        if (mayMakePrototype || std::ranges::any_of(writtenAsLocal, overlaps) || (m_offMainThread.contains(access.step) && std::ranges::any_of(writtenAsUnknown, overlaps)))
            judge(access.step, object, Sharing::Shared);
    };
    Vector<Step> usersOfUnknown;
    forEachRacingAccess([&](const AccessData& access, Object object) {
        judgeAsCommonObject(access, object);
        if (m_flow.isUnknown(object)) {
            if (m_flow.at(object).entry || (threadsRunLocalCode() && writesProperties(access)))
                judge(access.step, object, Sharing::Shared);
            return;
        }
        const OfObject& state = at(object);
        // Local code may be the first to ask a function for its prototype.
        if (const ObjectData& data = m_flow.at(object); data.kind == ObjectKind::Closure && data.localReach == Reach::Exposed && m_flow.mayBeHeldAsUnknown(object) && (!access.key || access.key.isProperty()))
            return judge(access.step, object, Sharing::Shared);
        // The host adds to its own objects on any thread.
        if (state.isAlwaysShared || (m_flow.at(object).kind == ObjectKind::Builtin && m_flow.at(object).isOfHost && state.isUsedByThreads && m_flow.at(access.step).runsUnknownCode))
            return judge(access.step, object, Sharing::Shared);
        judge(access.step, object, std::max(sharingOfName(object, access.key), sharingOf(state.ofStorage | (state.all & readingUses))));
    }, [&](const AccessData& access, Object prototype) {
        judgeAsCommonObject(access, prototype);
        if (prototype == unknownObject)
            usersOfUnknown.append(access.step);
        else if (prototype == localObject)
            judge(access.step, prototype, m_local);
        else if (!m_flow.isUnknown(prototype))
            judge(access.step, prototype, at(prototype).isAlwaysShared ? Sharing::Shared : sharingOfName(prototype, access.key));
    });
    // A step of an async generator that begins before the first thread can end on another.
    for (const AccessData& access : m_flow.accesses) {
        for (Object object : access.key == Slot::Sent ? m_flow.objectsOf(access.base) : std::span<const Object>()) {
            if ((m_flow.at(object).is(BuiltinClasses::AsyncGenerator) || m_flow.isUnknown(object)) && sharingOfObject(object) == Sharing::Shared)
                judge(access.step, object, Sharing::Shared);
        }
    }
    for (auto [step, node] : m_flow.operandsOfAtomics) {
        for (Object object : m_flow.objectsOf(node)) {
            if (m_flow.at(object).isMadeByProgram() && !m_flow.at(object).isView)
                judge(step, object, Sharing::Shared);
        }
    }
    for (size_t index : m_besideThreads.steps) {
        const StepData& step = m_flow.steps[index];
        if (step.runsLocalCode)
            judge(Step(index), localObject, m_local);
        if (step.runsLibrary && !m_flow.tellsLibraryApart() && m_steps[index].sharing == Sharing::Shared && std::exchange(m_unknown, Sharing::Shared) != Sharing::Shared)
            m_sharerOfUnknown = Step(index);
        if (step.runsUnknownCode || step.runsLibrary)
            usersOfUnknown.append(Step(index));
    }
    raise(m_library, m_unknown);
    for (Step step : usersOfUnknown)
        judge(step, unknownObject, m_unknown);

    for (bool isToPartner : { true, false }) {
        for (uint32_t index = 0; index < m_steps.size(); ++index) {
            Step partner = m_flow.steps[index].partner;
            if (!partner)
                continue;
            const OfStep& from = isToPartner ? m_steps[index] : at(partner);
            judge(isToPartner ? partner : Step(index), from.cause, from.sharing);
        }
    }
}

// The answers.

// For what mayBeSteppedByRunTime() refuses. The other helpers of iterations are called by the walk, which can do without them.
static BuiltinID helperThatRunTimeIteratesWith(const BodyValue& value)
{
    if (value.opcode() == Opcode::AppendSpread)
        return Builtins::CompilerHelpersAppendIterable;
    if (value.opcode() == Opcode::IteratorOpen && value.as<Opcode::IteratorOpen>().isDestructuring())
        return Builtins::CompilerHelpersTakeFromIterable;
    return { };
}

// The library is unknown code, but for the functions behind a built-in, which touch what the call of the built-in does.
void Classifier::fillLibrary(SharingTables& tables, Sharing most)
{
    const BuiltinTable& builtins = m_flow.builtins;
    MapOfWords<Vector<FunctionID>> functionsByText;
    Vector<FunctionID> ofBuiltins;
    Vector<FunctionID> helpers;
    for (const RuntimeFunctionEntry& entry : m_program.runtimeFunctions) {
        const RuntimeFunctionData& data = builtins.at(entry.id);
        if (data.role != RuntimeFunctionRole::HostBuiltin) {
            ofBuiltins.append(entry.function);
            if (data.implements.empty())
                helpers.append(entry.function);
        }
        for (BuiltinID id : data.implements) {
            if (BuiltinName name = builtins.at(id).name)
                functionsByText.add(m_program.at(m_program.keyOf(name)).text.bits(), Vector<FunctionID>()).iterator->value.append(entry.function);
        }
    }

    Vector<FunctionID> worklist;
    const BitVector isForThreads = shareModulesForThreads(tables);
    for (size_t index : isForThreads)
        worklist.append(FunctionID(index));
    BitVector sharedBuiltins;
    for (auto [step, id] : m_flow.callsOfBuiltins) {
        if (at(step).sharing != Sharing::Shared || sharedBuiltins.set(id.index()))
            continue;
        worklist.appendVector(m_flow.functionsBehind(id));
        for (const RuntimeFunctionEntry& entry : m_program.runtimeFunctions) {
            if (std::ranges::contains(builtins.at(entry.id).implements, id))
                worklist.append(entry.function);
        }
    }
    // The walk picks these by itself. Of %CompilerHelpers% it asks canCallCompilerHelper(), or they are behind the built-in that they stand for.
    if (most == Sharing::Shared)
        worklist.appendVector(helpers);
    for (uint32_t index = 0; index < m_steps.size(); ++index) {
        const StepData& step = m_flow.steps[index];
        if (!step.isOperation || m_steps[index].sharing != Sharing::Shared)
            continue;
        const ActivationData& activation = m_flow.at(step.activation);
        BodyValue value = m_flow.facts.bodies().at(activation.function).value(ValueID(step.position));
        auto isSteppedByRunTime = [&](Object object) {
            const BuiltinClassID classes[] { BuiltinClasses::Array, BuiltinClasses::Map, BuiltinClasses::Set, BuiltinClasses::ArrayIterator, BuiltinClasses::MapIterator, BuiltinClasses::SetIterator };
            return isString(object) || std::ranges::contains(classes, m_flow.at(object).builtinClass);
        };
        if (BuiltinID helper = helperThatRunTimeIteratesWith(value); helper && !std::ranges::all_of(m_flow.objectsOf(activation.values[value.iterableOperand().index()]), isSteppedByRunTime))
            worklist.appendVector(m_flow.functionsBehind(helper));
    }
    BitVector shared;
    while (!worklist.isEmpty()) {
        FunctionID function = worklist.takeLast();
        const BodyIndex* body = m_flow.facts.bodies().find(function);
        if (shared.set(function.index()) || !body)
            continue;
        appendFunctionsNamedBy(m_flow.facts, function, worklist);
        for (uint32_t index = 0; index < body->numberOfValues(); ++index) {
            BodyValue value = body->value(ValueID(index));
            if (value.opcode() == Opcode::Builtin)
                worklist.appendVector(m_flow.functionsBehind(builtins.canonicalID(value.builtin())));
            else if (value.opcode() == Opcode::PropGet)
                worklist.appendVector(functionsByText.get(m_program.at(value.key()).text.bits()));
            else if (BuiltinID helper = helperThatRunTimeIteratesWith(value))
                worklist.appendVector(m_flow.functionsBehind(helper));
        }
    }

    while (!ofBuiltins.isEmpty()) {
        FunctionID function = ofBuiltins.takeLast();
        if (!std::exchange(tables.functions[function.index()].standsForBuiltin, true))
            appendFunctionsNamedBy(m_flow.facts, function, ofBuiltins);
    }
    for (uint32_t index = 0; index < tables.functions.size(); ++index) {
        if (!m_flow.isOfLibrary(FunctionID(index)))
            continue;
        SharingTables::OfFunction& row = tables.functions[index];
        row.operations = shared.get(index) ? Sharing::Shared : std::max(m_library, Sharing::ReadOnly);
        row.call = std::max(most, row.operations);
        row.mayRunOffMainThread = threadsRunUnknownCode() || m_flow.tellsLibraryApart() || m_program.functions[index].enclosingRuntimeFunction || row.standsForBuiltin;
        row.closures = std::max(m_library, row.mayRunOffMainThread ? Sharing::ReadOnly : Sharing::Confined);
        if (isForThreads.get(index)) {
            row.mayRunOffMainThread = true;
            row.closures = Sharing::Shared;
        }
    }
}

// The modules behind LoadsOnlyModulesForThreads, and all that they load, are compiled as if the whole library were shared. Answers their functions.
BitVector Classifier::shareModulesForThreads(SharingTables& tables)
{
    BitVector modules;
    BitVector functions;
    Vector<FunctionID> worklist;
    auto addModule = [&](ModuleID module) {
        if (!m_program.at(module).body || modules.set(module.index()))
            return;
        for (uint32_t index = 0; index < m_program.functions.size(); ++index) {
            if (m_program.functions[index].module == module)
                worklist.append(FunctionID(index));
        }
        for (uint32_t index = 0; index < m_program.variables.size(); ++index) {
            if (m_program.variables[index].module == module)
                tables.variables[index] = Sharing::Shared;
        }
        for (uint32_t index = 0; index < m_program.layouts.size(); ++index) {
            if (m_program.layouts[index].module == module)
                tables.layouts[index].objects = Sharing::Shared;
        }
    };
    auto addRuntimeModule = [&](RuntimeModuleID module) {
        for (uint32_t index = 0; index < m_program.modules.size(); ++index) {
            if (m_program.modules[index].runtimeModule == module)
                addModule(ModuleID(index));
        }
    };
    BitVector builtins;
    for (auto [step, id] : m_flow.usesOfModulesForThreads) {
        if (builtins.set(id.index()))
            continue;
        tables.kinds[static_cast<size_t>(SharedKind::Object)] = Sharing::Shared;
        worklist.appendVector(m_flow.functionsBehind(id));
        for (const BuiltinModuleLoad& load : m_flow.builtins.moduleLoadsOf(id))
            addRuntimeModule(load.module);
    }
    while (!worklist.isEmpty()) {
        FunctionID function = worklist.takeLast();
        const BodyIndex* body = m_flow.facts.bodies().find(function);
        if (!body || !m_flow.facts.mayBeReached(function) || functions.set(function.index()))
            continue;
        appendFunctionsNamedBy(m_flow.facts, function, worklist);
        for (uint32_t index = 0; index < body->numberOfValues(); ++index) {
            BodyValue value = body->value(ValueID(index));
            Opcode opcode = value.opcode();
            if (opcode == Opcode::RequireBuiltinModule)
                addRuntimeModule(value.runtimeModule());
            else if (opcode == Opcode::RequireModule || opcode == Opcode::EvaluateModule || opcode == Opcode::EvaluateRequiredModule)
                addModule(value.module());
            else if (opcode == Opcode::GetModuleVariable || opcode == Opcode::PutModuleVariable)
                addModule(m_program.at(value.variable()).module);
            else if (opcode == Opcode::NewObject)
                tables.layouts[value.layout().index()].objects = Sharing::Shared;
        }
    }
    return functions;
}

void Classifier::fillLayouts(SharingTables& tables, Sharing SharingTables::OfLayout::* column, Sharing ofLibrary, Sharing ofUnknown, Sharing ofLocal, const ScopedLambda<Sharing(Object)>& ofObject)
{
    auto& rows = tables.layouts;
    BitVector isFollowed;
    // Link and the run time choose the layouts of copies, of parsed data and of what a plain function constructs.
    Sharing ofAnyRecord = ofLibrary;
    Sharing ofAnyConstructed = ofLibrary;
    Sharing ofUnknownClass = ofUnknown;
    Sharing ofAnyObject = ofLibrary;
    for (uint32_t index = 0; index < m_objects.size(); ++index) {
        Object object(index);
        const ObjectData& data = m_flow.at(object);
        Sharing sharing = ofObject(object);
        if (data.layoutOfInstances)
            isFollowed.set(data.layoutOfInstances.index());
        if (data.kind == ObjectKind::Plain || data.isConstructed)
            raise(ofAnyObject, sharing);
        if (data.layout) {
            isFollowed.set(data.layout.index());
            raise(rows[data.layout.index()].*column, sharing);
        } else if (data.kind == ObjectKind::Plain && !data.layoutOfInstances) {
            raise(ofAnyRecord, sharing);
            if (data.isConstructed)
                raise(ofAnyConstructed, sharing);
        }
        for (Object prototype : data.isConstructed ? prototypesOf(object) : std::span<const Object>()) {
            if (LayoutID layout = m_flow.at(prototype).layoutOfInstances)
                raise(rows[layout.index()].*column, sharing);
            else if (m_flow.isUnknown(prototype))
                raise(ofUnknownClass, sharing);
        }
    }
    for (const ObjectData& data : m_flow.objects) {
        if (data.layoutOfInstances && data.reach != Reach::Followed)
            raise(rows[data.layoutOfInstances.index()].*column, ofUnknownClass);
        if (data.layoutOfInstances && data.localReach != Reach::Followed)
            raise(rows[data.layoutOfInstances.index()].*column, std::max(ofUnknownClass, ofLocal));
    }

    for (uint32_t index = 0; index < rows.size(); ++index) {
        const Layout& layout = m_program.layouts[index];
        SharingTables::OfLayout& row = rows[index];
        bool isOfLibrary = layout.module && m_program.at(layout.module).flags.contains(ModuleFlags::IsLibrary);
        if (layout.isEnvironment()) {
            if (!isFollowed.get(index) || isOfLibrary)
                raise(row.*column, isOfLibrary ? ofLibrary : Sharing::Shared);
            continue;
        }
        if (layout.kind != LayoutKind::Instance)
            raise(row.*column, ofAnyRecord);
        if (layout.has(LayoutFlags::IsConstructorFunction) || layout.has(LayoutFlags::IsOfCreatedObject))
            raise(row.*column, ofAnyConstructed);
        if (!isFollowed.get(index))
            raise(row.*column, isOfLibrary ? std::max(ofUnknownClass, ofLibrary) : ofAnyObject);
    }
    for (const TaggedFamily& family : m_program.taggedFamilies) {
        for (const TaggedLayout& member : family.members)
            raise(rows[member.layout.index()].*column, rows[family.maker.index()].*column);
    }
    for (size_t index : isFollowed) {
        for (LayoutID base = m_program.layouts[index].base; base; base = m_program.at(base).base)
            raise(rows[base.index()].*column, rows[index].*column);
    }
}

void Classifier::fillChecksOfThread(SharingTables& tables)
{
    auto isOffMainThread = [&](Step step) { return m_offMainThread.contains(step) && !(hasFlag(tables.injectedFaults, Wire::FaultInjection::AssumeMainSideStaysOnMainThread) && m_flow.sideOf(step) == Side::Main); };
    auto isFromRunTime = [&](uint32_t edge) { return !m_flow.at(m_flow.at(m_flow.edges[edge].from).activation).function; };
    BitVector startsOffMainThread;
    BitVector runsOffMainThread;
    for (uint32_t index = 0; index < m_flow.activations.size(); ++index) {
        const ActivationData& activation = m_flow.activations[index];
        if (!activation.function || activation.steps.isEmpty() || m_flow.isOfLibrary(activation.function))
            continue;
        const Function& function = m_program.at(activation.function);
        SharingTables::OfFunction& row = tables.functions[activation.function.index()];
        if (function.isModuleBody() && hasFlag(tables.injectedFaults, Wire::FaultInjection::AssumeModulesStartAlone))
            m_startsAlone.set(index);
        if (m_startsAlone.get(index))
            row.checksThatItStartsAlone = true;
        else
            row.checksThreadAtStart |= function.isModuleBody() || std::ranges::any_of(m_edgesTo[index], isFromRunTime);
        row.checksThreadWhenResumed = function.has(FunctionFlags::IsAsync);
        if (isOffMainThread(activation.steps[0]))
            startsOffMainThread.set(activation.function.index());
        if (std::ranges::any_of(activation.steps, isOffMainThread))
            runsOffMainThread.set(activation.function.index());
    }
    for (size_t index : startsOffMainThread)
        tables.functions[index].checksThreadAtStart = false;
    for (size_t index : runsOffMainThread)
        tables.functions[index].checksThreadWhenResumed = false;
}

void Classifier::fill(SharingTables& tables)
{
    tables.mayChangeStorageOfSharedViews = m_mayChangeStorage && !hasFlag(tables.injectedFaults, Wire::FaultInjection::AssumeSharedViewsKeepLength);
    tables.onlyEntriesOfThreads = m_flow.onlyEntriesOfThreads();
    tables.mustHideCurrentThread = m_flow.mustHideCurrentThread();
    tables.membersToLock = m_flow.membersToLock();
    tables.tellsLibraryApart = m_flow.tellsLibraryApart();
    tables.functions.grow(m_program.functions.size());
    fillChecksOfThread(tables);
    tables.layouts.grow(m_program.layouts.size());
    tables.kinds.fill(m_library, numberOfSharedKinds);
    for (uint32_t index = 0; index < m_program.variables.size(); ++index) {
        Object object = m_flow.variables[index];
        tables.variables.append(object && !m_flow.at(object).isOfHost ? sharingOfObject(object) : m_library);
        // The functions behind built-ins find each other there, on any thread.
        if (!m_program.at(m_program.variables[index].module).body)
            raise(tables.variables.last(), Sharing::ReadOnly);
    }

    for (uint32_t index = 0; index < m_objects.size(); ++index) {
        const ObjectData& data = m_flow.objects[index];
        Sharing sharing = sharingOfObject(Object(index));
        auto raiseKind = [&](SharedKind kind, std::initializer_list<BuiltinClassID> classes) {
            if (sharing == Sharing::Shared && (!classes.size() || std::ranges::contains(classes, data.builtinClass)))
                tables.kinds[static_cast<size_t>(kind)] = sharing;
        };
        raiseKind(SharedKind::Promise, { BuiltinClasses::Promise, BuiltinClasses::AsyncGenerator });
        raiseKind(SharedKind::RegExp, { BuiltinClasses::RegExp });
        raiseKind(SharedKind::Generator, { BuiltinClasses::Generator });
        raiseKind(SharedKind::AsyncGenerator, { BuiltinClasses::AsyncGenerator });
        raiseKind(SharedKind::Array, { BuiltinClasses::Array, BuiltinClasses::Arguments, BuiltinClasses::ArrayIterator });
        raiseKind(SharedKind::Collection, { BuiltinClasses::Map, BuiltinClasses::Set, BuiltinClasses::WeakMap, BuiltinClasses::WeakSet, BuiltinClasses::MapIterator, BuiltinClasses::SetIterator });
        if (data.kind != ObjectKind::Variable && data.kind != ObjectKind::Environment) {
            raiseKind(SharedKind::Object, { });
            if (Place* elements = m_flow.findPlace(Object(index), Key::element()); elements && elements->isStoredTo)
                raiseKind(SharedKind::Array, { });
        }
        if (data.function)
            raise(tables.functions[data.function.index()].closures, sharing);
        if (data.kind == ObjectKind::Environment) {
            Vector<Sharing>& fields = tables.layouts[data.layout.index()].fields;
            while (fields.size() < m_program.at(data.layout).fields.size())
                fields.append(Sharing::Confined);
            for (Sharing& field : fields)
                raise(field, data.reach == Reach::Followed ? std::min(sharing, Sharing::ReadOnly) : std::max(sharing, m_unknown));
        }
    }

    Vector<Sharing> ofCalls;
    ofCalls.fill(Sharing::Confined, m_flow.activations.size());
    Vector<Activation> worklist;
    auto raiseCall = [&](Activation activation, Sharing sharing) {
        if (sharing > ofCalls[activation.index()]) {
            ofCalls[activation.index()] = sharing;
            worklist.append(activation);
        }
    };
    raiseCall(m_flow.unknownCode, m_library);
    raiseCall(m_flow.localCode, m_library);
    for (auto [step, id] : m_flow.usesOfModulesForThreads) {
        raiseCall(m_flow.unknownCode, Sharing::Shared);
        raiseCall(m_flow.at(step).activation, Sharing::Shared);
    }
    for (uint32_t index = 0; index < m_steps.size(); ++index)
        raiseCall(m_flow.steps[index].activation, std::max(m_steps[index].sharing, m_flow.steps[index].runsLibrary && m_flow.tellsLibraryApart() ? m_library : Sharing::Confined));
    while (!worklist.isEmpty()) {
        Activation callee = worklist.takeLast();
        for (uint32_t index : m_edgesTo[callee.index()]) {
            if (m_flow.edges[index].kind == EdgeKind::Call)
                raiseCall(m_flow.at(m_flow.edges[index].from).activation, ofCalls[callee.index()]);
        }
    }

    for (uint32_t index = 0; index < m_flow.activations.size(); ++index) {
        const ActivationData& activation = m_flow.activations[index];
        if (!activation.function || activation.steps.isEmpty())
            continue;
        SharingTables::OfFunction& row = tables.functions[activation.function.index()];
        row.body = &m_flow.facts.bodies().at(activation.function);
        row.values.grow(activation.values.size());
        raise(row.call, ofCalls[index]);
        for (size_t value = 0; value < row.values.size(); ++value) {
            for (Object object : m_flow.objectsOf(activation.values[value]))
                raise(row.values[value].value, sharingOfObject(object));
        }
        for (Step step : activation.steps) {
            Sharing sharing = at(step).sharing;
            row.mayRunOffMainThread |= m_offMainThread.contains(step);
            raise(row.operations, sharing);
            if (!m_flow.at(step).isOperation || sharing == Sharing::Confined)
                continue;
            BodyValue value = row.body->value(ValueID(m_flow.at(step).position));
            raise(row.values[value.id().index()].operation, sharing);
            if (value.opcode() == Opcode::GetEnvironmentField || value.opcode() == Opcode::PutEnvironmentField) {
                if (auto& fields = tables.layouts[value.layout().index()].fields; value.field() < fields.size())
                    raise(fields[value.field()], sharing);
            }
        }
    }
    for (SharingTables::OfFunction& row : tables.functions) {
        static constexpr OpcodeSet mayMakeRegExp { Opcode::NewRegExp, Opcode::Call, Opcode::CallList, Opcode::Construct, Opcode::ConstructList };
        for (uint32_t index = 0; index < row.values.size(); ++index) {
            if (ValueID id(index); row.values[index].value == Sharing::Shared && !row.body->isParameter(id) && mayMakeRegExp.contains(row.body->opcodeOf(id)))
                row.positionsOfSharedRegExps.append(row.body->value(id).position());
        }
        std::ranges::sort(row.positionsOfSharedRegExps);
        if (!row.body) {
            row.operations = row.call = Sharing::Shared;
            row.mayRunOffMainThread = true;
        }
    }
    Vector<FunctionID> functions;
    for (const ObjectData& data : m_flow.objects) {
        if (data.function)
            functions.append(data.function);
    }
    while (!functions.isEmpty()) {
        FunctionID function = functions.takeLast();
        SharingTables::OfFunction& row = tables.functions[function.index()];
        if (!row.body && !m_flow.isOfLibrary(function) && !std::exchange(row.isNeverCalled, true))
            appendFunctionsNamedBy(m_flow.facts, function, functions);
    }
    fillLibrary(tables, std::ranges::max(ofCalls));
    fillLayouts(tables, &SharingTables::OfLayout::objects, m_library, m_unknown, m_local, [&](Object object) { return sharingOfObject(object); });
    fillLayouts(tables, &SharingTables::OfLayout::singleNames, Sharing::Confined, Sharing::Confined, Sharing::Confined, [&](Object object) {
        return m_flow.isUnknown(object) || at(object).isSharedAsWhole() ? Sharing::Confined : sharingOfObject(object);
    });
}

void Classifier::appendForGraph(Graph::Few<Object>& list, std::span<const Object> objects)
{
    bool hasPrimitive = false;
    for (Object object : objects) {
        if (!m_flow.at(object).isPrimitive())
            list.append(object);
        else if (!std::exchange(hasPrimitive, true))
            list.append(Graph::anyPrimitive);
    }
}

// The risk of one more access is what findRaces() would have made of it, and of those that it races with.
void Classifier::describeObject(Graph& graph, Object object)
{
    const ObjectData& data = m_flow.at(object);
    const OfObject& state = at(object);
    Graph::OfObject& row = graph.objects[object.index()];
    if (data.isPrimitive()) {
        row.mayInheritUnknown = true;
        return;
    }
    row.publishedBy = state.publishedBy;
    row.isAlwaysPublished = !data.isMadeByProgram() || state.isAlwaysShared;
    row.passesOnContents = passesOnContents(object);
    row.isAccessor = data.isAccessor();
    row.mayInheritUnknown = data.reach == Reach::Exposed;
    if (data.kind == ObjectKind::Environment)
        graph.environmentsByLayout.add(data.layout.index(), Vector<Object>()).iterator->value.append(object);
    if (data.kind == ObjectKind::Closure && data.function)
        graph.closuresByFunction.add(data.function.index(), Vector<Object>()).iterator->value.append(object);
    for (Object prototype : prototypesOf(object)) {
        bool isBuiltin = m_flow.at(prototype).kind == ObjectKind::Builtin;
        row.mayInheritUnknown |= isBuiltin || m_flow.at(prototype).reach == Reach::Exposed;
        if (!isBuiltin || at(prototype).writer)
            row.prototypes.append(prototype);
    }
    for (uint32_t index : data.places) {
        const Place& place = m_flow.places[index];
        row.parts.append({ .key = place.key, .ofRead = { }, .age = m_ages[place.stored.index()], .contents = { } });
        appendForGraph(row.parts.last().contents, m_flow.objectsOf(place.stored));
    }

    for (Side side : Graph::sides) {
        if (m_flow.isUnknown(object) || data.kind == ObjectKind::Builtin) {
            Object world = m_flow.isUnknown(object) ? object : unknownObject;
            Risk risk = world == unknownObject && side == Side::Thread && !threadsRunUnknownCode() ? Risk::Unsafe : sharingOfObject(world) == Sharing::Shared || threadsRunLocalCode() ? Risk::NeedsSharedForm : Risk::None;
            row.ofRead[side] = row.ofReadOfAnyKey[side] = row.ofWrite[side] = row.ofLookupByHeir[side] = risk;
            row.addedByUnknownCode[side] = world;
            continue;
        }
        for (Object change : m_flow.objectsOf(data.changesByUnknownCode[static_cast<size_t>(data.side == Side::Main ? Side::Main : side)])) {
            if (row.addedByUnknownCode[side] != unknownObject)
                row.addedByUnknownCode[side] = change == localProperty ? localObject : unknownObject;
        }
        Uses reading = side == Side::Thread ? Use::ThreadReads : Use::MainReads;
        bool isSharedAsWhole = state.isSharedAsWhole();
        auto riskBeside = [&](Uses uses) {
            if (sharingOf(uses | reading) != Sharing::Shared)
                return Risk::None;
            return isSharedAsWhole || sharingOf(uses) == Sharing::Shared ? Risk::NeedsSharedForm : Risk::Unsafe;
        };
        // Then a thread must not be the first: even a read may store in what is Confined, and its prototypes and its buffer need not be published.
        bool isOfMainAlone = !state.all.contains(Use::ThreadReads);
        row.ofLookupByHeir[side] = isOfMainAlone && side == Side::Thread ? Risk::Unsafe : state.isAlwaysShared ? Risk::NeedsSharedForm : riskBeside(state.ofAnyName);
        row.ofRead[side] = std::max(row.ofLookupByHeir[side], isSharedAsWhole || data.localReach == Reach::Exposed ? Risk::NeedsSharedForm : Risk::None);
        row.ofReadOfAnyKey[side] = row.ofRead[side];
        for (Graph::Part& part : row.parts) {
            part.ofRead[side] = riskBeside(state.ofAnyName | m_usesOfNames.getOptional(wordOf(object.index(), part.key.bits())).value_or(Uses()));
            row.ofReadOfAnyKey[side] = std::max(row.ofReadOfAnyKey[side], part.ofRead[side]);
        }
        row.ofWrite[side] = isSharedAsWhole || holdsBytes(data) || (isOfMainAlone && side == Side::Main) ? row.ofRead[side] : Risk::Unsafe;
    }
    row.mayBeKeptByAnother[Side::Thread] = !isPublished(object);
}

// The analysis has one value for all the results of an operation, where the walk has one for each.
static void describeResults(Graph::OfFunction& row)
{
    const BodyIndex& body = *row.body;
    MapOfWords<Vector<ValueID, 2>> results;
    for (uint32_t index = 0; index < body.numberOfValues(); ++index) {
        ValueID origin(index);
        bool isResult = false;
        while (ValueID operand = body.isParameter(origin) ? ValueID() : operandPassedOn(body.value(origin)))
            isResult = body.opcodeOf(std::exchange(origin, operand)) == Opcode::ResultAt;
        if (isResult)
            results.add(origin.index(), Vector<ValueID, 2>()).iterator->value.append(ValueID(index));
    }
    // The walk need not make a pair that is taken apart. It binds one of the parts instead.
    auto takesApart = [&](const Graph::UseOfValue& use) {
        return use.operation && body.opcodeOf(use.operation) == Opcode::IteratorOpen && body.value(use.operation).as<Opcode::IteratorOpen>().isDestructuring();
    };
    for (size_t place = results.isEmpty() ? 0 : row.values.size(); place--;) {
        auto found = results.find(row.values[place].id.index());
        if (found == results.end() || row.values[place].uses.containsIf(takesApart))
            continue;
        for (ValueID id : found->value) {
            row.values.append(Graph::OfValue(row.values[place]));
            row.values.last().id = id;
        }
    }
}

void Classifier::describeFunctions(Graph& graph)
{
    Vector<Graph::BySide<bool>> sidesOfActivations(m_flow.activations.size());
    for (uint32_t index = 0; index < m_flow.activations.size(); ++index) {
        const ActivationData& activation = m_flow.activations[index];
        if (!activation.function || activation.steps.isEmpty())
            continue;
        Graph::OfFunction& row = graph.functions[activation.function.index()];
        row.body = &m_flow.facts.bodies().at(activation.function);
        for (Step step : activation.steps) {
            const StepData& data = m_flow.at(step);
            bool isOffMainThread = m_offMainThread.contains(step);
            for (Side side : Graph::sides) {
                if (!data.block || !m_besideThreads.contains(step) || (side == Side::Thread ? !isOffMainThread : isOffMainThread && activation.side == Side::Thread))
                    continue;
                sidesOfActivations[index][side] = true;
                row.blocks[side].set(data.block.index());
                if (data.isOperation)
                    row.operations[side].set(data.position);
            }
        }
    }

    MapOfWords<size_t> placesOfValues;
    SetOfWords valuesOfActivations;
    for (uint32_t index = 0; index < m_flow.nodes.size(); ++index) {
        const NodeData& node = m_flow.nodes[index];
        if (!node.usedValue || node.literal)
            continue;
        const StepData& step = m_flow.at(node.step);
        FunctionID function = m_flow.at(step.activation).function;
        auto& values = graph.functions[function.index()].values;
        size_t place = placesOfValues.add(wordOf(function.index(), node.usedValue.index()), values.size()).iterator->value;
        if (place == values.size())
            values.append({ node.usedValue, 0, { }, { } });
        values[place].positionOfLastUse = std::max(values[place].positionOfLastUse, step.position);
        std::span<const Object> objects = m_flow.objectsOf(Node(index));
        if (step.block && !std::ranges::all_of(objects, [&](Object object) { return m_flow.at(object).isPrimitive(); }))
            values[place].uses.append({ step.block, step.isOperation ? ValueID(step.position) : ValueID(), sidesOfActivations[step.activation.index()], m_ages[index] | (step.suspends ? allEvents : at(node.step).events) });
        if (!valuesOfActivations.add(wordOf(step.activation.index(), node.usedValue.index())).isNewEntry)
            continue;
        for (Side side : Graph::sides) {
            if (sidesOfActivations[step.activation.index()][side])
                appendForGraph(values[place].objects[side], objects);
        }
    }
    for (Graph::OfFunction& row : graph.functions) {
        for (Graph::OfValue& value : row.values) {
            for (auto& objects : value.objects.values) {
                std::ranges::sort(objects);
                removeRepeatedElements(objects);
                objects.shrinkToFit();
            }
        }
    }
    for (Graph::OfFunction& row : graph.functions) {
        if (row.body)
            describeResults(row);
    }
}

Graph Classifier::makeGraph()
{
    Graph graph;
    graph.objects.grow(m_objects.size());
    for (uint32_t index = 0; index < m_objects.size(); ++index)
        describeObject(graph, Object(index));
    for (const AccessData& access : m_flow.accesses) {
        if (access.kind == AccessKind::Read || (access.kind == AccessKind::Hold && access.loaded) || !m_besideThreads.contains(access.step))
            continue;
        for (Object object : m_flow.objectsOf(access.base)) {
            if (m_flow.at(object).isPrimitive() || isPublished(object, m_ages[access.base.index()]))
                continue;
            graph.objects[object.index()].mayBeKeptByAnother[Side::Thread] = true;
            graph.objects[object.index()].mayBeKeptByAnother[Side::Main] |= m_offMainThread.contains(access.step);
        }
    }
    graph.functions.grow(m_program.functions.size());
    for (uint32_t index = 0; index < graph.functions.size(); ++index)
        graph.functions[index].isOfLibrary = m_flow.isOfLibrary(FunctionID(index));
    describeFunctions(graph);
    graph.variables = m_flow.variables.map([&](Object variable) { return variable && !m_flow.at(variable).isOfHost ? variable : Object(); });
    graph.keys = Vector<Key>(m_program.types.numberOfPropertyKeys(), [&](size_t index) { return m_flow.keyOf(PropertyKeyID(index)); });
    for (Key key : graph.keys) {
        if (m_flow.isNameOnObjectPrototype(key))
            graph.keysOnObjectPrototype.append(key);
    }
    return graph;
}

Wire::SourceLocation Classifier::locationOf(Step step)
{
    while (step && !m_flow.at(m_flow.at(step).activation).function)
        step = m_flow.at(m_flow.at(step).activation).creator;
    if (!step)
        return { };
    const StepData& data = m_flow.at(step);
    FunctionID id = m_flow.at(data.activation).function;
    const BodyIndex& body = m_flow.facts.bodies().at(id);
    for (uint32_t index = std::min(data.position + data.isOperation, body.numberOfValues()); index--;) {
        if (BodyValue value = body.value(ValueID(index)); value.hasPosition())
            return m_program.at(id).locationOf(value);
    }
    return m_program.at(id).declarationLocation();
}

void Classifier::explain(SharingTables& tables)
{
    using Kind = Wire::SharingRemarkKind;
    auto remark = [&](Kind kind, Step step, Object cause = { }) {
        Wire::SharingRemarkRecord record;
        record.kind = kind;
        record.location = locationOf(step);
        record.writtenAt = locationOf(cause ? at(cause).writer : Step());
        record.publishedAt = locationOf(cause ? at(cause).firstPublisher : Step());
        tables.remarks.append(record);
    };
    if (m_flow.unknownCodeStartsThreads)
        remark(Kind::UnknownCodeStartsThreads, { });
    else if (m_unknown == Sharing::Shared && !threadsRunUnknownCode())
        remark(Kind::UnknownCodeSeesSharedValue, m_sharerOfUnknown);
    for (Step step : m_callersOfUnknownCode)
        remark(Kind::ThreadRunsUnknownCode, step);
    for (Step step : m_migrations)
        remark(Kind::ContinuesOnOtherThread, step);
    for (uint32_t index = 0; index < m_steps.size(); ++index) {
        const StepData& data = m_flow.steps[index];
        if (m_steps[index].sharing != Sharing::Shared || !data.isOperation)
            continue;
        // A constant costs nothing, even if its one store may race.
        BodyValue value = m_flow.facts.bodies().at(m_flow.at(data.activation).function).value(ValueID(data.position));
        if ((value.opcode() == Opcode::GetModuleVariable || value.opcode() == Opcode::PutModuleVariable) && m_program.at(value.variable()).flags.contains(VariableFlags::IsImmutable))
            continue;
        // The program can do nothing about the objects of the library.
        if (m_flow.at(m_steps[index].cause).entry)
            continue;
        if (m_flow.isUnknown(m_steps[index].cause))
            remark(Kind::AccessOfUnknownValue, Step(index));
        else
            remark(Kind::SharedAccess, Step(index), m_steps[index].cause);
    }
    auto orderOf = [](const Wire::SharingRemarkRecord& record) { return std::tuple(std::min(record.kind, Kind::SharedAccess), record.location.module, record.location.position); };
    std::ranges::stable_sort(tables.remarks, { }, orderOf);
    tables.remarks.shrink(std::ranges::unique(tables.remarks, { }, orderOf).begin() - tables.remarks.begin());
}

enum class Attempt : uint8_t { Failed, SharesUnknown, Succeeded };

static Attempt analyze(const Facts& facts, const Limits& limits, bool explains, SharingTables& tables)
{
    Flow flow(facts, limits);
    for (unsigned round = 0; flow.solve(); ++round) {
        Classifier classifier(flow);
        if (!classifier.findWhatIsPublished())
            return Attempt::Failed;
        if (classifier.revealEscapesToThreads(round))
            continue;
        classifier.findRaces();
        if (limits.tellsLibraryApart && classifier.sharesUnknown())
            return Attempt::Failed;
        classifier.fill(tables);
        tables.graph = classifier.makeGraph();
        if (explains)
            classifier.explain(tables);
        return classifier.sharesUnknown() ? Attempt::SharesUnknown : Attempt::Succeeded;
    }
    return Attempt::Failed;
}

// Each attempt is cheaper and less precise than the one before. A unit of work takes some 15 ns.
static bool analyze(const Facts& facts, Wire::SharingSwitch switches, bool explains, SharingTables& tables)
{
    uint64_t size = 0;
    for (uint32_t index = 0; index < facts.program().functions.size(); ++index) {
        const BodyIndex* body = facts.bodies().find(FunctionID(index));
        if (body && facts.mayBeReached(FunctionID(index)) && facts.program().functions[index].role == FunctionRole::Source)
            size += body->numberOfValues();
    }
    constexpr uint64_t largestFollowedInFull = 150'000;
    uint64_t work = 30'000'000 + 150 * size;
    const Limits attempts[] {
        { .coarseCode = CoarseCode::None, .copiesFunctions = true, .membersOfSet = 512, .givesUpOnFullSet = true, .work = work },
        { .coarseCode = CoarseCode::None, .copiesFunctions = false, .membersOfSet = 512, .givesUpOnFullSet = true, .work = work },
        { .coarseCode = CoarseCode::FarFromThreads, .copiesFunctions = true, .membersOfSet = 256, .givesUpOnFullSet = false, .work = work },
        { .coarseCode = CoarseCode::FarFromThreads, .copiesFunctions = false, .membersOfSet = 32, .givesUpOnFullSet = false, .work = work },
        { .coarseCode = CoarseCode::All, .copiesFunctions = false, .membersOfSet = 32, .givesUpOnFullSet = false, .work = 2 * work },
    };
    return std::ranges::any_of(attempts, [&](Limits limits) {
        if (limits.coarseCode == CoarseCode::None && size > largestFollowedInFull)
            return false;
        if (limits.coarseCode != CoarseCode::All && hasFlag(switches, Wire::SharingSwitch::FollowCoarsely))
            return false;
        limits.assumesNothingAdded = hasFlag(switches, Wire::SharingSwitch::AssumeNothingAdded);
        SharingTables second = tables;
        Attempt attempt = analyze(facts, limits, explains, tables);
        limits.tellsLibraryApart = true;
        if (attempt == Attempt::SharesUnknown && hasFlag(switches, Wire::SharingSwitch::TellLibraryApart) && analyze(facts, limits, explains, second) == Attempt::Succeeded)
            tables = WTF::move(second);
        return attempt != Attempt::Failed;
    });
}

} // namespace SharingAnalysis

SharingFacts::SharingFacts() = default;
SharingFacts::SharingFacts(SharingFacts&&) = default;
SharingFacts& SharingFacts::operator=(SharingFacts&&) = default;
SharingFacts::~SharingFacts() = default;

SharingFacts::SharingFacts(std::unique_ptr<SharingTables>&& tables)
    : m_tables(WTF::move(tables))
{
}

const SharingAnalysis::Graph& SharingFacts::graph() const
{
    return m_tables->graph;
}

Sharing SharingFacts::lookUpValue(FunctionID function, const BodyIndex& body, ValueID value) const
{
    auto* row = m_tables->find(function);
    if (row && !row->body)
        return row->call;
    return row && row->body == &body ? row->values[value.index()].value : Sharing::Shared;
}

Sharing SharingFacts::lookUpOperation(FunctionID function, const BodyIndex& body, ValueID operation) const
{
    auto* row = m_tables->find(function);
    if (row && !row->body)
        return row->operations;
    return row && row->body == &body ? row->values[operation.index()].operation : Sharing::Shared;
}

Sharing SharingFacts::lookUpFunction(FunctionID function) const
{
    auto* row = m_tables->find(function);
    return row ? row->operations : Sharing::Shared;
}

Sharing SharingFacts::lookUpCall(FunctionID function) const
{
    auto* row = m_tables->find(function);
    return row ? row->call : Sharing::Shared;
}

Sharing SharingFacts::lookUpClosures(FunctionID function) const
{
    auto* row = m_tables->find(function);
    return row ? row->closures : Sharing::Shared;
}

bool SharingFacts::lookUpStandsForBuiltin(FunctionID function) const
{
    auto* row = m_tables->find(function);
    return row && row->standsForBuiltin;
}

bool SharingFacts::lookUpMayRunOffMainThread(FunctionID function) const
{
    auto* row = m_tables->find(function);
    return !row || row->mayRunOffMainThread;
}

bool SharingFacts::lookUpChecksThatItStartsAlone(FunctionID function) const
{
    auto* row = m_tables->find(function);
    return row && row->checksThatItStartsAlone;
}

bool SharingFacts::lookUpChecksThreadAtStart(FunctionID function) const
{
    auto* row = m_tables->find(function);
    return row && row->checksThreadAtStart;
}

bool SharingFacts::lookUpChecksThreadWhenResumed(FunctionID function) const
{
    auto* row = m_tables->find(function);
    return row && row->checksThreadWhenResumed;
}

Sharing SharingFacts::lookUpVariable(VariableID variable) const
{
    return variable.index() < m_tables->variables.size() ? m_tables->variables[variable.index()] : Sharing::Shared;
}

Sharing SharingFacts::lookUpField(FieldReference field) const
{
    if (field.layout.index() >= m_tables->layouts.size())
        return Sharing::Shared;
    auto& row = m_tables->layouts[field.layout.index()];
    return field.field < row.fields.size() ? row.fields[field.field] : row.objects;
}

Sharing SharingFacts::lookUpLayout(LayoutID layout) const
{
    return layout.index() < m_tables->layouts.size() ? m_tables->layouts[layout.index()].objects : Sharing::Shared;
}

Sharing SharingFacts::lookUpKind(SharedKind kind) const
{
    return m_tables->kinds.isEmpty() ? Sharing::Shared : m_tables->kinds[static_cast<size_t>(kind)];
}

bool SharingFacts::sharesRegExpMadeAt(FunctionID function, uint32_t position) const
{
    if (ofKind(SharedKind::RegExp) != Sharing::Shared)
        return false;
    auto* row = m_tables->find(function);
    return !row || !row->body || std::ranges::binary_search(row->positionsOfSharedRegExps, position);
}

bool SharingFacts::lookUpMayChangeStorageOfSharedViews() const
{
    return m_tables->mayChangeStorageOfSharedViews;
}

bool SharingFacts::isTakenNeverToRun(FunctionID function) const
{
    auto* row = m_tables ? m_tables->find(function) : nullptr;
    return row && !row->body;
}

bool SharingFacts::isNeverCalled(FunctionID function) const
{
    auto* row = m_tables ? m_tables->find(function) : nullptr;
    return row && row->isNeverCalled;
}

bool SharingFacts::expectsNoAddon() const
{
    return m_tables && m_tables->expectsNoAddon;
}

bool SharingFacts::tellsLibraryApart() const
{
    return m_tables && m_tables->tellsLibraryApart;
}

bool SharingFacts::sharesEverything() const
{
    return m_tables && m_tables->functions.isEmpty();
}

const Vector<FunctionID>* SharingFacts::onlyEntriesOfThreads() const
{
    return m_tables && m_tables->onlyEntriesOfThreads ? &*m_tables->onlyEntriesOfThreads : nullptr;
}

BitVector SharingFacts::membersToLock() const
{
    return m_tables ? m_tables->membersToLock : BitVector();
}

bool SharingFacts::mustHideCurrentThread() const
{
    return m_tables && m_tables->mustHideCurrentThread;
}

std::span<const Wire::SharingRemarkRecord> SharingFacts::remarks() const
{
    return m_tables ? m_tables->remarks.span() : std::span<const Wire::SharingRemarkRecord>();
}

bool SharingFacts::mayRestrictObjects() const
{
    return m_tables && m_tables->namesRestrict;
}

enum class BodiesForSharing : bool { All, OutsideLibrary };

// Facts::isUsedByOperation() also holds wherever there is evaluated text or a computed global, and not in a function that is never called.
static bool someBodyNamesForSharing(const Facts& facts, BuiltinID builtin, BodiesForSharing bodies)
{
    const Program& program = facts.program();
    PropertyKeyID name = program.keyOf(program.builtins().at(builtin).name);
    for (uint32_t index = 0; index < program.functions.size(); ++index) {
        if (bodies == BodiesForSharing::OutsideLibrary && isLibraryCode(program, program.functions[index]))
            continue;
        const BodyIndex* body = facts.bodies().find(FunctionID(index));
        for (uint32_t i = 0; body && i < body->numberOfValues(); ++i) {
            BodyValue value = body->value(ValueID(i));
            if (value.opcode() == Opcode::Builtin ? value.builtin() == builtin : value.opcode() == Opcode::PropGet && value.key() == name)
                return true;
        }
    }
    return false;
}

static uint64_t keyOfLayoutForSharing(LayoutID layout, PropertyKeyID key)
{
    return (layout ? static_cast<uint64_t>(layout.index()) + 2 : 1) << 32 | key.bits();
}

bool SharingTables::isHot(LayoutID layout, PropertyKeyID key) const
{
    return key && (keysOfAtomics.get(key.index()) || fieldsUsedInProducts.contains(keyOfLayoutForSharing(layout, key)));
}

bool SharingFacts::sharesSingleNames(LayoutID layout) const
{
    return m_tables && !sharesEverything() && (layout.index() >= m_tables->layouts.size() || m_tables->layouts[layout.index()].singleNames == Sharing::Shared);
}

bool mayGuessTypesOfSharedLayout(const Program& program, const SharingFacts& sharing, LayoutID layout)
{
    LayoutKind kind = program.at(layout).kind;
    return sharing.ofLayout(layout) == Sharing::Shared && !sharing.sharesSingleNames(layout) && (kind == LayoutKind::Instance || kind == LayoutKind::Record) && !isLibraryLayout(program, layout);
}

bool SharingFacts::expectsFreezing(LayoutID layout) const
{
    return ofLayout(layout) == Sharing::Shared && m_tables->layoutsFrozen.get(layout.index());
}

bool SharingFacts::expectsDeletion(LayoutID layout, PropertyKeyID key) const
{
    if (!key || ofLayout(layout) != Sharing::Shared)
        return false;
    return m_tables->layoutsLosingAnyKey.get(layout.index()) || m_tables->deletedKeysOfLayouts.contains(keyOfLayoutForSharing(layout, key))
        || m_tables->keysDeletedByProgram.get(key.index()) || (m_tables->layoutsOfLibrary.get(layout.index()) && m_tables->keysDeletedByLibrary.get(key.index()));
}

bool SharingFacts::expectsRedefinition(LayoutID layout, PropertyKeyID key, OptionSet<FieldForm> form) const
{
    auto changesForm = [&](LayoutID ofLayout, PropertyKeyID ofKey) {
        auto [given, taken] = m_tables->redefinitions.get(keyOfLayoutForSharing(ofLayout, ofKey));
        return !form.containsAll(given) || form.containsAny(taken);
    };
    if (!key || ofLayout(layout) != Sharing::Shared)
        return false;
    const bool isGuessed = changesForm(layout, { }) || (changesForm({ }, key) && !m_tables->layoutsOfLibrary.get(layout.index()));
    return changesForm(layout, key) || (isGuessed && !m_tables->isHot(layout, key));
}

// A summary has no access for a load or a wait.
static BitVector keysPassedToAtomicsForSharing(const Facts& facts)
{
    const Program& program = facts.program();
    BitVector keys;
    for (uint32_t index = 0; index < facts.linked().functions.size(); ++index) {
        const BodyIndex* body = facts.linked().functions[index].isReached ? facts.bodies().find(FunctionID(index)) : nullptr;
        for (uint32_t number = 0; body && number < body->numberOfValues(); ++number) {
            if (body->opcodeOf(ValueID(number)) != Opcode::Call)
                continue;
            const BodyValue call = body->value(ValueID(number));
            const ValueID callee = body->stripCasts(call.calleeOperand());
            const std::span arguments = call.as<Opcode::Call>().argumentsOperands();
            if (arguments.size() < 2 || body->opcodeOf(callee) != Opcode::Builtin || !program.builtins().isUnder(body->value(callee).builtin(), Builtins::Atomics))
                continue;
            const BodyValue name = body->value(body->stripCasts(arguments[1]));
            if (auto key = name.opcode() == Opcode::String ? program.types.find(PropertyKey { .kind = PropertyKeyKind::Text, .text = name.string() }) : std::nullopt)
                keys.set(key->index());
        }
    }
    return keys;
}

static BitVector keysStoredByAtomicsForSharing(const Facts& facts)
{
    BitVector keys;
    for (uint32_t index = 0; index < facts.linked().functions.size(); ++index) {
        const BodyIndex* body = facts.linked().functions[index].isReached ? facts.bodies().find(FunctionID(index)) : nullptr;
        if (!body)
            continue;
        for (const SummaryAccess& access : facts.summaries().at(FunctionID(index)).accesses) {
            if (access.kind != SummaryAccess::Kind::Store || !access.key || !access.site || body->opcodeOf(access.site) != Opcode::Call)
                continue;
            ValueID callee = body->stripCasts(body->value(access.site).calleeOperand());
            if (body->opcodeOf(callee) == Opcode::Builtin && facts.program().builtins().isUnder(body->value(callee).builtin(), Builtins::Atomics))
                keys.set(access.key.index());
        }
    }
    return keys;
}

// Link lists only the calls that name the built-in, and not `const O = Object; O.freeze(x)` or `const { freeze } = Object`.
static bool freezesUnderOtherNameForSharing(const Facts& facts)
{
    const Program& program = facts.program();
    PropertyKeyID name = program.keyOf(program.builtins().at(Builtins::ObjectFreeze).name);
    BitVector listed;
    for (const LinkedReshaping& reshaping : facts.linked().reshapings) {
        if (facts.summaries().at(reshaping.function).changes[reshaping.change].kind == SummaryChange::Kind::Freezes)
            listed.set(reshaping.function.index());
    }
    for (uint32_t index = 0; index < facts.linked().functions.size(); ++index) {
        bool isAsked = facts.linked().functions[index].isReached && !listed.get(index) && !isLibraryCode(program, program.functions[index]);
        const BodyIndex* body = isAsked ? facts.bodies().find(FunctionID(index)) : nullptr;
        for (uint32_t i = 0; body && i < body->numberOfValues(); ++i) {
            BodyValue value = body->value(ValueID(i));
            if (value.opcode() == Opcode::Builtin ? value.builtin() == Builtins::ObjectFreeze : value.opcode() == Opcode::PropGet && value.key() == name)
                return true;
        }
    }
    return false;
}

static bool isThisForSharing(const Facts& facts, FunctionID function, const SummaryNode& node)
{
    if (const BodyIndex* body = facts.bodies().find(function); body && node.kind == SummaryNode::Kind::ResultOfCall) {
        ValueID site = facts.summaries().at(function).calls[node.first].site;
        return site && (body->opcodeOf(site) == Opcode::SuperConstruct || body->opcodeOf(site) == Opcode::SuperConstructList);
    }
    return node.kind == SummaryNode::Kind::Parameter && node.first == facts.program().at(function).thisParameterIndex();
}

// Link does not know the `this` of a class that has escaped, or whose base is unknown. It is most likely of that class or one below.
static Vector<LayoutID> guessLayoutsOfThisForSharing(const Facts& facts, const LinkedReshaping& reshaping)
{
    const Program& program = facts.program();
    const LinkTables& linked = facts.linked();
    LayoutID own = reshaping.constructedClass;
    for (size_t index = 0; !own && index < linked.members.size(); ++index) {
        if (linked.members[index].written == reshaping.function && linked.members[index].side == ClassSide::Prototype)
            own = linked.members[index].classLayout;
    }
    Vector<LayoutID> layouts;
    for (uint32_t index = 0; own && index < linked.layouts.size(); ++index) {
        constexpr unsigned mostBasesAsked = 8;
        LayoutID above(index);
        for (unsigned depth = 0; above && above != own && depth < mostBasesAsked; ++depth)
            above = program.at(above).base ?: linked.layout(above).heritage;
        if (above == own)
            layouts.append(LayoutID(index));
    }
    return layouts;
}

// What a definition may change about a property that exists.
struct DescriptorForSharing : SharingTables::Redefinition {
    bool setsFlagsAlone { true };
};

// None if it is not written at the call.
static std::optional<DescriptorForSharing> readDescriptorForSharing(const Program& program, const BodyIndex* body, const SummaryChange& change)
{
    std::span arguments = body && change.site && body->opcodeOf(change.site) == Opcode::Call ? body->value(change.site).as<Opcode::Call>().argumentsOperands() : std::span<const ValueID>();
    const ValueID finished = arguments.size() == 3 ? body->stripCasts(arguments[2]) : ValueID();
    const ValueID literal = finished && body->opcodeOf(finished) == Opcode::FinishObject ? body->stripCasts(body->value(finished).operand(0)) : ValueID();
    if (!literal || body->opcodeOf(literal) != Opcode::NewObject || !body->value(literal).as<Opcode::NewObject>().layout())
        return std::nullopt;
    DescriptorForSharing result;
    auto readPart = [&](PropertyKeyID key, ValueID value) {
        auto is = [&](BuiltinName name) { return key && key == program.keyOf(name); };
        result.setsFlagsAlone &= !is(BuiltinNames::get) && !is(BuiltinNames::set) && !is(BuiltinNames::value);
        if (is(BuiltinNames::get) || is(BuiltinNames::set))
            result.given.add(FieldForm::IsAccessor);
        if (is(BuiltinNames::value) || is(BuiltinNames::writable))
            result.taken.add(FieldForm::IsAccessor);
        if (!value || (!is(BuiltinNames::writable) && !is(BuiltinNames::enumerable) && !is(BuiltinNames::configurable)))
            return;
        const BodyValue flag = body->value(body->stripCasts(value));
        auto isWritten = [&](bool truth) { return flag.opcode() == Opcode::Boolean && flag.boolean() == truth; };
        FieldForm form = is(BuiltinNames::writable) ? FieldForm::IsReadOnly : is(BuiltinNames::enumerable) ? FieldForm::IsNotEnumerable : FieldForm::IsNotConfigurable;
        result.given.set(form, !isWritten(true));
        result.taken.set(form, !isWritten(false));
    };
    // The layout may have the fields of other literals too.
    const BodyValue made = body->value(literal);
    const std::span fields = made.as<Opcode::NewObject>().fields();
    for (size_t place = 0; place < fields.size() && place < made.variadicOperands().size(); ++place)
        readPart(program.at(made.as<Opcode::NewObject>().layout()).fields[fields[place]].key, made.variadicOperands()[place]);
    for (uint32_t number = literal.index() + 1; number < finished.index(); ++number) {
        const BodyValue part = body->value(ValueID(number));
        bool touchesLiteral = false;
        part.forEachOperand([&](ValueID operand, uint32_t) { touchesLiteral |= operand && body->stripCasts(operand) == literal; });
        if (!touchesLiteral)
            continue;
        if (part.opcode() != Opcode::PropDefine)
            return std::nullopt;
        readPart(part.as<Opcode::PropDefine>().key(), part.as<Opcode::PropDefine>().valueOperand());
    }
    return result;
}

// Most definitions on unknown objects set up functions, errors, prototypes and exports, under names that many fields have too.
static bool definitionLooksLikeSetupForSharing(const Program& program, const ThinSummary& summary, const SummaryChange& change)
{
    for (BuiltinName name : { BuiltinNames::name, BuiltinNames::length, BuiltinNames::prototype, BuiltinNames::constructor, BuiltinNames::message, BuiltinNames::stack }) {
        if (change.key == program.keyOf(name))
            return true;
    }
    const SummaryNode& subject = summary.nodes[change.subject];
    return subject.kind == SummaryNode::Kind::ResultOfAccess && summary.accesses[subject.first].key == program.keyOf(BuiltinNames::prototype);
}

// The literals that reach the key of a definition through parameters and branches, on ways that may be taken more than once.
static BitVector keysPassedToDefinitionForSharing(const Facts& facts, std::span<const LinkedCall> callsByCallee, FunctionID function, ValueID site)
{
    constexpr size_t mostParametersFollowed = 64;
    size_t blocksLeft = 4096;
    const Program& program = facts.program();
    BitVector keys;
    Vector<std::tuple<FunctionID, ValueID, bool>> parameters;
    auto follow = [&](FunctionID id, ValueID value, bool isInLoop) {
        const BodyIndex& body = *facts.bodies().find(id);
        value = body.stripCasts(value);
        if (body.isParameter(value) && parameters.size() < mostParametersFollowed)
            parameters.appendIfNotContains(std::tuple { id, value, isInLoop });
        if (body.opcodeOf(value) != Opcode::String || (!isInLoop && facts.runsAtMostOnce(id)))
            return;
        if (auto key = program.types.find(PropertyKey { .kind = PropertyKeyKind::Text, .text = body.value(value).string() }))
            keys.set(key->index());
    };
    auto followArgument = [&](FunctionID caller, ValueID call, size_t place, bool isInLoop) {
        const BodyIndex* body = facts.bodies().find(caller);
        if (!body || !call || body->opcodeOf(call) != Opcode::Call)
            return;
        if (std::span arguments = body->value(call).as<Opcode::Call>().argumentsOperands(); place < arguments.size())
            follow(caller, arguments[place], isInLoop || body->loopOf(body->blockOf(call)));
    };
    followArgument(function, site, 1, false);

    for (size_t next = 0; next < parameters.size(); ++next) {
        auto [id, value, isInLoop] = parameters[next];
        const BodyIndex& body = *facts.bodies().find(id);
        if (const auto& callee = program.at(id); value.index() < callee.numberOfEntryParameters()) {
            if (callee.entryParameterKind(value.index()) != EntryParameter::Parameter)
                continue;
            for (const LinkedCall& call : std::ranges::equal_range(callsByCallee, id, { }, &LinkedCall::callee))
                followArgument(call.caller, call.site, value.index() - callee.firstParameterIndex(), isInLoop);
            continue;
        }
        if (ValueID narrowed = body.valueNarrowedInto(value)) {
            follow(id, narrowed, isInLoop);
            continue;
        }
        if (body.numberOfBlocks() > blocksLeft)
            continue;
        blocksLeft -= body.numberOfBlocks();
        const BlockID block = body.blockOf(value);
        const size_t place = value.index() - body.block(block).firstParameter().index();
        for (uint32_t index = 0; index < body.numberOfBlocks(); ++index) {
            body.block(BlockID(index)).forEachOutgoingEdge([&](BodyTarget target, bool) {
                if (target.block() == block && place < target.arguments().size())
                    follow(id, target.arguments()[place], isInLoop);
            });
        }
    }
    return keys;
}

static void expectReshapingsForSharing(const Facts& facts, SharingTables& tables)
{
    constexpr size_t mostLayoutsMeant = 16;
    const Program& program = facts.program();
    const LinkTables& linked = facts.linked();
    struct Guessed {
        bool contains(const LinkTables& linked, uint32_t index) const { return layouts.get(index) || (takesUnknownObjects && linked.layouts[index].reachesUnseenCode); }
        BitVector layouts;
        bool takesUnknownObjects { false };
    };
    Guessed frozen;
    Guessed losingAnyKey;
    tables.keysOfAtomics = keysStoredByAtomicsForSharing(facts);
    for (uint32_t index = 0; index < linked.layouts.size(); ++index) {
        for (const Field& field : program.layouts[index].fields) {
            if (field.key && linked.fieldsUsedInProducts.names(program, LayoutID(index), field.key))
                tables.fieldsUsedInProducts.add(keyOfLayoutForSharing(LayoutID(index), field.key));
        }
    }
    const BitVector keysPassedToAtomics = keysPassedToAtomicsForSharing(facts);
    Vector<LinkedCall> callsByCallee = linked.calls;
    std::ranges::stable_sort(callsByCallee, { }, &LinkedCall::callee);
    FunctionID functionOfThis;
    Vector<LayoutID> layoutsOfThis;
    BitVector definesExports;
    for (const LinkedReshaping& reshaping : linked.reshapings) {
        if (PropertyKeyID key = facts.summaries().at(reshaping.function).changes[reshaping.change].key; key && key == program.keyOf(BuiltinNames::__esModule))
            definesExports.set(reshaping.function.index());
    }
    frozen.takesUnknownObjects = freezesUnderOtherNameForSharing(facts);
    for (const LinkedReshaping& reshaping : linked.reshapings) {
        const ThinSummary& summary = facts.summaries().at(reshaping.function);
        const SummaryChange& change = summary.changes[reshaping.change];
        const BodyIndex* body = facts.bodies().find(reshaping.function);
        if (body && change.site && facts.runsAtMostOnce(reshaping.function) && !body->loopOf(body->blockOf(change.site)))
            continue;
        const bool isOfLibrary = isLibraryCode(program, program.at(reshaping.function));
        const bool deletes = change.kind == SummaryChange::Kind::Deletes;
        if (deletes && change.key) {
            for (LayoutID layout : reshaping.layouts)
                tables.deletedKeysOfLayouts.add(keyOfLayoutForSharing(layout, change.key));
            if (reshaping.takesUnknownObjects)
                (isOfLibrary ? tables.keysDeletedByLibrary : tables.keysDeletedByProgram).set(change.key.index());
            continue;
        }
        Vector<LayoutID> meant = reshaping.layouts.size() <= mostLayoutsMeant ? reshaping.layouts : Vector<LayoutID>();
        auto* row = tables.find(reshaping.function);
        const bool guesses = !isOfLibrary && (!row || row->mayRunOffMainThread || row->operations == Sharing::Shared);
        // Link also calls an object unknown that is made right there, once it has escaped.
        using Node = SummaryNode::Kind;
        const SummaryNode& subject = summary.nodes[change.subject];
        const bool takesAnyObject = guesses && reshaping.takesUnknownObjects && subject.kind != Node::Allocation && subject.kind != Node::ClassInstance && subject.kind != Node::Closure && subject.kind != Node::Builtin;
        const bool takesThis = takesAnyObject && isThisForSharing(facts, reshaping.function, subject);
        if (takesThis) {
            if (std::exchange(functionOfThis, reshaping.function) != reshaping.function)
                layoutsOfThis = guessLayoutsOfThisForSharing(facts, reshaping);
            meant.appendVector(layoutsOfThis);
        }
        if (change.kind == SummaryChange::Kind::DefinesByDescriptor) {
            const auto written = readDescriptorForSharing(program, body, change);
            if (change.isUnderNameThatNobodyElseNames || (!change.key && !written))
                continue;
            auto expectUnder = [&](LayoutID layout, PropertyKeyID key) {
                constexpr OptionSet<FieldForm> anyForm { FieldForm::IsReadOnly, FieldForm::IsNotEnumerable, FieldForm::IsNotConfigurable, FieldForm::IsAccessor };
                auto& [given, taken] = tables.redefinitions.add(keyOfLayoutForSharing(layout, key), SharingTables::Redefinition { }).iterator->value;
                given.add(written ? written->given : anyForm);
                taken.add(written ? written->taken : anyForm);
            };
            // Under a computed key, one that brings a value or an accessor most likely adds a property, unless a caller names a field.
            if (!change.key && !written->setsFlagsAlone) {
                if (reshaping.layouts.isEmpty() || reshaping.layouts.size() > mostLayoutsMeant)
                    continue;
                for (size_t index : keysPassedToDefinitionForSharing(facts, callsByCallee.span(), reshaping.function, change.site)) {
                    for (LayoutID layout : reshaping.layouts) {
                        if (PropertyKeyID key(static_cast<uint32_t>(index)); !tables.isHot(layout, key) && !keysPassedToAtomics.get(index))
                            expectUnder(layout, key);
                    }
                }
                continue;
            }
            auto expect = [&](LayoutID layout) { expectUnder(layout, change.key); };
            std::ranges::for_each(meant, expect);
            if (!guesses || !change.key || !written || (takesThis && !layoutsOfThis.isEmpty()) || definesExports.get(reshaping.function.index()) || definitionLooksLikeSetupForSharing(program, summary, change))
                continue;
            for (LayoutID layout : reshaping.layouts) {
                if (!tables.isHot(layout, change.key))
                    expect(layout);
            }
            if (takesAnyObject)
                expect({ });
            continue;
        }
        for (LayoutID layout : meant)
            (deletes ? tables.layoutsLosingAnyKey : tables.layoutsFrozen).set(layout.index());
        if (!guesses)
            continue;
        Guessed& guessed = deletes ? losingAnyKey : frozen;
        guessed.takesUnknownObjects |= reshaping.takesUnknownObjects;
        for (LayoutID layout : reshaping.layouts)
            guessed.layouts.set(layout.index());
    }

    // Code that takes any object is guessed to be given plain data. Access by name would cost too much for instances.
    for (uint32_t index = 0; index < linked.layouts.size(); ++index) {
        const Layout& layout = program.layouts[index];
        auto isHot = [&](const Field& field) { return tables.isHot(LayoutID(index), field.key); };
        if (isLibraryLayout(program, LayoutID(index)))
            tables.layoutsOfLibrary.set(index);
        else if (layout.kind == LayoutKind::Record && std::ranges::none_of(layout.fields, isHot)) {
            if (losingAnyKey.contains(linked, index))
                tables.layoutsLosingAnyKey.set(index);
            if (frozen.contains(linked, index))
                tables.layoutsFrozen.set(index);
        }
    }
}

static bool importsFileOfAddonForSharing(const Program& program)
{
    return std::ranges::any_of(program.modules, [&](const Module& module) {
        return module.displayPath && StringView(byteCast<Latin1Character>(program.string(module.displayPath))).endsWith(".node"_s);
    });
}

// Unseen code can load one too. It is also what the host asks for before it lists the objects that it keeps alive.
static bool mayLoadAddonForSharing(const Facts& facts)
{
    const BuiltinTable& builtins = facts.program().builtins();
    auto getsNoObjects = [&](const UnseenCodeRecord& load) {
        return load.builtin != Wire::none && std::ranges::any_of(std::array { "BunFfiCFunction"_s, "BunFfiDlopen"_s, "BunFfiLinkSymbols"_s }, [&](ASCIILiteral token) { return builtins.tokenOf(BuiltinID(load.builtin)) == token; });
    };
    // The name may be "node:process", and Link does not count its dlopen() then.
    auto loadsComputedName = [](const UnseenCodeRecord& record) {
        return record.cause == UnseenCodeCause::LoadsModuleByName;
    };
    return facts.unseenCodeCanRun() || std::ranges::any_of(facts.unseenCode(), loadsComputedName) || !std::ranges::all_of(facts.loadsOfMachineCode(), getsNoObjects)
        || importsFileOfAddonForSharing(facts.program());
}

SharingFacts analyzeSharing(const Facts& facts, BuildContext& build)
{
    auto tables = makeUnique<SharingTables>();
    tables->namesRestrict = someBodyNamesForSharing(facts, Builtins::ThreadRestrict, BodiesForSharing::All);
    tables->injectedFaults = build.options().injectedFaults;
    bool explains = hasFlag(build.options().reports, Wire::ReportSet::Sharing);
    // A program that names nothing of threads has them because the build asks for them, so it finds them in some other way.
    bool namesThreads = std::ranges::any_of(facts.program().builtins().marked(BuiltinMark::NeedsThreads), [&](const BuiltinMarkedEntry& entry) { return facts.isUsedByOperation(entry.builtin); })
        || someBodyNamesForSharing(facts, Builtins::Thread, BodiesForSharing::OutsideLibrary);
    Wire::SharingSwitch switches = build.options().sharingSwitches;
    // Without the analysis there would be nothing to check.
    bool assumesNoAddon = hasFlag(switches, Wire::SharingSwitch::AssumeNoAddon) || hasFlag(switches, Wire::SharingSwitch::CheckSharingAtRunTime);
    bool isAnalyzed = namesThreads && !hasFlag(switches, Wire::SharingSwitch::ShareEverything) && (assumesNoAddon || !mayLoadAddonForSharing(facts)) && SharingAnalysis::analyze(facts, switches, explains, *tables);
    tables->expectsNoAddon = isAnalyzed && !mayLoadAddonForSharing(facts);
    expectReshapingsForSharing(facts, *tables);
    if (explains && !isAnalyzed) {
        Wire::SharingRemarkRecord record;
        record.kind = Wire::SharingRemarkKind::NotAnalyzed;
        tables->remarks.append(record);
    }
    return SharingFacts(WTF::move(tables));
}

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
