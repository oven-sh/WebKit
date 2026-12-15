/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTBodyIndex.h"
#include "AOTBuiltinTable.h"
#include "AOTFacts.h"
#include "AOTIRProgram.h"
#include <wtf/Deque.h>
#include <wtf/Function.h>
#include <wtf/HashMap.h>
#include <wtf/HashSet.h>
#include <wtf/SegmentedVector.h>

// The first half of the sharing analysis: which objects each operation of the program may touch, and which functions it may run.
// docs/Threads.md has the design.
//
// "Unknown code" is everything but the bodies of the program's own functions: native code, the library, evaluated text, and the
// program itself where it works on the Unknown object. That object stands for all that has escaped to such code or was made by it.

namespace JSC { namespace AOT { namespace Typed { namespace SharingAnalysis {

using Object = ID<struct ObjectTag>;
using Node = ID<struct NodeTag>;
using Step = ID<struct StepTag>;
using Activation = ID<struct ActivationTag>;

template<typename Value> using MapOfWords = HashMap<uint64_t, Value, DefaultHash<uint64_t>, WTF::UnsignedWithZeroKeyHashTraits<uint64_t>>;
using SetOfWords = HashSet<uint64_t, DefaultHash<uint64_t>, WTF::UnsignedWithZeroKeyHashTraits<uint64_t>>;
constexpr uint64_t wordOf(uint32_t high, uint32_t low) { return static_cast<uint64_t>(high) << 32 | low; }

// What an object holds other than under a property name.
enum class Slot : uint8_t {
    Prototype, MapKey, Value, Reason, Sent, Target, This, Arguments, Buffer, KeysOf, ValuesOf, EntriesOf,
    PerThreadValue,
    Frame,
};

class Key {
public:
    enum class Kind : uint8_t { None, Text, Symbol, Private, Slot, Field, Capture };

    constexpr Key() = default;
    constexpr Key(Slot slot)
        : Key(Kind::Slot, static_cast<uint32_t>(slot))
    {
    }
    constexpr Key(Kind kind, uint32_t number)
        : m_bits(number << 3 | static_cast<uint32_t>(kind))
    {
    }

    static constexpr Key anyText() { return { Kind::Text, 0 }; }
    static constexpr Key anySymbol() { return { Kind::Symbol, 0 }; }
    // Every text but the names that Object.prototype has. Those lead from any object to all of the built-ins.
    static constexpr Key anyOrdinaryText() { return { Kind::Text, 1 }; }
    // Every name that a number, a boolean, undefined or null converts to.
    static constexpr Key element() { return { Kind::Text, 2 }; }
    static constexpr uint32_t firstName = 3;

    constexpr Kind kind() const { return static_cast<Kind>(m_bits & 7); }
    constexpr uint32_t number() const { return m_bits >> 3; }
    constexpr uint32_t bits() const { return m_bits; }
    constexpr bool isProperty() const { return kind() == Kind::Text || kind() == Kind::Symbol; }
    constexpr bool isWildcard() const { return isProperty() && number() <= anyOrdinaryText().number(); }
    constexpr bool isTextWildcard() const { return kind() == Kind::Text && isWildcard(); }
    constexpr Key wildcard() const { return { kind(), 0 }; }
    constexpr explicit operator bool() const { return m_bits; }
    friend constexpr bool operator==(Key, Key) = default;

private:
    uint32_t m_bits { 0 };
};

// Functions are followed once for each side, to keep apart what they make there. Where code really runs is worked out later.
enum class Side : uint8_t { Main, Thread };

enum class Reach : uint8_t {
    Followed,
    // A variable that unknown code only reads. Or an object that local code reads and calls, and that only a program that climbs to it writes there.
    Exposed,
    Escaped,
};

enum class ObjectKind : uint8_t {
    Number, // Also a boolean or a BigInt. Undefined and null are not followed.
    String,
    OrdinaryString, // See Key::anyOrdinaryText().
    Symbol,
    Unknown, // The Unknown object, the Local object, or a value of the library.
    UnknownProperty, // Found by a lookup where unknown code may have defined anything.
    Builtin,
    BuiltinAccessor,
    Variable,
    Environment,
    Plain,
    Instance, // Of a built-in class.
    Closure,
    BoundFunction,
    ResolveFunction,
    RejectFunction,
    Getter,
    Setter,
    Frame, // Holds what a job keeps for later, or all the values of a coroutine.
    Outcome, // Holds what the function of a thread returned or threw.
};

// The fixed objects come first.
inline constexpr Object numberObject { 0u };
inline constexpr Object stringObject { 1u };
inline constexpr Object ordinaryStringObject { 2u };
inline constexpr Object symbolObject { 3u };
inline constexpr Object unknownObject { 4u };
inline constexpr Object unknownProperty { 5u };
// Like those two, for what a thread has got from the library or handed to it. The Unknown and the Local object are the two worlds.
inline constexpr Object localObject { 6u };
inline constexpr Object localProperty { 7u };
inline constexpr Object libraryProperty { 8u }; // Is of the world of the step that finds it.
constexpr bool isString(Object object) { return object == stringObject || object == ordinaryStringObject; }

enum class Depth : uint8_t { OwnWithoutBuiltinMembers, Own, WithoutBuiltinMembers, Chain };

enum class PartOfEntry : uint8_t { Whole, Prototype, Write, Other };

struct Place {
    Key key;
    Node stored;
    std::array<Node, 4> found; // By Depth.
    bool isStoredTo { false };
    bool isThereFromBirth { false };
};

struct ObjectData {
    bool isPrimitive() const { return kind <= ObjectKind::Symbol; }
    bool isMadeByProgram() const { return kind >= ObjectKind::Environment; }
    bool isAccessor() const { return kind == ObjectKind::Getter || kind == ObjectKind::Setter || kind == ObjectKind::BuiltinAccessor || kind == ObjectKind::UnknownProperty; }
    bool isFunction() const { return kind >= ObjectKind::Closure && kind <= ObjectKind::RejectFunction; }
    bool hasMembersOfHost() const { return kind == ObjectKind::Builtin && (isOfHost || mayHaveLazyMembers); } // The console is the engine's.
    bool is(BuiltinClassID wanted) const { return builtinClass == wanted; }
    // In the message of an error, if it has no constructor.
    bool mayBePrintedWhole() const { return kind == ObjectKind::Instance || kind == ObjectKind::Builtin || isWrapper; }
    bool beginsWithConstructor() const { return mayBePrintedWhole() || layoutOfInstances || isFirstPrototypeOfFunction; }

    ObjectKind kind { ObjectKind::Plain };
    Side side { Side::Main };
    Reach reach { Reach::Followed };
    Reach localReach { Reach::Followed };
    PartOfEntry part { PartOfEntry::Whole };
    bool isView { false };
    bool isError { false };
    bool isWrapper { false };
    bool isFirstPrototypeOfFunction { false };
    bool isOfHost { false };
    bool mayHaveLazyMembers { false }; // A built-in object with members of the host's, which the library may make when they are first asked about.
    bool enumeratesMembersOfEngine { false }; // As the built-in objects of WebAssembly do.
    bool isSettledByHost { false };
    bool isSettledByLocalCode { false };
    bool isConstructed { false };
    bool isHoisted { false };
    bool isCoarse { false };
    bool escapesDirectly { false }; // Not only by way of m_escapedIndirectly.
    BuiltinID builtin;
    BuiltinID entry; // Of a value of the library.
    BuiltinClassID builtinClass;
    FunctionID function;
    LayoutID layout;
    LayoutID layoutOfInstances; // Of a prototype.
    Activation coroutine;
    Node self;
    Node givenConstructor; // Filled once the program stores under that name. A prototype has one from the start that is not enumerable.
    Node lossOfConstructor; // Filled if it may find nothing under that name. Only kept for those that may be printed whole, and their prototypes.
    Node storedKeys; // Its members are indexes of places.
    Node passesForUnknown; // Filled if the program may hold it as the Unknown object, though it has not escaped. Unknown code may be handed it then.
    Node inheritsFromUnknown;
    std::array<Node, 2> changesByUnknownCode; // By the Side that looks. Holds unknownProperty and localProperty at most.
    Vector<uint32_t> places;
};

// Several nodes can have one set. They differ in the moment at which the reference is held.
struct NodeData {
    uint32_t set { 0 };
    Step step;
    ValueID usedValue; // The value of the step's body that this is a use of.
    Key literal;
    bool isNeverNullish { false };
    bool isStale { false }; // Anything may have happened since its objects were made.
    bool isPrinted { false }; // Stale, but the failure of a thread brings its objects only to other native code.
    bool outlastsStep { false };
};

// An operation or a terminator in one activation, or the whole of a job.
struct StepData {
    Activation activation;
    BlockID block;
    uint32_t position { 0 }; // A value's index. For a terminator, the index behind its block.
    Node thrown;
    Step partner; // Gets the same answer as this one.
    bool isOperation { false };
    bool isPlainCall { false }; // Enters functions of the program, once, and does nothing else.
    bool runsUnknownCode { false };
    bool runsLocalCode { false };
    bool runsLibrary { false };
    bool suspends { false };
};

struct ActivationData {
    FunctionID function; // None for a job, and for unknown code.
    Side side { Side::Main };
    bool isCoarse { false };
    Step creator;
    Node callee;
    Node rest;
    Node result;
    Node thrown;
    Node frame;
    Vector<Node> values;
    Vector<Step> steps; // In the order of the body, and then those in no block.
};

enum class EdgeKind : uint8_t { Call, Later, Spawn };

struct Edge {
    Step from;
    Activation to;
    EdgeKind kind;
};

enum class AccessKind : uint8_t {
    Hold, // Of what never changes after the object is made.
    Read,
    Write,
    Reshape,
};

struct AccessData {
    Step step;
    Node base;
    Key key; // None for the object as a whole.
    AccessKind kind;
    bool asksPrototypes { false };
    Node loaded;
    Node stored;
    bool isToOtherReceiver { false }; // The name was looked up in another object, so it is defined whatever this one inherits.
    bool makesPrototype { false }; // The base becomes one. Its own link is not what is read, so it does not help that that is locked.
};

struct Reaction {
    Step step;
    Node promise;
    Activation continuation;
};

struct NodeAtStep {
    Step step;
    Node node;
};

struct Call {
    Node argument(size_t index) const { return index < arguments.size() ? arguments[index] : rest; }

    Step step;
    Node thisValue;
    Vector<Node, 3> arguments;
    Node rest; // Any number of further arguments.
    Node newTarget; // Set for a construction.
    Node result;
    bool isOfOperation { false };
};

// Code that is followed coarsely has one activation on each side, and lets objects escape as soon as a few of them meet.
enum class CoarseCode : uint8_t {
    None,
    FarFromThreads, // The main side of the modules that do not name Thread.
    All,
};

struct Limits {
    CoarseCode coarseCode;
    bool copiesFunctions;
    unsigned membersOfSet; // Further objects escape.
    bool givesUpOnFullSet;
    uint64_t work;
    bool tellsLibraryApart { false };
    // Unsound, for tests: unknown code stores on no built-in, and a prototype or a method that it reaches is only Exposed.
    bool assumesNothingAdded { false };
};

// No Node is as good as one that stays empty.
class Flow {
    WTF_MAKE_NONCOPYABLE(Flow);
public:
    Flow(const Facts&, const Limits&);

    // False if the program takes too much work, or has what the analysis cannot follow.
    bool solve();
    bool spend(uint64_t work) { return (m_work += work) <= m_limits.work; }
    // What a thread made and the main thread lets escape has been joined by then, unless this is called for it.
    bool letThreadsSeeEscapeOf(Object);
    bool letThreadsSeeEveryEscape();
    // Threads run unknown code, or the main thread runs code of the thread side. All three return whether that is news.
    bool letThreadsRunAnywhere();
    // The executable has to refuse to start a thread with any other function. Nothing if it need not.
    std::optional<Vector<FunctionID>> onlyEntriesOfThreads();
    bool mustHideCurrentThread() { return objectsOf(m_showsCurrentThread).empty(); }

    ObjectData& at(Object id) { return objects[id.index()]; }
    NodeData& at(Node id) { return nodes[id.index()]; }
    StepData& at(Step id) { return steps[id.index()]; }
    ActivationData& at(Activation id) { return activations[id.index()]; }
    std::span<const Object> objectsOf(Node node) { return node ? m_sets[at(node).set].members.span() : std::span<const Object>(); }
    bool holdsObjectsOfProgram(Node node) { return m_sets[at(node).set].numberMadeByProgram; }
    Place* findPlace(Object, Key);
    std::span<const Object> contentsOf(Object, Key);
    Side sideOf(Step step) { return at(at(step).activation).side; }
    bool tellsLibraryApart() const { return m_limits.tellsLibraryApart; }
    bool assumesNothingAdded() const { return m_limits.assumesNothingAdded; }
    bool isUnknown(Object object) { return at(object).kind == ObjectKind::Unknown; }
    bool isUnknownProperty(Object object) { return at(object).kind == ObjectKind::UnknownProperty; }
    // Otherwise whatever may be printed has escaped to the listeners.
    bool followsPrinting() const { return !mayListenForUncaught || tellsLibraryApart(); }
    bool mayBeHeldAsUnknown(Object object) { return !objectsOf(at(object).passesForUnknown).empty() || !objectsOf(m_takesAnyNameFromUnknown).empty(); }
    bool hasListeners() { return !objectsOf(m_hasListeners).empty(); }
    bool holdsObjectOfLibrary() { return !objectsOf(m_holdsObjectOfLibrary).empty(); }
    bool mayBeEvaluatedAtAnyTime(ModuleID id) const { return id && id != m_entryThatBeginsFirst && m_modulesEvaluatedAtAnyTime.get(id.index()); }
    bool runsCodeWhenRead(Object);
    bool libraryMayAddToFunction(Key);
    bool mayOverlap(Key, Key); // No key stands for all.
    Key keyOf(PropertyKeyID) const;
    Key keyOf(BuiltinName name) const { return keyOf(program.keyOf(name)); }
    bool hooksStackTraces() { return !objectsOf(m_hooksStackTraces).empty(); }
    bool isOfLibrary(FunctionID) const;
    bool isConstantMember(Object, Key);
    BitVector membersToLock(); // Once it is solved.
    bool isOwnLength(Object, Key);
    // For one that is Exposed.
    bool mayBeWrittenAsUnknown(Object);
    FunctionID functionOf(RuntimeFunctionID) const;
    Vector<FunctionID> functionsBehind(BuiltinID) const;

    const Facts& facts;
    const Program& program;
    const BuiltinTable& builtins;
    // Unknown code includes more than the host and its library. An addon can do whatever evaluated text can.
    const bool mayRunUnseenCode;

    SegmentedVector<ObjectData, 256> objects;
    SegmentedVector<Place, 1024> places;
    SegmentedVector<NodeData, 1024> nodes;
    SegmentedVector<StepData, 1024> steps;
    SegmentedVector<ActivationData, 256> activations;
    Vector<std::pair<Node, Node>> copies; // The second is held no earlier than the first.
    Vector<Edge> edges;
    Vector<AccessData> accesses;
    Vector<Reaction> reactions;
    Vector<Step> callersOfUnknownCode; // As they were found, so causes come before their consequences.
    Vector<Step> uncaught;
    Vector<NodeAtStep> failuresOfThreads;
    Vector<NodeAtStep> timers;
    Vector<NodeAtStep> changesOfHostState;
    Vector<NodeAtStep> changesOfStorage;
    Vector<Node> joinedOutcomes; // Not by asyncJoin().
    Vector<Node> restricted;
    Vector<Node> operandsOfDelete;
    Vector<NodeAtStep> operandsOfAtomics;
    Vector<std::pair<Step, BuiltinID>> callsOfBuiltins;
    Vector<std::pair<Step, BuiltinID>> usesOfModulesForThreads;
    Vector<Object> variables;
    MapOfWords<Object> templateObjects; // By function and operation. Every thread gets the same one.
    Vector<Activation> bodiesOfModules;
    BitVector modulesOfStartUp;
    Activation unknownCode;
    Step unknownStep;
    Activation localCode;
    Step localStep;
    Vector<Object> keptByLibrary;
    Object listOfHost;
    bool localCodeEscapes { false };
    bool mainCallsLocalCode { false };
    bool threadsMayMeetInLocalCode { false };
    bool unknownCodeStartsThreads { false };
    bool importsModulesLater { false };
    // Code from disk, the script or preload of a Worker, or what `import defer` does not defer. No step calls those.
    bool mayRunUnknownCodeAtStartUp { false };
    bool threadsSeeEveryEscape { false };
    bool mayListenForUncaught { false };
    bool mayHookModulesForThreads { false };

private:
    friend class BodyFollower;
    friend class RowFollower;

    using Handler = WTF::Function<void(Object, Object context)>;

    struct Subscriber {
        uint32_t handler;
        Object context;
    };

    struct Set {
        Vector<Object> members;
        std::unique_ptr<BitVector> index;
        Vector<uint32_t> successors;
        Vector<Subscriber> subscribers;
        uint32_t numberTold { 0 };
        uint32_t numberMadeByProgram { 0 };
        bool isQueued { false };
        bool isConstant { false };
        bool isUnbounded { false };
        bool isCoarse { false };
        bool holdsUnknown { false };
    };

    struct LateSubscriber {
        Subscriber subscriber;
        uint32_t set;
        uint32_t count;
    };

    // AOTSharingFlow.cpp: sets.
    Node newNode(Step step = { }) { return newNode(step, step && isCoarse(step)); }
    Node newNode(Step, bool isCoarse);
    Node newUnboundedNode();
    Node newConstant(std::initializer_list<Object>);
    Node alias(Node, Step);
    Node stale(Node);
    Node nodeOf(Object);
    Node join(Step, std::initializer_list<Node>);
    Node select(Step, Node, WTF::Function<bool(const ObjectData&)>&&);
    void add(Node node, Object object) { addToSet(at(node).set, object); }
    void addToSet(uint32_t set, Object);
    void append(uint32_t set, Object);
    void flow(Node from, Node to);
    void follows(Node earlier, Node later);
    uint32_t addHandler(Handler&&);
    void subscribe(Node, uint32_t handler, Object context);
    template<typename Functor> void watch(Node, Functor&&);
    template<typename Functor> void whenFilled(Node, Functor&&);
    template<typename Functor> void whenBothFilled(Node first, Node second, Functor functor) { whenFilled(first, [=, this] { whenFilled(second, functor); }); }
    void raise(Node flag) { add(flag, unknownObject); }

    // Objects.
    Object newObject(ObjectKind, Activation maker = { });
    Object objectOf(BuiltinID, ObjectKind = ObjectKind::Builtin);
    Object accessorsOfProto();
    Object objectOf(VariableID);
    Object allocate(Step, ObjectKind, BuiltinID prototype = { }, uint32_t tag = 0);
    Object allocateInstance(Step, BuiltinClassID, uint32_t tag = 0);
    Node born(Step, Object);
    Node newPlain(Step step, uint32_t tag = 0) { return born(step, allocate(step, ObjectKind::Plain, Builtins::ObjectPrototype, tag)); }
    Node newInstance(Step step, BuiltinClassID builtinClass, uint32_t tag = 0) { return born(step, allocateInstance(step, builtinClass, tag)); }
    Node newArray(Step, Node elements, uint32_t tag = 0);
    Node newPlainData(Step);
    Node newIteratorResult(Step, Node value);
    Object newClosure(FunctionID, Activation maker);
    Node errorOfEngine(Step step) { return m_errorsOfEngine[static_cast<size_t>(sideOf(step))]; }
    Key keyOf(StringID) const;
    Key keyNamed(ASCIILiteral) const;
    BuiltinName builtinNameOf(Key) const;
    bool isNameOnObjectPrototype(Key) const;
    bool matches(Key wildcard, Key key) const { return key.kind() == wildcard.kind() && !(wildcard == Key::anyOrdinaryText() && isNameOnObjectPrototype(key)); }
    Node stringOf(Key key) { return key == Key::anyText() || isNameOnObjectPrototype(key) ? m_string : m_ordinaryString; }
    uint32_t placeOf(Object, Key);
    Node storedIn(Object object, Key key) { return places[placeOf(object, key)].stored; }
    Node willStoreIn(Object, Key);
    Node storedKeysOf(Object);
    Node givenConstructorOf(Object);
    Node lossOfConstructorOf(Object);
    void mayLoseConstructor(Object);
    void didDelete(Node base, Key);
    void didDeleteFrom(Node);
    void setPrototype(Step, Node base, Node prototype);
    Node foundIn(Object, Key, Depth);
    bool findBuiltinMembers(Object, Key, Node found);
    void addBuiltinMember(BuiltinID, Node found);
    void addWritesToPrototypes(Object, Key, Node found);
    Node changesByUnknownCode(Object, Side);
    Node passesForUnknown(Object);
    Node inheritsFromUnknown(Object);

    // Unknown code.
    void raiseReach(Object, Reach);
    void didRaiseReach(Object, Reach, Object world);
    void leakContents(Object, const Place&, Object world);
    bool isSeenWritten(BuiltinID) const;
    Node seenWritesTo(Object, Key);
    Node staysOpen(BuiltinID);
    void mayBeInheritedByUnknown(BuiltinID);
    void didLeakBuiltin(BuiltinID);
    void didSpell(Key);
    Vector<Object> withoutBindings(std::span<const Object>);
    bool followUnseenStartsOfThreads();
    bool seesThroughStandIn(Step);
    void whenInheritsFromUnknown(Node receiver, WTF::Function<void()>&&);
    void willReadByName(Node receiver, Key, Node result);
    void willTakeByName(Node receiver, Key);
    void didWriteToUnknown(Key);
    void findWritesOfLibrary();
    void didRunUnknownCode(Step, Object world = unknownObject);
    Node valueOf(Object world) { return world == localObject ? m_localValue : m_unknown; }
    Node sinkOf(Step step, Object world) { return world == localObject ? m_local : sideOf(step) == Side::Main ? m_escapedIndirectly : m_escaped; }
    void escape(Step, Node, Object world = unknownObject);
    void callUnknown(const Call&, Object world = unknownObject);
    void reportUncaught(Step, Node);
    void callUnknownProperty(Object, Call);
    void willCallMethodOfCommonObject(Object receiver, Key);
    void handToListeners(Side, Node);
    void mayPrintLater(Step, Node);
    void mayPrintWhatIsAddedTo(Step, Object builtin);
    Step printerOf(Object, Step creator);

    // Properties.
    void access(const AccessData&);
    void touch(Step step, Node base, AccessKind kind) { access({ step, base, { }, kind, false, { }, { } }); }
    void lookUp(Step, Node receiver, Key, Depth, Node loaded, Handler&&);
    Handler groupReceivers(Step, Node receiver, WTF::Function<void(Object found, Node receivers)>&&);
    Node load(Step, Node base, Key, AccessKind = AccessKind::Read);
    void store(Step, Node base, Key, Node value, AccessKind = AccessKind::Write, bool isToOtherReceiver = false);
    void initialize(Step step, Node base, Key key, Node value) { store(step, base, key, value, AccessKind::Hold); }
    Node get(Step, Node base, Key, Depth = Depth::Chain, Node receiver = { });
    Node get(Step step, Node base, BuiltinName name) { return get(step, base, keyOf(name)); }
    Node getByValue(Step, Node base, Node key, Node receiver = { });
    void set(Step, Node base, Key, Node value, Node receiver = { });
    void has(Step, Node base, Key);
    void defineAccessor(Step, Node base, Key, ObjectKind, Node function);
    void forEachKey(Step, Node key, WTF::Function<void(Key)>&&);
    void forEachOwnKey(Step, Node source, WTF::Function<void(Key)>&&);
    void copyProperties(Step, Node target, Node source, bool assigns);
    Node convert(Step, Node);
    Node concatenate(Step, std::span<const Node> parts, Node otherwise);
    Node enumerate(Step, Node object, bool inherits);
    Node toObject(Step, Node);
    Node elementsOf(Step, Node);
    Node drain(Step, Node iterator);
    Node iterate(Step step, Node iterable) { return drain(step, invoke(step, iterable, BuiltinNames::iteratorSymbol)); }

    // Calls.
    bool isCoarse(Step step) { return at(at(step).activation).isCoarse; }
    bool isCoarse(FunctionID, Side) const;
    Activation newActivation(FunctionID, Side, Step creator);
    Activation activationFor(FunctionID, Step);
    Step newStep(Activation, BlockID, uint32_t position, Node thrown);
    Step jobOf(Step, EdgeKind = EdgeKind::Later);
    Node frameOf(Activation);
    Node keepFor(Step job, Node);
    void addEdge(Step, Activation, EdgeKind);
    Call newCall(Step, Node thisValue, std::initializer_list<Node> arguments, Node rest = { });
    Node call(Node callee, const Call&);
    Node call(Step step, Node callee, Node thisValue, std::initializer_list<Node> arguments) { return call(callee, newCall(step, thisValue, arguments)); }
    void callObject(Object callee, Node calleeNode, const Call&);
    void callClosure(Object, Node calleeNode, const Call&);
    void callModel(Object, BuiltinCallMode, const Call&);
    void callMethod(Node callee, Key, const Call&);
    Node invoke(Step, Node receiver, BuiltinName, std::initializer_list<Node> arguments = { });
    Node resume(Step, Node generator, Node sent);
    Node thenablesIn(Step, Node value, Node others);
    Node adoptValuesOf(Step job, Node promises);
    Node await(Step, Node);
    void resolve(Step, Node promise, Node value);
    void reject(Step, Node promise, Node reason);
    void react(Step, Node promise, Step job);

    // AOTSharingOperations.cpp
    bool isSeenToStartWorker() const { return !facts.workerEntries().empty() || !facts.workerStartsWithoutName().isEmpty() || !facts.tables().program.workerStartsFromURLs.isEmpty(); }
    void followModules();
    bool followModulesThatNothingLoads();
    void followBody(Activation);
    Activation bodyOf(ModuleID);
    void evaluateModule(Step, ModuleID);
    void mayEvaluateAtAnyTime(ModuleID);
    void exposeModule(ModuleID);
    Node exportsOf(Step, ModuleID);

    // AOTSharingLibrary.cpp
    enum class Confinement : uint8_t { Stays, KeepsForAll, Unknown, Unmarked };
    void prepareLocalCode();
    Confinement confinementOf(BuiltinID) const;
    // Of the code that the step calls: the library, that built-in, or whatever is behind that value or property.
    Object worldOf(Step step) { return tellsLibraryApart() && sideOf(step) == Side::Thread ? localObject : unknownObject; }
    Object worldOf(Step, BuiltinID);
    Object worldOf(Step, Object);
    void handToLocalCode(Object);
    void raiseLocalReach(Object, Reach);
    void whenLibraryMayWriteTo(Object closure, WTF::Function<void()>&&);
    void didBorrowMethodFor(Node receiver);
    void mayPassReceiver(const Call&);
    void willTakeEveryProperty(Node source);
    void mayHoldAsUnknown(BuiltinID);
    void didReadUnknown(Object world, Key);
    void didStoreObjectInUnknown(Object world, Key);
    BuiltinID rootOf(BuiltinID) const;
    Node patchesOf(BuiltinID); // Filled if any member of its module may have been replaced.
    Node replacementsOf(BuiltinID);
    Node valueOfLibrary(BuiltinID, PartOfEntry = PartOfEntry::Whole);
    bool isOfModuleOfLibrary(BuiltinID) const;
    Node valueOfModule(ModuleID); // None unless it is one of the library, and that is told apart.
    Node memberOfLibrary(Object, Key);
    void didLoseValueOfLibrary(Object, Reach);
    void storeInLibrary(Step, Object, Key, Node value);
    void callLibrary(Object callee, const Call&);
    bool callByMarks(BuiltinID, BuiltinCallMode, const Call&);

    // AOTSharingBuiltins.cpp
    void callBuiltin(BuiltinID, BuiltinCallMode, const Call&);
    void followRows(BuiltinID, BuiltinCallMode, const Call&, Object world);
    bool callHelperOfCompiler(BuiltinID, const Call&);
    bool callListBuiltin(BuiltinID, const Call&);
    bool callCollectionBuiltin(BuiltinID, const Call&);
    bool callReflectionBuiltin(BuiltinID, BuiltinCallMode, const Call&);
    bool callTextBuiltin(BuiltinID, const Call&);
    bool callPromiseBuiltin(BuiltinID, const Call&);
    bool callThreadBuiltin(BuiltinID, BuiltinCallMode, const Call&);
    void constructError(BuiltinID, const Call&);
    Node argumentsFrom(const Call&, size_t first);
    Node newListLike(Step, Node list, bool isView, bool asksSpecies);
    Node newMatch(Step);
    Node describe(Step, Node base, Key, Depth);
    void defineByDescriptor(Step, Node base, Key, Node descriptor);
    void callUnknownUnlessPristine(const Call&, BuiltinClassID);
    const BuiltinType& typeOf(BuiltinTypeID) const;
    void addPrimitivesOf(const BuiltinType&, Node);
    bool holdsOnThread(BuiltinMark, Step, BuiltinID);
    void callBackInTick(const Call&, Node doubts);
    void callWithPlainData(BuiltinID, BuiltinCallMode, const Call&, Node doubts);
    void didRunLibrary(Step, BuiltinID = { }); // Without an entry if it is handed nothing of the program's.
    bool isMadeByLibrary(BuiltinID) const;
    bool runsStatefulLibrary(BuiltinID);

    Limits m_limits;
    uint64_t m_work { 0 };
    uint64_t m_copiedValues { 0 };
    unsigned m_callersOfUnknownCodeOnThreads { 0 };
    bool m_cannotFollow { false };
    bool m_spellsThread { false };
    bool m_hasWrittenToUnknown { false };
    BitVector m_entriesOfUnknownCode; // By object.

    SegmentedVector<Set, 1024> m_sets;
    SegmentedVector<Handler, 1024> m_handlers;
    Deque<uint32_t> m_changedSets;
    Deque<LateSubscriber> m_lateSubscribers;
    Deque<Activation> m_bodiesToFollow;

    MapOfWords<uint32_t> m_places;
    MapOfWords<Object> m_builtinObjects;
    MapOfWords<Object> m_allocations;
    MapOfWords<Activation> m_activationsByStep;
    MapOfWords<Activation> m_commonActivations;
    MapOfWords<unsigned> m_numberOfCopies;
    MapOfWords<Step> m_jobs;
    MapOfWords<Step> m_printers;
    MapOfWords<std::pair<Node, Node>> m_conversions;
    MapOfWords<Vector<Call, 1>> m_nestedCalls;
    MapOfWords<bool> m_runsStatefulLibrary;
    MapOfWords<Object> m_valuesOfLibrary;
    MapOfWords<Node> m_patches;
    BitVector m_entriesOfModules;
    SetOfWords m_edges;
    SetOfWords m_namesWrittenByLibrary;
    Vector<uint16_t> m_positionsOfBuiltins; // In Builtins, by BuiltinID.
    BitVector m_modulesThatNameThread;
    BitVector m_exposedModules;
    BitVector m_modulesEvaluatedAtAnyTime;
    ModuleID m_entryThatBeginsFirst; // The only entry, if it is being evaluated before any code runs, so that no load can start it.
    std::array<StringID, 4> m_namesOfOddPrimitives;
    Key m_keyOfStackTraceHook;

    Node m_number;
    Node m_string;
    Node m_ordinaryString;
    Node m_primitives;
    Node m_unknown;
    Node m_escaped;
    // Out of an object that has escaped, or at a step of the main side. What a thread made gets there only if it is published, or joined.
    Node m_escapedIndirectly;
    Node m_exposed;
    Node m_localValue;
    Node m_local; // What has escaped to local code.
    Node m_locallyExposed;
    Node m_keptByLibrary; // For every thread.
    Node m_mainThread;
    Node m_threads;
    Vector<Node> m_entriesOfThreads; // One for each start.
    Node m_errors;
    std::array<Node, 2> m_errorsOfEngine; // By Side.
    Object m_writesToUnknown; // Has unknownProperty under the keys that the program writes on the Unknown object.
    Object m_writesToPrototypes; // Has unknownProperty under the keys that unknown code may write on Exposed and built-in objects.
    Object m_writesOfLibrary; // The same for the keys that unknown code may write on what it is handed.
    Object m_accessorsOfProto;
    Object m_deletedFrom; // Has, under a key, the built-in and unknown objects that the program may delete it from.
    Object m_takenFromUnknown; // Has something under the keys that the program reads of the Unknown object, and not just for a call.
    Object m_aboveUnknown; // Goes with each prototype or constructor that is read of the Unknown object, to tell if unknown code gets one.
    Object m_maybeAboveUnknown; // Likewise with what is read of it under a computed name.
    Object m_writesToLibrary; // Has something under the keys where the program stores objects in values of the library.
    Object m_writesToBuiltins; // Has unknownProperty under the keys where it stores objects in built-ins that those may be, or inherit from.
    Object m_readFromUnknown; // These two have something under the keys that are read in their world.
    Object m_readFromLocal;

    // These are filled when what they are named for is found.
    Node m_climbsFromUnknown;
    Node m_leaksWayToThreads;
    Node m_hooksStackTraces;
    Node m_threadsChangeErrorsOfEngine; // Or read what is added to them when they are printed.
    Node m_mayFindThreadUnseen;
    Node m_showsCurrentThread;
    MapOfWords<Node> m_membersThatMayStayOpen; // By index.
    Node m_threadsRunAnywhere;
    Node m_runsLocalCode;
    Node m_hooksLibrary; // Local code may run unknown code.
    Node m_hasListeners;
    Node m_leaksHost; // The Unknown object may be one from which any module or hook can be had.
    Node m_mayHoldGlobalObject;
    Node m_patchesModules;
    Node m_holdsObjectOfLibrary;
    Node m_storesObjectInUnknown;
    Node m_runsExportWithoutRow;
    Node m_mayReachCommonObject;
    Node m_copiesFromUnknown;
    Node m_takesAnyNameFromUnknown;
    Node m_libraryWritesToOperands;
};

// The functor runs later, from solve(), once for each object.
template<typename Functor>
void Flow::watch(Node node, Functor&& functor)
{
    if (node)
        subscribe(node, addHandler([functor = std::forward<Functor>(functor)](Object object, Object) mutable { functor(object); }), { });
}

template<typename Functor>
void Flow::whenFilled(Node node, Functor&& functor)
{
    watch(node, [functor = std::forward<Functor>(functor), hasRun = false](Object) mutable {
        if (!std::exchange(hasRun, true))
            functor();
    });
}

bool mayLoadAddon(const BuiltinTable&, const UnseenCodeRecord& loadOfMachineCode);
inline bool loadsCodeFromDisk(const UnseenCodeRecord& record) { return record.cause == UnseenCodeCause::ImportsUncompiledModule || record.cause == UnseenCodeCause::LoadsCodeByName; }
inline bool mayRunAgain(const Module& module) { return module.flags.containsAny({ ModuleFlags::MayBeEvicted, ModuleFlags::MayBeReevaluated }); }
inline bool isEvaluatedBefore(const ModuleRequest& request) { return request.kind == ModuleRequestKind::Import && request.phase == ImportPhase::Evaluation; }

// The functions of the library that a function of it names. False if it also uses a module or a variable.
bool appendFunctionsNamedBy(const Facts&, FunctionID, Vector<FunctionID>&);

} } } } // namespace JSC::AOT::Typed::SharingAnalysis

#endif // ENABLE(AOT)
